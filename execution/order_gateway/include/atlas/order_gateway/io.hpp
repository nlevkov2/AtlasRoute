// Order gateway reactor service: asynchronous segment connections on the shared host.
//
// Purpose and responsibilities (spec §§7.2, 8.2, 9, 10.2, 12.1, 14, 15.4)
//   Own every socket, connection attempt, read scratch, frame assembly, active write,
//   byte cursor, directional command sequence, token-bucket estimate, heartbeat timer,
//   physical-receipt duplicate cache and reconnect backoff of up to four independent
//   segment sessions. Validate the handshake and established frame headers, publish
//   complete frames and exact transport facts to the core, claim the dispatch start gate
//   immediately before each new child frame, service stop fences with exact cursor
//   acknowledgements, and retire every operation before reporting a clean shutdown.
//
// Role in the architecture
//   An `engine_io::Service` attached to the shared `EngineIoHost`; it has no private
//   context or thread. It never decides OMS lifecycle, fills, cash, grants, risk or
//   holds: reports become facts only when the core applies them.
//
// Thread ownership
//   * Host thread: all socket/attempt/timer/cursor/sequence/bucket mutation, every
//     completion handler and every Service hook.
//   * Core thread: `push_new`, `push_control`, `pop_event`, `read_payload`,
//     `release_payload`, `set_core_applied`, `request_fence`, `request_shutdown`,
//     `latch`. These touch only SPSC lanes, the generation-checked RX pool and atomics.
//
// Lifetime and cancellation
//   Mutable reactor state lives in an internal object whose lifetime is bound to the
//   host: destroying this handle transfers it to the host graveyard, so a handler that
//   completes after the handle is gone still references valid storage. Each handler
//   captures its exact attempt and operation generation; a late completion of a retiring
//   attempt updates only that attempt's evidence and can never touch a replacement.
//   Closing cancels operations; storage is reused only after every operation that
//   referenced it completed.
#pragma once
#include <atlas/order_gateway/activation_permits.hpp>
#include <atlas/order_gateway/config.hpp>
#include <atlas/order_gateway/dispatch_gate.hpp>
#include <atomic>
#include <memory>
#include <vector>

namespace atlas::engine_io {
class EngineIoHost;
}

namespace atlas::order_gateway {

// Scope of one stop fence request.
struct FenceRequest {
  std::uint64_t generation = 0;  // monotone, idempotent by generation
  bool run = false;              // every session
  std::uint8_t session_mask = 0; // bit per session slot
  std::uint64_t parent_mask = 0; // bit per dispatch-view parent slot
};

// Capacity-independent fault latch observed by the core every turn.
struct IoLatch {
  std::uint64_t fault_generation = 0;
  std::uint64_t lost_events = 0;
  bool new_starts_blocked = false;
};

// Retirement/shutdown accounting snapshot (evidence).
//   outstanding_handles  RX pool slots currently occupied by any owner (core-held,
//                        reactor-held awaiting a deferred release, or in a lane).
//   deferred_releases    reactor-side releases waiting to win the pool lock.
//   pool_contention      pool operations that lost a try-lock (or an injected loss).
struct IoAccounting {
  std::uint64_t outstanding_operations = 0, outstanding_handles = 0;
  std::uint64_t deferred_releases = 0, pool_contention = 0;
  std::uint64_t live_attempts = 0, retired_attempts = 0;
  std::uint64_t event_high_water = 0, rx_pool_high_water = 0;
  bool shutdown_complete = false;
};

// Result of one core-side payload operation. The pool's try-lock reports only success
// or failure, so the reactor keeps a per-slot record of the generation the core owns:
// a handle that matches that record and still fails lost the lock (`contended`, retry
// later); a handle that does not match is invalid, stale or already released (`stale`,
// a definite ownership fault that retrying can never repair).
enum class PayloadAccess : std::uint8_t { ok = 0, contended = 1, stale = 2 };

// Test-only fault injection. Each nonzero counter makes the next N operations of that
// kind fail exactly as the real condition does (a lost pool try-lock, or a full safety
// lane), so the caller takes the same recovery path; production code never sets them.
// The pool exposes no lock and the lane no fill hook, so deterministic contention and
// queue-full tests cannot otherwise force these races.
struct IoFaultInjection {
  std::atomic<std::uint32_t> core_read{0}, core_release{0};
  std::atomic<std::uint32_t> reactor_acquire{0}, reactor_transfer{0}, reactor_release{0};
  std::atomic<std::uint32_t> control_push_full{0};
};

class OrderGatewayIo {
public:
  // Construct, preallocate every bounded structure and register with `host` (which must
  // not be started yet). Opens no socket. `permits` (optional, core-owned, outlives the
  // reactor) is claimed for every descriptor that carries a permit.
  static Result<std::unique_ptr<OrderGatewayIo>, Reason>
  create(std::shared_ptr<const ClientSettings> settings, engine_io::EngineIoHost &host,
         DispatchGate &gate, ActivationPermits *permits = nullptr);
  ~OrderGatewayIo();
  OrderGatewayIo(const OrderGatewayIo &) = delete;
  OrderGatewayIo &operator=(const OrderGatewayIo &) = delete;

  // --- core thread -------------------------------------------------------------------
  // Transfer one new-order intent; false = lane full (caller keeps ownership).
  bool push_new(const NewOrderDescriptor &order);
  // Transfer one management control/directive on the reserved safety lane.
  bool push_control(const ControlDescriptor &control);
  // Free slots in the safety lane (core thread; exact for the single producer).
  std::size_t control_lane_free() const;
  // Pop one event: lifecycle/fence lane first, then frames.
  bool pop_event(IoEvent &event);
  // Copy a pool payload into caller storage. `contended` = lost the try-lock, keep the
  // handle and retry; `stale` = not a handle the core currently owns.
  PayloadAccess read_payload(const contracts::PoolHandle &handle, std::vector<std::uint8_t> &out);
  // Release one core-owned payload. `contended` leaves ownership unchanged (retry);
  // `stale` = invalid, stale or duplicate release (nothing changes).
  PayloadAccess release_payload(const contracts::PoolHandle &handle);
  // Advance the core-applied report cursor Connect advertises on the next handshake.
  void set_core_applied(std::uint8_t slot, std::uint64_t original_sequence);
  // Publish a stop fence through the capacity-independent latch; never lost to a full lane.
  void request_fence(const FenceRequest &request);
  // Request shutdown: no new starts anywhere; management continues until host close.
  void request_shutdown();
  // Read the fault latch.
  IoLatch latch() const;
  // Read accounting counters (approximate while running; exact after retirement).
  IoAccounting accounting() const;
  // Test-only contention injection (see IoFaultInjection).
  IoFaultInjection &contention_injection_for_test();

  // Opaque reactor state (defined in io.cpp).
  struct Reactor;

private:
  explicit OrderGatewayIo(std::shared_ptr<Reactor> reactor);
  std::shared_ptr<Reactor> reactor_;
};

} // namespace atlas::order_gateway
