#pragma once
#include "marketlab/order_book.hpp"

#include <atlas/core/catalog.hpp>

#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace marketlab {

using atlas::TradingState;

// Signed leg of a strategy instrument, referencing an outright on the same segment.
struct Leg {
  std::uint32_t instrument;
  std::int32_t ratio;
};

struct EngineInstrument {
  std::uint32_t id;
  InstrumentRules rules;
  std::vector<Leg> legs; // empty = outright
  AllocationProfile allocation = AllocationProfile::F();
  // Strategy quote = sum(weight * leg price) / divisor. Empty weights: the leg ratios.
  std::vector<std::int32_t> weights = {};
  std::int32_t divisor = 1;
  bool implied_in = true;  // legs imply the strategy
  bool implied_out = true; // the strategy implies each leg; needs a quote proportional to its cash
  std::uint32_t rank = 0;  // strategy rank in the implied source comparator, lower first
  std::int64_t unit = 1;   // worth of one price unit, where books on a segment differ in scale
  bool split = false;      // off-tick fills of a leg implied from this strategy use two ticks
};

// One legal implied bundle delivering `quantum` target lots. sign +1: the aggressor buying the
// target lifts that source's offers; -1: it hits its bids. Selling the target reverses every sign.
struct Recipe {
  struct Source {
    std::size_t slot;
    int sign;
    Qty quantity;             // lots per bundle
    std::int64_t coefficient; // of each lot's price in the target quote, over `denominator`
  };
  struct Term {
    std::size_t source; // index into sources
    atlas::Rational coefficient;
  };
  // Depth 2 into a strategy only: what each leg costs, from the sources' average prices.
  struct Part {
    std::size_t slot;
    int sign;
    Qty quantity;
    std::vector<Term> price;
  };
  std::vector<Source> sources; // sorted by slot, each slot once
  std::int64_t denominator = 1;
  Qty quantum = 1;
  unsigned depth = 1;
  std::vector<Part> parts;
};

// What the aggressor received of one outright in an implied execution, at that source's economics.
struct LegFill {
  std::uint32_t instrument;
  Qty signed_qty;        // + bought, - sold
  atlas::Rational price; // in the book's scaled price units
};

struct Execution { // one aggressor execution
  Price price;     // direct: the trade price; implied: `exact` rounded outward to the target's tick
  Qty qty;
  bool implied;
  std::size_t recipe;        // index into recipes(target) when implied
  atlas::Rational exact{};   // target quote the sources actually give, in scaled price units
  std::vector<LegFill> legs; // implied strategies, and outrights split over adjacent ticks
};

struct RestingFill {
  std::uint32_t instrument;
  Side side; // the resting order's side
  Fill fill;
};

struct EngineResult {
  RejectReason reject = RejectReason::None;
  OrderHandle handle = 0;
  Qty filled = 0;
  Qty rested = 0;
  Qty cancelled = 0;
  std::vector<Execution> executions;      // aggressor side, in execution order
  std::vector<RestingFill> resting_fills; // every resting order consumed, any book
  bool accepted() const { return reject == RejectReason::None; }
};

// SIMULATOR_CAPACITY_EXCEEDED (spec §9.5): the configured universe is too large to examine in full.
// Never reported as missing liquidity.
class EngineCapacityError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// One market segment's matching engine (spec §9.4): owns every book on the segment and matches
// each incoming order as one transaction across them, using direct liquidity and implied routes
// discovered from its own books (never from a client's view).
//
// LAB policies (declared, not claimed CME behavior):
// - Native recipe universe, compiled and validated at construction. Depth 1: each strategy from its
//   legs (IN), and each leg from the strategy and its other legs (OUT). Depth 2: additionally, any
//   sources of a depth-1 recipe replaced by their own depth-1 recipes. Routes that come back to the
//   target or take both sides of one book are excluded. Depth 0: direct matching only.
// - A bundle is indivisible: it delivers `quantum` target lots or nothing, and may need several
//   price levels of one source.
// - Priority: best target price first, implied prices rounded outward to the target's tick; at an
//   equal price direct orders precede implied ones, and implied ones follow the comparator
//   (strategy-sourced after leg-only, strategy rank, first expiry, more legs first, last expiry,
//   instrument order, then depth). Recipes are stored in that order.
// - Sources are consumed bundle by bundle and prices recomputed, so one resting order is never
//   allocated to two routes. Every quote examines every recipe: there is no search budget.
// - The aggressor pays exactly what the sources cost (`exact`), never the rounded price.
// - A leg implied from a `split` strategy at an off-tick price fills at the two adjacent ticks,
//   when whole lots give exactly that price, and prints at both.
// - Every executed unit prints a trade on each book it touched (target at the rounded implied
//   price, sources at their own prices).
// Each source level is allocated by its own book's profile.
// - On a target whose profile is not direct-first, the best price is one pool: its displayed direct
//   orders, then one slice per implied recipe in comparator order. Each slice reserves its sources
//   before the next is sized, so slices never overlap. The pool is allocated by the profile's
//   stages (implied slices get no TOP or LMM share), unused reservations lapse, and the next pass
//   starts from the resulting books. A lapsed reservation can let a later slice fill better than
//   the pool's price.
// - Native matching uses reserve quantity behind each displayed level; published depth does not.
class SegmentEngine {
public:
  static constexpr std::size_t kMaxRecipes = 16'384;

  // `reverse_ties`: the opposite implied comparator order, to measure how much that choice matters.
  explicit SegmentEngine(std::vector<EngineInstrument> instruments, unsigned depth = 1,
                         bool reverse_ties = false);
  SegmentEngine(const SegmentEngine &) = delete;
  SegmentEngine &operator=(const SegmentEngine &) = delete;

  bool has(std::uint32_t instrument) const;
  OrderBook &book(std::uint32_t instrument);
  const OrderBook &book(std::uint32_t instrument) const;
  const std::vector<Recipe> &recipes(std::uint32_t instrument) const;
  std::vector<std::uint32_t> instruments() const;

  EngineResult submit(std::uint32_t instrument, const OrderRequest &request);
  std::optional<Qty> cancel(OrderHandle handle); // any book on the segment

  // Instruments start OPEN. Only OPEN instruments match, as a target or as an implied source.
  // Resting orders survive a state change and can still be cancelled (LAB policy).
  // Reopening may leave resting orders crossed with implied liquidity that moved meanwhile.
  // Side-effect trading, LAB_REOPEN_V1: the reopened instrument, then each strategy on it, bids
  // before offers: the best resting order trades as the aggressor against implied routes only, at
  // their price, so the improvement is its own. It repeats until the best level has nothing left to
  // trade.
  TradingState state(std::uint32_t instrument) const;
  void set_state(std::uint32_t instrument, TradingState state);

  // Best price an aggressor on `aggressor` side could execute at right now, direct or implied.
  // `qty`: ignore routes whose indivisible bundle is larger.
  std::optional<Price> best_executable(std::uint32_t instrument, Side aggressor,
                                       Qty qty = std::numeric_limits<Qty>::max()) const;
  // Implied liquidity an aggressor could take through `recipes` (indexes into recipes(instrument)),
  // best price first, at most `levels` prices. Computed on a scratch copy, so quantity shared by
  // several routes is counted once and no book changes.
  std::vector<std::pair<Price, Qty>> implied_depth(std::uint32_t instrument, Side aggressor,
                                                   const std::vector<std::size_t> &recipes,
                                                   std::size_t levels) const;
  // Exposure vector over the segment's outrights (index = outright order of declaration).
  const std::vector<std::int64_t> &exposure(std::uint32_t instrument) const;

private:
  struct Slot {
    EngineInstrument spec;
    std::vector<std::int64_t> exposure;
    OrderBook book;
    std::vector<Recipe> recipes;
    TradingState state = TradingState::open;
  };
  struct Quote {
    Price price;
    bool implied;
    std::size_t recipe;
  };
  using Slices = std::vector<std::pair<Price, Qty>>; // best level first
  struct Bundle {
    std::vector<Slices> slices; // by source, for one bundle
    Price price;                // rounded outward
    atlas::Rational exact;
    Qty repeat; // bundles available at exactly these prices
  };

  std::size_t slot_of(std::uint32_t instrument) const;
  void compile_depth_one();
  void compile_depth_two();
  void check_and_order(std::size_t target, const std::vector<std::size_t> &outrights);
  std::optional<Quote> best_quote(std::size_t target, Side aggressor, Qty qty,
                                  bool direct = true) const;
  void uncross(std::size_t target);
  // `take(slot, resting side, need, slices)` fills the slices and returns the best level's whole
  // quantity, or 0 when `need` lots are not there.
  template <class Take>
  bool price_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Take &&take,
                    Bundle &out) const;
  bool book_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Bundle &out) const;

  // Execute whole bundles of one recipe, at most `lots` target lots, at the books' current prices;
  // `once` stops when those prices change. Returns the target lots filled.
  struct Transaction;
  Qty execute(std::size_t target, std::size_t recipe, Side aggressor, Qty lots, Transaction &tx,
              bool once = false);
  Qty execute_direct(std::size_t target, Side aggressor, const std::vector<Fill> &fills,
                     Transaction &tx);
  Qty execute_pool(std::size_t target, Side aggressor, Price price, Qty left, Transaction &tx);

  std::vector<Slot> slots_;
};

} // namespace marketlab
