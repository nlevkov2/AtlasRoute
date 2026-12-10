// Public ticker consumer contract test (ticker-plant spec §§10.4, 12, 15.3 planner gate).
//
// Purpose
//   Act as an out-of-module planner worker: it sees only the owned `PlanningMarketInputs`
//   produced by the public `atlas/implied/planner_projection.hpp` API, validates every
//   shared `CandidateView`, selects a portfolio using nothing but the copied actions,
//   constraints and residual resources (no plant, receiver or BookStore access), and
//   hands the selection back for core-side `revalidate`. It proves that a job owns all
//   market data it needs and that every returned selection can be revalidated without
//   an invented rule, quantity, resource or ownership decision. The parent context is a
//   double of the core contract; core/risk remain the only authorizers.
#define BOOST_TEST_MODULE AtlasTickerConsumer
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {
// The worker: greedy best-first under the copied per-key residuals, whole bundles only.
std::vector<c::SelectedAction> plan(const PlanningMarketInputs in, std::int64_t lots) {
  std::map<c::PrimitiveResourceKey, std::int64_t> left;
  for (const auto &r : in.resources)
    left[r.key] = c::native_steps(r.available);
  std::vector<c::SelectedAction> out;
  bool opaque_used = false, known_used = false;
  for (std::uint32_t i = 0; i < in.actions.size() && lots > 0; ++i) {
    const auto &view = in.actions[i];
    const auto &k = in.constraints[i];
    if (k.mode == ComponentMode::opaque ? known_used || opaque_used : opaque_used)
      continue;
    std::int64_t bundles =
        std::min<std::int64_t>(view.maximum_bundles.value(), lots / k.target_quantum);
    for (const auto &use : view.consumption)
      bundles = std::min(bundles, left[use.key] / c::native_steps(use.lots_per_bundle));
    if (bundles < k.minimum_bundles || bundles <= 0)
      continue;
    for (const auto &use : view.consumption)
      left[use.key] -= bundles * c::native_steps(use.lots_per_bundle);
    lots -= bundles * k.target_quantum;
    (k.mode == ComponentMode::opaque ? opaque_used : known_used) = true;
    c::SelectedAction a;
    a.action_ordinal = i;
    a.bundles = BundleCount::make(bundles).value();
    out.push_back(a);
  }
  return out;
}
} // namespace

BOOST_AUTO_TEST_CASE(worker_selection_revalidates) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}},
               {C, Side::sell, {{9700, 10}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}}});
  h.settle();
  ParentContext p;
  p.run = h.universe->settings.run;
  p.parent = ParentId::generated(6, 1).value();
  p.parent_version = 1;
  p.job = JobId::generated(6, 2).value();
  p.target = BF;
  p.side = Side::buy;
  // The target's own catalog exposure basis: one contract delivers exactly 1 progress.
  p.basis = h.universe->instruments[*h.universe->slot(p.target)].spec->exposure_basis;
  p.remaining_target_lots = 5;
  p.admission_prices = {{q(100), A, {}}, {q(98), B, {}}, {q(97), C, {}}};
  auto projected = project_for_parent(*h.plant, h.plant->current(), p);
  BOOST_REQUIRE(bool(projected));
  const PlanningMarketInputs inputs = projected.value(); // owned copy handed to the worker
  for (const auto &view : inputs.actions)
    BOOST_TEST(bool(c::validate(view, h.universe->bounds.admitted)));
  BOOST_TEST(inputs.actions.size() == inputs.constraints.size());
  BOOST_TEST(inputs.actions.size() == inputs.records.size());
  // Many later publications do not touch the worker's copy.
  for (int i = 0; i < 8; ++i)
    h.event({}, {{D, Side::sell, {{9500 + i, 1}}}});
  const auto selection = plan(inputs, p.remaining_target_lots);
  // 0.70 split bundle and 0.80 homogeneous bundle: joint B (1 @98.20, 3 @98.10).
  BOOST_REQUIRE(selection.size() == 2u);
  const auto outcome = revalidate(*h.plant, inputs, selection);
  BOOST_TEST(outcome.accepted);
  BOOST_TEST((outcome.reason == Reason::none));
  // A worker that oversubscribes the shared B key is caught by core revalidation.
  auto greedy = selection;
  greedy.push_back(c::SelectedAction{0, BundleCount::make(1).value()});
  BOOST_TEST(!revalidate(*h.plant, inputs, greedy).accepted);
}
