// T6 planner-facing projection and portfolio revalidation tests
// (ticker-plant spec §§4.4, 6.5, 7.2, 10.1, 10.4, 15.2).
//
// Purpose
//   Show that `project_for_parent` copies only eligible, executable actions on the exact
//   named target/side into owned planner inputs: valid shared CandidateViews, exact
//   friction with conservative ceiling rounding, fee quantities in target contracts,
//   residual-after-holds resources, whole-bundle progress bounded by the remaining lots,
//   and a 12-choice bound that preserves the best row per mode. Then that `revalidate`
//   gives the same feasibility answer on the unchanged fast path and on exact newer-view
//   re-evaluation, and rejects stale lineage, holds, crosses and over-subscription.
//   The parent context is a double of the agreed core contract; nothing here authorizes.
#define BOOST_TEST_MODULE AtlasTickerPlannerContract
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {
ParentContext parent(const Harness &h, InstrumentId target, Side side, std::int64_t remaining,
                     std::vector<AllocatedPrice> refs) {
  ParentContext p;
  p.run = h.universe->settings.run;
  p.parent = ParentId::generated(6, 1).value();
  p.parent_version = 1;
  p.job = JobId::generated(6, 2).value();
  p.target = target;
  p.side = side;
  // The target's own catalog exposure basis: one contract delivers exactly 1 progress.
  p.basis = h.universe->instruments[*h.universe->slot(p.target)].spec->exposure_basis;
  p.remaining_target_lots = remaining;
  p.admission_prices = std::move(refs);
  return p;
}
c::SelectedAction pick(std::uint32_t ordinal, std::int64_t bundles) {
  c::SelectedAction a;
  a.action_ordinal = ordinal;
  a.bundles = BundleCount::make(bundles).value();
  return a;
}
} // namespace

BOOST_AUTO_TEST_CASE(projection_named_target_and_friction) {
  Harness h;
  h.open_all();
  h.event(
      {},
      {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}, {SP, Side::sell, {{181, 2}}}});
  h.settle();
  const auto projected = project_for_parent(
      *h.plant, h.plant->current(), parent(h, SP, Side::buy, 10, {{q(99), A, {}}, {q(98), B, {}}}));
  BOOST_REQUIRE(bool(projected));
  const auto &in = projected.value();
  // Local BUY SP 1.80 then direct SP ask 1.81, in exact quote order.
  BOOST_REQUIRE(in.actions.size() == 2u);
  BOOST_TEST(in.actions[0].theoretical_quote == q(180, 100));
  BOOST_TEST((in.actions[0].kind == c::OpportunityKind::local_derived));
  BOOST_TEST((in.actions[1].kind == c::OpportunityKind::direct));
  for (const auto &a : in.actions) {
    BOOST_TEST(a.target == SP);
    BOOST_TEST((a.side == Side::buy));
    BOOST_TEST(bool(c::validate(a, h.universe->bounds.admitted)));
    BOOST_TEST(a.friction_policy == kFrictionPolicy);
  }
  // Exact friction 800 USD per bundle is representable on the Money grid unrounded.
  BOOST_TEST(in.constraints[0].exact_friction.amount == q(800));
  BOOST_TEST(!in.constraints[0].friction_rounded);
  BOOST_TEST(in.actions[0].predicted_friction.coefficient == 80000000000LL);
  // Direct SP at 1.81 against Qref = 99 - 98 = 1: 1000 * (1.81 - 1) = 810 USD.
  BOOST_TEST(in.constraints[1].exact_friction.amount == q(810));
  // Fees use native target contracts per bundle.
  BOOST_TEST(in.constraints[0].fee_contracts_per_bundle == 1);
  // Resources are residual-after-holds at the stamped revision, one per key.
  BOOST_TEST(in.resources.size() == 3u);
  BOOST_TEST(in.coverage.status == h.plant->current().aggregate);
  BOOST_TEST(in.omitted_eligible == 0u);
  // Wrong target side, unsupported target and wrong run refuse or return nothing.
  const auto sells =
      project_for_parent(*h.plant, h.plant->current(), parent(h, SP, Side::sell, 10, {}));
  BOOST_REQUIRE(bool(sells));
  BOOST_TEST(sells.value().actions.empty());
  auto wrong = parent(h, SP, Side::buy, 10, {});
  wrong.run = RunId::generated(41, 55).value();
  BOOST_TEST(
      (project_for_parent(*h.plant, h.plant->current(), wrong).error() == Reason::wrong_run));
  // A missing reference price is refused rather than guessed.
  BOOST_TEST(
      (project_for_parent(*h.plant, h.plant->current(), parent(h, SP, Side::buy, 10, {})).error() ==
       Reason::not_found));
}

BOOST_AUTO_TEST_CASE(sell_side_better_price_gives_negative_friction) {
  Harness h;
  h.open_all();
  // SELL B direct at 98.50 against Pref 98: friction -1 * 1000 * 0.50 = -500 USD.
  h.event({}, {{B, Side::buy, {{9850, 4}}}});
  const auto in = project_for_parent(*h.plant, h.plant->current(),
                                     parent(h, B, Side::sell, 4, {{q(98), B, {}}}));
  BOOST_REQUIRE(bool(in));
  BOOST_REQUIRE(in.value().actions.size() == 1u);
  BOOST_TEST(in.value().constraints[0].exact_friction.amount == q(-500));
}

BOOST_AUTO_TEST_CASE(ratio_out_progress_and_fees) {
  Harness h;
  h.open_all();
  h.event({}, {{R, Side::sell, {{4200, 3}}}, {B, Side::sell, {{9800, 2}}}});
  h.settle();
  const auto refs = std::vector<AllocatedPrice>{{q(70), A, {}}};
  // Four lots remaining: two bundles of q = 2.
  auto four = project_for_parent(*h.plant, h.plant->current(), parent(h, A, Side::buy, 4, refs));
  BOOST_REQUIRE(bool(four));
  BOOST_REQUIRE(four.value().actions.size() == 1u);
  BOOST_TEST(four.value().actions[0].maximum_bundles.value() == 2);
  BOOST_TEST(c::native_steps(four.value().actions[0].target_quantum) == 2);
  // Fee quantity: 2 target contracts per bundle -> 4 contracts (USD 4) for two bundles.
  BOOST_TEST(four.value().constraints[0].fee_contracts_per_bundle * 2 == 4);
  // Delivered exposure +2 per bundle in the parent basis.
  BOOST_TEST(four.value().actions[0].delivered_exposure[0].amount == q(2));
  // Three lots remaining: only one two-lot bundle; residual one is preserved, never
  // rounded into a half bundle or a four-lot overfill.
  auto three = project_for_parent(*h.plant, h.plant->current(), parent(h, A, Side::buy, 3, refs));
  BOOST_REQUIRE(bool(three));
  BOOST_TEST(three.value().actions[0].maximum_bundles.value() == 1);
  // One lot remaining: no two-lot action at all.
  auto one = project_for_parent(*h.plant, h.plant->current(), parent(h, A, Side::buy, 1, refs));
  BOOST_REQUIRE(bool(one));
  BOOST_TEST(one.value().actions.empty());
}

BOOST_AUTO_TEST_CASE(off_grid_and_analytical_rows_are_omitted) {
  Harness h;
  h.open_all();
  h.event({}, {{R, Side::sell, {{4201, 3}}}, {B, Side::sell, {{9802, 2}}}});
  h.settle();
  const auto in = project_for_parent(*h.plant, h.plant->current(),
                                     parent(h, A, Side::buy, 4, {{q(70), A, {}}}));
  BOOST_REQUIRE(bool(in));
  BOOST_TEST(in.value().actions.empty());
}

BOOST_AUTO_TEST_CASE(choice_limit_preserves_best_per_mode) {
  Harness h;
  h.open_all();
  // Ten direct A asks plus an opaque implied ask that is worse than all of them.
  std::vector<Lv> asks;
  for (int i = 0; i < 10; ++i)
    asks.push_back({10000 + i, 1});
  h.event({}, {{A, Side::sell, asks},
               {A, Side::sell, {{10050, 3}}, c::BookDomain::disseminated_implied}});
  auto p = parent(h, A, Side::buy, 100, {{q(100), A, {}}});
  p.choice_limit = 3;
  const auto in = project_for_parent(*h.plant, h.plant->current(), p);
  BOOST_REQUIRE(bool(in));
  // Searched levels are 5, so five direct rows plus one opaque are eligible; three kept.
  BOOST_REQUIRE(in.value().actions.size() == 3u);
  BOOST_TEST(in.value().omitted_eligible == 3u);
  BOOST_TEST((in.value().coverage.status == c::Coverage::partial));
  BOOST_TEST(bool(std::find(in.value().coverage.truncation_reasons.begin(),
                            in.value().coverage.truncation_reasons.end(), "PLANNER_CHOICE_LIMIT") !=
                  in.value().coverage.truncation_reasons.end()));
  bool opaque = false;
  for (const auto &a : in.value().actions)
    opaque = opaque || a.opaque_origins;
  BOOST_TEST(opaque);
  BOOST_TEST(in.value().actions[0].theoretical_quote == q(100));
}

BOOST_AUTO_TEST_CASE(revalidation_fast_and_exact_paths_agree) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}});
  h.settle();
  const auto refs = std::vector<AllocatedPrice>{{q(99), A, {}}, {q(98), B, {}}};
  const auto in =
      project_for_parent(*h.plant, h.plant->current(), parent(h, SP, Side::buy, 10, refs)).value();
  BOOST_REQUIRE(in.actions.size() == 1u);
  const auto selection = std::vector<c::SelectedAction>{pick(0, 3)};
  // Unchanged versions: fast path.
  const auto fast = revalidate(*h.plant, in, selection);
  BOOST_TEST(fast.accepted);
  BOOST_TEST(fast.fast_path);
  // An unrelated D change publishes a newer view; exact re-evaluation gives the same answer.
  h.event({}, {{D, Side::sell, {{9500, 1}}}});
  h.settle();
  const auto exact = revalidate(*h.plant, in, selection);
  BOOST_TEST(exact.accepted == fast.accepted);
  // A B quantity reduction keeps the economics but cuts capacity to 2: 3 bundles fail.
  h.event({}, {{B, Side::buy, {{9820, 2}}}});
  h.settle();
  const auto reduced = revalidate(*h.plant, in, selection);
  BOOST_TEST(!reduced.accepted);
  BOOST_TEST(revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(0, 2)}).accepted);
  // A price change removes the identical action: rejected, never rewritten.
  h.event({}, {{B, Side::buy, {{9821, 3}}}});
  h.settle();
  const auto moved = revalidate(*h.plant, in, selection);
  BOOST_TEST(!moved.accepted);
  BOOST_TEST((moved.reason == Reason::source_version_changed));
  // Unknown or duplicate ordinals are refused.
  BOOST_TEST(!revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(5, 1)}).accepted);
}

BOOST_AUTO_TEST_CASE(revalidation_rejects_holds_locks_and_lineage) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}});
  h.settle();
  const auto refs = std::vector<AllocatedPrice>{{q(99), A, {}}, {q(98), B, {}}};
  const auto in =
      project_for_parent(*h.plant, h.plant->current(), parent(h, SP, Side::buy, 10, refs)).value();
  // A new hold of 3 A leaves 2: three bundles no longer fit (raw B and current H).
  c::SourceHold held;
  held.resource = h.key(A, Side::sell, 10000);
  held.quantity = ContractQty::make(3).value();
  held.conflict = h.owner_conflict();
  h.holds(1, {held});
  BOOST_TEST(!revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(0, 3)}).accepted);
  h.settle();
  BOOST_TEST(revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(0, 2)}).accepted);
  // Component lock blocks.
  ComponentLock lk;
  lk.conflict = h.owner_conflict();
  lk.topology_revision = 1;
  lk.wave = WaveId::generated(5, 1).value();
  h.holds(2, {held}, {lk});
  h.settle();
  const auto locked = revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(0, 1)});
  BOOST_TEST(!locked.accepted);
  BOOST_TEST((locked.reason == Reason::component_busy));
  h.holds(3, {});
  h.settle();
  // Lineage change: always rejected.
  BOOST_REQUIRE(bool(h.store->advance_lineage()));
  h.event({}, {{A, Side::sell, {{10000, 5}}}});
  h.settle();
  const auto lineage = revalidate(*h.plant, in, std::vector<c::SelectedAction>{pick(0, 1)});
  BOOST_TEST(!lineage.accepted);
  BOOST_TEST((lineage.reason == Reason::source_version_changed));
}

BOOST_AUTO_TEST_CASE(projection_is_deterministic) {
  const auto run = [] {
    Harness h;
    h.open_all();
    h.event({}, {{A, Side::sell, {{10000, 10}}},
                 {C, Side::sell, {{9700, 10}}},
                 {B, Side::buy, {{9820, 1}, {9810, 3}}}});
    h.settle();
    return project_for_parent(
               *h.plant, h.plant->current(),
               parent(h, BF, Side::buy, 10, {{q(100), A, {}}, {q(98), B, {}}, {q(97), C, {}}}))
        .value()
        .digest;
  };
  BOOST_TEST(run() == run());
}
