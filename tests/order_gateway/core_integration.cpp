// Gateway <-> core boundary integration (order-gateway-core-integration).
//
// Purpose
//   Exercise the actual boundary end to end: the REAL core runtime and OMS reducers
//   (CoreRuntime, apply_gateway_input / apply_transport / apply_session_fact, permits,
//   fences) driven through the REAL gateway Client, core-port adapter and
//   integration/core_gateway_port.hpp, over loopback sockets to the independent scripted
//   LAB peer. Covered:
//     * initial readiness: reconciliation -> core ready fact -> core resume -> READY_NEW;
//     * an ordinary acknowledgement and fill, with a heartbeat between reports (sparse
//       original numbers applied through the coverage proof, never renumbered);
//     * a replayed original filling a physical hole that also contained a heartbeat;
//     * provisional TRANSPORT_FAILED_UNKNOWN followed by a certified final
//       ZERO_BYTES_SENT releasing the commitment, then duplicate/stale revisions as
//       journaled no-ops (real activation; reactor revision sequence injected at the
//       adapter input, see that test);
//     * safe refusal when coverage cannot be established (a lost hand-off);
//     * the reconnect-resume obligation (no new orders until the core resumes again).
//
// Ownership and doubles
//   The test thread is the core thread: it alone calls the Client and the CoreRuntime.
//   Finance is the core's test FakeFinance (the production ledger adapter is another
//   workstream); the gateway double RecordingGateway inside the reused core fixture is
//   NOT used: its runtime is rebound to the real adapter port. No live simulator is used,
//   so none of this is live-simulator coverage.
//
// Include note
//   Both fixtures are called harness.hpp: the quoted include resolves next to this file
//   (gateway harness), the angle include through the core fixture include directory.
#define BOOST_TEST_MODULE AtlasGatewayCoreIntegration
#include <boost/test/included/unit_test.hpp>
// The included Boost.Test implementation comes first; both fixtures use its macros.
#include "harness.hpp"
#include <harness.hpp>
#include <integration/core_gateway_port.hpp>

using namespace atlas;
namespace gw = atlas::order_gateway;
namespace gt = atlas::order_gateway::test;
namespace ex = atlas::execution;
namespace ct = atlas::execution::test;
namespace cp = atlas::order_gateway::core_port;
namespace c = atlas::contracts;
using gt::Millis;
using gt::now_ns;

namespace {

// The real core runtime bound to the real gateway adapter on one LAB session.
struct Rig {
  ct::Harness core; // builders, FakeFinance, permit table, journal (its gateway double unused)
  gw::integration::CorePermitClaimer claimer{*core.permits};
  gt::Harness gate;
  cp::CorePortAdapter adapter{*gate.client, *gate.settings, [] { return now_ns(); }};
  gw::integration::CoreGatewayPort port{adapter};
  wire::NewOrder catalog_order; // instrument/price/quantity the gateway route check accepts
  std::vector<cp::CoreInput> translated;
  std::vector<std::pair<cp::CoreInput, ex::CoreDecision>> applied;
  std::function<bool(const cp::CoreInput &)> drop; // test hook: lose one hand-off
  std::uint64_t acked = 0, components = 0;

  // Rebind the core fixture's policy and runtime to the gateway's admitted identity.
  explicit Rig(std::function<void(gw::ClientSettings &)> adjust = {}, int receive_buffer = 0)
      : gate(std::move(adjust), receive_buffer, &claimer) {
    const auto &s = gate.session();
    catalog_order = gt::valid_order(s, 1);
    core.policy.run = gt::typed<RunId>(gate.settings->run_id);
    core.policy.boot = gt::typed<BootId>(gate.settings->boot_id);
    core.clock.boot = core.policy.boot;
    core.session = s.key;
    core.instrument = gt::typed<InstrumentId>(catalog_order.instrument_id);
    core.policy.routes = {{core.instrument, s.key, QuantityDomain::contract,
                           c::AccountScope::futures, s.endpoint, catalog_order.catalog_epoch,
                           catalog_order.definition_version}};
    rebind();
  }

  // (Re)build the core runtime over the real adapter port from the current policy.
  void rebind() {
    // One clock domain: the reactor, the client and the core all use steady_clock.
    core.now = now_ns();
    core.journal = std::make_unique<ex::MemoryJournal>(core.policy.run, core.policy.host,
                                                       core.policy.boot, core.policy.config_hash);
    core.runtime =
        std::make_unique<ex::CoreRuntime>(core.binding(), core.finance, port, core.permits.get(),
                                          core.journal.get(), ex::RuntimeMode::live);
  }

  // Apply one core input at the current monotonic time.
  ex::CoreDecision apply(ex::CoreInputBody body, ex::Producer producer) {
    core.now = now_ns();
    return core.apply(std::move(body), producer);
  }

  // The core's session row.
  const ex::SessionRow &session() const { return *core.state().sessions.at(core.session); }
  bool has_session() const { return core.state().sessions.count(core.session) != 0; }

  // Hand the core's applied cursor back to the gateway (Connect's last_report_applied).
  void acknowledge() {
    if (!has_session())
      return;
    const auto applied = session().applied;
    if (applied > acked && gate.client->ack_applied(0, applied))
      acked = applied;
  }

  // Translate one ClientEvent and apply every resulting core input in order.
  void route(const gw::ClientEvent &e) {
    gate.events.push_back(e);
    std::vector<cp::CoreInput> out;
    adapter.translate(e, out);
    for (auto &input : out) {
      translated.push_back(input);
      if (drop && drop(input))
        continue;
      auto body = gw::integration::to_core(input);
      if (!body)
        continue;
      const auto producer = std::holds_alternative<ex::GatewayInputV1>(*body)
                                ? ex::Producer::io_private
                                : ex::Producer::io_safety;
      applied.emplace_back(input, apply(std::move(*body), producer));
      acknowledge();
    }
  }

  // Pump client events into the core until `done` (outbox retries while idle).
  bool pump_until(const std::function<bool()> &done, Millis timeout = Millis(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!done() && std::chrono::steady_clock::now() < deadline) {
      gw::ClientEvent e;
      if (gate.client->try_pop_event(e, now_ns())) {
        route(e);
        continue;
      }
      core.now = now_ns();
      core.runtime->retry_outbox(core.now);
      std::this_thread::sleep_for(Millis(1));
    }
    return done();
  }

  // READY/RUNNING, then connect and let the gateway reconcile and the core resume.
  void establish() {
    apply(ex::AdminInput{ex::AdminKind::ready, {}, 0, ""}, ex::Producer::admin);
    apply(ex::AdminInput{ex::AdminKind::start_running, {}, 0, ""}, ex::Producer::admin);
    BOOST_TEST_REQUIRE(gate.client->start_sessions(now_ns()));
    gate.handshake(1);
    BOOST_TEST_REQUIRE(
        pump_until([&] { return gate.client->session_state(0) == gw::SessionState::ready_new; }));
  }

  // One parent, one wave, one authorized child whose activation reached the adapter.
  // Each child gets its own candidate view (a distinct conflict id, i.e. its own
  // component), because the core holds a component lock until a wave reconciles against
  // public cuts, which this transport-focused suite does not publish.
  ChildId authorize_child() {
    core.now = now_ns();
    auto view = core.candidate(1000, catalog_order.limit_price);
    view.target_quantum =
        ct::must(ContractQty::make(static_cast<std::int64_t>(catalog_order.quantity)));
    view.consumption.front().lots_per_bundle = view.target_quantum;
    view.conflict = ct::make_id<c::ConflictId>(0x66, ++components);
    core.market({view});
    const auto parent = core.submit(core.spec(1));
    return core.authorize(parent, 1);
  }

  // Next non-heartbeat frame the client sent, pumping the core thread meanwhile (frames
  // the gateway reducer originates, such as replay requests, need the pump to exist).
  std::optional<wire::GatewayFrame> command(Millis timeout = Millis(5000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      pump_until([] { return false; }, Millis(5));
      if (auto bytes = gate.peer.read_frame(Millis(5))) {
        auto frame = gt::decode(*bytes);
        if (!std::holds_alternative<wire::Heartbeat>(frame.payload))
          return frame;
      }
    }
    return std::nullopt;
  }

  // Number of translated inputs matching `match`.
  std::size_t translated_count(const std::function<bool(const cp::CoreInput &)> &match) const {
    return static_cast<std::size_t>(std::count_if(translated.begin(), translated.end(), match));
  }

  // The raw bytes the peer sent at wire sequence `seq` on this connection.
  std::optional<wire::Bytes> raw_frame(std::uint64_t seq) const {
    for (const auto &e : gate.events)
      if (e.kind == gw::ClientEventKind::frame_observed && !e.raw.empty() &&
          gt::decode(e.raw).wire_sequence == seq)
        return e.raw;
    return std::nullopt;
  }

  // Gateway inputs (reports) the adapter handed to the core, in order.
  std::vector<cp::GatewayInput> reports() const {
    std::vector<cp::GatewayInput> out;
    for (const auto &input : translated)
      if (const auto *r = std::get_if<cp::GatewayInput>(&input))
        out.push_back(*r);
    return out;
  }
};

// Exact SHA-256 of bytes.
ContentHash digest(const wire::Bytes &bytes) {
  return sha256(std::string_view(reinterpret_cast<const char *>(bytes.data()), bytes.size()));
}

// LE u16 original type of an encoded frame (header offset 6).
std::uint16_t frame_type(const wire::Bytes &frame) {
  return static_cast<std::uint16_t>(frame[6] | frame[7] << 8);
}

} // namespace

// Initial readiness, an acknowledgement, a heartbeat between reports and a fill.
BOOST_AUTO_TEST_CASE(acknowledgement_heartbeat_and_fill_through_the_real_core) {
  Rig r;
  BOOST_TEST(!r.has_session()); // nothing is ready before the gateway reconciles
  r.establish();
  BOOST_TEST(r.session().ready);
  BOOST_TEST(!r.session().resume_owed); // the core's resume was executed as READY_NEW
  const auto child = r.authorize_child();
  // The activation became exactly one NewOrder for exactly this child.
  const auto command = r.gate.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST_REQUIRE(std::holds_alternative<wire::NewOrder>(command->payload));
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == child.bytes()));
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.core.child(child).send == ex::SendState::frame_submitted; }));
  const auto q = static_cast<std::uint64_t>(r.catalog_order.quantity);
  r.gate.send(r.core.order_report(child, q, 0, 1)); // seq 1: accepted
  r.gate.send(wire::Heartbeat{7, std::nullopt});    // seq 2: heartbeat, never forwarded
  r.gate.send(r.core.fill(child, 1, q, q, 0));      // seq 3: full fill
  r.gate.send(r.core.order_report(child, q, q, 3)); // seq 4: terminal
  BOOST_TEST_REQUIRE(r.pump_until([&] { return r.session().applied == 4u; }));
  const auto reports = r.reports();
  BOOST_TEST_REQUIRE(reports.size() == 3u);
  const std::array<std::pair<std::uint64_t, std::uint64_t>, 3> expected{{{1, 0}, {3, 1}, {4, 3}}};
  for (std::size_t k = 0; k < reports.size(); ++k) {
    BOOST_TEST(reports[k].report_seq == expected[k].first);
    BOOST_TEST_REQUIRE(reports[k].previous_report_seq.has_value());
    BOOST_TEST(*reports[k].previous_report_seq == expected[k].second);
    // The core decodes the complete frame: exactly the bytes received, exactly hashed.
    const auto raw = r.raw_frame(reports[k].report_seq);
    BOOST_TEST_REQUIRE(raw.has_value());
    BOOST_TEST((reports[k].frame == *raw));
    BOOST_TEST((reports[k].frame_hash == digest(*raw)));
  }
  for (const auto &[input, decision] : r.applied)
    BOOST_TEST(decision.code.find("FRAME_") == std::string::npos, decision.code);
  BOOST_TEST(!r.session().frozen);
  BOOST_TEST(!r.session().gap);
  BOOST_TEST(r.core.child(child).historical == static_cast<std::int64_t>(q));
  BOOST_TEST((r.core.child(child).lifecycle == c::ChildLifecycle::terminal));
  BOOST_TEST(r.gate.client->reducer(0).core_applied() == 4u); // the ack flowed back
  BOOST_TEST(r.gate.stop().retired);
}

// A hole containing a report and a heartbeat is filled by a complete replay: the
// replayed original reaches the core as its canonical original frame, with coverage.
BOOST_AUTO_TEST_CASE(replayed_original_fills_a_hole_with_a_heartbeat) {
  Rig r;
  r.establish();
  const auto child = r.authorize_child();
  BOOST_TEST_REQUIRE(r.gate.read_command().has_value());
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.core.child(child).send == ex::SendState::frame_submitted; }));
  const auto q = static_cast<std::uint64_t>(r.catalog_order.quantity);
  const auto &s = r.gate.session();
  // Original 1 (accepted) and heartbeat 2 are lost on the wire; fill 3 arrives.
  const auto original = gt::frame(s, 1, 1, r.core.order_report(child, q, 0, 1));
  r.gate.peer.send(gt::frame(s, 1, 3, r.core.fill(child, 1, q, q, 0)));
  r.gate.peer_sequence = 3;
  const auto request = r.command();
  BOOST_TEST_REQUIRE(request.has_value());
  BOOST_TEST_REQUIRE(std::holds_alternative<wire::ReplayReports>(request->payload));
  const auto replay = std::get<wire::ReplayReports>(request->payload);
  BOOST_TEST(replay.first_report_seq == 1u);
  BOOST_TEST(replay.last_report_seq == 2u);
  BOOST_TEST(r.session().applied == 0u); // nothing applies across the hole
  wire::ReplayBatch batch;
  batch.request_id = replay.request_id;
  batch.first_original_seq = 1;
  batch.last_original_seq = 2;
  batch.records.value.push_back(wire::OriginalReport{
      1, frame_type(original), {wire::Bytes(original.begin() + gw::kHeaderBytes, original.end())}});
  batch.complete = true;
  r.gate.send(batch); // seq 4
  BOOST_TEST_REQUIRE(r.pump_until([&] {
    return r.session().applied == 3u &&
           r.gate.client->session_state(0) == gw::SessionState::ready_new;
  }));
  const auto reports = r.reports();
  BOOST_TEST_REQUIRE(reports.size() == 2u);
  BOOST_TEST(reports[0].report_seq == 1u);
  BOOST_TEST(*reports[0].previous_report_seq == 0u);
  // The frame first emitted, header included, byte for byte: exactly what the core also
  // reconstructs from an embedded original (same header fields, same body bytes).
  BOOST_TEST((reports[0].frame == original));
  BOOST_TEST((reports[0].frame_hash == digest(original)));
  BOOST_TEST(reports[1].report_seq == 3u);
  BOOST_TEST(*reports[1].previous_report_seq == 1u); // (1, 3) covered by the complete batch
  BOOST_TEST(r.core.child(child).historical == static_cast<std::int64_t>(q));
  BOOST_TEST(!r.session().gap);
  BOOST_TEST(!r.session().frozen);
  BOOST_TEST(r.gate.stop().retired);
}

// Provisional UNKNOWN followed by a certified final ZERO_BYTES_SENT, then duplicate and
// stale revisions. The activation is real (core -> permit -> adapter -> client lane) and
// is held unstarted by the gateway's real new-order credit limit; the reactor's documented
// revision sequence for a write cancelled with zero bytes transferred is injected at the
// adapter's input (the reactor emitting it on real sockets is covered by the safety
// suite's kernel write-stall test). Adapter translation and core reducers are real.
BOOST_AUTO_TEST_CASE(provisional_unknown_then_final_zero_releases_the_commitment) {
  Rig r;
  // One new-order token, refilled at 1/s: the second child waits in the lane.
  r.gate.ready_adjust = [](wire::SessionReady &ready) {
    ready.limits.new_rate = 1;
    ready.limits.new_burst = 1;
  };
  r.establish();
  const auto filler = r.authorize_child();
  BOOST_TEST_REQUIRE(r.gate.read_command().has_value());
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.core.child(filler).send == ex::SendState::frame_submitted; }));
  // The filler's real outcome: the shape of a real attempt on this connection.
  const auto real = std::find_if(r.gate.events.rbegin(), r.gate.events.rend(), [](const auto &e) {
    return e.kind == gw::ClientEventKind::transport_outcome && e.attempt && e.outcome;
  });
  BOOST_TEST_REQUIRE((real != r.gate.events.rend()));
  BOOST_TEST(!(std::find_if(r.applied.begin(), r.applied.end(), [](const auto &a) {
                 const auto *t = std::get_if<cp::TransportObserved>(&a.first);
                 return t && t->provisional;
               }) != r.applied.end())); // the real full write was final, never provisional
  const auto child = r.authorize_child();
  ex::ActivationId activation;
  for (const auto &[aid, row] : r.core.state().activations)
    if (row.child == child)
      activation = aid;
  BOOST_TEST_REQUIRE(
      (r.core.state().activations.at(activation).state == ex::ActivationState::delivered));
  BOOST_TEST((r.core.child(child).lifecycle == c::ChildLifecycle::queued));
  // The attempt the reactor would have started for this activation.
  c::SendAttempt attempt = *real->attempt;
  attempt.id = gt::typed<c::AttemptId>(activation.bytes());
  attempt.child = child;
  attempt.intended_begin = real->attempt->intended_end;
  attempt.intended_end = attempt.intended_begin + 127;
  const auto event = [&](c::TransportOutcomeKind kind, std::uint32_t revision, bool final) {
    gw::ClientEvent e;
    e.kind = gw::ClientEventKind::transport_outcome;
    e.session_slot = 0;
    e.attempt = attempt;
    c::TransportOutcome outcome;
    outcome.attempt = attempt.id;
    outcome.kind = kind;
    outcome.byte_cursor = attempt.intended_begin;
    e.outcome = outcome;
    e.outcome_revision = revision;
    e.flags = final ? gw::kFlagFinal : 0u;
    BOOST_TEST_REQUIRE(bool(c::validate(outcome, attempt)));
    return e;
  };
  using K = c::TransportOutcomeKind;
  const auto provisional = event(K::transport_failed_unknown, 1, false);
  const auto final_zero = event(K::zero_bytes_sent, 2, true);
  // Revision 1, provisional UNKNOWN: possibly started, the commitment is kept.
  r.route(provisional);
  BOOST_TEST_REQUIRE(r.applied.size() >= 1u);
  const auto *first = std::get_if<cp::TransportObserved>(&r.applied.back().first);
  BOOST_TEST_REQUIRE(first != nullptr);
  BOOST_TEST(first->provisional);
  BOOST_TEST(first->outcome_revision == 1u);
  BOOST_TEST((r.core.child(child).lifecycle != c::ChildLifecycle::terminal));
  BOOST_TEST((r.core.child(child).send == ex::SendState::possibly_started));
  // Revision 2, certified zero bytes: the provisional value did not latch anything, so
  // the commitment is released.
  r.route(final_zero);
  const auto *second = std::get_if<cp::TransportObserved>(&r.applied.back().first);
  BOOST_TEST_REQUIRE(second != nullptr);
  BOOST_TEST(!second->provisional);
  BOOST_TEST(second->outcome_revision == 2u);
  BOOST_TEST(r.applied.back().second.code != "STALE_TRANSPORT_REVISION");
  BOOST_TEST((r.core.child(child).lifecycle == c::ChildLifecycle::terminal));
  // Duplicate final and stale provisional: journaled no-ops. The core digest also covers
  // the input counter and effective time, so compare what a revision could change: the
  // child's transport fields and the finance state.
  const auto snapshot = [&] {
    const auto &row = r.core.child(child);
    return std::tuple{row.lifecycle, row.send, row.certainty, row.transport_revision,
                      r.core.state().finance->digest()};
  };
  const auto before = snapshot();
  for (const auto *again : {&final_zero, &provisional}) {
    r.route(*again);
    BOOST_TEST(r.applied.back().second.code == "STALE_TRANSPORT_REVISION");
  }
  BOOST_TEST((snapshot() == before));
  BOOST_TEST(!r.session().frozen);
  BOOST_TEST(r.gate.stop().retired);
}

// A lost hand-off: the next report's coverage proof starts beyond the core's cursor, so
// coverage cannot be established. The core buffers it, applies nothing economic, asks
// for the interval (which the gateway refuses to redeliver) and never resumes.
BOOST_AUTO_TEST_CASE(unestablished_coverage_is_refused_safely) {
  Rig r;
  r.establish();
  const auto child = r.authorize_child();
  BOOST_TEST_REQUIRE(r.gate.read_command().has_value());
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.core.child(child).send == ex::SendState::frame_submitted; }));
  const auto q = static_cast<std::uint64_t>(r.catalog_order.quantity);
  r.drop = [](const cp::CoreInput &input) {
    const auto *report = std::get_if<cp::GatewayInput>(&input);
    return report && report->report_seq == 1;
  };
  r.gate.send(r.core.order_report(child, q, 0, 1)); // seq 1: lost between adapter and core
  r.gate.send(r.core.fill(child, 1, q, q, 0));      // seq 2: proof says "after 1"
  BOOST_TEST_REQUIRE(r.pump_until([&] { return r.session().gap; }));
  r.pump_until([] { return false; }, Millis(300));
  BOOST_TEST(r.session().applied == 0u);
  BOOST_TEST(r.session().window.size() == 1u);
  BOOST_TEST(r.core.child(child).historical == 0);            // the fill was not applied
  BOOST_TEST(r.gate.client->reducer(0).core_applied() == 0u); // no ack past the hole
  // A core replay request is refused by the adapter (the gateway owns replay), so the
  // gap stays fail-closed in the core: no resume, missing-range timer, account fence.
  BOOST_TEST((r.adapter.try_control(cp::Control{cp::PortControlKind::replay, gt::id(1),
                                                r.gate.session().key, std::nullopt, 1, 1}) ==
              cp::PortResult::invalid));
  BOOST_TEST(r.gate.stop().retired);
}

// Reconnect: the disconnect closes readiness on both sides; the new incarnation
// reconciles, the core resumes it again, and only then can new orders flow.
BOOST_AUTO_TEST_CASE(reconnect_requires_a_fresh_core_resume) {
  Rig r;
  r.establish();
  const auto child = r.authorize_child();
  BOOST_TEST_REQUIRE(r.gate.read_command().has_value());
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.core.child(child).send == ex::SendState::frame_submitted; }));
  const auto q = static_cast<std::uint64_t>(r.catalog_order.quantity);
  r.gate.send(r.core.order_report(child, q, 0, 1));
  r.gate.send(r.core.fill(child, 1, q, q, 0));
  r.gate.send(r.core.order_report(child, q, q, 3));
  BOOST_TEST_REQUIRE(r.pump_until([&] { return r.session().applied == 3u; }));
  const auto readies_before = r.translated_count([](const cp::CoreInput &i) {
    const auto *f = std::get_if<cp::SessionFact>(&i);
    return f && f->kind == cp::PortSessionFactKind::ready;
  });
  r.gate.peer.close_connection();
  BOOST_TEST_REQUIRE(r.pump_until([&] { return !r.session().ready; }));
  BOOST_TEST((r.gate.client->session_state(0) != gw::SessionState::ready_new));
  // The client reconnects; Connect advertises the core-applied cursor.
  const auto connect = r.gate.handshake(2, 3);
  BOOST_TEST(connect.last_report_applied == 3u);
  BOOST_TEST_REQUIRE(
      r.pump_until([&] { return r.gate.client->session_state(0) == gw::SessionState::ready_new; }));
  BOOST_TEST(r.session().ready);
  BOOST_TEST(r.translated_count([](const cp::CoreInput &i) {
    const auto *f = std::get_if<cp::SessionFact>(&i);
    return f && f->kind == cp::PortSessionFactKind::ready;
  }) == readies_before + 1);
  // New orders flow again on the resumed incarnation.
  const auto next = r.authorize_child();
  const auto command = r.gate.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == next.bytes()));
  BOOST_TEST(r.gate.stop().retired);
}
