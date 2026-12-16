// Single-owner order books and their public change buffers. Scratch copies rebuild
// iterator indexes so financial preflight cannot consume live resting resources.
// Installation moves owned nodes while preserving the public OrderBook object's address.
#pragma once
#include "marketlab/allocation.hpp"

#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <span>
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

// One band of a variable tick table: prices in [lower, upper) are multiples of `step`. The last
// band also holds its upper bound.
struct TickBand {
  Price lower, upper, step;
};

struct InstrumentRules {
  Price tick; // the first band's step when `bands` is set
  Qty lot_step;
  Qty max_order_qty;
  Price min_price; // price guard band, inclusive
  Price max_price;
  std::vector<TickBand> bands = {}; // ascending and adjoining; empty: `tick` everywhere
  // Tick of the grid a price belongs to.
  Price tick_at(Price price) const {
    for (const TickBand &b : bands)
      if (price < b.upper)
        return b.step;
    return bands.empty() ? tick : bands.back().step;
  }
};

struct OrderRequest {
  std::uint32_t owner;
  Side side;
  Price price;
  Qty qty;
  Tif tif;
  Qty display = 0;    // largest displayed slice of a resting remainder; 0 shows everything
  unsigned maker = 0; // LMM number of the owner, 0 for none
};

struct Fill {
  OrderHandle resting;
  std::uint32_t resting_owner;
  Price price; // trade at the resting order's price
  Qty qty;
  Qty resting_left;   // resting order's remaining quantity after this fill
  unsigned maker = 0; // LMM number of the resting order, 0 for none
};

// Aggregate displayed state of one price level after a change; qty 0 means the level is gone.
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
  // Test whether a complete-event change buffer contains any pending public contribution.
  bool empty() const { return levels.empty() && trades.empty(); }
};

struct MatchResult {
  RejectReason reject = RejectReason::None;
  OrderHandle handle = 0;  // 0 when rejected
  std::vector<Fill> fills; // in execution order
  Qty filled = 0;
  Qty rested = 0;    // DAY remainder now on the book
  Qty cancelled = 0; // IOC remainder; terminal, never left resting

  // Report structural matching admission without implying a complete economic fill.
  bool accepted() const { return reject == RejectReason::None; }
};

// Order-level single-instrument book (spec §9.4). Each price level is allocated by the book's
// AllocationProfile (F = FIFO by default). TOP: the order that betters its side's best price (or
// opens an empty side) becomes that side's TOP order; it loses TOP when filled, cancelled, or
// another order betters the market. Single owner thread.
//
// An order with a display quantity shows one slice at a time. When the slice is gone the next one
// joins the back of its level without TOP status, after everything displayed there has traded.
// Reserve quantity can be traded but is never published. The LAB wire has no display field, so only
// background and scripted participants use it.
class OrderBook {
public:
  // Handles are (handle_prefix << 48) | counter, so books sharing a segment never collide.
  explicit OrderBook(InstrumentRules rules, std::uint64_t handle_prefix = 0,
                     AllocationProfile allocation = AllocationProfile::F());

  // Clone resting nodes and rebuild every handle iterator for isolated preflight.
  OrderBook(const OrderBook &other);
  // Replace owned state with a validated scratch copy, preserving this object's address.
  OrderBook &operator=(const OrderBook &other);
  // Transfer owned nodes and their stable list iterators after a validated commit.
  OrderBook(OrderBook &&) noexcept = default;
  // Install staged state without invalidating publisher pointers to this book object.
  OrderBook &operator=(OrderBook &&) noexcept = default;

  // Direct-only matching against this book (no implied sources).
  MatchResult submit(const OrderRequest &request);

  // Primitives for a multi-book matching engine. They record level changes for market data;
  // trade prints are added explicitly with print_trade().
  RejectReason validate(const OrderRequest &request) const;
  // Allocate a book-scoped handle without borrowing another book namespace.
  OrderHandle allocate_handle() { return (handle_prefix_ << 48) | next_handle_++; }
  // Consume up to max_qty from one price level on `resting_side`, allocated by the profile, taking
  // refreshed slices while quantity is left.
  std::vector<Fill> consume(Side resting_side, Price price, Qty max_qty);
  // The displayed orders of one level in time priority, and the fills of one allocation of them.
  std::vector<AllocOrder> displayed_orders(Side side, Price price) const;
  // Apply ordered fault settings only to subsequently admitted transport work.
  std::vector<Fill> apply(Side resting_side, Price price, std::span<const Allocation> allocations);
  // Retain the unfilled DAY remainder and its displayed/TOP/arrival ownership.
  // `stamp`: the owner's arrival ordinal across its books, for ranking against other books.
  void rest(OrderHandle handle, std::uint32_t owner, Side side, Price price, Qty qty,
            Qty display = 0, unsigned maker = 0, std::uint64_t stamp = 0);
  // Give a resting order whose display slice was refreshed since its last stamp a new one.
  // Returns whether it was.
  bool renew(OrderHandle handle, std::uint64_t stamp);
  // Latest arrival stamp among the orders that fill the first `qty` lots at one price.
  std::uint64_t stamp_through(Side side, Price price, Qty qty) const;
  // Retain one authoritative public trade contribution for the next complete event.
  void print_trade(const TradePrint &print) {
    trades_.push_back(print);
    last_trade_ = print.price;
  }
  // Read the authoritative last trade used by the fund fallback valuation.
  std::optional<Price> last_trade() const { return last_trade_; }

  // Returns the cancelled remaining quantity, or nullopt if the order is not resting.
  std::optional<Qty> cancel(OrderHandle handle);

  // Resting orders of one LMM, in handle order.
  std::vector<OrderHandle> maker_orders(unsigned maker) const;

  // Remaining quantity of a resting order, reserve included, or nullopt once it is filled or
  // cancelled.
  std::optional<Qty> remaining(OrderHandle handle) const;

  // Drain the changes since the last call. Call at each complete exchange-event boundary.
  BookChanges take_changes();
  // Test whether the next complete event has visible changes to publish.
  bool has_changes() const { return !dirty_.empty() || !trades_.empty(); }
  std::vector<LevelState>
  // Read displayed levels while retaining hidden reserve in the matching owner.
  levels() const; // full displayed depth: bids best-first, then asks best-first

  // Read the best displayed bid without treating absent depth as liquidity.
  std::optional<Price> best_bid() const;
  // Read the best displayed ask without treating absent depth as liquidity.
  std::optional<Price> best_ask() const;
  // Read displayed source capacity at one exact price without mutating orders.
  Qty depth_at(Side side, Price price) const; // displayed MBP quantity at one level
  // Append the best levels holding `need` lots, best first, as if `skip` lots were already gone.
  // Returns what is left of the first of those levels, or 0 when the side is too thin.
  // `reserve`: count hidden quantity, which is behind everything displayed at its price.
  // `exclude`: a price level that is left out altogether (a cabinet price as an implied source).
  Qty sweep(Side side, Qty need, std::vector<std::pair<Price, Qty>> &out, Qty skip = 0,
            bool reserve = true, std::optional<Price> exclude = {}) const;
  // Count live handles once, including orders with hidden reserve quantity.
  std::size_t resting_orders() const { return index_.size(); }
  // Read immutable tick/quantity/guard constraints applied before book mutation.
  const InstrumentRules &rules() const { return rules_; }
  // Read the effective allocation-stage profile used by this book.
  const AllocationProfile &allocation() const { return allocation_; }
  // Read lifetime TOP identity without granting rights to an implied resource.
  std::optional<OrderHandle> top_order(Side side) const;

  struct RestingOrder {
    OrderHandle handle;
    std::uint32_t owner;
    Side side;
    Price price;
    Qty remaining;
    std::uint64_t entry;     // priority ordinal; new liquidity always gets a new one
    Qty displayed = 0;       // of `remaining`; the rest is reserve
    Qty display = 0;         // slice size, 0 for a fully displayed order
    unsigned maker = 0;      // LMM number
    Qty top_used = 0;        // quantity received from the TOP stage
    std::uint64_t stamp = 0; // arrival ordinal across the owner's books
    static constexpr std::uint64_t kRefreshed = ~0ULL; // awaiting renew()
  };
  using Level = std::list<RestingOrder>;

private:
  // Remove a consumed handle and any associated lifetime TOP identity.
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
