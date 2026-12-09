// Shared real-socket harness for the order gateway transport and safety suites.
//
// Purpose and responsibilities
//   One Client + EngineIoHost + independent ScriptedPeer for a single segment session
//   (endpoint 1): start/handshake/reconcile/authorize helpers, an event pump that keeps
//   every dequeued ClientEvent for later assertions, request builders that produce
//   catalog-valid authorized children, and the bounded staged stop.
//
// Ownership and assumptions
//   * Test-only. The test thread is the core: it alone calls the Client. The peer is
//     driven from the same thread between pumps unless a test documents otherwise; the
//     reactor runs on the host thread.
//   * Ports are ephemeral (127.0.0.1:0); shared manifest ports are never used.
#pragma once
#include "scripted_peer.hpp"
#include "support.hpp"
#include <atlas/engine_io/host.hpp>
#include <atlas/order_gateway/client.hpp>
#include <boost/test/unit_test.hpp>
#include <functional>
#include <thread>

namespace atlas::order_gateway::test {

using Millis = std::chrono::milliseconds;
using Lifecycle = wire::GatewayLifecycleCode;

// Same monotonic base as the reactor.
inline std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

template <class Id> Id typed(const wire::Id &bytes) { return Id::parse(id_hex(bytes)).value(); }

// One client + host + peer harness for a single session (endpoint 1).
struct Harness {
  std::shared_ptr<ClientSettings> settings;
  ScriptedPeer peer;
  engine_io::EngineIoHost host;
  std::unique_ptr<Client> client;
  std::vector<ClientEvent> events;
  std::uint64_t peer_sequence = 0, attempt_counter = 0, child_counter = 0;
  // Optional edit of the scripted Ready limits (e.g. higher pacing for stall tests).
  std::function<void(wire::SessionReady &)> ready_adjust;

  explicit Harness(std::function<void(ClientSettings &)> adjust = {}, int receive_buffer = 0,
                   ActivationPermits *permits = nullptr)
      : settings(std::make_shared<ClientSettings>(test::admitted(test::binding({1})))),
        peer(receive_buffer) {
    auto &s = settings->sessions[0];
    s.address = "127.0.0.1";
    s.port = peer.port();
    if (adjust)
      adjust(*settings);
    auto created = Client::create(settings, host, 21, permits);
    BOOST_TEST_REQUIRE(bool(created));
    client = std::move(created.value());
    BOOST_TEST_REQUIRE(host.start());
  }

  const SessionSettings &session() const { return settings->sessions[0]; }

  // Pump events until `match` holds for one of them (returned) or the timeout.
  std::optional<ClientEvent> wait_for(const std::function<bool(const ClientEvent &)> &match,
                                      Millis timeout = Millis(3000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      ClientEvent e;
      if (client->try_pop_event(e, now_ns())) {
        events.push_back(e);
        if (match(e))
          return e;
        continue;
      }
      std::this_thread::sleep_for(Millis(1));
    }
    return std::nullopt;
  }
  // Pump until an event of `kind` arrives (or `timeout`).
  std::optional<ClientEvent> wait_kind(ClientEventKind kind, Millis timeout = Millis(3000)) {
    return wait_for([kind](const ClientEvent &e) { return e.kind == kind; }, timeout);
  }

  // Pump every available event for `duration` (keeps them in `events`).
  void pump(Millis duration) {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline) {
      ClientEvent e;
      if (client->try_pop_event(e, now_ns())) {
        events.push_back(e);
        continue;
      }
      std::this_thread::sleep_for(Millis(1));
    }
  }

  // Original sequences of every delivered report so far, in delivery order.
  std::vector<std::uint64_t> report_sequences(std::uint8_t slot = 0) const {
    std::vector<std::uint64_t> out;
    for (const auto &e : events)
      if (e.kind == ClientEventKind::report && e.session_slot == slot)
        out.push_back(e.original_sequence);
    return out;
  }

  // Pump until `count` reports were delivered on `slot` (or the timeout).
  bool wait_reports(std::size_t count, Millis timeout = Millis(5000), std::uint8_t slot = 0) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (report_sequences(slot).size() < count && std::chrono::steady_clock::now() < deadline) {
      ClientEvent e;
      if (client->try_pop_event(e, now_ns()))
        events.push_back(e);
      else
        std::this_thread::sleep_for(Millis(1));
    }
    return report_sequences(slot).size() >= count;
  }

  // Read the next non-heartbeat frame the client sent.
  std::optional<wire::GatewayFrame> read_command(Millis timeout = Millis(3000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      const auto left =
          std::chrono::duration_cast<Millis>(deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0)
        return std::nullopt;
      auto bytes = peer.read_frame(left);
      if (!bytes)
        return std::nullopt;
      auto frame = test::decode(*bytes);
      if (!std::holds_alternative<wire::Heartbeat>(frame.payload))
        return frame;
    }
  }

  // Accept, check Connect and answer Ready.
  wire::Connect handshake(std::uint64_t next_command = 1, std::uint64_t latest_report = 0,
                          std::uint64_t ready_epoch = 1) {
    BOOST_TEST_REQUIRE(peer.accept(Millis(3000)));
    auto bytes = peer.read_frame(Millis(3000));
    BOOST_TEST_REQUIRE(bytes.has_value());
    const auto frame = test::decode(*bytes);
    BOOST_TEST(frame.wire_sequence == 0u);
    BOOST_TEST(frame.endpoint_id == session().endpoint);
    BOOST_TEST((frame.run_id == session().run_id));
    BOOST_TEST_REQUIRE(std::holds_alternative<wire::Connect>(frame.payload));
    const auto connect = std::get<wire::Connect>(frame.payload);
    BOOST_TEST(frame.session_epoch == connect.requested_epoch);
    BOOST_TEST((connect.session_id == session().session_id));
    BOOST_TEST((connect.client_id == session().client_id));
    BOOST_TEST((connect.config_hash == session().config_hash));
    BOOST_TEST((connect.catalog_hash == session().catalog_hash));
    auto ready = test::ready(session(), settings->deadlines, next_command, latest_report);
    if (ready_adjust)
      ready_adjust(ready);
    peer.send(test::frame(session(), ready_epoch, 0, ready));
    peer_sequence = latest_report;
    return connect;
  }

  // Start, handshake, reconcile, authorize and open the dispatch view.
  void establish(std::uint64_t next_command = 1) {
    BOOST_TEST_REQUIRE(client->start_sessions(now_ns()));
    handshake(next_command);
    BOOST_TEST_REQUIRE(wait_kind(ClientEventKind::reconciliation_complete).has_value());
    BOOST_TEST_REQUIRE(client->authorize_resume(0, now_ns()));
    BOOST_TEST_REQUIRE((client->session_state(0) == SessionState::ready_new));
    client->publish_authorization(view());
  }

  // An authorization view opening session 0 and parent 0 for `token()`.
  AuthorizationView view() const {
    AuthorizationView v;
    v.run = settings->run_id;
    v.boot = settings->boot_id;
    v.run_open = v.account_open = true;
    v.session_open[0] = true;
    v.parents[0] = ParentPermit{true, 1, reservation(), 0};
    return v;
  }
  static wire::Id reservation() { return test::id(424242); }

  // A valid authorized child request.
  SubmitRequest request() {
    SubmitRequest r;
    r.session_slot = 0;
    r.parent_slot = 0;
    r.order = test::valid_order(session(), ++child_counter);
    r.token.run = typed<RunId>(settings->run_id);
    r.token.boot = typed<BootId>(settings->boot_id);
    r.token.parent_version = 1;
    r.token.reservation = typed<ReservationId>(reservation());
    r.attempt = contracts::AttemptId::generated(33, ++attempt_counter).value();
    r.not_after_ns = now_ns() + 2'000'000'000;
    return r;
  }

  // Send one positive frame from the peer.
  void send(wire::GatewayPayload payload) {
    peer.send(test::frame(session(), 1, ++peer_sequence, std::move(payload)));
  }

  // Bounded stop through the host's staged phases.
  engine_io::HostStopResult stop() {
    client->request_shutdown(now_ns());
    host.request_stop();
    return host.join(std::chrono::seconds(10));
  }
};

} // namespace atlas::order_gateway::test
