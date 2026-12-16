// Safety-path tests for the order gateway client on real loopback sockets.
//
// Purpose
//   Exercise the failure paths that normal round trips never reach, against the real
//   reactor on the shared EngineIoHost and the independent scripted peer:
//     * RX pool ownership under (injected) try-lock contention on every acquire,
//       transfer, read and release path, plus stale/duplicate handle refusal;
//     * ingress backpressure (pool exhaustion pauses reads, nothing is lost) and the
//       ingress-stall deadline (the attempt closes, every slot is still released);
//     * genuine kernel write stalls (small SO_SNDBUF/SO_RCVBUF, a peer that stops
//       reading): the write deadline, exactly one final disposition per attempt;
//     * the fixed fence deadline producing FENCE_INCOMPLETE and no valid acknowledgement;
//     * fairness: a report flood on one session does not starve another session;
//     * shutdown with outstanding operations and core-held payload handles;
//     * safety-lane exhaustion for resume, start and reducer recovery controls.
//
// Evidence limits
//   Contention and lane-full conditions are forced with IoFaultInjection, which makes the
//   operation fail exactly as a lost try-lock / full lane does; real cross-thread
//   contention is exercised incidentally by every pump. These are scripted-peer tests,
//   not live simulator coverage.
#define BOOST_TEST_MODULE AtlasOrderGatewaySafety
#include <boost/test/included/unit_test.hpp>
// The included Boost.Test implementation comes first; the harness uses its macros.
#include "harness.hpp"
#include <atlas/contracts/dispatch.hpp>
#include <atlas/order_gateway/io.hpp>
#include <atomic>
#include <iostream>
#include <map>
#include <set>

using namespace atlas;
using namespace atlas::order_gateway;
using test::Harness;
using test::Millis;
using test::now_ns;
using test::ScriptedPeer;
using Lifecycle = wire::GatewayLifecycleCode;

namespace {

// Every report sequence 1..n delivered exactly once and in order.
bool exactly_once_in_order(const std::vector<std::uint64_t> &delivered, std::uint64_t n) {
  if (delivered.size() != n)
    return false;
  for (std::uint64_t k = 0; k < n; ++k)
    if (delivered[k] != k + 1)
      return false;
  return true;
}

// Send `n` live reports (sequences first..first+n-1) from the harness peer.
void send_reports(Harness &h, std::uint64_t n) {
  for (std::uint64_t k = 0; k < n; ++k)
    h.send(test::report(h.peer_sequence + 1, test::id(7000 + h.peer_sequence),
                        Lifecycle::accepted_value));
}

// Pump until the reactor's pool and the client's pending lists are empty.
bool wait_slots_released(Harness &h, Millis timeout = Millis(3000)) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    ClientEvent e;
    while (h.client->try_pop_event(e, now_ns()))
      h.events.push_back(e);
    const auto io = h.client->accounting();
    const auto payload = h.client->payload_accounting();
    if (io.outstanding_handles == 0 && io.deferred_releases == 0 && payload.pending_releases == 0 &&
        !payload.event_held)
      return true;
    std::this_thread::sleep_for(Millis(2));
  }
  return false;
}

// Number of final dispositions (outcome, unsent or listed fence outcome) per attempt.
std::map<contracts::AttemptId, int> final_dispositions(const Harness &h) {
  std::map<contracts::AttemptId, int> finals;
  for (const auto &e : h.events) {
    if (e.kind == ClientEventKind::unsent && e.attempt)
      ++finals[e.attempt->id];
    else if (e.kind == ClientEventKind::transport_outcome && e.attempt && (e.flags & kFlagFinal))
      ++finals[e.attempt->id];
  }
  return finals;
}

// Settings for genuine kernel write stalls: tiny client send buffer, and a heartbeat
// interval long enough that the silent (non-reading) peer is not declared dead first.
void small_send_buffer(ClientSettings &s) {
  s.test_send_buffer = 4096;
  s.deadlines.heartbeat_interval_ns = 10'000'000'000;
  s.credits.new_rate = 50'000; // reach the kernel's queue limit quickly (both sides raise)
  s.credits.new_burst = 1'000;
}

// Ready limits matching small_send_buffer's pacing (the lower of both applies).
void fast_pacing(wire::SessionReady &ready) {
  ready.limits.new_rate = 50'000;
  ready.limits.new_burst = 1'000;
}

// Keep submitting children (within the pending bound) until the connection's writes stop
// progressing: accepted attempts remain unsettled and no final outcome arrived for
// `quiet`, or the attempt already closed on its write deadline. The peer never reads, so
// the kernel buffers eventually fill. Measured in the pinned container, loopback queues
// ~557 KB before EAGAIN whatever SO_SNDBUF/SO_RCVBUF say, hence the raised pacing.
// `quiet` must exceed emulator scheduling pauses. `limit` covers sanitizer builds under
// emulation (~4k frames take >20 s there; a few seconds otherwise). Returns false if no
// stall was reached.
bool drive_until_stalled(Harness &h, std::vector<contracts::AttemptId> &accepted,
                         Millis quiet = Millis(500), Millis limit = Millis(60000)) {
  const auto deadline = std::chrono::steady_clock::now() + limit;
  auto last_final = std::chrono::steady_clock::now();
  std::size_t finals = 0;
  std::optional<Reason> close_reason;
  while (std::chrono::steady_clock::now() < deadline) {
    if (accepted.size() - finals < 200) {
      auto request = h.request();
      if (h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane)
        accepted.push_back(request.attempt);
    }
    ClientEvent e;
    while (h.client->try_pop_event(e, now_ns())) {
      h.events.push_back(e);
      // Only completed writes are progress: queued children that expire while the
      // connection is stuck keep producing unsent dispositions.
      if (e.kind == ClientEventKind::transport_outcome && (e.flags & kFlagFinal)) {
        ++finals;
        last_final = std::chrono::steady_clock::now();
      } else if (e.kind == ClientEventKind::unsent) {
        ++finals;
      } else if (e.kind == ClientEventKind::attempt_closed) {
        if (e.reason == Reason::write_timeout)
          return true; // the write deadline itself proves the stall
        close_reason = e.reason;
      }
    }
    if (finals < accepted.size() && std::chrono::steady_clock::now() - last_final >= quiet)
      return true;
    std::this_thread::sleep_for(Millis(1));
  }
  // Printed unconditionally: the default log level hides BOOST_TEST_MESSAGE.
  std::cerr << "no write stall: " << accepted.size() << " accepted, " << finals << " settled"
            << (close_reason ? std::string(", closed: ") + reason_name(*close_reason) : "") << "\n";
  return false;
}

} // namespace

// ---------------------------------------------------------------------------------------
// RX payload ownership
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(core_read_contention_holds_the_event_and_processes_it_once) {
  Harness h;
  h.establish();
  h.client->contention_injection_for_test().core_read = 5;
  send_reports(h, 3);
  BOOST_TEST_REQUIRE(h.wait_reports(3));
  h.pump(Millis(50));
  BOOST_TEST(exactly_once_in_order(h.report_sequences(), 3));
  const auto payload = h.client->payload_accounting();
  BOOST_TEST(payload.contended_reads == 5u);
  BOOST_TEST(payload.ownership_faults == 0u);
  BOOST_TEST(wait_slots_released(h));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(core_release_contention_retains_handles_until_released) {
  Harness h;
  h.establish();
  h.client->contention_injection_for_test().core_release = 6;
  send_reports(h, 4);
  // While releases keep losing, handles stay pending and their slots stay counted.
  bool saw_pending = false;
  const auto deadline = std::chrono::steady_clock::now() + Millis(3000);
  while (h.report_sequences().size() < 4 && std::chrono::steady_clock::now() < deadline) {
    ClientEvent e;
    if (h.client->try_pop_event(e, now_ns()))
      h.events.push_back(e);
    const auto payload = h.client->payload_accounting();
    if (payload.pending_releases != 0) {
      saw_pending = true;
      BOOST_TEST(h.client->accounting().outstanding_handles >= payload.pending_releases);
    }
  }
  BOOST_TEST(saw_pending);
  BOOST_TEST(wait_slots_released(h));
  BOOST_TEST(exactly_once_in_order(h.report_sequences(), 4));
  const auto payload = h.client->payload_accounting();
  BOOST_TEST(payload.contended_releases == 6u);
  BOOST_TEST(payload.ownership_faults == 0u);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(reactor_pool_contention_defers_without_loss_or_leak) {
  Harness h;
  h.establish();
  auto &inject = h.client->contention_injection_for_test();
  inject.reactor_acquire = 2;  // frame held, retried on a later turn
  inject.reactor_transfer = 3; // slot acquired, transfer lost: reactor releases (or defers)
  inject.reactor_release = 2;  // ...and that release loses too: deferred to later turns
  send_reports(h, 6);
  BOOST_TEST_REQUIRE(h.wait_reports(6));
  BOOST_TEST(wait_slots_released(h));
  BOOST_TEST(exactly_once_in_order(h.report_sequences(), 6));
  const auto io = h.client->accounting();
  BOOST_TEST(io.pool_contention >= 7u);
  BOOST_TEST(io.deferred_releases == 0u);
  BOOST_TEST(inject.reactor_acquire == 0u);
  BOOST_TEST(inject.reactor_transfer == 0u);
  BOOST_TEST(inject.reactor_release == 0u);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(stale_and_duplicate_payload_handles_are_refused) {
  // Drive the reactor handle directly: no Client, so the test holds the core role.
  auto settings = std::make_shared<ClientSettings>(test::admitted(test::binding({1})));
  ScriptedPeer peer;
  settings->sessions[0].address = "127.0.0.1";
  settings->sessions[0].port = peer.port();
  engine_io::EngineIoHost host;
  DispatchGate gate;
  auto created = OrderGatewayIo::create(settings, host, gate);
  BOOST_TEST_REQUIRE(bool(created));
  auto io = std::move(created.value());
  BOOST_TEST_REQUIRE(host.start());
  ControlDescriptor start;
  start.kind = ControlKind::start_session;
  start.klass = ControlClass::directive;
  BOOST_TEST_REQUIRE(io->push_control(start));
  BOOST_TEST_REQUIRE(peer.accept(Millis(3000)));
  BOOST_TEST_REQUIRE(peer.read_frame(Millis(3000)).has_value());
  const auto &session = settings->sessions[0];
  peer.send(test::frame(session, 1, 0, test::ready(session, settings->deadlines, 1, 0)));
  std::optional<IoEvent> with_payload;
  const auto deadline = std::chrono::steady_clock::now() + Millis(3000);
  while (!with_payload && std::chrono::steady_clock::now() < deadline) {
    IoEvent e;
    if (io->pop_event(e) && e.length != 0)
      with_payload = e;
    else
      std::this_thread::sleep_for(Millis(1));
  }
  BOOST_TEST_REQUIRE(with_payload.has_value());
  const auto handle = with_payload->payload;
  std::vector<std::uint8_t> bytes;
  BOOST_TEST((io->read_payload(handle, bytes) == PayloadAccess::ok));
  BOOST_TEST(bytes.size() == handle.bytes);
  // A forged generation and a foreign owner are not handles the core owns.
  auto forged = handle;
  forged.generation += 2;
  BOOST_TEST((io->read_payload(forged, bytes) == PayloadAccess::stale));
  BOOST_TEST((io->release_payload(forged) == PayloadAccess::stale));
  auto foreign = handle;
  foreign.owner = 1;
  BOOST_TEST((io->release_payload(foreign) == PayloadAccess::stale));
  // Exactly one successful release; the duplicate and any later read are stale.
  BOOST_TEST((io->release_payload(handle) == PayloadAccess::ok));
  BOOST_TEST((io->release_payload(handle) == PayloadAccess::stale));
  BOOST_TEST((io->read_payload(handle, bytes) == PayloadAccess::stale));
  // An injected lost lock on release leaves ownership unchanged and retry succeeds.
  BOOST_TEST(io->accounting().outstanding_handles == 0u);
  host.request_stop();
  BOOST_TEST(host.join(std::chrono::seconds(10)).retired);
}

BOOST_AUTO_TEST_CASE(contended_release_leaves_ownership_unchanged) {
  auto settings = std::make_shared<ClientSettings>(test::admitted(test::binding({1})));
  ScriptedPeer peer;
  settings->sessions[0].address = "127.0.0.1";
  settings->sessions[0].port = peer.port();
  engine_io::EngineIoHost host;
  DispatchGate gate;
  auto io = std::move(OrderGatewayIo::create(settings, host, gate).value());
  BOOST_TEST_REQUIRE(host.start());
  ControlDescriptor start;
  start.kind = ControlKind::start_session;
  start.klass = ControlClass::directive;
  BOOST_TEST_REQUIRE(io->push_control(start));
  BOOST_TEST_REQUIRE(peer.accept(Millis(3000)));
  BOOST_TEST_REQUIRE(peer.read_frame(Millis(3000)).has_value());
  const auto &session = settings->sessions[0];
  peer.send(test::frame(session, 1, 0, test::ready(session, settings->deadlines, 1, 0)));
  std::optional<IoEvent> with_payload;
  const auto deadline = std::chrono::steady_clock::now() + Millis(3000);
  while (!with_payload && std::chrono::steady_clock::now() < deadline) {
    IoEvent e;
    if (io->pop_event(e) && e.length != 0)
      with_payload = e;
    else
      std::this_thread::sleep_for(Millis(1));
  }
  BOOST_TEST_REQUIRE(with_payload.has_value());
  const auto handle = with_payload->payload;
  io->contention_injection_for_test().core_release = 2;
  BOOST_TEST((io->release_payload(handle) == PayloadAccess::contended));
  BOOST_TEST((io->release_payload(handle) == PayloadAccess::contended));
  // Still owned: readable, counted, and released exactly once by the retry.
  std::vector<std::uint8_t> bytes;
  BOOST_TEST((io->read_payload(handle, bytes) == PayloadAccess::ok));
  BOOST_TEST(io->accounting().outstanding_handles == 1u);
  BOOST_TEST((io->release_payload(handle) == PayloadAccess::ok));
  BOOST_TEST(io->accounting().outstanding_handles == 0u);
  host.request_stop();
  BOOST_TEST(host.join(std::chrono::seconds(10)).retired);
}

// ---------------------------------------------------------------------------------------
// Ingress backpressure and stalls
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(pool_backpressure_pauses_reads_without_loss) {
  Harness h;
  h.establish();
  // The core stops dequeuing while 300 reports arrive: ordinary pool slots (128 - 16
  // reserved) run out, the reactor holds the next frame and pauses reads.
  constexpr std::uint64_t kReports = 300;
  send_reports(h, kReports);
  std::this_thread::sleep_for(Millis(300)); // below the 1 s ingress-stall deadline
  const auto paused = h.client->accounting();
  BOOST_TEST(paused.outstanding_handles <= kRxPoolSlots - kRxReservedSlots);
  BOOST_TEST_REQUIRE(h.wait_reports(kReports, Millis(10000)));
  BOOST_TEST(exactly_once_in_order(h.report_sequences(), kReports));
  BOOST_TEST(wait_slots_released(h));
  const auto io = h.client->accounting();
  BOOST_TEST(io.rx_pool_high_water <= kRxPoolSlots);
  BOOST_TEST(io.rx_pool_high_water >= kRxPoolSlots - kRxReservedSlots);
  // No close happened: backpressure is not a fault.
  for (const auto &e : h.events)
    BOOST_TEST((e.kind != ClientEventKind::attempt_closed));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(ingress_stall_closes_the_attempt_and_releases_every_slot) {
  Harness h([](ClientSettings &s) { s.deadlines.read_stall_ns = 300'000'000; });
  h.establish();
  constexpr std::uint64_t kReports = 200;
  send_reports(h, kReports);
  std::this_thread::sleep_for(Millis(700)); // the core is stalled past the deadline
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed, Millis(5000));
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->reason == Reason::ingress_stalled));
  // The frame the reactor was holding never reached the core: explicit evidence loss.
  BOOST_TEST((closed->flags & kFlagEvidenceLost) != 0u);
  BOOST_TEST(!h.client->reducer(0).new_orders_permitted());
  // Every published report is delivered once and in order; nothing beyond is invented.
  h.pump(Millis(200));
  const auto delivered = h.report_sequences();
  BOOST_TEST(!delivered.empty());
  BOOST_TEST(delivered.size() < kReports);
  BOOST_TEST(exactly_once_in_order(delivered, delivered.size()));
  BOOST_TEST(wait_slots_released(h));
  BOOST_TEST(h.stop().retired);
}

// ---------------------------------------------------------------------------------------
// Partial writes, write stalls and fence deadlines
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(kernel_write_stall_hits_the_write_deadline_with_exact_outcomes) {
  Harness h(
      [](ClientSettings &s) {
        small_send_buffer(s);
        s.deadlines.frame_write_ns = 300'000'000;
      },
      4096);
  h.ready_adjust = fast_pacing;
  h.establish();
  // The peer stops reading; children keep coming until both kernel buffers are full.
  std::vector<contracts::AttemptId> accepted;
  BOOST_TEST_REQUIRE(drive_until_stalled(h, accepted, Millis(1000)));
  BOOST_TEST_MESSAGE("write stall reached after " << accepted.size() << " accepted children");
  // The close may already have been dequeued by the stall driver.
  std::optional<ClientEvent> closed;
  for (const auto &e : h.events)
    if (e.kind == ClientEventKind::attempt_closed)
      closed = e;
  if (!closed)
    closed = h.wait_kind(ClientEventKind::attempt_closed, Millis(5000));
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST(std::string(reason_name(closed->reason)) == "WRITE_TIMEOUT");
  h.pump(Millis(1500)); // queued children expire (fixed 1 s residence) or are disposed
  const auto finals = final_dispositions(h);
  // Exactly one final disposition for every accepted attempt; no duplicates.
  std::size_t missing = 0, duplicated = 0;
  for (const auto &attempt : accepted) {
    const auto it = finals.find(attempt);
    if (it == finals.end())
      ++missing;
    else if (it->second != 1)
      ++duplicated;
  }
  BOOST_TEST(missing == 0u);
  BOOST_TEST(duplicated == 0u);
  // The frame stuck at the deadline is never reported as submitted: it settles as
  // ZERO_BYTES_SENT (the cancelled write moved nothing), PARTIAL_POSSIBLY_SENT (an exact
  // prefix range) or TRANSPORT_FAILED_UNKNOWN, each with a range consistent with it.
  std::size_t stuck = 0;
  for (const auto &e : h.events) {
    if (e.kind != ClientEventKind::transport_outcome || !(e.flags & kFlagFinal) || !e.outcome)
      continue;
    using K = contracts::TransportOutcomeKind;
    const auto kind = e.outcome->kind;
    if (kind == K::frame_submitted)
      continue;
    ++stuck;
    if (kind == K::zero_bytes_sent)
      BOOST_TEST(!e.outcome->successful_range.has_value());
    else if (kind == K::partial_possibly_sent) {
      BOOST_TEST_REQUIRE(e.outcome->successful_range.has_value());
      BOOST_TEST(e.outcome->successful_range->first == e.attempt->intended_begin);
      BOOST_TEST(e.outcome->successful_range->second < e.attempt->intended_end);
    } else
      BOOST_TEST((kind == K::transport_failed_unknown));
    BOOST_TEST(bool(contracts::validate(*e.outcome, *e.attempt)));
  }
  BOOST_TEST(stuck == 1u);
  BOOST_TEST(h.stop().retired);
  BOOST_TEST(h.client->accounting().outstanding_operations == 0u);
}

BOOST_AUTO_TEST_CASE(partial_slices_report_exact_contiguous_ranges_under_stall) {
  Harness h(
      [](ClientSettings &s) {
        small_send_buffer(s);
        s.test_write_slice = 7;
      },
      4096);
  h.establish();
  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  const auto outcome = h.wait_for([&](const ClientEvent &e) {
    return e.kind == ClientEventKind::transport_outcome && (e.flags & kFlagFinal) && e.attempt &&
           e.attempt->id == request.attempt;
  });
  BOOST_TEST_REQUIRE(outcome.has_value());
  BOOST_TEST((outcome->outcome->kind == contracts::TransportOutcomeKind::frame_submitted));
  std::uint64_t cursor = outcome->attempt->intended_begin;
  for (const auto &e : h.events)
    if (e.kind == ClientEventKind::progress && e.attempt && e.attempt->id == request.attempt) {
      BOOST_TEST(e.stream_begin == cursor);
      BOOST_TEST(e.stream_end - e.stream_begin <= 7u);
      cursor = e.stream_end;
    }
  // The last slice completes the frame (reported by the final outcome, not as progress).
  BOOST_TEST(cursor < outcome->attempt->intended_end);
  BOOST_TEST(outcome->attempt->intended_end - cursor <= 7u);
  BOOST_TEST(cursor > outcome->attempt->intended_begin); // several slices were observed
  BOOST_TEST_REQUIRE(outcome->outcome->successful_range.has_value());
  BOOST_TEST(outcome->outcome->successful_range->first == outcome->attempt->intended_begin);
  BOOST_TEST(outcome->outcome->successful_range->second == outcome->attempt->intended_end);
  // The peer reassembles exactly the frame the client encoded.
  const auto command = h.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == request.order.child_id));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(fence_deadline_yields_fence_incomplete_and_no_acknowledgement) {
  // A parent-scoped fence on a connection whose unrelated frame is stuck in a full kernel
  // buffer cannot produce an exact cut within its fixed deadline.
  Harness h(
      [](ClientSettings &s) {
        small_send_buffer(s);
        s.deadlines.fence_ns = 200'000'000;
        s.deadlines.frame_write_ns = 3'000'000'000;
      },
      4096);
  h.ready_adjust = fast_pacing;
  h.establish();
  std::vector<contracts::AttemptId> accepted;
  BOOST_TEST_REQUIRE(drive_until_stalled(h, accepted));
  const auto started = std::chrono::steady_clock::now();
  const auto generation = h.client->request_fence(FenceScope{false, 0, std::uint64_t{1} << 5});
  const auto ack = h.wait_for([](const ClientEvent &e) {
    return e.kind == ClientEventKind::fence_ack || e.kind == ClientEventKind::fence_incomplete;
  });
  const auto elapsed = std::chrono::steady_clock::now() - started;
  BOOST_TEST_REQUIRE(ack.has_value());
  BOOST_TEST_REQUIRE((ack->kind == ClientEventKind::fence_incomplete));
  BOOST_TEST(!ack->fence_ack.has_value()); // never a valid successful acknowledgement
  BOOST_TEST(ack->fence_generation == generation);
  BOOST_TEST(elapsed >= Millis(190));
  BOOST_TEST(elapsed < Millis(2000));
  // The stuck connection was closed by the fence escalation (the close may already have
  // been dequeued while waiting for the acknowledgement).
  const auto escalated = [](const ClientEvent &e) {
    return e.kind == ClientEventKind::attempt_closed && e.reason == Reason::fence_incomplete;
  };
  const bool closed = std::any_of(h.events.begin(), h.events.end(), escalated) ||
                      h.wait_for(escalated, Millis(3000)).has_value();
  BOOST_TEST(closed);
  BOOST_TEST(h.stop().retired);
}

// ---------------------------------------------------------------------------------------
// Multi-session fairness
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(report_flood_on_one_session_does_not_starve_another) {
  // The scripted peers never answer heartbeats, so liveness must outlast the flood's
  // drain (about 20 s under ASan); readiness then reflects only the flood's effect.
  auto binding = test::binding({1, 2});
  binding.deadlines.heartbeat_interval_ns = 30'000'000'000;
  auto settings = std::make_shared<ClientSettings>(test::admitted(binding));
  ScriptedPeer flood_peer, quiet_peer;
  settings->sessions[0].address = settings->sessions[1].address = "127.0.0.1";
  settings->sessions[0].port = flood_peer.port();
  settings->sessions[1].port = quiet_peer.port();
  engine_io::EngineIoHost host;
  auto client = std::move(Client::create(settings, host, 31).value());
  BOOST_TEST_REQUIRE(host.start());
  BOOST_TEST_REQUIRE(client->start_sessions(now_ns()));
  std::vector<ClientEvent> events;
  const auto pump_until = [&](const std::function<bool()> &done, Millis timeout) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      ClientEvent e;
      if (client->try_pop_event(e, now_ns()))
        events.push_back(e);
      else
        std::this_thread::sleep_for(Millis(1));
    }
    return done();
  };
  for (std::uint8_t k = 0; k < 2; ++k) {
    auto &peer = k == 0 ? flood_peer : quiet_peer;
    const auto &session = settings->sessions[k];
    BOOST_TEST_REQUIRE(peer.accept(Millis(3000)));
    BOOST_TEST_REQUIRE(peer.read_frame(Millis(3000)).has_value());
    peer.send(test::frame(session, 1, 0, test::ready(session, settings->deadlines, 1, 0)));
  }
  std::size_t complete = 0;
  BOOST_TEST_REQUIRE(pump_until(
      [&] {
        complete = 0;
        for (const auto &e : events)
          complete += e.kind == ClientEventKind::reconciliation_complete;
        return complete == 2;
      },
      Millis(3000)));
  for (std::uint8_t k = 0; k < 2; ++k)
    BOOST_TEST_REQUIRE(client->authorize_resume(k, now_ns()));
  // Session 0 floods from a separate thread (its own peer object only).
  constexpr std::uint64_t kFlood = 2000;
  std::atomic<bool> flood_done{false};
  std::thread flooder([&] {
    for (std::uint64_t k = 1; k <= kFlood; ++k)
      flood_peer.send(
          test::frame(settings->sessions[0], 1, k,
                      test::report(k, test::id(500000 + k), Lifecycle::accepted_value)));
    flood_done = true;
  });
  // Session 1 sends a few reports in the middle of the flood.
  std::this_thread::sleep_for(Millis(5));
  for (std::uint64_t k = 1; k <= 5; ++k)
    quiet_peer.send(test::frame(settings->sessions[1], 1, k,
                                test::report(k, test::id(600000 + k), Lifecycle::accepted_value)));
  const auto count = [&](std::uint8_t slot) {
    std::vector<std::uint64_t> out;
    for (const auto &e : events)
      if (e.kind == ClientEventKind::report && e.session_slot == slot)
        out.push_back(e.original_sequence);
    return out;
  };
  const auto quiet_started = std::chrono::steady_clock::now();
  BOOST_TEST_REQUIRE(pump_until([&] { return count(1).size() == 5; }, Millis(3000)));
  const auto quiet_latency = std::chrono::steady_clock::now() - quiet_started;
  const auto flood_seen = count(0).size();
  BOOST_TEST_MESSAGE("quiet session delivered 5 reports in "
                     << std::chrono::duration_cast<Millis>(quiet_latency).count()
                     << " ms while the flood session had delivered " << flood_seen << " of "
                     << kFlood);
  BOOST_TEST(quiet_latency < Millis(2000));
  BOOST_TEST(exactly_once_in_order(count(1), 5));
  flooder.join();
  BOOST_TEST_REQUIRE(pump_until([&] { return count(0).size() == kFlood; }, Millis(20000)));
  BOOST_TEST(exactly_once_in_order(count(0), kFlood));
  // Independent session state: the flood never changed the quiet session's readiness.
  BOOST_TEST((client->session_state(1) == SessionState::ready_new),
             "quiet session state " << session_state_name(client->session_state(1)));
  client->request_shutdown(now_ns());
  host.request_stop();
  BOOST_TEST(host.join(std::chrono::seconds(10)).retired);
}

// ---------------------------------------------------------------------------------------
// Shutdown with outstanding operations and payload handles
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(shutdown_with_stalled_write_and_core_held_handles) {
  Harness h([](ClientSettings &s) { small_send_buffer(s); }, 4096);
  h.ready_adjust = fast_pacing;
  h.establish();
  // Core-held handles: reports the core has not dequeued yet (sent below).
  // An outstanding operation: a write stuck in full kernel buffers. Reports are sent
  // first and not dequeued, so the stall driver's pumping must not consume them: it pops
  // events, so the reports are re-sent afterwards instead.
  std::vector<contracts::AttemptId> accepted;
  BOOST_TEST_REQUIRE(drive_until_stalled(h, accepted));
  send_reports(h, 20);
  std::this_thread::sleep_for(Millis(100));
  const auto before = h.client->accounting();
  BOOST_TEST(before.outstanding_handles > 0u);
  // Bounded staged stop: the stuck write cannot quiesce, so close/cancel retires it.
  h.client->request_shutdown(now_ns());
  h.host.request_stop();
  const auto result = h.host.join(std::chrono::seconds(15));
  BOOST_TEST(result.retired);
  const auto after = h.client->accounting();
  BOOST_TEST(after.outstanding_operations == 0u);
  BOOST_TEST(after.live_attempts == 0u);
  BOOST_TEST(after.deferred_releases == 0u);
  BOOST_TEST(after.shutdown_complete);
  // Published handles still belong to the core after the host stopped.
  BOOST_TEST(after.outstanding_handles > 0u);
  // Draining after the stop (with contended releases) still processes each payload once
  // and returns every slot.
  h.client->contention_injection_for_test().core_release = 4;
  BOOST_TEST(h.wait_kind(ClientEventKind::shutdown_ack, Millis(3000)).has_value());
  BOOST_TEST(wait_slots_released(h));
  BOOST_TEST(exactly_once_in_order(h.report_sequences(), 20));
  const auto finals = final_dispositions(h);
  for (const auto &attempt : accepted) {
    const auto it = finals.find(attempt);
    BOOST_TEST((it != finals.end() && it->second == 1));
  }
  BOOST_TEST(h.client->payload_accounting().contended_releases == 4u);
}

// ---------------------------------------------------------------------------------------
// Safety-lane exhaustion
// ---------------------------------------------------------------------------------------

BOOST_AUTO_TEST_CASE(resume_is_refused_while_the_safety_lane_is_full) {
  Harness h;
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  h.handshake(1);
  BOOST_TEST_REQUIRE(h.wait_kind(ClientEventKind::reconciliation_complete).has_value());
  h.client->contention_injection_for_test().control_push_full = 1;
  // The directive could not be enqueued: no resume is reported and nothing opened.
  BOOST_TEST(!h.client->authorize_resume(0, now_ns()));
  BOOST_TEST((h.client->session_state(0) == SessionState::reconciling));
  BOOST_TEST(h.client->reducer(0).resume_permitted());
  h.client->publish_authorization(h.view());
  auto early = h.request();
  BOOST_TEST((h.client->try_submit(early, now_ns()) == EnqueueResult::stale));
  // Retrying once capacity returns resumes and new orders flow.
  BOOST_TEST_REQUIRE(h.client->authorize_resume(0, now_ns()));
  BOOST_TEST((h.client->session_state(0) == SessionState::ready_new));
  h.client->publish_authorization(h.view());
  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  BOOST_TEST_REQUIRE(h.read_command().has_value());
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(start_is_not_projected_when_its_directive_was_refused) {
  Harness h;
  h.client->contention_injection_for_test().control_push_full = 1;
  BOOST_TEST(!h.client->start_sessions(now_ns()));
  BOOST_TEST((h.client->session_state(0) == SessionState::configured));
  BOOST_TEST(!h.peer.accept(Millis(300))); // the reactor never heard of it
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  h.handshake(1);
  BOOST_TEST(h.wait_kind(ClientEventKind::reconciliation_complete).has_value());
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(recovery_control_is_retained_and_retried_when_the_lane_is_full) {
  Harness h;
  h.establish();
  h.client->contention_injection_for_test().control_push_full = 3;
  // Report 2 with 1 missing: the reducer proposes a replay that meets a full lane.
  h.peer_sequence = 1;
  h.send(test::report(2, test::id(8100), Lifecycle::accepted_value));
  // Keep the core pumping (the gap is seen, the proposal deferred and retried) while
  // reading what reaches the wire.
  std::optional<wire::GatewayFrame> replay;
  const auto deadline = std::chrono::steady_clock::now() + Millis(3000);
  while (!replay && std::chrono::steady_clock::now() < deadline) {
    h.pump(Millis(5));
    replay = h.read_command(Millis(5));
  }
  BOOST_TEST_REQUIRE(replay.has_value());
  BOOST_TEST_REQUIRE(std::holds_alternative<wire::ReplayReports>(replay->payload));
  BOOST_TEST(std::get<wire::ReplayReports>(replay->payload).first_report_seq == 1u);
  const auto payload = h.client->payload_accounting();
  BOOST_TEST(payload.deferred_controls == 0u);
  BOOST_TEST(payload.dropped_controls == 0u);
  BOOST_TEST(h.client->contention_injection_for_test().control_push_full == 0u);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(undeliverable_recovery_control_blocks_instead_of_waiting) {
  Harness h([](ClientSettings &s) { s.deadlines.recovery_episode_ns = 300'000'000; });
  h.establish();
  h.client->contention_injection_for_test().control_push_full = 1'000'000;
  h.peer_sequence = 1;
  h.send(test::report(2, test::id(8200), Lifecycle::accepted_value));
  const auto blocked = h.wait_for([](const ClientEvent &e) {
    return e.kind == ClientEventKind::session_transition &&
           e.state == SessionState::blocked_reconciliation;
  });
  BOOST_TEST_REQUIRE(blocked.has_value());
  BOOST_TEST(!h.client->reducer(0).new_orders_permitted());
  BOOST_TEST(!h.client->reducer(0).replay_active());
  // The replay request never reached the wire.
  BOOST_TEST(!h.read_command(Millis(200)).has_value());
  h.client->contention_injection_for_test().control_push_full = 0;
  BOOST_TEST(h.stop().retired);
}
