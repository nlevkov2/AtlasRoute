// Implementation of per-child financial commitment transitions (see reservations.hpp).
//
// Every function either returns failure leaving the caller's staged copy to be discarded,
// or leaves the record satisfying `conservation`. Nothing here sends, cancels or touches
// grants; the core installs the resulting values with its own lifecycle in one transition.
#include <algorithm>
#include <atlas/execution/reservations.hpp>

namespace atlas::execution::ledger {
namespace {
// Stable structured failure helper for this boundary.
c::Check fail(const char *code, const char *path, const char *detail) {
  return c::invalid(code, path, detail);
}
} // namespace

// Remaining commitment is never negative after normalize(); sum cannot overflow because both
// terms are bounded by `original`.
std::int64_t remaining_maximum(const CommitmentRecord &child) noexcept {
  return child.venue_remaining + child.unposted_allowance;
}

// Derived counters are recomputed from the retained facts so repeated or reordered evidence
// (report before/after group, duplicate terminal) converges to the same values.
c::Check normalize(CommitmentRecord &child) {
  if (child.original <= 0 || child.posted_historical < 0 || child.reported_filled < 0 ||
      child.posted_historical > child.original || child.reported_filled > child.original)
    return fail("CHILD_QUANTITY_INVARIANT", "/child", "quantities outside the original order");
  // A complete group can arrive before the native report that announces it; historical
  // activity is then at least what has already posted.
  child.native_historical = std::max(child.reported_filled, child.posted_historical);
  if (child.send == SendState::proven_never_started) {
    child.venue_remaining = 0;
    child.unposted_allowance = 0;
    child.definitively_unfilled = child.original;
    return true;
  }
  if (!child.terminal) {
    child.definitively_unfilled = 0;
    child.venue_remaining = child.original - child.native_historical;
    child.unposted_allowance = child.native_historical - child.posted_historical;
  } else if (child.history_trusted) {
    child.venue_remaining = 0;
    child.definitively_unfilled = child.original - child.native_historical;
    child.unposted_allowance = child.native_historical - child.posted_historical;
  } else {
    // Untrusted terminal history: keep every quantity not proven unfilled and not yet posted
    // as a possibly-executed allowance (price/fee/cash/exposure capacity stays held).
    child.venue_remaining = 0;
    child.unposted_allowance =
        child.original - child.posted_historical - child.definitively_unfilled;
  }
  return conservation(child);
}

// Native state is monotone history: a smaller filled count than already seen is stale.
c::Check observe_native(CommitmentRecord &child, const wire::OrderState &state,
                        bool history_complete) {
  if (state.original != static_cast<std::uint64_t>(child.original) ||
      state.filled > state.original || state.leaves > state.original)
    return fail("PRIVATE_REPORT_STALE", "/report/state", "native quantities do not match child");
  return observe_native_counts(child, static_cast<std::int64_t>(state.filled),
                               state.terminal_reason.has_value(), history_complete);
}

// Shared monotone/trust rules for frame-derived and core-validated native counts.
c::Check observe_native_counts(CommitmentRecord &child, std::int64_t filled, bool terminal,
                               bool history_complete) {
  if (filled < 0 || filled > child.original)
    return fail("PRIVATE_REPORT_STALE", "/report/state", "native quantities do not match child");
  if (filled < child.reported_filled || (child.terminal && !terminal))
    return fail("PRIVATE_REPORT_STALE", "/report/state", "native history moved backwards");
  if (child.send == SendState::proven_never_started)
    return fail("EXECUTION_IDENTITY_CONFLICT", "/report/child_id",
                "report for a child proven never sent");
  child.reported_filled = filled;
  // Any venue report proves the order reached the venue: certainty becomes KNOWN.
  child.send = SendState::possibly_started;
  child.certainty = c::ExecutionCertainty::known;
  if (terminal) {
    // The first terminal report decides trust from its own gap evidence. A later trusted
    // complete-history terminal report may upgrade an untrusted one; a duplicate terminal
    // report without that proof never downgrades an already proven complete history.
    child.history_trusted =
        child.terminal ? (child.history_trusted || history_complete) : history_complete;
    child.terminal = true;
  }
  return normalize(child);
}

// Posting progress is cumulative original history and monotone.
c::Check observe_posted(CommitmentRecord &child, std::int64_t posted) {
  if (posted < child.posted_historical || posted > child.original)
    return fail("EXECUTION_HISTORY_GAP", "/child/posted_historical",
                "posted history is not monotone within the original order");
  child.posted_historical = posted;
  return normalize(child);
}

// Possibly-sent outcomes are absorbing: a later zero-byte retry cannot erase them (§10.1).
c::Check observe_transport(CommitmentRecord &child, c::TransportOutcomeKind kind) {
  switch (kind) {
  case c::TransportOutcomeKind::frame_submitted:
    child.send = SendState::possibly_started;
    if (child.certainty == c::ExecutionCertainty::not_sent)
      child.certainty = c::ExecutionCertainty::known;
    return true;
  case c::TransportOutcomeKind::partial_possibly_sent:
  case c::TransportOutcomeKind::transport_failed_unknown:
    child.send = SendState::possibly_started;
    if (child.certainty != c::ExecutionCertainty::known || child.reported_filled == 0)
      child.certainty = c::ExecutionCertainty::unknown;
    return true;
  case c::TransportOutcomeKind::rejected_before_send:
  case c::TransportOutcomeKind::zero_bytes_sent:
    // No change by itself: release needs an explicit withdraw with current fence evidence.
    return true;
  }
  return fail("TRANSPORT_OUTCOME", "/transport/kind", "unknown transport outcome");
}

// Only a child that never possibly started and never received any venue report can be
// released wholesale; its grant consequence is the core's responsibility in the same cut.
c::Check withdraw_never_sent(CommitmentRecord &child, c::TransportOutcomeKind evidence) {
  if (evidence != c::TransportOutcomeKind::rejected_before_send &&
      evidence != c::TransportOutcomeKind::zero_bytes_sent)
    return fail("RECONCILIATION_REQUIRED", "/withdraw/evidence",
                "release requires zero-byte or rejected-before-send evidence");
  if (child.send == SendState::proven_never_started)
    return true; // repeated evidence is idempotent
  if (child.send == SendState::possibly_started || child.reported_filled != 0 ||
      child.posted_historical != 0 || child.terminal)
    return fail("RECONCILIATION_REQUIRED", "/withdraw/child",
                "a possibly started child keeps its full commitment");
  child.send = SendState::proven_never_started;
  child.certainty = c::ExecutionCertainty::not_sent;
  child.terminal = true;
  child.receipt_slots = 0;
  return normalize(child);
}

// Checked invariants of every installed commitment.
c::Check conservation(const CommitmentRecord &child) {
  const bool base = child.original > 0 && child.posted_historical >= 0 &&
                    child.posted_historical <= child.native_historical &&
                    child.native_historical <= child.original && child.venue_remaining >= 0 &&
                    child.unposted_allowance >= 0 && child.definitively_unfilled >= 0 &&
                    child.receipt_slots >= 0;
  if (!base)
    return fail("CHILD_CONSERVATION", "/child", "negative or out-of-order counters");
  if (child.history_trusted || !child.terminal) {
    if (child.native_historical + child.definitively_unfilled + child.venue_remaining !=
            child.original ||
        child.unposted_allowance != child.native_historical - child.posted_historical)
      return fail("CHILD_CONSERVATION", "/child", "original quantity is not conserved");
  } else if (child.posted_historical + child.definitively_unfilled + child.unposted_allowance !=
             child.original) {
    return fail("CHILD_CONSERVATION", "/child", "untrusted allowance is not conserved");
  }
  return true;
}

// A 0.001-share broker child can report one execution per step over its DAY life, so the
// count is remaining steps over the minimum legal fill quantum, rounded up.
Result<std::int64_t> receipt_slots_for(std::int64_t remaining, std::int64_t quantum,
                                       std::int64_t headroom) noexcept {
  if (remaining < 0 || quantum <= 0 || headroom < 0)
    return Result<std::int64_t>::failure(NumericError::domain);
  const auto groups = ceil_div(remaining, quantum);
  if (!groups)
    return Result<std::int64_t>::failure(groups.error());
  return checked_add(groups.value(), headroom);
}
} // namespace atlas::execution::ledger
