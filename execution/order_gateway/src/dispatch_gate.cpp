// Dispatch start gate implementation; see dispatch_gate.hpp for the protocol.
//
// Ordering notes (the "fence race ordering" the specification asks to be explicit):
//   * Publish: mark slot invalid → write view → release-store slot revision → seq_cst
//     exchange of the gate word. The exchange both publishes the revision and observes
//     whether a claim bit was overwritten (that claim is in flight before the revocation).
//   * Claim: acquire gate → seq_cst store `reading_` → seq_cst recheck gate → locate slot
//     by acquire-loading its revision → validate → compare-exchange `r<<1`→`r<<1|1`.
//     The recheck after announcing `reading_` closes the window in which the publisher
//     might reclaim the slot being read (Dekker-style store/load ordering).
//   * The publisher reuses a slot only if its revision is neither the current revision
//     nor the announced `reading_` value.
#include <atlas/order_gateway/dispatch_gate.hpp>

namespace atlas::order_gateway {

// Start closed: revision 1 maps to no slot, which means the all-closed fallback.
DispatchGate::DispatchGate() noexcept : gate_(std::uint64_t{1} << 1) { next_revision_ = 2; }

// Publisher-side current revision.
std::uint64_t DispatchGate::revision() const noexcept {
  return gate_.load(std::memory_order_acquire) >> 1;
}

// Locate the slot carrying `revision`; nullptr means the fallback (all closed).
const AuthorizationView *DispatchGate::view_for(std::uint64_t revision) const noexcept {
  for (const auto &slot : slots_)
    if (slot.revision.load(std::memory_order_acquire) == revision)
      return &slot.view;
  return nullptr;
}

// Install the next revision into the gate, pointing at `slot` (or the fallback, -1).
std::optional<std::uint64_t> DispatchGate::install(int slot) noexcept {
  if (next_revision_ > kMaxRevision)
    return std::nullopt;
  const auto revision = next_revision_++;
  if (slot >= 0)
    slots_[static_cast<std::size_t>(slot)].revision.store(revision, std::memory_order_release);
  current_slot_.store(slot, std::memory_order_relaxed);
  // Overwrite unconditionally: a revocation must never wait for the reactor. A claim bit
  // present here means the reactor claimed the previous revision first.
  const auto previous = gate_.exchange(revision << 1, std::memory_order_seq_cst);
  overwrote_claim_ = (previous & 1u) != 0;
  if (revision == kMaxRevision) {
    // Revision space exhausted: the terminal revision maps to the fallback, fail closed.
    if (slot >= 0)
      slots_[static_cast<std::size_t>(slot)].revision.store(0, std::memory_order_release);
    return std::nullopt;
  }
  return revision;
}

// Publish a complete immutable view into a reclaimable slot, or the fallback.
std::optional<std::uint64_t> DispatchGate::publish(const AuthorizationView &view) noexcept {
  const auto current = gate_.load(std::memory_order_seq_cst) >> 1;
  const auto reading = reading_.load(std::memory_order_seq_cst);
  for (std::size_t k = 0; k < kSlots; ++k) {
    const auto held = slots_[k].revision.load(std::memory_order_acquire);
    if (held == current || (held != 0 && held == reading))
      continue;
    // Invalidate before rewriting so a stale lookup can never match half-written data.
    slots_[k].revision.store(0, std::memory_order_seq_cst);
    slots_[k].view = view;
    last_fallback_ = false;
    return install(static_cast<int>(k));
  }
  // No reclaimable slot: close everything at a new revision rather than wait.
  last_fallback_ = true;
  return install(-1);
}

// Capacity-independent revocation: the fallback at a new revision.
std::optional<std::uint64_t> DispatchGate::revoke_all() noexcept {
  last_fallback_ = true;
  return install(-1);
}

// Validate a token against the current view and claim the start permission atomically.
DispatchGate::Claim DispatchGate::claim(const NewOrderDescriptor &token) noexcept {
  const auto word = gate_.load(std::memory_order_acquire);
  const auto revision = word >> 1;
  Claim result;
  result.revision = revision;
  reading_.store(revision, std::memory_order_seq_cst);
  // Recheck after announcing: if the publisher moved on meanwhile, this read is stale.
  if ((gate_.load(std::memory_order_seq_cst) >> 1) != revision || (word & 1u) != 0) {
    reading_.store(0, std::memory_order_release);
    result.failure = ClaimFailure::revoked;
    return result;
  }
  const auto *view = view_for(revision);
  ClaimFailure failure = ClaimFailure::none;
  if (revision >= kMaxRevision)
    failure = ClaimFailure::exhausted;
  else if (!view)
    failure = ClaimFailure::fallback;
  else if (view->run != token.run || view->boot != token.boot)
    failure = ClaimFailure::run_mismatch;
  else if (!view->run_open || !view->account_open)
    failure = ClaimFailure::run_closed;
  else if (token.session_slot >= kMaxSessions || !view->session_open[token.session_slot])
    failure = ClaimFailure::session_closed;
  else if (token.parent_slot >= kParentSlots)
    failure = ClaimFailure::parent_closed;
  else {
    const auto &permit = view->parents[token.parent_slot];
    if (!permit.open || permit.parent_version != token.parent_version ||
        permit.reservation != token.reservation ||
        permit.dispatch_fence_generation != token.dispatch_fence_generation)
      failure = ClaimFailure::parent_closed;
  }
  if (failure == ClaimFailure::none) {
    auto expected = revision << 1;
    if (!gate_.compare_exchange_strong(expected, (revision << 1) | 1u, std::memory_order_seq_cst))
      failure = ClaimFailure::revoked; // revocation won the race: no operation begins
  }
  reading_.store(0, std::memory_order_release);
  result.failure = failure;
  return result;
}

// Release a claim on exactly `revision`; a newer revision is left untouched.
void DispatchGate::release(std::uint64_t revision) noexcept {
  auto expected = (revision << 1) | 1u;
  gate_.compare_exchange_strong(expected, revision << 1, std::memory_order_seq_cst);
}

// Copy the current view for diagnostics under the same reading protocol.
std::optional<AuthorizationView> DispatchGate::peek() noexcept {
  const auto revision = gate_.load(std::memory_order_acquire) >> 1;
  reading_.store(revision, std::memory_order_seq_cst);
  std::optional<AuthorizationView> copy;
  if ((gate_.load(std::memory_order_seq_cst) >> 1) == revision)
    if (const auto *view = view_for(revision))
      copy = *view;
  reading_.store(0, std::memory_order_release);
  return copy;
}

} // namespace atlas::order_gateway
