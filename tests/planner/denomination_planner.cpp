// planner-denomination: DenominationPlanner behaviour over hand-built PlanningJobs.
//
// Expectations are specified independently of the implementation: the spec §8.6
// arithmetic fixtures (E=27 -> two MES + seven NES at $0.95 versus $1.35 all-NES; E=127
// -> one ES/two MES/seven NES at $3.55 versus twelve MES/seven NES at $3.95), hand-derived
// capacity/grant/guard/fee/risk cases, and a brute-force oracle written in this file that
// enumerates every integer tuple without the planner's ordering, pruning or analytic
// completion. Single-action jobs are checked against the core's DirectActionPlanner.
// Pure calculations: no core runtime, finance or gateway is exercised.
#define BOOST_TEST_MODULE planner_denomination
#include <boost/test/included/unit_test.hpp>

#include "fixtures.hpp"
#include <limits>
#include <map>

using namespace atlas;
using namespace atlas::planner;
using namespace atlas::planner::test;
namespace c = atlas::contracts;

namespace {
const std::atomic<bool> kLive{false};

// Run the planner with the zero-fee spec configuration over the given legs.
PlanDiagnostics run(const std::vector<Leg> &legs, const c::PlanningJob &job,
                    const FeePolicy &fee = fee_policy(9, 0)) {
  std::vector<InstrumentId> ids;
  for (const auto &leg : legs)
    ids.push_back(leg.instrument);
  return DenominationPlanner(config_for(ids, fee)).plan(job, kLive);
}

// Sum of selected lots per primitive key: the quantity the core's aggregate gate checks.
std::map<c::PrimitiveResourceKey, std::int64_t> lots_by_key(const c::PlanningJob &job,
                                                            const c::PlanningResult &result) {
  std::map<c::PrimitiveResourceKey, std::int64_t> lots;
  for (const auto &s : result.selected)
    for (const auto &use : job.actions[s.action_ordinal].consumption)
      lots[use.key] += c::native_steps(use.lots_per_bundle) * s.bundles.value();
  return lots;
}

// Minimum advertised lots per key (the core repeats rows; they never add).
std::int64_t advertised(const c::PlanningJob &job, const c::PrimitiveResourceKey &key) {
  std::int64_t available = std::numeric_limits<std::int64_t>::max();
  for (const auto &row : job.resources)
    if (row.key == key)
      available = std::min(available, c::native_steps(row.available));
  return available == std::numeric_limits<std::int64_t>::max() ? 0 : available;
}
} // namespace

// Spec §8.6, E=27: feasible plans are 27 NES, 1 MES+17 NES and 2 MES+7 NES; at
// $2.60/$0.30/$0.05 the last costs $0.95 versus $1.35 all-NES.
BOOST_AUTO_TEST_CASE(spec_fixture_e27_two_mes_seven_nes) {
  auto legs = spec_legs();
  auto job = job_for(legs, 27);
  auto out = run(legs, job);
  const auto &r = out.result;
  BOOST_TEST(static_cast<int>(r.status) ==
             static_cast<int>(c::SearchStatus::optimal_in_stated_universe));
  BOOST_TEST(r.exhaustive);
  BOOST_TEST(r.incumbent_validated);
  BOOST_TEST(r.remaining_search_work == 0u);
  BOOST_TEST(static_cast<bool>(c::validate(r)));
  BOOST_TEST(bundles_of(r, 0) == 0);
  BOOST_TEST(bundles_of(r, 1) == 2);
  BOOST_TEST(bundles_of(r, 2) == 7);
  BOOST_TEST(r.predicted_progress.amount == q(27));
  BOOST_TEST(r.predicted_friction.coefficient == cents(95));
  BOOST_TEST(r.predicted_friction.unit == kUsd);
  // The three spec alternatives lead the retained list in objective order (all-NES third
  // at $1.35); lower-progress seed plans such as two MES alone rank after them.
  BOOST_REQUIRE(out.alternatives.size() >= 3u);
  BOOST_TEST(out.alternatives[0].friction.coefficient == cents(95));
  BOOST_TEST(out.alternatives[1].friction.coefficient == cents(115));
  BOOST_TEST(out.alternatives[2].friction.coefficient == cents(135));
  BOOST_REQUIRE(out.alternatives[2].selected.size() == 1u);
  BOOST_TEST(out.alternatives[2].selected[0].action_ordinal == 2u);
  BOOST_TEST(out.alternatives[2].selected[0].bundles.value() == 27);
  // ES (100 atoms) cannot fit a 27-atom grant.
  BOOST_TEST(out.actions[0].code == "NO_CAPACITY");
}

// Spec §8.6, E=127: one ES/two MES/seven NES costs $3.55, versus $3.95 for twelve
// MES/seven NES.
BOOST_AUTO_TEST_CASE(spec_fixture_e127_one_es_two_mes_seven_nes) {
  auto legs = spec_legs();
  auto job = job_for(legs, 127);
  auto out = run(legs, job);
  const auto &r = out.result;
  BOOST_TEST(static_cast<int>(r.status) ==
             static_cast<int>(c::SearchStatus::optimal_in_stated_universe));
  BOOST_TEST(bundles_of(r, 0) == 1);
  BOOST_TEST(bundles_of(r, 1) == 2);
  BOOST_TEST(bundles_of(r, 2) == 7);
  BOOST_TEST(r.predicted_friction.coefficient == cents(355));
  bool comparator_seen = false;
  for (const auto &alt : out.alternatives)
    if (alt.selected.size() == 2 && alt.selected[0].action_ordinal == 1 &&
        alt.selected[0].bundles.value() == 12 && alt.selected[1].bundles.value() == 7) {
      comparator_seen = true;
      BOOST_TEST(alt.friction.coefficient == cents(395));
    }
  BOOST_TEST(comparator_seen);
  // The chosen plan's lots per resource never exceed the advertised capacity.
  for (const auto &[key, lots] : lots_by_key(job, r))
    BOOST_TEST(lots <= advertised(job, key));
}

// Split each spec friction into price friction plus a catalog fee charged per native
// contract: ES 1.60+1.00, MES 0.10+0.20, NES 0.02+0.03. Same totals, same choice.
BOOST_AUTO_TEST_CASE(price_friction_plus_catalog_fees_in_one_money_unit) {
  std::vector<Leg> legs{{kEs, 100, 160, 1000, 700000, 1, FeePolicyId{11}},
                        {kMes, 10, 10, 1000, 700000, 1, FeePolicyId{12}},
                        {kNes, 1, 2, 1000, 700000, 1, FeePolicyId{13}}};
  auto config = config_for({});
  config.instruments.push_back({kEs, fee_policy(11, 100), q(1), std::nullopt, std::nullopt});
  config.instruments.push_back({kMes, fee_policy(12, 20), q(1), std::nullopt, std::nullopt});
  config.instruments.push_back({kNes, fee_policy(13, 3), q(1), std::nullopt, std::nullopt});
  DenominationPlanner planner(config);
  auto r127 = planner.choose(job_for(legs, 127), kLive);
  BOOST_TEST(bundles_of(r127, 0) == 1);
  BOOST_TEST(bundles_of(r127, 1) == 2);
  BOOST_TEST(bundles_of(r127, 2) == 7);
  BOOST_TEST(r127.predicted_friction.coefficient == cents(355));
  auto r27 = planner.choose(job_for(legs, 27), kLive);
  BOOST_TEST(bundles_of(r27, 1) == 2);
  BOOST_TEST(bundles_of(r27, 2) == 7);
  BOOST_TEST(r27.predicted_friction.coefficient == cents(95));
}

// Fees use native contracts, not bundles: a 2-contract bundle at $0.10/contract costs
// $0.20 per bundle in fees, so five bundles carry $1.00 of fees.
BOOST_AUTO_TEST_CASE(fees_count_native_contracts_not_bundles) {
  std::vector<Leg> legs{{kMes, 20, 0, 5, 700000, 2, FeePolicyId{12}}};
  auto out = run(legs, job_for(legs, 1000), fee_policy(12, 10));
  BOOST_TEST(bundles_of(out.result, 0) == 5);
  BOOST_TEST(out.result.predicted_progress.amount == q(100));
  BOOST_TEST(out.result.predicted_friction.coefficient == cents(100));
}

// A per-child minimum fee flips the choice: without it 30 NES ($1.50) beats 3 MES
// ($1.80); with a $0.50 NES minimum, 30 NES costs $2.00 and 3 MES wins.
BOOST_AUTO_TEST_CASE(per_child_fee_minimum_changes_denomination) {
  std::vector<Leg> legs{{kMes, 10, 60, 100, 700000, 1, FeePolicyId{12}},
                        {kNes, 1, 5, 100, 700000, 1, FeePolicyId{13}}};
  auto config = config_for({});
  config.instruments.push_back({kMes, fee_policy(12, 0), q(1), std::nullopt, std::nullopt});
  config.instruments.push_back({kNes, fee_policy(13, 0), q(1), std::nullopt, std::nullopt});
  auto without = DenominationPlanner(config).choose(job_for(legs, 30), kLive);
  BOOST_TEST(bundles_of(without, 1) == 30);
  BOOST_TEST(without.predicted_friction.coefficient == cents(150));
  config.instruments[1].fee = fee_policy(13, 0, 50);
  auto with = DenominationPlanner(config).choose(job_for(legs, 30), kLive);
  BOOST_TEST(bundles_of(with, 0) == 3);
  BOOST_TEST(bundles_of(with, 1) == 0);
  BOOST_TEST(with.predicted_friction.coefficient == cents(180));
}

// The cheapest denomination lacks depth: with no ES capacity E=127 falls back to twelve
// MES/seven NES ($3.95); with five MES lots it becomes 5 MES + 77 NES ($5.35).
BOOST_AUTO_TEST_CASE(capacity_limited_cheapest_denomination) {
  auto legs = spec_legs();
  legs[0].capacity = 0;
  auto out = run(legs, job_for(legs, 127));
  BOOST_TEST(bundles_of(out.result, 0) == 0);
  BOOST_TEST(bundles_of(out.result, 1) == 12);
  BOOST_TEST(bundles_of(out.result, 2) == 7);
  BOOST_TEST(out.result.predicted_friction.coefficient == cents(395));
  BOOST_TEST(out.actions[0].code == "NO_CAPACITY");
  legs[1].capacity = 5;
  auto limited = run(legs, job_for(legs, 127));
  BOOST_TEST(bundles_of(limited.result, 1) == 5);
  BOOST_TEST(bundles_of(limited.result, 2) == 77);
  BOOST_TEST(limited.result.predicted_friction.coefficient == cents(535));
  // Depth is advertised by the resource row even when maximum_bundles is larger.
  auto job = job_for(spec_legs(), 127);
  job.resources[0].available = must(ContractQty::make(0));
  auto by_row = run(spec_legs(), job);
  BOOST_TEST(bundles_of(by_row.result, 0) == 0);
  BOOST_TEST(by_row.result.predicted_friction.coefficient == cents(395));
}

// Total depth below the grant: progress is the most the book supports, never more.
BOOST_AUTO_TEST_CASE(insufficient_depth_gives_partial_progress) {
  auto legs = spec_legs();
  legs[0].capacity = 0;
  legs[1].capacity = 1;
  legs[2].capacity = 4;
  auto out = run(legs, job_for(legs, 27));
  BOOST_TEST(out.result.predicted_progress.amount == q(14));
  BOOST_TEST(bundles_of(out.result, 1) == 1);
  BOOST_TEST(bundles_of(out.result, 2) == 4);
  BOOST_TEST(static_cast<int>(out.result.status) ==
             static_cast<int>(c::SearchStatus::optimal_in_stated_universe));
}

// Two actions on different targets share ONE primitive level of 5 lots. The aggregate
// must stay within 5 even though each alone could take 5, and repeated resource rows
// for the key (as the core emits per consuming candidate) never add capacity.
BOOST_AUTO_TEST_CASE(shared_resource_never_double_counted) {
  Leg a{kMes, 1, 5, 5};
  Leg b{kNes, 1, 6, 5};
  auto job = job_for({a, b}, 10);
  auto shared = key_of(a);
  job.actions[1].consumption = {{shared, must(ContractQty::make(1))}};
  job.resources[1] = {shared, {}, must(ContractQty::make(5))}; // duplicate row, same key
  auto out = run({a, b}, job);
  BOOST_TEST(out.result.predicted_progress.amount == q(5));
  BOOST_TEST(bundles_of(out.result, 0) == 5);
  BOOST_TEST(bundles_of(out.result, 1) == 0);
  BOOST_TEST(lots_by_key(job, out.result)[shared] == 5);
  // Boundary: with 6 lots the second action takes exactly the one extra lot.
  job.resources[0].available = must(ContractQty::make(6));
  job.resources[1].available = must(ContractQty::make(6));
  auto six = run({a, b}, job);
  BOOST_TEST(bundles_of(six.result, 0) == 5);
  BOOST_TEST(bundles_of(six.result, 1) == 1);
  BOOST_TEST(lots_by_key(job, six.result)[shared] == 6);
  // Conflicting duplicate rows: the minimum availability governs.
  job.resources[1].available = must(ContractQty::make(4));
  auto minimum = run({a, b}, job);
  BOOST_TEST(minimum.result.predicted_progress.amount == q(4));
}

// Repeated keys inside one action add requirements: 2 lots per bundle of a 7-lot level
// allows three bundles, not seven.
BOOST_AUTO_TEST_CASE(repeated_key_within_action_adds_requirements) {
  Leg a{kMes, 1, 5, 10};
  auto job = job_for({a}, 100);
  job.actions[0].consumption.push_back(job.actions[0].consumption[0]);
  job.resources[0].available = must(ContractQty::make(7));
  auto out = run({a}, job);
  BOOST_TEST(bundles_of(out.result, 0) == 3);
}

// Grant authority: remainder = amount - consumed - returned = 27 - 10 - 3 = 14 gives
// 1 MES + 4 NES; a spent grant is infeasible with no selection.
BOOST_AUTO_TEST_CASE(grant_remainder_limits_progress) {
  auto legs = spec_legs();
  auto job = job_for(legs, 27);
  job.grant.consumed = {q(10), kNano};
  job.grant.returned = {q(3), kNano};
  auto out = run(legs, job);
  BOOST_TEST(out.result.predicted_progress.amount == q(14));
  BOOST_TEST(bundles_of(out.result, 1) == 1);
  BOOST_TEST(bundles_of(out.result, 2) == 4);
  job.grant.consumed = {q(24), kNano};
  auto spent = run(legs, job);
  BOOST_TEST(static_cast<int>(spent.result.status) ==
             static_cast<int>(c::SearchStatus::infeasible_in_stated_universe));
  BOOST_TEST(spent.result.selected.empty());
  BOOST_TEST(!spent.result.incumbent_validated);
  BOOST_TEST(static_cast<bool>(c::validate(spent.result)));
}

// Fractional progress stays exact: 3/2 atoms per bundle under a 10-atom grant is six
// bundles (9 atoms), never rounded up to seven.
BOOST_AUTO_TEST_CASE(fractional_progress_never_exceeds_grant) {
  Leg a{kMes, 1, 5, 100};
  auto job = job_for({a}, 10);
  job.actions[0].delivered_progress = {q(3, 2), kNano};
  auto out = run({a}, job);
  BOOST_TEST(bundles_of(out.result, 0) == 6);
  BOOST_TEST(out.result.predicted_progress.amount == q(9));
}

// Price guard: an ES limit above the static catalog guard is excluded (E=127 falls back
// to $3.95); a limit exactly at the guard is admitted.
BOOST_AUTO_TEST_CASE(price_guard_excludes_and_admits_boundary) {
  auto legs = spec_legs();
  legs[0].limit = 700101; // guard is 700100 (7001.00) in config_for
  auto out = run(legs, job_for(legs, 127));
  BOOST_TEST(out.actions[0].code == "PRICE_GUARD");
  BOOST_TEST(bundles_of(out.result, 0) == 0);
  BOOST_TEST(out.result.predicted_friction.coefficient == cents(395));
  legs[0].limit = 700100;
  auto boundary = run(legs, job_for(legs, 127));
  BOOST_TEST(bundles_of(boundary.result, 0) == 1);
  BOOST_TEST(boundary.result.predicted_friction.coefficient == cents(355));
}

// Fail-closed screening: analytical-only, wrong basis, wrong currency, unknown fee
// policy, mismatched limit unit and unadvertised resources never enter the universe.
BOOST_AUTO_TEST_CASE(illegal_actions_are_excluded_with_reasons) {
  auto legs = spec_legs();
  auto job = job_for(legs, 127);
  job.actions[0].actionability = c::Actionability::analytical_only;
  job.actions[1].delivered_progress.unit = BasisId{27};
  auto out = run(legs, job);
  BOOST_TEST(out.actions[0].code == "ANALYTICAL_ONLY");
  BOOST_TEST(out.actions[1].code == "PROGRESS_BASIS");
  BOOST_TEST(out.actions[2].code == "SEARCHED");
  BOOST_TEST(bundles_of(out.result, 2) == 127);
  auto job2 = job_for(legs, 127);
  job2.actions[0].predicted_friction.unit = CurrencyId{2};
  job2.actions[1].fee_policy = FeePolicyId{44};
  job2.actions[2].limit.unit = kEs;
  auto out2 = run(legs, job2);
  BOOST_TEST(out2.actions[0].code == "FEE_CURRENCY_MISMATCH");
  BOOST_TEST(out2.actions[1].code == "FEE_POLICY_UNKNOWN");
  BOOST_TEST(out2.actions[2].code == "LIMIT_UNIT");
  BOOST_TEST(static_cast<int>(out2.result.status) ==
             static_cast<int>(c::SearchStatus::infeasible_in_stated_universe));
  auto job3 = job_for(legs, 127);
  job3.resources.erase(job3.resources.begin());
  auto out3 = run(legs, job3);
  BOOST_TEST(out3.actions[0].code == "RESOURCE_UNADVERTISED");
}

// Progress labelled in another basis (for example ES lots, catalog basis 27) is never
// read as nano atoms: that action is excluded with PROGRESS_BASIS and the plan uses only
// the nano-basis actions. A grant whose rows disagree on basis is invalid input.
BOOST_AUTO_TEST_CASE(progress_must_use_parent_basis) {
  auto legs = spec_legs();
  auto job = job_for(legs, 127);
  job.actions[0].delivered_progress = {q(1), BasisId{27}}; // one ES lot, not 100 atoms
  auto out = run(legs, job);
  BOOST_TEST(out.actions[0].code == "PROGRESS_BASIS");
  BOOST_TEST(bundles_of(out.result, 0) == 0);
  BOOST_TEST(bundles_of(out.result, 1) == 12);
  BOOST_TEST(bundles_of(out.result, 2) == 7);
  BOOST_TEST(out.result.predicted_progress.unit == kNano);
  auto bad = job_for(legs, 127);
  bad.grant.consumed.unit = BasisId{27};
  auto invalid = run(legs, bad);
  BOOST_TEST(static_cast<int>(invalid.result.status) ==
             static_cast<int>(c::SearchStatus::invalid_input));
  BOOST_TEST(invalid.result.selected.empty());
}

// Actions are keyed by job ordinal, not target: two MES candidates at different price
// levels (each one lot deep) are both usable in one wave. Without NES, E=20 takes one
// lot of each level ($0.30 + $0.55). With NES depth, 1 MES + 10 NES ($0.80) beats the
// second MES level ($0.85), so that level is left unused.
BOOST_AUTO_TEST_CASE(planner_keys_actions_by_ordinal_not_target) {
  std::vector<Leg> legs{{kMes, 10, 30, 1, 700000}, {kMes, 10, 55, 1, 700025}, {kNes, 1, 5, 0}};
  auto out = run(legs, job_for(legs, 20));
  BOOST_TEST(bundles_of(out.result, 0) == 1);
  BOOST_TEST(bundles_of(out.result, 1) == 1);
  BOOST_TEST(out.result.predicted_friction.coefficient == cents(85));
  legs[2].capacity = 100;
  auto with_nes = run(legs, job_for(legs, 20));
  BOOST_TEST(bundles_of(with_nes.result, 0) == 1);
  BOOST_TEST(bundles_of(with_nes.result, 1) == 0);
  BOOST_TEST(bundles_of(with_nes.result, 2) == 10);
  BOOST_TEST(with_nes.result.predicted_friction.coefficient == cents(80));
}

// Opaque-origin exclusion mirrors the core gate: an opaque action sharing a resource
// with another action is never co-selected with it.
BOOST_AUTO_TEST_CASE(opaque_origin_not_combined_with_shared_resource) {
  Leg a{kMes, 1, 5, 5};
  Leg b{kNes, 1, 6, 5};
  auto job = job_for({a, b}, 10);
  job.actions[1].opaque_origins = true;
  job.actions[1].kind = c::OpportunityKind::disseminated_implied;
  job.actions[1].consumption.push_back({key_of(a), must(ContractQty::make(1))});
  job.resources[0].available = must(ContractQty::make(10));
  auto out = run({a, b}, job);
  BOOST_TEST(out.result.selected.size() == 1u);
  BOOST_TEST(out.result.predicted_progress.amount == q(5));
  BOOST_TEST(bundles_of(out.result, 0) == 5); // cheaper of the two equal-progress plans
}

// Scenario risk row: coefficient 1 on the nano factor, current 100, positive limit 120
// leaves 20 atoms: two MES ($0.60) beats one MES + ten NES ($0.80) and 20 NES ($1.00).
BOOST_AUTO_TEST_CASE(scenario_risk_row_limits_progress) {
  auto legs = spec_legs();
  auto job = job_for(legs, 27);
  c::ScenarioRiskRow row;
  row.row_id = "NANO_LONG";
  row.coefficients = {{kNanoFactor, q(1)}};
  row.current_value = q(100);
  row.positive_limit = q(120);
  row.negative_limit = q(1000);
  job.scenario_risk.push_back(row);
  auto out = run(legs, job);
  BOOST_TEST(out.result.predicted_progress.amount == q(20));
  BOOST_TEST(bundles_of(out.result, 1) == 2);
  BOOST_TEST(out.result.predicted_friction.coefficient == cents(60));
  // A row already breached at the current value admits no plan at all.
  job.scenario_risk[0].current_value = q(121);
  auto breached = run(legs, job);
  BOOST_TEST(static_cast<int>(breached.result.status) ==
             static_cast<int>(c::SearchStatus::infeasible_in_stated_universe));
  BOOST_TEST(breached.result.selected.empty());
  // A negative limit magnitude is malformed input.
  job.scenario_risk[0].negative_limit = q(-1);
  auto invalid = run(legs, job);
  BOOST_TEST(static_cast<int>(invalid.result.status) ==
             static_cast<int>(c::SearchStatus::invalid_input));
  // A delivered exposure basis absent from the configuration cannot be risk-mapped.
  job.scenario_risk[0].negative_limit = q(1000);
  job.scenario_risk[0].current_value = q(0);
  job.actions[2].delivered_exposure[0].unit = BasisId{999};
  auto unmapped = run(legs, job);
  BOOST_TEST(unmapped.actions[2].code == "RISK_MAPPING_UNKNOWN");
}

// Node budget: a tiny budget returns the best seeded incumbent as FEASIBLE_BUDGET_LIMIT
// (never "optimal"), with partial coverage and positive remaining work.
BOOST_AUTO_TEST_CASE(budget_exhaustion_is_reported_honestly) {
  auto legs = spec_legs();
  auto job = job_for(legs, 127, 8);
  auto out = run(legs, job);
  const auto &r = out.result;
  BOOST_TEST(static_cast<int>(r.status) ==
             static_cast<int>(c::SearchStatus::feasible_budget_limit));
  BOOST_TEST(!r.exhaustive);
  BOOST_TEST(r.incumbent_validated);
  BOOST_TEST(r.remaining_search_work > 0u);
  BOOST_TEST(r.work.nodes == 8u);
  BOOST_TEST(static_cast<int>(r.coverage.status) == static_cast<int>(c::Coverage::partial));
  BOOST_TEST(r.coverage.truncation_reasons.front() == "NODE_BUDGET");
  BOOST_TEST(r.predicted_progress.amount <= q(127));
  BOOST_TEST(static_cast<bool>(c::validate(r)));
  // Budget exhausted while screening: no incumbent, NO_FEASIBLE_FOUND_WITHIN_BUDGET.
  auto starved = run(legs, job_for(legs, 127, 2));
  BOOST_TEST(static_cast<int>(starved.result.status) ==
             static_cast<int>(c::SearchStatus::no_feasible_found_within_budget));
  BOOST_TEST(starved.result.selected.empty());
  BOOST_TEST(!starved.result.incumbent_validated);
  BOOST_TEST(static_cast<bool>(c::validate(starved.result)));
  // A zero job budget falls back to the configured spec default and completes.
  auto fallback = run(legs, job_for(legs, 127, 0));
  BOOST_TEST(static_cast<int>(fallback.result.status) ==
             static_cast<int>(c::SearchStatus::optimal_in_stated_universe));
}

// Twelve fungible actions with wide domains need far more than 64 nodes; a set
// cancellation flag is observed at node 64 and returns STALE_INPUT with no selection.
BOOST_AUTO_TEST_CASE(cancellation_observed_every_64_nodes) {
  std::vector<Leg> legs;
  for (std::uint64_t i = 1; i <= 12; ++i)
    legs.push_back({make_id<InstrumentId>(0x40, i), 1, static_cast<std::int64_t>(i), 50});
  auto job = job_for(legs, 400);
  std::vector<InstrumentId> ids;
  for (const auto &leg : legs)
    ids.push_back(leg.instrument);
  DenominationPlanner planner(config_for(ids));
  std::atomic<bool> cancelled{true};
  auto stopped = planner.choose(job, cancelled);
  BOOST_TEST(static_cast<int>(stopped.status) == static_cast<int>(c::SearchStatus::stale_input));
  BOOST_TEST(stopped.selected.empty());
  BOOST_TEST(stopped.work.nodes == 64u);
  auto live = planner.choose(job, kLive);
  BOOST_TEST(live.work.nodes > 64u);
  BOOST_TEST(!live.selected.empty());
}

// More than twelve eligible actions: only the first twelve by ordinal are searched and
// the status is a non-proof FEASIBLE_BUDGET_LIMIT with PLANNER_CHOICE_LIMIT.
BOOST_AUTO_TEST_CASE(choice_limit_is_not_a_proof) {
  std::vector<Leg> legs;
  for (std::uint64_t i = 1; i <= 13; ++i)
    legs.push_back({make_id<InstrumentId>(0x41, i), 1, 1, 1});
  std::vector<InstrumentId> ids;
  for (const auto &leg : legs)
    ids.push_back(leg.instrument);
  auto out = DenominationPlanner(config_for(ids)).plan(job_for(legs, 20), kLive);
  BOOST_TEST(out.actions[12].code == "PLANNER_CHOICE_LIMIT");
  BOOST_TEST(out.result.selected.size() == 12u);
  BOOST_TEST(static_cast<int>(out.result.status) ==
             static_cast<int>(c::SearchStatus::feasible_budget_limit));
  BOOST_TEST(out.result.coverage.truncation_reasons.back() == "PLANNER_CHOICE_LIMIT");
  BOOST_TEST(static_cast<bool>(c::validate(out.result)));
}

// Single-action jobs must give the same answer as the core's DirectActionPlanner.
BOOST_AUTO_TEST_CASE(single_action_matches_direct_action_planner) {
  execution::DirectActionPlanner direct;
  struct Case {
    std::int64_t progress, capacity, resource, grant;
  };
  for (auto k : {Case{1, 10, 10, 7}, Case{10, 10, 3, 127}, Case{100, 2, 2, 27}, Case{1, 5, 5, 5},
                 Case{3, 100, 40, 50}, Case{7, 0, 0, 20}}) {
    Leg leg{kMes, k.progress, 30, k.capacity};
    auto job = job_for({leg}, k.grant);
    job.resources[0].available = must(ContractQty::make(k.resource));
    auto mine = DenominationPlanner(config_for({kMes})).choose(job, kLive);
    auto theirs = direct.choose(job, kLive);
    BOOST_TEST(static_cast<int>(mine.status) == static_cast<int>(theirs.status));
    BOOST_TEST(mine.exhaustive == theirs.exhaustive);
    BOOST_TEST(mine.incumbent_validated == theirs.incumbent_validated);
    BOOST_TEST(mine.predicted_progress.amount == theirs.predicted_progress.amount);
    BOOST_REQUIRE(mine.selected.size() == theirs.selected.size());
    for (std::size_t i = 0; i < mine.selected.size(); ++i) {
      BOOST_TEST(mine.selected[i].action_ordinal == theirs.selected[i].action_ordinal);
      BOOST_TEST(mine.selected[i].bundles.value() == theirs.selected[i].bundles.value());
    }
  }
}

namespace {
// Independent oracle: enumerate EVERY tuple x[a] in [0, maximum_bundles[a]] in plain
// nested order, keep feasible ones (aggregate lots per key <= minimum advertised lots,
// progress <= grant), and pick by (progress desc, friction asc, children asc, larger
// counts on lower ordinals). Zero-fee configuration: friction = sum x * per-bundle.
struct OracleBest {
  std::vector<std::int64_t> x;
  Rational progress;
  std::int64_t friction{};
  bool found{};
};
OracleBest oracle(const c::PlanningJob &job) {
  const auto n = job.actions.size();
  OracleBest best;
  std::vector<std::int64_t> x(n, 0);
  for (;;) {
    std::map<c::PrimitiveResourceKey, std::int64_t> lots;
    Rational progress;
    std::int64_t friction = 0;
    std::size_t children = 0;
    for (std::size_t a = 0; a < n; ++a) {
      for (const auto &use : job.actions[a].consumption)
        lots[use.key] += c::native_steps(use.lots_per_bundle) * x[a];
      progress =
          must(add(progress, must(multiply(job.actions[a].delivered_progress.amount, q(x[a])))));
      friction += x[a] * job.actions[a].predicted_friction.coefficient;
      children += x[a] > 0 ? 1u : 0u;
    }
    bool feasible = progress > Rational{} && progress <= job.grant.amount.amount;
    for (const auto &[key, used] : lots)
      feasible = feasible && used <= advertised(job, key);
    if (feasible) {
      std::size_t best_children = 0;
      for (auto v : best.x)
        best_children += v > 0 ? 1u : 0u;
      bool take = !best.found || progress > best.progress ||
                  (progress == best.progress && friction < best.friction) ||
                  (progress == best.progress && friction == best.friction &&
                   (children < best_children || (children == best_children && x > best.x)));
      if (take)
        best = {x, progress, friction, true};
    }
    std::size_t a = 0;
    while (a < n && x[a] == job.actions[a].maximum_bundles.value())
      x[a++] = 0;
    if (a == n)
      break;
    ++x[a];
  }
  return best;
}
} // namespace

// Spec family for every E in 1..256 against the spec's own formulation: enumerate
// 100*n_ES + 10*n_MES + n_NES = E (at most three ES and 26 MES counts; NES is the
// remainder) and take the cheapest, ties to more ES then more MES (fewer children first).
BOOST_AUTO_TEST_CASE(spec_enumeration_agrees_on_every_target_up_to_256) {
  auto legs = spec_legs();
  DenominationPlanner planner(config_for({kEs, kMes, kNes}));
  for (std::int64_t e = 1; e <= 256; ++e) {
    std::int64_t best_cost = -1, best_es = 0, best_mes = 0, best_children = 0;
    for (std::int64_t es = 0; es <= 2 && 100 * es <= e; ++es)
      for (std::int64_t mes = 0; mes <= 25 && 100 * es + 10 * mes <= e; ++mes) {
        const std::int64_t nes = e - 100 * es - 10 * mes;
        const std::int64_t cost = 260 * es + 30 * mes + 5 * nes;
        const std::int64_t children = (es > 0) + (mes > 0) + (nes > 0);
        bool take =
            best_cost < 0 || cost < best_cost ||
            (cost == best_cost &&
             (children < best_children ||
              (children == best_children && (es > best_es || (es == best_es && mes > best_mes)))));
        if (take) {
          best_cost = cost;
          best_es = es;
          best_mes = mes;
          best_children = children;
        }
      }
    auto r = planner.choose(job_for(legs, e), kLive);
    BOOST_TEST(r.predicted_progress.amount == q(e));
    BOOST_TEST(r.predicted_friction.coefficient == cents(best_cost));
    BOOST_TEST(bundles_of(r, 0) == best_es);
    BOOST_TEST(bundles_of(r, 1) == best_mes);
    BOOST_TEST(bundles_of(r, 2) == e - 100 * best_es - 10 * best_mes);
  }
}

// Deterministic pseudo-random small universes with shared keys, signed (including
// negative) frictions, mixed progress per bundle and tight capacities.
BOOST_AUTO_TEST_CASE(oracle_agrees_on_shared_capacity_universes) {
  std::uint64_t state = 0x9e3779b97f4a7c15ull;
  auto next = [&](std::uint64_t bound) {
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return static_cast<std::int64_t>((state >> 33) % bound);
  };
  for (int round = 0; round < 150; ++round) {
    const auto n = static_cast<std::size_t>(2 + next(3));
    std::vector<Leg> legs;
    std::vector<InstrumentId> ids;
    for (std::size_t a = 0; a < n; ++a) {
      Leg leg{make_id<InstrumentId>(0x50, a + 1), 1 + next(12), next(40) - 10, next(6)};
      legs.push_back(leg);
      ids.push_back(leg.instrument);
    }
    auto job = job_for(legs, 1 + next(40));
    // Couple actions: each also consumes 1..2 lots of a shared level with tight depth.
    auto shared = key_of(legs[0]);
    for (std::size_t a = 1; a < n; ++a)
      if (next(2))
        job.actions[a].consumption.push_back({shared, must(ContractQty::make(1 + next(2)))});
    job.resources[0].available = must(ContractQty::make(next(9)));
    auto expected = oracle(job);
    auto r = DenominationPlanner(config_for(ids)).choose(job, kLive);
    if (!expected.found) {
      BOOST_TEST(static_cast<int>(r.status) ==
                 static_cast<int>(c::SearchStatus::infeasible_in_stated_universe));
      BOOST_TEST(r.selected.empty());
      continue;
    }
    BOOST_TEST(static_cast<int>(r.status) ==
               static_cast<int>(c::SearchStatus::optimal_in_stated_universe));
    BOOST_TEST(r.predicted_progress.amount == expected.progress);
    BOOST_TEST(r.predicted_friction.coefficient == expected.friction);
    for (std::uint32_t a = 0; a < n; ++a)
      BOOST_TEST(bundles_of(r, a) == expected.x[a]);
    for (const auto &[key, lots] : lots_by_key(job, r))
      BOOST_TEST(lots <= advertised(job, key));
  }
}

// Identical inputs give identical outputs (no clock, randomness or hidden state).
BOOST_AUTO_TEST_CASE(deterministic_repeat) {
  auto legs = spec_legs();
  auto job = job_for(legs, 127);
  DenominationPlanner planner(config_for({kEs, kMes, kNes}));
  auto first = planner.choose(job, kLive);
  auto second = planner.choose(job, kLive);
  BOOST_TEST(first.work.nodes == second.work.nodes);
  BOOST_TEST(first.selected.size() == second.selected.size());
  BOOST_TEST(first.predicted_friction.coefficient == second.predicted_friction.coefficient);
}

// Catalog mapping: fee policy by admission id, quantity step and guards scaled to the
// instrument's price grid (buy floor, sell ceil).
BOOST_AUTO_TEST_CASE(economics_from_catalog_maps_fee_and_guards) {
  CatalogData catalog;
  catalog.fees.push_back(fee_policy(1, 100));
  InstrumentSpec es;
  es.id = kEs;
  es.quantity.step = q(1);
  es.pricing.scale = 2;
  es.admission.fee_policy = FeePolicyId{1};
  es.admission.buy_guard = q(700105, 100); // 7001.05
  es.admission.sell_guard = q(-80001, 10); // -8000.1
  catalog.instruments.push_back(es);
  auto mapped = economics_from_catalog(catalog, kEs);
  BOOST_REQUIRE(static_cast<bool>(mapped));
  BOOST_TEST(mapped.value().fee.per_unit == q(1));
  BOOST_TEST(*mapped.value().buy_guard == 700105);
  BOOST_TEST(*mapped.value().sell_guard == -800010);
  BOOST_TEST(mapped.value().quantity_step == q(1));
  es.admission.buy_guard = q(7001005, 1000); // 7001.005 floors to 7001.00
  catalog.instruments[0] = es;
  BOOST_TEST(*economics_from_catalog(catalog, kEs).value().buy_guard == 700100);
  BOOST_TEST(economics_from_catalog(catalog, kMes).error() == "UNKNOWN_INSTRUMENT");
  catalog.instruments[0].admission.fee_policy = FeePolicyId{5};
  BOOST_TEST(economics_from_catalog(catalog, kEs).error() == "UNKNOWN_FEE_POLICY");
}
