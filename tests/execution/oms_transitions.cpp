// core-oms-transitions: parent admission, idempotency, parent controls (pause, cancel,
// resume, amend with ETag), deadline equality, child lifecycle from native reports and
// parent terminal outcomes (core-oms spec §4, §11.1). Uses test-only finance/gateway
// doubles: proves core behavior against the interfaces, not integrated behavior.
#define BOOST_TEST_MODULE core_oms_transitions
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

// Admission before RUNNING refuses and stores no idempotency entry (retryable 503).
BOOST_AUTO_TEST_CASE(admission_requires_running) {
  Harness h;
  auto d =
      h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, h.spec(5))});
  BOOST_TEST(d.code == "RUN_NOT_RUNNING");
  BOOST_TEST(h.state().idempotency.empty());
  BOOST_TEST(h.state().parents.empty());
}

// A created parent is ACTIVE, has a finance mapping and receives exactly one grant.
BOOST_AUTO_TEST_CASE(submit_creates_active_parent_with_grant) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  const auto &p = h.parent(id);
  BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::active));
  BOOST_REQUIRE(p.live_grant.has_value());
  const auto &g = h.state().grants.at(*p.live_grant)->grant;
  BOOST_TEST(g.amount.amount == q(5, 1));
  // Immediate schedule dispatches a planning job in the same commit.
  BOOST_TEST(p.live_job.has_value());
  auto outcomes = h.runtime->take_outcomes();
  BOOST_REQUIRE(!outcomes.empty());
  BOOST_TEST(outcomes.back().http_status == 201);
}

// Same key + same semantics returns the original outcome; changed semantics conflict.
BOOST_AUTO_TEST_CASE(idempotency_replay_and_conflict) {
  Harness h;
  h.start();
  auto spec = h.spec(5, c::ScheduleAlgorithm::immediate, "same");
  auto cmd = h.command(c::CoreOperation::submit_parent, std::nullopt, spec, "K1");
  auto first = h.apply(ApiCommandInput{cmd});
  BOOST_TEST(first.code == "CREATED");
  auto again = h.apply(ApiCommandInput{cmd});
  BOOST_TEST(again.code == "IDEMPOTENT_REPLAY");
  BOOST_TEST(static_cast<int>(again.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(h.state().parents.size() == 1u);
  auto changed = cmd;
  changed.semantic_digest = sha256("different");
  BOOST_TEST(h.apply(ApiCommandInput{changed}).code == "IDEMPOTENCY_CONFLICT");
  // A new key with the same instruction id is a business duplicate.
  auto dup = h.command(c::CoreOperation::submit_parent, std::nullopt, spec, "K2");
  BOOST_TEST(h.apply(ApiCommandInput{dup}).code == "DUPLICATE_INSTRUCTION");
}

// Validation refusals are exact codes and never create rows.
BOOST_AUTO_TEST_CASE(admission_validation) {
  Harness h;
  h.start();
  auto bad = h.spec(5);
  bad.schedule.deadline = h.at(h.now); // deadline equality is not in the future
  BOOST_TEST(h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, bad)})
                 .code == "SCHEDULE_WINDOW");
  auto tolerance = h.spec(5);
  tolerance.limits.residual_tolerance = {q(5, 1), h.basis};
  BOOST_TEST(
      h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, tolerance)})
          .code == "RESIDUAL_TOLERANCE");
  auto unrouted = h.spec(5);
  unrouted.allowed_instruments = {make_id<InstrumentId>(0x11, 99)};
  BOOST_TEST(
      h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, unrouted)})
          .code == "UNROUTED_INSTRUMENT");
  BOOST_TEST(h.state().parents.empty());
}

// Pause without live children reaches PAUSED in the same commit; resume reactivates.
BOOST_AUTO_TEST_CASE(pause_resume_without_children) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto d = h.control(c::CoreOperation::pause_parent, id);
  BOOST_TEST(d.code == "PAUSE_REQUESTED");
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::paused));
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  BOOST_TEST(!h.parent(id).live_job.has_value());
  // The old grant was returned exactly: amount == consumed + returned.
  const auto &g = h.state().grants.begin()->second->grant;
  BOOST_TEST(static_cast<int>(g.state) == static_cast<int>(c::GrantState::returned));
  BOOST_TEST(g.returned.amount == g.amount.amount);
  BOOST_TEST(h.control(c::CoreOperation::pause_parent, id).code == "ALREADY_PAUSING");
  BOOST_TEST(h.control(c::CoreOperation::resume_parent, id).code == "RESUMED");
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::active));
  BOOST_TEST(h.parent(id).live_grant.has_value());
}

// Resume at exactly the deadline refuses (equality forbids authorization).
BOOST_AUTO_TEST_CASE(resume_at_deadline_refuses) {
  Harness h;
  h.start();
  auto id = h.submit(h.spec(5));
  h.control(c::CoreOperation::pause_parent, id);
  h.now = h.parent(id).deadline_ns;
  BOOST_TEST(h.control(c::CoreOperation::resume_parent, id).code == "DEADLINE_REACHED");
}

// Cancel is monotone: no resume, no new grants, terminal CANCELLED_WITH_RESIDUAL.
BOOST_AUTO_TEST_CASE(cancel_is_monotone) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  BOOST_TEST(h.control(c::CoreOperation::cancel_parent, id).code == "CANCEL_REQUESTED");
  const auto &p = h.parent(id);
  BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::terminal));
  BOOST_REQUIRE(p.outcome.has_value());
  BOOST_TEST(static_cast<int>(*p.outcome) ==
             static_cast<int>(c::TerminalOutcome::cancelled_with_residual));
  BOOST_TEST(h.control(c::CoreOperation::resume_parent, id).code == "PARENT_NOT_PAUSED");
  BOOST_TEST(h.control(c::CoreOperation::cancel_parent, id).code == "PARENT_TERMINAL");
}

// PATCH requires PAUSED, exact If-Match, no expansion, target >= confirmed.
BOOST_AUTO_TEST_CASE(amend_requires_paused_and_etag) {
  Harness h;
  h.start();
  auto id = h.submit(h.spec(5));
  c::ParentAmendment amendment;
  amendment.target = c::ParentSpec{}.target;
  amendment.target->amount = q(8, 1);
  amendment.target->unit = h.basis;
  auto etag = h.parent(id).etag;
  auto patch = [&](std::optional<std::string> if_match) {
    return h.apply(ApiCommandInput{
        h.command(c::CoreOperation::amend_paused_parent, id, amendment, "", if_match)});
  };
  BOOST_TEST(patch(etag).code == "PARENT_NOT_PAUSED");
  h.control(c::CoreOperation::pause_parent, id);
  BOOST_TEST(patch(std::nullopt).code == "IF_MATCH_REQUIRED");
  BOOST_TEST(patch(std::string("\"stale\"")).code == "ETAG_MISMATCH");
  BOOST_TEST(patch(etag).code == "AMENDED");
  BOOST_TEST(h.parent(id).target == q(8, 1));
  BOOST_TEST(h.parent(id).etag != etag);
  BOOST_TEST(h.parent(id).configuration_version == 2u);
  amendment.target.reset();
  amendment.allowed_instruments = std::vector<InstrumentId>{make_id<InstrumentId>(0x11, 42)};
  BOOST_TEST(patch(h.parent(id).etag).code == "ALLOWED_SET_EXPANSION");
}

// A full wave: authorize, accept, fill completely -> child terminal, parent FILLED.
BOOST_AUTO_TEST_CASE(fill_to_completion) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  BOOST_TEST(h.child(child).original == 5);
  BOOST_TEST(h.child(child).unresolved == 5);
  BOOST_REQUIRE(!h.gateway.activations.empty());
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::queued));
  h.report(h.order_report(child, 5, 0, 1));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::working));
  h.report(h.fill(child, 1, 3, 3, 2));
  BOOST_TEST(h.child(child).historical == 3);
  BOOST_TEST(h.parent(id).confirmed == q(3, 1));
  BOOST_TEST(h.child(child).unresolved == 2);
  wire::Fence fence;
  fence.fence_id = make_id<c::FenceId>(0xF0, 1).bytes();
  fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  h.report(h.fill(child, 2, 2, 5, 0, fence));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).unresolved == 0);
  // Private terminal state alone never proves public depletion: the executed wave waits
  // for a committed public cut covering its publication fence.
  auto wave = *h.parent(id).open_wave;
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::active));
  // A cut on the same channel/epoch that does not reach the fence keeps the hold.
  auto cut = [](std::uint64_t packet) {
    return c::ChannelCut{ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(packet)),
                         0, 1};
  };
  h.market({h.candidate()}, {cut(9)});
  BOOST_TEST(h.parent(id).open_wave.has_value());
  h.market({h.candidate()}, {cut(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  const auto &p = h.parent(id);
  BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::terminal));
  BOOST_REQUIRE(p.outcome.has_value());
  BOOST_TEST(static_cast<int>(*p.outcome) == static_cast<int>(c::TerminalOutcome::filled));
  // Locks were released with the reconciled wave.
  BOOST_TEST(h.state().component_locks.empty());
}

// Terminal native state before its economic groups keeps the full commitment (R-03).
BOOST_AUTO_TEST_CASE(terminal_before_groups_holds_commitment) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 5, 3)); // terminal, filled 5, no groups yet
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) !=
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).unresolved == 5);
  BOOST_TEST(h.parent(id).confirmed == q(0, 1));
  h.report(h.fill(child, 1, 5, 5, 0));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).unresolved == 0);
  BOOST_TEST(h.parent(id).confirmed == q(5, 1));
}

// A new-order reject before any fill terminalizes the child and releases its hold.
BOOST_AUTO_TEST_CASE(new_order_reject_releases_child) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  wire::Reject reject;
  reject.request_id = h.child(child).new_order_request.bytes();
  reject.child_id = child.bytes();
  reject.reason = 7;
  h.report(reject);
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).unresolved == 0);
  BOOST_REQUIRE(h.child(child).terminal_reason.has_value());
  BOOST_TEST(h.child(child).terminal_reason->rfind("REJECTED", 0) == 0u);
}

// Parent deadline cancels live children; equality fires and nothing new is authorized.
BOOST_AUTO_TEST_CASE(deadline_revokes_and_terminates_without_children) {
  Harness h;
  h.start();
  auto id = h.submit(h.spec(5));
  h.now = h.parent(id).deadline_ns;
  for (const auto &fired : h.runtime->due_timers(h.now, 16))
    h.apply(fired, Producer::timer);
  const auto &p = h.parent(id);
  BOOST_TEST(p.deadline_passed);
  BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::terminal));
  BOOST_TEST(p.terminal_reason == "DEADLINE_REACHED");
}

namespace {
// P, U and G of one parent at the current committed root.
struct Pug {
  Rational p, u, g;
};
Pug pug(const Harness &h, const ParentId &id) {
  const auto &parent = h.parent(id);
  return {parent.confirmed, unresolved_progress(h.state(), parent),
          unspent_grant(h.state(), parent)};
}
void expect(const Harness &h, const ParentId &id, std::int64_t p, std::int64_t u, std::int64_t g,
            const char *step) {
  auto v = pug(h, id);
  BOOST_TEST_CONTEXT(step) {
    BOOST_TEST(v.p == q(p));
    BOOST_TEST(v.u == q(u));
    BOOST_TEST(v.g == q(g));
  }
}
wire::Fence fence10() {
  wire::Fence f;
  f.fence_id = make_id<c::FenceId>(0xF0, 10).bytes();
  f.watermarks.value.push_back({5, 1, 10, 0, 1});
  return f;
}
c::ChannelCut cut10() {
  return {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(10)), 0, 1};
}
} // namespace

// G-01 literal progress/grant fixture (spec §15.1): T=10, maximum_wave=6, 1 progress
// per contract. Expected values are the spec's table, not reducer output. The core
// derives grant release in the same commit as the triggering input, so step 1 is
// observed with step 0 and step 10 with step 9.
BOOST_AUTO_TEST_CASE(g01_literal_progress_and_grant) {
  Harness h;
  h.start();
  auto s = h.spec(10);
  s.schedule.maximum_wave = {q(6), h.basis};
  auto id = h.submit(s); // steps 0-1: ACTIVE, grant 6 AVAILABLE (no candidates yet)
  expect(h, id, 0, 0, 6, "step 1");
  auto first_grant = *h.parent(id).live_grant;
  BOOST_TEST(static_cast<int>(h.state().grants.at(first_grant)->grant.state) ==
             static_cast<int>(c::GrantState::available));
  auto prepares = h.finance.prepares;
  h.market({h.candidate()}); // step 2: job queued, grant IN_PLANNING, no reserve yet
  expect(h, id, 0, 0, 6, "step 2");
  BOOST_TEST(static_cast<int>(h.state().grants.at(first_grant)->grant.state) ==
             static_cast<int>(c::GrantState::in_planning));
  BOOST_TEST(h.finance.prepares == prepares);
  auto child = h.authorize(id, 4); // step 3
  expect(h, id, 0, 4, 0, "step 3");
  const auto &g = h.state().grants.at(first_grant)->grant;
  BOOST_TEST(g.consumed.amount == q(4));
  BOOST_TEST(g.returned.amount == q(2));
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 2, fence10())); // step 4
  expect(h, id, 2, 2, 0, "step 4");
  auto revision = h.state().finance->revision();
  BOOST_TEST(h.report(h.fill(child, 1, 2, 2, 2, fence10())).code ==
             "DUPLICATE_EXECUTION"); // step 5
  expect(h, id, 2, 2, 0, "step 5");
  BOOST_TEST(h.state().finance->revision() == revision);
  // Step 6: wave-lifetime repricing cancel, then cancel pending: no release.
  h.now += h.policy.wave_lifetime_ns;
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  h.report(h.order_report(child, 4, 2, 2, 3));
  expect(h, id, 2, 2, 0, "step 6");
  h.report(h.order_report(child, 4, 2, 3, 4)); // step 7: definitive cancel, cumulative 2
  expect(h, id, 2, 0, 0, "step 7");
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  auto wave = *h.parent(id).open_wave; // step 8: private resolved, public pending
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  expect(h, id, 2, 0, 0, "step 8");
  h.market({h.candidate()}, {cut10()}); // steps 9-10
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  expect(h, id, 2, 0, 6, "step 10");
  BOOST_TEST(*h.parent(id).live_grant != first_grant);
  BOOST_TEST(h.state().grants.at(first_grant)->grant.consumed.amount == q(4));
  BOOST_TEST(h.state().grants.at(first_grant)->grant.returned.amount == q(2));
}

// R-01 cancel versus fill (spec §15.2): Q=5 with an initial fill of 2; parent cancel and
// one more fill in both orders end P=3, U=0 and residual 2 after public reconciliation.
BOOST_AUTO_TEST_CASE(r01_cancel_versus_fill_orderings) {
  for (bool cancel_first : {true, false}) {
    BOOST_TEST_CONTEXT("cancel_first=" << cancel_first) {
      Harness h;
      h.start();
      h.market({h.candidate()});
      auto id = h.submit(h.spec(5));
      auto child = h.authorize(id, 5);
      h.report(h.order_report(child, 5, 0, 1));
      h.report(h.fill(child, 1, 2, 2, 3));
      if (cancel_first) {
        h.control(c::CoreOperation::cancel_parent, id);
        h.report(h.fill(child, 2, 1, 3, 2, fence10()));
      } else {
        h.report(h.fill(child, 2, 1, 3, 2, fence10()));
        h.control(c::CoreOperation::cancel_parent, id);
      }
      h.report(h.order_report(child, 5, 3, 3, 4));
      expect(h, id, 3, 0, 0, "terminal child");
      h.market({h.candidate()}, {cut10()});
      const auto &p = h.parent(id);
      BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::terminal));
      BOOST_REQUIRE(p.outcome.has_value());
      BOOST_TEST(static_cast<int>(*p.outcome) ==
                 static_cast<int>(c::TerminalOutcome::cancelled_with_residual));
      BOOST_TEST(exact(subtract(p.target, p.confirmed)) == q(2));
    }
  }
}
