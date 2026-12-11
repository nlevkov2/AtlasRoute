// planner-schedule-chain: the core's EXISTING ReleaseScheduler / twap_cumulative /
// vwap_cumulative release arithmetic chained into DenominationPlanner choices.
//
// Purpose: verify the master spec §8.8 examples through the core scheduler (no second
// scheduler is written here): E=27 TWAP over four bins releases [6,7,7,7]; static VWAP
// with weights [0.1,0.2,0.4,0.3] releases [2,6,10,9]; and each released grant is planned
// by the denomination planner into child selections whose summed progress never exceeds
// the grant. The API example (TARGET_EXPOSURE 127 nano, TWAP, max_wave_progress 27) is
// replayed bin by bin with the maximum-wave cap. "Filled" progress is a test assumption
// that each planned wave fills completely, standing in for confirmed progress P; real
// fills come from gateway reports and are outside this pure test.
#define BOOST_TEST_MODULE planner_schedule_chain
#include <boost/test/included/unit_test.hpp>

#include "fixtures.hpp"

using namespace atlas;
using namespace atlas::planner;
using namespace atlas::planner::test;
namespace c = atlas::contracts;

namespace {
const std::atomic<bool> kLive{false};

// Sum of selected progress recomputed from the job's own per-bundle progress.
Rational selected_progress(const c::PlanningJob &job, const c::PlanningResult &result) {
  Rational total;
  for (const auto &s : result.selected)
    total = must(add(total, must(multiply(job.actions[s.action_ordinal].delivered_progress.amount,
                                          q(s.bundles.value())))));
  return total;
}

// Schedule input over [0, bins*1000) ns with equal bins; TWAP uses unit volume bins.
execution::ScheduleInput schedule(c::ScheduleAlgorithm algorithm, std::int64_t target,
                                  std::vector<std::uint64_t> bins, std::int64_t maximum_wave) {
  execution::ScheduleInput in;
  in.schedule.algorithm = algorithm;
  in.schedule.start.value_ns = 0;
  in.schedule.end.value_ns = static_cast<std::int64_t>(bins.size()) * 1000;
  in.schedule.maximum_wave = {q(maximum_wave), kNano};
  in.target = q(target);
  in.atom = q(1);
  in.volume_bins = std::move(bins);
  return in;
}

// One planned wave: the grant the scheduler released and the planner's choice for it.
struct Wave {
  Rational grant;
  c::PlanningResult result;
  c::PlanningJob job;
};

// Evaluate the scheduler at each bin start (and repeatedly at the end while authority
// remains), plan every positive release and treat the planned progress as confirmed.
std::vector<Wave> replay(execution::ScheduleInput in, const std::vector<Leg> &legs,
                         std::size_t bins) {
  execution::ReleaseScheduler scheduler;
  DenominationPlanner planner(config_for({kEs, kMes, kNes}));
  std::vector<Wave> waves;
  Rational confirmed;
  // Bins plus a bounded number of end-of-horizon evaluations for maximum-wave catch-up.
  for (std::size_t step = 0; step < bins + 8; ++step) {
    in.now_ns = static_cast<std::int64_t>(std::min(step, bins - 1)) * 1000;
    in.confirmed = confirmed;
    auto decision = scheduler.evaluate(in);
    BOOST_REQUIRE(static_cast<bool>(decision));
    auto authority = decision.value().new_authority;
    if (authority == Rational{}) {
      if (step >= bins - 1)
        break;
      continue;
    }
    auto job = job_for(legs, 0);
    job.grant.amount = {authority, kNano};
    auto result = planner.choose(job, kLive);
    confirmed = must(add(confirmed, selected_progress(job, result)));
    waves.push_back({authority, result, job});
  }
  return waves;
}
} // namespace

// TWAP E=27 over four bins: releases [6,7,7,7]; 6 and 7 atoms are all-NES plans (a MES
// delivers 10 atoms and would exceed the grant).
BOOST_AUTO_TEST_CASE(twap_27_releases_planned_within_grants) {
  std::vector<Rational> cumulative;
  for (std::uint64_t k = 1; k <= 4; ++k)
    cumulative.push_back(execution::twap_cumulative(q(27), q(1), k, 4).value());
  BOOST_TEST(cumulative == (std::vector<Rational>{q(6), q(13), q(20), q(27)}),
             boost::test_tools::per_element());
  auto waves = replay(schedule(c::ScheduleAlgorithm::twap, 27, {1, 1, 1, 1}, 0), spec_legs(), 4);
  BOOST_REQUIRE(waves.size() == 4u);
  std::vector<std::int64_t> releases{6, 7, 7, 7};
  for (std::size_t i = 0; i < waves.size(); ++i) {
    BOOST_TEST(waves[i].grant == q(releases[i]));
    auto planned = selected_progress(waves[i].job, waves[i].result);
    BOOST_TEST(planned <= waves[i].grant);
    BOOST_TEST(planned == waves[i].grant);
    BOOST_TEST(bundles_of(waves[i].result, 2) == releases[i]);
    BOOST_TEST(waves[i].result.predicted_friction.coefficient == cents(5 * releases[i]));
  }
}

// Static VWAP weights [0.1,0.2,0.4,0.3] (volumes 1:2:4:3) for E=27: releases [2,6,10,9].
// The 10-atom release is one MES ($0.30) rather than ten NES ($0.50).
BOOST_AUTO_TEST_CASE(static_vwap_27_releases_planned_within_grants) {
  std::vector<std::uint64_t> volumes{1, 2, 4, 3};
  Rational previous;
  std::vector<Rational> releases;
  for (std::uint64_t k = 1; k <= 4; ++k) {
    auto cumulative = execution::vwap_cumulative(q(27), q(1), volumes, k).value();
    releases.push_back(must(subtract(cumulative, previous)));
    previous = cumulative;
  }
  BOOST_TEST(releases == (std::vector<Rational>{q(2), q(6), q(10), q(9)}),
             boost::test_tools::per_element());
  auto waves = replay(schedule(c::ScheduleAlgorithm::static_vwap, 27, volumes, 0), spec_legs(), 4);
  BOOST_REQUIRE(waves.size() == 4u);
  for (std::size_t i = 0; i < waves.size(); ++i) {
    BOOST_TEST(waves[i].grant == releases[i]);
    BOOST_TEST(selected_progress(waves[i].job, waves[i].result) == waves[i].grant);
  }
  BOOST_TEST(bundles_of(waves[2].result, 1) == 1);
  BOOST_TEST(bundles_of(waves[2].result, 2) == 0);
  BOOST_TEST(waves[2].result.predicted_friction.coefficient == cents(30));
}

// API example: TARGET_EXPOSURE 127 nano, TWAP over four bins, max_wave_progress 27.
// Cumulative entitlement [31,63,95,127] is released at most 27 per wave; catch-up after
// the horizon releases the remainder. Every grant is <= 27, every plan <= its grant and
// the planned total is exactly 127. ES (100 atoms) never fits a 27-atom wave.
BOOST_AUTO_TEST_CASE(api_example_127_twap_max_wave_27) {
  auto waves = replay(schedule(c::ScheduleAlgorithm::twap, 127, {1, 1, 1, 1}, 27), spec_legs(), 4);
  Rational total;
  for (const auto &wave : waves) {
    BOOST_TEST(wave.grant <= q(27));
    auto planned = selected_progress(wave.job, wave.result);
    BOOST_TEST(planned <= wave.grant);
    BOOST_TEST(bundles_of(wave.result, 0) == 0);
    total = must(add(total, planned));
  }
  BOOST_TEST(total == q(127));
  BOOST_REQUIRE(waves.size() >= 5u);
  // First wave: 27 atoms -> two MES + seven NES at $0.95 (the spec E=27 fixture).
  BOOST_TEST(waves[0].grant == q(27));
  BOOST_TEST(bundles_of(waves[0].result, 1) == 2);
  BOOST_TEST(bundles_of(waves[0].result, 2) == 7);
  BOOST_TEST(waves[0].result.predicted_friction.coefficient == cents(95));
}

// Depth below the release: the planner returns less than the grant (never more), and the
// shortfall is re-released by the scheduler later rather than over-planned now.
BOOST_AUTO_TEST_CASE(depth_shortfall_is_rereleased_not_overplanned) {
  auto legs = spec_legs();
  legs[1].capacity = 0; // no MES
  legs[2].capacity = 4; // four NES per wave
  auto waves = replay(schedule(c::ScheduleAlgorithm::twap, 27, {1, 1, 1, 1}, 0), legs, 4);
  BOOST_REQUIRE(!waves.empty());
  BOOST_TEST(waves[0].grant == q(6));
  BOOST_TEST(selected_progress(waves[0].job, waves[0].result) == q(4));
  // Second bin: entitlement 13 minus confirmed 4 releases 9, still planned as 4.
  BOOST_REQUIRE(waves.size() >= 2u);
  BOOST_TEST(waves[1].grant == q(9));
  BOOST_TEST(selected_progress(waves[1].job, waves[1].result) == q(4));
  for (const auto &wave : waves)
    BOOST_TEST(selected_progress(wave.job, wave.result) <= wave.grant);
}
