// Core-owned financial reservation records and per-child commitment counters
// (ledger-risk §§8.2, 10, 13.2).
//
// Purpose and ownership:
//   A CommitmentRecord is the single financial view of one authorized child: its original
//   quantity, the native historical quantity reported by the venue, the quantity whose
//   complete economic groups have posted, the definitively never-filled quantity, the
//   venue-fillable bound and the receipt-unposted allowance. These values live only inside
//   LedgerState (ledger.hpp) and change only through LedgerEngine::prepare staged on a
//   private copy; the core installs them atomically with OMS lifecycle, grants and outbox.
//   OMS owns lifecycle/cancellation semantics; this record only holds the financial
//   consequences and never manufactures a fill or a terminal state.
//
// Conservation (ordinary trusted complete-history case, all native steps):
//   original = native_historical + definitively_unfilled + venue_remaining
//   unposted_allowance = native_historical - posted_historical
//   posted_historical <= native_historical <= original
//   remaining_maximum = venue_remaining + unposted_allowance  (feeds risk and parent M)
// With an untrusted terminal history (gap), the whole not-yet-posted, not-proven-unfilled
// quantity stays in the unposted allowance: a smaller reported number never releases capacity.
//
// Release rules (§10.1): cancel requests, timeouts, reconnects, deadlines or a native terminal
// report ahead of its economic groups NEVER release capacity. Only (a) actual postings,
// (b) a trusted complete-history terminal report, or (c) proof that the child never started a
// frame (zero bytes / rejected before send, with no prior possibly-started attempt) reduce it.
//
// Thread ownership: none; plain values copied into staged state. Units: native steps (i64)
// and exact Rationals. Failures return structured ValidationError via contracts::Check.
#pragma once
#include <atlas/contracts/execution_v2.hpp>
#include <atlas/wire/records.hpp>

namespace atlas::execution::ledger {
namespace c = atlas::contracts;

enum class SendState : std::uint8_t {
  not_started = 1,         // authorized/queued; may still start a frame (full hold)
  possibly_started = 2,    // a frame began or its outcome is unknown (full hold, UNKNOWN)
  proven_never_started = 3 // I/O owner proved zero bytes for every attempt (releasable)
};
// Per-child financial commitment counters; see the file header for invariants.
struct CommitmentRecord {
  ChildId child;
  ParentId parent;
  WaveId wave;
  ReservationId reservation;
  c::AccountScope scope{};
  InstrumentId instrument;
  Side side{};
  TimeInForce tif{};
  Rational limit_price; // accepted order limit in whole quote units
  Rational progress_per_native;
  ContentHash accepted_semantics;
  std::int64_t original{}, reported_filled{}, native_historical{}, posted_historical{},
      definitively_unfilled{}, venue_remaining{}, unposted_allowance{};
  bool terminal = false, history_trusted = true;
  SendState send = SendState::not_started;
  c::ExecutionCertainty certainty = c::ExecutionCertainty::not_sent;
  std::int64_t receipt_slots{}; // reserved future-receipt identity slots (§13.2)
  bool operator==(const CommitmentRecord &) const = default;
};
enum class ReservationStatus : std::uint8_t {
  live = 1,                // at least one child retains a financial commitment
  financially_resolved = 2 // every child's financial commitment is resolved
};
// Wave-level reservation record. Source/liquidity holds are core-owned (core-oms §7.2) and
// tracked separately; financial resolution never implies public-hold release.
struct ReservationRecord {
  ReservationId id;
  ParentId parent;
  WaveId wave;
  std::vector<ChildId> children;
  ReservationStatus status = ReservationStatus::live;
  std::uint64_t committed_revision{};
  bool operator==(const ReservationRecord &) const = default;
};

// Venue-fillable plus receipt-unposted quantity: the full remaining financial commitment.
std::int64_t remaining_maximum(const CommitmentRecord &child) noexcept;
// Recompute derived counters from reported native facts and posted history (idempotent).
c::Check normalize(CommitmentRecord &child);
// Apply a validated native order state. `history_complete` is the gateway/OMS proof that no
// report gap precedes this state; without it a terminal state releases nothing.
c::Check observe_native(CommitmentRecord &child, const wire::OrderState &state,
                        bool history_complete);
// Apply core-validated native counts (canonical ApplyNativeState): monotone cumulative fills,
// optional terminal state, and the explicit proof that history/economics are complete. The
// same trust rules as observe_native apply; a terminal state without proof releases nothing.
c::Check observe_native_counts(CommitmentRecord &child, std::int64_t native_historical,
                               bool terminal, bool history_complete);
// Record the posted historical quantity after a complete original group posted.
c::Check observe_posted(CommitmentRecord &child, std::int64_t posted_historical);
// Record a transport outcome: any possibly-sent outcome latches possibly_started forever.
c::Check observe_transport(CommitmentRecord &child, c::TransportOutcomeKind kind);
// Release a child proven never started; refused once any attempt may have started.
c::Check withdraw_never_sent(CommitmentRecord &child, c::TransportOutcomeKind evidence);
// Verify the conservation invariants above for a committed child.
c::Check conservation(const CommitmentRecord &child);
// Worst-case future original groups a child may still report, plus correction headroom:
// ceil(remaining / minimum fill quantum) + correction_headroom (§13.2).
Result<std::int64_t> receipt_slots_for(std::int64_t remaining_steps, std::int64_t fill_quantum,
                                       std::int64_t correction_headroom) noexcept;
} // namespace atlas::execution::ledger
