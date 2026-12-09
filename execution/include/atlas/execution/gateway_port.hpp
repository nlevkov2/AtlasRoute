// Gateway boundary consumed by the core: owned activation/control/fence effects and the
// per-activation atomic permit table (core-oms spec §9.1–§9.3).
//
// Purpose: (1) GatewayPort is the nonblocking, ownership-aware outbox interface the
// core uses AFTER commit to hand committed intents to the transport module; the
// gateway workstream implements it over its session/reactor code. (2)
// ActivationPermitTable is the selected send-fence synchronization: each committed
// activation owns one atomic permit {ENABLED, CLAIMED, REVOKED, RETIRED}. The core
// publishes ENABLED only after commit and revokes in fences; the reactor claims
// immediately before the first byte of a new-order frame. Claim and revoke are single
// compare-exchange operations on one word, so they have one total order: a failed
// claim can never become an unconditional send, and a successful claim is always
// reported as possibly started by the subsequent fence acknowledgement.
// (3) NullGatewayPort records would-send effects for send-disabled replay.
//
// Ownership: engine/core owns the permit table and its publication; the gateway owns
// sockets, framing, session sequencing and the claim call. No socket code is here.
// Thread/role: GatewayPort calls happen on the core thread; ActivationPermitTable is
// shared by exactly one core publisher/revoker and one reactor claimant.
// Bounds: fixed permit slots; exhaustion refuses new activations (fail closed).
// Failure/replay: permits never survive a boot; replay uses NullGatewayPort only.
#pragma once
#include <array>
#include <atlas/execution/runtime_types.hpp>
#include <atomic>
#include <memory>

namespace atlas::execution {

enum class OutboxResult : std::uint8_t { accepted_to_lane = 1, full = 2, invalid = 3, stale = 4 };

class GatewayPort {
public:
  virtual ~GatewayPort() = default;
  // Transfer one committed activation; ACCEPTED_TO_LANE is not gateway acceptance.
  virtual OutboxResult try_activate(const ActivationEnvelopeV1 &activation) = 0;
  // Enqueue one safety control on reserved capacity; carries no new risk permission.
  virtual OutboxResult try_control(const ControlIntent &control) = 0;
  // Publish a scoped fence request; must not be lost because an ordinary lane is full.
  virtual OutboxResult request_fence(const FenceRequestV1 &fence) = 0;
};

enum class PermitState : std::uint8_t {
  free = 0,
  enabled = 1,
  claimed = 2,
  revoked = 3,
  retired = 4
};
enum class RevokeResult : std::uint8_t {
  revoked_unclaimed = 1,
  already_claimed = 2,
  already_revoked = 3,
  retired_or_stale = 4
};

// Fixed table of per-activation permits. Word layout: generation(61 bits) | state(3).
template <std::size_t Slots> class ActivationPermitTable {
  struct Slot {
    std::atomic<std::uint64_t> word{0};
    ContentHash digest;
  };
  std::array<Slot, Slots> slots_{};
  // Pack a slot generation and state into one atomically compared word.
  static constexpr std::uint64_t pack(std::uint64_t generation, PermitState state) noexcept {
    return (generation << 3) | static_cast<std::uint64_t>(state);
  }

public:
  struct Permit {
    std::uint32_t slot{};
    std::uint64_t generation{};
  };
  // Core-only: reserve a free/retired slot for a new committed activation. The digest
  // is written before the release-store that publishes ENABLED, so a claimant that
  // acquires ENABLED observes the digest of that generation.
  std::optional<Permit> publish(const ContentHash &digest) noexcept {
    for (std::uint32_t i = 0; i < Slots; ++i) {
      auto current = slots_[i].word.load(std::memory_order_acquire);
      auto state = static_cast<PermitState>(current & 7u);
      if (state != PermitState::free && state != PermitState::retired)
        continue;
      auto generation = (current >> 3) + 1;
      if (generation >= (std::uint64_t{1} << 60))
        continue; // generation exhaustion fails closed for this slot
      slots_[i].digest = digest;
      // Only the core publishes; the reactor never moves FREE/RETIRED, so a plain CAS
      // from the observed word suffices and cannot race with a claim.
      if (slots_[i].word.compare_exchange_strong(current, pack(generation, PermitState::enabled),
                                                 std::memory_order_acq_rel))
        return Permit{i, generation};
    }
    return std::nullopt;
  }
  // Reactor-only: claim ENABLED immediately before the first new-order byte.
  bool claim(Permit permit, const ContentHash &digest) noexcept {
    if (permit.slot >= Slots)
      return false;
    auto expected = pack(permit.generation, PermitState::enabled);
    auto &slot = slots_[permit.slot];
    if (slot.word.load(std::memory_order_acquire) != expected || slot.digest != digest)
      return false;
    return slot.word.compare_exchange_strong(
        expected, pack(permit.generation, PermitState::claimed), std::memory_order_acq_rel);
  }
  // Core-only: revoke an ENABLED permit. The CAS linearizes against claim().
  RevokeResult revoke(Permit permit) noexcept {
    if (permit.slot >= Slots)
      return RevokeResult::retired_or_stale;
    auto &word = slots_[permit.slot].word;
    auto expected = pack(permit.generation, PermitState::enabled);
    if (word.compare_exchange_strong(expected, pack(permit.generation, PermitState::revoked),
                                     std::memory_order_acq_rel))
      return RevokeResult::revoked_unclaimed;
    if (expected == pack(permit.generation, PermitState::claimed))
      return RevokeResult::already_claimed;
    if (expected == pack(permit.generation, PermitState::revoked))
      return RevokeResult::already_revoked;
    return RevokeResult::retired_or_stale;
  }
  // Core-only: retire a resolved permit so its slot can carry a later generation.
  bool retire(Permit permit) noexcept {
    auto &word = slots_[permit.slot].word;
    for (auto state : {PermitState::claimed, PermitState::revoked, PermitState::enabled}) {
      auto expected = pack(permit.generation, state);
      if (word.compare_exchange_strong(expected, pack(permit.generation, PermitState::retired),
                                       std::memory_order_acq_rel))
        return true;
    }
    return false;
  }
  // Read the current state of one permit generation for diagnostics and tests.
  PermitState state(Permit permit) const noexcept {
    auto word = slots_[permit.slot].word.load(std::memory_order_acquire);
    if ((word >> 3) != permit.generation)
      return PermitState::retired;
    return static_cast<PermitState>(word & 7u);
  }
};
using PermitTable = ActivationPermitTable<512>;

// Send-disabled gateway used by replay: records would-send effects, opens nothing.
class NullGatewayPort final : public GatewayPort {
public:
  std::vector<ActivationEnvelopeV1> activations;
  std::vector<ControlIntent> controls;
  std::vector<FenceRequestV1> fences;
  // Record an activation that live mode would have handed to transport.
  OutboxResult try_activate(const ActivationEnvelopeV1 &activation) override;
  // Record a control that live mode would have sent.
  OutboxResult try_control(const ControlIntent &control) override;
  // Record a fence request that live mode would have published.
  OutboxResult request_fence(const FenceRequestV1 &fence) override;
};
} // namespace atlas::execution
