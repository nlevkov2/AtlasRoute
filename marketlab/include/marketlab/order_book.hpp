#pragma once
#include "marketlab/allocation.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

namespace marketlab {

using Price = std::int64_t;        // signed scaled integer; negative prices are legal (spec §9.3)
using Qty = std::int64_t;          // whole lots; never floating point
using OrderHandle = std::uint64_t; // stable book-assigned handle; gateway maps client IDs to it

enum class Side : std::uint8_t { Buy, Sell };
enum class Tif : std::uint8_t { Day, Ioc };

enum class RejectReason : std::uint8_t {
  None,
  InvalidQuantity, // <= 0 or not a lot-step multiple
  QuantityAboveMax,
  InvalidPrice, // not on the tick grid
  PriceOutsideBand,
  NotOpen, // trading state; decided by SegmentEngine, never by a book alone
};

struct InstrumentRules {
  Price tick;
  Qty lot_step;
  Qty max_order_qty;
  Price min_price; // price guard band, inclusive
  Price max_price;
};

struct OrderRequest {
  std::uint32_t owner;
  Side side;
  Price price;
  Qty qty;
  Tif tif;
};

struct Fill {
  OrderHandle resting;
  std::uint32_t resting_owner;
  Price price; // trade at the resting order's price
  Qty qty;
  Qty resting_left; // resting order's remaining quantity after this fill
};

// Aggregate state of one price level after a change; qty 0 means the level is gone.
struct LevelState {
  Side side;
  Price price;
  Qty qty;
  std::uint32_t orders;
};

// One public trade print per price within an event (aggressor side, total qty, resting orders hit).
struct TradePrint {
  Side aggressor;
  Price price;
  Qty qty;
  std::uint32_t orders;
};

// Everything that changed in the book since the last take_changes(), for market data (spec §9.7).
struct BookChanges {
  std::vector<LevelState> levels; // final state of each touched level, sorted by (side, price)
  std::vector<TradePrint> trades; // in execution order
  bool empty() const { return levels.empty() && trades.empty(); }
};

struct MatchResult {
  RejectReason reject = RejectReason::None;
  OrderHandle handle = 0;  // 0 when rejected
  std::vector<Fill> fills; // in execution order
  Qty filled = 0;
  Qty rested = 0;    // DAY remainder now on the book
  Qty cancelled = 0; // IOC remainder; terminal, never left resting

  bool accepted() const { return reject == RejectReason::None; }
};

// Order-level single-instrument book (spec §9.4). Each price level is allocated by the book's
// AllocationProfile (F = FIFO by default). TOP: the order that betters its side's best price (or
// opens an empty side) becomes that side's TOP order; it loses TOP when filled, cancelled, or
// another order betters the market. Single owner thread.
// shortcut: no display/iceberg quantity (no participant can submit one yet), so displayed size =
// remaining size; add it with the wire field and refresh-priority rules.
class OrderBook {
public:
  // Handles are (handle_prefix << 48) | counter, so books sharing a segment never collide.
  explicit OrderBook(InstrumentRules rules, std::uint64_t handle_prefix = 0,
                     AllocationProfile allocation = AllocationProfile::F());

  // Direct-only matching against this book (no implied sources).
  MatchResult submit(const OrderRequest &request);

  // Primitives for a multi-book matching engine. They record level changes for market data;
  // trade prints are added explicitly with print_trade().
  RejectReason validate(const OrderRequest &request) const;
  OrderHandle allocate_handle() { return (handle_prefix_ << 48) | next_handle_++; }
  // Consume up to max_qty from one price level on `resting_side`, allocated by the profile.
  std::vector<Fill> consume(Side resting_side, Price price, Qty max_qty);
  void rest(OrderHandle handle, std::uint32_t owner, Side side, Price price, Qty qty);
  void print_trade(const TradePrint &print) {
    trades_.push_back(print);
    last_trade_ = print.price;
  }
  std::optional<Price> last_trade() const { return last_trade_; }

  // Returns the cancelled remaining quantity, or nullopt if the order is not resting.
  std::optional<Qty> cancel(OrderHandle handle);

  // Remaining quantity of a resting order, or nullopt once it is filled or cancelled.
  std::optional<Qty> remaining(OrderHandle handle) const;

  // Drain the changes since the last call. Call at each complete exchange-event boundary.
  BookChanges take_changes();
  bool has_changes() const { return !dirty_.empty() || !trades_.empty(); }
  std::vector<LevelState> levels() const; // full depth: bids best-first, then asks best-first

  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  Qty depth_at(Side side, Price price) const; // aggregate MBP quantity at one level
  // Append the best levels holding `need` lots, best first, as if `skip` lots were already gone.
  // Returns what is left of the first of those levels, or 0 when the side is too thin.
  Qty sweep(Side side, Qty need, std::vector<std::pair<Price, Qty>> &out, Qty skip = 0) const;
  std::size_t resting_orders() const { return index_.size(); }
  const InstrumentRules &rules() const { return rules_; }
  const AllocationProfile &allocation() const { return allocation_; }
  std::optional<OrderHandle> top_order(Side side) const;

  struct RestingOrder {
    OrderHandle handle;
    std::uint32_t owner;
    Side side;
    Price price;
    Qty remaining;
    std::uint64_t entry; // priority ordinal; new liquidity always gets a new one
    Qty top_used = 0;    // quantity received from the TOP stage
  };
  using Level = std::list<RestingOrder>;

private:
  void forget(OrderHandle handle); // drop index and TOP status of a departed order

  InstrumentRules rules_;
  std::uint64_t handle_prefix_;
  AllocationProfile allocation_;
  std::optional<OrderHandle> top_bid_, top_ask_;
  std::map<Price, Level, std::greater<Price>> bids_; // best (highest) first
  std::map<Price, Level> asks_;                      // best (lowest) first
  std::unordered_map<OrderHandle, Level::iterator> index_;
  std::vector<std::pair<Side, Price>> dirty_;
  std::vector<TradePrint> trades_;
  std::optional<Price> last_trade_;
  OrderHandle next_handle_ = 1;
  std::uint64_t next_entry_ = 0;
};

} // namespace marketlab
