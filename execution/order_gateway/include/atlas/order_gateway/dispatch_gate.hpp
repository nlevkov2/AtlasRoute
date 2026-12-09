// Atomic dispatch start gate over immutable authorization views (spec §10.1).
//
// Purpose and responsibilities
//   Serialize *permission to start a new child frame* between the core (sole publisher of
//   immutable authorization views) and the reactor (sole start claimant). This is a
//   dispatch-permission boundary, not a second risk or account authority: the core alone
//   reserves risk and decides which parents/sessions are open.
//
// Representation
//   One 64-bit gate word: bits 63..1 hold a monotone view revision, bit 0 is the start
//   claim. Four fixed view slots plus a permanent all-closed fallback hold the view
//   contents. The core writes a complete view into a reclaimable slot, records the slot's
//   revision, and release-stores the new revision into the gate (overwriting any claim
//   bit). The reactor acquires the gate, announces the revision it is reading, rechecks
//   the gate, validates the view, and compare-exchanges exactly `revision<<1` into
//   `revision<<1 | 1` immediately before initiating the first write. A revocation that
//   lands first makes the compare-exchange fail, so no operation begins; a claim that
//   lands first is an in-flight attempt the fence must account for even if its callback
//   later reports zero bytes. The reactor releases its claim only by compare-exchange on
//   the same claimed revision, so it can never reopen a newer revocation.
//
// Memory reclamation
//   A revision check alone is not reclamation. The reactor publishes the revision it is
//   reading (`reading_`, seq_cst) before rechecking the gate; the core reuses a slot only
//   if no reader announces that slot's revision. Slot exhaustion publishes the fallback
//   (everything closed) at a new revision rather than waiting or allocating; safety
//   revocation therefore never blocks. Revision exhaustion fails closed.
//
// Threads
//   `publish`/`revoke_all` and the publisher accessors: core thread only.
//   `claim`/`release`/`peek`: reactor thread only.
#pragma once
#include <array>
#include <atlas/order_gateway/types.hpp>
#include <atomic>
#include <cstdint>
#include <optional>

namespace atlas::order_gateway {

// One parent's dispatch authorization in a view.
struct ParentPermit {
  bool open = false;
  std::uint64_t parent_version = 0;
  std::array<std::uint8_t, 16> reservation{};
  std::uint64_t dispatch_fence_generation = 0;
};

// Immutable authorization view contents.
struct AuthorizationView {
  std::array<std::uint8_t, 16> run{}, boot{};
  bool run_open = false;     // run-wide new-dispatch scope
  bool account_open = false; // futures account scope
  std::array<bool, kMaxSessions> session_open{};
  std::array<ParentPermit, kParentSlots> parents{};
  // Highest catalog/capability/accounting revision the core authorized against.
  std::uint64_t accounting_revision = 0;
};

// Why a claim failed; every failure is a named unsent outcome.
enum class ClaimFailure : std::uint8_t {
  none = 0,
  revoked = 1,      // a newer revision landed between read and compare-exchange
  run_mismatch = 2, // run/boot of the token differs from the view
  run_closed = 3,   // run or account scope closed
  session_closed = 4,
  parent_closed = 5, // parent slot closed or token mismatch
  fallback = 6,      // the all-closed fallback view is current
  exhausted = 7      // revision space exhausted; fail closed
};

class DispatchGate {
public:
  static constexpr std::size_t kSlots = 4;
  static constexpr std::uint64_t kMaxRevision = (std::uint64_t{1} << 62);

  // Start at revision 1 with the fallback (everything closed) current.
  DispatchGate() noexcept;

  // --- core thread -------------------------------------------------------------------
  // Publish a complete view at the next revision. Returns the revision, or nullopt if the
  // revision space is exhausted (the gate then stays closed). Uses the fallback when no
  // slot is reclaimable; `used_fallback()` reports it.
  std::optional<std::uint64_t> publish(const AuthorizationView &view) noexcept;
  // Publish the all-closed fallback at a new revision: capacity-independent revocation.
  std::optional<std::uint64_t> revoke_all() noexcept;
  // Whether the last publish had to use the fallback because slots were exhausted.
  bool used_fallback() const noexcept { return last_fallback_; }
  // Current revision (publisher view).
  std::uint64_t revision() const noexcept;
  // True if a claim was held at the moment the last publish overwrote the gate: that
  // claimed attempt is in flight relative to the publication.
  bool last_publish_overwrote_claim() const noexcept { return overwrote_claim_; }

  // --- reactor thread ----------------------------------------------------------------
  // Validate `token` against the current view and atomically claim the start permission.
  // On success the returned revision must be passed to `release` after the first write
  // has been initiated.
  struct Claim {
    ClaimFailure failure = ClaimFailure::none;
    std::uint64_t revision = 0;
  };
  Claim claim(const NewOrderDescriptor &token) noexcept;
  // Release a claim held on `revision`. A newer revocation is never reopened.
  void release(std::uint64_t revision) noexcept;
  // Copy the current view for diagnostics (reactor side, protected like a claim read).
  std::optional<AuthorizationView> peek() noexcept;

private:
  struct Slot {
    std::atomic<std::uint64_t> revision{0};
    AuthorizationView view;
  };
  // Locate the view for `revision`; nullptr = fallback.
  const AuthorizationView *view_for(std::uint64_t revision) const noexcept;
  std::optional<std::uint64_t> install(int slot) noexcept;

  std::atomic<std::uint64_t> gate_;
  std::atomic<std::uint64_t> reading_{0};
  std::atomic<int> current_slot_{-1}; // -1 = fallback
  std::array<Slot, kSlots> slots_{};
  std::uint64_t next_revision_ = 1; // publisher-owned
  bool last_fallback_ = false, overwrote_claim_ = false;
};

} // namespace atlas::order_gateway
