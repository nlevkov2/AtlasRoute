#include "marketlab/order_book.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {
namespace {

template <class Levels> std::optional<Price> best(const Levels &levels) {
  if (levels.empty())
    return std::nullopt;
  return levels.begin()->first;
}

template <class Levels> Qty level_qty(const Levels &levels, Price price) {
  const auto it = levels.find(price);
  if (it == levels.end())
    return 0;
  Qty total = 0;
  for (const auto &o : it->second)
    total += o.remaining;
  return total;
}

} // namespace

OrderBook::OrderBook(InstrumentRules rules, std::uint64_t handle_prefix,
                     AllocationProfile allocation)
    : rules_(rules), handle_prefix_(handle_prefix), allocation_(allocation) {
  if (handle_prefix >= (1ULL << 16))
    throw std::invalid_argument("OrderBook: handle prefix above 16 bits");
  if (rules_.tick <= 0 || rules_.lot_step <= 0 || rules_.max_order_qty <= 0 ||
      rules_.min_price > rules_.max_price)
    throw std::invalid_argument("OrderBook: invalid instrument rules");
}

RejectReason OrderBook::validate(const OrderRequest &r) const {
  if (r.qty <= 0 || r.qty % rules_.lot_step != 0)
    return RejectReason::InvalidQuantity;
  if (r.qty > rules_.max_order_qty)
    return RejectReason::QuantityAboveMax;
  if (r.price % rules_.tick != 0)
    return RejectReason::InvalidPrice; // also exact for negatives
  if (r.price < rules_.min_price || r.price > rules_.max_price)
    return RejectReason::PriceOutsideBand;
  return RejectReason::None;
}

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
  rest(result.handle, r.owner, r.side, r.price, left);
  result.rested = left;
  return result;
}

std::optional<OrderHandle> OrderBook::top_order(Side side) const {
  return side == Side::Buy ? top_bid_ : top_ask_;
}

void OrderBook::forget(OrderHandle handle) {
  index_.erase(handle);
  if (top_bid_ == handle)
    top_bid_.reset();
  if (top_ask_ == handle)
    top_ask_.reset();
}

void OrderBook::rest(OrderHandle handle, std::uint32_t owner, Side side, Price price, Qty qty) {
  const auto current = side == Side::Buy ? best_bid() : best_ask();
  if (!current || (side == Side::Buy ? price > *current : price < *current))
    (side == Side::Buy ? top_bid_ : top_ask_) = handle; // betters the market
  Level &level = side == Side::Buy ? bids_[price] : asks_[price];
  index_.emplace(handle, level.insert(level.end(), RestingOrder{handle, owner, side, price, qty,
                                                                next_entry_++}));
  dirty_.emplace_back(side, price);
}

std::vector<Fill> OrderBook::consume(Side resting_side, Price price, Qty max_qty) {
  std::vector<Fill> fills;
  auto take = [&](auto &levels) {
    const auto it = levels.find(price);
    if (it == levels.end())
      return;
    Level &level = it->second;
    const auto top = top_order(resting_side);
    std::vector<AllocOrder> orders;
    std::vector<Level::iterator> where;
    for (auto o = level.begin(); o != level.end(); ++o) { // list order is time priority
      orders.push_back({o->handle, o->remaining, top == o->handle, o->top_used});
      where.push_back(o);
    }
    // One fill per order, in the order the stages first reached it.
    std::vector<std::pair<std::size_t, Qty>> per_order;
    for (const Allocation &a : allocate(orders, max_qty, allocation_, rules_.lot_step)) {
      const auto k = static_cast<std::size_t>(
          std::find_if(orders.begin(), orders.end(),
                       [&](const AllocOrder &o) { return o.handle == a.handle; }) -
          orders.begin());
      if (a.stage == AllocStage::Top)
        where[k]->top_used += a.qty;
      auto slot = std::find_if(per_order.begin(), per_order.end(),
                               [&](const auto &e) { return e.first == k; });
      if (slot == per_order.end())
        per_order.emplace_back(k, a.qty);
      else
        slot->second += a.qty;
    }
    for (const auto &[k, q] : per_order) {
      RestingOrder &o = *where[k];
      o.remaining -= q;
      fills.push_back(Fill{o.handle, o.owner, o.price, q, o.remaining});
    }
    for (const auto &[k, q] : per_order)
      if (where[k]->remaining == 0) {
        forget(where[k]->handle);
        level.erase(where[k]);
      }
    if (level.empty())
      levels.erase(it);
    dirty_.emplace_back(resting_side, price);
  };
  if (resting_side == Side::Buy)
    take(bids_);
  else
    take(asks_);
  return fills;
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
        state.qty += o.remaining;
        ++state.orders;
      }
    out.levels.push_back(state);
  }
  out.trades = std::move(trades_);
  dirty_.clear();
  trades_.clear();
  return out;
}

std::vector<LevelState> OrderBook::levels() const {
  std::vector<LevelState> out;
  auto add = [&out](Side side, Price price, const Level &level) {
    LevelState state{side, price, 0, 0};
    for (const auto &o : level) {
      state.qty += o.remaining;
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

std::optional<Qty> OrderBook::remaining(OrderHandle handle) const {
  const auto it = index_.find(handle);
  if (it == index_.end())
    return std::nullopt;
  return it->second->remaining;
}

std::optional<Price> OrderBook::best_bid() const { return best(bids_); }
std::optional<Price> OrderBook::best_ask() const { return best(asks_); }

Qty OrderBook::sweep(Side side, Qty need, std::vector<std::pair<Price, Qty>> &out, Qty skip) const {
  const auto walk = [&](const auto &levels) -> Qty {
    Qty best = 0;
    for (auto l = levels.begin(); l != levels.end() && need > 0; ++l) {
      Qty total = 0;
      for (const auto &o : l->second)
        total += o.remaining;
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

Qty OrderBook::depth_at(Side side, Price price) const {
  return side == Side::Buy ? level_qty(bids_, price) : level_qty(asks_, price);
}

} // namespace marketlab
