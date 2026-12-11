// core-oms-transitions: parent admission, idempotency, parent controls (pause, cancel,
// resume, amend with ETag), deadline equality, child lifecycle from native reports and
// parent terminal outcomes (core-oms spec §4, §11.1). Uses test-only finance/gateway
// doubles: proves core behavior against the interfaces, not integrated behavior.
#define BOOST_TEST_MODULE core_oms_transitions
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"
#include <atlas/execution/projection.hpp>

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

// Review T7c F7: the ordinary terminal OrderReport that follows a complete fill is a new
// compatible fact, not a stale one. Before the fix the core classified it STALE_REPORT
// (a duplicate) and dropped its publication fence, so a wave whose fill group carried no
// fence stayed PRIVATE_RESOLVED_PUBLIC_PENDING forever with its source holds and locks.
// An older working report after terminal proof is still a verified no-op.
BOOST_AUTO_TEST_CASE(terminal_report_after_fill_is_applied_not_stale) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.report(h.fill(child, 1, 5, 5, 0)); // complete fill, no fence on the group
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  auto wave = *h.parent(id).open_wave;
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  // A late working report is old: duplicate, nothing changes.
  auto old = h.report(h.order_report(child, 5, 0, 2));
  BOOST_TEST(static_cast<int>(old.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(old.code == "STALE_REPORT");
  // The definitive terminal report with the publication fence.
  auto terminal = h.order_report(child, 5, 5, 3);
  wire::Fence fence;
  fence.fence_id = make_id<c::FenceId>(0xF0, 3).bytes();
  fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  terminal.publication_fence = fence;
  auto applied = h.report(terminal);
  BOOST_TEST(static_cast<int>(applied.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(applied.code == "TERMINAL_REPORT_CONFIRMED");
  BOOST_TEST(h.state().waves.at(wave)->required_fence.size() == 1u);
  // Lifecycle and quantities are unchanged by the confirmation.
  BOOST_TEST(h.child(child).historical == 5);
  BOOST_TEST(h.child(child).unresolved == 0);
  BOOST_TEST(h.parent(id).confirmed == q(5, 1));
  // The fence it carried now reconciles the wave once the public cut covers it.
  h.market({h.candidate()}, {c::ChannelCut{ChannelId(5), must(ChannelEpoch::make(1)),
                                           must(PacketSeq::make(10)), 0, 1}});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().component_locks.empty());
}

// T10b item 3: terminal confirmations are emitted only when they change something. A
// status response restating the same terminal state under a new report sequence is a
// benign duplicate without a second child.report event; a terminal report stating less
// than the accounted history is an incompatible counter and quarantines (§5.1).
BOOST_AUTO_TEST_CASE(terminal_report_repeats_and_lower_counts) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.report(h.fill(child, 1, 5, 5, 0));
  BOOST_TEST(h.report(h.order_report(child, 5, 5, 3)).code == "TERMINAL_REPORT_CONFIRMED");
  const auto confirmations = [&] {
    return std::count_if(h.state().events.begin(), h.state().events.end(), [](const auto &e) {
      return e.kind == "child.report" && e.detail == "TERMINAL_CONFIRMED";
    });
  };
  BOOST_TEST(confirmations() == 1);
  auto repeat = h.report(h.order_report(child, 5, 5, 3));
  BOOST_TEST(static_cast<int>(repeat.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(repeat.code == "DUPLICATE_TERMINAL_REPORT");
  BOOST_TEST(confirmations() == 1);
  BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
  auto lower = h.report(h.order_report(child, 5, 4, 3));
  BOOST_TEST(static_cast<int>(lower.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(lower.code == "TERMINAL_HISTORY_CONFLICT");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  // Quantities never regress.
  BOOST_TEST(h.child(child).historical == 5);
  BOOST_TEST(h.parent(id).confirmed == q(5, 1));
}

// T10b item 3a: a child certified never sent (withdrawn with zero bytes) cannot have a
// venue report. A terminal report naming it (even with zero fills) is a conflicting
// fact: quarantine and session fence, never a confirmation (§5.1 last row).
BOOST_AUTO_TEST_CASE(report_for_not_sent_child_quarantines) {
  Harness h;
  h.gateway.activate_result = OutboxResult::full;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  BOOST_TEST(h.control(c::CoreOperation::pause_parent, id).code == "PAUSE_REQUESTED");
  BOOST_REQUIRE(static_cast<int>(h.child(child).certainty) ==
                static_cast<int>(c::ExecutionCertainty::not_sent));
  auto decision = h.report(h.order_report(child, 5, 0, 3));
  BOOST_TEST(static_cast<int>(decision.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(decision.code == "NOT_SENT_CHILD_REPORTED");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(h.child(child).historical == 0);
}

namespace {
// A one-channel publication fence at `packet` (channel 5, epoch 1).
wire::Fence fence_at(std::uint64_t packet, std::uint64_t counter) {
  wire::Fence f;
  f.fence_id = make_id<c::FenceId>(0xF1, counter).bytes();
  f.watermarks.value.push_back({5, 1, packet, 0, 1});
  return f;
}
// The committed public cut that covers `fence_at(packet)`.
c::ChannelCut cut_through(std::uint64_t packet) {
  return {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(packet)), 0, 1};
}
// A standalone type-14 PublicationFence for one child.
wire::PublicationFence fence_frame(const ChildId &child, std::uint64_t packet,
                                   std::uint64_t counter) {
  wire::PublicationFence f;
  f.child_id = child.bytes();
  f.terminal_report_seq = 1;
  f.fence = fence_at(packet, counter);
  return f;
}
// One parent whose single wave has three two-lot children on three constructions of
// the harness instrument (direct, recipe 7, recipe 8), each on its own source level.
struct ThreeChildWave {
  Harness h;
  ParentId parent;
  WaveId wave;
  std::vector<ChildId> children;
  ThreeChildWave() {
    h.start();
    auto direct = h.candidate(10, 100);
    auto recipe7 = h.candidate(10, 99);
    recipe7.kind = c::OpportunityKind::local_derived;
    recipe7.recipe = RecipeId(7);
    recipe7.recipe_version = 1;
    recipe7.composition_depth = 1;
    recipe7.conflict = make_id<ConflictId>(0x66, 7);
    auto recipe8 = recipe7;
    recipe8.recipe = RecipeId(8);
    recipe8.limit = {98, h.instrument};
    recipe8.consumption.front().key.price = {98, h.instrument};
    recipe8.conflict = make_id<ConflictId>(0x66, 8);
    h.market({direct, recipe7, recipe8});
    parent = h.submit(h.spec(6));
    auto job = h.take_job();
    if (!job || job->job.actions.size() != 3)
      throw std::runtime_error("expected one job over three constructions");
    auto env = h.result(*job, 2);
    env.result.selected.push_back({1, must(BundleCount::make(2))});
    env.result.selected.push_back({2, must(BundleCount::make(2))});
    if (h.apply(env, Producer::worker).code != "AUTHORIZED")
      throw std::runtime_error("three-child wave not authorized");
    children = h.parent(parent).children;
    wave = *h.parent(parent).open_wave;
  }
  c::WaveReconciliation state() { return h.state().waves.at(wave)->state; }
};
} // namespace

// T10b item 1 (review T7d, demo evidence release-f85a6c6/denomination): a multi-child
// wave reconciles only after EVERY executed child's fence is received and covered. Two
// children fenced at packet 10 and a covering cut no longer reconcile the wave while the
// third executed child's fence is still in flight; its later type-14 fence at packet 12
// keeps the holds until a cut covers 12. A repeat of that fence after reconciliation is
// a reported benign duplicate, not a silent no-op.
BOOST_AUTO_TEST_CASE(wave_waits_for_every_executed_child_fence) {
  ThreeChildWave t;
  auto &h = t.h;
  BOOST_REQUIRE(t.children.size() == 3u);
  h.report(h.fill(t.children[0], 1, 2, 2, 0, fence_at(10, 1)));
  h.report(h.fill(t.children[1], 2, 2, 2, 0, fence_at(10, 2)));
  h.report(h.fill(t.children[2], 3, 2, 2, 0)); // executed, fence not yet received
  for (const auto &child : t.children)
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
               static_cast<int>(c::ChildLifecycle::terminal));
  h.market({}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(t.state()) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_TEST(!h.state().component_locks.empty());
  BOOST_TEST(h.report(fence_frame(t.children[2], 12, 3)).code != "DUPLICATE_FENCE");
  BOOST_TEST(static_cast<int>(t.state()) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.market({}, {cut_through(12)});
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().component_locks.empty());
  auto late = h.report(fence_frame(t.children[2], 12, 4));
  BOOST_TEST(static_cast<int>(late.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(late.code == "LATE_FENCE_DUPLICATE");
  BOOST_TEST(std::any_of(h.state().events.begin(), h.state().events.end(), [](const auto &e) {
    return e.kind == "wave.late_fence" && e.detail == "DUPLICATE";
  }));
  BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
}

// T10b item 1: a child with zero execution needs no fence, so a wave whose other
// children are fenced and covered reconciles. A fence that later names the unexecuted
// child of the reconciled wave contradicts the released holds: it is reported and
// quarantines the session.
BOOST_AUTO_TEST_CASE(unexecuted_child_needs_no_fence) {
  ThreeChildWave t;
  auto &h = t.h;
  h.report(h.fill(t.children[0], 1, 2, 2, 0, fence_at(10, 1)));
  h.report(h.fill(t.children[1], 2, 2, 2, 0, fence_at(10, 2)));
  h.report(h.order_report(t.children[2], 2, 0, 3)); // IOC remainder cancelled, no fill
  BOOST_TEST(static_cast<int>(h.child(t.children[2]).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  h.market({}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::reconciled));
  auto late = h.report(fence_frame(t.children[2], 12, 3));
  BOOST_TEST(static_cast<int>(late.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(late.code == "LATE_FENCE_CONFLICT");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  bool reported = false;
  for (const auto &e : h.state().events)
    reported = reported || (e.kind == "wave.late_fence" && e.detail == "CONFLICT");
  BOOST_TEST(reported);
}

namespace {
// Fire every timer due at the harness's current time.
void fire_due(Harness &h) {
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
}
// Number of committed public events of `kind` with `detail`.
long events_of(Harness &h, const std::string &kind, const std::string &detail) {
  const auto &events = h.state().events;
  return std::count_if(events.begin(), events.end(),
                       [&](const auto &e) { return e.kind == kind && e.detail == detail; });
}
// The economic group of a single-fragment fill delivered as two fragments (the two
// halves of its bytes, each its own report).
std::pair<wire::ExecutionFragment, wire::ExecutionFragment>
split_fill(const wire::ExecutionFragment &whole) {
  auto first = whole, second = whole;
  const auto &bytes = whole.fragment.value;
  const auto half = static_cast<std::ptrdiff_t>(bytes.size() / 2);
  first.fragment.value.assign(bytes.begin(), bytes.begin() + half);
  second.fragment.value.assign(bytes.begin() + half, bytes.end());
  first.fragment_count = second.fragment_count = 2;
  second.fragment_index = 1;
  second.report_id[0] ^= 0x01;
  return {first, second};
}
} // namespace

// T10c item 1 (core-oms §5.3 reconcile timeout): a privately resolved wave whose
// executed child never delivered its fence does not stay PRIVATE_RESOLVED_PUBLIC_PENDING
// silently. At wave-lifetime expiry it becomes BLOCKED with reason FENCE_MISSING and a
// `wave.blocked` event; component locks and source holds stay held (never released by
// elapsed time), the parent keeps its reconciliation blocker and its projection shows
// WAVE_BLOCKED:FENCE_MISSING. The late fence plus a covering cut still reconciles it.
BOOST_AUTO_TEST_CASE(lifetime_expiry_blocks_unfenced_wave_and_keeps_holds) {
  ThreeChildWave t;
  auto &h = t.h;
  h.report(h.fill(t.children[0], 1, 2, 2, 0, fence_at(10, 1)));
  h.report(h.fill(t.children[1], 2, 2, 2, 0, fence_at(10, 2)));
  h.report(h.fill(t.children[2], 3, 2, 2, 0)); // executed, fence never received
  h.market({}, {cut_through(10)});
  BOOST_REQUIRE(static_cast<int>(t.state()) ==
                static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  const auto locks = h.state().component_locks.size();
  const auto holds = h.state().waves.at(t.wave)->holds.size();
  BOOST_REQUIRE(locks > 0u);
  h.now += h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::blocked));
  BOOST_TEST(h.state().waves.at(t.wave)->blocked_reason == "FENCE_MISSING");
  BOOST_TEST(events_of(h, "wave.blocked", "FENCE_MISSING") == 1);
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(h.state().waves.at(t.wave)->holds.size() == holds);
  BOOST_TEST((h.parent(t.parent).open_wave == std::optional<WaveId>{t.wave}));
  BOOST_TEST(h.parent(t.parent).blockers.contains(Blocker::reconciliation));
  BOOST_TEST(static_cast<int>(h.parent(t.parent).lifecycle) !=
             static_cast<int>(c::ParentLifecycle::terminal));
  auto row = project_parent(h.state(), h.policy, h.parent(t.parent));
  BOOST_TEST(row.reason == "WAVE_BLOCKED:FENCE_MISSING");
  BOOST_TEST(static_cast<int>(row.reconciliation) ==
             static_cast<int>(c::WaveReconciliation::blocked));
  // More elapsed time changes nothing: no timer is left to release anything.
  h.now += 10 * h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::blocked));
  BOOST_TEST(h.state().component_locks.size() == locks);
  // A fence still covers the wave and a covering cut reconciles it from BLOCKED.
  h.report(fence_frame(t.children[2], 12, 3));
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::blocked));
  h.market({}, {cut_through(12)});
  BOOST_TEST(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().waves.at(t.wave)->blocked_reason.empty());
  BOOST_TEST(h.state().component_locks.empty());
  BOOST_TEST(!h.parent(t.parent).open_wave.has_value());
}

// T10c item 1: fences received but never covered by committed public cuts block with
// FENCE_NOT_COVERED. While a child is still live the lifetime timer only cancels it
// and re-arms (the child escalation path owns that wave); the backstop then applies at
// the next expiry after private resolution.
BOOST_AUTO_TEST_CASE(lifetime_expiry_rearms_while_children_live) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 2, fence_at(10, 1)));
  h.now += h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
  BOOST_TEST(events_of(h, "wave.blocked", "FENCE_MISSING") +
                 events_of(h, "wave.blocked", "FENCE_NOT_COVERED") ==
             0);
  h.report(h.order_report(child, 4, 2, 3, 4)); // definitive cancel, cumulative 2
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.now += h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::blocked));
  BOOST_TEST(h.state().waves.at(wave)->blocked_reason == "FENCE_NOT_COVERED");
  BOOST_TEST(events_of(h, "wave.blocked", "FENCE_NOT_COVERED") == 1);
  BOOST_TEST(!h.state().component_locks.empty());
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
}

// T10c item 2: a fence on a non-terminal OrderReport covers that report's filled count
// only. An old working report (filled 1) arriving after a 2-lot group posted must not
// be credited with the whole history: the wave stays pending under a covering cut until
// a fence covering 2 arrives.
BOOST_AUTO_TEST_CASE(report_fence_credits_only_its_filled_count) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 2)); // no fence on the group
  auto old = h.order_report(child, 4, 1, 2);
  old.publication_fence = fence_at(10, 1);
  h.report(old);
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{1}));
  h.report(h.order_report(child, 4, 2, 3, 4)); // terminal, no fence
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_TEST(!h.state().component_locks.empty());
  h.report(fence_frame(child, 11, 2));
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{2}));
  h.market({h.candidate()}, {cut_through(11)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
}

// T10c item 5: several groups per child with the fence only on the early group. The
// fence covers the native cumulative through that group (1), not the later fills, so
// the wave waits for a fence covering the full history.
BOOST_AUTO_TEST_CASE(fence_on_early_group_does_not_cover_later_groups) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.fill(child, 1, 1, 1, 3, fence_at(10, 1)));
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{1}));
  h.report(h.fill(child, 2, 2, 3, 1));
  h.report(h.fill(child, 3, 1, 4, 0)); // complete fill: terminal, history 4
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.child(child).historical == 4);
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{1}));
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.report(fence_frame(child, 12, 2));
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{4}));
  h.market({h.candidate()}, {cut_through(12)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
}

// T10c item 5: a standalone fence arriving after the terminal report but while the
// child's only group is still a pending fragment covers the reported native cumulative
// (native 2 > historical 0). The wave cannot reconcile while the fragment is pending
// (even under a covering cut); completing the group (within the terminal bound, not a
// late execution) reconciles it with no further fence.
BOOST_AUTO_TEST_CASE(standalone_fence_with_pending_fragment_covers_native) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 2);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 2, 0, 1));
  auto [first, second] = split_fill(h.fill(child, 1, 2, 2, 0));
  h.report(first);
  BOOST_TEST(h.state().fragments.size() == 1u);
  h.report(h.order_report(child, 2, 2, 3)); // terminal before its group completes
  BOOST_TEST(h.child(child).historical == 0);
  auto fenced = h.report(fence_frame(child, 10, 1));
  BOOST_TEST(static_cast<int>(fenced.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{2}));
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) !=
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(!h.state().component_locks.empty());
  auto completed = h.report(second);
  BOOST_TEST(static_cast<int>(completed.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(h.state().fragments.empty());
  BOOST_TEST(h.child(child).historical == 2);
  BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(events_of(h, "wave.late_execution", "AFTER_TERMINAL") == 0);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
}

// T10c item 5: exact standalone-fence classifications. A repeat that adds nothing is
// DUPLICATE_FENCE (duplicate); a fence naming an unknown child, or a known child on a
// different session (here a new session epoch after reconnect), is a FENCE_UNKNOWN_CHILD
// no-op that credits nothing and freezes nothing.
BOOST_AUTO_TEST_CASE(standalone_fence_duplicate_and_unknown_codes) {
  Harness h;
  // Bind a second session epoch (the second instrument's route) so its frames are
  // sequenced; the policy is fixed at construction, so rebuild before anything applies.
  auto other = h.session;
  other.epoch = must(SessionEpoch::make(2));
  h.policy.routes.at(1).session = other;
  h.journal = std::make_unique<MemoryJournal>(h.policy.run, h.policy.host, h.policy.boot,
                                              h.policy.config_hash);
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            h.journal.get(), RuntimeMode::live);
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 2);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 2, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 0));
  auto first = h.report(fence_frame(child, 10, 1));
  BOOST_TEST(static_cast<int>(first.kind) == static_cast<int>(DecisionKind::committed));
  auto repeat = h.report(fence_frame(child, 10, 1));
  BOOST_TEST(static_cast<int>(repeat.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(repeat.code == "DUPLICATE_FENCE");
  auto unknown = h.report(fence_frame(make_id<ChildId>(0x7A, 999), 11, 2));
  BOOST_TEST(static_cast<int>(unknown.kind) == static_cast<int>(DecisionKind::noop));
  BOOST_TEST(unknown.code == "FENCE_UNKNOWN_CHILD");
  // The same child named on session epoch 2: not this child's session.
  h.apply(SessionFactV1{other, must(ConnectionIncarnation::make(1)), SessionFactKind::ready, 0},
          Producer::io_safety);
  wire::GatewayFrame frame;
  frame.run_id = h.policy.run.bytes();
  frame.session_epoch = 2;
  frame.wire_sequence = 1;
  frame.endpoint_id = other.endpoint.value();
  frame.payload = fence_frame(child, 11, 3);
  auto bytes = must(wire::encode(frame));
  auto hash = sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
  auto wrong = h.apply(GatewayInputV1{other, must(ConnectionIncarnation::make(1)), 1,
                                      std::move(bytes), hash, std::nullopt},
                       Producer::io_private);
  BOOST_TEST(static_cast<int>(wrong.kind) == static_cast<int>(DecisionKind::noop));
  BOOST_TEST(wrong.code == "FENCE_UNKNOWN_CHILD");
  BOOST_TEST(h.state().waves.at(wave)->required_fence.size() == 1u);
  BOOST_TEST(h.state().waves.at(wave)->required_fence.front().packet.value() == 10u);
  BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(!h.state().sessions.at(other)->frozen);
}

// T10c item 5: a status reply (terminal OrderReport) carrying a fence after the wave
// reconciled goes through the terminal-report path into the late-fence rule: a fence
// within the covered history is LATE_FENCE_DUPLICATE; the same reply for the reconciled
// wave's unexecuted child is LATE_FENCE_CONFLICT and quarantines.
BOOST_AUTO_TEST_CASE(late_fence_on_terminal_status_reply) {
  ThreeChildWave t;
  auto &h = t.h;
  h.report(h.fill(t.children[0], 1, 2, 2, 0, fence_at(10, 1)));
  h.report(h.fill(t.children[1], 2, 2, 2, 0, fence_at(10, 2)));
  h.report(h.order_report(t.children[2], 2, 0, 3)); // unexecuted, terminal
  h.market({}, {cut_through(10)});
  BOOST_REQUIRE(static_cast<int>(t.state()) == static_cast<int>(c::WaveReconciliation::reconciled));
  auto status = h.order_report(t.children[0], 2, 2, 3);
  status.publication_fence = fence_at(11, 3);
  auto duplicate = h.report(status);
  BOOST_TEST(static_cast<int>(duplicate.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(duplicate.code == "LATE_FENCE_DUPLICATE");
  BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
  auto unexecuted = h.order_report(t.children[2], 2, 0, 3);
  unexecuted.publication_fence = fence_at(11, 4);
  auto conflict = h.report(unexecuted);
  BOOST_TEST(static_cast<int>(conflict.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(conflict.code == "LATE_FENCE_CONFLICT");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(events_of(h, "wave.late_fence", "DUPLICATE") == 1);
  BOOST_TEST(events_of(h, "wave.late_fence", "CONFLICT") == 1);
}

// T10c item 5: a new execution group for a terminal child whose wave already reconciled
// (holds and locks released) is beyond the terminal history: it is posted (never
// dropped), then fails closed with a deficit, an account fence and a session quarantine
// (LATE_GROUP_AFTER_TERMINAL, event wave.late_execution AFTER_RECONCILED); its fence is
// not credited.
BOOST_AUTO_TEST_CASE(group_after_reconciled_terminal_child_fails_closed) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 2, fence_at(10, 1)));
  h.report(h.order_report(child, 4, 2, 3, 4)); // cancelled with cumulative 2
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_REQUIRE(!h.state().account_fenced);
  auto late = h.report(h.fill(child, 2, 1, 3, 0, fence_at(12, 2)));
  BOOST_TEST(static_cast<int>(late.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(late.code == "LATE_GROUP_AFTER_TERMINAL");
  BOOST_TEST(h.child(child).historical == 3); // posted, not dropped
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{2}));
  BOOST_TEST(h.parent(id).deficit);
  BOOST_TEST(h.state().account_fenced);
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(events_of(h, "wave.late_execution", "AFTER_RECONCILED") == 1);
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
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

namespace {
// Rebuild the harness runtime so it runs under `subscribed` public channels (the policy
// is fixed at construction; nothing has been applied yet).
void subscribe(Harness &h, std::vector<ChannelId> subscribed) {
  h.policy.public_channels = std::move(subscribed);
  h.journal = std::make_unique<MemoryJournal>(h.policy.run, h.policy.host, h.policy.boot,
                                              h.policy.config_hash);
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            h.journal.get(), RuntimeMode::live);
}
// One cut on `channel`/`epoch` at `packet` (event ordinal 1, as the fences below use).
c::ChannelCut cut_at(std::uint32_t channel, std::uint64_t epoch, std::uint64_t packet) {
  return c::ChannelCut{ChannelId(channel), must(ChannelEpoch::make(epoch)),
                       must(PacketSeq::make(packet)), 0, 1};
}
// Fill a five-lot wave whose last fill carries `fence`; returns the parent and its wave.
std::pair<ParentId, WaveId> filled_wave(Harness &h, const wire::Fence &fence) {
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.report(h.fill(child, 1, 5, 5, 0, fence));
  return {id, *h.parent(id).open_wave};
}
// A fence naming the LAB source channel 5 (epoch 1) and the native channel 7 (epoch 2),
// as the simulator's publication fence does.
wire::Fence two_channel_fence() {
  wire::Fence fence;
  fence.fence_id = make_id<c::FenceId>(0xF0, 2).bytes();
  fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  fence.watermarks.value.push_back({7, 2, 20, 0, 1});
  return fence;
}
c::WaveReconciliation wave_state(Harness &h, const WaveId &wave) {
  return h.state().waves.at(wave)->state;
}
} // namespace

// F1: only subscribed public channels are required. The receiver publishes cuts for the
// native channel 7 alone; covering it reconciles the wave and fills the parent even though
// the fence also names the LAB channel 5, which this engine never receives.
BOOST_AUTO_TEST_CASE(fence_requires_only_subscribed_channels) {
  Harness h;
  subscribe(h, {ChannelId(7)});
  auto [id, wave] = filled_wave(h, two_channel_fence());
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.market({h.candidate()}, {cut_at(7, 2, 19)}); // one packet short of the fence
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.market({h.candidate()}, {cut_at(7, 1, 25)}); // right channel, wrong epoch: not compared
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.market({h.candidate()}, {cut_at(7, 2, 20)});
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::terminal));
  BOOST_REQUIRE(h.parent(id).outcome.has_value());
  BOOST_TEST(static_cast<int>(*h.parent(id).outcome) ==
             static_cast<int>(c::TerminalOutcome::filled));
  BOOST_TEST(h.state().component_locks.empty());
}

// F1 fail-closed: a fence that names no subscribed channel never reconciles, whatever
// cuts arrive (including cuts covering its own unsubscribed channel).
BOOST_AUTO_TEST_CASE(fence_without_subscribed_channel_stays_pending) {
  Harness h;
  subscribe(h, {ChannelId(9)});
  auto [id, wave] = filled_wave(h, two_channel_fence());
  h.market({h.candidate()}, {cut_at(5, 1, 100), cut_at(7, 2, 100), cut_at(9, 1, 100)});
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::active));
  BOOST_TEST(!h.state().component_locks.empty());
}

// F1 legacy: with no subscribed set every watermark stays required, so covering only the
// native channel keeps the wave pending until the LAB channel is covered too.
BOOST_AUTO_TEST_CASE(fence_without_policy_requires_every_watermark) {
  Harness h;
  auto [id, wave] = filled_wave(h, two_channel_fence());
  h.market({h.candidate()}, {cut_at(7, 2, 20)});
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.market({h.candidate()}, {cut_at(5, 1, 10)});
  BOOST_TEST(static_cast<int>(wave_state(h, wave)) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::terminal));
}

// F2: one MarketUpdate that withdraws a target and carries its fresh candidate installs
// the fresh candidate (withdrawals apply first); a pure withdrawal still removes it.
BOOST_AUTO_TEST_CASE(combined_update_keeps_fresh_candidate) {
  Harness h;
  h.start();
  h.market({h.candidate(10, 100)});
  BOOST_REQUIRE(has_target_view(h.state(), h.instrument));
  auto fresh = h.candidate(4, 101);
  h.apply(MarketUpdate{{fresh}, {}, {h.instrument}, {}}, Producer::market);
  BOOST_REQUIRE(h.state().candidates.contains(candidate_key(fresh)));
  BOOST_TEST(h.state().candidates.at(candidate_key(fresh))->limit.coefficient == 101);
  BOOST_TEST(h.state().candidates.at(candidate_key(fresh))->maximum_bundles.value() == 4);
  // The same holds for a key-level withdrawal of the construction being replaced.
  auto again = h.candidate(3, 102);
  h.apply(MarketUpdate{{again}, {}, {}, {candidate_key(again)}}, Producer::market);
  BOOST_TEST(h.state().candidates.at(candidate_key(again))->limit.coefficient == 102);
  h.apply(MarketUpdate{{}, {}, {h.instrument}, {}}, Producer::market);
  BOOST_TEST(!has_target_view(h.state(), h.instrument));
}

// F7: an IOC wave that ends with no execution reconciles at once, but the parent gets no
// new grant (so no new child) until a market update changes the view of an allowed
// instrument; an unchanged market (cuts only) does not release it.
BOOST_AUTO_TEST_CASE(zero_fill_wave_waits_for_fresh_view) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.report(h.order_report(child, 5, 0, 3)); // IOC expired: terminal, nothing filled
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(!h.parent(id).open_wave.has_value());
  BOOST_TEST(h.parent(id).awaiting_fresh_view);
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  BOOST_TEST(!h.take_job().has_value());
  h.market({}, {cut_at(5, 1, 3)}); // public progress but no candidate change
  BOOST_TEST(h.parent(id).awaiting_fresh_view);
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  h.market({h.candidate(10, 99)}); // a changed view of the allowed instrument
  BOOST_TEST(!h.parent(id).awaiting_fresh_view);
  BOOST_TEST(h.parent(id).live_grant.has_value());
  BOOST_TEST(h.take_job().has_value());
}

// F6: the gate sums progress in the parent's exposure basis; a view whose delivered
// progress is expressed in another basis is refused before anything is authorized.
BOOST_AUTO_TEST_CASE(progress_basis_mismatch_refused) {
  Harness h;
  h.start();
  auto view = h.candidate();
  view.delivered_progress.unit = BasisId(h.basis.value() + 1);
  h.market({view});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_TEST(h.plan(*job, 2).code == "PROGRESS_BASIS_MISMATCH");
  BOOST_TEST(h.parent(id).children.empty());
}

namespace {
// Number of cancel controls the gateway double received for `child`.
long cancels_sent(const Harness &h, const ChildId &child) {
  return std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(), [&](const auto &c) {
    return c.kind == ControlKind::cancel && c.child == std::optional<ChildId>{child};
  });
}
// Number of status controls the gateway double received for `child`.
long statuses_sent(const Harness &h, const ChildId &child) {
  return std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(), [&](const auto &c) {
    return c.kind == ControlKind::status && c.child == std::optional<ChildId>{child};
  });
}
// Deliver the venue's reject of `child`'s current cancel request and check that the
// reject emitted a status ControlIntent carrying the child's new status request id.
void reject_current_cancel(Harness &h, const ChildId &child) {
  BOOST_REQUIRE(h.child(child).cancel_request.has_value());
  const auto statuses = statuses_sent(h, child);
  wire::Reject reject;
  reject.request_id = h.child(child).cancel_request->bytes();
  reject.child_id = child.bytes();
  reject.reason = 9;
  h.report(reject);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::rejected));
  BOOST_REQUIRE(statuses_sent(h, child) == statuses + 1);
  const auto &last = h.gateway.controls.back();
  BOOST_TEST(static_cast<int>(last.kind) == static_cast<int>(ControlKind::status));
  BOOST_TEST((last.child == std::optional<ChildId>{child}));
  BOOST_REQUIRE(h.child(child).status_request.has_value());
  BOOST_TEST((last.request == *h.child(child).status_request));
}
// Advance the harness one wave lifetime and fire every due timer.
void next_lifetime(Harness &h) {
  h.now += h.policy.wave_lifetime_ns;
  fire_due(h);
}
// A started harness with one working child whose lifetime cancels were all rejected
// up to kLifetimeCancelCeiling (no further lifetime cancel will be issued).
std::pair<ParentId, ChildId> reach_cancel_ceiling(Harness &h) {
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  for (std::size_t issued = 1; issued <= kLifetimeCancelCeiling; ++issued) {
    next_lifetime(h);
    BOOST_REQUIRE(cancels_sent(h, child) == static_cast<long>(issued));
    reject_current_cancel(h, child);
  }
  next_lifetime(h);
  BOOST_REQUIRE(cancels_sent(h, child) == static_cast<long>(kLifetimeCancelCeiling));
  return {id, child};
}
} // namespace

// T10e item 1 (supersedes T10d item 2): the wave-lifetime timer re-requests a cancel the
// venue REJECTED (core-oms §5.2 REJECTED -> REQUESTED), bounded by
// kLifetimeCancelCeiling cancel requests per child. Each reject emits a status
// ControlIntent. Once the ceiling is reached, further lifetimes issue no cancel, no new
// request id and no retired-request growth; the wave stays open with its holds and
// locks (fail closed), the parent shows CANCEL_REJECTED, and the child's later terminal
// report still reconciles the wave.
BOOST_AUTO_TEST_CASE(lifetime_recancel_of_rejected_cancel_is_bounded) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  next_lifetime(h);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  BOOST_REQUIRE(cancels_sent(h, child) == 1);
  const auto locks = h.state().component_locks.size();
  const auto holds = h.state().waves.at(wave)->holds.size();
  BOOST_REQUIRE(locks > 0u);
  reject_current_cancel(h, child);
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(id)).reason == "CANCEL_REJECTED");
  // Each later lifetime re-requests the rejected cancel until the ceiling.
  for (std::size_t issued = 2; issued <= kLifetimeCancelCeiling; ++issued) {
    next_lifetime(h);
    BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                  static_cast<int>(c::Cancellation::requested));
    BOOST_REQUIRE(cancels_sent(h, child) == static_cast<long>(issued));
    BOOST_TEST(h.child(child).retired_requests.size() == issued - 1);
    BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
    reject_current_cancel(h, child);
  }
  BOOST_TEST(events_of(h, "child.cancel_rejected", "CANCEL_RETRY_CEILING") == 1);
  const auto cancel = *h.child(child).cancel_request;
  const auto retired = h.child(child).retired_requests.size();
  BOOST_TEST(retired == kLifetimeCancelCeiling - 1);
  for (int lifetime = 0; lifetime < 4; ++lifetime)
    next_lifetime(h);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::rejected));
  BOOST_TEST((h.child(child).cancel_request == std::optional<CommandId>{cancel}));
  BOOST_TEST(h.child(child).retired_requests.size() == retired);
  BOOST_TEST(cancels_sent(h, child) == static_cast<long>(kLifetimeCancelCeiling));
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(h.state().waves.at(wave)->holds.size() == holds);
  BOOST_TEST(h.state().timers.find({TimerKind::wave_lifetime, wave.bytes()}).has_value());
  // No status reply arrived: the escalation reached BLOCKED_UNKNOWN_CHILD while the
  // parent keeps naming the rejected cancel.
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::unknown_child));
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::cancel_rejected));
  auto row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(row.reason == "CANCEL_REJECTED");
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(c::OperationalCondition::blocked_unknown_child));
  // The venue's terminal report (no fill) resolves the child and reconciles the wave.
  h.report(h.order_report(child, 4, 0, 3, 5));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().component_locks.empty());
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(!h.state().timers.find({TimerKind::child_status, child.bytes()}).has_value());
}

// T10e item 1: a cancel REJECTED after an explicit parent cancel (not the lifetime
// timer) is re-requested by the next lifetime expiry, so a transient reject does not
// leave a live DAY child uncancelled. The re-request retires the explicit request.
BOOST_AUTO_TEST_CASE(lifetime_recancels_child_after_explicit_cancel_rejected) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  BOOST_REQUIRE(cancels_sent(h, child) == 1);
  const auto explicit_request = *h.child(child).cancel_request;
  reject_current_cancel(h, child);
  auto row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(row.reason == "CANCEL_REJECTED"); // ahead of the CANCEL control reason
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(c::OperationalCondition::waiting_for_reconciliation));
  // The venue still reports the child working with its cancel rejected.
  h.report(h.order_report(child, 4, 0, 1, 5));
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::rejected));
  h.now = h.child(child).authorized_ns + h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(cancels_sent(h, child) == 2);
  BOOST_REQUIRE(h.child(child).retired_requests.size() == 1u);
  BOOST_TEST((h.child(child).retired_requests.front() == explicit_request));
  BOOST_TEST(!(*h.child(child).cancel_request == explicit_request));
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
  // The venue confirms this time: terminal, cancelled, wave reconciled.
  h.report(h.order_report(child, 4, 0, 3, 4));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::terminal));
}

// T10e item 2: status attempts are exhausted (BLOCKED_UNKNOWN_CHILD), a late report
// clears them, and then a cancel is rejected. The report re-arms the child-status
// escalation and the reject arms it for its own status query, so a lost reply is not
// silent: the status attempts run again and reach BLOCKED_UNKNOWN_CHILD, and the parent
// names CANCEL_REJECTED throughout. Holds and locks stay in place.
BOOST_AUTO_TEST_CASE(cancel_reject_after_status_reset_rearms_status_escalation) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  const TimerKey status_key{TimerKind::child_status, child.bytes()};
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  // Silence: every status attempt goes unanswered (stays inside one wave lifetime).
  for (std::uint32_t i = 0; i <= h.policy.status_attempts; ++i) {
    h.now += h.policy.status_interval_ns;
    fire_due(h);
  }
  BOOST_REQUIRE(h.child(child).status_attempts == h.policy.status_attempts);
  BOOST_REQUIRE(h.parent(id).blockers.contains(Blocker::unknown_child));
  BOOST_REQUIRE(!h.state().timers.find(status_key).has_value());
  // A late report clears the exhaustion and restarts the escalation chain.
  h.report(h.order_report(child, 4, 0, 1));
  BOOST_TEST(h.child(child).status_attempts == 0u);
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::unknown_child));
  BOOST_TEST(h.state().timers.find(status_key).has_value());
  // Lifetime expiry cancels; the venue rejects; its status query is never answered.
  h.now = h.child(child).authorized_ns + h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_REQUIRE(cancels_sent(h, child) == 1);
  reject_current_cancel(h, child);
  const auto armed = h.state().timers.find(status_key);
  BOOST_REQUIRE(armed.has_value());
  BOOST_TEST(armed->deadline_ns == h.now + h.policy.status_interval_ns);
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(id)).reason == "CANCEL_REJECTED");
  const auto statuses = statuses_sent(h, child);
  const auto remaining = h.policy.status_attempts - h.child(child).status_attempts;
  BOOST_REQUIRE(remaining > 0u);
  for (std::uint32_t i = 0; i <= remaining; ++i) {
    h.now += h.policy.status_interval_ns;
    fire_due(h);
  }
  BOOST_TEST(statuses_sent(h, child) == statuses + static_cast<long>(remaining));
  BOOST_TEST(h.child(child).status_attempts == h.policy.status_attempts);
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::unknown_child));
  auto row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(c::OperationalCondition::blocked_unknown_child));
  BOOST_TEST(row.reason == "CANCEL_REJECTED");
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
  BOOST_TEST(!h.state().component_locks.empty());
}

// T10g item 1: a DAY child the venue reports natively terminal with its cancel
// CONFIRMED, while a fill group is missing, stays non-terminal and keeps its wave open.
// The lifetime timer must not re-cancel it: before T10g it requested a new cancel every
// lifetime, the venue rejected it as already terminal and the next status reply
// re-confirmed it, for as long as the group stayed missing. Here neither the CONFIRMED
// nor the intermediate REJECTED state (a racing "already terminal" reject) triggers a
// lifetime cancel; locks and holds stay until the missing group completes the child.
BOOST_AUTO_TEST_CASE(lifetime_never_recancels_native_terminal_confirmed_child) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  next_lifetime(h);
  BOOST_REQUIRE(cancels_sent(h, child) == 1);
  // Terminal, cumulative 2, cancel confirmed; the 2-lot group has not arrived.
  h.report(h.order_report(child, 4, 2, 3, 4));
  BOOST_REQUIRE(h.child(child).native_terminal);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::confirmed));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) !=
                static_cast<int>(c::ChildLifecycle::terminal));
  const auto locks = h.state().component_locks.size();
  const auto holds = h.state().waves.at(wave)->holds.size();
  BOOST_REQUIRE(locks > 0u);
  next_lifetime(h);
  BOOST_TEST(cancels_sent(h, child) == 1);
  // The venue rejects the outstanding cancel as already terminal; a lifetime passes
  // before the next status reply re-confirms it.
  reject_current_cancel(h, child);
  next_lifetime(h);
  BOOST_TEST(cancels_sent(h, child) == 1);
  h.report(h.order_report(child, 4, 2, 3, 4));
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::confirmed));
  for (int lifetime = 0; lifetime < 4; ++lifetime)
    next_lifetime(h);
  BOOST_TEST(cancels_sent(h, child) == 1);
  BOOST_TEST(h.child(child).retired_requests.empty());
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(h.state().waves.at(wave)->holds.size() == holds);
  BOOST_TEST(h.state().timers.find({TimerKind::wave_lifetime, wave.bytes()}).has_value());
  BOOST_TEST(h.child(child).unresolved > 0);
  // The missing group completes the terminal history.
  h.report(h.fill(child, 1, 2, 2, 0));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(cancels_sent(h, child) == 1);
}

// T10g item 5: the lifetime ceiling does not limit an explicit operator cancel.
BOOST_AUTO_TEST_CASE(explicit_cancel_after_ceiling_still_cancels) {
  Harness h;
  auto [id, child] = reach_cancel_ceiling(h);
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_TEST(cancels_sent(h, child) == static_cast<long>(kLifetimeCancelCeiling) + 1);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(h.child(child).retired_requests.size() == kLifetimeCancelCeiling);
}

// T10g item 5: the lifetime ceiling does not limit the stop/shutdown cancel of every
// unresolved order.
BOOST_AUTO_TEST_CASE(shutdown_after_ceiling_still_cancels) {
  Harness h;
  auto [id, child] = reach_cancel_ceiling(h);
  h.apply(AdminInput{AdminKind::shutdown, {}, 0, "operator"}, Producer::admin);
  BOOST_TEST(cancels_sent(h, child) == static_cast<long>(kLifetimeCancelCeiling) + 1);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) !=
             static_cast<int>(c::ParentLifecycle::terminal));
}

// T10g item 5: a Reject of the cancel of a child already proven terminal (complete
// fill raced the cancel) is a CANCEL_REJECT_AFTER_TERMINAL no-op: cancellation, status
// request, controls, events and timers are unchanged.
BOOST_AUTO_TEST_CASE(cancel_reject_for_terminal_child_is_noop) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_REQUIRE(h.child(child).cancel_request.has_value());
  h.report(h.fill(child, 1, 4, 4, 0));
  h.report(h.order_report(child, 4, 4, 3));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  const auto cancellation = h.child(child).cancellation;
  const auto status_request = h.child(child).status_request;
  const auto controls = h.gateway.controls.size();
  const auto events = h.state().events.size();
  wire::Reject reject;
  reject.request_id = h.child(child).cancel_request->bytes();
  reject.child_id = child.bytes();
  reject.reason = 9;
  BOOST_TEST(h.report(reject).code == "CANCEL_REJECT_AFTER_TERMINAL");
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) == static_cast<int>(cancellation));
  BOOST_TEST((h.child(child).status_request == status_request));
  BOOST_TEST(h.gateway.controls.size() == controls);
  BOOST_TEST(h.state().events.size() == events);
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == 0);
  BOOST_TEST(!h.state().timers.find({TimerKind::child_status, child.bytes()}).has_value());
}

// T10g item 4: a cancel rejection carried by an OrderReport (cancel state REJECTED, no
// Reject frame) behaves like a Reject frame: one `child.cancel_rejected` event, the
// child-status escalation armed one interval out and the parent shows CANCEL_REJECTED.
// The report is itself the status, so no extra status query is sent. A repeated
// REJECTED report is not a new rejection (no second event).
BOOST_AUTO_TEST_CASE(order_report_cancel_rejection_matches_reject_frame) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  next_lifetime(h);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  const auto statuses = statuses_sent(h, child);
  h.report(h.order_report(child, 4, 0, 1, 5)); // working, cancel rejected
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::rejected));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == 1);
  BOOST_TEST(statuses_sent(h, child) == statuses);
  const auto armed = h.state().timers.find({TimerKind::child_status, child.bytes()});
  BOOST_REQUIRE(armed.has_value());
  BOOST_TEST(armed->deadline_ns == h.now + h.policy.status_interval_ns);
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(id)).reason == "CANCEL_REJECTED");
  h.report(h.order_report(child, 4, 0, 1, 5));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == 1);
  // The next lifetime re-requests (below the ceiling), as after a Reject frame.
  next_lifetime(h);
  BOOST_TEST(cancels_sent(h, child) == 2);
}

// T10m item 1 (marketlab's normal "already terminal" race): the parent cancels, the
// venue has already terminated the order (terminal report, cumulative 2) and rejects the
// cancel, while the 2-lot economic group has not arrived. The child is venue-proven
// terminal and only awaits its fill group, so the parent reason is AWAITING_FILL_GROUP,
// not CANCEL_REJECTED. The blocker set and so the primary condition are unchanged
// (BLOCKED_UNKNOWN_CHILD: the child stays UNKNOWN until its history is complete), the
// reject still sends its status query (the child is not TERMINAL) and holds stay. The
// missing group then completes the child and the reason leaves both texts.
BOOST_AUTO_TEST_CASE(terminal_race_cancel_reject_shows_awaiting_fill_group) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  h.control(c::CoreOperation::cancel_parent, id);
  BOOST_REQUIRE(cancels_sent(h, child) == 1);
  h.report(h.order_report(child, 4, 2, 3)); // terminal at the venue, group missing
  BOOST_REQUIRE(h.child(child).native_terminal);
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) !=
                static_cast<int>(c::ChildLifecycle::terminal));
  const auto locks = h.state().component_locks.size();
  const auto holds = h.state().waves.at(wave)->holds.size();
  BOOST_REQUIRE(locks > 0u);
  reject_current_cancel(h, child); // also checks its status query was sent
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::unknown_child));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == 1);
  auto row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(row.reason == "AWAITING_FILL_GROUP");
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(c::OperationalCondition::blocked_unknown_child));
  BOOST_TEST(static_cast<int>(row.condition) == static_cast<int>(primary_condition(h.parent(id))));
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(h.state().waves.at(wave)->holds.size() == holds);
  // The missing group arrives: terminal history complete, no rejected live child left.
  h.report(h.fill(child, 1, 2, 2, 2));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
  row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(row.reason != "AWAITING_FILL_GROUP");
  BOOST_TEST(row.reason != "CANCEL_REJECTED");
}

// T10m item 1: a rejected cancel of a child the venue may still be working is genuinely
// stuck and keeps CANCEL_REJECTED, also when a sibling's rejection is only the terminal
// race. Before that reject the sibling race alone does not show AWAITING_FILL_GROUP
// while the other child is still working (T10n-2: the CANCEL control reason). Once the
// stuck child is resolved and only the venue-proven terminal sibling (awaiting its
// group) has a rejected cancel, the reason becomes AWAITING_FILL_GROUP; the condition
// follows the unchanged blocker set throughout.
BOOST_AUTO_TEST_CASE(stuck_cancel_reject_keeps_cancel_rejected_reason) {
  ThreeChildWave t;
  auto &h = t.h;
  const auto stuck = t.children[0], raced = t.children[1];
  h.report(h.order_report(stuck, 2, 0, 1));
  h.report(h.order_report(raced, 2, 0, 1));
  h.report(h.order_report(t.children[2], 2, 0, 3)); // terminal, nothing filled
  h.control(c::CoreOperation::cancel_parent, t.parent);
  BOOST_REQUIRE(cancels_sent(h, stuck) == 1);
  BOOST_REQUIRE(cancels_sent(h, raced) == 1);
  h.report(h.order_report(raced, 2, 1, 3)); // terminal at the venue, group missing
  reject_current_cancel(h, raced);
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(t.parent)).reason == "CANCEL");
  reject_current_cancel(h, stuck); // still working at the venue
  auto row = project_parent(h.state(), h.policy, h.parent(t.parent));
  BOOST_TEST(row.reason == "CANCEL_REJECTED");
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(primary_condition(h.parent(t.parent))));
  // The stuck child ends at the venue with nothing filled: only the race remains.
  h.report(h.order_report(stuck, 2, 0, 3, 5));
  BOOST_REQUIRE(static_cast<int>(h.child(stuck).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST(h.parent(t.parent).blockers.contains(Blocker::cancel_rejected));
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(t.parent)).reason ==
             "AWAITING_FILL_GROUP");
}

// T10m item 2: an OrderReport's REJECTED cancel state is tied to a cancel request as far
// as its fields allow. A report naming one of the child's RETIRED cancel requests
// (originating_request) describes that superseded cancel: the current outstanding cancel
// stays REQUESTED, no `child.cancel_rejected` is emitted, no escalation timer is armed by
// it and the report's event carries CANCEL_REJECT_SUPERSEDED, while the report's other
// native facts (here a first fill of 1: native cumulative, leaves, working lifecycle)
// still apply (T10n-1c). A report naming the current cancel request rejects it as before.
BOOST_AUTO_TEST_CASE(report_cancel_reject_naming_retired_cancel_is_superseded) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  const TimerKey status_key{TimerKind::child_status, child.bytes()};
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  next_lifetime(h);
  const auto first = *h.child(child).cancel_request;
  reject_current_cancel(h, child);
  next_lifetime(h);
  BOOST_REQUIRE(cancels_sent(h, child) == 2);
  const auto current = *h.child(child).cancel_request;
  BOOST_REQUIRE(h.child(child).retired_requests.size() == 1u);
  BOOST_REQUIRE((h.child(child).retired_requests.front() == first));
  const auto rejected_events = events_of(h, "child.cancel_rejected", "");
  const auto armed = h.state().timers.find(status_key);
  BOOST_REQUIRE(h.child(child).native_cumulative.value_or(0) == 0);
  h.now += 1000; // a distinct receipt time, to see last_private_ns move
  auto late = h.order_report(child, 4, 1, 1, 5); // working, filled 1, cancel rejected
  late.originating_request = first.bytes();
  h.report(late);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(h.child(child).native_cumulative.value_or(0) == 1);
  BOOST_TEST(h.child(child).leaves == 3);
  BOOST_TEST(h.child(child).last_private_ns == h.now);
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::working));
  BOOST_TEST(!h.child(child).native_terminal);
  BOOST_TEST((h.child(child).cancel_request == std::optional<CommandId>{current}));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == rejected_events);
  BOOST_TEST(events_of(h, "child.report", "CANCEL_REJECT_SUPERSEDED") == 1);
  const auto after = h.state().timers.find(status_key);
  BOOST_TEST(after.has_value() == armed.has_value());
  if (after && armed)
    BOOST_TEST(after->deadline_ns == armed->deadline_ns);
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
  // The current cancel's own rejection, tied by its request id, applies.
  auto tied = h.order_report(child, 4, 1, 1, 5);
  tied.originating_request = current.bytes();
  h.report(tied);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::rejected));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == rejected_events + 1);
  BOOST_TEST(events_of(h, "child.report", "CANCEL_REJECT_SUPERSEDED") == 1);
  const auto rearmed = h.state().timers.find(status_key);
  BOOST_REQUIRE(rearmed.has_value());
  BOOST_TEST(rearmed->deadline_ns == h.now + h.policy.status_interval_ns);
  BOOST_TEST(project_parent(h.state(), h.policy, h.parent(id)).reason == "CANCEL_REJECTED");
}

// T10m item 2, pinned limitation: a REJECTED cancel state on a report that names no
// cancel request (here the answer to the status query the first reject issued, which
// the venue may have processed before the current cancel) cannot be tied to a cancel
// from its fields; it is applied to the current outstanding cancel, the conservative
// reading (escalation armed, lifetime retry within the ceiling, holds kept). The same
// holds for a report without originating_request. See INTEGRATION.md T10m-2.
BOOST_AUTO_TEST_CASE(untied_report_cancel_reject_applies_to_current_cancel) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1)); // working, nothing filled
  next_lifetime(h);
  reject_current_cancel(h, child);
  const auto status = *h.child(child).status_request;
  next_lifetime(h);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  const auto locks = h.state().component_locks.size();
  auto answer = h.order_report(child, 4, 0, 1, 5);
  answer.originating_request = status.bytes();
  h.report(answer);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::rejected));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == 2);
  BOOST_TEST(events_of(h, "child.report", "CANCEL_REJECT_SUPERSEDED") == 0);
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::open));
}

// T10m item 3: a late cancel reject for a child already TERMINAL (its complete fill
// raced the cancel) sends no status query even though its wave still lacks the child's
// publication fence: TERMINAL already proves no fill is missing, and the missing fence
// is owned by the wave-lifetime backstop, which BLOCKs the wave as FENCE_MISSING with
// holds and locks kept. The late fence plus a covering cut still reconciles it.
BOOST_AUTO_TEST_CASE(late_cancel_reject_of_terminal_child_queries_nothing) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 4, 0, 1));
  h.control(c::CoreOperation::cancel_parent, id);
  h.report(h.fill(child, 1, 4, 4, 0)); // complete fill, no fence
  h.report(h.order_report(child, 4, 4, 3));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  const auto statuses = statuses_sent(h, child);
  const auto locks = h.state().component_locks.size();
  const auto holds = h.state().waves.at(wave)->holds.size();
  BOOST_REQUIRE(locks > 0u);
  wire::Reject reject;
  reject.request_id = h.child(child).cancel_request->bytes();
  reject.child_id = child.bytes();
  reject.reason = 9;
  BOOST_TEST(h.report(reject).code == "CANCEL_REJECT_AFTER_TERMINAL");
  BOOST_TEST(statuses_sent(h, child) == statuses);
  BOOST_TEST(!h.state().timers.find({TimerKind::child_status, child.bytes()}).has_value());
  h.now = h.child(child).authorized_ns + h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::blocked));
  BOOST_TEST(h.state().waves.at(wave)->blocked_reason == "FENCE_MISSING");
  BOOST_TEST(statuses_sent(h, child) == statuses);
  BOOST_TEST(cancels_sent(h, child) == 1);
  BOOST_TEST(h.state().component_locks.size() == locks);
  BOOST_TEST(h.state().waves.at(wave)->holds.size() == holds);
  h.report(fence_frame(child, 10, 1));
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().component_locks.empty());
}

// T10n item 1a: a venue-terminal child whose cancel was rejected shows AWAITING_FILL_GROUP
// only while its facts are trustworthy. A later report contradicting its identity
// (original quantity 5 instead of 4) sets integrity_fault and freezes the session; the
// child is then UNKNOWN whatever the venue said, so the parent shows CANCEL_REJECTED.
BOOST_AUTO_TEST_CASE(integrity_faulted_venue_terminal_child_keeps_cancel_rejected) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  h.control(c::CoreOperation::cancel_parent, id);
  h.report(h.order_report(child, 4, 2, 3)); // terminal at the venue, group missing
  reject_current_cancel(h, child);
  BOOST_REQUIRE(project_parent(h.state(), h.policy, h.parent(id)).reason == "AWAITING_FILL_GROUP");
  BOOST_TEST(h.report(h.order_report(child, 5, 2, 3)).code == "REPORT_IDENTITY_CONFLICT");
  BOOST_REQUIRE(h.child(child).integrity_fault);
  BOOST_REQUIRE(h.child(child).native_terminal);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::rejected));
  auto row = project_parent(h.state(), h.policy, h.parent(id));
  BOOST_TEST(row.reason == "CANCEL_REJECTED");
  BOOST_TEST(static_cast<int>(row.condition) == static_cast<int>(primary_condition(h.parent(id))));
}

// T10n item 1b: a superseded report-carried rejection (naming the retired first cancel)
// does not overwrite a CONFIRMED current cancel: the venue confirmed the second cancel
// (terminal, cumulative 2, its group still missing), then a late report about the first
// cancel says REJECTED. The cancellation stays CONFIRMED, no `child.cancel_rejected` is
// emitted, the lifetime timer still never re-cancels and the group completes the child.
BOOST_AUTO_TEST_CASE(superseded_report_reject_keeps_confirmed_cancel) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  next_lifetime(h);
  const auto first = *h.child(child).cancel_request;
  reject_current_cancel(h, child);
  next_lifetime(h);
  BOOST_REQUIRE(cancels_sent(h, child) == 2);
  h.report(h.order_report(child, 4, 2, 3, 4)); // terminal, cancel confirmed, group missing
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::confirmed));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) !=
                static_cast<int>(c::ChildLifecycle::terminal));
  const auto rejected_events = events_of(h, "child.cancel_rejected", "");
  auto late = h.order_report(child, 4, 2, 3, 5);
  late.originating_request = first.bytes();
  h.report(late);
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::confirmed));
  BOOST_TEST(events_of(h, "child.cancel_rejected", "") == rejected_events);
  BOOST_TEST(events_of(h, "child.report", "CANCEL_REJECT_SUPERSEDED") == 1);
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::cancel_rejected));
  next_lifetime(h);
  BOOST_TEST(cancels_sent(h, child) == 2);
  h.report(h.fill(child, 1, 2, 2, 2));
  BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
             static_cast<int>(c::ChildLifecycle::terminal));
}

// T10n item 2: reason precedence. A venue-terminal child with a rejected cancel (the
// race) does not make the parent show AWAITING_FILL_GROUP while a sibling is still
// working with its cancel REQUESTED: work is still in flight, so the parent shows what it
// would show without the race child, the CANCEL control reason. Once that sibling's
// cancel is confirmed terminal, only the fill group is awaited. The blocker set (and so
// the condition) is the same in both states.
BOOST_AUTO_TEST_CASE(awaiting_fill_group_waits_for_in_flight_siblings) {
  ThreeChildWave t;
  auto &h = t.h;
  const auto working = t.children[0], raced = t.children[1];
  h.report(h.order_report(working, 2, 0, 1));
  h.report(h.order_report(raced, 2, 0, 1));
  h.report(h.order_report(t.children[2], 2, 0, 3)); // terminal, nothing filled
  h.control(c::CoreOperation::cancel_parent, t.parent);
  h.report(h.order_report(raced, 2, 1, 3)); // terminal at the venue, group missing
  reject_current_cancel(h, raced);
  BOOST_REQUIRE(static_cast<int>(h.child(working).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  BOOST_REQUIRE(h.parent(t.parent).blockers.contains(Blocker::cancel_rejected));
  auto row = project_parent(h.state(), h.policy, h.parent(t.parent));
  BOOST_TEST(row.reason == "CANCEL");
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(primary_condition(h.parent(t.parent))));
  const auto blockers = h.parent(t.parent).blockers;
  h.report(h.order_report(working, 2, 0, 3, 4)); // cancel confirmed, nothing filled
  BOOST_REQUIRE(static_cast<int>(h.child(working).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_TEST((h.parent(t.parent).blockers == blockers));
  row = project_parent(h.state(), h.policy, h.parent(t.parent));
  BOOST_TEST(row.reason == "AWAITING_FILL_GROUP");
  BOOST_TEST(static_cast<int>(row.condition) ==
             static_cast<int>(primary_condition(h.parent(t.parent))));
}

// T10n item 4: a TERMINAL child lists no pending request. Its complete fill raced the
// parent cancel, so ChildRow.cancellation stays REQUESTED (the venue's late reject is the
// CANCEL_REJECT_AFTER_TERMINAL no-op); the child projection no longer lists that cancel
// in pending_requests, before or after the reject. A live child with an outstanding
// cancel still lists it.
BOOST_AUTO_TEST_CASE(terminal_child_lists_no_pending_cancel) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  h.control(c::CoreOperation::cancel_parent, id);
  const auto cancel = *h.child(child).cancel_request;
  const auto listed = [&](const CommandId &request) {
    const auto row = project_child(h.state(), h.parent(id), h.child(child));
    return std::find(row.pending_requests.begin(), row.pending_requests.end(), request) !=
           row.pending_requests.end();
  };
  BOOST_TEST(listed(cancel));
  h.report(h.fill(child, 1, 4, 4, 0));
  h.report(h.order_report(child, 4, 4, 3));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  BOOST_TEST(!listed(cancel));
  wire::Reject reject;
  reject.request_id = cancel.bytes();
  reject.child_id = child.bytes();
  reject.reason = 9;
  BOOST_REQUIRE(h.report(reject).code == "CANCEL_REJECT_AFTER_TERMINAL");
  BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
             static_cast<int>(c::Cancellation::requested));
  const auto row = project_child(h.state(), h.parent(id), h.child(child));
  BOOST_TEST(row.pending_requests.empty());
  BOOST_TEST(static_cast<bool>(c::validate(row)));
}

// T10d item 3: a covering public cut is committed while the wave cannot reconcile (a
// redelivered, already-posted execution is pending as a fragment); the fragment then
// completes as DUPLICATE_EXECUTION, a path that does not refresh the wave. At lifetime
// expiry the wave is re-evaluated against the committed cut and RECONCILED, never
// BLOCKED as FENCE_NOT_COVERED while the cut covers its fence.
BOOST_AUTO_TEST_CASE(lifetime_expiry_reconciles_wave_with_covering_cut) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 2);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(child, 2, 0, 1));
  const auto whole = h.fill(child, 1, 2, 2, 0);
  h.report(whole);
  h.report(h.order_report(child, 2, 2, 3));
  h.report(fence_frame(child, 10, 1));
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  auto [first, second] = split_fill(whole);
  first.report_id[0] ^= 0x02; // a redelivery under fresh report ids
  h.report(first);
  BOOST_REQUIRE(h.state().fragments.size() == 1u);
  h.market({h.candidate()}, {cut_through(10)});
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  BOOST_REQUIRE(h.report(second).code == "DUPLICATE_EXECUTION");
  BOOST_REQUIRE(h.state().fragments.empty());
  // The precondition of the defect: resolved, fenced and covered, yet not reconciled.
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
  h.now += h.policy.wave_lifetime_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(h.state().waves.at(wave)->blocked_reason.empty());
  BOOST_TEST(events_of(h, "wave.blocked", "FENCE_NOT_COVERED") == 0);
  BOOST_TEST(events_of(h, "wave.reconciled", "") == 1);
  BOOST_TEST(h.state().component_locks.empty());
  BOOST_TEST(!h.parent(id).open_wave.has_value());
  BOOST_TEST(!h.parent(id).blockers.contains(Blocker::reconciliation));
}

namespace {
// A started harness with one 4-lot child the venue reported natively terminal with
// cumulative 2 while its 2-lot group is missing (non-TERMINAL, commitment held).
std::pair<ParentId, ChildId> native_terminal_missing_group(Harness &h) {
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  h.report(h.order_report(child, 4, 0, 1));
  h.report(h.order_report(child, 4, 2, 3)); // terminal at the venue, group missing
  BOOST_REQUIRE(h.child(child).native_terminal);
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) !=
                static_cast<int>(c::ChildLifecycle::terminal));
  return {id, child};
}
} // namespace

// T10n item 5 (review T7t finding 5a): after the venue reported a child natively terminal
// with cumulative 2 (its group still missing), a report stating cumulative 3, or a later
// terminal report stating 1, contradicts that terminal fact (core-oms §5.1 conflicting
// counter). It is not applied: NATIVE_TERMINAL_HISTORY_CONFLICT freezes the session, the
// child gets integrity_fault, its native cumulative stays 2 and its commitment, holds and
// locks stay. A restating terminal report and an older working report (cumulative 1, not
// terminal) remain compatible.
BOOST_AUTO_TEST_CASE(report_contradicting_native_terminal_cumulative_quarantines) {
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    const auto wave = h.child(child).wave;
    const auto locks = h.state().component_locks.size();
    const auto holds = h.state().waves.at(wave)->holds.size();
    BOOST_TEST(h.report(h.order_report(child, 4, 2, 3)).code != "NATIVE_TERMINAL_HISTORY_CONFLICT");
    BOOST_TEST(h.report(h.order_report(child, 4, 1, 1)).code != "NATIVE_TERMINAL_HISTORY_CONFLICT");
    BOOST_REQUIRE(!h.state().sessions.at(h.session)->frozen);
    BOOST_TEST(h.report(h.order_report(child, 4, 3, 1)).code == "NATIVE_TERMINAL_HISTORY_CONFLICT");
    BOOST_TEST(h.state().sessions.at(h.session)->frozen);
    BOOST_TEST(h.child(child).integrity_fault);
    BOOST_TEST(h.child(child).native_cumulative.value_or(0) == 2);
    BOOST_TEST(h.child(child).unresolved == 4);
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) !=
               static_cast<int>(c::ChildLifecycle::terminal));
    BOOST_TEST(h.state().component_locks.size() == locks);
    BOOST_TEST(h.state().waves.at(wave)->holds.size() == holds);
  }
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    BOOST_TEST(h.report(h.order_report(child, 4, 1, 3)).code == "NATIVE_TERMINAL_HISTORY_CONFLICT");
    BOOST_TEST(h.state().sessions.at(h.session)->frozen);
    BOOST_TEST(h.child(child).integrity_fault);
    BOOST_TEST(h.child(child).native_cumulative.value_or(0) == 2);
  }
}

// T10n item 5: a group raising a natively terminal child's history above its reported
// final cumulative (3 > 2) is posted (a valid financial fact is never dropped), then
// fails closed as T10c-5 does for a TERMINAL child: parent deficit, account fence
// TERMINAL_HISTORY_EXCEEDED, session quarantine LATE_GROUP_AFTER_NATIVE_TERMINAL, event
// `wave.late_execution` AFTER_NATIVE_TERMINAL, and integrity_fault keeps the child UNKNOWN
// with its commitment and locks instead of completing terminal proof and releasing. A
// group within the reported cumulative completes the child as before.
BOOST_AUTO_TEST_CASE(group_beyond_native_terminal_cumulative_fails_closed) {
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    const auto locks = h.state().component_locks.size();
    BOOST_REQUIRE(locks > 0u);
    BOOST_TEST(h.report(h.fill(child, 1, 3, 3, 1)).code == "LATE_GROUP_AFTER_NATIVE_TERMINAL");
    BOOST_TEST(h.child(child).historical == 3);
    BOOST_TEST(h.parent(id).deficit);
    BOOST_TEST(h.state().account_fenced);
    BOOST_TEST(h.state().account_fence_reasons.contains("TERMINAL_HISTORY_EXCEEDED"));
    BOOST_TEST(h.state().sessions.at(h.session)->frozen);
    BOOST_TEST(events_of(h, "wave.late_execution", "AFTER_NATIVE_TERMINAL") == 1);
    BOOST_TEST(h.child(child).integrity_fault);
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) !=
               static_cast<int>(c::ChildLifecycle::terminal));
    BOOST_TEST(h.child(child).unresolved == 1);
    BOOST_TEST(h.state().component_locks.size() == locks);
  }
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    h.report(h.fill(child, 1, 2, 2, 2));
    BOOST_TEST(static_cast<int>(h.child(child).lifecycle) ==
               static_cast<int>(c::ChildLifecycle::terminal));
    BOOST_TEST(!h.state().sessions.at(h.session)->frozen);
    BOOST_TEST(!h.state().account_fenced);
    BOOST_TEST(events_of(h, "wave.late_execution", "AFTER_NATIVE_TERMINAL") == 0);
  }
}

// Review T7t-2 on T10n item 5: what the fail-closed late group above leaves credited and
// where its wave stands. The late group carries a publication fence and a covering
// public cut follows, so a credited fence or an advancing wave would show. The group is
// posted (parent confirmed 3) but credits nothing: its fence is not recorded (no covered
// history, no required cut), no terminal native state reaches finance (the 4-lot
// commitment stays, U = Q - H = 1) and the wave stays OPEN, so its source holds still
// count, with its component locks through the covering cut and a full wave lifetime, the
// parent keeping that wave. The wave state, locks and `open_wave` are what detect a wave
// that wrongly advances; the "no new grant or activation" checks are fail-closed claims
// that the account fence, frozen session and risk blocker also guarantee on their own.
// (`WaveRow::holds` is fixed at wave creation; holds stop counting only through the wave
// state, so the state checks are the hold checks.) The control group within the reported
// cumulative records the same fence, releases the commitment and reconciles its wave on
// the same cut, after which the parent receives its next grant.
BOOST_AUTO_TEST_CASE(group_beyond_native_terminal_cumulative_credits_nothing) {
  // Committed events of `kind`, whatever their detail.
  const auto events_kind = [](const Harness &h, const std::string &kind) {
    const auto &events = h.state().events;
    return std::count_if(events.begin(), events.end(),
                         [&](const auto &e) { return e.kind == kind; });
  };
  // Terminal native-state releases prepared for `child` (the only ApplyNativeState use).
  const auto releases = [](const Harness &h, const ChildId &child) {
    return std::count_if(h.finance.seen.begin(), h.finance.seen.end(), [&](const auto &op) {
      const auto *native = std::get_if<ApplyNativeState>(&op);
      return native && native->child == child;
    });
  };
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    const auto wave = h.child(child).wave;
    const auto locks = h.state().component_locks.size();
    const auto holds = h.state().waves.at(wave)->holds.size();
    const auto grants = h.parent(id).grants.size();
    const auto activations = h.gateway.activations.size();
    BOOST_REQUIRE(locks > 0u);
    BOOST_REQUIRE(holds > 0u);
    BOOST_REQUIRE(!h.child(child).fenced_through.has_value());
    BOOST_REQUIRE(h.state().waves.at(wave)->required_fence.empty());
    auto late = h.report(h.fill(child, 1, 3, 3, 1, fence_at(10, 1)));
    BOOST_TEST(static_cast<int>(late.kind) == static_cast<int>(DecisionKind::fault));
    BOOST_TEST(late.code == "LATE_GROUP_AFTER_NATIVE_TERMINAL");
    BOOST_TEST(h.parent(id).confirmed == q(3)); // posted, never dropped
    // Gap 1: nothing is credited. The fence would have covered history 3.
    BOOST_TEST(!h.child(child).fenced_through.has_value());
    BOOST_TEST(h.state().waves.at(wave)->required_fence.empty());
    BOOST_TEST(!h.child(child).financial_released);
    BOOST_TEST(releases(h, child) == 0);
    const auto &fake = static_cast<const FakeFinanceState &>(*h.state().finance);
    BOOST_TEST(!fake.children.at(child).released);
    BOOST_TEST(h.child(child).unresolved == 1);
    BOOST_TEST(static_cast<int>(h.child(child).certainty) ==
               static_cast<int>(c::ExecutionCertainty::unknown));
    BOOST_TEST(!h.child(child).terminal_reason.has_value());
    // Gap 2: the wave does not advance and the parent cannot complete or re-grant.
    BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
               static_cast<int>(c::WaveReconciliation::open));
    BOOST_TEST(h.state().waves.at(wave)->any_execution);
    BOOST_TEST((h.parent(id).open_wave == std::optional<WaveId>{wave}));
    BOOST_TEST((h.parent(id).blockers ==
                std::set<Blocker>{Blocker::unknown_child, Blocker::reconciliation, Blocker::risk}));
    BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
               static_cast<int>(c::ParentLifecycle::active));
    BOOST_TEST(!h.parent(id).outcome.has_value());
    // A cut covering the uncredited fence changes nothing: no fence is required of it.
    h.market({h.candidate()}, {cut_through(10)});
    BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
               static_cast<int>(c::WaveReconciliation::open));
    BOOST_TEST(h.state().component_locks.size() == locks);
    BOOST_TEST(h.parent(id).grants.size() == grants);
    BOOST_TEST(h.gateway.activations.size() == activations);
    // Elapsed time never releases: at lifetime expiry the unresolved wave is re-armed,
    // neither reconciled nor BLOCKED.
    h.now += h.policy.wave_lifetime_ns;
    fire_due(h);
    BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
               static_cast<int>(c::WaveReconciliation::open));
    BOOST_TEST(h.state().component_locks.size() == locks);
    BOOST_TEST((h.parent(id).open_wave == std::optional<WaveId>{wave}));
    BOOST_TEST(h.parent(id).grants.size() == grants);
    BOOST_TEST(h.gateway.activations.size() == activations);
    BOOST_TEST(!h.child(child).financial_released);
    BOOST_TEST(releases(h, child) == 0);
    BOOST_TEST(events_kind(h, "child.terminal") == 0);
    BOOST_TEST(events_kind(h, "wave.private_resolved") == 0);
    BOOST_TEST(events_kind(h, "wave.reconciled") == 0);
    BOOST_TEST(events_kind(h, "wave.blocked") == 0);
  }
  {
    Harness h;
    auto [id, child] = native_terminal_missing_group(h);
    const auto wave = h.child(child).wave;
    const auto locks = h.state().component_locks.size();
    const auto grants = h.parent(id).grants.size();
    auto done = h.report(h.fill(child, 1, 2, 2, 2, fence_at(10, 1)));
    BOOST_TEST(static_cast<int>(done.kind) == static_cast<int>(DecisionKind::committed));
    BOOST_TEST(h.parent(id).confirmed == q(2));
    BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{2}));
    BOOST_TEST(h.state().waves.at(wave)->required_fence.size() == 1u);
    BOOST_TEST(h.child(child).financial_released);
    BOOST_TEST(releases(h, child) == 1);
    const auto &fake = static_cast<const FakeFinanceState &>(*h.state().finance);
    BOOST_TEST(fake.children.at(child).released);
    BOOST_TEST(h.child(child).unresolved == 0);
    BOOST_TEST(static_cast<int>(h.child(child).certainty) ==
               static_cast<int>(c::ExecutionCertainty::known));
    BOOST_TEST(!h.parent(id).deficit);
    // Privately resolved; public depletion still pending, so locks stay until the cut.
    BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
               static_cast<int>(c::WaveReconciliation::private_resolved_public_pending));
    BOOST_TEST(h.state().component_locks.size() == locks);
    h.market({h.candidate()}, {cut_through(10)});
    BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
               static_cast<int>(c::WaveReconciliation::reconciled));
    BOOST_TEST(h.state().component_locks.empty());
    BOOST_TEST(!h.parent(id).open_wave.has_value());
    BOOST_TEST(events_kind(h, "wave.reconciled") == 1);
    // Residual 3 of 5 remains, so the reconciled parent receives its next grant.
    BOOST_TEST(h.parent(id).grants.size() == grants + 1);
  }
}
