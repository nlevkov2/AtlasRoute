// Boost.Asio UDP reception, ALRC TCP framing and bounded ingress publication.
//
// Purpose and responsibilities
//   Implement `NativeReceiverIo`. One reactor thread owns every socket, buffer and
//   receive ordinal; it copies admitted bytes into owned pool slots and publishes
//   fixed-size descriptors on SPSC lanes.
//
// Role in the architecture
//   The only socket owner in the receiver. It never decodes a template, resolves a
//   definition or mutates a book, so a change in arbitration or book policy cannot
//   require a transport change.
//
// Ownership and assumptions
//   * Each receive uses a sentinel-sized buffer, one byte beyond the native envelope,
//     so an oversized datagram is observed rather than trimmed. A truncation or
//     excess indication marks the observation incomplete and the retained prefix stays
//     evidence only.
//   * Bytes are copied into a pool slot and ownership is transferred to the core before
//     the descriptor is published, so the reactor can rearm its buffer immediately and
//     no span outlives its owner.
//   * Both threads share each pool's try_lock mutex, but the pool copies bytes outside
//     it, so its critical sections are short metadata updates. Every pool operation on
//     either thread retries contention (and only contention) within fixed bounds, so a
//     valid handle is never reported unreadable, unreleasable or dropped merely because
//     the other thread held the lock (task T10h). A read the core still cannot complete
//     is reported back through `report_unreadable`, never dropped silently.
//   * On a full lane or pool the observation is counted and the loss latch is advanced
//     under its own mutex. The latch is the core's authority, so a lost fault descriptor
//     cannot hide the loss.
//   * Every completion handler checks the socket generation and the stop flag first, so
//     a callback from a closed socket cannot affect a new domain.
//   * The ALRC exchange is reactor-owned and fully asynchronous: connect, write and every
//     read are Asio operations on the same context as the UDP receives, so a stalled
//     peer never delays market reception. One fixed transport deadline per attempt,
//     armed before the connect and never extended by progress, closes the connection;
//     the pending operation then completes with the exact bytes it had and is published
//     as SEND_FAILED or READ_FAILED with reason TRANSPORT_DEADLINE. Handlers carry the
//     connection incarnation, so an operation of a superseded attempt is ignored.
//   * Only the reactor thread mutates sockets, generations and recovery buffers.
//     `request_stop` from another thread posts the shutdown to the reactor and waits,
//     bounded, for its acknowledgement; without a running reactor the caller is the
//     sole owner and shuts down inline.
#include <algorithm>
#include <atlas/market_data/io.hpp>
#include <atlas/queues/pool.hpp>
#include <atlas/queues/spsc.hpp>
#include <boost/asio.hpp>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace atlas::market_data {
namespace {

// Ingress slot width. The native envelope plus its detection sentinel rounded up to
// the pool's slot size, which keeps the worst-case budget arithmetic simple.
constexpr std::size_t kSlotBytes = 1536;
// Ingress lane depth. The lane is fixed topology rather than a tunable, so the
// descriptor type's static assertion below is a real bound on the transfer.
constexpr std::size_t kMarketLaneCapacity = 4096;
// A separate bounded recovery-control lane, independent of private cancel and status
// capacity, so recovery control can never starve them.
constexpr std::size_t kControlLaneCapacity = 256;
// Recovery frames are admitted up to the ALRC carrier's maximum frame size.
constexpr std::size_t kRecoverySlotBytes = 65536;
// Two simultaneous recovery candidates per owner plus their in-flight frames.
constexpr std::size_t kRecoverySlots = 8;
// How long `request_stop` waits for the reactor to acknowledge shutdown. The reactor's
// loop never blocks (every socket operation is asynchronous and its wait is bounded by
// `run_for`), so this is a safety bound reported as a fault, not an expected wait.
constexpr std::chrono::milliseconds kShutdownAcknowledgement{2000};
// Bounds on retrying a contended pool operation, on either thread. The pool uses
// try_lock and copies bytes outside its mutex, so contention means the other thread is
// inside a short metadata-only critical section (or is pinning the same slot), never
// that the pool is exhausted or the handle wrong. An operation is reported as failed
// only after BOTH bounds are spent: at least `kAcquireAttempts` tries and
// `kContentionBudget` of wall time. The time budget covers a lock holder descheduled
// mid-section, which an emulated host can do for milliseconds; eight bare yields did
// not (task T10h). A refused handle or a full pool returns on the first try.
constexpr unsigned kAcquireAttempts = 8;
constexpr std::chrono::milliseconds kContentionBudget{10};
// Pool identities. Nonzero and distinct so a handle from one pool cannot alias another.
constexpr std::uint32_t kIngressPoolId = 1, kRecoveryPoolId = 2, kControlPoolId = 3;
// Owner tokens for the pool's ownership assertions.
constexpr std::uint64_t kIoOwner = 1, kCoreOwner = 2;

static_assert(sizeof(IngressDescriptor) <= 256,
              "ingress descriptors cross an SPSC lane and must stay within its bound");
static_assert(std::is_trivially_copyable_v<IngressDescriptor>,
              "ingress descriptors must be trivially copyable to cross an SPSC lane");
static_assert(sizeof(RecoveryFrameDescriptor) <= 256,
              "recovery descriptors cross an SPSC lane and must stay within its bound");

// Return the monotonic clock reading the reactor stamps observations with.
std::int64_t monotonic_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// One control request the core asks the reactor to perform.
struct ControlDescriptor {
  std::array<std::uint8_t, 16> attempt{};
  std::array<std::uint8_t, 16> request{};
  std::uint32_t channel = 0;
  std::uint64_t channel_epoch = 0;
  contracts::PoolHandle frame{};
  std::uint32_t length = 0;
  // The ALRC endpoint to connect to, resolved by the caller from the owning channel's
  // registered recovery binding rather than from a payload.
  std::array<char, 46> peer_address{};
  std::uint16_t peer_port = 0;
};
static_assert(sizeof(ControlDescriptor) <= 256,
              "control descriptors cross an SPSC lane and must stay within its bound");
static_assert(std::is_trivially_copyable_v<ControlDescriptor>,
              "control descriptors must be trivially copyable to cross an SPSC lane");

// Run one pool operation, retrying only contention, within the receiver's bounds.
template <class Attempt> queues::PoolAccess with_retry(Attempt &&attempt) {
  return queues::retry_contended(std::forward<Attempt>(attempt), kContentionBudget,
                                 kAcquireAttempts);
}

// Copy a handle's bytes out of `pool` into `out`, retrying contention only. An invalid
// handle (wrong pool, slot, owner, generation or size) is refused on the first try.
template <class Pool>
queues::PoolAccess read_retrying(Pool &pool, const contracts::PoolHandle &handle,
                                 std::span<std::uint8_t> out) {
  return with_retry([&] { return pool.try_read(handle, out); });
}

// Release a handle back to `pool`, retrying contention only. A failed release would
// leak the slot and leave the outstanding-handle count permanently high.
template <class Pool> bool release_retrying(Pool &pool, const contracts::PoolHandle &handle) {
  return with_retry([&] { return pool.try_release(handle); }) == queues::PoolAccess::ok;
}

} // namespace

// Fold one dropped observation into the latch; see the header for the scope rule.
void merge_ingress_loss(IngressLatch &latch, std::optional<ChannelId> channel,
                        std::optional<ChannelEpoch> epoch, std::string reason,
                        std::optional<std::uint32_t> header, std::uint64_t receive_ordinal,
                        std::int64_t observed_at_ns) {
  latch.observed_at_ns = observed_at_ns;
  if (!channel || !epoch)
    // An unknown stream or epoch cannot name a single owner group.
    latch.all_selected = true;
  else if (latch.channel && (*latch.channel != *channel || latch.epoch != epoch))
    // Two different streams, or two epochs of one stream, have now lost observations,
    // so the scope is no longer a single stream and the conservative outcome is to
    // fence all selected groups.
    latch.all_selected = true;
  latch.channel = channel;
  latch.epoch = channel ? epoch : std::nullopt;
  ++latch.lost_observations;
  latch.receive_ordinal = receive_ordinal;
  if (header && (!latch.highest_header_observed || *header > *latch.highest_header_observed))
    latch.highest_header_observed = header;
  latch.reason = std::move(reason);
}

// Keep only the deliverable part of an unreadable recovery descriptor; see the header.
bool strip_unreadable_payload(RecoveryFrameDescriptor &descriptor) noexcept {
  if (descriptor.transport_event == 0)
    return false;
  descriptor.has_span = 0;
  descriptor.length = 0;
  descriptor.payload = {};
  descriptor.stream_begin = descriptor.stream_end = 0;
  return true;
}

// Return the stable spelling used in journals, evidence and tests.
const char *io_error_name(IoError error) noexcept {
  switch (error) {
  case IoError::none:
    return "NONE";
  case IoError::bind_failed:
    return "BIND_FAILED";
  case IoError::socket_failed:
    return "SOCKET_FAILED";
  case IoError::connect_failed:
    return "CONNECT_FAILED";
  case IoError::frame_length:
    return "FRAME_LENGTH";
  case IoError::ingress_full:
    return "INGRESS_FULL";
  case IoError::counter_exhausted:
    return "COUNTER_EXHAUSTED";
  case IoError::drain_incomplete:
    return "DRAIN_INCOMPLETE";
  case IoError::unbound_flow:
    return "UNBOUND_FLOW";
  case IoError::handle_unreadable:
    return "HANDLE_UNREADABLE";
  case IoError::slot_leaked:
    return "SLOT_LEAKED";
  case IoError::release_refused:
    return "RELEASE_REFUSED";
  }
  return "IO_UNKNOWN";
}

// All reactor state, kept out of the public header so Boost stays private.
struct NativeReceiverIo::State {
  Settings settings;
  std::vector<DeliveryFlow> flows;
  std::vector<MulticastFlow> multicast;
  std::uint64_t id_prefix = 0;

  boost::asio::io_context context;
  // One socket per flow and path. The generation lets a late callback from a closed
  // socket be rejected rather than attributed to the new domain.
  struct Socket {
    // Create the socket on the reactor's own context; it is opened and bound later.
    explicit Socket(boost::asio::io_context &io) : handle(io) {}
    boost::asio::ip::udp::socket handle;
    boost::asio::ip::udp::endpoint peer;
    ChannelId channel;
    ChannelEpoch epoch;
    std::uint8_t path = 0;
    std::uint16_t local_port = 0;
    std::uint64_t generation = 0;
    // One byte beyond the native envelope, so excess is detected rather than trimmed.
    std::array<std::uint8_t, kReceiveSentinelBytes> buffer{};
  };
  std::vector<std::unique_ptr<Socket>> sockets;

  // ALRC client state. One connection incarnation at a time per owner.
  boost::asio::ip::tcp::socket recovery{context};
  // The attempt's fixed transport deadline, armed before the connect.
  boost::asio::steady_timer recovery_deadline{context};
  // Set when the deadline closed the connection, so the aborted operation reports the
  // deadline rather than an ordinary cancellation.
  bool recovery_deadline_hit = false;
  // Per-connection I/O buffers. Asio requires a buffer to stay valid until its
  // operation's handler runs, and closing a socket only queues an aborted completion:
  // it does not run it. A new attempt can therefore start while the previous
  // connection's write or read is still pending. Each connection gets its own request
  // and read buffers, and every handler holds a shared reference to the buffer its
  // operation uses, so replacing them for a new attempt never frees or shares storage
  // an older operation may still reference.
  using RecoveryChunk = std::array<std::uint8_t, 8192>;
  std::shared_ptr<const std::vector<std::uint8_t>> recovery_request_frame;
  std::shared_ptr<RecoveryChunk> recovery_chunk;
  std::uint64_t incarnation = 0;
  std::vector<std::uint8_t> recovery_buffer;
  std::uint64_t recovery_stream_offset = 0;
  std::array<std::uint8_t, 16> recovery_attempt{}, recovery_request{};
  std::uint32_t recovery_channel = 0;
  std::uint64_t recovery_epoch = 0;
  // The current connection's endpoints, copied into every recovery descriptor.
  std::uint16_t recovery_local_port = 0, recovery_peer_port = 0;
  std::array<std::uint8_t, 4> recovery_local_ipv4{};

  queues::OwnedPool<kMarketLaneCapacity, kSlotBytes> ingress_pool{kIngressPoolId};
  queues::OwnedPool<kRecoverySlots, kRecoverySlotBytes> recovery_pool{kRecoveryPoolId};
  queues::OwnedPool<kRecoverySlots, kRecoverySlotBytes> control_pool{kControlPoolId};
  queues::SpscQueue<IngressDescriptor, kMarketLaneCapacity> market_lane;
  queues::SpscQueue<RecoveryFrameDescriptor, kControlLaneCapacity> recovery_lane;
  queues::SpscQueue<ControlDescriptor, kControlLaneCapacity> control_lane;
  queues::StopLatch stop;

  std::thread reactor;
  // Set by the reactor once `shutdown` has run; the reactor loop then exits.
  std::atomic<bool> shut_down{false};
  std::mutex shutdown_mutex;
  std::condition_variable shutdown_acknowledged;
  mutable std::mutex bookkeeping;
  IngressLatch latch;
  // Fault evidence: the first kRetainedIoFaults rows verbatim plus exact totals. Only
  // `add_fault` writes them, always under `bookkeeping`.
  std::vector<IoFault> faults;
  std::uint64_t fault_total = 0;
  std::array<std::uint64_t, kIoErrorCount> fault_counts{};
  std::uint64_t receive_ordinal = 0;
  std::uint64_t id_counter = 0;
  std::uint64_t received = 0, dropped = 0;
  std::uint64_t queue_high_water = 0, pool_high_water = 0;
  std::uint64_t outstanding_handles = 0;

  // Core releases deferred after the contention bounds (see `release`). A legitimate
  // entry is still owned by the core and counted in `outstanding_handles`, and each
  // core-owned slot appears at most once, so legitimate entries are bounded by the two
  // core-receiving pools. Contention is reported before the pool validates a handle, so
  // a stale or foreign handle (a caller bug) can also be queued; it is refused at its
  // next retry, recorded RELEASE_REFUSED, and never stays queued past an uncontended one.
  // Lock order: `deferred_mutex` is never held while a pool lock or `bookkeeping` is
  // taken. Entries are moved out under it, retried without it, and the survivors put
  // back under it, so no thread ever waits on a pool while holding this mutex.
  std::mutex deferred_mutex;
  std::vector<contracts::PoolHandle> deferred;
  std::uint64_t deferred_total = 0; // guarded by deferred_mutex
  // Mirrors `deferred.size()`, so a turn with nothing deferred costs one atomic load.
  std::atomic<std::size_t> deferred_pending{0};
  // Settings::test_contended_releases still to inject.
  std::atomic<std::uint32_t> injected_contention{0};

  // Count one fault exactly (total and per error) and keep its row only while fewer than
  // kRetainedIoFaults rows are held, so the list is bounded but nothing goes uncounted.
  // The caller holds `bookkeeping`.
  void add_fault(IoFault fault) {
    ++fault_total;
    const auto index = static_cast<std::size_t>(fault.error);
    // Every recording site passes a named IoError, all of which index the array. A value
    // beyond it (an IoError added after RELEASE_REFUSED without updating kIoErrorCount) is
    // counted under NONE, which is never recorded otherwise and is exported whenever
    // nonzero, so the per-error counts still sum to the total and the anomaly is visible.
    ++fault_counts[index < fault_counts.size() ? index : 0];
    if (faults.size() < kRetainedIoFaults)
      faults.push_back(std::move(fault));
  }

  // Record one fault for evidence without clearing anything the core may still need.
  void record(IoFault fault) {
    std::lock_guard<std::mutex> lock(bookkeeping);
    add_fault(std::move(fault));
  }

  // One core release operation on the pool `handle` names: the bounded contention
  // retry when `bounded`, otherwise a single attempt (a per-turn deferred retry must not
  // stall the core for the contention budget). A handle naming no core-receiving pool is
  // refused. An injected test contention is consumed instead of touching the pool.
  queues::PoolAccess release_core(const contracts::PoolHandle &handle, bool bounded) {
    auto injected = injected_contention.load(std::memory_order_relaxed);
    while (injected != 0)
      if (injected_contention.compare_exchange_weak(injected, injected - 1))
        return queues::PoolAccess::contended;
    const auto attempt = [&](auto &pool) {
      return bounded ? with_retry([&] { return pool.try_release(handle); })
                     : pool.try_release(handle);
    };
    if (handle.pool == kIngressPoolId)
      return attempt(ingress_pool);
    if (handle.pool == kRecoveryPoolId)
      return attempt(recovery_pool);
    return queues::PoolAccess::refused;
  }

  // Retry every deferred core release once (`bounded` as in `release_core`). A released
  // handle leaves `outstanding_handles`; a still-contended one stays queued; a refused
  // one is recorded RELEASE_REFUSED and leaves the queue. For a legitimate handle that
  // means something else retired its slot and it stays outstanding (DRAIN_INCOMPLETE); a
  // stale handle queued by a caller bug has no outstanding count behind it, so the seal
  // may be clean while the RELEASE_REFUSED fault records the bug.
  void retry_deferred(bool bounded) {
    if (deferred_pending.load(std::memory_order_acquire) == 0)
      return;
    std::vector<contracts::PoolHandle> pending;
    {
      std::lock_guard<std::mutex> lock(deferred_mutex);
      pending.swap(deferred);
    }
    std::vector<contracts::PoolHandle> kept, refused;
    std::uint64_t released = 0;
    for (const auto &handle : pending) {
      const auto access = release_core(handle, bounded);
      if (access == queues::PoolAccess::ok)
        ++released;
      else if (access == queues::PoolAccess::contended)
        kept.push_back(handle);
      else
        refused.push_back(handle);
    }
    {
      std::lock_guard<std::mutex> lock(deferred_mutex);
      deferred.insert(deferred.end(), kept.begin(), kept.end());
      deferred_pending.store(deferred.size(), std::memory_order_release);
    }
    if (released == 0 && refused.empty())
      return;
    std::lock_guard<std::mutex> lock(bookkeeping);
    outstanding_handles -= std::min(outstanding_handles, released);
    for (const auto &handle : refused)
      add_fault({IoError::release_refused, "deferred core release refused: " + describe(handle),
                 std::nullopt, 0});
  }

  // Record every release still deferred as a leaked slot and empty the queue. Called by
  // the seal after its final retry: the handles stay counted in `outstanding_handles`.
  void leak_deferred() {
    std::vector<contracts::PoolHandle> pending;
    {
      std::lock_guard<std::mutex> lock(deferred_mutex);
      pending.swap(deferred);
      deferred_pending.store(0, std::memory_order_release);
    }
    if (pending.empty())
      return;
    std::lock_guard<std::mutex> lock(bookkeeping);
    for (const auto &handle : pending)
      add_fault({IoError::slot_leaked,
                 "core release still deferred at the seal: " + describe(handle), std::nullopt, 0});
  }

  // A handle's pool, slot and generation, for fault details.
  static std::string describe(const contracts::PoolHandle &handle) {
    return "pool " + std::to_string(handle.pool) + " slot " + std::to_string(handle.slot) +
           " generation " + std::to_string(handle.generation);
  }

  // Return a slot this side still holds (its own, or a transferred one it never
  // published) to `pool`, retrying contention within bounds.
  //
  // `counted` says whether the handle is already in `outstanding_handles`. A returned
  // slot leaves the count; a slot that even the bounded retry cannot return is leaked
  // for the rest of the run, so it is recorded as SLOT_LEAKED and kept (or newly)
  // counted as outstanding, and the seal reports DRAIN_INCOMPLETE rather than claiming
  // `application_drained`. Callable from either thread; `lane` names the pool.
  template <class Pool>
  void return_slot(Pool &pool, const contracts::PoolHandle &handle,
                   std::optional<ChannelId> channel, bool counted, const char *lane) {
    const bool returned = release_retrying(pool, handle);
    std::lock_guard<std::mutex> lock(bookkeeping);
    if (returned) {
      if (counted && outstanding_handles != 0)
        --outstanding_handles;
      return;
    }
    if (!counted) {
      ++outstanding_handles;
      pool_high_water = std::max(pool_high_water, outstanding_handles);
    }
    add_fault({IoError::slot_leaked, std::string(lane) + " slot could not be returned to its pool",
               channel, 0});
  }

  // Copy `bytes` into a slot of `pool` owned by `producer` and transfer it to
  // `receiver`, retrying contention (and only contention) at each step.
  //
  // On failure `failure` names the cause: "pool full", "pool contended", "pool refused
  // the frame", "ownership transfer contended" or "ownership transfer refused"; the
  // caller prefixes its lane. A slot reserved before a failed transfer is returned
  // through `return_slot`, so even a slot that cannot be returned is recorded and
  // counted rather than leaked silently.
  template <class Pool>
  std::optional<contracts::PoolHandle>
  hand_over(Pool &pool, std::uint64_t producer, std::uint64_t receiver,
            std::span<const std::uint8_t> bytes, std::optional<ChannelId> channel, const char *lane,
            const char *&failure) {
    queues::PoolGrant acquired;
    const auto access = with_retry([&] {
      acquired = pool.try_acquire(producer, bytes);
      return acquired.access;
    });
    if (access != queues::PoolAccess::ok) {
      failure = access == queues::PoolAccess::exhausted   ? "pool full"
                : access == queues::PoolAccess::contended ? "pool contended"
                                                          : "pool refused the frame";
      return std::nullopt;
    }
    queues::PoolGrant transferred;
    const auto moved = with_retry([&] {
      transferred = pool.try_transfer(acquired.handle, receiver);
      return transferred.access;
    });
    if (moved != queues::PoolAccess::ok) {
      // Contention that outlasted the bounds is labelled as contention, not refusal.
      failure = moved == queues::PoolAccess::contended ? "ownership transfer contended"
                                                       : "ownership transfer refused";
      return_slot(pool, acquired.handle, channel, false, lane);
      return std::nullopt;
    }
    failure = nullptr;
    return transferred.handle;
  }

  // Advance the monotone ingress-loss latch atomically with its counters.
  //
  // The latch is the core's authority: it sees the loss even when no fault descriptor
  // could be enqueued. An unknown scope fences every selected native group. `epoch` is
  // the losing socket's own epoch, the same value its datagrams carry, so the core
  // attributes the loss to exactly the domain the lost packet belonged to. `code` is
  // the recorded fault's error, and `ordinal` the lost observation's own receive ordinal
  // when it had one (otherwise the latest ordinal assigned). Callable from the reactor
  // or the core thread: everything it touches is guarded by `bookkeeping`.
  void latch_loss(std::optional<ChannelId> channel, std::optional<ChannelEpoch> epoch,
                  std::string reason, std::optional<std::uint32_t> header,
                  IoError code = IoError::ingress_full,
                  std::optional<std::uint64_t> ordinal = std::nullopt) {
    std::lock_guard<std::mutex> lock(bookkeeping);
    ++dropped;
    // Counter exhaustion requests a stop rather than wrapping a loss generation.
    if (latch.generation == UINT64_MAX) {
      stop.request();
      add_fault({IoError::counter_exhausted, "ingress loss generation exhausted", channel,
                 latch.generation});
      return;
    }
    ++latch.generation;
    // The loss is observed now, on the reactor's own clock, so the latch carries a real
    // observation time rather than a zero one.
    merge_ingress_loss(latch, channel, epoch, std::move(reason), header,
                       ordinal.value_or(receive_ordinal), monotonic_now_ns());
    add_fault({code, latch.reason, channel, latch.generation});
  }

  // Generate the next run-local identity bytes from the reactor's assigned prefix.
  std::optional<std::array<std::uint8_t, 16>> next_id() {
    std::lock_guard<std::mutex> lock(bookkeeping);
    if (id_counter == UINT64_MAX) {
      stop.request();
      return std::nullopt;
    }
    ++id_counter;
    std::array<std::uint8_t, 16> bytes{};
    for (unsigned i = 0; i < 8; ++i) {
      bytes[i] = static_cast<std::uint8_t>(id_prefix >> (8 * i));
      bytes[i + 8] = static_cast<std::uint8_t>(id_counter >> (8 * i));
    }
    return bytes;
  }

  // Return whether a peer address is on the admitted allowlist.
  //
  // Peer identity is never inferred from an SBE payload, and a private-network address
  // must be declared explicitly in the receiver configuration.
  bool admitted_peer(const boost::asio::ip::address &address) const {
    const auto text = address.to_string();
    for (const auto &allowed : settings.peer_addresses)
      if (allowed == text)
        return true;
    return false;
  }

  // Arm one socket's next receive.
  void arm(Socket &socket) {
    if (stop.requested())
      return;
    const auto generation = socket.generation;
    socket.handle.async_receive_from(
        boost::asio::buffer(socket.buffer), socket.peer,
        [this, &socket, generation](const boost::system::error_code &error, std::size_t length) {
          // A callback carrying a stale socket generation belongs to a closed domain and
          // can never affect the new one.
          if (generation != socket.generation)
            return;
          if (stop.requested())
            return;
          if (error) {
            if (error != boost::asio::error::operation_aborted)
              record({IoError::socket_failed, error.message(), socket.channel, 0});
            return;
          }
          complete_receive(socket, length);
          arm(socket);
        });
  }

  // Record one completed receive and publish it, or latch the loss.
  void complete_receive(Socket &socket, std::size_t length) {
    const auto stamp = monotonic_now_ns();
    // A datagram from an unlisted peer is not admitted at all; its bytes are not
    // retained and no canonical identity is generated for it.
    if (!admitted_peer(socket.peer.address())) {
      record({IoError::unbound_flow, "datagram from an unlisted peer", socket.channel, 0});
      return;
    }
    // An operating-system truncation indication, or any length beyond the native
    // envelope, marks the observation incomplete. The retained prefix is evidence and
    // the decoder will refuse it rather than reading a plausible prefix as a packet.
    const bool complete = length <= kMaxDatagramBytes;
    const auto retained = std::min(length, kReceiveSentinelBytes);

    std::optional<std::uint32_t> header;
    if (retained >= 4) {
      std::uint32_t value = 0;
      for (std::size_t i = 0; i < 4; ++i)
        value |= static_cast<std::uint32_t>(socket.buffer[i]) << (8 * i);
      if (value != 0)
        header = value;
    }

    auto observation = next_id();
    auto raw_span = next_id();
    if (!observation || !raw_span) {
      latch_loss(socket.channel, socket.epoch, "receive identity counter exhausted", header);
      return;
    }
    // Copy the admitted bytes into an owned pool slot before the buffer is rearmed, so
    // no span outlives the reactor's own frame.
    //
    // The pool's ownership methods use try_lock, so contention is explicit backpressure
    // rather than a blocked core. A momentary failure means the core held the lock, not
    // that the pool is exhausted, so contention alone is retried within bounds before a
    // genuinely dropped observation is reported. Ownership is transferred to the core
    // before publishing; the reactor's handle is stale from that point on.
    const char *failure = nullptr;
    auto transferred = hand_over(ingress_pool, kIoOwner, kCoreOwner,
                                 std::span<const std::uint8_t>(socket.buffer.data(), retained),
                                 socket.channel, "ingress", failure);
    if (!transferred) {
      latch_loss(socket.channel, socket.epoch, std::string("ingress ") + failure, header);
      return;
    }

    IngressDescriptor descriptor;
    descriptor.observation = *observation;
    descriptor.raw_span = *raw_span;
    {
      std::lock_guard<std::mutex> lock(bookkeeping);
      if (receive_ordinal == UINT64_MAX) {
        stop.request();
        add_fault({IoError::counter_exhausted, "receive ordinal exhausted", socket.channel, 0});
        return;
      }
      descriptor.receive_ordinal = ++receive_ordinal;
    }
    descriptor.channel = socket.channel.value();
    descriptor.channel_epoch = socket.epoch.value();
    descriptor.path = socket.path;
    descriptor.socket_generation = socket.generation;
    descriptor.payload = *transferred;
    descriptor.length = static_cast<std::uint32_t>(retained);
    descriptor.complete = complete;
    descriptor.peer_port = socket.peer.port();
    descriptor.local_port = socket.local_port;
    {
      std::lock_guard<std::mutex> lock(bookkeeping);
      descriptor.ingress_loss_generation = latch.generation;
    }
    // Socket completion is the observed application datagram-available time. UDP has no
    // observed wire first-bit time, so both stamps share it and the exporter labels the
    // method rather than calling it NIC ingress.
    descriptor.first_byte_ns = stamp;
    descriptor.final_byte_ns = stamp;

    // Account for the handle before publishing it. The core can dequeue and release the
    // descriptor the instant it becomes visible, so incrementing afterwards would race
    // with that release and leave the counter permanently one too high.
    {
      std::lock_guard<std::mutex> lock(bookkeeping);
      ++outstanding_handles;
      pool_high_water = std::max(pool_high_water, outstanding_handles);
    }
    if (!market_lane.try_push(descriptor)) {
      // The lane is full: return the slot the core will never receive (undoing the
      // accounting, or recording a leak), then latch the dropped observation.
      return_slot(ingress_pool, *transferred, socket.channel, true, "ingress");
      latch_loss(socket.channel, socket.epoch, "ingress market lane full", header);
      return;
    }
    std::lock_guard<std::mutex> lock(bookkeeping);
    ++received;
    const auto depth = kMarketLaneCapacity - market_lane.write_available();
    queue_high_water = std::max<std::uint64_t>(queue_high_water, depth);
  }

  // Start one recovery-control request: open, bind and begin the asynchronous connect.
  //
  // Nothing here waits on the peer. The fixed transport deadline is armed first, so a
  // connect, write or read that never completes is closed at the deadline.
  void service_control(const ControlDescriptor &control) {
    std::vector<std::uint8_t> frame(control.length);
    const bool readable =
        read_retrying(control_pool, control.frame, frame) == queues::PoolAccess::ok;
    return_slot(control_pool, control.frame, ChannelId(control.channel), false, "control");
    if (stop.requested())
      return;
    if (!readable) {
      record(
          {IoError::unbound_flow, "control frame slot unreadable", ChannelId(control.channel), 0});
      return;
    }
    boost::system::error_code error;
    // A new connection is a new incarnation, so a late reply from a previous one is an
    // observation only and cannot mix into the current attempt. Raising the incarnation
    // before the close makes the old connection's aborted handlers stale.
    ++incarnation;
    recovery_deadline.cancel();
    recovery_deadline_hit = false;
    if (recovery.is_open())
      recovery.close(error);
    recovery_buffer.clear();
    recovery_stream_offset = 0;
    // Fresh buffers for this incarnation; the old ones live on in any pending handler.
    recovery_request_frame = std::make_shared<const std::vector<std::uint8_t>>(std::move(frame));
    recovery_chunk = std::make_shared<RecoveryChunk>();
    recovery_attempt = control.attempt;
    recovery_request = control.request;
    recovery_channel = control.channel;
    recovery_epoch = control.channel_epoch;
    // The address is a fixed-width NUL-padded field in the trivially copyable
    // descriptor, so its logical length is the prefix before the first NUL.
    const auto *begin = control.peer_address.data();
    const auto *end = std::find(begin, begin + control.peer_address.size(), '\0');
    const std::string address(begin, end);
    recovery_peer_port = control.peer_port;
    recovery_local_port = 0;
    recovery_local_ipv4 = {};
    const boost::asio::ip::tcp::endpoint endpoint(boost::asio::ip::make_address(address, error),
                                                  control.peer_port);
    if (error) {
      record({IoError::connect_failed, error.message(), ChannelId(control.channel), 0});
      publish_transport(kTransportSendFailed, kTransportReasonAddress, {}, 0, 0, false);
      return;
    }
    recovery.open(endpoint.protocol(), error);
    // Binding an ephemeral local port before connecting makes the local endpoint known
    // even when the connection fails, so the journal's ConnectionRef never needs an
    // invented port.
    if (!error)
      recovery.bind(boost::asio::ip::tcp::endpoint(endpoint.protocol(), 0), error);
    if (!error)
      note_local_endpoint();
    if (error) {
      record({IoError::connect_failed, error.message(), ChannelId(control.channel), 0});
      publish_transport(kTransportSendFailed, kTransportReasonConnectFailed, {}, 0, 0, false);
      close_recovery();
      return;
    }
    const auto current = incarnation;
    recovery_deadline.expires_after(std::chrono::nanoseconds(
        static_cast<std::int64_t>(settings.recovery_transport_deadline_ns)));
    recovery_deadline.async_wait([this, current](const boost::system::error_code &waited) {
      // A canceled wait (a newer attempt, completion or shutdown) does nothing.
      if (waited || current != incarnation || shutting_down() || !recovery.is_open())
        return;
      recovery_deadline_hit = true;
      boost::system::error_code ignored;
      recovery.cancel(ignored);
      recovery.close(ignored);
    });
    recovery.async_connect(endpoint, [this, current](const boost::system::error_code &connected) {
      if (current != incarnation || shutting_down())
        return;
      if (connected) {
        record({IoError::connect_failed,
                recovery_deadline_hit ? "ALRC connect missed the transport deadline"
                                      : connected.message(),
                ChannelId(recovery_channel), 0});
        // No byte of the request left this host, so this is a failed send with no span.
        publish_transport(kTransportSendFailed,
                          recovery_deadline_hit ? kTransportReasonDeadline
                                                : kTransportReasonConnectFailed,
                          {}, 0, 0, false);
        close_recovery();
        return;
      }
      note_local_endpoint();
      publish_transport(kTransportConnected, kTransportReasonNone, {}, 0, 0, false);
      send_request(current);
    });
  }

  // Write the whole request asynchronously, then start reading replies.
  //
  // The handler owns a reference to the request bytes, so they outlive the write even
  // if a newer attempt replaces `recovery_request_frame` first.
  void send_request(std::uint64_t current) {
    auto request = recovery_request_frame;
    boost::asio::async_write(
        recovery, boost::asio::buffer(*request),
        [this, current, request](const boost::system::error_code &error, std::size_t written) {
          if (current != incarnation || shutting_down())
            return;
          if (error) {
            // A partial send is not successful submission. The bytes that did leave are
            // kept with their exact TX range, and the attempt fails rather than waiting
            // out its deadline.
            record(
                {IoError::connect_failed,
                 "ALRC request send failed: " +
                     (recovery_deadline_hit ? std::string("transport deadline") : error.message()),
                 ChannelId(recovery_channel), 0});
            publish_transport(
                kTransportSendFailed,
                recovery_deadline_hit ? kTransportReasonDeadline : kTransportReasonWriteFailed,
                std::span<const std::uint8_t>(request->data(), written), 0, written, written != 0);
            close_recovery();
            return;
          }
          publish_transport(kTransportSendComplete, kTransportReasonNone, *request, 0,
                            request->size(), true);
          read_recovery(current);
        });
  }

  // Arm one asynchronous read of ALRC reply bytes and frame whatever arrives.
  //
  // Framing uses the carrier's own declared total length at byte four, and every split
  // and concatenated arrival is handled identically because the buffer is append only.
  // Reading continues for as long as the connection is open; the attempt's fixed
  // transport deadline, not a quiet budget, ends an idle connection.
  // The handler owns a reference to this connection's read buffer, so a pending read
  // of a superseded connection can never write into the buffer a newer one reads.
  void read_recovery(std::uint64_t current) {
    auto chunk = recovery_chunk;
    recovery.async_read_some(
        boost::asio::buffer(*chunk),
        [this, current, chunk](const boost::system::error_code &error, std::size_t read) {
          if (current != incarnation || shutting_down())
            return;
          if (error) {
            // An aborted read belongs to a connection this reactor closed itself (for a
            // newer attempt, or after a frame-length failure); only the deadline's own
            // close is reported, as the deadline.
            if (error == boost::asio::error::operation_aborted && !recovery_deadline_hit)
              return;
            // EOF, a read error and the deadline all end this connection. Whatever
            // partial frame is buffered is retained with its exact RX range; it is never
            // completed by synthesis and never presented as a frame.
            const bool eof = error == boost::asio::error::eof && !recovery_deadline_hit;
            if (!eof)
              record({IoError::connect_failed,
                      recovery_deadline_hit ? std::string("ALRC read missed the transport deadline")
                                            : "ALRC read failed: " + error.message(),
                      ChannelId(recovery_channel), 0});
            publish_transport(eof ? kTransportClosed : kTransportReadFailed,
                              eof                     ? kTransportReasonEof
                              : recovery_deadline_hit ? kTransportReasonDeadline
                                                      : kTransportReasonReadError,
                              recovery_buffer, recovery_stream_offset,
                              recovery_stream_offset + recovery_buffer.size(),
                              !recovery_buffer.empty());
            close_recovery();
            return;
          }
          recovery_buffer.insert(recovery_buffer.end(), chunk->begin(),
                                 chunk->begin() + static_cast<long>(read));
          while (recovery_buffer.size() >= 12) {
            // Total length lives at byte four of the unchanged ALRC v1 carrier.
            std::uint32_t total = 0;
            for (std::size_t i = 0; i < 4; ++i)
              total |= static_cast<std::uint32_t>(recovery_buffer[4 + i]) << (8 * i);
            // An invalid declared length closes the connection with an explicit failure
            // before anything is allocated for it.
            if (total < 56 || total > kRecoverySlotBytes) {
              record({IoError::frame_length, "ALRC declared length outside the carrier envelope",
                      ChannelId(recovery_channel), 0});
              const auto kept = std::min<std::size_t>(recovery_buffer.size(), kRecoverySlotBytes);
              publish_transport(kTransportReadFailed, kTransportReasonFrameLength,
                                std::span<const std::uint8_t>(recovery_buffer.data(), kept),
                                recovery_stream_offset, recovery_stream_offset + kept, true);
              recovery_buffer.clear();
              close_recovery();
              return;
            }
            if (recovery_buffer.size() < total)
              break;
            publish_recovery_frame(total);
            recovery_buffer.erase(recovery_buffer.begin(),
                                  recovery_buffer.begin() + static_cast<long>(total));
          }
          // Whatever remains is an exact partial frame. It stays in `recovery_buffer`, is
          // never completed by synthesis, and is published with its RX range if the
          // connection ends (EOF, error, deadline or shutdown) before it completes.
          read_recovery(current);
        });
  }

  // End the current connection: cancel its deadline and close the socket.
  void close_recovery() {
    recovery_deadline.cancel();
    boost::system::error_code ignored;
    if (recovery.is_open())
      recovery.close(ignored);
  }

  // Return whether shutdown has begun, after which no handler publishes anything.
  bool shutting_down() const noexcept { return shut_down.load(std::memory_order_acquire); }

  // Shut the reactor's resources down. Runs on the reactor thread (posted by
  // `request_stop`), or inline when no reactor thread exists.
  //
  // Old sockets are closed and their generations invalidated so a delayed callback
  // cannot affect a new domain. Draining a socket alone is never proof that old network
  // packets are gone, which is why an epoch transition also needs disjoint tuples. The
  // ALRC connection's exact partial frame is recorded before its close (§3.3).
  void shutdown() {
    if (shut_down.load(std::memory_order_acquire))
      return;
    boost::system::error_code error;
    for (auto &socket : sockets) {
      socket->handle.cancel(error);
      socket->handle.close(error);
      socket->generation = 0;
    }
    recovery_deadline.cancel();
    if (recovery.is_open()) {
      // Publish the buffered partial frame, with its exact RX range, before the close.
      // The aborted read handler that would otherwise report it sees `shut_down` and
      // publishes nothing, so this is the only record of those bytes. Ordering: this
      // runs before `shut_down` is set and therefore before `request_stop` returns,
      // and the core keeps draining the recovery lane after that, so the descriptor
      // reaches the journal and its pool handle is released before the seal.
      if (!recovery_buffer.empty())
        publish_transport(kTransportClosed, kTransportReasonShutdown, recovery_buffer,
                          recovery_stream_offset, recovery_stream_offset + recovery_buffer.size(),
                          true);
      recovery.cancel(error);
      recovery.close(error);
    }
    {
      std::lock_guard<std::mutex> lock(shutdown_mutex);
      shut_down.store(true, std::memory_order_release);
    }
    shutdown_acknowledged.notify_all();
  }

  // Remember the connection's bound local endpoint for every descriptor that follows.
  void note_local_endpoint() {
    boost::system::error_code error;
    const auto local = recovery.local_endpoint(error);
    if (error)
      return;
    recovery_local_port = local.port();
    if (local.address().is_v4())
      recovery_local_ipv4 = local.address().to_v4().to_bytes();
  }

  // Publish one recovery transport outcome to the core on the recovery lane.
  //
  // Frames and transport outcomes share the lane, so the core sees them in exactly the
  // order the reactor observed them: a close can never overtake the frames before it.
  void publish_transport(std::uint8_t event, std::uint8_t reason,
                         std::span<const std::uint8_t> bytes, std::uint64_t begin,
                         std::uint64_t end, bool has_span) {
    RecoveryFrameDescriptor descriptor;
    descriptor.attempt = recovery_attempt;
    descriptor.request = recovery_request;
    descriptor.channel = recovery_channel;
    descriptor.channel_epoch = recovery_epoch;
    descriptor.incarnation = incarnation;
    descriptor.transport_event = event;
    descriptor.transport_reason = reason;
    descriptor.local_port = recovery_local_port;
    descriptor.peer_port = recovery_peer_port;
    descriptor.local_ipv4 = recovery_local_ipv4;
    descriptor.first_byte_ns = descriptor.final_byte_ns = monotonic_now_ns();
    if (has_span && !bytes.empty()) {
      const char *failure = nullptr;
      auto transferred = hand_over(recovery_pool, kIoOwner, kCoreOwner, bytes,
                                   ChannelId(recovery_channel), "recovery", failure);
      if (!transferred) {
        // Without its bytes the outcome is still reported, honestly without a range.
        record({IoError::ingress_full, std::string("recovery ") + failure + " for transport bytes",
                ChannelId(recovery_channel), 0});
        has_span = false;
      } else {
        descriptor.payload = *transferred;
        descriptor.length = static_cast<std::uint32_t>(bytes.size());
        descriptor.stream_begin = begin;
        descriptor.stream_end = end;
      }
    }
    descriptor.has_span = has_span ? 1 : 0;
    const bool holds = descriptor.length != 0;
    if (holds) {
      std::lock_guard<std::mutex> lock(bookkeeping);
      ++outstanding_handles;
    }
    if (!recovery_lane.try_push(descriptor)) {
      if (holds)
        return_slot(recovery_pool, descriptor.payload, ChannelId(recovery_channel), true,
                    "recovery");
      record({IoError::ingress_full, "recovery lane full", ChannelId(recovery_channel), 0});
    }
  }

  // Publish one complete received ALRC frame to the core.
  void publish_recovery_frame(std::uint32_t total) {
    const auto stamp = monotonic_now_ns();
    // The frame is copied into its slot outside the pool mutex (see pool.hpp), so the
    // core can read the previous frame while this one is copied; contention alone is
    // retried within bounds.
    const char *failure = nullptr;
    auto transferred = hand_over(recovery_pool, kIoOwner, kCoreOwner,
                                 std::span<const std::uint8_t>(recovery_buffer.data(), total),
                                 ChannelId(recovery_channel), "recovery", failure);
    if (!transferred) {
      record({IoError::ingress_full, std::string("recovery ") + failure,
              ChannelId(recovery_channel), 0});
      return;
    }
    RecoveryFrameDescriptor descriptor;
    descriptor.attempt = recovery_attempt;
    descriptor.request = recovery_request;
    descriptor.channel = recovery_channel;
    descriptor.channel_epoch = recovery_epoch;
    descriptor.incarnation = incarnation;
    descriptor.stream_begin = recovery_stream_offset;
    descriptor.stream_end = recovery_stream_offset + total;
    recovery_stream_offset = descriptor.stream_end;
    descriptor.payload = *transferred;
    descriptor.length = total;
    descriptor.local_port = recovery_local_port;
    descriptor.peer_port = recovery_peer_port;
    descriptor.local_ipv4 = recovery_local_ipv4;
    descriptor.first_byte_ns = stamp;
    descriptor.final_byte_ns = stamp;
    // Account for the handle before publishing it, for the same reason the ingress path
    // does: the core may release it before this thread resumes.
    {
      std::lock_guard<std::mutex> lock(bookkeeping);
      ++outstanding_handles;
    }
    if (!recovery_lane.try_push(descriptor)) {
      return_slot(recovery_pool, *transferred, ChannelId(recovery_channel), true, "recovery");
      record({IoError::ingress_full, "recovery lane full", ChannelId(recovery_channel), 0});
      return;
    }
  }

  // The reactor loop: start control requests and run the asio event loop until the
  // posted shutdown has run. After a stop request no new control request is started,
  // but the loop keeps running so the shutdown it was asked for executes here.
  void run() {
    while (!shut_down.load(std::memory_order_acquire)) {
      ControlDescriptor control;
      if (!stop.requested() && control_lane.try_pop(control)) {
        service_control(control);
        continue;
      }
      // `run_for` bounds the wait so a control request never waits on a quiet socket
      // set, and so the shutdown is executed promptly.
      context.restart();
      context.run_for(std::chrono::milliseconds(5));
    }
  }
};

// Only `create` constructs a validated reactor.
NativeReceiverIo::NativeReceiverIo() : state_(std::make_unique<State>()) {}

NativeReceiverIo::~NativeReceiverIo() {
  request_stop();
  if (state_ && state_->reactor.joinable())
    state_->reactor.join();
}

// Construct a reactor over the selected delivery flows; see the header contract.
Result<std::unique_ptr<NativeReceiverIo>, IoFault>
NativeReceiverIo::create(Settings settings, std::vector<DeliveryFlow> flows,
                         std::vector<MulticastFlow> multicast, std::uint64_t id_prefix) {
  using Failure = Result<std::unique_ptr<NativeReceiverIo>, IoFault>;
  if (flows.empty() || id_prefix == 0)
    return Failure::failure({IoError::unbound_flow, "no delivery flow bound", std::nullopt, 0});
  // Eighteen sockets is the current ceiling: six per native group for three groups.
  if (flows.size() > 9)
    return Failure::failure(
        {IoError::unbound_flow, "more delivery flows than the registry admits", std::nullopt, 0});
  if (settings.market_descriptors == 0 || settings.market_descriptors > kMarketLaneCapacity ||
      settings.recovery_control_descriptors == 0 ||
      settings.recovery_control_descriptors > kControlLaneCapacity)
    return Failure::failure(
        {IoError::unbound_flow, "lane capacity outside its fixed topology", std::nullopt, 0});
  if (settings.peer_addresses.empty())
    return Failure::failure(
        {IoError::unbound_flow, "an explicit peer allowlist is required", std::nullopt, 0});
  // A nonempty multicast flow list is admitted only for the explicit test transport.
  if (settings.test_multicast == multicast.empty())
    return Failure::failure({IoError::unbound_flow,
                             "multicast flows are required exactly for the test transport",
                             std::nullopt, 0});
  auto io = std::unique_ptr<NativeReceiverIo>(new NativeReceiverIo());
  io->state_->settings = std::move(settings);
  io->state_->injected_contention.store(io->state_->settings.test_contended_releases);
  io->state_->flows = std::move(flows);
  io->state_->multicast = std::move(multicast);
  io->state_->id_prefix = id_prefix;
  return io;
}

// Bind every selected flow's A and B sockets and start the reactor thread.
Result<bool, IoFault> NativeReceiverIo::start() {
  using Failure = Result<bool, IoFault>;
  auto &state = *state_;
  std::uint64_t generation = 0;
  // Every local destination tuple is bound exclusively: there is no duplicate bind and
  // no SO_REUSEPORT load distribution.
  std::set<std::pair<std::string, std::uint16_t>> bound;
  for (const auto &flow : state.flows)
    for (const auto *endpoint : {&flow.path_a, &flow.path_b}) {
      boost::system::error_code error;
      const auto address = boost::asio::ip::make_address(endpoint->address, error);
      if (error)
        return Failure::failure({IoError::bind_failed,
                                 "noncanonical local address: " + endpoint->address, flow.channel,
                                 0});
      if (!bound.emplace(endpoint->address, endpoint->port).second)
        return Failure::failure(
            {IoError::bind_failed, "duplicate local destination tuple", flow.channel, 0});
      auto socket = std::make_unique<State::Socket>(state.context);
      socket->channel = flow.channel;
      socket->epoch = flow.epoch;
      socket->path = endpoint == &flow.path_a ? 1 : 2;
      socket->local_port = endpoint->port;
      socket->generation = ++generation;
      const boost::asio::ip::udp::endpoint local(address, endpoint->port);
      socket->handle.open(local.protocol(), error);
      if (!error)
        socket->handle.bind(local, error);
      if (error)
        return Failure::failure({IoError::bind_failed, error.message(), flow.channel, 0});
      if (state.settings.test_multicast) {
        // The explicit test binding joins a validated group on a numeric interface. It
        // exercises the same decoder and reducers and claims no live multicast support.
        const auto flow_match = std::find_if(
            state.multicast.begin(), state.multicast.end(), [&](const MulticastFlow &row) {
              return row.channel == flow.channel && row.path == socket->path;
            });
        if (flow_match == state.multicast.end())
          return Failure::failure(
              {IoError::bind_failed, "no multicast flow bound for this path", flow.channel, 0});
        const auto group = boost::asio::ip::make_address(flow_match->group_address, error);
        const auto interface = boost::asio::ip::make_address(flow_match->interface_address, error);
        if (error || !group.is_multicast())
          return Failure::failure(
              {IoError::bind_failed, "invalid multicast group or interface", flow.channel, 0});
        socket->handle.set_option(
            boost::asio::ip::multicast::join_group(group.to_v4(), interface.to_v4()), error);
        if (error)
          return Failure::failure({IoError::bind_failed, error.message(), flow.channel, 0});
      }
      state.sockets.push_back(std::move(socket));
    }
  for (auto &socket : state.sockets)
    state.arm(*socket);
  state.reactor = std::thread([&state] { state.run(); });
  return true;
}

// Stop new admission and availability; the reactor itself cancels receives and closes
// the connection. See the header for the threading contract.
void NativeReceiverIo::request_stop() {
  if (!state_)
    return;
  auto &state = *state_;
  stopping_.store(true, std::memory_order_release);
  state.stop.request();
  const bool reactor_running = state.reactor.joinable();
  if (!reactor_running || std::this_thread::get_id() == state.reactor.get_id()) {
    // No other thread owns the resources: shut down inline.
    state.shutdown();
    return;
  }
  if (state.shut_down.load(std::memory_order_acquire))
    return;
  boost::asio::post(state.context, [&state] { state.shutdown(); });
  std::unique_lock<std::mutex> lock(state.shutdown_mutex);
  if (!state.shutdown_acknowledged.wait_for(lock, kShutdownAcknowledgement, [&state] {
        return state.shut_down.load(std::memory_order_acquire);
      })) {
    lock.unlock();
    state.record(
        {IoError::socket_failed, "reactor did not acknowledge shutdown in time", std::nullopt, 0});
  }
}

// Return whether a stop was requested by the core or latched by the reactor itself
// (counter exhaustion), for the core's per-turn check.
bool NativeReceiverIo::stopping() const noexcept {
  return stopping_.load(std::memory_order_acquire) || (state_ && state_->stop.requested());
}

// Wait for the core to drain, then report the seal.
SealResult NativeReceiverIo::seal() {
  request_stop();
  auto &state = *state_;
  if (state.reactor.joinable())
    // Join I/O before destroying callbacks or reducers.
    state.reactor.join();
  // The reactor is joined, so nothing contends with the core's deferred releases any
  // more: the bounded retry completes them now unless the pool refuses one. Done outside
  // `bookkeeping` (retry_deferred takes pool locks, then `bookkeeping`), and repeated
  // while waiting in case the caller is not the core thread and the core defers more.
  state.retry_deferred(true);
  const auto deadline =
      monotonic_now_ns() + static_cast<std::int64_t>(state.settings.drain_timeout_ns);
  while (monotonic_now_ns() < deadline) {
    state.retry_deferred(true);
    {
      std::lock_guard<std::mutex> lock(state.bookkeeping);
      if (state.outstanding_handles == 0)
        break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  // A release still deferred now cannot complete: its slot is recorded as leaked and
  // stays outstanding, so the drain below is reported incomplete, never clean.
  state.leak_deferred();
  SealResult result;
  std::lock_guard<std::mutex> lock(state.bookkeeping);
  result.outstanding_inputs = kMarketLaneCapacity - state.market_lane.write_available();
  result.outstanding_handles = state.outstanding_handles;
  result.received_observations = state.received;
  result.dropped_observations = state.dropped;
  result.queue_high_water = state.queue_high_water;
  result.pool_high_water = state.pool_high_water;
  // Two different facts are reported separately. `application_drained` is delivery
  // accounting: every observation this reactor admitted reached the core and every
  // handle came back. `packets` is packet-capture completeness, which application
  // continuity cannot prove: an application UDP socket cannot observe kernel or network
  // loss, so a clean drain leaves capture completeness UNKNOWN, and a known drop or an
  // undrained backlog makes it INCOMPLETE. This reactor never reports COMPLETE.
  result.application_drained = result.outstanding_inputs == 0 && result.outstanding_handles == 0;
  if (!result.application_drained) {
    result.success = false;
    result.packets = contracts::Completeness::incomplete;
    result.reason = "DRAIN_INCOMPLETE";
    state.add_fault(
        {IoError::drain_incomplete, result.reason, std::nullopt, state.latch.generation});
  } else if (state.dropped != 0) {
    result.success = false;
    result.packets = contracts::Completeness::incomplete;
    result.reason = "INGRESS_LOSS";
  } else {
    result.success = true;
    result.packets = contracts::Completeness::unknown;
    result.reason = "CAPTURE_COMPLETENESS_UNESTABLISHED";
  }
  return result;
}

// Dequeue one physical observation, or return false when the lane is empty.
// Each call first retries deferred core releases once (single attempts, so a still
// contended pool costs this turn nothing more than one try per handle).
bool NativeReceiverIo::try_pop(IngressDescriptor &descriptor) {
  state_->retry_deferred(false);
  return state_->market_lane.try_pop(descriptor);
}

// Copy a descriptor's retained bytes into caller-owned storage.
//
// The pool copies outside its mutex, so the reactor's critical sections are short
// metadata updates; a read that meets one is retried within the contention bounds
// (`kAcquireAttempts` tries and `kContentionBudget`) rather than reported unreadable.
// A handle that is genuinely not ours (wrong pool, slot, owner, generation or size) is
// refused on the first attempt. The core yields between attempts and never blocks on
// the pool mutex.
bool NativeReceiverIo::read(const contracts::PoolHandle &handle, std::vector<std::uint8_t> &out) {
  out.assign(handle.bytes, 0);
  if (handle.pool == kIngressPoolId)
    return read_retrying(state_->ingress_pool, handle, out) == queues::PoolAccess::ok;
  if (handle.pool == kRecoveryPoolId)
    return read_retrying(state_->recovery_pool, handle, out) == queues::PoolAccess::ok;
  return false;
}

// Release one pool slot after every retained reference to it is safe.
//
// The pool's ownership methods use try_lock, so a release can fail because the reactor
// momentarily held the lock rather than because the handle is wrong. Dropping such a
// release would leak the slot and leave the outstanding-handle count permanently high,
// so contention is retried within the same bounds as `read`, and a release that outlasts
// them is deferred (State::deferred) and retried later rather than given up. A handle
// that is genuinely not ours (wrong pool, owner or generation) is refused on the first
// attempt and recorded. The core yields between attempts and never waits on the lock.
bool NativeReceiverIo::release(const contracts::PoolHandle &handle) {
  auto &state = *state_;
  // A handle already deferred is still owned by the core and will be released by the
  // deferred retry; releasing it here as well would be a second release of one slot.
  bool already_deferred = false;
  {
    std::lock_guard<std::mutex> lock(state.deferred_mutex);
    already_deferred =
        std::find(state.deferred.begin(), state.deferred.end(), handle) != state.deferred.end();
  }
  // Recorded after deferred_mutex is released: record() takes `bookkeeping` (lock order).
  if (already_deferred) {
    state.record({IoError::release_refused,
                  "core release repeated while deferred: " + State::describe(handle), std::nullopt,
                  0});
    return false;
  }
  switch (state.release_core(handle, true)) {
  case queues::PoolAccess::ok: {
    std::lock_guard<std::mutex> lock(state.bookkeeping);
    if (state.outstanding_handles != 0)
      --state.outstanding_handles;
    return true;
  }
  case queues::PoolAccess::contended: {
    // Still the core's slot and still counted outstanding; the next try_pop (every core
    // turn) or the seal's post-join retry releases it.
    std::lock_guard<std::mutex> lock(state.deferred_mutex);
    state.deferred.push_back(handle);
    ++state.deferred_total;
    state.deferred_pending.store(state.deferred.size(), std::memory_order_release);
    return true;
  }
  default:
    state.record({IoError::release_refused,
                  "core release refused by the pool: " + State::describe(handle), std::nullopt, 0});
    return false;
  }
}

// Core release deferral counters; see the header contract.
NativeReceiverIo::ReleaseStats NativeReceiverIo::release_stats() const {
  std::lock_guard<std::mutex> lock(state_->deferred_mutex);
  return {state_->deferred_total, state_->deferred.size()};
}

// Latch an unreadable market observation as an ingress loss; see the header contract.
void NativeReceiverIo::report_unreadable(const IngressDescriptor &descriptor) {
  // The descriptor's own stream, epoch and ordinal name the lost observation exactly.
  // An epoch the descriptor cannot express (zero) widens the scope to ALL_SELECTED.
  const auto epoch = ChannelEpoch::make(descriptor.channel_epoch);
  state_->latch_loss(ChannelId(descriptor.channel),
                     epoch ? std::optional<ChannelEpoch>(epoch.value()) : std::nullopt,
                     "INGRESS_HANDLE_UNREADABLE", std::nullopt, IoError::handle_unreadable,
                     descriptor.receive_ordinal);
}

// Record an unreadable recovery-lane descriptor; see the header contract.
void NativeReceiverIo::report_unreadable(const RecoveryFrameDescriptor &descriptor) {
  std::lock_guard<std::mutex> lock(state_->bookkeeping);
  // Received bytes were lost before the core could journal them, so the seal must not
  // report a clean capture.
  ++state_->dropped;
  state_->add_fault({IoError::handle_unreadable,
                     "recovery descriptor unreadable: stream [" +
                         std::to_string(descriptor.stream_begin) + ", " +
                         std::to_string(descriptor.stream_end) + ") incarnation " +
                         std::to_string(descriptor.incarnation),
                     ChannelId(descriptor.channel), 0});
}

// Dequeue one received ALRC application frame, or return false when none is ready.
// Like the market try_pop, it first retries deferred core releases once.
bool NativeReceiverIo::try_pop(RecoveryFrameDescriptor &descriptor) {
  state_->retry_deferred(false);
  return state_->recovery_lane.try_pop(descriptor);
}

// Ask the reactor to connect, send one ALRC request and read replies.
bool NativeReceiverIo::submit_recovery_request(ChannelId owner, const EndpointBinding &recovery,
                                               const contracts::AttemptId &attempt,
                                               const CommandId &request,
                                               const std::vector<std::uint8_t> &frame) {
  if (stopping() || frame.empty() || frame.size() > kRecoverySlotBytes)
    return false;
  // The core is the producer here; contention with the reactor's read of an earlier
  // request is retried within bounds, a full pool is a bounded resource fault.
  const char *failure = nullptr;
  auto transferred =
      state_->hand_over(state_->control_pool, kCoreOwner, kIoOwner,
                        std::span<const std::uint8_t>(frame), owner, "control", failure);
  if (!transferred)
    return false;
  ControlDescriptor control;
  control.attempt = attempt.bytes();
  control.request = request.bytes();
  control.channel = owner.value();
  control.channel_epoch = recovery.session_epoch.value();
  control.frame = *transferred;
  control.length = static_cast<std::uint32_t>(frame.size());
  // The ALRC endpoint comes from the owning channel's registered recovery binding, not
  // from the source LAB recovery port and not from an auxiliary stream.
  const auto copied = std::min(recovery.address.size(), control.peer_address.size() - 1);
  std::copy_n(recovery.address.begin(), copied, control.peer_address.begin());
  control.peer_port = recovery.port;
  if (!state_->control_lane.try_push(control)) {
    // A full control lane is a bounded resource fault, not a retry loop. The slot the
    // reactor will never receive is returned (contention alone is retried; a slot that
    // cannot be returned is recorded and counted).
    state_->return_slot(state_->control_pool, *transferred, owner, false, "control");
    return false;
  }
  return true;
}

// Return the current ingress-loss latch.
IngressLatch NativeReceiverIo::latch() const {
  std::lock_guard<std::mutex> lock(state_->bookkeeping);
  return state_->latch;
}

// Return the exact fault counts and the first `limit` retained rows, for evidence.
IoFaultSummary NativeReceiverIo::fault_summary(std::size_t limit) const {
  IoFaultSummary summary;
  // The row vector is reserved before locking; inside the critical section only the
  // counters and at most `limit` rows are copied (each row's detail string still
  // allocates), so the hold time is O(limit) however many faults the run recorded.
  const auto rows = std::min(limit, kRetainedIoFaults);
  summary.first.reserve(rows);
  std::lock_guard<std::mutex> lock(state_->bookkeeping);
  summary.total = state_->fault_total;
  summary.counts = state_->fault_counts;
  const auto copied = std::min(rows, state_->faults.size());
  summary.first.assign(state_->faults.begin(),
                       state_->faults.begin() + static_cast<std::ptrdiff_t>(copied));
  return summary;
}

// Return the sockets actually bound, for admission evidence.
std::size_t NativeReceiverIo::bound_sockets() const noexcept { return state_->sockets.size(); }

} // namespace atlas::market_data
