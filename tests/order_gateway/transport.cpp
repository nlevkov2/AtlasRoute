// Real-socket transport tests: Client facade + reactor on the shared EngineIoHost against
// the independent scripted peer (spec §§7.2, 8, 9, 10, 12.1, 14, 15.4).
//
// Purpose
//   Exercise the asynchronous path end to end on loopback: Connect identity and epoch,
//   Ready validation, explicit resume before new orders, command sequencing from Ready,
//   partial writes reassembled byte-exact, transport outcomes with exact ranges, live
//   report delivery, heartbeat echo, truncated-tail evidence, bad lengths, handshake
//   timeout, epoch mismatch without blind retry, stop fences with exact acknowledgement,
//   and bounded shutdown with every operation retired.
//
// Ownership and assumptions
//   * The test thread is the core: it alone calls the Client. The peer is driven from
//     the same thread between event pumps; the reactor runs on the host thread.
//   * Ports are ephemeral (scripted peer binds 127.0.0.1:0); shared manifest ports are
//     never used, so these tests may run beside other suites. Live simulator tests are
//     reserved for coordinated validation.
#define BOOST_TEST_MODULE AtlasOrderGatewayTransport
#include <boost/test/included/unit_test.hpp>
// The included Boost.Test implementation comes first; the harness uses its macros.
#include "harness.hpp"

using namespace atlas;
using namespace atlas::order_gateway;
using test::Harness;
using test::Millis;
using test::now_ns;
using test::ScriptedPeer;
using Lifecycle = wire::GatewayLifecycleCode;

BOOST_AUTO_TEST_CASE(handshake_order_outcome_and_report_roundtrip) {
  Harness h;
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  const auto connect = h.handshake(1);
  BOOST_TEST(connect.requested_epoch == 0u); // new session
  BOOST_TEST_REQUIRE(h.wait_kind(ClientEventKind::reconciliation_complete).has_value());
  // New orders stay closed until the core explicitly authorizes resume.
  auto early = h.request();
  BOOST_TEST((h.client->try_submit(early, now_ns()) == EnqueueResult::stale));
  BOOST_TEST_REQUIRE(h.client->authorize_resume(0, now_ns()));
  h.client->publish_authorization(h.view());

  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  // The same attempt identity is never accepted twice.
  BOOST_TEST((h.client->try_submit(request, now_ns()) == EnqueueResult::invalid));
  const auto command = h.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  // Sequencing starts at the server's authoritative next_command_seq.
  BOOST_TEST(command->wire_sequence == 1u);
  BOOST_TEST(command->session_epoch == 1u);
  BOOST_TEST_REQUIRE(std::holds_alternative<wire::NewOrder>(command->payload));
  const auto &sent = std::get<wire::NewOrder>(command->payload);
  BOOST_TEST((sent.child_id == request.order.child_id));
  BOOST_TEST(sent.limit_price == request.order.limit_price);

  const auto outcome = h.wait_for([&](const ClientEvent &e) {
    return e.kind == ClientEventKind::transport_outcome && (e.flags & kFlagFinal);
  });
  BOOST_TEST_REQUIRE(outcome.has_value());
  BOOST_TEST((outcome->outcome->kind == contracts::TransportOutcomeKind::frame_submitted));
  BOOST_TEST_REQUIRE(outcome->outcome->successful_range.has_value());
  BOOST_TEST(outcome->outcome->successful_range->first == outcome->attempt->intended_begin);
  BOOST_TEST(outcome->outcome->successful_range->second == outcome->attempt->intended_end);
  BOOST_TEST((outcome->attempt->id == request.attempt));

  h.send(test::report(1, request.order.child_id, Lifecycle::accepted_value));
  const auto report = h.wait_kind(ClientEventKind::report);
  BOOST_TEST_REQUIRE(report.has_value());
  BOOST_TEST(report->original_sequence == 1u);
  BOOST_TEST(!report->via_replay);
  // The report event names the child its payload carries (host gateway.event linkage).
  BOOST_TEST((report->child_id == request.order.child_id));
  BOOST_TEST(h.client->ack_applied(0, 1));

  const auto stopped = h.stop();
  BOOST_TEST(stopped.retired);
  BOOST_TEST(h.client->accounting().outstanding_operations == 0u);
}

BOOST_AUTO_TEST_CASE(partial_writes_reassemble_byte_exact) {
  Harness h([](ClientSettings &s) { s.test_write_slice = 5; });
  h.establish();
  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  const auto command = h.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == request.order.child_id));
  const auto outcome = h.wait_for([](const ClientEvent &e) {
    return e.kind == ClientEventKind::transport_outcome && (e.flags & kFlagFinal);
  });
  BOOST_TEST_REQUIRE(outcome.has_value());
  BOOST_TEST((outcome->outcome->kind == contracts::TransportOutcomeKind::frame_submitted));
  // Every slice published its exact contiguous range.
  std::uint64_t cursor = outcome->attempt->intended_begin;
  std::size_t slices = 0;
  for (const auto &e : h.events)
    if (e.kind == ClientEventKind::progress && e.role == FrameRole::new_order) {
      BOOST_TEST(e.stream_begin == cursor);
      cursor = e.stream_end;
      ++slices;
    }
  BOOST_TEST(slices > 1u);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(heartbeat_is_echoed_once) {
  Harness h;
  h.establish();
  h.send(wire::Heartbeat{42, std::nullopt});
  const auto deadline = std::chrono::steady_clock::now() + Millis(3000);
  bool echoed = false;
  while (!echoed && std::chrono::steady_clock::now() < deadline) {
    // Keep pumping core events so the session observes the heartbeat.
    ClientEvent e;
    while (h.client->try_pop_event(e, now_ns()))
      h.events.push_back(e);
    auto bytes = h.peer.read_frame(Millis(50));
    if (!bytes)
      continue;
    const auto frame = test::decode(*bytes);
    if (const auto *hb = std::get_if<wire::Heartbeat>(&frame.payload))
      echoed = hb->echo_id && *hb->echo_id == 42;
  }
  BOOST_TEST(echoed);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(truncated_frame_tail_is_retained_and_session_reconnects) {
  Harness h;
  h.establish();
  // Half of a valid frame, then an abrupt close.
  auto bytes =
      test::frame(h.session(), 1, 1, test::report(1, test::id(5), Lifecycle::accepted_value));
  bytes.resize(20);
  h.peer.send(bytes);
  std::this_thread::sleep_for(Millis(50));
  h.peer.close_connection();
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed);
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->reason == Reason::peer_closed));
  BOOST_TEST((closed->flags & kFlagPartialTail) != 0u);
  BOOST_TEST(closed->raw == bytes);
  BOOST_TEST(!h.client->reducer(0).new_orders_permitted());
  // Retryable loss after an established session: reconnect resumes the same epoch.
  const auto connect = h.handshake(1, 0);
  BOOST_TEST(connect.requested_epoch == 1u);
  BOOST_TEST_REQUIRE(h.wait_kind(ClientEventKind::reconciliation_complete).has_value());
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(bad_declared_length_closes_without_retry) {
  Harness h;
  h.establish();
  wire::Bytes bad(44, 0);
  bad[0] = 10; // below the header size
  h.peer.send(bad);
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed);
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->reason == Reason::protocol_length));
  BOOST_TEST((closed->flags & kFlagRestartRequired) != 0u);
  BOOST_TEST((h.client->session_state(0) == SessionState::failed));
  // No blind reconnect follows an integrity failure.
  BOOST_TEST(!h.peer.accept(Millis(400)));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(handshake_timeout_is_bounded) {
  Harness h([](ClientSettings &s) {
    s.deadlines.handshake_ns = 200'000'000;
    s.deadlines.reconnect_attempts = 1;
  });
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  const auto started = std::chrono::steady_clock::now();
  BOOST_TEST_REQUIRE(h.peer.accept(Millis(3000)));
  BOOST_TEST(h.peer.read_frame(Millis(3000)).has_value()); // Connect; no Ready follows
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->reason == Reason::handshake_timeout));
  BOOST_TEST(elapsed >= Millis(190));
  BOOST_TEST(elapsed < Millis(1500));
  // One attempt budget: the episode is exhausted, explicit restart required.
  BOOST_TEST((h.client->session_state(0) == SessionState::blocked_reconciliation));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(ready_beyond_assigned_frontier_is_refused) {
  // A fresh client assigned nothing; a server expecting command 5 is impossible.
  Harness h;
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  h.handshake(5);
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed);
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->flags & kFlagRestartRequired) != 0u);
  BOOST_TEST(!h.client->reducer(0).new_orders_permitted());
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(ready_with_wrong_epoch_fails_without_retry) {
  Harness h;
  BOOST_TEST_REQUIRE(h.client->start_sessions(now_ns()));
  h.handshake(1, 0, 2);
  const auto closed = h.wait_kind(ClientEventKind::attempt_closed);
  BOOST_TEST_REQUIRE(closed.has_value());
  BOOST_TEST((closed->reason != Reason::none));
  BOOST_TEST((closed->flags & kFlagRestartRequired) != 0u);
  BOOST_TEST(!h.client->reducer(0).new_orders_permitted());
  BOOST_TEST(!h.peer.accept(Millis(400)));
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(fence_acknowledges_exact_started_attempts) {
  Harness h;
  h.establish();
  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  BOOST_TEST_REQUIRE(h.read_command().has_value());
  BOOST_TEST_REQUIRE(h.wait_for([](const ClientEvent &e) {
                        return e.kind == ClientEventKind::transport_outcome &&
                               (e.flags & kFlagFinal);
                      }).has_value());
  const auto generation = h.client->request_fence(FenceScope{false, 1, 0});
  const auto ack = h.wait_for([](const ClientEvent &e) {
    return e.kind == ClientEventKind::fence_ack || e.kind == ClientEventKind::fence_incomplete;
  });
  BOOST_TEST_REQUIRE(ack.has_value());
  BOOST_TEST_REQUIRE((ack->kind == ClientEventKind::fence_ack));
  BOOST_TEST(ack->fence_ack->generation == generation);
  BOOST_TEST_REQUIRE(ack->fence_ack->affected_attempts.size() == 1u);
  BOOST_TEST((ack->fence_ack->affected_attempts[0] == request.attempt));
  BOOST_TEST_REQUIRE(ack->fence_outcomes.size() == 1u);
  BOOST_TEST((ack->fence_outcomes[0].kind == contracts::TransportOutcomeKind::frame_submitted));
  BOOST_TEST(!ack->fence_ack->connections.empty());
  // After the fence, a queued intent can no longer start: it is unsent, no bytes emitted.
  auto after = h.request();
  const auto result = h.client->try_submit(after, now_ns());
  if (result == EnqueueResult::accepted_to_lane) {
    const auto unsent = h.wait_kind(ClientEventKind::unsent);
    BOOST_TEST_REQUIRE(unsent.has_value());
    BOOST_TEST((unsent->reason == Reason::dispatch_revoked ||
                unsent->reason == Reason::session_not_ready));
  }
  BOOST_TEST(!h.read_command(Millis(300)).has_value());
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(shutdown_retires_every_operation) {
  Harness h;
  h.establish();
  const auto result = h.stop();
  BOOST_TEST(result.started);
  BOOST_TEST(result.quiesced);
  BOOST_TEST(result.retired);
  BOOST_TEST(!result.deadline_hit);
  const auto accounting = h.client->accounting();
  BOOST_TEST(accounting.outstanding_operations == 0u);
  BOOST_TEST(accounting.live_attempts == 0u);
  BOOST_TEST(accounting.shutdown_complete);
  BOOST_TEST(h.peer.wait_eof(Millis(2000)));
  // Shutdown is acknowledged as an ordered event after retirement.
  BOOST_TEST(h.wait_kind(ClientEventKind::shutdown_ack, Millis(1000)).has_value());
}
