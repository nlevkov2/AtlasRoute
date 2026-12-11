// Market I/O reactor: UDP reception, ALRC framing and bounded ingress ownership.
//
// Purpose and responsibilities
//   Own every socket, byte buffer, receive ordinal and ingress producer state of the
//   receiver. It opens two UDP sockets per selected delivery stream bound to the exact
//   A and B destination endpoints, records bytes and timestamps, frames ALRC over TCP,
//   copies admitted bytes into bounded owned pool slots, and release-publishes small
//   descriptors on one SPSC lane per producer/consumer pair.
//
// Role in the architecture
//   The reactor is the only thread that touches a socket. It performs no decoding, no
//   arbitration, no definition resolution and no book mutation: it checks datagram
//   bounds, records physical facts and hands ownership over. The core owner dequeues
//   descriptors into its total application order and does everything else.
//
// Ownership and assumptions
//   * No span escapes its owner. Bytes are copied into a pool slot before the receive
//     buffer is rearmed, and the descriptor carries a generation-checked pool handle.
//     The core releases the slot only after its retained canonical and replay
//     references are safe.
//   * The receive buffer is one byte larger than the native envelope, so an oversized
//     datagram is observed rather than silently truncated to a plausible prefix. A
//     truncation indication is recorded with retained-prefix completeness and is never
//     decoded as a full packet.
//   * UDP cannot provide reliable backpressure. On a full ingress lane or pool the
//     dropped observation is counted, the affected stream and a monotone ingress-loss
//     generation are latched atomically, the highest readable packet sequence and
//     receive ordinal are preserved, and the other sockets keep being serviced. The
//     core sees the latch even when no fault descriptor fits.
//   * Counter exhaustion requests a stop; nothing wraps.
//   * Fault evidence is bounded: the first kRetainedIoFaults rows are kept verbatim and
//     every fault is counted exactly, in total and per IoError (`fault_summary`).
//   * A core release that outlasts the contention bounds is deferred and retried (every
//     core turn, then after the reactor is joined), never dropped, so momentary
//     contention cannot leak a slot or turn into DRAIN_INCOMPLETE (task T10o).
//   * The ALRC exchange (connect, write, reads) is asynchronous on the reactor's own
//     context under one fixed transport deadline per attempt, so a stalled recovery
//     peer never delays UDP reception, and an expired attempt is closed and reported
//     (reason TRANSPORT_DEADLINE) for the coordinator's retry policy.
//   * Shutdown is executed by the reactor and acknowledged to the caller, so no other
//     thread touches a socket. It stops new admission, cancels receives and timers, closes the ALRC
//     connection after recording its exact partial frame, and either drains or
//     explicitly abandons the bounded inputs. A drain deadline yields a failed and
//     incomplete result naming the outstanding handles, never a successful seal.
//   * Every recovery connection outcome (CONNECTED, SEND_COMPLETE, SEND_FAILED,
//     READ_FAILED, CLOSED) is published on the recovery lane in the same order as the
//     complete ALRC frames, with exact TX/RX byte ranges when bytes are involved, so the
//     core can journal it as a RECOVERY_TRANSPORT input. A read aborted because the
//     reactor itself closed an old connection for a newer attempt is not published.
//   * The seal separates delivery accounting (`application_drained`) from packet capture
//     completeness, which a clean drain leaves UNKNOWN: an application socket cannot
//     observe kernel or network loss. Only a known drop or backlog makes it INCOMPLETE.
#pragma once
#include <array>
#include <atlas/contracts/common.hpp>
#include <atlas/contracts/market.hpp>
#include <atlas/core/config.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable I/O fault codes, exported in evidence and journals.
enum class IoError : std::uint16_t {
  none = 0,
  // A requested local destination tuple could not be bound exclusively.
  bind_failed = 1,
  // A socket operation failed in a way that is not a normal cancellation.
  socket_failed = 2,
  // The ALRC connection could not be established, or it closed unexpectedly.
  connect_failed = 3,
  // An ALRC declared frame length is outside the carrier's admitted envelope.
  frame_length = 4,
  // The ingress lane or the owned pool was full, so an observation was dropped.
  ingress_full = 5,
  // A receive ordinal, loss generation or socket generation is exhausted.
  counter_exhausted = 6,
  // The drain deadline expired with inputs or pool handles still outstanding.
  drain_incomplete = 7,
  // A flow was not bound, or a callback arrived with a stale socket generation.
  unbound_flow = 8,
  // The core popped a descriptor but could not read its pool handle (contention outlasted
  // the retry bounds, or the handle was refused), so its bytes were lost to the core.
  handle_unreadable = 9,
  // A slot one side still held could not be returned to its pool: the reactor's own slot
  // (never published, or refused by a full lane) after the bounded contention retry, or
  // a core release still deferred after the seal's final retry with the reactor joined.
  // It stays counted as an outstanding handle, so the seal reports DRAIN_INCOMPLETE.
  slot_leaked = 10,
  // The pool refused a core release outright (a handle that is not the core's: wrong
  // pool, slot, owner or generation, e.g. one already released) or the same handle was
  // released again while its first release was still deferred. Nothing is released;
  // no slot is lost by it.
  release_refused = 11
};
// Return the stable spelling used in journals, evidence and tests.
const char *io_error_name(IoError error) noexcept;

// One I/O failure with its stream scope when one is known.
struct IoFault {
  IoError error = IoError::none;
  std::string detail;
  std::optional<ChannelId> channel;
  std::uint64_t loss_generation = 0;
};

// Most fault rows the reactor keeps verbatim, in recording order. A recurring fault (one
// HANDLE_UNREADABLE or INGRESS_FULL per lost observation) would otherwise grow the list
// for the whole run. Rows after this bound are not retained, but every fault is still
// counted exactly, in total and per IoError (IoFaultSummary), so none goes uncounted.
inline constexpr std::size_t kRetainedIoFaults = 64;
// Number of IoError values, NONE through RELEASE_REFUSED: the size of the per-error counts.
// A new IoError must be added after RELEASE_REFUSED and this bound moved to it.
inline constexpr std::size_t kIoErrorCount = static_cast<std::size_t>(IoError::release_refused) + 1;

// Exact I/O fault accounting plus a bounded prefix of the rows.
//
// `total` and `counts` cover every fault recorded since the reactor was created
// (including the seal's DRAIN_INCOMPLETE); the sum of `counts` equals `total`. `first`
// holds the earliest rows verbatim, in recording order, at most the requested limit and
// never more than kRetainedIoFaults, so `first.size() < total` means later rows exist
// that were not retained or not copied. Count faults through `count`, never through the
// length of `first`.
struct IoFaultSummary {
  std::uint64_t total = 0;
  // Indexed by the IoError's numeric value.
  std::array<std::uint64_t, kIoErrorCount> counts{};
  std::vector<IoFault> first;

  // Return the exact number of recorded faults with `error`.
  std::uint64_t count(IoError error) const noexcept {
    const auto index = static_cast<std::size_t>(error);
    return index < counts.size() ? counts[index] : 0;
  }
};

// One selected delivery flow: a registered stream and its two destination endpoints.
struct DeliveryFlow {
  ChannelId channel;
  ChannelEpoch epoch;
  contracts::FeedKind feed{};
  // Owning incremental channel, which is how an auxiliary stream associates upward.
  ChannelId incremental;
  // The exact A and B destination endpoints from the resolved registry. Simulator
  // source ports are not these destination ports and are never inferred from a payload.
  EndpointBinding path_a, path_b;
};

// One physical observation handed to the core, kept inside the SPSC descriptor bound.
//
// It is trivially copyable and carries no pointer: the bytes live in the pool slot the
// handle names, and the core copies them out before releasing it.
struct IngressDescriptor {
  std::array<std::uint8_t, 16> observation{};
  std::array<std::uint8_t, 16> raw_span{};
  std::uint64_t receive_ordinal = 0;
  std::uint32_t channel = 0;
  std::uint64_t channel_epoch = 0;
  // 1 is the A path and 2 the B path, matching the shared observation-path domain.
  std::uint8_t path = 0;
  std::uint64_t socket_generation = 0;
  contracts::PoolHandle payload{};
  std::uint32_t length = 0;
  // False when the operating system indicated truncation or returned excess beyond the
  // receive sentinel. The retained prefix stays evidence and is never decoded whole.
  bool complete = true;
  std::uint64_t ingress_loss_generation = 0;
  // Application datagram-available time. UDP has no observed wire first-bit time, so
  // both stamps share application completion and the method is labelled explicitly.
  std::int64_t first_byte_ns = 0, final_byte_ns = 0;
  std::uint16_t peer_port = 0, local_port = 0;
};

// One ALRC application frame handed to the core.
struct RecoveryFrameDescriptor {
  std::array<std::uint8_t, 16> attempt{};
  std::array<std::uint8_t, 16> request{};
  std::uint32_t channel = 0;
  std::uint64_t channel_epoch = 0;
  std::uint64_t incarnation = 0;
  // Half-open unwrapped application byte offsets of this frame inside the connection's
  // receive direction, which is what the exporter associates raw spans to.
  std::uint64_t stream_begin = 0, stream_end = 0;
  contracts::PoolHandle payload{};
  std::uint32_t length = 0;
  std::int64_t first_byte_ns = 0, final_byte_ns = 0;
  // Zero for a complete received ALRC frame. Otherwise one of the `kTransport*` event
  // codes below, describing a connection outcome the core must journal as a
  // RECOVERY_TRANSPORT input: the payload (if `length` is nonzero) then holds the exact
  // TX bytes sent or RX bytes retained, and `has_span` says whether the stream offsets
  // describe them.
  std::uint8_t transport_event = 0;
  // One of the `kTransportReason*` codes; meaningful only with a transport event.
  std::uint8_t transport_reason = 0;
  std::uint8_t has_span = 0;
  // The connection's endpoints. The local port is bound before connecting, so it is
  // known even for a connection that never completed.
  std::uint16_t local_port = 0, peer_port = 0;
  std::array<std::uint8_t, 4> local_ipv4{};
};

// Transport event codes carried by `RecoveryFrameDescriptor::transport_event`; they match
// the journal's RECOVERY_TRANSPORT `event` values one for one.
inline constexpr std::uint8_t kTransportConnected = 1, kTransportSendComplete = 2,
                              kTransportSendFailed = 3, kTransportReadFailed = 4,
                              kTransportClosed = 5;
// Transport reason codes carried by `RecoveryFrameDescriptor::transport_reason`.
inline constexpr std::uint8_t kTransportReasonNone = 0, kTransportReasonConnectFailed = 1,
                              kTransportReasonWriteFailed = 2, kTransportReasonEof = 3,
                              kTransportReasonReadError = 4, kTransportReasonFrameLength = 5,
                              kTransportReasonAddress = 6, kTransportReasonDeadline = 7,
                              // This receiver closed the connection because it is shutting
                              // down; any partial frame it held is carried as the span.
    kTransportReasonShutdown = 8;

// Reduce a popped recovery-lane descriptor whose payload could not be read to what can
// still be delivered honestly, after the caller has reported it (`report_unreadable`)
// and released its handle.
//
// A complete ALRC frame (no transport event) is nothing without its bytes: returns
// false and the caller drops it; its attempt fails closed on its own. A transport
// outcome (SEND_COMPLETE, SEND_FAILED, READ_FAILED, CLOSED) is still an observed fact,
// so its span and payload reference are cleared (has_span 0, length 0, empty handle and
// stream range), exactly as the reactor reports an outcome whose bytes did not fit the
// pool, and true is returned: the caller delivers it without a range rather than
// leaving the attempt to fail only at its deadline.
bool strip_unreadable_payload(RecoveryFrameDescriptor &descriptor) noexcept;

// The monotone ingress-loss latch the core observes even when no descriptor fits.
struct IngressLatch {
  // Zero means no loss has been latched in this run.
  std::uint64_t generation = 0;
  // True when the loss scope is unknown, which fences every selected native group.
  bool all_selected = false;
  std::optional<ChannelId> channel;
  // The epoch of the socket that lost the observation, attributed exactly as that
  // socket's datagrams are. The core's reducer ignores a STREAM fault whose epoch is not
  // its owner's, so an assumed epoch would silently drop a real loss on any channel not
  // at that epoch. Absent only when the channel is absent.
  std::optional<ChannelEpoch> epoch;
  std::uint64_t lost_observations = 0;
  std::uint64_t receive_ordinal = 0;
  // Highest readable but unverified packet header seen on the affected stream. It is
  // never a verified receipt.
  std::optional<std::uint32_t> highest_header_observed;
  std::string reason;
  // When the reactor observed the loss, on the reactor's own monotonic clock. The core
  // reads the latch later, so its own read time would overstate how long the receiver
  // took to notice.
  std::int64_t observed_at_ns = 0;
};

// Fold one dropped observation into the latch, without its generation or counters.
//
// The latch keeps a single STREAM scope only while every loss since the run began
// came from one delivery stream in one epoch. A loss on a different channel, or on the
// same channel in a different epoch, widens the scope to ALL_SELECTED, because a
// single (channel, epoch) pair can no longer name everything that was lost. An unknown
// channel widens it immediately. The caller holds the latch's lock and advances the
// generation; this function is pure so the scope rule can be tested without sockets.
void merge_ingress_loss(IngressLatch &latch, std::optional<ChannelId> channel,
                        std::optional<ChannelEpoch> epoch, std::string reason,
                        std::optional<std::uint32_t> header, std::uint64_t receive_ordinal,
                        std::int64_t observed_at_ns);

// The result of sealing the reactor.
struct SealResult {
  bool success = false;
  // Packet-capture completeness: UNKNOWN unless a known loss makes it INCOMPLETE. An
  // application socket cannot establish COMPLETE.
  contracts::Completeness packets = contracts::Completeness::unknown;
  // Application delivery accounting: every admitted observation reached the core and
  // every pool handle was returned. This is not evidence of packet capture.
  bool application_drained = false;
  // Inputs the core never dequeued and pool handles the core never released.
  std::uint64_t outstanding_inputs = 0, outstanding_handles = 0;
  std::uint64_t received_observations = 0, dropped_observations = 0;
  std::uint64_t queue_high_water = 0, pool_high_water = 0;
  std::string reason;
};

class NativeReceiverIo {
public:
  // Bounded lane and pool topology, materialized from the admitted binding.
  struct Settings {
    // Existing ingress market lane and recovery-control lane capacities.
    std::uint32_t market_descriptors = 4096;
    std::uint32_t recovery_control_descriptors = 256;
    // Nanoseconds to wait for the core to drain before sealing incomplete.
    std::uint64_t drain_timeout_ns = 5000000000;
    // Fixed total transport deadline of one ALRC attempt, from the start of its connect;
    // progress never extends it. The runner sets it to the attempt deadline.
    std::uint64_t recovery_transport_deadline_ns = 2000000000;
    // Peer-address allowlist. A datagram from an unlisted peer is not admitted, and
    // peer identity is never inferred from an SBE payload.
    std::vector<std::string> peer_addresses{"127.0.0.1"};
    // Local multicast is an explicit test binding with validated group and interface
    // addresses. It exercises the same decoder and reducers; it does not reinterpret a
    // unicast manifest or claim live multicast support.
    bool test_multicast = false;
    // Test-only fault injection, zero in every admitted run: this many core release
    // operations (one `release` call's bounded retry, or one deferred retry of one
    // handle) report contention without touching the pool, so the deferral path can be
    // exercised deterministically.
    std::uint32_t test_contended_releases = 0;
  };

  // One explicit multicast test flow, used only when `test_multicast` is set.
  struct MulticastFlow {
    ChannelId channel;
    std::uint8_t path = 0;
    std::string group_address, interface_address;
    std::uint16_t port = 0;
  };

  // Construct a reactor over the selected delivery flows.
  //
  // Nothing is opened here. `start` binds the sockets, so a configuration failure
  // cannot leave a half-open socket set behind.
  static Result<std::unique_ptr<NativeReceiverIo>, IoFault>
  create(Settings settings, std::vector<DeliveryFlow> flows, std::vector<MulticastFlow> multicast,
         std::uint64_t id_prefix);
  ~NativeReceiverIo();
  NativeReceiverIo(const NativeReceiverIo &) = delete;
  NativeReceiverIo &operator=(const NativeReceiverIo &) = delete;

  // Bind every selected flow's A and B sockets and start the reactor thread.
  //
  // Selecting an incremental stream implies receiving its definition and snapshot
  // streams, so the caller passes all three flows and all six sockets are bound: no
  // duplicate bind and no SO_REUSEPORT load distribution exists.
  Result<bool, IoFault> start();

  // Stop new admission and availability, cancel receives and close the connection.
  //
  // Callable from any thread, any number of times. Socket, generation and recovery
  // buffer mutation happens only on the reactor: the shutdown is posted there and this
  // call returns once the reactor acknowledges it (bounded; a missed acknowledgement is
  // recorded as a fault). Without a running reactor it shuts down inline. The ALRC
  // connection's exact partial frame is recorded before the close. This does not seal:
  // call `seal` afterwards to obtain the drain result.
  void request_stop();

  // Wait for the core to drain, then report the seal.
  //
  // After the reactor thread is joined, deferred core releases are retried once more
  // (contention is no longer possible); any still unreleased is recorded as SLOT_LEAKED
  // and stays outstanding. Expiry of the drain deadline yields a failed and incomplete
  // result naming the outstanding inputs and pool handles; it never fabricates
  // completion.
  SealResult seal();

  // Dequeue one physical observation, or return false when the lane is empty.
  //
  // Only the core owner may call this. The descriptor's pool handle is owned by the
  // caller until `release` is called on it. Each call first retries any deferred core
  // releases once (see `release`), so every core turn retries them.
  bool try_pop(IngressDescriptor &descriptor);
  // Copy a descriptor's retained bytes into caller-owned storage.
  //
  // Contention with the reactor is retried within fixed bounds (a minimum attempt count
  // and a wall-time budget), so a valid owned handle does not fail merely because the
  // reactor held the pool lock. A wrong pool, slot, owner, generation or size is refused
  // on the first attempt. On false the caller must call `report_unreadable`.
  bool read(const contracts::PoolHandle &handle, std::vector<std::uint8_t> &out);
  // Release one pool slot after every retained reference to it is safe. Core thread only.
  //
  // Contention is retried within the same bounds as `read`. A release still contended
  // after them is deferred, not dropped: the reactor keeps the handle in a bounded queue
  // (at most one entry per core-owned slot) and retries it at the start of every
  // `try_pop`, then once more in `seal` after the reactor thread is joined, when no
  // contention is possible, before the seal decides DRAIN_INCOMPLETE. A deferred handle
  // stays owned by the core and counted outstanding until its release succeeds; one that
  // still cannot be released at the seal is recorded as SLOT_LEAKED. Returns true when
  // the slot was released or deferred: either way the caller must not use or release the
  // handle again. Returns false, records RELEASE_REFUSED and releases nothing when the
  // pool refuses the handle at once (wrong pool, slot, owner or generation, e.g. already
  // released) or the same handle is already deferred. Under contention the pool reports
  // contention before it validates, so such a refusal may instead surface at the deferred
  // retry (still RELEASE_REFUSED) after this returned true.
  bool release(const contracts::PoolHandle &handle);
  // Core release deferral counters (see `release`): `deferred` counts every release
  // that had to be deferred since the reactor was created, `pending` the handles still
  // waiting for their deferred release now.
  struct ReleaseStats {
    std::uint64_t deferred = 0, pending = 0;
  };
  ReleaseStats release_stats() const;
  // Report a popped market observation whose handle could not be read.
  //
  // The observation is lost to the core exactly as if the reactor had dropped it, so it
  // is latched as an ingress loss on the descriptor's own stream and epoch (reason
  // INGRESS_HANDLE_UNREADABLE, fault HANDLE_UNREADABLE, its own receive ordinal), counted
  // as dropped, and seen by the core at its next latch check as an IngressFault rather
  // than as a silent sequence gap. Core thread only; the handle is still released by
  // the caller.
  void report_unreadable(const IngressDescriptor &descriptor);
  // Report a popped recovery-lane descriptor whose handle could not be read.
  //
  // Recorded as a HANDLE_UNREADABLE fault naming the channel, stream range and
  // incarnation, and counted as dropped so the seal cannot claim a clean capture. The
  // attempt it belonged to fails closed on its own (a missing chunk is a CHUNK_CONFLICT,
  // a missing outcome its deadline). Core thread only.
  void report_unreadable(const RecoveryFrameDescriptor &descriptor);

  // Dequeue one received ALRC application frame, or return false when none is ready.
  // Like the market `try_pop`, it first retries any deferred core releases once.
  bool try_pop(RecoveryFrameDescriptor &descriptor);

  // Ask the reactor to connect, send one ALRC request and read replies.
  //
  // The control lane is separate from the private cancel and status lanes, so recovery
  // control can never starve them. Returns false when the control lane is full, which
  // the caller treats as a bounded resource fault rather than a retry loop.
  bool submit_recovery_request(ChannelId owner, const EndpointBinding &recovery,
                               const contracts::AttemptId &attempt, const CommandId &request,
                               const std::vector<std::uint8_t> &frame);

  // Return the current ingress-loss latch. The core checks this at every turn, before
  // publishing or allowing downstream availability.
  IngressLatch latch() const;
  // Return whether a stop has been requested by the core or latched by the reactor
  // (counter exhaustion), for the core's per-turn check.
  bool stopping() const noexcept;
  // Return the exact fault total and per-error counts recorded so far, with the first
  // `limit` retained rows (at most kRetainedIoFaults), for evidence. Only those rows are
  // copied under the bookkeeping lock, so a status poll costs O(limit) however many
  // faults a long run accumulates. Reading does not clear anything.
  IoFaultSummary fault_summary(std::size_t limit = kRetainedIoFaults) const;
  // Return the sockets actually bound, for admission evidence.
  std::size_t bound_sockets() const noexcept;

private:
  // Only `create` constructs a validated reactor.
  NativeReceiverIo();
  struct State;
  std::unique_ptr<State> state_;
  std::atomic<bool> stopping_{false};
};

} // namespace atlas::market_data
