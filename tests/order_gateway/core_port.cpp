// Core gateway-port adapter tests: activation/permit binding, revocation ordering, fence
// dispositions and fact translation, on the real reactor against the scripted peer.
//
// Purpose
//   Check the obligations the core-oms GatewayPort places on the transport:
//     * one activation → one attempt whose frame carries exactly the authorized child;
//     * the core permit is claimed before the first byte; a revoked or mismatched permit
//       never sends and is reported REJECTED_BEFORE_SEND / REVOKED_UNCLAIMED;
//     * a fence acknowledgement carries one disposition per affected activation, under
//       the core's generation, with FULL for a completed frame;
//     * activations planned before a fence (older token generation) are stale;
//     * different tokens of one parent never share (and so never loosen) a view slot;
//     * shared-account scalar recovery is refused at the port.
//
// Test double
//   `PermitTableDouble` is a test-only reimplementation of the core's permit word
//   protocol (generation<<3 | state, single compare-exchange claim/revoke), written from
//   the core contract's documented semantics; it is not the core's code. The real table
//   and the real core runtime are exercised through integration/core_gateway_port.hpp by
//   the order-gateway-core-integration suite.
#define BOOST_TEST_MODULE AtlasOrderGatewayCorePort
#include <boost/test/included/unit_test.hpp>
// The included Boost.Test implementation comes first; the harness uses its macros.
#include "harness.hpp"
#include <atlas/order_gateway/core_port.hpp>

using namespace atlas;
using namespace atlas::order_gateway;
using namespace atlas::order_gateway::core_port;
using test::Harness;
using test::Millis;
using test::now_ns;
using Lifecycle = wire::GatewayLifecycleCode;

namespace {

// Test-only per-activation permit table with the core's word protocol.
class PermitTableDouble {
public:
  enum State : std::uint64_t { free = 0, enabled = 1, claimed = 2, revoked = 3, retired = 4 };
  struct Permit {
    std::uint32_t slot{};
    std::uint64_t generation{};
  };
  // Publish ENABLED for a fresh generation of a free slot (core role).
  Permit publish(const ContentHash &digest) {
    for (std::uint32_t i = 0; i < kSlots; ++i) {
      auto word = words_[i].load();
      if ((word & 7u) != free && (word & 7u) != retired)
        continue;
      digests_[i] = digest;
      const auto generation = (word >> 3) + 1;
      words_[i].store(generation << 3 | enabled, std::memory_order_release);
      return {i, generation};
    }
    throw std::runtime_error("permit double exhausted");
  }
  // Reactor role: ENABLED→CLAIMED for exactly this generation and digest.
  bool claim(Permit p, const ContentHash &digest) noexcept {
    auto expected = p.generation << 3 | enabled;
    if (p.slot >= kSlots || words_[p.slot].load(std::memory_order_acquire) != expected ||
        digests_[p.slot] != digest)
      return false;
    return words_[p.slot].compare_exchange_strong(expected, p.generation << 3 | claimed);
  }
  // Core role: ENABLED→REVOKED; true if the revocation won.
  bool revoke(Permit p) {
    auto expected = p.generation << 3 | enabled;
    return words_[p.slot].compare_exchange_strong(expected, p.generation << 3 | revoked);
  }
  State state(Permit p) const { return static_cast<State>(words_[p.slot].load() & 7u); }

private:
  static constexpr std::uint32_t kSlots = 16;
  std::array<std::atomic<std::uint64_t>, kSlots> words_{};
  std::array<ContentHash, kSlots> digests_{};
};

// Adapter + harness + permit table for one session.
struct PortHarness {
  PermitTableDouble table;
  PermitTableClaimer<PermitTableDouble> claimer{table};
  Harness h{{}, 0, &claimer};
  CorePortAdapter adapter{*h.client, *h.settings, [] { return now_ns(); }};
  std::vector<CoreInput> inputs;
  std::uint64_t counter = 0;

  // A committed activation for a fresh child of `parent` with a published permit.
  std::pair<Activation, PermitTableDouble::Permit> activation(std::uint64_t parent,
                                                              std::uint64_t reservation = 1) {
    auto request = h.request();
    Activation a;
    a.activation = test::id(880000 + ++counter);
    a.parent = test::typed<ParentId>(test::id(770000 + parent));
    a.child = test::typed<ChildId>(request.order.child_id);
    a.token = request.token;
    a.token.reservation = test::typed<ReservationId>(test::id(660000 + reservation));
    a.token_digest = sha256("token-" + std::to_string(counter));
    a.not_after_ns = now_ns() + 2'000'000'000;
    a.session = h.session().key;
    a.endpoint = h.session().endpoint;
    a.request = test::id(990000 + counter);
    a.order = request.order;
    const auto permit = table.publish(a.token_digest);
    a.permit_slot = permit.slot;
    a.permit_generation = permit.generation;
    return {a, permit};
  }
  // Pump client events through the adapter until `match` holds for a translated input.
  template <class T>
  std::optional<T> wait_input(const std::function<bool(const T &)> &match,
                              Millis timeout = Millis(3000)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      ClientEvent e;
      if (!h.client->try_pop_event(e, now_ns())) {
        std::this_thread::sleep_for(Millis(1));
        continue;
      }
      h.events.push_back(e);
      std::vector<CoreInput> out;
      adapter.translate(e, out);
      for (auto &input : out) {
        inputs.push_back(input);
        if (const auto *value = std::get_if<T>(&input); value && match(*value))
          return *value;
      }
    }
    return std::nullopt;
  }
  // Fence request mirror for the harness's run.
  Fence fence(std::uint64_t generation, PortFenceScope scope, std::vector<ActivationKey> affected) {
    Fence f;
    f.run = test::typed<RunId>(h.settings->run_id);
    f.boot = test::typed<BootId>(h.settings->boot_id);
    f.generation = generation;
    f.scope = scope;
    f.affected = std::move(affected);
    f.deadline_ns = now_ns() + 2'000'000'000;
    return f;
  }
};

} // namespace

BOOST_AUTO_TEST_CASE(activation_claims_the_core_permit_then_sends_exactly_that_child) {
  PortHarness p;
  p.h.establish();
  auto [a, permit] = p.activation(1);
  BOOST_TEST_REQUIRE((p.adapter.try_activate(a) == PortResult::accepted_to_lane));
  // The same activation is never accepted twice.
  BOOST_TEST((p.adapter.try_activate(a) == PortResult::invalid));
  const auto command = p.h.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == a.child.bytes()));
  const auto observed = p.wait_input<TransportObserved>([&](const TransportObserved &t) {
    return t.activation == a.activation &&
           t.outcome.kind == contracts::TransportOutcomeKind::frame_submitted;
  });
  BOOST_TEST_REQUIRE(observed.has_value());
  BOOST_TEST((observed->attempt.id.bytes() == a.activation)); // attempt identity == activation
  BOOST_TEST((p.table.state(permit) == PermitTableDouble::claimed));
  BOOST_TEST(p.adapter.live_activations() == 0u);
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(revoked_permit_never_sends_and_fences_as_revoked_unclaimed) {
  PortHarness p;
  p.h.establish();
  auto [a, permit] = p.activation(1);
  // The core's fence revoked the permit before the reactor reached the child.
  BOOST_TEST_REQUIRE(p.table.revoke(permit));
  BOOST_TEST_REQUIRE((p.adapter.try_activate(a) == PortResult::accepted_to_lane));
  const auto unsent = p.wait_input<TransportObserved>(
      [&](const TransportObserved &t) { return t.activation == a.activation; });
  BOOST_TEST_REQUIRE(unsent.has_value());
  BOOST_TEST((unsent->outcome.kind == contracts::TransportOutcomeKind::rejected_before_send));
  BOOST_TEST(!unsent->outcome.successful_range.has_value());
  BOOST_TEST(!p.h.read_command(Millis(300)).has_value()); // not one byte of it
  BOOST_TEST((p.table.state(permit) == PermitTableDouble::revoked));
  auto fence = p.fence(1, PortFenceScope::parent, {a.activation});
  fence.parent = a.parent;
  BOOST_TEST_REQUIRE((p.adapter.request_fence(fence) == PortResult::accepted_to_lane));
  const auto ack = p.wait_input<FenceAck>([](const FenceAck &) { return true; });
  BOOST_TEST_REQUIRE(ack.has_value());
  BOOST_TEST(ack->base.generation == 1u);
  BOOST_TEST_REQUIRE(ack->dispositions.size() == 1u);
  BOOST_TEST((ack->dispositions[0].activation == a.activation));
  BOOST_TEST((ack->dispositions[0].disposition == PortDisposition::revoked_unclaimed));
  BOOST_TEST(p.adapter.pending_fences() == 0u);
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(fence_after_a_completed_frame_reports_full_under_the_core_generation) {
  PortHarness p;
  p.h.establish();
  auto [a, permit] = p.activation(2);
  BOOST_TEST_REQUIRE((p.adapter.try_activate(a) == PortResult::accepted_to_lane));
  BOOST_TEST_REQUIRE(p.h.read_command().has_value());
  BOOST_TEST_REQUIRE(p.wait_input<TransportObserved>([&](const TransportObserved &t) {
                        return t.activation == a.activation;
                      }).has_value());
  // The core revoke now finds the permit claimed: the ACK must list it as started.
  BOOST_TEST(!p.table.revoke(permit));
  auto fence = p.fence(7, PortFenceScope::parent, {a.activation});
  fence.parent = a.parent;
  BOOST_TEST_REQUIRE((p.adapter.request_fence(fence) == PortResult::accepted_to_lane));
  const auto ack = p.wait_input<FenceAck>([](const FenceAck &) { return true; });
  BOOST_TEST_REQUIRE(ack.has_value());
  BOOST_TEST(ack->base.generation == 7u);
  BOOST_TEST((ack->scope == PortFenceScope::parent));
  BOOST_TEST_REQUIRE(ack->dispositions.size() == 1u);
  BOOST_TEST((ack->dispositions[0].disposition == PortDisposition::full));
  // The activation had already settled, so it contributes no in-flight scope: its
  // observed final outcome is the exact disposition.
  BOOST_TEST(p.adapter.live_activations() == 0u);
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(digest_mismatch_refuses_the_claim) {
  PortHarness p;
  p.h.establish();
  auto [a, permit] = p.activation(1);
  a.token_digest = sha256("a different committed token");
  BOOST_TEST_REQUIRE((p.adapter.try_activate(a) == PortResult::accepted_to_lane));
  const auto unsent = p.wait_input<TransportObserved>(
      [&](const TransportObserved &t) { return t.activation == a.activation; });
  BOOST_TEST_REQUIRE(unsent.has_value());
  BOOST_TEST((unsent->outcome.kind == contracts::TransportOutcomeKind::rejected_before_send));
  BOOST_TEST((p.table.state(permit) == PermitTableDouble::enabled)); // never claimed
  BOOST_TEST(!p.h.read_command(Millis(300)).has_value());
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(activation_planned_before_a_fence_is_stale) {
  PortHarness p;
  p.h.establish();
  auto run_fence = p.fence(3, PortFenceScope::run, {});
  BOOST_TEST_REQUIRE((p.adapter.request_fence(run_fence) == PortResult::accepted_to_lane));
  BOOST_TEST_REQUIRE(p.wait_input<FenceAck>([](const FenceAck &) { return true; }).has_value());
  auto [old_plan, old_permit] = p.activation(1);
  old_plan.token.dispatch_fence_generation = 2;
  BOOST_TEST((p.adapter.try_activate(old_plan) == PortResult::stale));
  // Planned after the fence: the run scope reopens for it, and only for its slot.
  auto [fresh, fresh_permit] = p.activation(1);
  fresh.token.dispatch_fence_generation = 3;
  BOOST_TEST_REQUIRE((p.adapter.try_activate(fresh) == PortResult::accepted_to_lane));
  const auto command = p.h.read_command();
  BOOST_TEST_REQUIRE(command.has_value());
  BOOST_TEST((std::get<wire::NewOrder>(command->payload).child_id == fresh.child.bytes()));
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(different_tokens_of_one_parent_use_distinct_slots) {
  PortHarness p;
  p.h.establish();
  auto [first, first_permit] = p.activation(4, 1);
  auto [second, second_permit] = p.activation(4, 2); // same parent, new reservation
  BOOST_TEST_REQUIRE((p.adapter.try_activate(first) == PortResult::accepted_to_lane));
  BOOST_TEST_REQUIRE((p.adapter.try_activate(second) == PortResult::accepted_to_lane));
  const auto first_slot = p.adapter.parent_slot_of(first.activation);
  const auto second_slot = p.adapter.parent_slot_of(second.activation);
  if (first_slot && second_slot)
    BOOST_TEST(*first_slot != *second_slot);
  // Both send: neither token was loosened or overwritten to fit the other.
  std::set<wire::Id> children;
  for (int k = 0; k < 2; ++k) {
    const auto command = p.h.read_command();
    BOOST_TEST_REQUIRE(command.has_value());
    children.insert(std::get<wire::NewOrder>(command->payload).child_id);
  }
  BOOST_TEST(children.count(first.child.bytes()) == 1u);
  BOOST_TEST(children.count(second.child.bytes()) == 1u);
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(session_facts_and_reports_translate_in_order) {
  PortHarness p;
  BOOST_TEST_REQUIRE(p.h.client->start_sessions(now_ns()));
  p.h.handshake(1);
  // Reconciliation complete is the gateway's half of readiness: it becomes the core's
  // SessionFactV1{ready} at the delivered cursor (nothing delivered yet).
  const auto ready = p.wait_input<SessionFact>(
      [](const SessionFact &f) { return f.kind == PortSessionFactKind::ready; });
  BOOST_TEST_REQUIRE(ready.has_value());
  BOOST_TEST(ready->latest_report_seq == 0u);
  BOOST_TEST((p.h.client->session_state(0) != SessionState::ready_new));
  // The core's answer: a resume control, executed as authorize_resume. A second resume
  // for the same incarnation is stale (the reducer no longer waits for it).
  Control resume;
  resume.kind = PortControlKind::resume;
  resume.request = test::id(5150);
  resume.session = p.h.session().key;
  BOOST_TEST((p.adapter.try_control(resume) == PortResult::accepted_to_lane));
  BOOST_TEST((p.h.client->session_state(0) == SessionState::ready_new));
  BOOST_TEST((p.adapter.try_control(resume) == PortResult::stale));
  // READY_NEW itself produces no further core input.
  BOOST_TEST(!p.wait_input<SessionFact>([](const SessionFact &) { return true; }, Millis(200)));
  // Report 1 is the complete received frame (header included) with its exact hash; the
  // coverage proof names the delivery cursor before it.
  p.h.send(test::report(1, test::id(4242), Lifecycle::accepted_value));
  const auto report = p.wait_input<GatewayInput>([](const GatewayInput &) { return true; });
  BOOST_TEST_REQUIRE(report.has_value());
  BOOST_TEST(report->report_seq == 1u);
  BOOST_TEST_REQUIRE(report->previous_report_seq.has_value());
  BOOST_TEST(*report->previous_report_seq == 0u);
  const auto decoded = test::decode(report->frame);
  BOOST_TEST(decoded.wire_sequence == 1u);
  BOOST_TEST((decoded.run_id == p.h.settings->run_id));
  const auto raw = std::find_if(p.h.events.begin(), p.h.events.end(), [](const ClientEvent &e) {
    return e.kind == ClientEventKind::frame_observed && !e.raw.empty() &&
           test::decode(e.raw).wire_sequence == 1u;
  });
  BOOST_TEST_REQUIRE((raw != p.h.events.end()));
  BOOST_TEST((report->frame == raw->raw)); // byte-for-byte what the peer sent
  BOOST_TEST((report->frame_hash ==
              sha256(std::string_view(reinterpret_cast<const char *>(report->frame.data()),
                                      report->frame.size()))));
  // The core owns no replay on this boundary: a core replay control is refused.
  Control replay;
  replay.kind = PortControlKind::replay;
  replay.request = test::id(5151);
  replay.session = p.h.session().key;
  replay.first_report = replay.last_report = 1;
  BOOST_TEST((p.adapter.try_control(replay) == PortResult::invalid));
  BOOST_TEST(p.h.stop().retired);
}

BOOST_AUTO_TEST_CASE(shared_account_scalar_recovery_is_refused_at_the_port) {
  auto input = test::binding({1, 2});
  input.segments[1].expected_account = input.segments[0].expected_account;
  auto settings = std::make_shared<ClientSettings>(test::admitted(input));
  engine_io::EngineIoHost host; // never started: nothing may reach a socket
  auto client = std::move(Client::create(settings, host, 41).value());
  CorePortAdapter adapter(*client, *settings, [] { return now_ns(); });
  Control control;
  control.kind = PortControlKind::account_recovery;
  control.request = test::id(31337);
  control.session = settings->sessions[0].key;
  BOOST_TEST((adapter.try_control(control) == PortResult::invalid));
}
