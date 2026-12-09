// Exact shallow valuation for the basic ticker plant (ticker-plant spec §§6, 7.1-7.3).
//
// Purpose and responsibilities
//   * Build each recipe source's split-level labels directly as bounded integer count
//     vectors over the first searched levels of the correct RESTING side (no permutation
//     enumeration, no averaged levels, no averaged capacity).
//   * Evaluate one mixed-radix tuple: merge positive primitive consumption, compute the
//     exact quote Q=(c+sum(w*Pbar))/D from actual split prices, the source-preserving
//     allocation witness, source-limit/precision/grid results, outward display rounding,
//     legal limit, individual capacity and the integer bundle domain.
//   * Build direct (explicit level) and disseminated (opaque implied level) rows.
//
// Architectural position and ownership
//   Pure functions over the immutable compiled universe, the plant's bounded instrument
//   copies and the current hold table; the plant (core thread) owns all output storage.
//   No simulator code, matcher, or shared search code is linked or imitated here.
//
// Exactness and rounding (§6.1, §6.4)
//   Prices are converted once from scaled coefficients to exact rationals. Theoretical
//   quote, displayed estimate (BUY ceil / SELL floor on the destination band grid), legal
//   limit and predicted allocations are distinct fields. An off-grid recipe-7 OUT result
//   stays analytical (OFF_GRID_OUT_ALLOCATION_UNSUPPORTED); nothing is snapped to fit.
//
// Work accounting and resumability (§11.1 refresh slice / core fairness)
//   Work is split into units, each admitted against the caller's remaining
//   `WorkAllowance` *before* it executes and charged to `RefreshWork`:
//     * one residual check per searched source level             -> 1 check;
//     * one label pushed (candidate count vectors are scanned until the next feasible
//       one; the scan is bounded by 15 compares per source)       -> 1 label;
//     * starting a tuple examination (including rejected tuples)  -> 1 tuple;
//     * gathering one source slice of a tuple                     -> 1 check;
//     * testing one normalized consumption key against capacity   -> 1 check.
//   Uncharged arithmetic between units (quote division, normalization of at most
//   kMaxSlices rows, final classification) is a bounded constant attached to the unit
//   that precedes it. Because every unit costs exactly one of a counter, a call with at
//   least one unit of the needed kind always progresses, and charged work can never
//   exceed the allowance. Progress records hold every intermediate, so evaluation
//   resumes exactly where it stopped; the inputs are frozen while a recipe is active (any
//   dependency change discards the recipe), so the result is independent of slicing.
#pragma once
#include <atlas/implied/receiver_adapter.hpp>

namespace atlas::implied {

// One source requirement label: the positive slices that together supply n native steps.
struct SourceLabel {
  BoundedVector<Slice, static_cast<std::size_t>(kMaxSourceMultiplicity)> slices;
  // Sum of k*P over the slices (exact whole quote units times steps).
  Rational weighted_sum;
  // Side-adjusted contribution to the target quote, used for canonical ordering.
  Rational adjusted;
};

// Labels of every source of one recipe, frozen against one input revision.
struct RecipeLabels {
  std::array<BoundedVector<SourceLabel, kMaxLabelsPerSource>, kMaxRecipeSources> labels;
  std::size_t sources = 0;
  std::uint64_t tuples = 0;
  bool deficit = false;
};

// Remaining work one refresh call may still spend. Units are admitted against it before
// they execute and decrement it as they are charged.
struct WorkAllowance {
  std::uint64_t tuples = 0, labels = 0, checks = 0;
  // An allowance that never limits (the non-resumable wrappers below).
  static WorkAllowance unlimited() noexcept { return {UINT64_MAX, UINT64_MAX, UINT64_MAX}; }
};

// Resume point of one recipe's label construction.
struct LabelProgress {
  std::size_t source = 0;   // source currently being built
  bool source_open = false; // its labels were cleared and its coefficient computed
  std::size_t levels = 0;   // searched levels for that source
  std::size_t level = 0;    // next residual level to check
  // Next candidate count vector: `first` with `second == first` means k lots at one
  // level; `second > first` means one lot at each (two-lot sources only).
  std::size_t first = 0, second = 0;
  std::array<std::int64_t, kMaxSearchedLevels> residual_at{};
  Rational coefficient, adjust;
  bool started = false, done = false;
};

// Advance label construction as far as `allowance` permits. Sets `progress.done` once
// every source's labels are built and sorted and `out.tuples` is final. Returns
// Reason::none, or a structured fault (overflow, label_limit, unsupported_construction).
Reason advance_labels(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                      const ReceiverAdapter &adapter, const HoldTable &holds, RecipeLabels &out,
                      LabelProgress &progress, WorkAllowance &allowance, RefreshWork &work);

// Build canonical labels for one recipe in one call (unlimited allowance).
Reason build_labels(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                    const ReceiverAdapter &adapter, const HoldTable &holds, RecipeLabels &out,
                    RefreshWork &work);

// Resume point of one tuple evaluation: decoded label indexes and every intermediate.
struct TupleProgress {
  bool active = false;
  std::uint64_t ordinal = 0;
  std::array<std::size_t, kMaxRecipeSources> index{};
  std::size_t source = 0, slice = 0; // next slice to gather
  std::int64_t steps = 0;            // native steps gathered for the current source
  bool gathered = false;             // all slices gathered, quote and consumption built
  std::size_t use = 0;               // next consumption key to test
  std::int64_t individual = INT64_MAX;
  Rational numerator, quote;
  BoundedVector<ResourceUse, kMaxSlices> raw;
};

// Start examining `ordinal` (charges one tuple; requires `allowance.tuples >= 1`, else
// returns without effect). Initializes `out` and `progress`.
Reason begin_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                   const RecipeLabels &labels, std::uint64_t ordinal, TupleProgress &progress,
                   OpportunityRecord &out, WorkAllowance &allowance, RefreshWork &work);

// Advance a begun tuple as far as `allowance.checks` permits. Clears `progress.active`
// when `out` is final. Per-tuple illegality is reported in `out.reason`/`out.eligible`;
// a non-none return is an arithmetic/invariant fault.
Reason advance_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                     const RecipeLabels &labels, const ReceiverAdapter &adapter,
                     const HoldTable &holds, TupleProgress &progress, OpportunityRecord &out,
                     WorkAllowance &allowance, RefreshWork &work);

// Evaluate one tuple ordinal into `out` in one call (unlimited allowance). Gates on the
// target and sources must already have passed.
Reason evaluate_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                      const RecipeLabels &labels, std::uint64_t ordinal,
                      const ReceiverAdapter &adapter, const HoldTable &holds,
                      OpportunityRecord &out, RefreshWork &work);

// Build the explicit-level direct rows of one target side (BUY consumes asks). Rows are
// appended to `out` (bounded by its reserved capacity); returns the number appended.
std::size_t build_direct_rows(const CompiledUniverse &universe, std::uint16_t slot, Side side,
                              const ReceiverAdapter &adapter, const HoldTable &holds,
                              std::vector<OpportunityRecord> &out);

// Build the disseminated-implied rows of one target side. Opaque: no primitive keys.
std::size_t build_disseminated_rows(const CompiledUniverse &universe, std::uint16_t slot, Side side,
                                    const ReceiverAdapter &adapter,
                                    std::vector<OpportunityRecord> &out);

// Core-supplied lifecycle clock for cutoff gates (journaled/applied by core, §8.3).
struct GateContext {
  bool lifecycle_known = false;
  std::int64_t lifecycle_ns = 0;
};

// Evaluate the orthogonal current-input gates of one instrument (§8.1): owner gate,
// definition/reference, validity, synchronization, lifecycle cutoff, OPEN trading state
// and the requested order/implication permissions. Returns the first failing reason.
Reason instrument_gate(const CompiledUniverse &universe, std::uint16_t slot,
                       const ReceiverAdapter &adapter, const GateContext &context, bool order,
                       bool implication);

// Whether an instrument may serve as a local source given crossing (§8.2): a crossed or
// locked explicit domain, or a crossed native explicit/disseminated envelope, blocks it.
bool source_crossed(const CompiledUniverse &universe, std::uint16_t slot,
                    const ReceiverAdapter &adapter);

// Construct the dependency stamp of one instrument view side.
SourceStamp make_stamp(const CompiledUniverse &universe, std::uint16_t slot,
                       contracts::BookDomain domain, Side resting, const ReceiverAdapter &adapter);

// Evaluate the target's proportional quote kernel at reference prices (Qref), used for
// exact friction. Returns nullopt when a reference leg price is missing.
std::optional<Rational> reference_quote(const CompiledInstrument &target,
                                        std::span<const AllocatedPrice> references);

} // namespace atlas::implied
