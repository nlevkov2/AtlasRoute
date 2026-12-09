// core-financial-atomicity: one atomic boundary for OMS, progress and finance. A refused
// report transaction installs nothing and commits a separate ordered safety fault;
// duplicates post once; conflicting content freezes the session; corrections pause an
// ACTIVE parent and require reconciliation plus explicit resume; a bust after FILLED
// corrects the outcome; external overfills are preserved as deficits (core-oms spec
// §5, §7.2, §7.3, §8.2). Test-only finance double: proves the core side of the
// boundary, not the ledger implementation.
#define BOOST_TEST_MODULE core_financial_atomicity
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
// Publication fence on channel 5 at a packet sequence.
wire::Fence fence_at(std::uint64_t packet) {
  wire::Fence f;
  f.fence_id = make_id<c::FenceId>(0xF0, packet).bytes();
  f.watermarks.value.push_back({5, 1, packet, 0, 1});
  return f;
}
// Committed public cut covering packet `packet` on channel 5.
c::ChannelCut cut_at(std::uint64_t packet) {
  return {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(packet)), 0, 1};
}
// Correction busting one prior execution of a child.
wire::Correction bust(const ChildId &child, std::uint64_t execution, std::uint64_t id) {
  wire::Correction corr;
  corr.report_id = make_id<c::ReportId>(0xC1, id).bytes();
  corr.child_id = child.bytes();
  corr.correction_id = make_id<CommandId>(0xC2, id).bytes();
  corr.prior_execution_id = make_id<ExecutionId>(0x88, execution).bytes();
  corr.prior_group_version = 1;
  corr.reason = 1;
  return corr;
}
// Run a parent of `target` through one fully filled, publicly reconciled wave.
std::pair<ParentId, ChildId> filled_parent(Harness &h, std::int64_t target) {
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(target));
  auto child = h.authorize(id, target);
  h.report(h.order_report(child, static_cast<std::uint64_t>(target), 0, 1));
  h.report(h.fill(child, 1, static_cast<std::uint64_t>(target), static_cast<std::uint64_t>(target),
                  0, fence_at(10)));
  h.market({h.candidate()}, {cut_at(10)});
  return {id, child};
}
} // namespace

// A finance refusal while posting a group installs no OMS/progress/finance change and
// commits a separate ordered fault: account fence, quarantine, cursor held, replay asked.
BOOST_AUTO_TEST_CASE(report_failure_commits_separate_fault) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  auto before_child = h.child(child);
  auto before_revision = h.state().finance->revision();
  auto applied = h.state().sessions.at(h.session)->applied;
  h.finance.refuse_next[FinanceOpKind::apply_original_group] = 1;
  auto controls = h.gateway.controls.size();
  auto d = h.report(h.fill(child, 1, 3, 3, 2));
  BOOST_TEST(static_cast<int>(d.kind) == static_cast<int>(DecisionKind::fault));
  BOOST_TEST(d.code == "INJECTED");
  BOOST_TEST(d.commit == d.admission + 1);
  // No partial mutation of the child, parent progress or finance revision.
  BOOST_TEST(h.child(child).historical == before_child.historical);
  BOOST_TEST(h.child(child).unresolved == before_child.unresolved);
  BOOST_TEST(h.parent(id).confirmed == q(0));
  BOOST_TEST(h.state().finance->revision() == before_revision);
  // The ordered fault record.
  const auto &session = *h.state().sessions.at(h.session);
  BOOST_TEST(session.applied == applied);
  BOOST_REQUIRE(session.failed_report.has_value());
  BOOST_TEST(*session.failed_report == h.report_seq);
  BOOST_TEST(h.state().account_fenced);
  BOOST_TEST(h.state().account_fence_reasons.contains("REPORT_TRANSACTION_FAILED"));
  BOOST_REQUIRE(!h.state().quarantine.empty());
  BOOST_TEST(h.state().quarantine.back().code == "INJECTED");
  BOOST_REQUIRE(h.gateway.controls.size() > controls);
  BOOST_TEST(static_cast<int>(h.gateway.controls.back().kind) ==
             static_cast<int>(ControlKind::replay));
  BOOST_TEST(h.gateway.controls.back().first_report == h.report_seq);
  // Re-delivery of the same original report after the fault posts exactly once.
  auto again =
      h.apply(h.gateway_input(h.report_seq, h.frame(h.report_seq, h.fill(child, 1, 3, 3, 2))),
              Producer::io_private);
  BOOST_TEST(static_cast<int>(again.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(h.child(child).historical == 3);
  BOOST_TEST(h.parent(id).confirmed == q(3));
  BOOST_TEST(!h.state().sessions.at(h.session)->failed_report.has_value());
}

// Same report number + same bytes is an observation; different bytes freeze the session.
BOOST_AUTO_TEST_CASE(duplicate_and_conflicting_report_numbers) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  auto bytes = h.frame(2, h.fill(child, 1, 2, 2, 3));
  h.report_seq = 2;
  h.apply(h.gateway_input(2, bytes), Producer::io_private);
  auto dup = h.apply(h.gateway_input(2, bytes), Producer::io_private);
  BOOST_TEST(static_cast<int>(dup.kind) == static_cast<int>(DecisionKind::duplicate));
  BOOST_TEST(h.parent(id).confirmed == q(2));
  auto conflicting =
      h.apply(h.gateway_input(2, h.frame(2, h.fill(child, 9, 1, 3, 2))), Producer::io_private);
  BOOST_TEST(conflicting.code == "CONFLICTING_DUPLICATE_REPORT");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(h.parent(id).confirmed == q(2));
}

// The same execution arriving under a new report number posts once (finance identity).
BOOST_AUTO_TEST_CASE(execution_posts_once) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.fill(child, 1, 2, 2, 3));
  auto d = h.report(h.fill(child, 1, 2, 2, 3));
  BOOST_TEST(d.code == "DUPLICATE_EXECUTION");
  BOOST_TEST(h.child(child).historical == 2);
  BOOST_TEST(h.parent(id).confirmed == q(2));
}

// A bust against an ACTIVE parent fences unsent work, pauses it and requires explicit
// resume after reconciliation; historical activity never decreases.
BOOST_AUTO_TEST_CASE(correction_pauses_and_requires_resume) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 3);
  h.report(h.order_report(child, 3, 0, 1));
  h.report(h.fill(child, 1, 3, 3, 0, fence_at(10)));
  BOOST_TEST(h.parent(id).confirmed == q(3));
  auto generation = h.state().correction_generation;
  h.report(bust(child, 1, 1));
  BOOST_TEST(h.state().correction_generation == generation + 1);
  BOOST_TEST(h.parent(id).confirmed == q(0));
  BOOST_TEST(h.child(child).historical == 3);
  BOOST_TEST(h.child(child).economic == 0);
  BOOST_TEST(h.parent(id).resume_required);
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::pause_requested));
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  // Duplicate correction is a no-op.
  BOOST_TEST(h.report(bust(child, 1, 1)).code == "DUPLICATE_CORRECTION");
  // Public reconciliation completes the pause; resume reconciles through finance.
  h.market({h.candidate()}, {cut_at(10)});
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::paused));
  BOOST_TEST(h.control(c::CoreOperation::resume_parent, id).code == "RESUMED");
  BOOST_TEST(!h.parent(id).resume_required);
  BOOST_TEST(static_cast<int>(h.parent(id).correction_state) ==
             static_cast<int>(c::CorrectionState::none));
  // Resumed authority is computed from corrected progress (0 of 5).
  BOOST_REQUIRE(h.parent(id).live_grant.has_value());
  BOOST_TEST(h.state().grants.at(*h.parent(id).live_grant)->grant.amount.amount == q(5));
}

// A bust after FILLED keeps the parent terminal and corrects its outcome.
BOOST_AUTO_TEST_CASE(bust_after_filled_corrects_outcome) {
  Harness h;
  auto [id, child] = filled_parent(h, 4);
  BOOST_REQUIRE(h.parent(id).outcome.has_value());
  BOOST_TEST(static_cast<int>(*h.parent(id).outcome) ==
             static_cast<int>(c::TerminalOutcome::filled));
  h.report(bust(child, 1, 1));
  const auto &p = h.parent(id);
  BOOST_TEST(static_cast<int>(p.lifecycle) == static_cast<int>(c::ParentLifecycle::terminal));
  BOOST_TEST(static_cast<int>(*p.outcome) ==
             static_cast<int>(c::TerminalOutcome::failed_with_residual));
  BOOST_TEST(p.terminal_reason == "CORRECTED_RESIDUAL");
  BOOST_TEST(p.confirmed == q(0));
  BOOST_TEST(!p.live_grant.has_value()); // terminal parents never regain authority
}

// Evidence above authority is preserved (not clipped) and fences new dispatch.
BOOST_AUTO_TEST_CASE(external_overfill_is_a_deficit) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 3);
  h.report(h.fill(child, 1, 4, 4, 0));
  BOOST_TEST(h.child(child).historical == 4);
  BOOST_TEST(h.parent(id).confirmed == q(4));
  BOOST_TEST(h.parent(id).deficit);
  BOOST_TEST(h.state().account_fenced);
  BOOST_TEST(h.state().account_fence_reasons.contains("EXTERNAL_OVERFILL"));
}

// A refused authorization (finance) leaves no row, timer or finance change behind
// except the grant's retry, and the conservation invariant holds after every commit.
BOOST_AUTO_TEST_CASE(conservation_holds_across_commits) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  h.finance.reserve_cap = q(2);
  auto job = h.take_job();
  BOOST_TEST(h.plan(*job, 3).code == "FINANCE_REFUSED:RISK_LIMIT");
  BOOST_TEST(h.state().children.empty());
  BOOST_TEST(h.state().activations.empty());
  BOOST_TEST(h.state().component_locks.empty());
  for (const auto &decision : h.runtime->decisions())
    BOOST_TEST(decision.code.find("CONSERVATION") == std::string::npos);
  BOOST_TEST(conservation_violation(h.state(), h.parent(id)).empty());
}
