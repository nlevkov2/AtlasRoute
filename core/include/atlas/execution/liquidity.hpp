// Pure primitive-liquidity capacity, conflict-lock and public-depletion coverage helpers
// (ledger-risk §11; core-oms §7.1 step 4).
//
// Purpose and ownership:
//   core-oms §7.2 assigns primitive-source holds to the core (not to the financial state), so
//   this file supplies only immutable value types and pure decisions the core stores in its
//   own root: capacity checks of selected bundles against the current available generation,
//   all-or-none conflict-component locking in stable ID order, hold phase transitions, and
//   proof that installed incremental-owner cuts cover every required publication watermark.
//   It never mutates BookStore, never posts cash/progress and never infers hidden origins.
//
// Rules encoded here:
//   * Consumption is native source steps per legal bundle; repeated keys add; opposite
//     exposure never cancels consumption (normalize with nonnegative=true semantics).
//   * Unknown/unobserved quantity is not capacity (BOOK_UNAVAILABLE), never zero-or-usable.
//   * A hold protects two quantities separately: the LIVE remainder (selected steps not yet
//     privately consumed, which the order may still take) and the CONSUMED steps (private
//     fills whose public depletion may not yet be visible). held_steps() counts both.
//   * The live remainder is released only by explicit evidence that the owning child is
//     terminal AND its private history is complete (no report gap; every fill accounted).
//     A terminal report without that proof, a cancel request, timeout or covered cut never
//     releases it: a later out-of-order fill may still consume it.
//   * Consumed steps are released only when EVERY consumed fill's publication watermark is
//     covered: watermarks are unioned per channel/epoch, a fill without a watermark makes the
//     union incomplete (missing evidence), and coverage requires same channel/epoch
//     `contracts::covers` (packet and message ordinal) on an available generation. Epochs are
//     never ordered numerically across a reset.
//   * A hold retires (stops counting) only when the live remainder is released by terminal
//     complete history and consumed steps are covered, or when the complete terminal history
//     proves zero consumption (the no-match proof, which needs no publication fence).
//   * Phases only move forward; retiring uses the authoritative public quantity already
//     installed, the filled or busted quantity is never added back.
//
// Thread ownership: none. Units: native steps per PrimitiveResourceKey.
#pragma once
#include <atlas/contracts/execution.hpp>
#include <map>
#include <optional>
#include <set>

namespace atlas::execution::ledger {
namespace c = atlas::contracts;

// Consumption of one legal action per bundle across primitive resources.
struct ActionConsumption {
  std::uint32_t action_ordinal{};
  std::vector<c::ResourceConsumption> per_bundle;
};
struct SelectedBundles {
  std::uint32_t action_ordinal{};
  std::int64_t bundles{};
};
enum class HoldPhase : std::uint8_t {
  live = 1,               // no private consumption seen; full selected steps protected
  consumed_uncovered = 2, // private consumption seen; live remainder and/or depletion protected
  retired = 3             // terminal complete history and all depletion covered; not counted
};
struct LiquidityHold {
  c::PrimitiveResourceKey key;
  std::int64_t steps{}; // selected source steps reserved by the wave
  c::ConflictId component;
  bool opaque_component = false; // exclusive opaque mode, never additive capacity
  HoldPhase phase = HoldPhase::live;
  std::int64_t consumed{};             // cumulative private-fill source steps (monotone)
  std::vector<c::ChannelCut> required; // union of consumed fills' publication watermarks
  bool watermark_missing = false;      // a consumed fill carried no watermark: union incomplete
  bool consumed_covered = false;       // last advance proved coverage of ALL consumed steps
  bool terminal = false;               // owning child reported terminal
  bool history_complete = false;       // explicit proof: no gap, every fill accounted
};
struct CapacityRow {
  c::PrimitiveResourceKey key;
  std::int64_t requested{}, held{}, available{};
};
struct CapacityDecision {
  bool admissible = false;
  std::vector<CapacityRow> limiting;                // SOURCE_CAPACITY rows, deterministic key order
  std::vector<c::PrimitiveResourceKey> unavailable; // BOOK_UNAVAILABLE keys
};

// Check sum(consumption * bundles) + uncovered holds <= available for every touched key.
Result<CapacityDecision> check_capacity(const std::vector<ActionConsumption> &actions,
                                        const std::vector<SelectedBundles> &selected,
                                        const std::vector<LiquidityHold> &holds,
                                        const std::vector<c::ResourceVersion> &available);
// Acquire every component atomically in stable ID order, or none if any is busy.
bool try_lock_components(std::set<c::ConflictId> &locked,
                         const std::vector<c::ConflictId> &requested);
// Every required watermark must be covered by a committed incremental cut of the same
// channel/epoch, and the generation must be available. Empty requirement => false.
bool coverage_satisfied(const std::vector<c::ChannelCut> &required,
                        const std::vector<c::ChannelCut> &committed, bool generation_available);
// Record cumulative private consumption against the hold with the fill's publication
// watermark (nullopt when the fill carried none). Refuses consumption beyond the hold or a
// fill after complete terminal history was asserted (contradictory evidence).
c::Check observe_hold_fill(LiquidityHold &hold, std::int64_t cumulative_consumed,
                           const std::optional<std::vector<c::ChannelCut>> &watermark);
// Record a terminal report; `history_complete` is the explicit completeness proof. A later
// complete proof upgrades an earlier incomplete terminal; nothing ever downgrades it.
void observe_hold_terminal(LiquidityHold &hold, bool history_complete);
// Source steps the hold currently protects (live remainder + uncovered consumption).
std::int64_t held_steps(const LiquidityHold &hold) noexcept;
// Re-evaluate coverage against installed cuts and advance the phase. Returns the new phase.
HoldPhase advance_hold(LiquidityHold &hold, const std::vector<c::ChannelCut> &committed,
                       bool generation_available);
} // namespace atlas::execution::ledger
