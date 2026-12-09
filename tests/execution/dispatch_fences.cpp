// core-dispatch-fences: per-activation permit linearization (threaded claim/revoke
// race), withdrawal of undelivered activations, fence ACK commitment (stale,
// incomplete, unclaimed, claimed), transport certainty (zero bytes vs possibly sent),
// session disconnect, cancel/fill races and outbox back-pressure (core-oms spec §9,
// §10). The gateway is a recording double; the reactor's claim is simulated through
// the shared permit table, so no gateway transport behavior is claimed here.
#define BOOST_TEST_MODULE core_dispatch_fences
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"
#include <atomic>
#include <thread>

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
// Committed fence rows that are still waiting for an ACK.
std::vector<FenceRequestV1> open_fences(const Harness &h) {
  std::vector<FenceRequestV1> open;
  for (const auto &[generation, row] : h.state().fences)
    if (row.state == FenceState::requested)
      open.push_back(row.request);
  return open;
}
// ACK a fence with the same disposition for every affected activation.
CoreDecision ack(Harness &h, const FenceRequestV1 &request, SendDisposition disposition,
                 std::size_t keep = SIZE_MAX) {
  FenceAckV1 a;
  a.base.run = request.run;
  a.base.boot = request.boot;
  a.base.generation = request.generation;
  a.scope = request.scope;
  for (std::size_t i = 0; i < request.affected.size() && i < keep; ++i)
    a.dispositions.push_back({request.affected[i], disposition});
  return h.apply(a, Producer::io_safety);
}
// Transport outcome for the child's single attempt over bytes [0, 100).
TransportObserved transport(const Harness &h, const ChildId &child, c::TransportOutcomeKind kind) {
  TransportObserved t;
  t.activation = h.child(child).activation;
  t.attempt.id = make_id<c::AttemptId>(0xA1, 1);
  t.attempt.child = child;
  t.attempt.session = h.session;
  t.attempt.connection = must(ConnectionIncarnation::make(1));
  t.attempt.intended_begin = 0;
  t.attempt.intended_end = 100;
  t.outcome.attempt = t.attempt.id;
  t.outcome.kind = kind;
  if (kind == c::TransportOutcomeKind::partial_possibly_sent)
    t.outcome.successful_range = std::pair<std::uint64_t, std::uint64_t>{0, 40};
  if (kind == c::TransportOutcomeKind::frame_submitted)
    t.outcome.successful_range = std::pair<std::uint64_t, std::uint64_t>{0, 100};
  t.outcome.byte_cursor = t.outcome.successful_range ? t.outcome.successful_range->second : 0;
  return t;
}
} // namespace

// Claim and revoke linearize on one CAS: exactly one wins, and the revoke result says
// which (repeated across threads to exercise interleavings).
BOOST_AUTO_TEST_CASE(permit_claim_revoke_race) {
  auto table = std::make_unique<ActivationPermitTable<4>>();
  auto digest = sha256("activation");
  std::size_t claims = 0, revokes = 0;
  for (int i = 0; i < 2000; ++i) {
    auto permit = table->publish(digest);
    BOOST_REQUIRE(permit.has_value());
    std::atomic<bool> go{false};
    bool claimed = false;
    RevokeResult revoked{};
    std::thread reactor([&] {
      while (!go.load(std::memory_order_acquire)) {
      }
      claimed = table->claim(*permit, digest);
    });
    std::thread core([&] {
      while (!go.load(std::memory_order_acquire)) {
      }
      revoked = table->revoke(*permit);
    });
    go.store(true, std::memory_order_release);
    reactor.join();
    core.join();
    // Exactly one of the two transitions took effect.
    BOOST_TEST(claimed == (revoked == RevokeResult::already_claimed));
    BOOST_TEST(!claimed == (revoked == RevokeResult::revoked_unclaimed));
    claims += claimed;
    revokes += !claimed;
    BOOST_TEST(table->retire(*permit));
  }
  BOOST_TEST(claims + revokes == 2000u);
  // A stale generation can neither be claimed nor revoked, and a wrong digest never claims.
  auto permit = table->publish(digest);
  BOOST_TEST(!table->claim(*permit, sha256("other")));
  auto stale = *permit;
  ++stale.generation;
  BOOST_TEST(!table->claim(stale, digest));
  BOOST_TEST(static_cast<int>(table->revoke(stale)) ==
             static_cast<int>(RevokeResult::retired_or_stale));
}

// A committed activation still in the outbox (lane full) never left the core: a pause
// withdraws it with proof of zero bytes and releases its commitment atomically.
BOOST_AUTO_TEST_CASE(undelivered_activation_withdrawn_on_fence) {
  Harness h;
  h.gateway.activate_result = OutboxResult::full;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  BOOST_TEST(h.gateway.activations.empty());
  BOOST_TEST(static_cast<int>(h.state().activations.at(h.child(child).activation).state) ==
             static_cast<int>(ActivationState::committed));
  BOOST_TEST(h.control(c::CoreOperation::pause_parent, id).code == "PAUSE_REQUESTED");
  const auto &ch = h.child(child);
  BOOST_TEST(static_cast<int>(ch.lifecycle) == static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(ch.certainty) == static_cast<int>(c::ExecutionCertainty::not_sent));
  BOOST_TEST(ch.unresolved == 0);
  BOOST_TEST(open_fences(h).empty());
  // Nothing remains to be delivered for the withdrawn activation.
  for (const auto &e : h.state().outbox)
    BOOST_TEST(!std::holds_alternative<ActivationEnvelopeV1>(e.body));
  h.gateway.activate_result = OutboxResult::accepted_to_lane;
  h.runtime->retry_outbox(h.now);
  BOOST_TEST(h.gateway.activations.empty());
}

// Delivered activation: a fence revokes the permit; stale and incomplete ACKs never
// clear it; an exact unclaimed ACK withdraws the child and completes the pause.
BOOST_AUTO_TEST_CASE(fence_ack_rules) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  const auto activation = h.state().activations.at(h.child(child).activation);
  BOOST_TEST(activation.permit_published);
  PermitTable::Permit permit{activation.permit_slot, activation.permit_generation};
  BOOST_TEST(static_cast<int>(h.permits->state(permit)) == static_cast<int>(PermitState::enabled));
  h.control(c::CoreOperation::pause_parent, id);
  BOOST_TEST(static_cast<int>(h.permits->state(permit)) == static_cast<int>(PermitState::revoked));
  auto fences = open_fences(h);
  BOOST_REQUIRE(fences.size() == 1u);
  BOOST_TEST(fences[0].affected.size() == 1u);
  BOOST_TEST(h.gateway.fences.size() == 1u);
  auto stale = fences[0];
  stale.generation += 7;
  BOOST_TEST(ack(h, stale, SendDisposition::revoked_unclaimed).code == "STALE_FENCE_ACK");
  BOOST_TEST(ack(h, fences[0], SendDisposition::revoked_unclaimed, 0).code ==
             "INCOMPLETE_FENCE_ACK");
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::pause_requested));
  ack(h, fences[0], SendDisposition::revoked_unclaimed);
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).unresolved == 0);
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::paused));
  BOOST_TEST(ack(h, fences[0], SendDisposition::revoked_unclaimed).code == "DUPLICATE_FENCE_ACK");
  // The retired activation's permit is retired so its slot can be reused.
  BOOST_TEST(static_cast<int>(h.permits->state(permit)) == static_cast<int>(PermitState::retired));
}

// A permit the reactor claimed before revocation is possibly started: the child stays
// UNKNOWN with its full hold and a cancel is requested; nothing is released.
BOOST_AUTO_TEST_CASE(claimed_before_fence_stays_unknown) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  const auto &activation = h.state().activations.at(h.child(child).activation);
  BOOST_REQUIRE(
      h.permits->claim({activation.permit_slot, activation.permit_generation}, activation.digest));
  h.control(c::CoreOperation::pause_parent, id);
  BOOST_TEST(static_cast<int>(h.child(child).send) ==
             static_cast<int>(SendState::possibly_started));
  auto fences = open_fences(h);
  BOOST_REQUIRE(fences.size() == 1u);
  ack(h, fences[0], SendDisposition::unknown);
  const auto &ch = h.child(child);
  BOOST_TEST(static_cast<int>(ch.certainty) == static_cast<int>(c::ExecutionCertainty::unknown));
  BOOST_TEST(ch.unresolved == 5);
  BOOST_TEST(static_cast<int>(ch.cancellation) == static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::pause_requested));
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::unknown_child));
  BOOST_TEST(static_cast<int>(h.gateway.controls.back().kind) ==
             static_cast<int>(ControlKind::cancel));
}

// Transport outcomes: only certified zero bytes release; possible sends stay UNKNOWN.
BOOST_AUTO_TEST_CASE(transport_certainty) {
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.apply(transport(h, child, c::TransportOutcomeKind::zero_bytes_sent), Producer::io_safety);
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
               static_cast<int>(c::ChildLifecycle::terminal));
    BOOST_TEST(h.child(child).unresolved == 0);
    BOOST_TEST(*h.child(child).terminal_reason == "NOT_SENT:ZERO_BYTES_SENT");
  }
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.apply(transport(h, child, c::TransportOutcomeKind::partial_possibly_sent),
            Producer::io_safety);
    BOOST_TEST(static_cast<int>(h.child(child).certainty) ==
               static_cast<int>(c::ExecutionCertainty::unknown));
    BOOST_TEST(h.child(child).unresolved == 5);
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
               static_cast<int>(c::ChildLifecycle::submitted));
    // A later zero-byte claim for the same attempt cannot undo a possible send.
    h.report(h.order_report(child, 5, 0, 1));
    auto d =
        h.apply(transport(h, child, c::TransportOutcomeKind::zero_bytes_sent), Producer::io_safety);
    BOOST_TEST(d.code == "TRANSPORT_CONTRADICTS_REPORTS");
    BOOST_TEST(h.child(child).unresolved == 5);
  }
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    // Inconsistent ranges are refused as an ordered safety fault.
    auto bad = transport(h, child, c::TransportOutcomeKind::frame_submitted);
    bad.outcome.byte_cursor = 50;
    auto d = h.apply(bad, Producer::io_safety);
    BOOST_TEST(static_cast<int>(d.kind) == static_cast<int>(DecisionKind::fault));
    BOOST_TEST(h.state().account_fenced);
  }
}

// Disconnect makes possibly submitted children UNKNOWN, keeps every commitment and asks
// for status; readiness is transport readiness only.
BOOST_AUTO_TEST_CASE(session_disconnect) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  BOOST_TEST(static_cast<int>(h.child(child).certainty) ==
             static_cast<int>(c::ExecutionCertainty::known));
  h.apply(SessionFactV1{h.session, must(ConnectionIncarnation::make(1)),
                        SessionFactKind::disconnect, 0},
          Producer::io_safety);
  BOOST_TEST(static_cast<int>(h.child(child).certainty) ==
             static_cast<int>(c::ExecutionCertainty::unknown));
  BOOST_TEST(h.child(child).unresolved == 5);
  BOOST_TEST(static_cast<int>(h.gateway.controls.back().kind) ==
             static_cast<int>(ControlKind::status));
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::unknown_child));
  // Reconnect with a higher report count requests replay of the missing range.
  h.apply(SessionFactV1{h.session, must(ConnectionIncarnation::make(2)), SessionFactKind::ready, 4},
          Producer::io_safety);
  BOOST_TEST(static_cast<int>(h.gateway.controls.back().kind) ==
             static_cast<int>(ControlKind::replay));
  BOOST_TEST(h.gateway.controls.back().first_report == 2u);
  BOOST_TEST(h.gateway.controls.back().last_report == 4u);
}

// Cancel/fill race: fills ordered before the cancel confirmation post exactly once and
// the child terminalizes only with complete economics.
BOOST_AUTO_TEST_CASE(cancel_fill_race) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  auto cancels =
      std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(),
                    [](const ControlIntent &c) { return c.kind == ControlKind::cancel; });
  BOOST_TEST(cancels == 1);
  // A second cancel intent coalesces (one current cancel request per child).
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_TEST(std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(),
                           [](const ControlIntent &c) { return c.kind == ControlKind::cancel; }) ==
             1);
  // Fill arrives before the cancel confirmation, then terminal cancel-confirmed state.
  h.report(h.fill(child, 1, 2, 2, 3));
  h.report(h.order_report(child, 5, 2, 3, 4));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::confirmed));
  BOOST_TEST(h.parent(id).confirmed == q(2));
  BOOST_TEST(h.child(child).unresolved == 0);
}

// F3: an account fence reported by finance on a possibly-sent transport latch or on a
// terminal native-state release fences the account, like it already does for groups.
BOOST_AUTO_TEST_CASE(finance_account_fence_honored_on_transport_and_native_state) {
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.finance.account_fence_next[FinanceOpKind::apply_transport] = 1;
    h.apply(transport(h, child, c::TransportOutcomeKind::partial_possibly_sent),
            Producer::io_safety);
    BOOST_TEST(h.state().account_fenced);
    BOOST_TEST(h.state().account_fence_reasons.contains("FINANCE_ACCOUNT_FENCE"));
  }
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.report(h.order_report(child, 5, 0, 1));
    BOOST_TEST(!h.state().account_fenced);
    h.finance.account_fence_next[FinanceOpKind::apply_native_state] = 1;
    h.report(h.order_report(child, 5, 0, 3));
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
               static_cast<int>(c::ChildLifecycle::terminal));
    BOOST_TEST(h.state().account_fenced);
    BOOST_TEST(h.state().account_fence_reasons.contains("FINANCE_ACCOUNT_FENCE"));
  }
}
