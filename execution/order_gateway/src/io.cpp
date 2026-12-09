// Order gateway reactor service implementation (spec §§7.2, 8, 9, 10, 12.1, 14, 15.4).
//
// Purpose and responsibilities
//   Implement `OrderGatewayIo`: bounded per-session connection attempts on the shared
//   EngineIoHost, asynchronous connect/read/write, exact framing and write cursors,
//   handshake and header validation, directional command sequencing, pacing estimates,
//   heartbeats, the dispatch start claim, stop fences and staged retirement.
//
// Thread and ownership model
//   * Everything in `Reactor` except the lanes, the RX pool and the atomics is touched
//     only on the host thread (completion handlers and Service hooks).
//   * Attempts are preallocated (two per session) and owned by the reactor. A handler
//     captures `Reactor*`, `Attempt*` and the attempt generation it was started under.
//     An attempt is reused only after every connect/read/write it started has completed
//     (RETIRED), so a canceled read's buffer is never recycled under it; the generation
//     check is defense in depth, not the lifetime mechanism.
//   * The reactor object's lifetime is bound to the host (graveyard on handle
//     destruction), so no handler can outlive the storage it references.
//
// Non-obvious decisions
//   * Zero versus pending bytes: an attempt's outcome is classified as zero/partial only
//     after its write completion retired with an exact count. While a canceled write is
//     still pending, the outcome is a provisional TRANSPORT_FAILED_UNKNOWN (revision 1)
//     that the callback later refines under the same attempt identity.
//   * Bytes before errors: every completion accounts `n` before acting on its error.
//   * Timer nonextension: all transport deadlines are absolute instants fixed when the
//     phase starts (connect, handshake, first byte of a frame, first write operation,
//     first paused read). Progress never moves them. Deadlines are evaluated in each host
//     turn (≤ 1 ms tick), so no stale timer heap exists.
//   * Sequence claim at start: a command sequence is assigned only when a frame is chosen
//     and claimed, after credit/gate/deadline checks, so controls overtake queued new
//     orders without holes.
//   * Fence race ordering: the core publishes the revoked view before raising the fence
//     latch; any claim that won the gate before that publication is an in-flight attempt
//     that the fence acknowledgement lists with its exact final outcome.
#include <algorithm>
#include <atlas/engine_io/host.hpp>
#include <atlas/order_gateway/credits.hpp>
#include <atlas/order_gateway/framing.hpp>
#include <atlas/order_gateway/io.hpp>
#include <atlas/order_gateway/session.hpp>
#include <atlas/queues/pool.hpp>
#include <atlas/queues/spsc.hpp>
#include <atlas/wire/codec.hpp>
#include <boost/asio.hpp>
#include <chrono>
#include <limits>

namespace atlas::order_gateway {
namespace asio = boost::asio;
using tcp = asio::ip::tcp;

namespace {

constexpr std::uint64_t kIoOwner = 1, kCoreOwner = 2;
constexpr std::uint32_t kRxPoolId = kRxPoolRegistryId;
constexpr std::size_t kNewPerTurn = 16, kControlsPerTurn = 16;

// Reactor monotonic clock (steady, independent of wall-clock corrections).
std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Fixed-capacity FIFO ring; no allocation after construction.
template <class T, std::size_t N> class Ring {
  std::array<T, N> items_{};
  std::size_t head_ = 0, count_ = 0;

public:
  // Append; false when full.
  bool push(const T &value) {
    if (count_ == N)
      return false;
    items_[(head_ + count_) % N] = value;
    ++count_;
    return true;
  }
  // Oldest element; precondition: not empty.
  T &front() { return items_[head_]; }
  // Element `i` from the front.
  T &at(std::size_t i) { return items_[(head_ + i) % N]; }
  // Remove the oldest element.
  void pop() {
    head_ = (head_ + 1) % N;
    --count_;
  }
  // Remove element `i` preserving order of the rest.
  void erase(std::size_t i) {
    for (std::size_t k = i; k + 1 < count_; ++k)
      at(k) = at(k + 1);
    --count_;
  }
  std::size_t size() const { return count_; }
  bool empty() const { return count_ == 0; }
  bool full() const { return count_ == N; }
};

// Map a dispatch-gate claim failure to its named unsent reason.
Reason claim_reason(ClaimFailure failure) {
  switch (failure) {
  case ClaimFailure::run_mismatch:
    return Reason::authorization_stale;
  case ClaimFailure::session_closed:
    return Reason::session_not_ready;
  case ClaimFailure::exhausted:
    return Reason::counter_exhausted;
  default:
    return Reason::dispatch_revoked;
  }
}

// Map a codec failure to the protocol reason codes.
Reason codec_reason(wire::Error error) {
  switch (error) {
  case wire::Error::length:
    return Reason::protocol_length;
  case wire::Error::version:
    return Reason::protocol_version;
  case wire::Error::type:
    return Reason::protocol_type;
  default:
    return Reason::protocol_body;
  }
}

// Whether a close reason may enter the bounded automatic reconnect loop. Identity,
// configuration, capability, epoch and integrity problems never retry blindly.
bool retryable(Reason reason) {
  switch (reason) {
  case Reason::connect_failed:
  case Reason::connect_timeout:
  case Reason::handshake_timeout:
  case Reason::peer_closed:
  case Reason::read_failed:
  case Reason::write_failed:
  case Reason::write_timeout:
  case Reason::frame_timeout:
  case Reason::heartbeat_expired:
  case Reason::ingress_stalled:
  case Reason::zero_progress:
  case Reason::dispatch_revoked:
    return true;
  default:
    return false;
  }
}

} // namespace

// One active frame write: immutable bytes live in the attempt's write buffer.
struct ActiveWrite {
  FrameRole role = FrameRole::none;
  ControlKind control{};
  std::uint8_t parent_slot = 0;
  std::uint64_t sequence = 0, start_ordinal = 0, authorization_revision = 0;
  std::array<std::uint8_t, 16> attempt_id{}, request_id{}, child_id{};
  WriteProgress progress;
  std::int64_t deadline = 0;
  std::uint32_t revision = 0;
  std::size_t length = 0;
};

// One connection attempt: socket, buffers, cursors and operation accounting.
struct Attempt {
  // Construct with the borrowed host executor; storage is reserved once here.
  explicit Attempt(const asio::any_io_executor &executor) : socket(executor) {
    write_buffer.reserve(kMaxFrameBytes);
    held.reserve(kMaxFrameBytes);
  }
  tcp::socket socket;
  std::uint8_t session = 0;
  AttemptState state = AttemptState::free;
  std::uint64_t incarnation = 0, generation = 0;
  std::array<std::uint8_t, 16> id{};
  std::array<std::uint8_t, kReadScratchBytes> scratch{};
  FrameAssembler assembler;
  std::vector<std::uint8_t> write_buffer;
  std::optional<ActiveWrite> active;
  // A validated inbound frame waiting for pool/lane capacity.
  std::vector<std::uint8_t> held;
  bool has_held = false;
  IoEvent held_event{};
  std::uint64_t tx_cursor = 0, rx_cursor = 0;
  bool connect_out = false, read_out = false, write_out = false;
  bool closing = false, ready = false, handshake_sent = false, read_paused = false,
       write_retry = false, read_retry = false;
  std::uint32_t zero_reads = 0;
  std::int64_t connect_deadline = 0, handshake_deadline = 0, last_valid_rx = 0, last_tx = 0,
               paused_since = 0;
  Reason close_reason = Reason::none;
  std::uint16_t local_port = 0, peer_port = 0;
  // Number of operations (connect/read/write) still referencing this attempt.
  std::uint32_t outstanding() const {
    return std::uint32_t{connect_out} + std::uint32_t{read_out} + std::uint32_t{write_out};
  }
};

// One fence-affected started attempt and its final outcome.
struct FenceRecord {
  std::array<std::uint8_t, 16> attempt_id{}, request_id{}, child_id{};
  std::uint64_t start_ordinal = 0, incarnation = 0;
  std::uint8_t outcome = 0, parent_slot = 0;
  bool final = false;
  std::uint64_t begin = 0, end = 0, intended_begin = 0, intended_end = 0;
};

// Reactor-side state of one segment session.
struct SessionIo {
  const SessionSettings *settings = nullptr;
  std::uint8_t slot = 0;
  enum class Phase {
    idle,
    connecting,
    active,
    backoff,
    failed,
    blocked,
    closed
  } phase = Phase::idle;
  std::array<std::unique_ptr<Attempt>, kAttemptsPerSession> attempts;
  int current = -1;
  bool ever_ready = false;
  std::uint64_t established_epoch = 0;
  std::uint64_t next_command_seq = 1, assigned_frontier = 0;
  TokenBucket new_bucket, control_bucket;
  Ring<NewOrderDescriptor, kPendingNewPerSession> pending_new;
  Ring<ControlDescriptor, kPendingControlPerSession> pending_control;
  std::uint64_t heartbeat_counter = 0;
  std::optional<std::uint64_t> echo_due;
  std::uint64_t last_echoed = 0;
  // Physical receipt on the current incarnation plus a direct-mapped duplicate cache.
  bool physical_anchored = false;
  std::uint64_t physical_last = 0;
  std::array<std::uint64_t, kPhysicalDuplicateCache> cache_sequence{};
  std::array<wire::Hash, kPhysicalDuplicateCache> cache_hash{};
  std::uint32_t episode_attempts = 0;
  std::int64_t retry_at = 0;
  std::uint64_t incarnation_counter = 0, attempt_counter = 0;
  std::uint64_t resumed_incarnation = 0; // core-authorized incarnation for new orders
  bool fence_block = false, fence_overflow = false;
  Ring<FenceRecord, kFenceAttemptsPerSession> fence_records;
};

// Pending stop fence being serviced.
struct PendingFence {
  std::uint64_t generation = 0;
  std::uint8_t session_mask = 0;
  std::uint64_t parent_mask = 0;
  bool run = false;
  std::int64_t deadline = 0;
};

struct OrderGatewayIo::Reactor final : engine_io::Service {
  std::shared_ptr<const ClientSettings> settings;
  engine_io::EngineIoHost *host = nullptr;
  DispatchGate *gate = nullptr;
  ActivationPermits *permits = nullptr; // optional core permit table (core-owned)
  asio::any_io_executor executor;
  // Lanes: core→reactor and reactor→core, one producer and one consumer each.
  queues::SpscQueue<NewOrderDescriptor, kNewLaneCapacity> new_lane;
  queues::SpscQueue<ControlDescriptor, kControlLaneCapacity> control_lane;
  queues::SpscQueue<IoEvent, kEventLaneCapacity> data_lane;
  queues::SpscQueue<IoEvent, kLifecycleLaneCapacity> lifecycle_lane;
  std::unique_ptr<queues::OwnedPool<kRxPoolSlots, kMaxFrameBytes>> rx_pool;
  // Occupied RX slots, counted from acquisition to successful release whatever the
  // owner, so a slot whose release was deferred still counts against the bound.
  std::atomic<std::uint64_t> rx_outstanding{0}, rx_high_water{0};
  // Generation of the handle the core owns per slot (0 = none). The reactor records it
  // after the transfer and before publication; the releasing side withdraws it before
  // the pool frees the slot. Only the owner of a slot touches its record, so the core
  // can tell a lost try-lock (record matches) from a stale handle (record differs).
  std::array<std::atomic<std::uint64_t>, kRxPoolSlots> core_generation{};
  // Reactor-side releases that lost the pool lock; host thread only, retried each turn.
  // A slot appears at most once, so one entry per slot can never overflow.
  Ring<contracts::PoolHandle, kRxPoolSlots> deferred_releases;
  std::atomic<std::uint64_t> deferred_count{0}, pool_contention{0};
  IoFaultInjection inject;
  std::array<SessionIo, kMaxSessions> sessions;
  std::size_t session_count = 0;
  // Atomics shared with the core thread.
  std::array<std::atomic<std::uint64_t>, kMaxSessions> core_applied{};
  std::atomic<std::uint64_t> fence_generation{0}, fence_session_mask{0}, fence_parent_mask{0};
  std::atomic<bool> fence_run{false}, shutdown_requested{false};
  std::atomic<std::uint64_t> fault_generation{0}, lost_events{0}, event_high_water{0};
  std::atomic<bool> new_starts_blocked{false};
  std::atomic<std::uint64_t> live_attempts{0}, retired_attempts{0}, outstanding_ops{0};
  std::atomic<bool> shutdown_complete{false};
  // Host-thread-only state.
  std::uint64_t owner_sequence = 0, start_ordinal = 0, generation_counter = 0;
  std::uint64_t observed_fence = 0;
  std::optional<PendingFence> fence;
  bool quiescing = false, closing_all = false, shutdown_acked = false;
  std::size_t next_session = 0;

  // ---------------------------------------------------------------------------------
  // Event publication
  // ---------------------------------------------------------------------------------

  // Stamp the reactor-owned owner sequence.
  void stamp(IoEvent &event) { event.owner_sequence = ++owner_sequence; }

  // Publish on the reserved lifecycle lane; a full lane latches an explicit fault and
  // stops new starts everywhere rather than silently losing a transport fact.
  void lifecycle(IoEvent event) {
    stamp(event);
    if (!lifecycle_lane.try_push(event)) {
      if (event.length != 0)
        release_reactor_handle(event.payload);
      lost_events.fetch_add(1, std::memory_order_relaxed);
      fault_generation.fetch_add(1, std::memory_order_acq_rel);
      new_starts_blocked.store(true, std::memory_order_release);
      return;
    }
    const auto depth = kLifecycleLaneCapacity - lifecycle_lane.write_available();
    note_high_water(event_high_water, depth);
  }

  // Track a monotone high-water mark.
  static void note_high_water(std::atomic<std::uint64_t> &mark, std::uint64_t value) {
    auto seen = mark.load(std::memory_order_relaxed);
    while (value > seen && !mark.compare_exchange_weak(seen, value, std::memory_order_relaxed)) {
    }
  }

  // Consume one injected try-lock loss of the given kind (test-only; normally zero).
  static bool injected(std::atomic<std::uint32_t> &counter) {
    auto left = counter.load(std::memory_order_acquire);
    while (left != 0 && !counter.compare_exchange_weak(left, left - 1, std::memory_order_acq_rel)) {
    }
    return left != 0;
  }

  // Release a handle the reactor holds (its own, or a core-owned one it never
  // published). A lost try-lock keeps the slot occupied and retries on later turns; the
  // slot is never forgotten and never counted free before the pool frees it.
  void defer_release(const contracts::PoolHandle &handle) {
    if (!injected(inject.reactor_release) && rx_pool->release(handle)) {
      rx_outstanding.fetch_sub(1, std::memory_order_acq_rel);
      return;
    }
    pool_contention.fetch_add(1, std::memory_order_relaxed);
    deferred_releases.push(handle);
    deferred_count.store(deferred_releases.size(), std::memory_order_release);
  }

  // Retry every deferred reactor release once (bounded by the pool size).
  void retry_deferred_releases() {
    for (std::size_t n = deferred_releases.size(); n != 0; --n) {
      const auto handle = deferred_releases.front();
      deferred_releases.pop();
      if (!injected(inject.reactor_release) && rx_pool->release(handle))
        rx_outstanding.fetch_sub(1, std::memory_order_acq_rel);
      else {
        pool_contention.fetch_add(1, std::memory_order_relaxed);
        deferred_releases.push(handle);
      }
    }
    deferred_count.store(deferred_releases.size(), std::memory_order_release);
  }

  // Undo a reactor-acquired, core-transferred handle that was never published. The
  // core never saw it, so withdrawing the ownership record cannot race a core release.
  void release_reactor_handle(const contracts::PoolHandle &handle) {
    core_generation[handle.slot].store(0, std::memory_order_release);
    defer_release(handle);
  }

  // Whether `handle` names exactly the generation the core currently owns.
  bool core_owns(const contracts::PoolHandle &handle) const {
    return handle.pool == kRxPoolId && handle.slot < kRxPoolSlots && handle.owner == kCoreOwner &&
           handle.generation != 0 &&
           core_generation[handle.slot].load(std::memory_order_acquire) == handle.generation;
  }

  // Copy bytes into an RX pool slot owned by the core. `reserved` may use the evidence
  // reserve; ordinary frames leave it untouched. nullopt = no capacity or a lost
  // try-lock; the caller holds the bytes and retries on a later turn.
  std::optional<contracts::PoolHandle> pool_copy(std::span<const std::uint8_t> bytes,
                                                 bool reserved) {
    const auto limit = reserved ? kRxPoolSlots : kRxPoolSlots - kRxReservedSlots;
    if (rx_outstanding.load(std::memory_order_acquire) >= limit || bytes.size() > kMaxFrameBytes)
      return std::nullopt;
    if (injected(inject.reactor_acquire)) {
      pool_contention.fetch_add(1, std::memory_order_relaxed);
      return std::nullopt;
    }
    auto slot = rx_pool->acquire(kIoOwner, bytes);
    if (!slot)
      return std::nullopt; // contention or exhaustion: retry on a later turn
    // Count at acquisition: the core may release the instant it dequeues, and a slot
    // whose release is deferred below must stay counted until the pool frees it.
    const auto held = rx_outstanding.fetch_add(1, std::memory_order_acq_rel) + 1;
    note_high_water(rx_high_water, held);
    std::optional<contracts::PoolHandle> moved;
    if (!injected(inject.reactor_transfer))
      moved = rx_pool->transfer(*slot, kCoreOwner);
    if (!moved) {
      // The reactor still owns the slot under its own generation: release (or defer).
      pool_contention.fetch_add(1, std::memory_order_relaxed);
      defer_release(*slot);
      return std::nullopt;
    }
    // Record core ownership before the descriptor is published (release ordering pairs
    // with the core's acquire in core_owns()).
    core_generation[moved->slot].store(moved->generation, std::memory_order_release);
    return moved;
  }

  // ---------------------------------------------------------------------------------
  // Attempt lifecycle
  // ---------------------------------------------------------------------------------

  // Generate a reactor-owned connection-attempt identity (disjoint from core IDs).
  std::array<std::uint8_t, 16> connection_id(SessionIo &s) {
    const auto counter =
        (std::uint64_t{s.slot} + 1) << 56 | std::uint64_t{1} << 55 | ++s.attempt_counter;
    return CommandId::generated(settings->id_prefix, counter).value().bytes();
  }

  // Base event for an attempt.
  IoEvent event_for(const SessionIo &s, const Attempt &a, EventKind kind) const {
    IoEvent e;
    e.kind = kind;
    e.session_slot = s.slot;
    e.incarnation = a.incarnation;
    e.attempt_generation = a.generation;
    e.attempt_id = a.id;
    return e;
  }

  // Allocate a free attempt for a session; at most one current plus one retiring.
  Attempt *allocate(SessionIo &s) {
    for (std::size_t k = 0; k < kAttemptsPerSession; ++k) {
      auto &candidate = *s.attempts[k];
      if (candidate.state == AttemptState::free || candidate.state == AttemptState::retired) {
        s.current = static_cast<int>(k);
        return &candidate;
      }
    }
    return nullptr; // a predecessor has not retired: never allocate a third
  }

  // The session's current attempt or null.
  Attempt *current(SessionIo &s) {
    return s.current < 0 ? nullptr : s.attempts[static_cast<std::size_t>(s.current)].get();
  }

  // Begin a connection attempt: open, configure and asynchronously connect.
  void start_connect(SessionIo &s, std::int64_t now) {
    if (closing_all || quiescing || shutdown_requested.load(std::memory_order_acquire) ||
        s.phase == SessionIo::Phase::failed || s.phase == SessionIo::Phase::blocked)
      return;
    auto *a = allocate(s);
    if (!a)
      return; // retry from housekeeping once the predecessor retires
    if (s.incarnation_counter == std::numeric_limits<std::uint64_t>::max() ||
        generation_counter == std::numeric_limits<std::uint64_t>::max()) {
      fail_session(s, Reason::counter_exhausted);
      return;
    }
    a->session = s.slot;
    a->state = AttemptState::allocated;
    a->incarnation = ++s.incarnation_counter;
    a->generation = ++generation_counter;
    a->id = connection_id(s);
    a->assembler.reset();
    a->assembler.set_max_frame(settings->max_frame_bytes);
    a->write_buffer.clear();
    a->active.reset();
    a->held.clear();
    a->has_held = false;
    a->tx_cursor = a->rx_cursor = 0;
    a->connect_out = a->read_out = a->write_out = false;
    a->closing = a->ready = a->handshake_sent = a->read_paused = false;
    a->write_retry = a->read_retry = false;
    a->zero_reads = 0;
    a->last_valid_rx = a->last_tx = a->paused_since = 0;
    a->handshake_deadline = 0;
    a->close_reason = Reason::none;
    a->local_port = a->peer_port = 0;
    live_attempts.fetch_add(1, std::memory_order_relaxed);
    ++s.episode_attempts;
    s.phase = SessionIo::Phase::connecting;
    s.physical_anchored = false;
    s.echo_due.reset();
    boost::system::error_code error;
    const auto address = asio::ip::make_address(s.settings->address, error);
    if (error) {
      // Admission requires numeric literals; failing here is a configuration fault.
      close_attempt(s, *a, Reason::route_mismatch, 0);
      return;
    }
    const tcp::endpoint peer(address, s.settings->port);
    a->socket.open(peer.protocol(), error);
    if (!error)
      a->socket.set_option(tcp::no_delay(true), error);
    if (!error && settings->test_send_buffer > 0)
      a->socket.set_option(asio::socket_base::send_buffer_size(settings->test_send_buffer), error);
    if (error) {
      close_attempt(s, *a, Reason::connect_failed, error.value());
      return;
    }
    // Blocking linger stays disabled (the default); kernel buffer sizes are recorded by
    // the caller from the socket if needed — they are capacity, not acceptance.
    a->state = AttemptState::connect_pending;
    a->connect_deadline = now + settings->deadlines.connect_ns;
    a->connect_out = true;
    outstanding_ops.fetch_add(1, std::memory_order_relaxed);
    const auto generation = a->generation;
    a->socket.async_connect(peer, [this, a, generation](const boost::system::error_code &ec) {
      on_connect(*a, generation, ec);
    });
  }

  // Connect completion: handshake begins or the attempt closes.
  void on_connect(Attempt &a, std::uint64_t generation, const boost::system::error_code &ec) {
    a.connect_out = false;
    outstanding_ops.fetch_sub(1, std::memory_order_relaxed);
    auto &s = sessions[a.session];
    if (a.generation != generation || a.closing) {
      check_retired(s, a);
      return;
    }
    if (ec) {
      close_attempt(s, a, Reason::connect_failed, ec.value());
      return;
    }
    const auto now = now_ns();
    boost::system::error_code ignored;
    a.local_port = a.socket.local_endpoint(ignored).port();
    a.peer_port = a.socket.remote_endpoint(ignored).port();
    a.state = AttemptState::handshake_io;
    a.handshake_deadline = now + settings->deadlines.handshake_ns;
    a.last_tx = now;
    auto e = event_for(s, a, EventKind::connected);
    e.value = a.local_port;
    e.value2 = a.peer_port;
    lifecycle(e);
    arm_read(s, a);
    start_next_frame(s, now);
  }

  // Close an attempt on the host thread, retaining evidence; storage stays owned until
  // every pending operation retires.
  void close_attempt(SessionIo &s, Attempt &a, Reason reason, std::int32_t os_error,
                     bool core_requested = false) {
    if (a.closing)
      return;
    a.closing = true;
    a.close_reason = reason;
    a.state = AttemptState::closing;
    boost::system::error_code ignored;
    if (a.socket.is_open()) {
      a.socket.cancel(ignored);
      // Local shutdown without blocking linger, then close. Cancellation does not free
      // storage: completions still arrive and are accounted.
      a.socket.shutdown(tcp::socket::shutdown_both, ignored);
      a.socket.close(ignored);
    }
    const auto now = now_ns();
    // Active write evidence.
    if (a.active) {
      if (a.write_out) {
        // The canceled operation's count is unknown until its callback: provisional only.
        emit_outcome(s, a, *a.active, false, reason, os_error);
      } else {
        emit_outcome(s, a, *a.active, true, reason, os_error);
        a.active.reset();
      }
    }
    const bool is_current =
        s.current >= 0 && s.attempts[static_cast<std::size_t>(s.current)].get() == &a;
    // Reconnect never resends queued pre-disconnect intents: they become unsent.
    if (is_current) {
      flush_pending(s, Reason::session_closed);
      s.current = -1;
    }
    // Retain the exact incomplete RX tail (and any held frame) as evidence.
    auto closed = event_for(s, a, EventKind::attempt_closed);
    closed.reason = reason;
    closed.os_error = os_error;
    closed.value = a.tx_cursor;
    closed.value2 = a.rx_cursor;
    closed.stream_begin = a.assembler.stream_offset() - a.assembler.retained_tail().size();
    closed.stream_end = a.assembler.stream_offset();
    const auto tail = a.assembler.retained_tail();
    if (!tail.empty()) {
      if (auto handle = pool_copy(tail, true)) {
        closed.payload = *handle;
        closed.length = static_cast<std::uint32_t>(tail.size());
        closed.flags |= kFlagPartialTail;
      } else {
        closed.flags |= kFlagEvidenceLost;
      }
    }
    if (a.has_held) {
      // A complete validated frame that never reached the core is lost evidence; the
      // reducer's recovery must reconcile it (it is never silently dropped).
      closed.flags |= kFlagEvidenceLost;
      a.has_held = false;
    }
    const bool restart = !retryable(reason) && reason != Reason::shutdown && !core_requested;
    if (is_current && !closing_all && reason != Reason::shutdown && !core_requested) {
      // `episode_attempts` counts connection attempts since the core last resumed this
      // session (a TCP connection alone is never episode success). After a resumed
      // connection is lost it is zero: reconnect immediately; the first and second failed
      // attempts back off 100 ms and 200 ms; exhaustion blocks for explicit restart.
      const auto used = s.episode_attempts;
      if (restart) {
        s.phase = SessionIo::Phase::failed;
        closed.flags |= kFlagRestartRequired;
      } else if (used >= settings->deadlines.reconnect_attempts) {
        s.phase = SessionIo::Phase::blocked;
        // Both flags together mean "retryable reason, but the episode is exhausted".
        closed.flags |= kFlagRestartRequired | kFlagRetryable;
      } else {
        s.phase = SessionIo::Phase::backoff;
        s.retry_at = used == 0   ? now
                     : used == 1 ? now + settings->deadlines.backoff_first_ns
                                 : now + settings->deadlines.backoff_second_ns;
        closed.flags |= kFlagRetryable;
      }
    } else if (is_current && core_requested) {
      s.phase = SessionIo::Phase::idle;
    }
    lifecycle(closed);
    check_retired(s, a);
  }

  // Retire an attempt once no operation references it any longer.
  void check_retired(SessionIo &s, Attempt &a) {
    if (!a.closing || a.outstanding() != 0 || a.state == AttemptState::retired)
      return;
    if (a.active) {
      // The last write callback retired: classify with its exact count.
      emit_outcome(s, a, *a.active, true, a.close_reason, 0);
      a.active.reset();
    }
    a.state = AttemptState::retired;
    live_attempts.fetch_sub(1, std::memory_order_relaxed);
    retired_attempts.fetch_add(1, std::memory_order_relaxed);
    auto e = event_for(s, a, EventKind::attempt_retired);
    e.reason = a.close_reason;
    e.value = a.tx_cursor;
    e.value2 = a.rx_cursor;
    e.flags |= kFlagFinal;
    lifecycle(e);
    maybe_ack_shutdown();
  }

  // Fail a session without blind retry.
  void fail_session(SessionIo &s, Reason reason) {
    if (auto *a = current(s))
      close_attempt(s, *a, reason, 0);
    s.phase = SessionIo::Phase::failed;
  }

  // ---------------------------------------------------------------------------------
  // Read path
  // ---------------------------------------------------------------------------------

  // Arm the single outstanding read when the attempt can accept bytes.
  void arm_read(SessionIo &s, Attempt &a) {
    if (a.read_out || a.closing || a.read_paused || a.assembler.has_pending_input() || a.has_held)
      return;
    a.read_out = true;
    outstanding_ops.fetch_add(1, std::memory_order_relaxed);
    const auto generation = a.generation;
    a.socket.async_read_some(
        asio::buffer(a.scratch),
        [this, &a, generation](const boost::system::error_code &ec, std::size_t n) {
          on_read(a, generation, ec, n);
        });
    (void)s;
  }

  // Read completion: frame the transferred bytes first, then act on the status.
  void on_read(Attempt &a, std::uint64_t generation, const boost::system::error_code &ec,
               std::size_t n) {
    a.read_out = false;
    outstanding_ops.fetch_sub(1, std::memory_order_relaxed);
    auto &s = sessions[a.session];
    const auto now = now_ns();
    if (n > 0) {
      if (a.rx_cursor > std::numeric_limits<std::uint64_t>::max() - n) {
        close_attempt(s, a, Reason::counter_exhausted, 0);
        check_retired(s, a);
        return;
      }
      a.rx_cursor += n;
      a.zero_reads = 0;
      a.assembler.offer(std::span<const std::uint8_t>(a.scratch.data(), n), now);
      // On an error (or after close) every complete preceding frame is still framed and
      // published before the close; the final incomplete prefix stays raw evidence.
      process_frames(s, a, ec || a.closing || a.generation != generation);
    }
    if (a.generation != generation || a.closing) {
      check_retired(s, a);
      return;
    }
    if (ec) {
      close_attempt(s, a, ec == asio::error::eof ? Reason::peer_closed : Reason::read_failed,
                    ec.value());
      return;
    }
    if (n == 0) {
      // A zero-byte success makes no progress: one deferred retry, then fail.
      if (++a.zero_reads >= 2) {
        close_attempt(s, a, Reason::zero_progress, 0);
        return;
      }
      a.read_retry = true;
      return;
    }
    if (!a.assembler.has_pending_input() && !a.has_held)
      arm_read(s, a);
    else if (!a.read_paused) {
      a.read_paused = true;
      a.paused_since = now;
    }
  }

  // Frame pending input within the fairness budget. `drain` ignores the per-turn budget
  // (bounded by the 8 KiB scratch) so a closing attempt publishes every complete frame.
  void process_frames(SessionIo &s, Attempt &a, bool drain) {
    std::size_t frames = 0, bytes = 0;
    while (!a.closing || drain) {
      if (a.has_held && !publish_held(s, a))
        break;
      if (!a.assembler.has_pending_input())
        break;
      if (!drain && (frames >= kFramesPerTurn || bytes >= kFramingBytesPerTurn))
        break;
      auto result = a.assembler.next();
      if (result.status == FrameAssembler::Status::need_more)
        break;
      if (result.status != FrameAssembler::Status::frame) {
        // Bad declared length: complete earlier frames were already published; the bad
        // bytes are retained by the assembler and the untrusted stream closes.
        if (!a.closing)
          close_attempt(s, a,
                        result.status == FrameAssembler::Status::overflow
                            ? Reason::counter_exhausted
                            : Reason::protocol_length,
                        0);
        break;
      }
      ++frames;
      bytes += result.frame.size();
      handle_frame(s, a, result);
      if (a.closing && !drain)
        break;
    }
    if (!a.assembler.has_pending_input() && !a.has_held) {
      if (a.read_paused) {
        a.read_paused = false;
        a.paused_since = 0;
      }
    } else if (!a.read_paused) {
      a.read_paused = true;
      a.paused_since = now_ns();
    }
  }

  // Validate one complete inbound frame and publish it.
  void handle_frame(SessionIo &s, Attempt &a, const FrameAssembler::Result &frame) {
    const auto decoded = wire::decode_gateway(frame.frame);
    if (!decoded || decoded.consumed != frame.frame.size()) {
      if (!a.closing)
        close_attempt(s, a, decoded ? Reason::protocol_body : codec_reason(decoded.error), 0);
      return;
    }
    const auto &f = *decoded.frame;
    const auto type = static_cast<std::uint16_t>(f.payload.index() + 1);
    IoEvent e = event_for(s, a, EventKind::frame_received);
    e.wire_type = type;
    e.sequence = f.wire_sequence;
    e.stream_begin = frame.stream_begin;
    e.stream_end = frame.stream_end;
    e.first_ns = frame.first_ns;
    e.final_ns = frame.final_ns;
    if (a.closing)
      e.flags |= kFlagStaleIncarnation;
    // A header claiming another run or endpoint is an integrity fault: never rerouted.
    if (f.run_id != s.settings->run_id || f.endpoint_id != s.settings->endpoint) {
      if (!a.closing)
        close_attempt(s, a, Reason::identity_mismatch, 0);
      return;
    }
    if (!a.ready) {
      // Handshake: only a sequence-zero Ready or refusal is admissible.
      if (f.wire_sequence != 0) {
        if (!a.closing)
          close_attempt(s, a, Reason::protocol_type, 0);
        return;
      }
      if (std::holds_alternative<wire::SessionReady>(f.payload)) {
        const auto verdict =
            validate_ready(*s.settings, settings->deadlines, f, s.assigned_frontier);
        e.kind = EventKind::handshake_ready;
        e.role = FrameRole::handshake;
        e.value = s.assigned_frontier;
        e.value2 = std::get<wire::SessionReady>(f.payload).next_command_seq;
        e.reason = verdict;
        if (auto handle = pool_copy(frame.frame, true)) {
          e.payload = *handle;
          e.length = static_cast<std::uint32_t>(frame.frame.size());
        } else {
          e.flags |= kFlagEvidenceLost;
        }
        lifecycle(e);
        if (verdict != Reason::none) {
          if (!a.closing)
            close_attempt(s, a, verdict, 0);
          return;
        }
        establish(s, a, std::get<wire::SessionReady>(f.payload), f.session_epoch);
        return;
      }
      if (std::holds_alternative<wire::Reject>(f.payload)) {
        // Sequence-zero refusal: publish it for the core, then close without blind retry.
        e.role = FrameRole::handshake;
        publish_frame(s, a, e, frame.frame, true);
        if (!a.closing)
          close_attempt(s, a, Reason::handshake_refused, 0);
        return;
      }
      if (!a.closing)
        close_attempt(s, a, Reason::protocol_type, 0);
      return;
    }
    // Established session: exact epoch and positive sequence.
    if (f.session_epoch != s.established_epoch || f.wire_sequence == 0) {
      if (!a.closing)
        close_attempt(s, a, Reason::identity_mismatch, 0);
      return;
    }
    const auto sequence = f.wire_sequence;
    const auto digest =
        atlas::sha256(std::string_view(reinterpret_cast<const char *>(frame.frame.data()),
                                       frame.frame.size()))
            .bytes;
    const auto cache = sequence % kPhysicalDuplicateCache;
    if (!a.closing) {
      if (!s.physical_anchored) {
        // The first positive frame of a connection anchors physical receipt.
        s.physical_anchored = true;
        s.physical_last = sequence;
      } else if (sequence <= s.physical_last) {
        if (s.cache_sequence[cache] == sequence) {
          if (s.cache_hash[cache] != digest) {
            close_attempt(s, a, Reason::integrity_conflict, 0);
            return;
          }
          e.flags |= kFlagDuplicate;
        } else {
          // Outside retained physical history: explicitly unverifiable, never accepted
          // silently; the reducer requires recovery unless its digest history proves it.
          e.flags |= kFlagUnverifiableDuplicate;
        }
      } else {
        if (sequence > s.physical_last + 1)
          e.flags |= kFlagPhysicalGap;
        s.physical_last = sequence;
      }
    }
    s.cache_sequence[cache] = sequence;
    s.cache_hash[cache] = digest;
    if (!a.closing)
      a.last_valid_rx = frame.final_ns;
    if (const auto *heartbeat = std::get_if<wire::Heartbeat>(&f.payload)) {
      e.role = FrameRole::heartbeat;
      // One echo per distinct heartbeat token; a flood cannot allocate controls.
      if (!heartbeat->echo_id && !a.closing && heartbeat->heartbeat_id != s.last_echoed)
        s.echo_due = heartbeat->heartbeat_id;
    }
    publish_frame(s, a, e, frame.frame, false);
  }

  // Publish a frame event; on missing capacity hold the frame and pause reads.
  void publish_frame(SessionIo &s, Attempt &a, IoEvent e, std::span<const std::uint8_t> bytes,
                     bool reserved) {
    auto handle = data_lane.write_available() > 0 ? pool_copy(bytes, reserved) : std::nullopt;
    if (handle) {
      e.payload = *handle;
      e.length = static_cast<std::uint32_t>(bytes.size());
      stamp(e);
      if (data_lane.try_push(e)) {
        note_high_water(event_high_water, kEventLaneCapacity - data_lane.write_available());
        return;
      }
      release_reactor_handle(*handle);
    }
    // Keep the frame owned by the attempt; reads pause until capacity returns. The
    // ingress-stall deadline still runs, and other sessions keep being serviced.
    a.held.assign(bytes.begin(), bytes.end());
    a.held_event = e;
    a.has_held = true;
    if (!a.read_paused) {
      a.read_paused = true;
      a.paused_since = now_ns();
    }
    (void)s;
  }

  // Retry publishing a held frame; true once it is published.
  bool publish_held(SessionIo &s, Attempt &a) {
    if (data_lane.write_available() == 0)
      return false;
    auto handle = pool_copy(a.held, false);
    if (!handle)
      return false;
    auto e = a.held_event;
    e.payload = *handle;
    e.length = static_cast<std::uint32_t>(a.held.size());
    stamp(e);
    if (!data_lane.try_push(e)) {
      release_reactor_handle(*handle);
      return false;
    }
    a.has_held = false;
    a.held.clear();
    (void)s;
    return true;
  }

  // Ready accepted: establish sequencing, pacing estimates and liveness.
  void establish(SessionIo &s, Attempt &a, const wire::SessionReady &ready, std::uint64_t epoch) {
    const auto now = now_ns();
    const bool resume = s.ever_ready;
    a.ready = true;
    a.state = AttemptState::active_io;
    a.last_valid_rx = now;
    s.ever_ready = true;
    s.established_epoch = epoch;
    // New controls use the server's authoritative expected sequence after it serialized
    // the old connection. Old ambiguous NewOrders are never re-inserted at that position.
    s.next_command_seq = ready.next_command_seq;
    s.physical_anchored = false;
    s.phase = SessionIo::Phase::active;
    const auto &policy = settings->credits;
    const auto &limits = ready.limits;
    // Lower negotiated limits win. A resumed estimate starts at zero because the
    // server's buckets survive disconnect.
    s.new_bucket = TokenBucket(std::min(policy.new_rate, limits.new_rate),
                               std::min(policy.new_burst, limits.new_burst), !resume, now);
    s.control_bucket =
        TokenBucket(std::min(policy.control_rate, limits.control_rate),
                    std::min(policy.control_burst, limits.control_burst), !resume, now);
    a.assembler.set_max_frame(
        std::min<std::uint64_t>(limits.max_frame_bytes, settings->max_frame_bytes));
    start_next_frame(s, now);
  }

  // ---------------------------------------------------------------------------------
  // Write path
  // ---------------------------------------------------------------------------------

  // Encode one frame into the attempt's immutable write buffer.
  bool encode_into(Attempt &a, wire::GatewayPayload payload, std::uint64_t epoch,
                   std::uint64_t sequence, const SessionIo &s) {
    auto bytes = wire::encode(wire::GatewayFrame{s.settings->run_id, epoch, sequence,
                                                 s.settings->endpoint, std::move(payload)});
    if (!bytes || bytes.value().size() > kMaxFrameBytes)
      return false;
    a.write_buffer.assign(bytes.value().begin(), bytes.value().end());
    return true;
  }

  // Claim the next command sequence; exhaustion fails the session (never wraps).
  std::optional<std::uint64_t> claim_sequence(SessionIo &s) {
    if (s.next_command_seq == std::numeric_limits<std::uint64_t>::max()) {
      fail_session(s, Reason::counter_exhausted);
      return std::nullopt;
    }
    const auto sequence = s.next_command_seq++;
    s.assigned_frontier = std::max(s.assigned_frontier, sequence);
    return sequence;
  }

  // Begin writing the encoded frame now in the write buffer.
  void begin_write(SessionIo &s, Attempt &a, ActiveWrite active, std::int64_t now,
                   std::int64_t validity_deadline = 0) {
    auto progress = WriteProgress::begin(a.tx_cursor, a.write_buffer.size());
    if (!progress) {
      close_attempt(s, a, Reason::counter_exhausted, 0);
      return;
    }
    active.progress = *progress;
    active.length = a.write_buffer.size();
    // Fixed from the first operation claim; partial progress never restarts it.
    active.deadline = now + settings->deadlines.frame_write_ns;
    if (validity_deadline > 0)
      active.deadline = std::min(active.deadline, validity_deadline);
    a.active = active;
    issue_write(s, a);
  }

  // Issue one async_write_some for exactly the remaining suffix of the current frame.
  void issue_write(SessionIo &s, Attempt &a) {
    auto &active = *a.active;
    const auto offset = static_cast<std::size_t>(active.progress.completed());
    auto size = static_cast<std::size_t>(active.progress.remaining());
    if (settings->test_write_slice != 0)
      size = std::min(size, settings->test_write_slice);
    active.progress.initiated();
    a.write_out = true;
    a.write_retry = false;
    outstanding_ops.fetch_add(1, std::memory_order_relaxed);
    const auto generation = a.generation;
    a.socket.async_write_some(
        asio::buffer(a.write_buffer.data() + offset, size),
        [this, &a, generation](const boost::system::error_code &ec, std::size_t n) {
          on_write(a, generation, ec, n);
        });
    (void)s;
  }

  // Write completion: account bytes first, then the error, deadline or fence.
  void on_write(Attempt &a, std::uint64_t generation, const boost::system::error_code &ec,
                std::size_t n) {
    a.write_out = false;
    outstanding_ops.fetch_sub(1, std::memory_order_relaxed);
    auto &s = sessions[a.session];
    if (!a.active) {
      check_retired(s, a);
      return;
    }
    auto &active = *a.active;
    const auto range = active.progress.complete(n, static_cast<bool>(ec));
    if (range) {
      a.tx_cursor = range->second;
      if (!active.progress.done() || ec) {
        // Partial ranges are published for stop cursors and trace records.
        auto progress = event_for(s, a, EventKind::transport_progress);
        progress.role = active.role;
        progress.sequence = active.sequence;
        progress.attempt_id = active.role == FrameRole::new_order ? active.attempt_id : a.id;
        progress.child_id = active.child_id;
        progress.request_id = active.request_id;
        progress.stream_begin = range->first;
        progress.stream_end = range->second;
        progress.flags |= kFlagHasTxRange;
        lifecycle(progress);
      }
    }
    if (a.generation != generation || a.closing) {
      // The close already published a provisional outcome; check_retired publishes the
      // refined final classification with this exact count.
      check_retired(s, a);
      return;
    }
    if (ec) {
      close_attempt(s, a, Reason::write_failed, ec.value());
      return;
    }
    const auto now = now_ns();
    if (active.progress.done()) {
      emit_outcome(s, a, active, true, Reason::none, 0);
      a.active.reset();
      a.last_tx = now;
      start_next_frame(s, now);
      return;
    }
    if (n == 0) {
      // Zero progress without error: one deferred retry, then fail the attempt.
      if (active.progress.zero_progress() >= 2) {
        close_attempt(s, a, Reason::zero_progress, 0);
        return;
      }
      a.write_retry = true;
      return;
    }
    issue_write(s, a);
  }

  // Publish an outcome for an active frame. `final` false = provisional while pending.
  void emit_outcome(SessionIo &s, Attempt &a, ActiveWrite &active, bool final, Reason reason,
                    std::int32_t os_error) {
    if (active.role != FrameRole::new_order && active.role != FrameRole::control) {
      if (!final || active.progress.done())
        return; // heartbeat/handshake completions are cursor facts only
    }
    ++active.revision;
    IoEvent e = event_for(s, a,
                          active.role == FrameRole::control ? EventKind::control_outcome
                                                            : EventKind::transport_outcome);
    e.role = active.role;
    e.reason = reason;
    e.os_error = os_error;
    e.outcome_kind = static_cast<std::uint8_t>(active.progress.classify());
    e.outcome_revision = active.revision;
    e.flags |= final ? kFlagFinal : kFlagProvisional;
    e.sequence = active.sequence;
    if (active.role == FrameRole::new_order)
      e.attempt_id = active.attempt_id;
    e.request_id = active.request_id;
    e.child_id = active.child_id;
    const auto [intended_begin, intended_end] = active.progress.intended();
    e.intended_begin = intended_begin;
    e.intended_end = intended_end;
    if (const auto ok = active.progress.successful()) {
      e.stream_begin = ok->first;
      e.stream_end = ok->second;
      e.flags |= kFlagHasTxRange;
    }
    e.value = a.tx_cursor;
    e.value2 = active.start_ordinal;
    e.wire_type = static_cast<std::uint16_t>(active.control);
    lifecycle(e);
    if (final && active.role == FrameRole::new_order) {
      // Record for fence acknowledgement.
      for (std::size_t i = 0; i < s.fence_records.size(); ++i) {
        auto &record = s.fence_records.at(i);
        if (record.attempt_id == active.attempt_id &&
            record.start_ordinal == active.start_ordinal) {
          record.final = true;
          record.outcome = e.outcome_kind;
          record.begin = e.stream_begin;
          record.end = e.stream_end;
        }
      }
    }
  }

  // Publish an unsent disposition for an intent rejected before any operation started.
  void unsent_new(SessionIo &s, const NewOrderDescriptor &order, Reason reason,
                  std::uint64_t fence_generation = 0) {
    IoEvent e;
    e.kind = EventKind::unsent_disposition;
    e.role = FrameRole::new_order;
    e.session_slot = s.slot;
    e.reason = reason;
    e.attempt_id = order.attempt_id;
    e.request_id = order.request_id;
    e.child_id = order.child_id;
    e.value = order.authorization_revision;
    e.value2 = fence_generation;
    e.outcome_kind =
        static_cast<std::uint8_t>(contracts::TransportOutcomeKind::rejected_before_send);
    e.flags |= kFlagFinal;
    if (fence_generation != 0)
      e.flags |= kFlagFenceAffected;
    lifecycle(e);
  }

  // Publish an unsent disposition for a control that never started.
  void unsent_control(SessionIo &s, const ControlDescriptor &control, Reason reason) {
    IoEvent e;
    e.kind = EventKind::control_outcome;
    e.role = FrameRole::control;
    e.session_slot = s.slot;
    e.reason = reason;
    e.request_id = control.request_id;
    e.child_id = control.child_id;
    e.wire_type = static_cast<std::uint16_t>(control.kind);
    e.outcome_kind =
        static_cast<std::uint8_t>(contracts::TransportOutcomeKind::rejected_before_send);
    e.flags |= kFlagFinal;
    lifecycle(e);
  }

  // Every queued intent of a session becomes unsent (never resent automatically).
  void flush_pending(SessionIo &s, Reason reason) {
    while (!s.pending_new.empty()) {
      unsent_new(s, s.pending_new.front(), reason);
      s.pending_new.pop();
    }
    while (!s.pending_control.empty()) {
      unsent_control(s, s.pending_control.front(), reason);
      s.pending_control.pop();
    }
  }

  // Whether new child frames may start on this session now.
  bool new_starts_allowed(SessionIo &s, const Attempt &a) const {
    return a.ready && !a.closing && s.resumed_incarnation == a.incarnation && !s.fence_block &&
           !quiescing && !closing_all && !shutdown_requested.load(std::memory_order_acquire) &&
           !new_starts_blocked.load(std::memory_order_acquire) && !fence_affects_new(s);
  }

  // A pending (not yet acknowledged) fence blocks new starts in its sessions.
  bool fence_affects_new(const SessionIo &s) const {
    return fence && (fence->run || (fence->session_mask >> s.slot & 1u) || fence->parent_mask);
  }

  // Choose and start the next frame: handshake, heartbeat, urgent control, recovery
  // control, then new orders. One frame at a time per connection; never interleaved.
  void start_next_frame(SessionIo &s, std::int64_t now) {
    auto *a = current(s);
    if (!a || a->closing || a->active || a->write_out || !a->socket.is_open() ||
        a->state == AttemptState::connect_pending)
      return;
    if (!a->handshake_sent) {
      // New session: requested/header epoch 0. Resume: the established epoch, same IDs.
      const auto epoch = s.ever_ready ? s.established_epoch : 0;
      wire::Connect connect{s.settings->session_id,
                            s.settings->client_id,
                            epoch,
                            core_applied[s.slot].load(std::memory_order_acquire),
                            s.settings->config_hash,
                            s.settings->catalog_hash,
                            {s.settings->credential}};
      if (!encode_into(*a, std::move(connect), epoch, 0, s)) {
        close_attempt(s, *a, Reason::protocol_body, 0);
        return;
      }
      a->handshake_sent = true;
      ActiveWrite active;
      active.role = FrameRole::handshake;
      begin_write(s, *a, active, now);
      return;
    }
    if (!a->ready)
      return;
    const auto epoch = s.established_epoch;
    // Heartbeat echo, then idle heartbeat: reserved, exempt from business credits.
    const bool idle = now - a->last_tx >= settings->deadlines.heartbeat_interval_ns;
    if (s.echo_due || idle) {
      auto sequence = claim_sequence(s);
      if (!sequence)
        return;
      std::optional<std::uint64_t> echo = s.echo_due;
      if (echo)
        s.last_echoed = *echo;
      s.echo_due.reset();
      if (!encode_into(*a, wire::Heartbeat{++s.heartbeat_counter, echo}, epoch, *sequence, s)) {
        close_attempt(s, *a, Reason::protocol_body, 0);
        return;
      }
      ActiveWrite active;
      active.role = FrameRole::heartbeat;
      active.sequence = *sequence;
      begin_write(s, *a, active, now);
      return;
    }
    // Controls: urgent cancel/status first, then recovery management.
    for (int pass = 0; pass < 2; ++pass) {
      for (std::size_t i = 0; i < s.pending_control.size(); ++i) {
        auto control = s.pending_control.at(i);
        const bool urgent = control.klass == ControlClass::urgent;
        if ((pass == 0) != urgent)
          continue;
        const auto deadline = control.deadline_ns != 0
                                  ? control.deadline_ns
                                  : control.enqueued_ns + settings->deadlines.control_queue_ns;
        if (now >= deadline) {
          unsent_control(s, control, Reason::control_stalled);
          s.pending_control.erase(i);
          --i;
          continue;
        }
        // Urgent work may use every control token; recovery leaves the urgent reserve.
        const auto reserve = urgent ? 0u : settings->credits.urgent_reserve;
        if (!s.control_bucket.take(now, reserve))
          continue; // pacing estimate exhausted: wait for refill (bounded by deadline)
        auto sequence = claim_sequence(s);
        if (!sequence)
          return;
        wire::GatewayPayload payload;
        switch (control.kind) {
        case ControlKind::cancel:
          payload = wire::CancelOrder{control.request_id, control.child_id};
          break;
        case ControlKind::status:
          payload =
              wire::OrderStatus{control.request_id,
                                control.has_child ? std::optional(control.child_id) : std::nullopt};
          break;
        case ControlKind::replay:
          payload = wire::ReplayReports{control.request_id, control.first, control.last,
                                        control.max_records};
          break;
        default:
          payload = wire::AccountSnapshotRequest{
              control.request_id, control.has_after ? std::optional(control.after) : std::nullopt};
          break;
        }
        s.pending_control.erase(i);
        if (!encode_into(*a, std::move(payload), epoch, *sequence, s)) {
          close_attempt(s, *a, Reason::protocol_body, 0);
          return;
        }
        ActiveWrite active;
        active.role = FrameRole::control;
        active.control = control.kind;
        active.sequence = *sequence;
        active.request_id = control.request_id;
        active.child_id = control.child_id;
        begin_write(s, *a, active, now, deadline);
        return;
      }
    }
    // New orders: bounded scan of the queue front.
    for (std::size_t scanned = 0; scanned < kNewPerTurn && !s.pending_new.empty(); ++scanned) {
      auto order = s.pending_new.front();
      if (now >= order.not_after_ns) {
        // Unstarted and expired: unsent; reauthorization is required.
        const bool credit_starved = !s.new_bucket.available(now);
        unsent_new(s, order,
                   credit_starved ? Reason::credit_wait_expired : Reason::authorization_expired);
        s.pending_new.pop();
        continue;
      }
      if (!new_starts_allowed(s, *a))
        return;
      if (const auto route = check_order_route(*s.settings, *settings->catalog, order);
          route != Reason::none) {
        unsent_new(s, order, route);
        s.pending_new.pop();
        continue;
      }
      if (!s.new_bucket.available(now))
        return; // wait for refill; the validity deadline bounds the wait
      // Command-sequence exhaustion fails the session before anything is claimed.
      if (s.next_command_seq == std::numeric_limits<std::uint64_t>::max()) {
        fail_session(s, Reason::counter_exhausted);
        return;
      }
      // Atomic start claim immediately before first-operation initiation.
      const auto claim = gate->claim(order);
      if (claim.failure != ClaimFailure::none) {
        unsent_new(s, order, claim_reason(claim.failure));
        s.pending_new.pop();
        continue;
      }
      s.pending_new.pop();
      wire::NewOrder native{
          order.request_id,         order.child_id,   order.instrument_id, order.catalog_epoch,
          order.definition_version, order.side,       order.order_type,    order.tif,
          order.quantity,           order.limit_price};
      // Encode with the tentative next sequence; it is committed only once the frame
      // will certainly start, so a refused child never leaves a command-sequence gap.
      if (!encode_into(*a, native, epoch, s.next_command_seq, s)) {
        gate->release(claim.revision);
        unsent_new(s, order, Reason::protocol_body);
        continue;
      }
      // The core's per-activation permit is the last check: once it is CLAIMED the core
      // reports the activation as possibly started, so nothing may fail between this
      // claim and initiating the write (sequence commit and begin_write cannot refuse).
      if (order.has_permit &&
          (!permits ||
           !permits->claim({order.permit_slot, order.permit_generation, order.permit_digest}))) {
        gate->release(claim.revision);
        unsent_new(s, order, Reason::dispatch_revoked);
        continue;
      }
      const auto sequence = claim_sequence(s); // checked above: cannot be exhausted
      s.new_bucket.take(now);                  // debit exactly once, at claim
      ActiveWrite active;
      active.role = FrameRole::new_order;
      active.parent_slot = order.parent_slot;
      active.sequence = *sequence;
      active.attempt_id = order.attempt_id;
      active.request_id = order.request_id;
      active.child_id = order.child_id;
      active.start_ordinal = ++start_ordinal;
      active.authorization_revision = claim.revision;
      FenceRecord record;
      record.attempt_id = order.attempt_id;
      record.request_id = order.request_id;
      record.child_id = order.child_id;
      record.start_ordinal = active.start_ordinal;
      record.parent_slot = order.parent_slot;
      record.incarnation = a->incarnation;
      record.intended_begin = a->tx_cursor;
      record.intended_end = a->tx_cursor + a->write_buffer.size();
      if (s.fence_records.full()) {
        // Bounded evidence: evict the oldest record whose final outcome was already
        // published as its own transport outcome. Only if every retained record is still
        // in flight is one dropped, and the next acknowledgement then reports the loss.
        std::size_t victim = 0;
        while (victim < s.fence_records.size() && !s.fence_records.at(victim).final)
          ++victim;
        if (victim == s.fence_records.size()) {
          victim = 0;
          s.fence_overflow = true;
        }
        s.fence_records.erase(victim);
      }
      s.fence_records.push(record);
      begin_write(s, *a, active, now, order.not_after_ns);
      // The claim covered initiation; release it without reopening any newer revision.
      gate->release(claim.revision);
      return;
    }
  }

  // ---------------------------------------------------------------------------------
  // Fences
  // ---------------------------------------------------------------------------------

  // Observe the latch and merge any newer request into the pending fence.
  void observe_fence(std::int64_t now) {
    // Generation first (acquire), then masks: masks include every request ≤ generation.
    const auto generation = fence_generation.load(std::memory_order_acquire);
    if (generation <= observed_fence)
      return;
    observed_fence = generation;
    const auto session_mask = static_cast<std::uint8_t>(fence_session_mask.exchange(0));
    const auto parent_mask = fence_parent_mask.exchange(0);
    const bool run = fence_run.exchange(false);
    if (!fence)
      fence = PendingFence{generation, session_mask, parent_mask, run,
                           now + settings->deadlines.fence_ns};
    else {
      // Coalesce: the acknowledgement covers the union of scopes at the highest
      // generation; the original deadline stays (never extended).
      fence->generation = generation;
      fence->session_mask |= session_mask;
      fence->parent_mask |= parent_mask;
      fence->run = fence->run || run;
    }
    for (std::size_t k = 0; k < session_count; ++k) {
      auto &s = sessions[k];
      if (!affected(s))
        continue;
      // Remove every affected unstarted child, including those still in the lane (they
      // are drained into the rings first by poll_controls).
      for (std::size_t i = 0; i < s.pending_new.size(); ++i) {
        const auto &order = s.pending_new.at(i);
        if (fence->run || (fence->session_mask >> s.slot & 1u) ||
            (order.parent_slot < 64 && (fence->parent_mask >> order.parent_slot & 1u))) {
          unsent_new(s, order, Reason::dispatch_revoked, fence->generation);
          s.pending_new.erase(i);
          --i;
        }
      }
      // An affected new child mid-frame: close immediately; no control may be inserted.
      if (auto *a = current(s);
          a && a->active && a->active->role == FrameRole::new_order && a->write_out &&
          (fence->run || (fence->session_mask >> s.slot & 1u) ||
           (a->active->parent_slot < 64 && (fence->parent_mask >> a->active->parent_slot & 1u)))) {
        close_attempt(s, *a, Reason::dispatch_revoked, 0);
      }
    }
  }

  // Whether a session is in the pending fence's scope.
  bool affected(const SessionIo &s) const {
    return fence && (fence->run || (fence->session_mask >> s.slot & 1u) || fence->parent_mask != 0);
  }

  // Complete the pending fence once no affected connection has an outstanding write.
  void service_fence(std::int64_t now) {
    if (!fence)
      return;
    bool pending = false;
    for (std::size_t k = 0; k < session_count; ++k) {
      auto &s = sessions[k];
      if (!affected(s))
        continue;
      for (auto &attempt : s.attempts)
        if (attempt->write_out)
          pending = true;
    }
    bool incomplete = false, incomplete_evidence = false;
    if (pending) {
      if (now < fence->deadline)
        return; // unrelated frames may finish within their own write deadline
      // Fixed fence deadline: escalate by closing; callbacks still missing means the
      // cut is not exact, so the acknowledgement is FENCE_INCOMPLETE.
      for (std::size_t k = 0; k < session_count; ++k) {
        auto &s = sessions[k];
        if (!affected(s))
          continue;
        for (auto &attempt : s.attempts)
          if (attempt->write_out)
            close_attempt(s, *attempt, Reason::fence_incomplete, 0);
      }
      incomplete = true;
    }
    // Exact cut: cursors of every current and retiring incarnation touched.
    std::uint64_t affected_count = 0;
    std::array<std::uint8_t, 16> last_started{};
    std::uint64_t last_ordinal = 0;
    for (std::size_t k = 0; k < session_count; ++k) {
      auto &s = sessions[k];
      if (!affected(s))
        continue;
      for (auto &attempt : s.attempts) {
        if (attempt->state == AttemptState::free)
          continue;
        auto cursor = event_for(s, *attempt, EventKind::fence_cursor);
        cursor.value = fence->generation;
        cursor.value2 = attempt->tx_cursor;
        if (attempt->write_out)
          cursor.flags |= kFlagFenceIncomplete;
        lifecycle(cursor);
      }
      const bool whole_session = fence->run || (fence->session_mask >> s.slot & 1u);
      for (std::size_t i = 0; i < s.fence_records.size(); ++i) {
        const auto &record = s.fence_records.at(i);
        // A parent-scoped fence lists only attempts started under the revoked parents;
        // records of other parents stay for a later fence that covers them.
        if (!whole_session &&
            !(record.parent_slot < 64 && (fence->parent_mask >> record.parent_slot & 1u)))
          continue;
        IoEvent e;
        e.kind = EventKind::transport_outcome;
        e.role = FrameRole::new_order;
        e.session_slot = s.slot;
        e.flags = kFlagFenceAffected | (record.final ? kFlagFinal : kFlagFenceIncomplete);
        e.attempt_id = record.attempt_id;
        e.request_id = record.request_id;
        e.child_id = record.child_id;
        e.incarnation = record.incarnation;
        e.outcome_kind = record.final
                             ? record.outcome
                             : static_cast<std::uint8_t>(
                                   contracts::TransportOutcomeKind::transport_failed_unknown);
        e.intended_begin = record.intended_begin;
        e.intended_end = record.intended_end;
        e.stream_begin = record.begin;
        e.stream_end = record.end;
        if (record.end > record.begin)
          e.flags |= kFlagHasTxRange;
        e.value = fence->generation;
        e.value2 = record.start_ordinal;
        lifecycle(e);
        ++affected_count;
        if (record.start_ordinal > last_ordinal) {
          last_ordinal = record.start_ordinal;
          last_started = record.attempt_id;
        }
        if (!record.final)
          incomplete = true;
      }
      for (std::size_t i = 0; i < s.fence_records.size(); ++i) {
        const auto &record = s.fence_records.at(i);
        if (whole_session ||
            (record.parent_slot < 64 && (fence->parent_mask >> record.parent_slot & 1u))) {
          s.fence_records.erase(i);
          --i;
        }
      }
      if (s.fence_overflow) {
        // A dropped in-flight record means the listed set is not exact: never a valid ACK.
        incomplete_evidence = true;
        incomplete = true;
        s.fence_overflow = false;
      }
    }
    IoEvent ack;
    ack.kind = EventKind::fence_ack;
    ack.value = fence->generation;
    ack.value2 = affected_count;
    ack.sequence = last_ordinal;
    ack.attempt_id = last_started;
    ack.reason = incomplete ? Reason::fence_incomplete : Reason::none;
    ack.flags = incomplete ? kFlagFenceIncomplete : kFlagFinal;
    if (incomplete_evidence)
      ack.flags |= kFlagEvidenceLost;
    lifecycle(ack);
    fence.reset();
    // Unaffected traffic resumes only after the cut is published.
  }

  // ---------------------------------------------------------------------------------
  // Service hooks (host thread)
  // ---------------------------------------------------------------------------------

  // Drain lanes, evaluate deadlines and continue framing/writing within budgets.
  bool poll_controls(std::size_t budget) override {
    const auto now = now_ns();
    bool more = false;
    retry_deferred_releases();
    // New-order intents into per-session rings.
    for (std::size_t k = 0; k < std::min(budget, kNewPerTurn); ++k) {
      NewOrderDescriptor order;
      if (!new_lane.try_pop(order))
        break;
      if (order.session_slot >= session_count) {
        continue; // the facade validates slots; an out-of-range slot cannot be attributed
      }
      auto &s = sessions[order.session_slot];
      if (quiescing || closing_all || shutdown_requested.load(std::memory_order_acquire))
        unsent_new(s, order, Reason::shutdown);
      else if (s.phase == SessionIo::Phase::failed || s.phase == SessionIo::Phase::blocked ||
               s.phase == SessionIo::Phase::closed || s.phase == SessionIo::Phase::idle)
        unsent_new(s, order, Reason::session_not_ready);
      else if (!s.pending_new.push(order))
        unsent_new(s, order, Reason::local_backpressure);
      more = true;
    }
    // Safety controls and directives.
    for (std::size_t k = 0; k < std::min(budget, kControlsPerTurn); ++k) {
      ControlDescriptor control;
      if (!control_lane.try_pop(control))
        break;
      more = true;
      if (control.session_slot >= session_count)
        continue;
      auto &s = sessions[control.session_slot];
      switch (control.kind) {
      case ControlKind::start_session:
        if (s.phase == SessionIo::Phase::idle && !closing_all) {
          s.episode_attempts = 0;
          start_connect(s, now);
        }
        break;
      case ControlKind::resume_new:
        // The core reconciled exactly this incarnation; the reconnect episode is reset
        // only now (a TCP connection alone is never episode success).
        if (auto *a = current(s); a && a->incarnation == control.incarnation && a->ready) {
          s.resumed_incarnation = control.incarnation;
          s.episode_attempts = 0;
        }
        break;
      case ControlKind::close_session:
        if (auto *a = current(s))
          close_attempt(s, *a, Reason::session_closed, 0, true);
        s.phase = SessionIo::Phase::idle;
        break;
      default:
        if (closing_all)
          unsent_control(s, control, Reason::shutdown);
        else if (!current(s) || !current(s)->ready)
          unsent_control(s, control, Reason::session_not_ready);
        else if (!s.pending_control.push(control))
          unsent_control(s, control, Reason::local_backpressure);
        break;
      }
    }
    if (shutdown_requested.load(std::memory_order_acquire) && !quiescing)
      begin_quiesce();
    observe_fence(now);
    // Housekeeping per session, round-robin start so no session is always first.
    for (std::size_t step = 0; step < session_count; ++step) {
      auto &s = sessions[(next_session + step) % session_count];
      more = housekeeping(s, now) || more;
    }
    if (session_count != 0)
      next_session = (next_session + 1) % session_count;
    service_fence(now);
    return more;
  }

  // Deadlines, paused reads, retries and backoff for one session.
  bool housekeeping(SessionIo &s, std::int64_t now) {
    bool more = false;
    const auto &d = settings->deadlines;
    for (auto &attempt_ptr : s.attempts) {
      auto &a = *attempt_ptr;
      if (a.state == AttemptState::free || a.state == AttemptState::retired || a.closing)
        continue;
      if (a.connect_out && now >= a.connect_deadline) {
        close_attempt(s, a, Reason::connect_timeout, 0);
        continue;
      }
      if (!a.ready && a.handshake_deadline != 0 && now >= a.handshake_deadline) {
        close_attempt(s, a, Reason::handshake_timeout, 0);
        continue;
      }
      if (a.assembler.partial_in_progress() &&
          now >= a.assembler.partial_first_ns() + d.incomplete_frame_ns) {
        close_attempt(s, a, Reason::frame_timeout, 0);
        continue;
      }
      if (a.active && a.active->progress.started() && now >= a.active->deadline) {
        close_attempt(s, a, Reason::write_timeout, 0);
        continue;
      }
      if (a.ready &&
          now - a.last_valid_rx >=
              d.heartbeat_interval_ns * static_cast<std::int64_t>(d.heartbeat_missed_intervals)) {
        close_attempt(s, a, Reason::heartbeat_expired, 0);
        continue;
      }
      if (a.read_paused && a.paused_since != 0 && now >= a.paused_since + d.read_stall_ns) {
        close_attempt(s, a, Reason::ingress_stalled, 0);
        continue;
      }
      // Resume a paused read when capacity returned (coalesced continuation).
      if (a.read_paused || a.has_held || a.assembler.has_pending_input()) {
        process_frames(s, a, false);
        if (!a.closing && !a.read_paused)
          arm_read(s, a);
        more = more || a.read_paused;
      }
      if (a.read_retry && !a.read_out && !a.closing) {
        a.read_retry = false;
        arm_read(s, a);
      }
      if (a.write_retry && !a.write_out && a.active && !a.closing)
        issue_write(s, a);
    }
    // Queued intents expire even without a connection.
    for (std::size_t i = 0; i < s.pending_new.size(); ++i)
      if (now >= s.pending_new.at(i).not_after_ns) {
        unsent_new(s, s.pending_new.at(i), Reason::authorization_expired);
        s.pending_new.erase(i);
        --i;
      }
    if (s.phase == SessionIo::Phase::backoff && now >= s.retry_at)
      start_connect(s, now);
    start_next_frame(s, now);
    return more;
  }

  // Stop new starts everywhere; queued new intents become unsent.
  void begin_quiesce() override {
    quiescing = true;
    for (std::size_t k = 0; k < session_count; ++k) {
      auto &s = sessions[k];
      while (!s.pending_new.empty()) {
        unsent_new(s, s.pending_new.front(), Reason::shutdown);
        s.pending_new.pop();
      }
    }
  }

  // Quiesced once no frame is mid-write.
  bool quiesced() const override {
    for (std::size_t k = 0; k < session_count; ++k)
      for (const auto &attempt : sessions[k].attempts)
        if (attempt->write_out || (attempt->active && !attempt->closing))
          return false;
    return true;
  }

  // Close every transport; completions keep being pumped until retirement.
  void close_transports() override {
    closing_all = true;
    quiescing = true;
    for (std::size_t k = 0; k < session_count; ++k) {
      auto &s = sessions[k];
      for (auto &attempt : s.attempts)
        if (attempt->state != AttemptState::free && attempt->state != AttemptState::retired &&
            !attempt->closing)
          close_attempt(s, *attempt, Reason::shutdown, 0);
      while (!s.pending_control.empty()) {
        unsent_control(s, s.pending_control.front(), Reason::shutdown);
        s.pending_control.pop();
      }
      s.phase = SessionIo::Phase::closed;
    }
    maybe_ack_shutdown();
  }

  // Retired once every attempt completed all of its operations and every reactor-held
  // pool slot was actually released (handles already published belong to the core).
  bool retirement_complete() const override {
    if (!closing_all || !deferred_releases.empty())
      return false;
    for (std::size_t k = 0; k < session_count; ++k)
      for (const auto &attempt : sessions[k].attempts)
        if (attempt->state != AttemptState::free && attempt->state != AttemptState::retired)
          return false;
    return true;
  }

  // Publish the shutdown acknowledgement once, after full retirement.
  void maybe_ack_shutdown() {
    if (!closing_all || shutdown_acked || !retirement_complete())
      return;
    shutdown_acked = true;
    IoEvent e;
    e.kind = EventKind::shutdown_ack;
    e.value = rx_outstanding.load(std::memory_order_acquire);
    e.value2 = lost_events.load(std::memory_order_acquire);
    e.flags = kFlagFinal;
    lifecycle(e);
    shutdown_complete.store(true, std::memory_order_release);
  }

  const char *service_name() const noexcept override { return "order_gateway"; }
};

// ---------------------------------------------------------------------------------------
// Public handle
// ---------------------------------------------------------------------------------------

OrderGatewayIo::OrderGatewayIo(std::shared_ptr<Reactor> reactor) : reactor_(std::move(reactor)) {}

// Bind the reactor's lifetime to the host: handlers may still reference it.
OrderGatewayIo::~OrderGatewayIo() {
  if (reactor_ && reactor_->host)
    reactor_->host->retain_until_destroyed(reactor_);
}

// Preallocate everything and register with the (not yet started) host.
Result<std::unique_ptr<OrderGatewayIo>, Reason>
OrderGatewayIo::create(std::shared_ptr<const ClientSettings> settings,
                       engine_io::EngineIoHost &host, DispatchGate &gate,
                       ActivationPermits *permits) {
  using Out = Result<std::unique_ptr<OrderGatewayIo>, Reason>;
  if (!settings || settings->sessions.empty() || settings->sessions.size() > kMaxSessions ||
      !settings->catalog)
    return Out::failure(Reason::config_mismatch);
  auto reactor = std::make_shared<Reactor>();
  reactor->settings = settings;
  reactor->host = &host;
  reactor->gate = &gate;
  reactor->permits = permits;
  reactor->executor = host.executor();
  reactor->rx_pool = std::make_unique<queues::OwnedPool<kRxPoolSlots, kMaxFrameBytes>>(kRxPoolId);
  reactor->session_count = settings->sessions.size();
  for (std::size_t k = 0; k < reactor->session_count; ++k) {
    auto &s = reactor->sessions[k];
    s.settings = &settings->sessions[k];
    s.slot = static_cast<std::uint8_t>(k);
    for (auto &attempt : s.attempts)
      attempt = std::make_unique<Attempt>(reactor->executor);
  }
  if (!host.register_service(reactor.get()))
    return Out::failure(Reason::config_mismatch);
  return std::unique_ptr<OrderGatewayIo>(new OrderGatewayIo(std::move(reactor)));
}

// Core thread: transfer one new-order intent.
bool OrderGatewayIo::push_new(const NewOrderDescriptor &order) {
  if (!reactor_->new_lane.try_push(order))
    return false;
  reactor_->host->wake();
  return true;
}

// Core thread: transfer one control/directive on the safety lane.
bool OrderGatewayIo::push_control(const ControlDescriptor &control) {
  if (Reactor::injected(reactor_->inject.control_push_full) ||
      !reactor_->control_lane.try_push(control))
    return false;
  reactor_->host->wake();
  return true;
}

// Core thread: free safety-lane slots (exact for the single producer).
std::size_t OrderGatewayIo::control_lane_free() const {
  return reactor_->control_lane.write_available();
}

// Core thread: lifecycle/fence facts first so outcomes are never starved by frames.
bool OrderGatewayIo::pop_event(IoEvent &event) {
  return reactor_->lifecycle_lane.try_pop(event) || reactor_->data_lane.try_pop(event);
}

// Core thread: copy pool bytes into caller storage, classifying a failure as a lost
// try-lock (handle still core-owned) or a stale handle.
PayloadAccess OrderGatewayIo::read_payload(const contracts::PoolHandle &handle,
                                           std::vector<std::uint8_t> &out) {
  auto &r = *reactor_;
  if (!r.core_owns(handle) || handle.bytes > kMaxFrameBytes)
    return PayloadAccess::stale;
  out.resize(static_cast<std::size_t>(handle.bytes));
  if (Reactor::injected(r.inject.core_read) || !r.rx_pool->read(handle, out)) {
    r.pool_contention.fetch_add(1, std::memory_order_relaxed);
    return PayloadAccess::contended;
  }
  return PayloadAccess::ok;
}

// Core thread: explicit release. The ownership record is withdrawn first: once the pool
// frees the slot the reactor may reuse it and record a new generation, which a late
// store from this thread must never overwrite. A lost try-lock restores the record
// (the slot is still core-owned, so nothing else touched it meanwhile).
PayloadAccess OrderGatewayIo::release_payload(const contracts::PoolHandle &handle) {
  auto &r = *reactor_;
  if (!r.core_owns(handle))
    return PayloadAccess::stale;
  auto expected = handle.generation;
  if (!r.core_generation[handle.slot].compare_exchange_strong(expected, 0,
                                                              std::memory_order_acq_rel))
    return PayloadAccess::stale;
  if (Reactor::injected(r.inject.core_release) || !r.rx_pool->release(handle)) {
    r.core_generation[handle.slot].store(handle.generation, std::memory_order_release);
    r.pool_contention.fetch_add(1, std::memory_order_relaxed);
    return PayloadAccess::contended;
  }
  r.rx_outstanding.fetch_sub(1, std::memory_order_acq_rel);
  r.host->wake(); // returned capacity may resume a paused read
  return PayloadAccess::ok;
}

// Test-only: the injection counters live with the reactor's pool.
IoFaultInjection &OrderGatewayIo::contention_injection_for_test() { return reactor_->inject; }

// Core thread: the cursor Connect advertises as last_report_applied.
void OrderGatewayIo::set_core_applied(std::uint8_t slot, std::uint64_t original_sequence) {
  if (slot < kMaxSessions)
    reactor_->core_applied[slot].store(original_sequence, std::memory_order_release);
}

// Core thread: masks first, generation last (release), so an observer that reads the
// generation sees every mask of every request up to it.
void OrderGatewayIo::request_fence(const FenceRequest &request) {
  auto &r = *reactor_;
  r.fence_session_mask.fetch_or(request.session_mask, std::memory_order_acq_rel);
  r.fence_parent_mask.fetch_or(request.parent_mask, std::memory_order_acq_rel);
  if (request.run)
    r.fence_run.store(true, std::memory_order_release);
  auto seen = r.fence_generation.load(std::memory_order_acquire);
  while (request.generation > seen && !r.fence_generation.compare_exchange_weak(
                                          seen, request.generation, std::memory_order_acq_rel)) {
  }
  r.host->wake();
}

// Core thread: latch shutdown; the reactor quiesces on its next turn.
void OrderGatewayIo::request_shutdown() {
  reactor_->shutdown_requested.store(true, std::memory_order_release);
  reactor_->host->wake();
}

// Read the capacity-independent fault latch.
IoLatch OrderGatewayIo::latch() const {
  return IoLatch{reactor_->fault_generation.load(std::memory_order_acquire),
                 reactor_->lost_events.load(std::memory_order_acquire),
                 reactor_->new_starts_blocked.load(std::memory_order_acquire)};
}

// Read accounting counters for evidence.
IoAccounting OrderGatewayIo::accounting() const {
  IoAccounting a;
  a.outstanding_operations = reactor_->outstanding_ops.load(std::memory_order_acquire);
  a.outstanding_handles = reactor_->rx_outstanding.load(std::memory_order_acquire);
  a.deferred_releases = reactor_->deferred_count.load(std::memory_order_acquire);
  a.pool_contention = reactor_->pool_contention.load(std::memory_order_acquire);
  a.live_attempts = reactor_->live_attempts.load(std::memory_order_acquire);
  a.retired_attempts = reactor_->retired_attempts.load(std::memory_order_acquire);
  a.event_high_water = reactor_->event_high_water.load(std::memory_order_acquire);
  a.rx_pool_high_water = reactor_->rx_high_water.load(std::memory_order_acquire);
  a.shutdown_complete = reactor_->shutdown_complete.load(std::memory_order_acquire);
  return a;
}

} // namespace atlas::order_gateway
