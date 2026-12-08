// Order-level matching and staged-copy ownership for LAB allocation policies.
// Copies rebuild iterator indexes rather than borrowing live nodes. TOP lifetime,
// displayed reserve refresh and public change buffers remain owner-thread state.
#include "marketlab/order_book.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {
namespace {

// Read the best nonempty price level without changing priority state.
template <class Levels> std::optional<Price> best(const Levels &levels) {
  if (levels.empty())
    return std::nullopt;
  return levels.begin()->first;
}

// Sum displayed level quantity while retaining hidden reserve separately.
template <class Levels> Qty level_qty(const Levels &levels, Price price) {
  const auto it = levels.find(price);
  if (it == levels.end())
    return 0;
  Qty total = 0;
  for (const auto &o : it->second)
    total += o.displayed;
  return total;
}

} // namespace

// Pin legal price/quantity rules and independent order handle ownership.
OrderBook::OrderBook(InstrumentRules rules, std::uint64_t handle_prefix,
                     AllocationProfile allocation)
    : rules_(rules), handle_prefix_(handle_prefix), allocation_(allocation) {
  if (handle_prefix >= (1ULL << 16))
    throw std::invalid_argument("OrderBook: handle prefix above 16 bits");
  if (rules_.tick <= 0 || rules_.lot_step <= 0 || rules_.max_order_qty <= 0 ||
      rules_.min_price > rules_.max_price)
    throw std::invalid_argument("OrderBook: invalid instrument rules");
  for (std::size_t k = 0; k < rules_.bands.size(); ++k) {
    const TickBand &b = rules_.bands[k];
    // Both ends on the band's own grid, so rounding inside a band never leaves it.
    const TickBand *below = k > 0 ? &rules_.bands[k - 1] : nullptr;
    if (b.step <= 0 || b.lower >= b.upper || b.lower % b.step != 0 ||
        (below && (b.lower != below->upper || b.lower % below->step != 0)))
      throw std::invalid_argument("OrderBook: invalid tick bands");
  }
}

// Refuse illegal price, lot or display units before a book can change.
RejectReason OrderBook::validate(const OrderRequest &r) const {
  if (r.qty <= 0 || r.qty % rules_.lot_step != 0)
    return RejectReason::InvalidQuantity;
  if (r.qty > rules_.max_order_qty)
    return RejectReason::QuantityAboveMax;
  if (r.display < 0 || r.display % rules_.lot_step != 0)
    return RejectReason::InvalidQuantity;
  if (r.price % rules_.tick_at(r.price) != 0)
    return RejectReason::InvalidPrice; // also exact for negatives
  if (r.price < rules_.min_price || r.price > rules_.max_price)
    return RejectReason::PriceOutsideBand;
  return RejectReason::None;
}

// Apply one validated aggressor with complete source conservation and IOC semantics.
MatchResult OrderBook::submit(const OrderRequest &r) {
  MatchResult result;
  result.reject = validate(r);
  if (!result.accepted())
    return result;

  result.handle = allocate_handle();
  Qty left = r.qty;
  const Side passive = r.side == Side::Buy ? Side::Sell : Side::Buy;
  while (left > 0) {
    const auto best_price = r.side == Side::Buy ? best_ask() : best_bid();
    if (!best_price || (r.side == Side::Buy ? *best_price > r.price : *best_price < r.price))
      break;
    const auto fills = consume(passive, *best_price, left);
    Qty level_filled = 0;
    for (const Fill &f : fills)
      level_filled += f.qty;
    left -= level_filled;
    print_trade(
        TradePrint{r.side, *best_price, level_filled, static_cast<std::uint32_t>(fills.size())});
    result.fills.insert(result.fills.end(), fills.begin(), fills.end());
  }
  result.filled = r.qty - left;

  if (left == 0)
    return result;
  if (r.tif == Tif::Ioc) {
    result.cancelled = left;
    return result;
  }
  rest(result.handle, r.owner, r.side, r.price, left, r.display, r.maker);
  result.rested = left;
  return result;
}

// Return only the current direct customer's TOP identity, without promoting another order.
std::optional<OrderHandle> OrderBook::top_order(Side side) const {
  return side == Side::Buy ? top_bid_ : top_ask_;
}

// Remove a consumed handle and any associated lifetime TOP identity.
void OrderBook::forget(OrderHandle handle) {
  index_.erase(handle);
  if (top_bid_ == handle)
    top_bid_.reset();
  if (top_ask_ == handle)
    top_ask_.reset();
}

// Retain the unfilled DAY remainder and its displayed/TOP/arrival ownership.
void OrderBook::rest(OrderHandle handle, std::uint32_t owner, Side side, Price price, Qty qty,
                     Qty display, unsigned maker, std::uint64_t stamp) {
  const auto current = side == Side::Buy ? best_bid() : best_ask();
  if (!current || (side == Side::Buy ? price > *current : price < *current))
    (side == Side::Buy ? top_bid_ : top_ask_) = handle; // betters the market
  Level &level = side == Side::Buy ? bids_[price] : asks_[price];
  index_.emplace(
      handle, level.insert(level.end(),
                           RestingOrder{handle, owner, side, price, qty, next_entry_++,
                                        display ? std::min(display, qty) : qty, display, maker, 0,
                                        stamp}));
  dirty_.emplace_back(side, price);
}

bool OrderBook::renew(OrderHandle handle, std::uint64_t stamp) {
  const auto o = index_.find(handle);
  if (o == index_.end() || o->second->stamp != RestingOrder::kRefreshed)
    return false;
  o->second->stamp = stamp;
  return true;
}

std::uint64_t OrderBook::stamp_through(Side side, Price price, Qty qty) const {
  std::uint64_t latest = 0;
  const auto walk = [&](const auto &levels) {
    const auto level = levels.find(price);
    if (level == levels.end())
      return;
    for (auto o = level->second.begin(); o != level->second.end() && qty > 0; ++o) {
      latest = std::max(latest, o->stamp);
      qty -= o->remaining;
    }
  };
  side == Side::Buy ? walk(bids_) : walk(asks_);
  return latest;
}

// Freeze displayed participant rights at one price for allocation stages.
std::vector<AllocOrder> OrderBook::displayed_orders(Side side, Price price) const {
  std::vector<AllocOrder> out;
  const auto collect = [&](const auto &levels) {
    const auto it = levels.find(price);
    if (it == levels.end())
      return;
    const auto top = top_order(side);
    for (const auto &o : it->second) // list order is time priority
      out.push_back({o.handle, o.displayed, top == o.handle, o.top_used, o.maker});
  };
  side == Side::Buy ? collect(bids_) : collect(asks_);
  return out;
}

// Apply ordered fault settings only to subsequently admitted transport work.
std::vector<Fill> OrderBook::apply(Side resting_side, Price price,
                                   std::span<const Allocation> allocations) {
  std::vector<Fill> fills; // one per order, in the order the stages first reached it
  for (const Allocation &a : allocations) {
    RestingOrder &o = *index_.at(a.handle);
    if (o.side != resting_side || o.price != price || a.qty > o.displayed)
      throw std::logic_error("OrderBook: allocation does not fit the level");
    o.remaining -= a.qty;
    o.displayed -= a.qty;
    if (a.stage == AllocStage::Top)
      o.top_used += a.qty;
    const auto f = std::find_if(fills.begin(), fills.end(),
                                [&](const Fill &x) { return x.resting == a.handle; });
    if (f == fills.end()) {
      fills.push_back(Fill{o.handle, o.owner, o.price, a.qty, o.remaining, o.maker});
    } else {
      f->qty += a.qty;
      f->resting_left = o.remaining;
    }
  }
  const auto settle = [&](auto &levels) {
    const auto it = levels.find(price);
    if (it == levels.end())
      return;
    Level &level = it->second;
    // In time priority, so slices that run out together refresh in that order.
    std::vector<Level::iterator> spent;
    for (auto o = level.begin(); o != level.end(); ++o)
      if (o->displayed == 0)
        spent.push_back(o);
    for (const auto o : spent) {
      if (o->remaining == 0) {
        forget(o->handle);
        level.erase(o);
        continue;
      }
      o->displayed = std::min(o->display, o->remaining);
      o->entry = next_entry_++;
      o->stamp = RestingOrder::kRefreshed;
      for (auto *top : {&top_bid_, &top_ask_})
        if (*top == o->handle)
          top->reset();
      level.splice(level.end(), level, o);
    }
    if (level.empty())
      levels.erase(it);
  };
  resting_side == Side::Buy ? settle(bids_) : settle(asks_);
  dirty_.emplace_back(resting_side, price);
  return fills;
}

// Allocate and deplete one source level without splitting legal bundle quantities.
std::vector<Fill> OrderBook::consume(Side resting_side, Price price, Qty max_qty) {
  std::vector<Fill> fills;
  for (;;) {
    const auto orders = displayed_orders(resting_side, price);
    const auto allocations = allocate(orders, max_qty, allocation_, rules_.lot_step);
    if (allocations.empty())
      return fills;
    for (const Fill &f : apply(resting_side, price, allocations)) {
      max_qty -= f.qty;
      fills.push_back(f);
    }
  }
}

// Remove a live resting remainder; filled/terminal lost races remain no-ops.
std::vector<OrderHandle> OrderBook::maker_orders(unsigned maker) const {
  std::vector<OrderHandle> out;
  for (const auto &[handle, order] : index_)
    if (order->maker == maker)
      out.push_back(handle);
  std::sort(out.begin(), out.end());
  return out;
}

std::optional<Qty> OrderBook::cancel(OrderHandle handle) {
  const auto found = index_.find(handle);
  if (found == index_.end())
    return std::nullopt;
  const auto it = found->second;
  const Qty qty = it->remaining;
  const Price price = it->price;
  dirty_.emplace_back(it->side, price);
  forget(handle);
  if (it->side == Side::Buy) {
    auto lvl = bids_.find(price);
    lvl->second.erase(it);
    if (lvl->second.empty())
      bids_.erase(lvl);
  } else {
    auto lvl = asks_.find(price);
    lvl->second.erase(it);
    if (lvl->second.empty())
      asks_.erase(lvl);
  }
  return qty;
}

// Drain accumulated public book/trade changes once at an event boundary.
BookChanges OrderBook::take_changes() {
  BookChanges out;
  std::sort(dirty_.begin(), dirty_.end());
  dirty_.erase(std::unique(dirty_.begin(), dirty_.end()), dirty_.end());
  for (const auto &[side, price] : dirty_) {
    LevelState state{side, price, 0, 0};
    const Level *level = nullptr;
    if (side == Side::Buy) {
      if (auto it = bids_.find(price); it != bids_.end())
        level = &it->second;
    } else if (auto it = asks_.find(price); it != asks_.end())
      level = &it->second;
    if (level)
      for (const auto &o : *level) {
        state.qty += o.displayed;
        ++state.orders;
      }
    out.levels.push_back(state);
  }
  out.trades = std::move(trades_);
  dirty_.clear();
  trades_.clear();
  return out;
}

// Return displayed depth while keeping reserve quantity private to matching.
std::vector<LevelState> OrderBook::levels() const {
  std::vector<LevelState> out;
  auto add = [&out](Side side, Price price, const Level &level) {
    LevelState state{side, price, 0, 0};
    for (const auto &o : level) {
      state.qty += o.displayed;
      ++state.orders;
    }
    out.push_back(state);
  };
  for (const auto &[price, level] : bids_)
    add(Side::Buy, price, level);
  for (const auto &[price, level] : asks_)
    add(Side::Sell, price, level);
  return out;
}

// Read the retained remainder of a live handle, including its hidden reserve.
std::optional<Qty> OrderBook::remaining(OrderHandle handle) const {
  const auto it = index_.find(handle);
  if (it == index_.end())
    return std::nullopt;
  return it->second->remaining;
}

// Read the best displayed bid without treating absent depth as liquidity.
std::optional<Price> OrderBook::best_bid() const { return best(bids_); }
// Read the best displayed ask without treating absent depth as liquidity.
std::optional<Price> OrderBook::best_ask() const { return best(asks_); }

// Match the validated aggressor against eligible displayed source levels in price order.
Qty OrderBook::sweep(Side side, Qty need, std::vector<std::pair<Price, Qty>> &out, Qty skip,
                     bool reserve, std::optional<Price> exclude) const {
  const auto walk = [&](const auto &levels) -> Qty {
    Qty best = 0;
    for (auto l = levels.begin(); l != levels.end() && need > 0; ++l) {
      if (exclude && l->first == *exclude)
        continue;
      Qty total = 0;
      for (const auto &o : l->second)
        total += reserve ? o.remaining : o.displayed;
      const Qty gone = std::min(skip, total);
      skip -= gone;
      if ((total -= gone) == 0)
        continue;
      best = best ? best : total;
      out.emplace_back(l->first, std::min(need, total));
      need -= out.back().second;
    }
    return need > 0 ? 0 : best;
  };
  return side == Side::Buy ? walk(bids_) : walk(asks_);
}

// Read displayed source capacity at one exact price without mutating orders.
Qty OrderBook::depth_at(Side side, Price price) const {
  return side == Side::Buy ? level_qty(bids_, price) : level_qty(asks_, price);
}

} // namespace marketlab

namespace marketlab {
// Copy all economic/priority state, rebuilding iterators into newly owned resting nodes.
OrderBook::OrderBook(const OrderBook &other)
    : rules_(other.rules_), handle_prefix_(other.handle_prefix_), allocation_(other.allocation_),
      top_bid_(other.top_bid_), top_ask_(other.top_ask_), bids_(other.bids_), asks_(other.asks_),
      dirty_(other.dirty_), trades_(other.trades_), last_trade_(other.last_trade_),
      next_handle_(other.next_handle_), next_entry_(other.next_entry_) {
  for (auto &[price, level] : bids_) {
    (void)price;
    for (auto it = level.begin(); it != level.end(); ++it)
      index_.emplace(it->handle, it);
  }
  for (auto &[price, level] : asks_) {
    (void)price;
    for (auto it = level.begin(); it != level.end(); ++it)
      index_.emplace(it->handle, it);
  }
}
// Strong-copy assignment cannot publish partially rebuilt handle indexes.
OrderBook &OrderBook::operator=(const OrderBook &other) {
  if (this != &other)
    *this = OrderBook(other);
  return *this;
}
} // namespace marketlab
