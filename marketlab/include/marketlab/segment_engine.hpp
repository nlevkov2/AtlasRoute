#pragma once
#include "marketlab/order_book.hpp"

#include <atlas/core/catalog.hpp>

#include <array>
#include <optional>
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
};

// First-generation implied route for acquiring the target's exposure vector from two resting
// sources. sign +1: the aggressor lifts that source's offers (gains +v); -1: hits its bids (gains
// -v).
struct Recipe {
  struct Source {
    std::size_t slot;
    int sign;
  };
  std::array<Source, 2> sources;
};

struct Execution { // one aggressor execution
  Price price;     // target-instrument price (implied: signed sum of source prices)
  Qty qty;
  bool implied;
  std::size_t recipe;                                // index into recipes(target) when implied
  std::array<std::uint32_t, 2> source_instruments{}; // implied only, recipe order
  std::array<Price, 2> source_prices{};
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

// One market segment's matching engine (spec §9.4): owns every book on the segment and matches
// each incoming order as one transaction across them, using direct liquidity and first-generation
// implied routes discovered from its own books (never from a client's view).
//
// LAB policies (declared, not claimed CME behavior):
// - Native recipe universe: all two-source combinations of the segment's instruments whose signed
//   exposures sum to the target's, with ratio-1 legs. Validated and compiled at construction.
// - Source comparator: best target price first; at equal price direct resting orders precede
//   implied sources (futures FIFO rule); among implied routes, recipe compilation order.
// - Each implied slice consumes min(remaining, top-level depth of every source) at once, then all
//   prices are recomputed, so one resting order is never allocated to two routes.
// - Implied prices must land on the target's tick grid; routes that do not are skipped.
// - Every executed unit prints a trade on each book it touched (target at the implied price,
//   sources at their own prices).
// Each source level is allocated by its own book's profile, so overlapping implied capacity is
// partitioned into non-overlapping, already-consumed slices before the next route is priced.
// shortcut: first-generation, unit-ratio implied only; no LMM stages, displayed-vs-native
// limits or implied MBP dissemination yet.
class SegmentEngine {
public:
  explicit SegmentEngine(std::vector<EngineInstrument> instruments);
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
  TradingState state(std::uint32_t instrument) const;
  void set_state(std::uint32_t instrument, TradingState state);

  // Best price an aggressor on `aggressor` side could execute at right now, direct or implied.
  std::optional<Price> best_executable(std::uint32_t instrument, Side aggressor) const;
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

  std::size_t slot_of(std::uint32_t instrument) const;
  std::optional<Quote> best_quote(std::size_t target, Side aggressor) const;
  // Source price for an aggressor-effective sign: +1 lifts offers (best ask), -1 hits bids (best
  // bid). Empty unless the source is OPEN.
  std::optional<Price> source_price(std::size_t slot, int effective_sign) const;

  std::vector<Slot> slots_;
};

} // namespace marketlab
