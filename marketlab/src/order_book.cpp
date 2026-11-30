#include "marketlab/order_book.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {
namespace {

// Consume opposite-side levels in price then entry order while they cross the limit.
template <class Levels, class Crosses>
void sweep(Levels& levels, Crosses crosses, Qty& left, std::vector<Fill>& fills,
           std::unordered_map<OrderHandle, OrderBook::Level::iterator>& index) {
    while (left > 0 && !levels.empty() && crosses(levels.begin()->first)) {
        OrderBook::Level& level = levels.begin()->second;
        while (left > 0 && !level.empty()) {
            OrderBook::RestingOrder& top = level.front();
            const Qty q = std::min(left, top.remaining);
            top.remaining -= q;
            left -= q;
            fills.push_back(Fill{top.handle, top.owner, top.price, q, top.remaining});
            if (top.remaining == 0) {
                index.erase(top.handle);
                level.pop_front();
            }
        }
        if (level.empty()) levels.erase(levels.begin());
    }
}

template <class Levels>
std::optional<Price> best(const Levels& levels) {
    if (levels.empty()) return std::nullopt;
    return levels.begin()->first;
}

template <class Levels>
Qty level_qty(const Levels& levels, Price price) {
    const auto it = levels.find(price);
    if (it == levels.end()) return 0;
    Qty total = 0;
    for (const auto& o : it->second) total += o.remaining;
    return total;
}

}  // namespace

OrderBook::OrderBook(InstrumentRules rules, std::uint64_t handle_prefix)
    : rules_(rules), handle_prefix_(handle_prefix) {
    if (handle_prefix >= (1ULL << 16)) throw std::invalid_argument("OrderBook: handle prefix above 16 bits");
    if (rules_.tick <= 0 || rules_.lot_step <= 0 || rules_.max_order_qty <= 0 ||
        rules_.min_price > rules_.max_price)
        throw std::invalid_argument("OrderBook: invalid instrument rules");
}

RejectReason OrderBook::validate(const OrderRequest& r) const {
    if (r.qty <= 0 || r.qty % rules_.lot_step != 0) return RejectReason::InvalidQuantity;
    if (r.qty > rules_.max_order_qty) return RejectReason::QuantityAboveMax;
    if (r.price % rules_.tick != 0) return RejectReason::InvalidPrice;  // also exact for negatives
    if (r.price < rules_.min_price || r.price > rules_.max_price)
        return RejectReason::PriceOutsideBand;
    return RejectReason::None;
}

MatchResult OrderBook::submit(const OrderRequest& r) {
    MatchResult result;
    result.reject = validate(r);
    if (!result.accepted()) return result;

    result.handle = allocate_handle();
    Qty left = r.qty;
    if (r.side == Side::Buy)
        sweep(asks_, [&](Price p) { return p <= r.price; }, left, result.fills, index_);
    else
        sweep(bids_, [&](Price p) { return p >= r.price; }, left, result.fills, index_);
    result.filled = r.qty - left;

    const Side passive = r.side == Side::Buy ? Side::Sell : Side::Buy;
    for (const Fill& f : result.fills) {
        dirty_.emplace_back(passive, f.price);
        if (!trades_.empty() && trades_.back().price == f.price && trades_.back().aggressor == r.side &&
            &f != &result.fills.front()) {
            trades_.back().qty += f.qty;
            ++trades_.back().orders;
        } else {
            trades_.push_back(TradePrint{r.side, f.price, f.qty, 1});
        }
    }

    if (left == 0) return result;
    if (r.tif == Tif::Ioc) {
        result.cancelled = left;
        return result;
    }
    rest(result.handle, r.owner, r.side, r.price, left);
    result.rested = left;
    return result;
}

void OrderBook::rest(OrderHandle handle, std::uint32_t owner, Side side, Price price, Qty qty) {
    Level& level = side == Side::Buy ? bids_[price] : asks_[price];
    index_.emplace(handle, level.insert(level.end(), RestingOrder{handle, owner, side, price, qty, next_entry_++}));
    dirty_.emplace_back(side, price);
}

std::vector<Fill> OrderBook::consume(Side resting_side, Price price, Qty max_qty) {
    std::vector<Fill> fills;
    auto take = [&](auto& levels) {
        const auto it = levels.find(price);
        if (it == levels.end()) return;
        Qty left = max_qty;
        Level& level = it->second;
        while (left > 0 && !level.empty()) {
            RestingOrder& top = level.front();
            const Qty q = std::min(left, top.remaining);
            top.remaining -= q;
            left -= q;
            fills.push_back(Fill{top.handle, top.owner, top.price, q, top.remaining});
            if (top.remaining == 0) {
                index_.erase(top.handle);
                level.pop_front();
            }
        }
        if (level.empty()) levels.erase(it);
        dirty_.emplace_back(resting_side, price);
    };
    if (resting_side == Side::Buy) take(bids_); else take(asks_);
    return fills;
}

std::optional<Qty> OrderBook::cancel(OrderHandle handle) {
    const auto found = index_.find(handle);
    if (found == index_.end()) return std::nullopt;
    const auto it = found->second;
    const Qty qty = it->remaining;
    const Price price = it->price;
    dirty_.emplace_back(it->side, price);
    index_.erase(found);
    if (it->side == Side::Buy) {
        auto lvl = bids_.find(price);
        lvl->second.erase(it);
        if (lvl->second.empty()) bids_.erase(lvl);
    } else {
        auto lvl = asks_.find(price);
        lvl->second.erase(it);
        if (lvl->second.empty()) asks_.erase(lvl);
    }
    return qty;
}

BookChanges OrderBook::take_changes() {
    BookChanges out;
    std::sort(dirty_.begin(), dirty_.end());
    dirty_.erase(std::unique(dirty_.begin(), dirty_.end()), dirty_.end());
    for (const auto& [side, price] : dirty_) {
        LevelState state{side, price, 0, 0};
        const Level* level = nullptr;
        if (side == Side::Buy) { if (auto it = bids_.find(price); it != bids_.end()) level = &it->second; }
        else if (auto it = asks_.find(price); it != asks_.end()) level = &it->second;
        if (level)
            for (const auto& o : *level) { state.qty += o.remaining; ++state.orders; }
        out.levels.push_back(state);
    }
    out.trades = std::move(trades_);
    dirty_.clear();
    trades_.clear();
    return out;
}

std::vector<LevelState> OrderBook::levels() const {
    std::vector<LevelState> out;
    auto add = [&out](Side side, Price price, const Level& level) {
        LevelState state{side, price, 0, 0};
        for (const auto& o : level) { state.qty += o.remaining; ++state.orders; }
        out.push_back(state);
    };
    for (const auto& [price, level] : bids_) add(Side::Buy, price, level);
    for (const auto& [price, level] : asks_) add(Side::Sell, price, level);
    return out;
}

std::optional<Qty> OrderBook::remaining(OrderHandle handle) const {
    const auto it = index_.find(handle);
    if (it == index_.end()) return std::nullopt;
    return it->second->remaining;
}

std::optional<Price> OrderBook::best_bid() const { return best(bids_); }
std::optional<Price> OrderBook::best_ask() const { return best(asks_); }

Qty OrderBook::depth_at(Side side, Price price) const {
    return side == Side::Buy ? level_qty(bids_, price) : level_qty(asks_, price);
}

}  // namespace marketlab
