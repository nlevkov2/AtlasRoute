// Receiver -> core market-input bridge (core-oms spec §3.2, §5.3; chunk C7 partial).
//
// Purpose: translate one market_data::OwnerRuntime output (the committed receiver in
// this repository) into the core's ordered MarketUpdate input, so the receiver's
// validated public complete-event cuts reach wave reconciliation and its availability
// withdrawals invalidate dependent candidate views and supersede planning jobs.
//
// Rules:
//   * Public cuts come only from `reducer.commits` (complete native events and atomic
//     recovery installations) whose generation is VALID. Availability-only generations
//     keep an unchanged cut and prove no new depletion, so they contribute no cut; an
//     invalid/stale generation never proves coverage.
//   * Every AvailabilityChange with available == false invalidates its instruments; an
//     empty instrument list means the whole owning channel, expanded through the
//     caller-supplied channel scope. A withdrawal followed by a restoration in the same
//     output still invalidates: candidates computed before the withdrawal are stale and
//     only a fresh valuation may republish them.
//   * Receiver-local CoreSeq values (MarketGeneration::core_sequence) are ignored: the
//     core's admission sequence is the only authoritative order.
//
// Not provided here (integration dependencies): candidate views (valuation/planning
// workstream), the unified PublicationSequencer receiver API change, and the ordered
// cross-vector publication list (ReducerOutput keeps separate vectors, so this bridge
// cannot interleave a commit and an invalidation of one input; it applies the whole
// output as one core input, invalidation winning within it).
// Ownership: engine/core. Thread/role: pure function on the core thread.
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <atlas/market_data/owner_runtime.hpp>
#include <optional>
#include <span>

namespace atlas::execution {

// Core input for one receiver output, or nullopt when it carries no cut/withdrawal.
std::optional<MarketUpdate> market_update_from(const market_data::RuntimeOutput &output,
                                               std::span<const InstrumentId> channel_scope);
} // namespace atlas::execution
