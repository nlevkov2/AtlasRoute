// Pool-lock contention between the receiver reactor and the core owner (task T10h).
//
// Purpose and responsibilities
//   Prove that a valid, owned pool handle cannot become unreadable merely because the
//   other thread holds the pool's mutex at that instant, and that a genuinely invalid
//   handle is still refused:
//     1. Deterministic pool tests: a producer paused in the middle of filling a large
//        slot does not hold the pool lock, so the core reads, transfers and releases
//        other slots on the first attempt; a core paused in the middle of reading does
//        not block the producer either. The slot being filled or read is pinned, so no
//        operation can observe or recycle it half written.
//     2. Deterministic retry-policy tests: an access that reports contention is retried
//        until it succeeds, a refusal is returned after exactly one attempt, and endless
//        contention ends after both the attempt and the time bounds.
//     3. Invalid handles (wrong pool, slot, owner, generation or size, or a released
//        generation) are refused by the pool and by `NativeReceiverIo::read` promptly;
//        an unreadable handle is reported (latched loss or fault), and an unreadable
//        transport outcome survives without its span (`strip_unreadable_payload`).
//     4. End-to-end reactor runs with real loopback sockets: a recovery peer streams
//        several 60 KB ALRC frames per connection (the shape of a two-chunk snapshot
//        reply) while the fake core pops and reads continuously, and a burst of UDP
//        datagrams is read while the reactor keeps acquiring slots. Every descriptor the
//        core pops must read back its exact bytes, and every loss must be accounted for
//        and reported; zero loss is expected and warned about rather than required.
//     5. Bounded fault evidence (T10l): more faults than kRetainedIoFaults keep exact
//        total and per-error counts with the first rows verbatim. Deferred core releases
//        (T10o): a release that outlasts the contention bounds (injected through
//        Settings::test_contended_releases) is retried by the next try_pop or by the
//        seal after the reactor is joined, so the seal is clean; one that never
//        completes is SLOT_LEAKED; a refused or repeated release is RELEASE_REFUSED and
//        never releases a slot twice.
//
// Role in the architecture
//   Regression coverage for the T6d `gap-post-running` flake, where the first ALRC
//   attempt failed CHUNK_CONFLICT because chunk 0 was dropped as unreadable: the core's
//   single try_lock read lost the race against the reactor copying chunk 1 into its slot
//   while holding the same mutex.
//
// Ownership and assumptions
//   * Section 4 is a stress run. Its assertions never depend on timing: every frame is
//     accounted for (the frames per connection stay below the pool's slot count, so
//     genuine exhaustion is impossible), every delivered byte is exact, and every loss
//     or unreturned handle is reported. Whether contention is actually hit in a given
//     run depends on scheduling. Sections 1 to 3 are the deterministic, strict proof.
//   * Loopback only. The recovery peer binds port 0 and keeps its socket. The reactor
//     binds exact registered ports, so those come from the kernel just before use and
//     the start is retried on fresh ports if one was taken meanwhile.
#define BOOST_TEST_MODULE AtlasMarketDataPoolContention
#include <boost/test/included/unit_test.hpp>

#include <atlas/market_data/io.hpp>
#include <atlas/queues/pool.hpp>
#include <atomic>
#include <boost/asio.hpp>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
using boost::asio::ip::tcp;
using boost::asio::ip::udp;
using Clock = std::chrono::steady_clock;

namespace {

constexpr std::uint32_t kChannel = 101;
// The exact chunk size of the failing T6d reply: chunk 0 covered bytes [0, 60144).
constexpr std::uint32_t kChunkBytes = 60144;
// Frames per recovery connection. Below the reactor's eight recovery slots, so a frame
// can only be lost to contention, never to genuine pool exhaustion.
constexpr std::size_t kFramesPerReply = 6;
constexpr std::size_t kReplies = 12;
// Most core-side unreadable descriptors a stress run may report. With metadata-only pool
// critical sections and the bounded contention retry, one needs the reactor descheduled
// for over 10 ms while holding the pool lock; a regressed single-attempt read instead
// loses tens of datagrams per burst. A small allowance keeps loaded CI hosts green.
constexpr std::size_t kCoreUnreadableBound = 2;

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

// Create a reactor over one delivery flow (A and B on fresh UDP ports); not started.
// `contended_releases` injects that many contended core release operations
// (Settings::test_contended_releases).
std::unique_ptr<NativeReceiverIo> make_reactor(std::uint16_t path_a, std::uint16_t path_b,
                                               std::uint32_t contended_releases = 0) {
  NativeReceiverIo::Settings settings;
  settings.recovery_transport_deadline_ns = 20'000'000'000;
  settings.drain_timeout_ns = 2'000'000'000;
  settings.test_contended_releases = contended_releases;
  DeliveryFlow flow;
  flow.channel = ChannelId(kChannel);
  flow.epoch = ChannelEpoch::make(1).value();
  flow.incremental = ChannelId(kChannel);
  flow.path_a = loopback(path_a);
  flow.path_b = loopback(path_b);
  auto created = NativeReceiverIo::create(settings, {flow}, {}, 7);
  BOOST_REQUIRE(bool(created));
  return std::move(created.value());
}

// Create and start a reactor on fresh UDP ports, retrying with new ports if another
// process took one between `free_port` and the reactor's bind. The reactor binds the
// exact registered ports and does not expose a kernel-assigned one, so a port-0 bind
// cannot be used here; a bounded retry closes the race instead. `path_a` receives the
// A-path port actually bound.
std::unique_ptr<NativeReceiverIo> started_reactor(std::uint16_t &path_a,
                                                  std::uint32_t contended_releases = 0) {
  for (int attempt = 0; attempt < 5; ++attempt) {
    path_a = free_port<udp>();
    auto io = make_reactor(path_a, free_port<udp>(), contended_releases);
    if (io->start())
      return io;
  }
  BOOST_FAIL("could not bind the reactor's UDP ports in five attempts");
  return nullptr;
}

// Pop `count` datagrams from a started reactor listening on `path_a`, sending one
// distinct 1400-byte datagram at a time and resending if loopback dropped it (bounded).
// The popped descriptors' handles are the caller's to release.
std::vector<IngressDescriptor> pop_datagrams(NativeReceiverIo &io, std::uint16_t path_a,
                                             std::size_t count) {
  boost::asio::io_context context;
  udp::socket sender(context, udp::v4());
  const udp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), path_a);
  std::vector<IngressDescriptor> popped;
  std::uint8_t fill = 1;
  const auto until = Clock::now() + std::chrono::seconds(10);
  while (popped.size() < count && Clock::now() < until) {
    const std::vector<std::uint8_t> bytes(1400, fill++);
    sender.send_to(boost::asio::buffer(bytes), target);
    const auto wait = Clock::now() + std::chrono::milliseconds(200);
    IngressDescriptor descriptor;
    while (Clock::now() < wait && popped.size() < count) {
      if (io.try_pop(descriptor))
        popped.push_back(descriptor);
      else
        std::this_thread::yield();
    }
  }
  BOOST_REQUIRE_EQUAL(popped.size(), count);
  return popped;
}

// After `request_stop`, pop every descriptor still queued (resent duplicates) without
// releasing it, so a test controls the order of every release.
std::vector<IngressDescriptor> pop_remaining(NativeReceiverIo &io) {
  std::vector<IngressDescriptor> remaining;
  IngressDescriptor descriptor;
  while (io.try_pop(descriptor))
    remaining.push_back(descriptor);
  return remaining;
}

// Count reactor-recorded drops of complete ALRC frames among the faults recorded since
// index `from`: pool, transfer or lane failures of a frame. Transport-byte losses
// ("... for transport bytes") are not frames and are excluded.
//
// Telling a frame drop from a transport-byte loss needs each row's detail, and the
// reactor keeps only the first kRetainedIoFaults rows (the exact per-error counts lump
// both under INGRESS_FULL). So this requires every fault to be retained and fails the
// test outright otherwise, rather than undercounting from a truncated list.
std::size_t recovery_frame_drops(const NativeReceiverIo &io, std::size_t from) {
  const auto summary = io.fault_summary();
  BOOST_REQUIRE_MESSAGE(summary.first.size() == summary.total,
                        "only " << summary.first.size() << " of " << summary.total
                                << " fault rows are retained; frame drops cannot be classified");
  const auto &faults = summary.first;
  std::size_t drops = 0;
  for (std::size_t index = from; index < faults.size(); ++index) {
    const auto &detail = faults[index].detail;
    if (faults[index].error == IoError::ingress_full && detail.rfind("recovery ", 0) == 0 &&
        detail.find("for transport bytes") == std::string::npos)
      ++drops;
  }
  return drops;
}

// One complete ALRC carrier frame of `total` bytes whose body is `fill`.
std::vector<std::uint8_t> alrc_frame(std::uint32_t total, std::uint8_t fill) {
  std::vector<std::uint8_t> frame(total, fill);
  for (unsigned i = 0; i < 4; ++i)
    frame[4 + i] = static_cast<std::uint8_t>(total >> (8 * i));
  return frame;
}

// A recovery peer that, for each accepted connection, reads the 56-byte request, writes
// every frame of the reply back to back and holds the connection open.
struct StreamingPeer {
  boost::asio::io_context io;
  tcp::acceptor acceptor{io, {boost::asio::ip::make_address("127.0.0.1"), 0}};
  std::vector<std::uint8_t> reply;
  std::vector<std::unique_ptr<tcp::socket>> held;
  std::atomic<bool> done{false};
  std::thread worker;
  std::uint16_t port = acceptor.local_endpoint().port();

  // Start accepting; every connection receives the same concatenated reply.
  explicit StreamingPeer(std::vector<std::uint8_t> bytes) : reply(std::move(bytes)) {
    acceptor.non_blocking(true);
    worker = std::thread([this] { serve(); });
  }
  // Stop serving and close every held connection.
  ~StreamingPeer() {
    done = true;
    worker.join();
  }

  // Accept, read the request, write the whole reply, hold; until destroyed.
  void serve() {
    while (!done) {
      auto socket = std::make_unique<tcp::socket>(io);
      boost::system::error_code error;
      acceptor.accept(*socket, error);
      if (error) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      std::vector<std::uint8_t> request(56);
      boost::asio::read(*socket, boost::asio::buffer(request), error);
      if (!error)
        boost::asio::write(*socket, boost::asio::buffer(reply), error);
      held.push_back(std::move(socket));
    }
  }
};

// The receiver's recovery pool shape: eight 64 KiB slots.
using RecoveryPool = queues::OwnedPool<8, 65536>;
constexpr std::uint64_t kProducer = 1, kCore = 2;

// A one-shot gate one thread waits on until another opens it.
struct Gate {
  std::mutex mutex;
  std::condition_variable changed;
  bool open = false;
  // Open the gate and wake every waiter.
  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      open = true;
    }
    changed.notify_all();
  }
  // Block until the gate is open.
  void wait() {
    std::unique_lock<std::mutex> lock(mutex);
    changed.wait(lock, [this] { return open; });
  }
};

// Acquire a slot of `size` bytes filled with `fill` and hand it to the core.
contracts::PoolHandle core_slot(RecoveryPool &pool, std::size_t size, std::uint8_t fill) {
  const std::vector<std::uint8_t> bytes(size, fill);
  auto acquired = pool.try_acquire(kProducer, bytes);
  BOOST_REQUIRE(acquired.access == queues::PoolAccess::ok);
  auto transferred = pool.try_transfer(acquired.handle, kCore);
  BOOST_REQUIRE(transferred.access == queues::PoolAccess::ok);
  return transferred.handle;
}

} // namespace

// Section 1: the producer is paused in the middle of copying a 60 KB frame into its
// slot. The pool lock is not held during that copy, so the core reads, releases and
// the producer side acquires other slots on the very first attempt. The slot being
// filled is pinned: even a handle forged to match it is reported contended, so its
// half-written bytes can never be observed or transferred.
BOOST_AUTO_TEST_CASE(producer_filling_a_slot_does_not_hold_the_pool_lock) {
  RecoveryPool pool(2);
  const auto owned = core_slot(pool, kChunkBytes, 0x11);
  Gate filling, finish;
  queues::PoolGrant grant;
  std::thread producer([&] {
    // The pool requires a noexcept fill; the gate's own waits cannot throw in practice.
    grant =
        pool.try_acquire_with(kProducer, kChunkBytes, [&](std::span<std::uint8_t> slot) noexcept {
          std::fill(slot.begin(), slot.begin() + slot.size() / 2, std::uint8_t{0x22});
          filling.release();
          finish.wait();
          std::fill(slot.begin() + slot.size() / 2, slot.end(), std::uint8_t{0x22});
        });
  });
  filling.wait();
  // Single attempts, no retry: none of these may meet contention.
  std::vector<std::uint8_t> out(kChunkBytes);
  BOOST_CHECK(pool.try_read(owned, out) == queues::PoolAccess::ok);
  BOOST_CHECK(out == std::vector<std::uint8_t>(kChunkBytes, 0x11));
  const auto other = core_slot(pool, 128, 0x33);
  BOOST_CHECK(pool.try_release(other) == queues::PoolAccess::ok);
  // The filling slot is the next free one after `owned` (slot 1, generation 1).
  const contracts::PoolHandle forged{2, 1, 1, kProducer, kChunkBytes};
  BOOST_CHECK(pool.try_read(forged, out) == queues::PoolAccess::contended);
  BOOST_CHECK(pool.try_transfer(forged, kCore).access == queues::PoolAccess::contended);
  BOOST_CHECK(pool.try_release(forged) == queues::PoolAccess::contended);
  finish.release();
  producer.join();
  BOOST_REQUIRE(grant.access == queues::PoolAccess::ok);
  BOOST_CHECK(grant.handle == forged);
  auto delivered = pool.try_transfer(grant.handle, kCore);
  BOOST_REQUIRE(delivered.access == queues::PoolAccess::ok);
  BOOST_REQUIRE(pool.try_read(delivered.handle, out) == queues::PoolAccess::ok);
  BOOST_CHECK(out == std::vector<std::uint8_t>(kChunkBytes, 0x22));
  BOOST_CHECK(pool.try_release(delivered.handle) == queues::PoolAccess::ok);
  BOOST_CHECK(pool.try_release(owned) == queues::PoolAccess::ok);
}

// Section 1: the core is paused in the middle of reading a 60 KB slot. The producer
// acquires, transfers and releases other slots on the first attempt meanwhile, and the
// slot being read is pinned: it is not chosen by an acquire and cannot be released or
// recycled until the read completes.
BOOST_AUTO_TEST_CASE(reader_copying_a_slot_does_not_hold_the_pool_lock) {
  RecoveryPool pool(2);
  const auto owned = core_slot(pool, kChunkBytes, 0x44);
  Gate reading, finish;
  std::vector<std::uint8_t> out(kChunkBytes);
  queues::PoolAccess read = queues::PoolAccess::refused;
  std::thread core([&] {
    read = pool.try_read_with(owned, [&](std::span<const std::uint8_t> bytes) noexcept {
      std::copy(bytes.begin(), bytes.begin() + bytes.size() / 2, out.begin());
      reading.release();
      finish.wait();
      std::copy(bytes.begin() + bytes.size() / 2, bytes.end(), out.begin() + bytes.size() / 2);
    });
  });
  reading.wait();
  for (std::uint8_t round = 0; round < 4; ++round) {
    const std::vector<std::uint8_t> frame(kChunkBytes, round);
    auto acquired = pool.try_acquire(kProducer, frame);
    BOOST_REQUIRE(acquired.access == queues::PoolAccess::ok);
    BOOST_CHECK_NE(acquired.handle.slot, owned.slot);
    auto transferred = pool.try_transfer(acquired.handle, kCore);
    BOOST_REQUIRE(transferred.access == queues::PoolAccess::ok);
    BOOST_CHECK(pool.try_release(transferred.handle) == queues::PoolAccess::ok);
  }
  BOOST_CHECK(pool.try_release(owned) == queues::PoolAccess::contended);
  finish.release();
  core.join();
  BOOST_CHECK(read == queues::PoolAccess::ok);
  BOOST_CHECK(out == std::vector<std::uint8_t>(kChunkBytes, 0x44));
  BOOST_CHECK(pool.try_release(owned) == queues::PoolAccess::ok);
}

// Section 3: every way a handle can be wrong is a refusal, never contention, so the
// retry policy returns it on the first attempt; the single-attempt forms agree.
BOOST_AUTO_TEST_CASE(invalid_handles_are_refused_not_contended) {
  RecoveryPool pool(2);
  const std::vector<std::uint8_t> bytes(100, 0x55);
  auto acquired = pool.try_acquire(kProducer, bytes);
  BOOST_REQUIRE(acquired.access == queues::PoolAccess::ok);
  const auto stale = acquired.handle;
  auto transferred = pool.try_transfer(stale, kCore);
  BOOST_REQUIRE(transferred.access == queues::PoolAccess::ok);
  const auto valid = transferred.handle;
  std::vector<std::uint8_t> out(100);
  auto wrong = [&](auto edit) {
    auto handle = valid;
    edit(handle);
    return handle;
  };
  const std::vector<contracts::PoolHandle> invalid{
      wrong([](auto &h) { h.pool = 3; }),          // another pool's identity
      wrong([](auto &h) { h.slot = 8; }),          // beyond the slot count
      wrong([](auto &h) { h.slot = 5; }),          // a free slot
      wrong([](auto &h) { h.owner = 0; }),         // no owner
      wrong([](auto &h) { h.owner = kProducer; }), // not the current owner
      wrong([](auto &h) { ++h.generation; }),      // a future generation
      wrong([](auto &h) { h.bytes = 99; }),        // a different size
      stale};                                      // the producer's pre-transfer handle
  for (const auto &handle : invalid) {
    BOOST_CHECK(pool.try_read(handle, out) == queues::PoolAccess::refused);
    BOOST_CHECK(pool.try_release(handle) == queues::PoolAccess::refused);
    BOOST_CHECK(!pool.read(handle, out));
    unsigned calls = 0;
    BOOST_CHECK(queues::retry_contended(
                    [&] {
                      ++calls;
                      return pool.try_read(handle, out);
                    },
                    std::chrono::seconds(5), 8) == queues::PoolAccess::refused);
    BOOST_CHECK_EQUAL(calls, 1U);
  }
  std::vector<std::uint8_t> small(99);
  BOOST_CHECK(pool.try_read(valid, small) == queues::PoolAccess::refused);
  BOOST_CHECK(pool.try_transfer(valid, 0).access == queues::PoolAccess::refused);
  BOOST_CHECK(pool.try_transfer(valid, kCore).access == queues::PoolAccess::refused);
  BOOST_REQUIRE(pool.try_read(valid, out) == queues::PoolAccess::ok);
  BOOST_REQUIRE(pool.try_release(valid) == queues::PoolAccess::ok);
  // A released generation is retired: the old handle is refused, not aliased.
  BOOST_CHECK(pool.try_read(valid, out) == queues::PoolAccess::refused);
  BOOST_CHECK(pool.try_release(valid) == queues::PoolAccess::refused);
  BOOST_CHECK(pool.try_acquire(0, bytes).access == queues::PoolAccess::refused);
  BOOST_CHECK(pool.try_acquire(kProducer, std::vector<std::uint8_t>(65537)).access ==
              queues::PoolAccess::refused);
}

// Section 3: a full pool is exhaustion, distinct from contention and from refusal.
BOOST_AUTO_TEST_CASE(full_pool_is_exhausted_not_contended) {
  queues::OwnedPool<2, 16> pool(4);
  const std::vector<std::uint8_t> bytes(8, 1);
  BOOST_REQUIRE(pool.try_acquire(kProducer, bytes).access == queues::PoolAccess::ok);
  BOOST_REQUIRE(pool.try_acquire(kProducer, bytes).access == queues::PoolAccess::ok);
  unsigned calls = 0;
  BOOST_CHECK(queues::retry_contended(
                  [&] {
                    ++calls;
                    return pool.try_acquire(kProducer, bytes).access;
                  },
                  std::chrono::seconds(5), 8) == queues::PoolAccess::exhausted);
  BOOST_CHECK_EQUAL(calls, 1U);
}

// Section 2: contention is retried until the operation succeeds, even past the minimum
// attempt count while the time budget lasts.
BOOST_AUTO_TEST_CASE(retry_rides_through_contention) {
  unsigned calls = 0;
  const auto result = queues::retry_contended(
      [&] { return ++calls < 50 ? queues::PoolAccess::contended : queues::PoolAccess::ok; },
      std::chrono::seconds(30), 8);
  BOOST_CHECK(result == queues::PoolAccess::ok);
  BOOST_CHECK_EQUAL(calls, 50U);
}

// Section 2: endless contention ends only after both bounds: at least the minimum
// number of attempts and at least the time budget.
BOOST_AUTO_TEST_CASE(endless_contention_ends_after_both_bounds) {
  unsigned calls = 0;
  const auto budget = std::chrono::milliseconds(20);
  const auto start = Clock::now();
  const auto result = queues::retry_contended(
      [&] {
        ++calls;
        return queues::PoolAccess::contended;
      },
      budget, 8);
  BOOST_CHECK(result == queues::PoolAccess::contended);
  BOOST_CHECK_GE(calls, 8U);
  BOOST_CHECK(Clock::now() - start >= budget);
  // A zero budget still makes the minimum number of attempts.
  calls = 0;
  queues::retry_contended(
      [&] {
        ++calls;
        return queues::PoolAccess::contended;
      },
      std::chrono::nanoseconds(0), 8);
  BOOST_CHECK_EQUAL(calls, 8U);
}

// Section 3: the reactor's public read and release refuse forged handles (a free slot,
// an unknown pool, the wrong owner) promptly rather than spending the contention budget
// on each, and refuse them every time.
BOOST_AUTO_TEST_CASE(reactor_read_refuses_invalid_handles_promptly) {
  auto io = make_reactor(free_port<udp>(), free_port<udp>());
  const std::vector<contracts::PoolHandle> forged{
      {1, 0, 1, 2, 24},   // ingress pool, free slot
      {2, 0, 1, 2, 4096}, // recovery pool, free slot
      {3, 0, 1, 1, 56},   // control pool: never readable through this interface
      {9, 0, 1, 2, 24},   // unknown pool
      {1, 0, 1, 0, 24}};  // no owner
  std::vector<std::uint8_t> out;
  const auto start = Clock::now();
  for (int round = 0; round < 50; ++round)
    for (const auto &handle : forged) {
      BOOST_CHECK(!io->read(handle, out));
      BOOST_CHECK(!io->release(handle));
    }
  // 500 refusals; spending even the 10 ms budget on each would take five seconds.
  BOOST_CHECK(Clock::now() - start < std::chrono::seconds(2));
  // T10o: every refused release is recorded (nothing deferred: refusal is not contention)
  // and none touches the outstanding-handle accounting, so the seal stays clean.
  const auto faults = io->fault_summary(0);
  BOOST_CHECK_EQUAL(faults.count(IoError::release_refused), 250U);
  BOOST_CHECK_EQUAL(faults.total, 250U);
  BOOST_CHECK_EQUAL(io->release_stats().deferred, 0U);
  io->request_stop();
  const auto sealed = io->seal();
  BOOST_CHECK(sealed.application_drained);
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, 0U);
  BOOST_CHECK_EQUAL(std::string(io_error_name(IoError::release_refused)), "RELEASE_REFUSED");
}

// Section 3: an unreadable handle is reported, never dropped silently. A market
// observation is latched as an ingress loss on its own stream, epoch and ordinal (the
// core applies it as an IngressFault); a recovery descriptor is recorded as a fault.
// Both count as dropped, so the seal reports INGRESS_LOSS instead of a clean capture.
BOOST_AUTO_TEST_CASE(unreadable_handles_are_reported_not_dropped) {
  auto io = make_reactor(free_port<udp>(), free_port<udp>());
  IngressDescriptor datagram;
  datagram.channel = kChannel;
  datagram.channel_epoch = 3;
  datagram.receive_ordinal = 42;
  io->report_unreadable(datagram);
  const auto latch = io->latch();
  BOOST_CHECK_EQUAL(latch.generation, 1U);
  BOOST_CHECK(!latch.all_selected);
  BOOST_REQUIRE(latch.channel);
  BOOST_CHECK_EQUAL(latch.channel->value(), kChannel);
  BOOST_REQUIRE(latch.epoch);
  BOOST_CHECK_EQUAL(latch.epoch->value(), 3U);
  BOOST_CHECK_EQUAL(latch.receive_ordinal, 42U);
  BOOST_CHECK_EQUAL(latch.reason, "INGRESS_HANDLE_UNREADABLE");
  RecoveryFrameDescriptor frame;
  frame.channel = kChannel;
  frame.stream_begin = 0;
  frame.stream_end = kChunkBytes;
  frame.incarnation = 1;
  io->report_unreadable(frame);
  // The recovery report does not advance the market ingress latch.
  BOOST_CHECK_EQUAL(io->latch().generation, 1U);
  const auto faults = io->fault_summary();
  BOOST_CHECK_EQUAL(faults.count(IoError::handle_unreadable), 2U);
  BOOST_CHECK_EQUAL(faults.total, 2U);
  BOOST_CHECK_EQUAL(std::string(io_error_name(IoError::handle_unreadable)), "HANDLE_UNREADABLE");
  io->request_stop();
  const auto sealed = io->seal();
  BOOST_CHECK(!sealed.success);
  BOOST_CHECK_EQUAL(sealed.dropped_observations, 2U);
  BOOST_CHECK_EQUAL(sealed.reason, "INGRESS_LOSS");
}

// T10l: the fault list is bounded, the accounting is not. 100 unreadable datagrams (each
// a latched loss with its own generation) and 30 unreadable recovery descriptors exceed
// kRetainedIoFaults: the total and the per-error count stay exact (130), exactly the
// first 64 rows are kept verbatim and in order (generations 1..64, the market reports
// first), a smaller limit copies only that many rows (still the first ones, with the
// same exact counts), and the latch and seal accounting are untouched by the cap.
BOOST_AUTO_TEST_CASE(fault_list_is_capped_but_counts_stay_exact) {
  auto io = make_reactor(free_port<udp>(), free_port<udp>());
  constexpr std::uint64_t kMarket = 100, kRecovery = 30;
  for (std::uint64_t ordinal = 1; ordinal <= kMarket; ++ordinal) {
    IngressDescriptor datagram;
    datagram.channel = kChannel;
    datagram.channel_epoch = 1;
    datagram.receive_ordinal = ordinal;
    io->report_unreadable(datagram);
  }
  for (std::uint64_t incarnation = 1; incarnation <= kRecovery; ++incarnation) {
    RecoveryFrameDescriptor frame;
    frame.channel = kChannel;
    frame.stream_begin = 0;
    frame.stream_end = kChunkBytes;
    frame.incarnation = incarnation;
    io->report_unreadable(frame);
  }
  static_assert(kMarket > kRetainedIoFaults, "the market reports alone must overflow the cap");
  const auto full = io->fault_summary();
  BOOST_CHECK_EQUAL(full.total, kMarket + kRecovery);
  BOOST_CHECK_EQUAL(full.count(IoError::handle_unreadable), kMarket + kRecovery);
  std::uint64_t summed = 0;
  for (const auto count : full.counts)
    summed += count;
  BOOST_CHECK_EQUAL(summed, full.total);
  BOOST_REQUIRE_EQUAL(full.first.size(), kRetainedIoFaults);
  for (std::size_t index = 0; index < full.first.size(); ++index) {
    const auto &fault = full.first[index];
    BOOST_CHECK(fault.error == IoError::handle_unreadable);
    BOOST_CHECK_EQUAL(fault.detail, "INGRESS_HANDLE_UNREADABLE");
    BOOST_REQUIRE(fault.channel);
    BOOST_CHECK_EQUAL(fault.channel->value(), kChannel);
    BOOST_CHECK_EQUAL(fault.loss_generation, index + 1);
  }
  // A limit beyond the retention bound still returns at most the retained rows.
  BOOST_CHECK_EQUAL(io->fault_summary(1000).first.size(), kRetainedIoFaults);
  const auto bounded = io->fault_summary(16);
  BOOST_REQUIRE_EQUAL(bounded.first.size(), 16U);
  BOOST_CHECK_EQUAL(bounded.total, full.total);
  BOOST_CHECK(bounded.counts == full.counts);
  for (std::size_t index = 0; index < bounded.first.size(); ++index)
    BOOST_CHECK_EQUAL(bounded.first[index].loss_generation, index + 1);
  BOOST_CHECK(io->fault_summary(0).first.empty());
  // Loss generations and dropped counts are counted beside, not from, the list.
  BOOST_CHECK_EQUAL(io->latch().generation, kMarket);
  io->request_stop();
  const auto sealed = io->seal();
  BOOST_CHECK(!sealed.success);
  BOOST_CHECK_EQUAL(sealed.dropped_observations, kMarket + kRecovery);
  BOOST_CHECK_EQUAL(sealed.reason, "INGRESS_LOSS");
}

// T10l: the seal stays honest with the fault list already full. With the cap exceeded,
// a datagram the core pops but never releases still makes the seal fail DRAIN_INCOMPLETE
// with that handle outstanding, and its DRAIN_INCOMPLETE fault is counted exactly (one)
// even though its row is beyond the retained rows.
BOOST_AUTO_TEST_CASE(seal_counts_drain_incomplete_beyond_the_cap) {
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a);
  for (std::uint64_t ordinal = 1; ordinal <= kRetainedIoFaults + 6; ++ordinal) {
    IngressDescriptor datagram;
    datagram.channel = kChannel;
    datagram.channel_epoch = 1;
    datagram.receive_ordinal = ordinal;
    io->report_unreadable(datagram);
  }
  // One datagram popped and held: loopback may drop a datagram, so resend until one
  // arrives (bounded).
  boost::asio::io_context context;
  udp::socket sender(context, udp::v4());
  const udp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), path_a);
  const std::vector<std::uint8_t> bytes(1400, 0x5A);
  IngressDescriptor held;
  bool popped = false;
  const auto until = Clock::now() + std::chrono::seconds(10);
  while (!popped && Clock::now() < until) {
    sender.send_to(boost::asio::buffer(bytes), target);
    const auto wait = Clock::now() + std::chrono::milliseconds(200);
    while (!popped && Clock::now() < wait) {
      popped = io->try_pop(held);
      if (!popped)
        std::this_thread::yield();
    }
  }
  BOOST_REQUIRE(popped);
  io->request_stop();
  // Any resent duplicates still queued are drained and released; only `held` stays out.
  IngressDescriptor extra;
  while (io->try_pop(extra))
    BOOST_CHECK(io->release(extra.payload));
  const auto sealed = io->seal();
  BOOST_CHECK(!sealed.success);
  BOOST_CHECK(!sealed.application_drained);
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, 1U);
  BOOST_CHECK_EQUAL(sealed.reason, "DRAIN_INCOMPLETE");
  const auto faults = io->fault_summary();
  BOOST_CHECK_EQUAL(faults.count(IoError::drain_incomplete), 1U);
  BOOST_CHECK_EQUAL(faults.count(IoError::handle_unreadable), kRetainedIoFaults + 6);
  BOOST_CHECK_EQUAL(faults.total, kRetainedIoFaults + 7);
  BOOST_REQUIRE_EQUAL(faults.first.size(), kRetainedIoFaults);
  for (const auto &fault : faults.first)
    BOOST_CHECK(fault.error == IoError::handle_unreadable);
}

// T10o: a core release that outlasts the contention bounds is deferred, not dropped, and
// the reactor itself completes it after it is joined. Nothing else retries it here (no
// try_pop after the release), so only the seal's post-join retry can return the slot:
// the seal is clean (no DRAIN_INCOMPLETE, no SLOT_LEAKED, nothing outstanding).
BOOST_AUTO_TEST_CASE(deferred_release_completes_after_the_reactor_is_joined) {
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a, 1);
  const auto held = pop_datagrams(*io, path_a, 1);
  io->request_stop();
  const auto duplicates = pop_remaining(*io);
  // The one injected contention defers this release; it still reports success.
  BOOST_CHECK(io->release(held[0].payload));
  auto stats = io->release_stats();
  BOOST_CHECK_EQUAL(stats.deferred, 1U);
  BOOST_CHECK_EQUAL(stats.pending, 1U);
  for (const auto &descriptor : duplicates)
    BOOST_CHECK(io->release(descriptor.payload));
  const auto sealed = io->seal();
  BOOST_CHECK(sealed.success);
  BOOST_CHECK(sealed.application_drained);
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, 0U);
  BOOST_CHECK_EQUAL(sealed.reason, "CAPTURE_COMPLETENESS_UNESTABLISHED");
  stats = io->release_stats();
  BOOST_CHECK_EQUAL(stats.deferred, 1U);
  BOOST_CHECK_EQUAL(stats.pending, 0U);
  const auto faults = io->fault_summary(0);
  BOOST_CHECK_EQUAL(faults.total, 0U);
}

// T10o: the per-turn retry and the no-double-release rules. A deferred release is
// completed by the next try_pop (every core turn calls it). Releasing the same handle
// again while it is deferred, or after the deferred release completed, is refused and
// recorded (RELEASE_REFUSED) and releases nothing: with a second datagram still held,
// the seal reports exactly that one handle outstanding, so the first was counted out
// exactly once.
BOOST_AUTO_TEST_CASE(deferred_release_is_retried_each_turn_and_never_doubled) {
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a, 1);
  const auto held = pop_datagrams(*io, path_a, 2);
  io->request_stop();
  const auto duplicates = pop_remaining(*io);
  BOOST_CHECK(io->release(held[0].payload));
  BOOST_CHECK_EQUAL(io->release_stats().pending, 1U);
  // Second release while the first is deferred: refused, the queue keeps one entry.
  BOOST_CHECK(!io->release(held[0].payload));
  BOOST_CHECK_EQUAL(io->release_stats().pending, 1U);
  BOOST_CHECK_EQUAL(io->fault_summary(0).count(IoError::release_refused), 1U);
  for (const auto &descriptor : duplicates)
    BOOST_CHECK(io->release(descriptor.payload));
  // The next core turn's try_pop retries the deferred release once and it completes.
  IngressDescriptor none;
  BOOST_CHECK(!io->try_pop(none));
  BOOST_CHECK_EQUAL(io->release_stats().pending, 0U);
  // Its generation is retired now, so the pool refuses a third release.
  BOOST_CHECK(!io->release(held[0].payload));
  const auto faults = io->fault_summary();
  BOOST_CHECK_EQUAL(faults.count(IoError::release_refused), 2U);
  BOOST_CHECK_EQUAL(faults.count(IoError::slot_leaked), 0U);
  BOOST_REQUIRE_EQUAL(faults.first.size(), 2U);
  BOOST_CHECK(faults.first[0].detail.find("repeated while deferred") != std::string::npos);
  BOOST_CHECK(faults.first[1].detail.find("refused by the pool") != std::string::npos);
  // held[1] is never released: exactly one handle is outstanding at the seal.
  const auto sealed = io->seal();
  BOOST_CHECK(!sealed.success);
  BOOST_CHECK_EQUAL(sealed.reason, "DRAIN_INCOMPLETE");
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, 1U);
  BOOST_CHECK_EQUAL(io->fault_summary(0).count(IoError::slot_leaked), 0U);
}

// T10o: a deferred release that still cannot complete after the seal's post-join retry
// (here the injected contention never ends) is never hidden: each such slot is recorded
// as SLOT_LEAKED, stays outstanding, and the seal reports DRAIN_INCOMPLETE. The queue is
// empty afterwards (each slot recorded once).
BOOST_AUTO_TEST_CASE(release_still_deferred_at_the_seal_is_a_leak) {
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a, UINT32_MAX);
  const auto held = pop_datagrams(*io, path_a, 1);
  io->request_stop();
  auto all = pop_remaining(*io);
  all.push_back(held[0]);
  for (const auto &descriptor : all)
    BOOST_CHECK(io->release(descriptor.payload));
  BOOST_CHECK_EQUAL(io->release_stats().pending, all.size());
  const auto sealed = io->seal();
  BOOST_CHECK(!sealed.success);
  BOOST_CHECK(!sealed.application_drained);
  BOOST_CHECK_EQUAL(sealed.reason, "DRAIN_INCOMPLETE");
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, all.size());
  const auto faults = io->fault_summary(0);
  BOOST_CHECK_EQUAL(faults.count(IoError::slot_leaked), all.size());
  BOOST_CHECK_EQUAL(faults.count(IoError::drain_incomplete), 1U);
  const auto stats = io->release_stats();
  BOOST_CHECK_EQUAL(stats.deferred, all.size());
  BOOST_CHECK_EQUAL(stats.pending, 0U);
}

// Section 3: what survives an unreadable recovery descriptor (the decision the engine's
// MarketFeed applies after `report_unreadable`). A complete ALRC frame is dropped. Every
// transport outcome is kept and delivered without a range, exactly as the reactor
// reports an outcome whose bytes did not fit the pool, so its attempt is not left to
// fail at the deadline. Identity, connection and event fields are untouched.
BOOST_AUTO_TEST_CASE(unreadable_transport_outcomes_survive_without_a_span) {
  RecoveryFrameDescriptor frame;
  frame.transport_event = 0;
  frame.length = kChunkBytes;
  frame.has_span = 0;
  frame.payload = {2, 3, 4, 2, kChunkBytes};
  BOOST_CHECK(!strip_unreadable_payload(frame));
  for (const auto event :
       {kTransportSendComplete, kTransportSendFailed, kTransportReadFailed, kTransportClosed}) {
    RecoveryFrameDescriptor outcome;
    outcome.attempt.fill(0x0a);
    outcome.request.fill(0x0b);
    outcome.channel = kChannel;
    outcome.channel_epoch = 1;
    outcome.incarnation = 7;
    outcome.transport_event = event;
    outcome.transport_reason = kTransportReasonEof;
    outcome.has_span = 1;
    outcome.length = 56;
    outcome.stream_begin = 100;
    outcome.stream_end = 156;
    outcome.payload = {2, 1, 9, 2, 56};
    outcome.local_port = 4000;
    outcome.peer_port = 5000;
    outcome.first_byte_ns = 11;
    outcome.final_byte_ns = 12;
    auto expected = outcome;
    expected.has_span = 0;
    expected.length = 0;
    expected.stream_begin = expected.stream_end = 0;
    expected.payload = {};
    BOOST_REQUIRE(strip_unreadable_payload(outcome));
    BOOST_CHECK_EQUAL(outcome.has_span, 0);
    BOOST_CHECK_EQUAL(outcome.length, 0U);
    BOOST_CHECK(outcome.payload == contracts::PoolHandle{});
    BOOST_CHECK_EQUAL(outcome.stream_begin, 0U);
    BOOST_CHECK_EQUAL(outcome.stream_end, 0U);
    BOOST_CHECK_EQUAL(outcome.transport_event, event);
    BOOST_CHECK_EQUAL(outcome.transport_reason, kTransportReasonEof);
    BOOST_CHECK_EQUAL(outcome.incarnation, 7U);
    BOOST_CHECK(outcome.attempt == expected.attempt && outcome.request == expected.request);
    BOOST_CHECK_EQUAL(outcome.channel, kChannel);
    BOOST_CHECK_EQUAL(outcome.local_port, 4000);
    BOOST_CHECK_EQUAL(outcome.peer_port, 5000);
    BOOST_CHECK_EQUAL(outcome.final_byte_ns, 12);
  }
}

// Section 4: the T6d shape. Each connection streams six 60 KB frames back to back, so
// the reactor is copying frame N+1 into a slot exactly when the core pops and reads
// frame N. Before the fix the core's single try_lock read lost that race and dropped
// the frame silently. Strict, timing-independent assertions: every frame of every
// connection is accounted for (delivered, reported unreadable by the core, or recorded
// as a reactor drop), every delivered frame reads back its exact bytes, and every
// unreturned handle shows up as outstanding at the seal. Zero loss is expected and
// warned about, not required: under a heavily loaded host the 10 ms contention budget
// can in principle run out, and that case must be reported, which is what is asserted.
BOOST_AUTO_TEST_CASE(large_recovery_frames_read_under_concurrent_reactor_copies) {
  std::vector<std::uint8_t> reply;
  for (std::size_t index = 0; index < kFramesPerReply; ++index) {
    const auto frame = alrc_frame(kChunkBytes, static_cast<std::uint8_t>(0x10 + index));
    reply.insert(reply.end(), frame.begin(), frame.end());
  }
  StreamingPeer peer(reply);
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a);
  std::size_t delivered = 0, unreadable = 0, dropped = 0, mismatched = 0, unreleased = 0;
  // Transport-outcome descriptors whose bytes were unreadable: also reported, but not
  // counted as frames, so they are tallied separately for the fault reconciliation.
  std::size_t unreadable_transport = 0;
  std::vector<std::uint8_t> bytes;
  for (std::size_t attempt = 1; attempt <= kReplies; ++attempt) {
    // Exact total; recovery_frame_drops fails the test if any row was not retained.
    const auto faults_before = static_cast<std::size_t>(io->fault_summary(0).total);
    const std::vector<std::uint8_t> request(56, static_cast<std::uint8_t>(attempt));
    BOOST_REQUIRE(io->submit_recovery_request(ChannelId(kChannel), loopback(peer.port),
                                              contracts::AttemptId::generated(9, attempt).value(),
                                              CommandId::generated(9, attempt).value(), request));
    std::size_t frames = 0, losses = 0, idle = 0;
    const auto until = Clock::now() + std::chrono::seconds(30);
    // Busy-poll so the core is reading whenever the reactor is copying.
    while (frames + losses < kFramesPerReply && Clock::now() < until) {
      RecoveryFrameDescriptor descriptor;
      if (!io->try_pop(descriptor)) {
        // Reactor-side frame drops are recorded as faults; poll them only when idle.
        if (++idle % 256 == 0)
          losses = recovery_frame_drops(*io, faults_before);
        std::this_thread::yield();
        continue;
      }
      if (descriptor.length == 0)
        continue;
      const bool read = io->read(descriptor.payload, bytes);
      if (!read) {
        io->report_unreadable(descriptor);
        if (descriptor.transport_event != 0)
          ++unreadable_transport;
      }
      if (!io->release(descriptor.payload))
        ++unreleased;
      if (descriptor.transport_event != 0)
        continue;
      // Only frames of the current connection count; a late frame of an older one is
      // impossible here because every older reply was fully consumed or accounted for.
      BOOST_REQUIRE_EQUAL(descriptor.incarnation, attempt);
      ++frames;
      if (!read) {
        ++unreadable;
        continue;
      }
      ++delivered;
      // The frame's own stream range names its position, so a dropped predecessor
      // cannot shift the expected contents.
      const auto index = descriptor.stream_begin / kChunkBytes;
      if (bytes != alrc_frame(kChunkBytes, static_cast<std::uint8_t>(0x10 + index)))
        ++mismatched;
    }
    losses = recovery_frame_drops(*io, faults_before);
    dropped += losses;
    BOOST_REQUIRE_MESSAGE(frames + losses == kFramesPerReply,
                          "attempt " << attempt << " accounted for " << frames << " popped and "
                                     << losses << " dropped of " << kFramesPerReply << " frames");
  }
  BOOST_TEST_MESSAGE("recovery frames: delivered " << delivered << ", unreadable " << unreadable
                                                   << ", reactor drops " << dropped);
  BOOST_CHECK_EQUAL(mismatched, 0U);
  BOOST_WARN_EQUAL(unreadable + dropped, 0U);
  // Core-side unreadables need the reactor descheduled for longer than the whole retry
  // budget inside a metadata-only critical section, so more than a couple means the read
  // retry has regressed (a single-attempt read loses several percent here).
  BOOST_CHECK_LE(unreadable + unreadable_transport, kCoreUnreadableBound);
  // Every core-side unreadable descriptor (frame or transport outcome) was reported as a
  // HANDLE_UNREADABLE fault. Exact per-error counts, never the bounded row list.
  const auto faults = io->fault_summary(0);
  const auto reported = faults.count(IoError::handle_unreadable);
  const auto leaked = faults.count(IoError::slot_leaked);
  BOOST_CHECK_EQUAL(reported, unreadable + unreadable_transport);
  io->request_stop();
  RecoveryFrameDescriptor tail;
  while (io->try_pop(tail))
    if (tail.length != 0 && !io->release(tail.payload))
      ++unreleased;
  const auto sealed = io->seal();
  // An unreturned handle is never hidden: the seal reports exactly the handles the core
  // failed to release plus any slot the I/O layer itself recorded as SLOT_LEAKED.
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, unreleased + leaked);
  BOOST_WARN_EQUAL(unreleased + leaked, 0U);
}

// Section 4: UDP datagrams near the native envelope arrive in a burst while the core
// reads every popped descriptor. A datagram the kernel itself drops is simply never
// popped. Strict, timing-independent assertions: every popped datagram either reads
// back its exact bytes or is reported (`report_unreadable`, one HANDLE_UNREADABLE fault
// and one latched loss each), reactor-side drops are latched losses, and every handle
// not returned is outstanding at the seal. Zero loss is warned about, not required.
BOOST_AUTO_TEST_CASE(datagrams_read_under_concurrent_reactor_acquisition) {
  std::uint16_t path_a = 0;
  auto io = started_reactor(path_a);
  constexpr std::uint32_t kDatagrams = 4000;
  std::atomic<bool> sent{false};
  std::thread sender([&] {
    boost::asio::io_context context;
    udp::socket socket(context, udp::v4());
    const udp::endpoint target(boost::asio::ip::make_address("127.0.0.1"), path_a);
    std::vector<std::uint8_t> bytes(1400);
    for (std::uint32_t sequence = 1; sequence <= kDatagrams; ++sequence) {
      for (unsigned i = 0; i < 4; ++i)
        bytes[i] = static_cast<std::uint8_t>(sequence >> (8 * i));
      std::fill(bytes.begin() + 4, bytes.end(), static_cast<std::uint8_t>(sequence));
      socket.send_to(boost::asio::buffer(bytes), target);
      // A short pause every few datagrams keeps the kernel receive buffer from
      // overflowing on a loaded host while the reactor stays busy.
      if (sequence % 32 == 0)
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    sent = true;
  });
  std::size_t popped = 0, unreadable = 0, mismatched = 0, unreleased = 0;
  std::vector<std::uint8_t> bytes;
  auto quiet_since = Clock::now();
  while (!sent || Clock::now() - quiet_since < std::chrono::milliseconds(500)) {
    IngressDescriptor descriptor;
    if (!io->try_pop(descriptor)) {
      std::this_thread::yield();
      continue;
    }
    quiet_since = Clock::now();
    ++popped;
    if (!io->read(descriptor.payload, bytes)) {
      ++unreadable;
      io->report_unreadable(descriptor);
    } else {
      std::uint32_t sequence = 0;
      for (unsigned i = 0; i < 4; ++i)
        sequence |= static_cast<std::uint32_t>(bytes[i]) << (8 * i);
      if (bytes.size() != 1400 || bytes[4] != static_cast<std::uint8_t>(sequence))
        ++mismatched;
    }
    // Counted rather than required, so a failure still joins the sender thread.
    if (!io->release(descriptor.payload))
      ++unreleased;
  }
  sender.join();
  // Exact per-error counts, never the bounded row list: a burst can drop more than
  // kRetainedIoFaults datagrams.
  const auto faults = io->fault_summary(0);
  const auto reported = faults.count(IoError::handle_unreadable);
  const auto reactor_drops = faults.count(IoError::ingress_full);
  const auto leaked = faults.count(IoError::slot_leaked);
  BOOST_TEST_MESSAGE("popped " << popped << " of " << kDatagrams << " datagrams; unreadable "
                               << unreadable << ", reactor drops " << reactor_drops);
  BOOST_CHECK(popped > 0);
  BOOST_CHECK_EQUAL(mismatched, 0U);
  // As in the recovery test: a regressed single-attempt read loses ~1.4% of a 4000
  // datagram burst, far above this bound.
  BOOST_CHECK_LE(unreadable, kCoreUnreadableBound);
  BOOST_CHECK_EQUAL(reported, unreadable);
  // Every loss of either kind advanced the latch the core applies as an IngressFault.
  BOOST_CHECK_EQUAL(io->latch().generation, unreadable + reactor_drops);
  BOOST_WARN_EQUAL(unreadable + reactor_drops, 0U);
  io->request_stop();
  const auto sealed = io->seal();
  BOOST_CHECK_EQUAL(sealed.outstanding_handles, unreleased + leaked);
  BOOST_WARN_EQUAL(unreleased + leaked, 0U);
}
