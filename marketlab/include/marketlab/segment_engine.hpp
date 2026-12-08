// Multi-book LAB matching, implied route compilation and prospective transactions.
// Scratch execution preserves source ownership and complete-event publication until
// the gateway validates all financial prices, postings and serialized groups.
#pragma once
#include "marketlab/order_book.hpp"

#include <atlas/core/catalog.hpp>

#include <functional>
#include <limits>
#include <map>
#include <memory>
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
  bool round_out_improvement =
      false; // v2 SP OUT improves the source strategy when the target rounds
  bool enforce_makers = false;
  std::vector<std::uint16_t> lmm_ids = {};
  // Option strategies: routes into and out of this strategy match only while it is active
  // (set_active), and never feed a depth-2 route.
  bool gated = false;
  // A resting level at this price is no implied source (cabinet price).
  std::optional<Price> cabinet = {};
  // Quote protection of LMM orders resting here (spec §9.4), 0 for none: after this many implied
  // executions of a maker's quotes, or this much net position from them, the maker's quotes on
  // every protected book of the segment are cancelled at the end of the event and it starts over.
  std::uint32_t protection_executions = 0;
  Qty protection_position = 0;
  // A resting remainder smaller than this is cancelled once a fill leaves it (FX spot), 0: never.
  Qty residual_cancel = 0;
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
    atlas::Rational constant{}; // numerator-independent frozen anchor in this leg's book units
  };
  std::vector<Source> sources; // sorted by slot, each slot once
  std::int64_t denominator = 1;
  Qty quantum = 1;
  unsigned depth = 1;
  std::vector<Part> parts;
  std::uint32_t allocation_policy = 0;
  std::size_t gate = kNoGate; // slot of the gated strategy this route goes through
  // FX triangle (spec §9.4), LAB reading: spot quotes the pair's OTC convention (quote currency
  // per base unit) and trades base units. The link quotes the futures-spot basis in that same
  // convention, future minus spot, and trades contracts like the future. An inverted pair's future
  // quotes the inverse rate, so buying it sells the OTC rate. Each book is implied from the other
  // two, one whole contract at a time: future = spot + link, spot = future - link, link = future -
  // spot. Sources: the future (link when the future is the target) first, then the third book.
  // One hop only, never chained.
  struct Fx {
    enum class Role : std::uint8_t { future, spot, link };
    Role target;
    bool inverted; // the future quotes 1 / the OTC rate
    Qty size;      // contract size, in the future's currency
    Price one;     // 1.0 in scaled price units
  };
  std::optional<Fx> fx = {};
  static constexpr std::size_t kNoGate = static_cast<std::size_t>(-1);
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
  std::uint32_t allocation_policy = 0;
  Qty fx_contracts = 0; // FX triangle: whole contracts behind `qty`, which is rounded up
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
  std::vector<Execution> executions;         // aggressor side, in execution order
  std::vector<RestingFill> resting_fills;    // every resting order consumed, any book
  std::vector<unsigned> protected_makers;    // LMMs whose quotes this event's protection removed
  std::vector<OrderHandle> residual_cancels; // resting remainders under their book's threshold
  // Report structural matching admission without implying a complete economic fill.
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
  // Prevent copying an owner whose transports, accounts or iterators have stable identity.
  SegmentEngine(const SegmentEngine &) = delete;
  // Prevent copying an owner whose transports, accounts or iterators have stable identity.
  SegmentEngine &operator=(const SegmentEngine &) = delete;

  // Test selected book ownership without silently constructing an unsupported market.
  bool has(std::uint32_t instrument) const;
  // Resolve a selected book whose stable address is retained by publishers.
  OrderBook &book(std::uint32_t instrument);
  // Resolve a selected book whose stable address is retained by publishers.
  const OrderBook &book(std::uint32_t instrument) const;
  // Read the immutable ordered resource recipes compiled for this target.
  const std::vector<Recipe> &recipes(std::uint32_t instrument) const;
  // Divisor of the instrument's quote: one quote unit is this many price units of cash per lot.
  std::int32_t divisor(std::uint32_t instrument) const {
    return slots_[slot_of(instrument)].spec.divisor;
  }
  // Return the selected instrument IDs in deterministic owner order.
  std::vector<std::uint32_t> instruments() const;

  // Count owned resting orders across this endpoint for aggregate admission.
  std::size_t resting_orders() const;
  // Validate a proposed resting count before installing any source/target book.
  std::function<void(std::size_t)> admit_resting;
  // Validate a complete staged synthetic-participant match before installing its books.
  std::function<void(std::uint32_t, const OrderRequest &, const EngineResult &)> before_commit;
  // Submit one order, using the configured precommit financial validator when present.
  EngineResult submit(std::uint32_t instrument, const OrderRequest &request);
  // Execute on independent resting nodes; the live owner changes only after install().
  std::pair<std::unique_ptr<SegmentEngine>, EngineResult>
  // Return isolated prospective books and execution facts for precommit validation.
  stage_submit(std::uint32_t instrument, const OrderRequest &request) const;
  // Install a validated scratch result, preserving every publisher's book address.
  void install(SegmentEngine &&staged);
  // Compile the explicit depth-one BF from two directly resting calendar books.
  void add_calendar_recipe(std::uint32_t target, std::uint32_t first, std::uint32_t second,
                           Price frozen_front, std::uint32_t allocation_policy = 0);
  // Add the FX triangle route of `target` from the pair's other two books (see Recipe::Fx). It
  // follows every route compiled before it, so a calendar-derived futures alternative comes first
  // at an equal price. The target must be direct-first.
  // Link-spread improvement: when the future or spot target rounds to its tick and the link at the
  // rounded price is an exact link tick, the aggressor pays the rounded price and the link source
  // fills at that improved price. Otherwise the aggressor pays the exact price.
  void add_fx_route(std::uint32_t target, std::uint32_t future, std::uint32_t spot,
                    std::uint32_t link, const Recipe::Fx &fx, std::uint32_t allocation_policy = 0);
  // Base units of `contracts` whole contracts at OTC rate `rate` (scaled), rounded up.
  static Qty fx_units(const Recipe::Fx &fx, Qty contracts, const atlas::Rational &rate);
  // The most whole contracts whose base units fit in `units` at OTC rate `rate`.
  static Qty fx_contracts(const Recipe::Fx &fx, Qty units, const atlas::Rational &rate);
  // Remove a live resting remainder; filled/terminal lost races remain no-ops.
  std::optional<Qty> cancel(OrderHandle handle); // any book on the segment

  // Instruments start OPEN. Only OPEN instruments match, as a target or as an implied source.
  // Resting orders survive a state change and can still be cancelled (LAB policy).
  // Reopening may leave resting orders crossed with implied liquidity that moved meanwhile.
  // Side-effect trading, LAB_REOPEN_V1: the reopened instrument, then each strategy on it, bids
  // before offers: the best resting order trades as the aggressor against implied routes only, at
  // their price, so the improvement is its own. It repeats until the best level has nothing left to
  // trade.
  TradingState state(std::uint32_t instrument) const;
  // Apply a normalized state transition and perform the declared reopen uncrossing.
  void set_state(std::uint32_t instrument, TradingState state);

  // Implied matching through a gated strategy (spec §9.4 option activation). Gated strategies
  // start inactive. Activating one trades the resting orders its implied liquidity now crosses,
  // as reopening does.
  bool gated(std::uint32_t instrument) const;
  bool active(std::uint32_t instrument) const;
  void set_active(std::uint32_t instrument, bool active);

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
  struct CloneTag {};
  // Clone compiled routes without reinterpreting configuration or sharing resting nodes.
  SegmentEngine(CloneTag, const SegmentEngine &other)
      : slots_(other.slots_), protection_(other.protection_), arrivals_(other.arrivals_),
        reverse_ties_(other.reverse_ties_) {}
  struct Slot {
    EngineInstrument spec;
    std::vector<std::int64_t> exposure;
    OrderBook book;
    std::vector<Recipe> recipes;
    TradingState state = TradingState::open;
    bool active = false; // gated strategies only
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
    Qty repeat;                   // bundles available at exactly these prices
    Qty quantum;                  // target lots of one bundle
    std::optional<Price> fx_link; // FX: the link source's improved price
  };

  // Resolve one selected book owner or reject an unsupported instrument.
  std::size_t slot_of(std::uint32_t instrument) const;
  // Compile the complete admitted first-depth recipe universe without search truncation.
  void compile_depth_one();
  // Compose bounded second-depth recipes without cyclic/shared-resource routes.
  void compile_depth_two();
  // Prove compiled resource ownership and apply the declared deterministic comparator.
  void check_and_order(std::size_t target, const std::vector<std::size_t> &outrights);
  // Inspect the best available recipe price without consuming source resources.
  std::optional<Quote> best_quote(std::size_t target, Side aggressor, Qty qty,
                                  bool direct = true) const;
  // Arrival stamp of the latest resting order one bundle would consume.
  std::uint64_t older(const Recipe &recipe, const Bundle &bundle, Side aggressor) const;
  // Resolve crossed resting interest through the declared reopen policy.
  void uncross(std::size_t target);
  // `take(slot, resting side, need, slices)` fills the slices and returns the best level's whole
  // quantity, or 0 when `need` lots are not there.
  template <class Take>
  bool price_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Take &&take,
                    Bundle &out) const;
  // The FX triangle part of price_bundle.
  template <class Take>
  bool fx_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Take &&take,
                 Bundle &out) const;
  // Prove a complete legal source bundle exists before any source depletion.
  bool book_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Bundle &out) const;

  // Execute whole bundles of one recipe, at most `lots` target lots, at the books' current prices;
  // `once` stops when those prices change. Returns the target lots filled.
  struct Transaction;
  // Deplete one previously proven complete bundle and retain exact source economics.
  Qty execute(std::size_t target, std::size_t recipe, Side aggressor, Qty lots, Transaction &tx,
              bool once = false);
  // Apply direct price-level allocation and append conserved native execution facts.
  Qty execute_direct(std::size_t target, Side aggressor, const std::vector<Fill> &fills,
                     Transaction &tx);
  // Allocate a same-price direct/implied pool without double-consuming shared origins.
  Qty execute_pool(std::size_t target, Side aggressor, Price price, Qty left, Transaction &tx);

  // Convert whole contracts of one FX route at the source's best level.
  Qty execute_fx(std::size_t target, std::size_t recipe, Side aggressor, Qty lots, Transaction &tx);
  // Restamp refreshed display slices, and cancel resting remainders that this event's fills left
  // under their book's threshold.
  void cancel_residuals(Transaction &tx);
  // Count the event's implied executions of protected quotes and remove a maker at its limit.
  void protect(Transaction &tx);
  struct Protection {
    std::uint32_t executions = 0;
    Qty net = 0;
  };

  std::vector<Slot> slots_;
  std::map<unsigned, Protection> protection_; // by LMM number
  std::uint64_t arrivals_ = 0;                // stamp of the latest resting order, any book
  bool reverse_ties_ = false; // recipes added after construction keep the same order
};

} // namespace marketlab
