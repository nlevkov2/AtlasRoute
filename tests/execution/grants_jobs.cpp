// core-grants-jobs: schedule arithmetic (TWAP T=27 cumulative [6,13,20,27], static
// VWAP releases [2,6,10,9]), no look-ahead, grant conservation, stale/duplicate worker
// results, the proposal gate, the bounded retry ladder and liveness parking, job
// deadlines, the single physical worker lease and deterministic service fairness
// (core-oms spec §6, §7.1, §3.4). Uses test-only doubles: not integrated behavior.
#define BOOST_TEST_MODULE core_grants_jobs
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
// Apply every timer due at the harness time.
void fire_due(Harness &h) {
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
}
// Grant row of a parent's live grant.
const GrantRow &live_grant(const Harness &h, const ParentId &id) {
  return *h.state().grants.at(*h.parent(id).live_grant);
}
} // namespace

// TWAP T=27 over 4 bins: cumulative entitlement [6,13,20,27].
BOOST_AUTO_TEST_CASE(twap_27_cumulative) {
  std::vector<Rational> expected{q(6), q(13), q(20), q(27)};
  for (std::uint64_t k = 1; k <= 4; ++k)
    BOOST_TEST(twap_cumulative(q(27), q(1), k, 4).value() == expected[k - 1]);
  BOOST_TEST(!twap_cumulative(q(27), q(1), 1, 0));
}

// Static VWAP T=27 over prior volumes {1,3,5,4}: releases [2,6,10,9].
BOOST_AUTO_TEST_CASE(static_vwap_27_releases) {
  std::vector<std::uint64_t> bins{1, 3, 5, 4};
  std::vector<Rational> releases;
  Rational previous;
  for (std::uint64_t k = 1; k <= 4; ++k) {
    auto cumulative = vwap_cumulative(q(27), q(1), bins, k).value();
    releases.push_back(exact(subtract(cumulative, previous)));
    previous = cumulative;
  }
  BOOST_TEST(releases == (std::vector<Rational>{q(2), q(6), q(10), q(9)}),
             boost::test_tools::per_element());
  BOOST_TEST(!vwap_cumulative(q(27), q(1), {0, 0}, 1));
}

// Entitlement counts only bins that have started: no future-bin look-ahead.
BOOST_AUTO_TEST_CASE(scheduler_has_no_lookahead) {
  ReleaseScheduler scheduler;
  ScheduleInput in;
  in.schedule.algorithm = c::ScheduleAlgorithm::twap;
  in.schedule.start.value_ns = 1000;
  in.schedule.end.value_ns = 5000; // 4 bins of 1000 ns
  in.target = q(27);
  in.atom = q(1);
  in.volume_bins = {1, 1, 1, 1};
  in.now_ns = 1000;
  auto at_start = scheduler.evaluate(in).value();
  BOOST_TEST(at_start.entitlement == q(6));
  BOOST_TEST(at_start.new_authority == q(6));
  BOOST_REQUIRE(at_start.next_timer_ns.has_value());
  BOOST_TEST(*at_start.next_timer_ns == 2000);
  in.now_ns = 1999;
  BOOST_TEST(scheduler.evaluate(in).value().entitlement == q(6));
  in.now_ns = 2000;
  BOOST_TEST(scheduler.evaluate(in).value().entitlement == q(13));
  // Existing P+U+G reduces new authority; it never goes negative.
  in.confirmed = q(10);
  in.unspent = q(5);
  BOOST_TEST(scheduler.evaluate(in).value().new_authority == q(0));
  in.schedule.algorithm = c::ScheduleAlgorithm::adaptive_vwap;
  BOOST_TEST(scheduler.evaluate(in).error() == "ADAPTIVE_VWAP_REQUIRES_SCHEDULING_WORKSTREAM");
}

// Zero eligible horizon is refused at admission.
BOOST_AUTO_TEST_CASE(zero_horizon_refused) {
  Harness h;
  h.start();
  auto s = h.spec(27, c::ScheduleAlgorithm::twap);
  s.schedule.end = s.schedule.start;
  BOOST_TEST(
      h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, s)}).code ==
      "ZERO_ELIGIBLE_HORIZON");
}

// Runtime TWAP: 6 at the first bin; the next bin releases 7 more after reconciliation.
BOOST_AUTO_TEST_CASE(twap_runtime_releases_by_bin) {
  Harness h;
  h.policy.twap_bins = 4;
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            nullptr, RuntimeMode::live);
  h.start();
  h.market({h.candidate(30)});
  auto id = h.submit(h.spec(27, c::ScheduleAlgorithm::twap));
  BOOST_TEST(live_grant(h, id).grant.amount.amount == q(6));
  auto child = h.authorize(id, 6);
  wire::Fence fence;
  fence.fence_id = make_id<c::FenceId>(0xF0, 1).bytes();
  fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  h.report(h.order_report(child, 6, 0, 1));
  h.report(h.fill(child, 1, 6, 6, 0, fence));
  h.market({h.candidate(30)}, {c::ChannelCut{ChannelId(5), must(ChannelEpoch::make(1)),
                                             must(PacketSeq::make(10)), 0, 1}});
  BOOST_TEST(!h.parent(id).open_wave.has_value());
  BOOST_TEST(h.parent(id).confirmed == q(6));
  // Still inside bin 1: entitlement 6 is fully used, so no new grant.
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  h.now += 1'000'000'000; // bin 2 starts (horizon 4 s, 4 bins)
  fire_due(h);
  BOOST_REQUIRE(h.parent(id).live_grant.has_value());
  BOOST_TEST(live_grant(h, id).grant.amount.amount == q(7));
}

// Partial consumption commits the grant and returns the exact balance.
BOOST_AUTO_TEST_CASE(partial_plan_conserves_grant) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto grant_id = *h.parent(id).live_grant;
  auto child = h.authorize(id, 3);
  const auto &g = h.state().grants.at(grant_id)->grant;
  BOOST_TEST(static_cast<int>(g.state) == static_cast<int>(c::GrantState::committed));
  BOOST_TEST(g.consumed.amount == q(3));
  BOOST_TEST(g.returned.amount == q(2));
  BOOST_TEST(h.child(child).original == 3);
  // One unreconciled wave per parent: no new grant while it is open.
  BOOST_TEST(!h.parent(id).live_grant.has_value());
  BOOST_TEST(unresolved_progress(h.state(), h.parent(id)) == q(3));
}

// A result for a superseded job is a journaled no-op: no child, no reservation.
BOOST_AUTO_TEST_CASE(stale_result_after_pause) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  h.control(c::CoreOperation::pause_parent, id);
  auto supersessions = h.runtime->take_supersessions();
  BOOST_TEST(supersessions.size() == 1u);
  auto prepares = h.finance.prepares;
  auto d = h.plan(*job, 5);
  BOOST_TEST(d.code == "STALE_JOB:PAUSE");
  BOOST_TEST(h.state().children.empty());
  BOOST_TEST(h.finance.prepares == prepares);
}

// Exactly-once evaluation: duplicates are no-ops; conflicting results fence the account.
BOOST_AUTO_TEST_CASE(duplicate_and_conflicting_results) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_TEST(h.plan(*job, 2).code == "AUTHORIZED");
  BOOST_TEST(h.plan(*job, 2).code == "DUPLICATE_RESULT");
  BOOST_TEST(h.parent(id).children.size() == 1u);
  BOOST_TEST(h.plan(*job, 3).code == "CONFLICTING_RESULT");
  BOOST_TEST(h.state().account_fenced);
}

// Gate refusals use stable codes, create nothing and retry the grant.
BOOST_AUTO_TEST_CASE(gate_refusals) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_TEST(h.plan(*job, 6).code == "GRANT_EXCEEDED");
  BOOST_TEST(h.state().children.empty());
  const auto &g = live_grant(h, id);
  BOOST_TEST(static_cast<int>(g.grant.state) == static_cast<int>(c::GrantState::available));
  BOOST_TEST(g.next_retry_ns == h.now + 1'000'000);
  // Retry fires, a new job dispatches; a worse current price fails revalidation.
  h.now += 1'000'000;
  fire_due(h);
  job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  h.market({h.candidate(10, 101)});
  BOOST_TEST(h.plan(*job, 2).code == "VIEW_REVALIDATION_FAILED");
  h.now += 2'000'000;
  fire_due(h);
  job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  auto infeasible = h.result(*job, 0, c::SearchStatus::infeasible_in_stated_universe);
  BOOST_TEST(h.apply(infeasible, Producer::worker).code == "NO_FEASIBLE");
  BOOST_TEST(h.state().children.empty());
}

// Finance refusal: no child/reservation/consumption; ladder 1,2,4,8,16 ms then park.
BOOST_AUTO_TEST_CASE(finance_refusal_retry_ladder_and_park) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  h.finance.refuse_next[FinanceOpKind::bind_child] = 100;
  std::vector<std::int64_t> delays;
  for (int attempt = 0; attempt < 6; ++attempt) {
    auto job = h.take_job();
    BOOST_REQUIRE(job.has_value());
    auto revision = h.state().finance->revision();
    auto d = h.plan(*job, 2);
    BOOST_TEST(d.code.rfind("FINANCE_REFUSED", 0) == 0u);
    BOOST_TEST(h.state().finance->revision() == revision);
    BOOST_TEST(h.state().children.empty());
    const auto &g = live_grant(h, id);
    BOOST_TEST(g.grant.consumed.amount == q(0));
    delays.push_back(g.next_retry_ns - h.now);
    if (attempt == 5)
      break; // stay parked on the liveness timer
    h.now = g.next_retry_ns;
    fire_due(h);
  }
  BOOST_TEST(delays == (std::vector<std::int64_t>{1'000'000, 2'000'000, 4'000'000, 8'000'000,
                                                  16'000'000, 100'000'000}),
             boost::test_tools::per_element());
  BOOST_TEST(h.parent(id).parked);
  BOOST_TEST(!h.take_job().has_value()); // parked: waits for liveness or improvement
  // A material market improvement wakes the parked grant before its liveness timer
  // and resets the ladder; the live grant does not suppress the retry (G-02).
  h.finance.refuse_next.clear();
  h.now += 1;
  h.market({h.candidate(12)});
  BOOST_TEST(!h.parent(id).parked);
  BOOST_TEST(h.parent(id).retry_attempts == 0u);
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_TEST(h.plan(*job, 2).code == "AUTHORIZED");
}

// Job deadline supersedes and retries; the replacement waits for the physical lease.
BOOST_AUTO_TEST_CASE(job_deadline_and_lease_release) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  h.apply(WorkerNotice{WorkerNoticeKind::started, job->job.id, job->context.lease_generation},
          Producer::worker);
  BOOST_TEST(static_cast<int>(h.state().jobs.at(job->job.id)->state) ==
             static_cast<int>(c::JobState::running));
  h.now = job->context.deadline_ns;
  fire_due(h);
  BOOST_TEST(static_cast<int>(h.state().jobs.at(job->job.id)->state) ==
             static_cast<int>(c::JobState::superseded));
  BOOST_TEST(h.state().worker_lease.has_value()); // old buffers still leased
  h.now += 1'000'000;
  fire_due(h);
  BOOST_TEST(!h.take_job().has_value()); // retry is due but the lease is not released
  h.apply(WorkerNotice{WorkerNoticeKind::released, job->job.id, job->context.lease_generation},
          Producer::worker);
  // The release and the replacement dispatch commit together: the lease moves to the
  // new job only after the old physical lease is gone.
  auto next = h.take_job();
  BOOST_REQUIRE(next.has_value());
  BOOST_REQUIRE(h.state().worker_lease.has_value());
  BOOST_TEST(*h.state().worker_lease == next->job.id);
  BOOST_TEST(*h.state().worker_lease != job->job.id);
  BOOST_TEST(next->context.lease_generation == job->context.lease_generation + 1);
  BOOST_TEST(h.plan(*next, 5).code == "AUTHORIZED");
  BOOST_TEST(h.parent(id).children.size() == 1u);
}

// Two parents share the single worker fairly: oldest grant first, then the next.
BOOST_AUTO_TEST_CASE(parents_share_worker_without_exceeding_authority) {
  Harness h;
  h.start();
  h.market({h.candidate(20)});
  auto a = h.submit(h.spec(5));
  auto b = h.submit(h.spec(4));
  auto first = h.take_job();
  BOOST_REQUIRE(first.has_value());
  BOOST_TEST(first->job.parent == a);
  BOOST_TEST(!h.take_job().has_value());
  // Both parents hold AVAILABLE/IN_PLANNING grants without exceeding their targets.
  for (const auto &id : {a, b}) {
    const auto &p = h.parent(id);
    BOOST_TEST(radd(radd(p.confirmed, unresolved_progress(h.state(), p)),
                    unspent_grant(h.state(), p)) <= p.target);
  }
  BOOST_TEST(h.plan(*first, 5).code == "AUTHORIZED");
  auto second = h.take_job();
  BOOST_REQUIRE(second.has_value());
  BOOST_TEST(second->job.parent == b);
}

// Service rounds visit every ready class with persisted rotation cursors.
BOOST_AUTO_TEST_CASE(service_scheduler_fairness) {
  using S = ServiceScheduler;
  S scheduler;
  std::vector<S::Lane> ready{{S::Class::private_reports, 1, 100},
                             {S::Class::private_reports, 2, 100},
                             {S::Class::private_reports, 3, 100},
                             {S::Class::market, 7, 100},
                             {S::Class::api, 3, 2},
                             {S::Class::safety, 9, 1}};
  auto round = scheduler.plan(ready);
  std::size_t reports = 0;
  bool api = false, safety = false, market = false;
  for (const auto &v : round) {
    if (v.cls == S::Class::private_reports) {
      reports += v.take;
      BOOST_TEST(v.take <= 32u);
    }
    api = api || v.cls == S::Class::api;
    safety = safety || v.cls == S::Class::safety;
    market = market || v.cls == S::Class::market;
  }
  BOOST_TEST(reports == 32u);
  BOOST_TEST((api && safety && market));
  BOOST_REQUIRE(!round.empty());
  BOOST_TEST(static_cast<int>(round.front().cls) == static_cast<int>(S::Class::safety));
  // 32 reports over three lanes at 4 per visit: lanes 1 and 2 get three visits, lane 3
  // two. The persisted cursor starts the next round at lane 3, so the short lane is
  // compensated instead of the rotation resetting to lane 1.
  auto first_lane = [](const std::vector<S::Visit> &visits) {
    for (const auto &v : visits)
      if (v.cls == S::Class::private_reports)
        return v.lane;
    return 0u;
  };
  auto a = first_lane(round);
  auto b = first_lane(scheduler.plan(ready));
  BOOST_TEST(a == 1u);
  BOOST_TEST(b == 3u);
}

namespace {
// A planning job for DirectActionPlanner with a 100-unit grant and the given actions.
c::PlanningJob planner_job(const Harness &h, std::vector<c::CandidateView> actions) {
  c::PlanningJob job;
  job.id = make_id<JobId>(0x5A, 1);
  job.grant.amount = {must(Rational::make(100)), h.basis};
  job.grant.consumed = {Rational{}, h.basis};
  job.grant.returned = {Rational{}, h.basis};
  job.actions = std::move(actions);
  return job;
}
} // namespace

// P1: two resource rows of one key (one per candidate consuming it) describe the same
// capacity of 5 lots; an action using the key twice per bundle (2 lots) fits 2 bundles,
// not min(10/1) as summing rows and dividing per use would give.
BOOST_AUTO_TEST_CASE(direct_planner_capacity_per_key) {
  Harness h;
  auto view = h.candidate(50, 100);
  view.consumption.push_back(view.consumption.front()); // same key twice per bundle
  auto other = h.candidate2(50, 100);                   // shares the key
  auto job = planner_job(h, {view, other});
  const auto key = view.consumption.front().key;
  job.resources = {{key, {}, must(ContractQty::make(5))}, {key, {}, must(ContractQty::make(5))}};
  std::atomic<bool> cancelled{false};
  auto result = DirectActionPlanner{}.choose(job, cancelled);
  BOOST_REQUIRE(result.selected.size() == 1u);
  // Action 0 fits floor(5 / 2) = 2 bundles; action 1 fits 5; equal friction keeps the first.
  BOOST_TEST(result.selected[0].action_ordinal == 0u);
  BOOST_TEST(result.selected[0].bundles.value() == 2);
}

// P2: the result's predicted friction is per-bundle friction times selected bundles.
BOOST_AUTO_TEST_CASE(direct_planner_friction_is_total) {
  Harness h;
  auto view = h.candidate(3, 100);
  view.predicted_friction = {7, CurrencyId(1)};
  auto job = planner_job(h, {view});
  job.resources = {{view.consumption.front().key, {}, must(ContractQty::make(10))}};
  std::atomic<bool> cancelled{false};
  auto result = DirectActionPlanner{}.choose(job, cancelled);
  BOOST_REQUIRE(result.selected.size() == 1u);
  BOOST_TEST(result.selected[0].bundles.value() == 3);
  BOOST_TEST(result.predicted_friction.coefficient == 21);
}

// P3: a candidate outside the parent's price guard is never offered to the planner, so no
// job (and no wave) is dispatched; a guard-compatible view then dispatches normally.
BOOST_AUTO_TEST_CASE(dispatch_skips_guard_violating_candidate) {
  Harness h;
  h.start();
  h.market({h.candidate(10, 120)});
  auto spec = h.spec(5);
  spec.limits.price_guards = {{110, h.instrument}};
  auto id = h.submit(spec);
  BOOST_TEST(!h.take_job().has_value());
  BOOST_TEST(h.parent(id).blockers.contains(Blocker::data));
  BOOST_TEST(h.parent(id).children.empty());
  h.market({h.candidate(10, 105)});
  h.now += 2'000'000;
  for (const auto &fired : h.runtime->due_timers(h.now, 16))
    h.apply(fired, Producer::timer);
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_TEST(job->job.actions.front().limit.coefficient == 105);
}

namespace {
// Three constructions of the harness instrument on the buy side, each with its own
// conflict and source level: a direct row (100), a depth-one recipe-7 row (99) and the
// depth-two composition of recipe 7 (98). Their keys differ only in kind/recipe/depth.
struct Constructions {
  c::CandidateView direct, recipe, deep;
};
Constructions constructions(const Harness &h) {
  Constructions out{h.candidate(10, 100), h.candidate(10, 99), h.candidate(10, 98)};
  out.direct.kind = c::OpportunityKind::direct;
  out.recipe.kind = c::OpportunityKind::local_derived;
  out.recipe.recipe = RecipeId(7);
  out.recipe.composition_depth = 1;
  out.recipe.conflict = make_id<ConflictId>(0x66, 7);
  out.deep = out.recipe;
  out.deep.limit = {98, h.instrument};
  out.deep.consumption.front().key.price = {98, h.instrument};
  out.deep.composition_depth = 2;
  out.deep.conflict = make_id<ConflictId>(0x66, 8);
  return out;
}
} // namespace

// Rekey: direct, depth-one and depth-two rows of one (target, side) coexist; a key-level
// withdrawal removes exactly one construction, a target invalidation removes all.
BOOST_AUTO_TEST_CASE(constructions_coexist_and_withdraw_individually) {
  Harness h;
  h.start();
  const auto rows = constructions(h);
  h.market({rows.direct, rows.recipe, rows.deep});
  BOOST_TEST(target_views(h.state(), h.instrument).size() == 3u);
  h.apply(MarketUpdate{{}, {}, {}, {candidate_key(rows.deep)}}, Producer::market);
  BOOST_TEST(target_views(h.state(), h.instrument).size() == 2u);
  BOOST_TEST(!h.state().candidates.contains(candidate_key(rows.deep)));
  BOOST_TEST(h.state().candidates.contains(candidate_key(rows.recipe)));
  BOOST_TEST(h.state().candidates.contains(candidate_key(rows.direct)));
  h.apply(MarketUpdate{{}, {}, {h.instrument}, {}}, Producer::market);
  BOOST_TEST(target_views(h.state(), h.instrument).empty());
}

// Dispatch offers the planner every current construction of an allowed instrument.
BOOST_AUTO_TEST_CASE(dispatch_offers_every_construction) {
  Harness h;
  h.start();
  const auto rows = constructions(h);
  h.market({rows.direct, rows.recipe, rows.deep});
  h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_REQUIRE(job->job.actions.size() == 3u);
  std::set<std::uint32_t> depths;
  for (const auto &action : job->job.actions)
    depths.insert(action.composition_depth);
  BOOST_TEST((depths == std::set<std::uint32_t>{0u, 1u, 2u}));
}

// A plan over the direct row stays valid when another construction of the same target
// is installed: the gate revalidates the planned construction by its own key. (Keyed by
// target alone, the depth-two install would have replaced the direct view and the gate
// would refuse VIEW_REVALIDATION_FAILED.)
BOOST_AUTO_TEST_CASE(plan_survives_new_construction_of_same_target) {
  Harness h;
  h.start();
  const auto rows = constructions(h);
  h.market({rows.direct});
  auto id = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_REQUIRE(job->job.actions.size() == 1u);
  h.market({rows.deep});
  BOOST_TEST(h.plan(*job, 2).code == "AUTHORIZED");
  BOOST_TEST(h.parent(id).children.size() == 1u);
}

// Withdrawing one construction supersedes a job that captured it (SOURCE_INVALIDATED),
// so no plan over a withdrawn view can reach the gate.
BOOST_AUTO_TEST_CASE(withdrawn_construction_supersedes_dependent_job) {
  Harness h;
  h.start();
  const auto rows = constructions(h);
  h.market({rows.direct, rows.deep});
  h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  (void)h.runtime->take_supersessions();
  h.apply(MarketUpdate{{}, {}, {}, {candidate_key(rows.deep)}}, Producer::market);
  BOOST_TEST(static_cast<int>(h.state().jobs.at(job->job.id)->state) ==
             static_cast<int>(c::JobState::superseded));
  BOOST_TEST(h.runtime->take_supersessions().size() == 1u);
}

namespace {
// A valid, complete source-book reference of `instrument` (the stamp a ticker row
// carries for every book it reads).
c::BookViewRef source_ref(const InstrumentId &instrument) {
  c::BookViewRef ref;
  ref.instrument = instrument;
  ref.domain = c::BookDomain::explicit_book;
  ref.catalog = must(CatalogEpoch::make(1));
  ref.lineage_epoch = 1;
  ref.version = 1;
  ref.cut = {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(1)), 0, 1};
  ref.known_depth = 1;
  ref.validity = c::Validity::valid;
  ref.coverage.status = c::Coverage::complete;
  return ref;
}
// One lot per bundle of `instrument` at `price` (a primitive source level).
c::ResourceConsumption uses(const InstrumentId &instrument, std::int64_t price) {
  return {{instrument, 1, Side::buy, {price, instrument}, 1}, must(ContractQty::make(1))};
}
// Instruments of the source-invalidation fixtures. M01 is the harness instrument (the
// parent's only allowed target) and M02 its second routed instrument.
struct Books {
  InstrumentId spread = make_id<InstrumentId>(0x11, 3);  // M01-M02 calendar spread
  InstrumentId m03 = make_id<InstrumentId>(0x11, 4);     // leg of the inner recipe
  InstrumentId spread2 = make_id<InstrumentId>(0x11, 5); // M02-M03 calendar spread
};
// Depth-one recipe-7 row of M01 = M02 + (M01-M02): its target book is never read, so a
// receiver withdrawal of M02 leaves the target untouched (review T7c F1).
c::CandidateView recipe_row(const Harness &h, const Books &b) {
  auto v = h.candidate(10, 99);
  v.kind = c::OpportunityKind::local_derived;
  v.recipe = RecipeId(7);
  v.recipe_version = 1;
  v.composition_depth = 1;
  v.conflict = make_id<ConflictId>(0x66, 7);
  v.consumption = {uses(h.instrument2, 50), uses(b.spread, 49)};
  v.sources = {source_ref(h.instrument2), source_ref(b.spread)};
  return v;
}
// Depth-two composition of recipe 7 whose M02 leg is supplied by inner recipe `inner`
// (M02 = M03 + (M02-M03)): it reads M03, both spreads and never M02.
c::CandidateView composed_row(const Harness &h, const Books &b, std::uint32_t inner = 47) {
  auto v = recipe_row(h, b);
  v.composition_depth = 2;
  v.composed_recipes = {RecipeId(7), RecipeId(inner)};
  v.conflict = make_id<ConflictId>(0x66, 8);
  v.consumption = {uses(b.m03, 48), uses(b.spread2, 1), uses(b.spread, 49)};
  v.sources = {source_ref(b.m03), source_ref(b.spread2), source_ref(b.spread)};
  return v;
}
// The single dispatched job of a five-lot immediate parent over `view` (its only
// current construction), with the supersession queue drained.
PlanningJobEffect job_over(Harness &h, const c::CandidateView &view) {
  h.start();
  h.market({view});
  h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_REQUIRE(job->job.actions.size() == 1u);
  (void)h.runtime->take_supersessions();
  return *job;
}
// After a source invalidation: the view is gone, its job was superseded with
// SOURCE_INVALIDATED, and its late worker result authorizes nothing.
void expect_invalidated(Harness &h, const PlanningJobEffect &job, const c::CandidateView &view) {
  BOOST_TEST(!h.state().candidates.contains(candidate_key(view)));
  const auto &row = *h.state().jobs.at(job.job.id);
  BOOST_TEST(static_cast<int>(row.state) == static_cast<int>(c::JobState::superseded));
  BOOST_TEST(row.stale_cause == "SOURCE_INVALIDATED");
  BOOST_TEST(h.runtime->take_supersessions().size() == 1u);
  // The worker polled before the host republished: its result must not pass the gate.
  BOOST_TEST(h.plan(job, 2).code == "STALE_JOB:SOURCE_INVALIDATED");
  BOOST_TEST(h.state().children.empty());
  BOOST_TEST(h.gateway.activations.empty());
}
} // namespace

// Control for the F1 fixtures: without any invalidation the recipe and composed rows
// authorize, so every refusal below is caused by the source invalidation alone.
BOOST_AUTO_TEST_CASE(recipe_and_composed_rows_authorize_without_invalidation) {
  const Books b;
  {
    Harness h;
    auto job = job_over(h, recipe_row(h, b));
    BOOST_TEST(h.plan(job, 2).code == "AUTHORIZED");
  }
  {
    Harness h;
    auto job = job_over(h, composed_row(h, b));
    BOOST_TEST(h.plan(job, 2).code == "AUTHORIZED");
  }
}

// F1: a receiver withdrawal of M02 by instrument erases the M01 recipe row consuming
// M02, supersedes the job that captured it and refuses the late worker result (before
// the fix the row survived, the key stayed current, resource capacity still counted M02
// through the stale view and a child was authorized on a GAP source book).
BOOST_AUTO_TEST_CASE(source_invalidation_erases_recipe_row) {
  const Books b;
  Harness h;
  const auto row = recipe_row(h, b);
  auto job = job_over(h, row);
  h.apply(MarketUpdate{{}, {}, {h.instrument2}, {}}, Producer::market);
  expect_invalidated(h, job, row);
}

// F1 for a depth-two composed row: invalidating a consumed leaf (M03) or a book read
// only as a source erases the row and refuses the late result.
BOOST_AUTO_TEST_CASE(source_invalidation_erases_composed_row) {
  const Books b;
  {
    Harness h;
    const auto row = composed_row(h, b);
    auto job = job_over(h, row);
    h.apply(MarketUpdate{{}, {}, {b.m03}, {}}, Producer::market);
    expect_invalidated(h, job, row);
  }
  {
    // A source-only book: the row states it among its sources but consumes no level.
    Harness h;
    auto row = composed_row(h, b);
    const auto reference = make_id<InstrumentId>(0x11, 6);
    row.sources.push_back(source_ref(reference));
    auto job = job_over(h, row);
    h.apply(MarketUpdate{{}, {}, {reference}, {}}, Producer::market);
    expect_invalidated(h, job, row);
  }
}

// Target-only invalidation still behaves as before: views of the invalidated target go,
// a view of another target that does not read it stays, its job is not superseded and
// it still authorizes.
BOOST_AUTO_TEST_CASE(target_invalidation_keeps_independent_views) {
  Harness h;
  auto other = h.candidate2();
  other.consumption = {uses(h.instrument2, 100)}; // its own book, not the harness level
  h.start();
  h.market({h.candidate(), other});
  auto spec = h.spec(5);
  spec.allowed_instruments = {h.instrument2};
  h.submit(spec);
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  (void)h.runtime->take_supersessions();
  h.apply(MarketUpdate{{}, {}, {h.instrument}, {}}, Producer::market);
  BOOST_TEST(target_views(h.state(), h.instrument).empty());
  BOOST_TEST(h.state().candidates.contains(candidate_key(other)));
  BOOST_TEST(static_cast<int>(h.state().jobs.at(job->job.id)->state) ==
             static_cast<int>(c::JobState::queued));
  BOOST_TEST(h.runtime->take_supersessions().empty());
  BOOST_TEST(h.plan(*job, 2).code == "AUTHORIZED");
}

// A fresh row installed after the invalidation (the host republishing from a recovered
// book) is usable again: invalidate-before-insert keeps it, the job captured before the
// invalidation is still refused, and the next job over the fresh row authorizes.
BOOST_AUTO_TEST_CASE(republished_row_after_invalidation_authorizes) {
  const Books b;
  Harness h;
  const auto row = recipe_row(h, b);
  auto job = job_over(h, row);
  // Combined update: the invalidation applies first, the fresh row is kept.
  h.apply(MarketUpdate{{row}, {}, {h.instrument2}, {}}, Producer::market);
  BOOST_TEST(h.state().candidates.contains(candidate_key(row)));
  BOOST_TEST(h.plan(job, 2).code == "STALE_JOB:SOURCE_INVALIDATED");
  auto next = h.take_job();
  BOOST_REQUIRE(next.has_value());
  BOOST_TEST(h.plan(*next, 2).code == "AUTHORIZED");
}

// The gate refuses an action whose source book is dirty even though the view is current
// (its producer should never publish it; the core does not rely on that).
BOOST_AUTO_TEST_CASE(gate_refuses_unavailable_source_book) {
  const Books b;
  Harness h;
  auto row = recipe_row(h, b);
  row.sources.back().validity = c::Validity::stale;
  auto job = job_over(h, row);
  BOOST_TEST(h.plan(job, 2).code == "SOURCE_UNAVAILABLE");
  BOOST_TEST(h.state().children.empty());
}

// The source rule itself (defense in depth behind erasure and supersession): a snapshot
// captured, or a view installed, before the latest invalidation of any instrument it
// reads is refused even if that view survived; equal generations are fresh.
BOOST_AUTO_TEST_CASE(source_refusal_rule) {
  const Books b;
  Harness h;
  const auto row = recipe_row(h, b);
  CoreState state;
  BOOST_TEST(source_refusal(state, row, 0, std::nullopt).empty());
  state.source_withdrawals[b.spread] = 5;
  BOOST_TEST(source_refusal(state, row, 4, std::nullopt) == "SOURCE_INVALIDATED");
  BOOST_TEST(source_refusal(state, row, 5, std::nullopt).empty());
  BOOST_TEST(source_refusal(state, row, 5, 4) == "SOURCE_INVALIDATED"); // survived view
  BOOST_TEST(source_refusal(state, row, 5, 5).empty());
  // An unrelated instrument's invalidation never refuses the row.
  CoreState other;
  other.source_withdrawals[b.m03] = 9;
  BOOST_TEST(source_refusal(other, row, 0, 0).empty());
  auto dirty = row;
  dirty.sources.front().coverage.status = c::Coverage::unavailable;
  BOOST_TEST(source_refusal(CoreState{}, dirty, 0, std::nullopt) == "SOURCE_UNAVAILABLE");
}

// F9: two depth-two compositions sharing the outer recipe (7 over inner 47 vs inner 48)
// are distinct constructions: both stay current, hash apart, and withdrawing one keeps
// the other. Without the chain in the key the second install replaced the first.
BOOST_AUTO_TEST_CASE(compositions_sharing_outer_recipe_are_distinct) {
  const Books b;
  Harness h;
  h.start();
  const auto a = composed_row(h, b, 47);
  auto c48 = composed_row(h, b, 48);
  c48.conflict = make_id<ConflictId>(0x66, 9);
  BOOST_TEST(!(candidate_key(a) == candidate_key(c48)));
  BOOST_TEST(CandidateKeyHash{}(candidate_key(a)) == CandidateKeyHash{}(candidate_key(a)));
  BOOST_TEST(CandidateKeyHash{}(candidate_key(a)) != CandidateKeyHash{}(candidate_key(c48)));
  // A chainless depth-two row (a producer that does not state the chain) is a third key.
  auto bare = a;
  bare.composed_recipes.clear();
  BOOST_TEST(!(candidate_key(bare) == candidate_key(a)));
  h.market({a, c48});
  BOOST_TEST(target_views(h.state(), h.instrument).size() == 2u);
  BOOST_TEST(h.state().candidates.at(candidate_key(c48))->conflict == c48.conflict);
  h.apply(MarketUpdate{{}, {}, {}, {candidate_key(a)}}, Producer::market);
  BOOST_TEST(!h.state().candidates.contains(candidate_key(a)));
  BOOST_TEST(h.state().candidates.contains(candidate_key(c48)));
}
