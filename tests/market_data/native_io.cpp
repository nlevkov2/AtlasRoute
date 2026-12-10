// Reactor tests for the ALRC recovery transport and shutdown (second-review findings 1, 2).
//
// Purpose and responsibilities
//   Drive the production `NativeReceiverIo` with real loopback sockets:
//     1. a recovery peer that stalls the connect, stays silent, or replies late never
//        delays UDP reception; the attempt's fixed transport deadline closes a stalled or
//        silent attempt and is reported (reason TRANSPORT_DEADLINE), a retry on a new
//        incarnation succeeds, and a reply that arrives after a quiet period but within
//        the deadline is still read;
//     2. `request_stop` from the core thread returns promptly and the reactor alone
//        tears down: during UDP reception, during a pending connect, and during a
//        partially received ALRC frame. The only descriptor a stop may publish is the
//        exact partial ALRC frame it records before closing (§3.3);
//     3. a superseding attempt owns its own request and read buffers, and an ingress
//        loss is latched with the losing socket's own epoch.
//
// Role in the architecture
//   The fake core thread. It pops descriptors, releases their pool handles and submits
//   recovery requests exactly as the runner does; the peer is a test-owned TCP socket.
//
// Ownership and assumptions
//   * Loopback only; ports are ephemeral ports obtained from the kernel just before use.
//   * The pending-connect peer is a listener with a zero backlog whose accept queue is
//     filled by unaccepted connections, so further SYNs are dropped and a connect stays
//     pending (Linux behavior). The test checks that precondition explicitly.
//   * Data races are what finding 2 is about; this suite proves the observable contract
//     (bounded, acknowledged, nothing after stop). The race-freedom proof itself needs
//     ThreadSanitizer, whose result is reported separately.
#define BOOST_TEST_MODULE AtlasMarketDataIo
#include <boost/test/included/unit_test.hpp>

#include <atlas/market_data/io.hpp>
#include <atomic>
#include <boost/asio.hpp>
#include <cerrno>
#include <chrono>
#include <optional>
#include <poll.h>
#include <sys/socket.h>
#include <thread>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
using boost::asio::ip::tcp;
using boost::asio::ip::udp;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::uint32_t kChannel = 101;

// Return a currently free loopback port of the given protocol.
template <class Protocol> std::uint16_t free_port() {
  boost::asio::io_context io;
  typename Protocol::socket socket(io);
  socket.open(Protocol::v4());
  socket.bind({boost::asio::ip::make_address("127.0.0.1"), 0});
  return socket.local_endpoint().port();
}

// An endpoint on loopback.
EndpointBinding loopback(std::uint16_t port) {
  EndpointBinding endpoint;
  endpoint.address = "127.0.0.1";
  endpoint.port = port;
  endpoint.session_epoch = SessionEpoch::make(1).value();
  return endpoint;
}

// A started reactor over one delivery flow (A and B on fresh UDP ports).
struct Reactor {
  std::uint16_t path_a = free_port<udp>(), path_b = free_port<udp>();
  std::unique_ptr<NativeReceiverIo> io;

  // Create and start the reactor with `deadline` as the recovery transport deadline.
  explicit Reactor(std::chrono::milliseconds deadline) {
    NativeReceiverIo::Settings settings;
    settings.recovery_transport_deadline_ns =
        static_cast<std::uint64_t>(std::chrono::nanoseconds(deadline).count());
    settings.drain_timeout_ns = 500'000'000;
    DeliveryFlow flow;
    flow.channel = ChannelId(kChannel);
    flow.epoch = ChannelEpoch::make(1).value();
    flow.incremental = ChannelId(kChannel);
    flow.path_a = loopback(path_a);
    flow.path_b = loopback(path_b);
    auto created = NativeReceiverIo::create(settings, {flow}, {}, 7);
    BOOST_REQUIRE(bool(created));
    io = std::move(created.value());
    BOOST_REQUIRE(bool(io->start()));
  }

  // Ask the reactor to run one ALRC attempt against `port`.
  void submit(std::uint16_t port, std::uint64_t attempt) {
    const std::vector<std::uint8_t> frame(56, static_cast<std::uint8_t>(attempt));
    BOOST_REQUIRE(io->submit_recovery_request(ChannelId(kChannel), loopback(port),
                                              contracts::AttemptId::generated(9, attempt).value(),
                                              CommandId::generated(9, attempt).value(), frame));
  }

  // Wait up to `limit` for one market observation; release it.
  bool ingress(std::chrono::milliseconds limit) {
    const auto until = Clock::now() + limit;
    IngressDescriptor descriptor;
    while (Clock::now() < until) {
      if (io->try_pop(descriptor)) {
        if (descriptor.length != 0)
          io->release(descriptor.payload);
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
  }

  // Wait up to `limit` for the next recovery-lane descriptor; release its bytes.
  std::optional<RecoveryFrameDescriptor> recovery(std::chrono::milliseconds limit) {
    const auto until = Clock::now() + limit;
    RecoveryFrameDescriptor descriptor;
    while (Clock::now() < until) {
      if (io->try_pop(descriptor)) {
        if (descriptor.length != 0)
          io->release(descriptor.payload);
        return descriptor;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
  }

  // Drain and release every market observation still queued.
  void drain_ingress() {
    IngressDescriptor descriptor;
    while (io->try_pop(descriptor))
      if (descriptor.length != 0)
        io->release(descriptor.payload);
  }
};

// Send one datagram to a loopback port.
void send_datagram(std::uint16_t port, std::uint32_t sequence) {
  boost::asio::io_context io;
  udp::socket socket(io, udp::v4());
  std::vector<std::uint8_t> bytes(24, 0);
  for (unsigned i = 0; i < 4; ++i)
    bytes[i] = static_cast<std::uint8_t>(sequence >> (8 * i));
  socket.send_to(boost::asio::buffer(bytes), {boost::asio::ip::make_address("127.0.0.1"), port});
}

// One complete ALRC carrier frame of `total` bytes (declared length at byte four).
std::vector<std::uint8_t> alrc_frame(std::uint32_t total) {
  std::vector<std::uint8_t> frame(total, 0x5a);
  for (unsigned i = 0; i < 4; ++i)
    frame[4 + i] = static_cast<std::uint8_t>(total >> (8 * i));
  return frame;
}

// A listener that accepts nothing and whose accept queue is full, so a further connect
// stays pending (its SYNs are dropped).
struct StalledListener {
  boost::asio::io_context io;
  tcp::acceptor acceptor{io};
  std::vector<std::unique_ptr<tcp::socket>> fillers;
  std::uint16_t port = 0;

  // Listen with a zero backlog and fill the accept queue with unaccepted connections.
  StalledListener() {
    acceptor.open(tcp::v4());
    acceptor.bind({boost::asio::ip::make_address("127.0.0.1"), 0});
    acceptor.listen(0);
    port = acceptor.local_endpoint().port();
    for (int index = 0; index < 8; ++index) {
      auto socket = std::make_unique<tcp::socket>(io);
      socket->open(tcp::v4());
      socket->non_blocking(true);
      // A raw connect: Asio's synchronous connect polls without a timeout even on a
      // non-blocking socket, which would wait out every SYN retry here.
      const tcp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), port);
      const int result =
          ::connect(socket->native_handle(), target.data(), static_cast<socklen_t>(target.size()));
      bool connected = result == 0;
      if (result != 0 && errno == EINPROGRESS) {
        // Give the handshake a moment; a dropped SYN means the queue is now full.
        pollfd poll_fd{socket->native_handle(), POLLOUT, 0};
        connected = ::poll(&poll_fd, 1, 100) == 1;
      }
      fillers.push_back(std::move(socket));
      if (!connected)
        return;
    }
    BOOST_FAIL("could not fill the listener's accept queue");
  }
};

// A peer that accepts connections in order and, per connection index, waits
// `delays[i]` after reading the request and then writes `replies[i]` (possibly empty),
// holding the connection open until destroyed.
struct ScriptedPeer {
  boost::asio::io_context io;
  tcp::acceptor acceptor{io, {boost::asio::ip::make_address("127.0.0.1"), 0}};
  std::vector<std::chrono::milliseconds> delays;
  std::vector<std::vector<std::uint8_t>> replies;
  std::vector<std::unique_ptr<tcp::socket>> held;
  std::atomic<bool> done{false};
  std::thread worker;
  std::uint16_t port = acceptor.local_endpoint().port();

  // Start accepting.
  ScriptedPeer(std::vector<std::chrono::milliseconds> waits,
               std::vector<std::vector<std::uint8_t>> bytes)
      : delays(std::move(waits)), replies(std::move(bytes)) {
    acceptor.non_blocking(true);
    worker = std::thread([this] { serve(); });
  }
  // Stop serving and close every held connection.
  ~ScriptedPeer() {
    done = true;
    worker.join();
  }

  // Accept each connection, read its 56-byte request, wait, reply, hold.
  void serve() {
    for (std::size_t index = 0; index < delays.size() && !done; ++index) {
      auto socket = std::make_unique<tcp::socket>(io);
      boost::system::error_code error;
      while (!done) {
        acceptor.accept(*socket, error);
        if (!error)
          break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      }
      if (done)
        return;
      std::vector<std::uint8_t> request(56);
      boost::asio::read(*socket, boost::asio::buffer(request), error);
      const auto until = Clock::now() + delays[index];
      while (!done && Clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
      if (!replies[index].empty())
        boost::asio::write(*socket, boost::asio::buffer(replies[index]), error);
      held.push_back(std::move(socket));
    }
    while (!done)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
};

// Return how long `work` took.
template <class Work> std::chrono::milliseconds timed(Work &&work) {
  const auto start = Clock::now();
  work();
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
}

} // namespace

// Finding 1: a connect that cannot complete. UDP keeps being received while it is
// pending, and the fixed deadline closes it as SEND_FAILED/TRANSPORT_DEADLINE with no
// byte sent. A synchronous connect would hold the reactor (SYN retries) for seconds.
BOOST_AUTO_TEST_CASE(pending_connect_neither_blocks_udp_nor_outlives_its_deadline) {
  StalledListener listener;
  Reactor reactor(std::chrono::milliseconds(1500));
  reactor.submit(listener.port, 1);
  // Precondition: the connect is really pending.
  BOOST_REQUIRE(!reactor.recovery(std::chrono::milliseconds(300)));
  send_datagram(reactor.path_a, 1);
  BOOST_CHECK_MESSAGE(reactor.ingress(std::chrono::milliseconds(500)),
                      "a datagram waited behind the pending recovery connect");
  const auto outcome = reactor.recovery(std::chrono::milliseconds(4000));
  BOOST_REQUIRE_MESSAGE(outcome, "the pending connect was never closed by its deadline");
  BOOST_CHECK_EQUAL(outcome->transport_event, kTransportSendFailed);
  BOOST_CHECK_EQUAL(outcome->transport_reason, kTransportReasonDeadline);
  BOOST_CHECK_EQUAL(outcome->has_span, 0);
  reactor.io->request_stop();
  reactor.io->seal();
}

// Finding 1: a peer that accepts and reads the request but never replies. UDP flows
// during the silence; the deadline reports READ_FAILED/TRANSPORT_DEADLINE no earlier
// than the deadline; a retry on a new incarnation is then answered and its frame read.
BOOST_AUTO_TEST_CASE(silent_peer_expires_at_deadline_and_retry_succeeds) {
  ScriptedPeer peer({std::chrono::milliseconds(0), std::chrono::milliseconds(0)},
                    {{}, alrc_frame(64)});
  Reactor reactor(std::chrono::milliseconds(600));
  const auto submitted = Clock::now();
  reactor.submit(peer.port, 1);
  const auto connected = reactor.recovery(std::chrono::milliseconds(2000));
  BOOST_REQUIRE(connected);
  BOOST_CHECK_EQUAL(connected->transport_event, kTransportConnected);
  const auto sent = reactor.recovery(std::chrono::milliseconds(2000));
  BOOST_REQUIRE(sent);
  BOOST_CHECK_EQUAL(sent->transport_event, kTransportSendComplete);
  send_datagram(reactor.path_b, 2);
  BOOST_CHECK(reactor.ingress(std::chrono::milliseconds(300)));
  const auto expired = reactor.recovery(std::chrono::milliseconds(4000));
  BOOST_REQUIRE_MESSAGE(expired, "a silent peer was never closed by the transport deadline");
  BOOST_CHECK(Clock::now() - submitted >= std::chrono::milliseconds(600));
  BOOST_CHECK_EQUAL(expired->transport_event, kTransportReadFailed);
  BOOST_CHECK_EQUAL(expired->transport_reason, kTransportReasonDeadline);
  const auto first_incarnation = expired->incarnation;

  reactor.submit(peer.port, 2);
  std::optional<RecoveryFrameDescriptor> frame;
  for (int index = 0; index < 4 && !frame; ++index) {
    auto next = reactor.recovery(std::chrono::milliseconds(2000));
    BOOST_REQUIRE(next);
    if (next->transport_event == 0)
      frame = next;
  }
  BOOST_REQUIRE(frame);
  BOOST_CHECK_EQUAL(frame->length, 64u);
  BOOST_CHECK_GT(frame->incarnation, first_incarnation);
  reactor.io->request_stop();
  reactor.io->seal();
}

// Finding 1: a reply that arrives after a quiet period, but within the attempt's
// deadline, is read and framed. (A fixed quiet budget used to stop reading for good.)
BOOST_AUTO_TEST_CASE(late_reply_within_deadline_is_read) {
  ScriptedPeer peer({std::chrono::milliseconds(700)}, {alrc_frame(80)});
  Reactor reactor(std::chrono::milliseconds(3000));
  reactor.submit(peer.port, 1);
  std::optional<RecoveryFrameDescriptor> frame;
  for (int index = 0; index < 3 && !frame; ++index) {
    auto next = reactor.recovery(std::chrono::milliseconds(2500));
    BOOST_REQUIRE_MESSAGE(next, "the late reply was never read");
    BOOST_REQUIRE(next->transport_event == 0 || next->transport_event == kTransportConnected ||
                  next->transport_event == kTransportSendComplete);
    if (next->transport_event == 0)
      frame = next;
  }
  BOOST_REQUIRE(frame);
  BOOST_CHECK_EQUAL(frame->length, 80u);
  reactor.io->request_stop();
  reactor.io->seal();
}

// Finding 2: shutdown from the core thread while datagrams are arriving on both paths.
// The call returns promptly with the reactor's acknowledgement, the seal completes and
// no acknowledgement fault is recorded.
BOOST_AUTO_TEST_CASE(shutdown_during_udp_reception_is_acknowledged) {
  Reactor reactor(std::chrono::milliseconds(2000));
  std::atomic<bool> sending{true};
  std::thread sender([&] {
    for (std::uint32_t sequence = 1; sending; ++sequence)
      send_datagram(sequence % 2 ? reactor.path_a : reactor.path_b, sequence);
  });
  const auto until = Clock::now() + std::chrono::milliseconds(150);
  while (Clock::now() < until)
    reactor.drain_ingress();
  const auto stopping = timed([&] { reactor.io->request_stop(); });
  BOOST_CHECK_LT(stopping.count(), 1000);
  BOOST_CHECK(reactor.io->stopping());
  reactor.drain_ingress();
  const auto sealing = timed([&] { reactor.io->seal(); });
  sending = false;
  sender.join();
  BOOST_CHECK_LT(sealing.count(), 1500);
  // The missed acknowledgement is a SOCKET_FAILED fault. The flood may record more
  // INGRESS_FULL drops than the reactor retains rows for, so the retained rows are
  // scanned and every SOCKET_FAILED fault (exact count) must be among them: none can
  // escape the scan beyond the bound.
  const auto faults = reactor.io->fault_summary();
  std::uint64_t socket_rows = 0;
  for (const auto &fault : faults.first) {
    BOOST_CHECK_MESSAGE(fault.detail.find("acknowledge") == std::string::npos, fault.detail);
    if (fault.error == IoError::socket_failed)
      ++socket_rows;
  }
  BOOST_CHECK_EQUAL(socket_rows, faults.count(IoError::socket_failed));
}

// Finding 2: shutdown while the recovery connect is pending. The reactor closes the
// connection itself; stop and seal are bounded, and no transport outcome is published
// after the stop.
BOOST_AUTO_TEST_CASE(shutdown_during_connection_establishment_is_bounded) {
  StalledListener listener;
  Reactor reactor(std::chrono::milliseconds(5000));
  reactor.submit(listener.port, 1);
  BOOST_REQUIRE(!reactor.recovery(std::chrono::milliseconds(200)));
  const auto stopping = timed([&] { reactor.io->request_stop(); });
  BOOST_CHECK_LT(stopping.count(), 1000);
  const auto sealing = timed([&] { reactor.io->seal(); });
  BOOST_CHECK_LT(sealing.count(), 1500);
  BOOST_CHECK(!reactor.recovery(std::chrono::milliseconds(50)));
}

// Finding 2: shutdown while an ALRC frame is half received. The partial bytes are
// never published as a frame or as a failure after the stop, and stop and seal are
// bounded.
BOOST_AUTO_TEST_CASE(shutdown_during_partial_alrc_frame_is_bounded) {
  auto partial = alrc_frame(64);
  partial.resize(30);
  ScriptedPeer peer({std::chrono::milliseconds(0)}, {partial});
  Reactor reactor(std::chrono::milliseconds(5000));
  reactor.submit(peer.port, 1);
  for (const auto expected : {kTransportConnected, kTransportSendComplete}) {
    const auto next = reactor.recovery(std::chrono::milliseconds(2000));
    BOOST_REQUIRE(next);
    BOOST_CHECK_EQUAL(next->transport_event, expected);
  }
  // Let the partial bytes arrive and be buffered.
  std::this_thread::sleep_for(std::chrono::milliseconds(150));
  const auto stopping = timed([&] { reactor.io->request_stop(); });
  BOOST_CHECK_LT(stopping.count(), 1000);
  // §3.3: shutdown closes ALRC only after recording its exact partial frame. The
  // reactor publishes it once, before acknowledging the stop, as CLOSED with reason
  // LOCAL_SHUTDOWN, carrying the exact 30 buffered bytes and their RX range. Nothing
  // else follows it.
  RecoveryFrameDescriptor closed;
  BOOST_REQUIRE_MESSAGE(reactor.io->try_pop(closed), "the partial ALRC frame was lost at shutdown");
  BOOST_CHECK_EQUAL(closed.transport_event, kTransportClosed);
  BOOST_CHECK_EQUAL(closed.transport_reason, kTransportReasonShutdown);
  BOOST_CHECK_EQUAL(closed.has_span, 1);
  BOOST_CHECK_EQUAL(closed.stream_begin, 0u);
  BOOST_CHECK_EQUAL(closed.stream_end, 30u);
  BOOST_REQUIRE_EQUAL(closed.length, 30u);
  std::vector<std::uint8_t> retained;
  BOOST_REQUIRE(reactor.io->read(closed.payload, retained));
  BOOST_CHECK(retained == partial);
  BOOST_REQUIRE(reactor.io->release(closed.payload));
  BOOST_CHECK(!reactor.recovery(std::chrono::milliseconds(50)));
  // The published handle was released by this core, so the seal still drains cleanly.
  SealResult sealed;
  const auto sealing = timed([&] { sealed = reactor.io->seal(); });
  BOOST_CHECK_LT(sealing.count(), 1500);
  BOOST_CHECK(sealed.application_drained);
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, 0u);
}

// A new attempt that supersedes one whose read is still pending. The old connection's
// aborted read completes later, so each connection must own its request and read
// buffers; the new attempt's reply arrives intact on a newer incarnation. Under the
// sanitizer presets this also checks that no handler touches freed or shared storage.
BOOST_AUTO_TEST_CASE(superseding_attempt_owns_its_buffers) {
  ScriptedPeer peer({std::chrono::milliseconds(0), std::chrono::milliseconds(0)},
                    {{}, alrc_frame(96)});
  Reactor reactor(std::chrono::milliseconds(5000));
  reactor.submit(peer.port, 1);
  std::uint64_t first_incarnation = 0;
  for (const auto expected : {kTransportConnected, kTransportSendComplete}) {
    const auto next = reactor.recovery(std::chrono::milliseconds(2000));
    BOOST_REQUIRE(next);
    BOOST_CHECK_EQUAL(next->transport_event, expected);
    first_incarnation = next->incarnation;
  }
  // The first peer stays silent, so attempt 1's read is pending when attempt 2 starts.
  reactor.submit(peer.port, 2);
  std::optional<RecoveryFrameDescriptor> frame;
  for (int index = 0; index < 6 && !frame; ++index) {
    auto next = reactor.recovery(std::chrono::milliseconds(2000));
    BOOST_REQUIRE(next);
    if (next->transport_event == 0)
      frame = next;
  }
  BOOST_REQUIRE(frame);
  BOOST_CHECK_EQUAL(frame->length, 96u);
  BOOST_CHECK_GT(frame->incarnation, first_incarnation);
  reactor.io->request_stop();
  reactor.io->seal();
}

// Ingress-fault attribution: the latch keeps a STREAM scope with the losing socket's
// own epoch, and widens to ALL_SELECTED as soon as one (channel, epoch) pair can no
// longer name everything lost. The core previously assumed epoch 1, which made its
// reducer ignore a real loss on any channel at another epoch.
BOOST_AUTO_TEST_CASE(ingress_loss_carries_the_socket_epoch) {
  const auto epoch = [](std::uint64_t value) { return ChannelEpoch::make(value).value(); };
  // Repeated losses on one stream in one epoch keep a single STREAM scope at epoch 7.
  IngressLatch latch;
  merge_ingress_loss(latch, ChannelId(kChannel), epoch(7), "ingress pool full", 40, 3, 11);
  merge_ingress_loss(latch, ChannelId(kChannel), epoch(7), "ingress pool full", 41, 4, 12);
  BOOST_CHECK(!latch.all_selected);
  BOOST_REQUIRE(latch.channel && latch.epoch);
  BOOST_CHECK_EQUAL(latch.channel->value(), kChannel);
  BOOST_CHECK_EQUAL(latch.epoch->value(), 7u);
  BOOST_CHECK_EQUAL(latch.lost_observations, 2u);
  BOOST_CHECK_EQUAL(*latch.highest_header_observed, 41u);
  BOOST_CHECK_EQUAL(latch.receive_ordinal, 4u);
  BOOST_CHECK_EQUAL(latch.observed_at_ns, 12);

  // The same channel in another epoch is a different domain: the scope widens.
  IngressLatch epochs;
  merge_ingress_loss(epochs, ChannelId(kChannel), epoch(1), "lane full", {}, 1, 1);
  merge_ingress_loss(epochs, ChannelId(kChannel), epoch(2), "lane full", {}, 2, 2);
  BOOST_CHECK(epochs.all_selected);

  // Another channel widens the scope, as before.
  IngressLatch channels;
  merge_ingress_loss(channels, ChannelId(kChannel), epoch(1), "lane full", {}, 1, 1);
  merge_ingress_loss(channels, ChannelId(kChannel + 100), epoch(1), "lane full", {}, 2, 2);
  BOOST_CHECK(channels.all_selected);

  // An unknown stream, or a stream without its epoch, cannot name one owner group.
  IngressLatch unknown;
  merge_ingress_loss(unknown, std::nullopt, std::nullopt, "lane full", {}, 1, 1);
  BOOST_CHECK(unknown.all_selected);
  BOOST_CHECK(!unknown.epoch);
  IngressLatch unepoched;
  merge_ingress_loss(unepoched, ChannelId(kChannel), std::nullopt, "lane full", {}, 1, 1);
  BOOST_CHECK(unepoched.all_selected);
}
