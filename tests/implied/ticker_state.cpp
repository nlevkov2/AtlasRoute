// T4 state, gate, invalidation, crossed-policy and refresh tests
// (ticker-plant spec §§4.2, 7.3, 8, 11.2, 15.2).
//
// Purpose
//   Exercise the core-owned dirty reducer against a real receiver BookStore: permission
//   and lifecycle gates, owner availability/fences, definition conflicts, explicit and
//   combined crosses, asymmetric side knowledge, bounded refresh with continuation,
//   mid-refresh dependency change and publication-pool exhaustion. Every expectation is
//   an independent statement of the specified rule.
#define BOOST_TEST_MODULE AtlasTickerState
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {
// Standard V01 book (A ask 100x5, B bid 98.20x3) plus settle.
void calendar_book(Harness &h) {
  h.event({}, {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}});
  h.settle();
}
bool sp_actionable(const Harness &h) {
  const auto r = local(h.plant->current(), 1);
  return r.size() == 1 && r[0].eligible;
}
} // namespace

BOOST_AUTO_TEST_CASE(nothing_actionable_before_baseline) {
  Harness h;
  const auto &s = h.plant->current();
  BOOST_TEST(s.direct.empty());
  BOOST_TEST(s.local.empty());
  BOOST_TEST((s.aggregate == c::Coverage::unavailable));
  BOOST_TEST(!h.plant->adapter().owner(0).currently_available);
  // Recipes are not READY: they wait for inputs, never report COMPLETE no-liquidity.
  BOOST_TEST((h.plant->recipe_state(RecipeId(1)) == RecipeState::unavailable_input));
}

BOOST_AUTO_TEST_CASE(lifecycle_clock_is_required_and_cutoff_applies) {
  Harness h;
  // OPEN without a core lifecycle clock: unknown lifecycle counts as cut off.
  h.event({Harness::status(basic_ids())},
          {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}});
  h.settle();
  BOOST_TEST((h.plant->recipe_state(RecipeId(1)) == RecipeState::unavailable_input));
  BOOST_TEST((h.plant->coverage(RecipeId(1))->reason == Reason::lifecycle_cutoff));
  (void)h.plant->on_lifecycle_time(h.next_core(), kBeforeCutoff);
  h.settle();
  BOOST_TEST(sp_actionable(h));
  // Past A's cutoff (2026-12-20T20:59:00Z): A-dependent recipes withdraw immediately.
  const auto cutoff = parse_utc_ns("2026-12-20T20:59:00Z").value();
  const auto e = h.plant->on_lifecycle_time(h.next_core(), cutoff);
  BOOST_TEST(e.withdrawn_recipes >= 1u);
  BOOST_TEST(!sp_actionable(h));
  BOOST_TEST((h.plant->recipe_state(RecipeId(1)) == RecipeState::unavailable_input));
  // A lifecycle regression is refused.
  BOOST_TEST(
      (h.plant->on_lifecycle_time(h.next_core(), kBeforeCutoff).reason == Reason::stale_revision));
}

BOOST_AUTO_TEST_CASE(permission_and_state_gates) {
  struct Case {
    TradingState state;
    bool order, implication;
  };
  // VALID/HALTED, VALID/PREOPEN, UNKNOWN state, and implication off with order on.
  for (const auto &cs :
       {Case{TradingState::halted, true, true}, Case{TradingState::preopen, true, true},
        Case{TradingState::unknown, true, true}, Case{TradingState::open, true, false}}) {
    Harness h;
    h.open_all();
    calendar_book(h);
    BOOST_REQUIRE(sp_actionable(h));
    const auto e = h.event({Harness::status({B}, cs.state, cs.order, cs.implication)}, {});
    // Withdrawal is synchronous with the receiver application (before any refresh).
    BOOST_TEST(e.withdrawn_recipes >= 1u);
    BOOST_TEST(!sp_actionable(h));
    BOOST_TEST((h.plant->coverage(RecipeId(1))->reason == Reason::permission_disabled));
    h.settle();
    BOOST_TEST(!sp_actionable(h));
    // Direct B rows follow order permission only: implication off keeps direct trading.
    const auto direct = rows(h.plant->current(), c::OpportunityKind::direct, B, Side::sell);
    BOOST_REQUIRE(direct.size() == 1u);
    BOOST_TEST(direct[0].eligible == (cs.state == TradingState::open && cs.order));
    // Reopening needs a fresh eligibility publication, then a fresh refresh.
    h.event({Harness::status({B})}, {});
    BOOST_TEST(!sp_actionable(h));
    h.settle();
    BOOST_TEST(sp_actionable(h));
  }
}

BOOST_AUTO_TEST_CASE(invalid_owner_withdraws_everything) {
  Harness h;
  h.open_all();
  calendar_book(h);
  // INVALID/OPEN: the receiver invalidates the whole owner (store-published generation).
  auto invalidated =
      h.store->invalidate({}, c::Validity::invalid, c::SynchronizationState::unsynchronized,
                          seq<CoreSeq>(h.core + 1), h.stamp());
  BOOST_REQUIRE(bool(invalidated));
  md::ReducerOutput out;
  out.availability_generations.push_back(invalidated.value());
  md::AvailabilityChange change;
  out.invalidations.push_back(change);
  const auto serial = h.plant->adapter().owner(0).availability_serial;
  const auto e = h.deliver(out);
  BOOST_TEST(e.owner_withdrawn);
  BOOST_TEST(h.plant->adapter().owner(0).availability_serial > serial);
  for (const auto *rows : {&h.plant->current().direct, &h.plant->current().local})
    for (const auto &row : *rows)
      BOOST_TEST(!row.eligible);
  BOOST_TEST((h.plant->current().aggregate == c::Coverage::unavailable));
}

BOOST_AUTO_TEST_CASE(receiver_fence_latches_without_publication) {
  Harness h;
  h.open_all();
  calendar_book(h);
  // The receiver latches its fence (e.g. retention exhaustion) without a generation.
  h.store->fence(c::Validity::stale, c::SynchronizationState::gap_detected);
  const auto e = h.deliver({});
  BOOST_TEST(e.owner_withdrawn);
  BOOST_TEST(!sp_actionable(h));
  // The old generation still says available=true but is never treated as fresh.
  BOOST_TEST(h.store->current()->available);
  BOOST_TEST(!h.plant->adapter().owner(0).currently_available);
  // Plant-side invalidation of an unknown owner is refused without effect.
  BOOST_TEST((h.plant->invalidate(h.next_core(), ChannelId(99), Reason::fault).reason ==
              Reason::owner_mismatch));
}

BOOST_AUTO_TEST_CASE(definition_conflict_quarantines) {
  Harness h;
  h.open_all();
  calendar_book(h);
  md::ReducerOutput out;
  md::VerifiedDefinition def;
  def.instrument = B;
  def.definition_version = 99; // differs from the compiled version
  out.definitions.push_back(def);
  out.commits.push_back(h.store->current());
  h.deliver(out);
  BOOST_TEST(!sp_actionable(h));
  BOOST_TEST((h.plant->recipe_state(RecipeId(1)) == RecipeState::faulted));
  BOOST_TEST((h.plant->coverage(RecipeId(1))->reason == Reason::definition_conflict));
  // Recovery of book data cannot clear a static quarantine.
  h.event({}, {{B, Side::buy, {{9821, 3}}}});
  h.settle();
  BOOST_TEST(!sp_actionable(h));
}

BOOST_AUTO_TEST_CASE(nonmonotone_core_order_fences_owner) {
  Harness h;
  h.open_all();
  calendar_book(h);
  md::ReducerOutput out;
  out.commits.push_back(h.store->current());
  const auto e = h.plant->on_receiver(seq<CoreSeq>(1), ChannelId(kChannel), out, *h.store);
  BOOST_TEST((e.reason == Reason::fault));
  BOOST_TEST(!h.plant->adapter().owner(0).currently_available);
  BOOST_TEST(!sp_actionable(h));
}

BOOST_AUTO_TEST_CASE(explicit_source_cross_blocks_local_use) {
  Harness h;
  h.open_all();
  calendar_book(h);
  BOOST_REQUIRE(sp_actionable(h));
  // A's explicit book crosses (bid 100.50 >= ask 100): A is not a usable local source.
  h.event({}, {{A, Side::buy, {{10050, 1}}}});
  BOOST_TEST(!sp_actionable(h));
  h.settle();
  BOOST_TEST(local(h.plant->current(), 1).size() <= 1u);
  BOOST_TEST((h.plant->coverage(RecipeId(1))->reason == Reason::source_crossed));
  // The original domain rows stay as diagnostics; no price/quantity repair.
  BOOST_TEST(rows(h.plant->current(), c::OpportunityKind::direct, A, Side::sell).size() == 1u);
}

BOOST_AUTO_TEST_CASE(combined_local_versus_native_cross) {
  Harness h;
  h.open_all();
  // SP direct bid 1.85 (a resting SP buyer: SELL SP direct row at 1.85) and local
  // BUY SP 1.80: bid >= ask, so the combined SP envelope is crossed.
  h.event(
      {},
      {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}, {SP, Side::buy, {{185, 2}}}});
  h.settle();
  const auto &s = h.plant->current();
  BOOST_TEST(bool(std::find(s.combined_crossed.begin(), s.combined_crossed.end(), SP) !=
                  s.combined_crossed.end()));
  const auto local_sp = local(s, 1);
  BOOST_REQUIRE(local_sp.size() == 1u);
  BOOST_TEST(!local_sp[0].eligible);
  BOOST_TEST((local_sp[0].reason == Reason::combined_crossed));
  // The native row keeps its kind and numbers but is withheld.
  const auto native = rows(s, c::OpportunityKind::direct, SP, Side::sell);
  BOOST_REQUIRE(native.size() == 1u);
  BOOST_TEST(!native[0].eligible);
  BOOST_TEST(native[0].limit.value() == 185);
  // Resolving the cross (SP bid removed) re-enables only after fresh publication.
  h.event({}, {{SP, Side::buy, {}}});
  h.settle();
  BOOST_TEST(h.plant->current().combined_crossed.empty());
  BOOST_TEST(sp_actionable(h));
}

BOOST_AUTO_TEST_CASE(direct_versus_implied_cross) {
  Harness h;
  h.open_all();
  // Direct A bid 100.10 versus disseminated implied A ask 100.05.
  h.event({}, {{A, Side::buy, {{10010, 1}}},
               {A, Side::sell, {{10005, 1}}, c::BookDomain::disseminated_implied}});
  const auto &s = h.plant->current();
  BOOST_TEST(bool(std::find(s.combined_crossed.begin(), s.combined_crossed.end(), A) !=
                  s.combined_crossed.end()));
  for (const auto &row : s.disseminated)
    if (row.target == A)
      BOOST_TEST(!row.eligible);
}

BOOST_AUTO_TEST_CASE(asymmetric_side_knowledge) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}, {9810, 1}}}});
  h.settle();
  const auto rows1 = local(h.plant->current(), 1);
  BOOST_REQUIRE(!rows1.empty());
  // Each stamp's knowledge comes from its own resting side.
  for (const auto &stamp : rows1[0].sources.values()) {
    if (stamp.instrument == A) {
      BOOST_TEST((stamp.knowledge.resting_side == Side::sell));
      BOOST_TEST(stamp.knowledge.occupied == 1u);
    } else {
      BOOST_TEST((stamp.knowledge.resting_side == Side::buy));
      BOOST_TEST(stamp.knowledge.occupied == 2u);
    }
    BOOST_TEST(stamp.knowledge.published);
  }
  // Implied knowledge copies: depth zero means unpublished scope, not empty liquidity.
  Harness none(PlantBounds{}, 0);
  none.open_all();
  const auto &copy = none.plant->adapter().instrument(*none.universe->slot(A));
  BOOST_TEST(!copy.sides[md::side_index(c::BookDomain::disseminated_implied, Side::sell)]
                  .knowledge.published);
  BOOST_TEST(
      copy.sides[md::side_index(c::BookDomain::explicit_book, Side::sell)].knowledge.published);
}

BOOST_AUTO_TEST_CASE(bounded_refresh_charges_work_and_continues) {
  PlantBounds bounds;
  bounds.fairness_tuples = 1;
  Harness h(bounds);
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}},
               {C, Side::sell, {{9700, 10}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}}});
  // Zero remaining budget makes no progress and claims nothing.
  auto none = h.plant->refresh(h.next_core(), RefreshBudget{0, UINT64_MAX, UINT64_MAX});
  BOOST_TEST(none.work.tuples == 0u);
  BOOST_TEST(none.continuation);
  BOOST_TEST((none.aggregate != c::Coverage::complete));
  // One tuple per slice: every evaluated tuple is charged, each yield is resumable.
  std::uint64_t total = 0;
  int slices = 0;
  while (h.plant->continuation_pending() && slices < 1000) {
    const auto out = h.plant->refresh(h.next_core());
    BOOST_TEST(out.work.tuples <= 1u);
    total += out.work.tuples;
    ++slices;
    // Never COMPLETE while work remains.
    if (out.continuation)
      BOOST_TEST((h.plant->current().aggregate != c::Coverage::complete));
  }
  BOOST_TEST(!h.plant->continuation_pending());
  BOOST_TEST(total == h.plant->counters().tuples);
  // Final result equals an unbounded refresh of the same input.
  Harness full;
  full.open_all();
  full.event({}, {{A, Side::sell, {{10000, 10}}},
                  {C, Side::sell, {{9700, 10}}},
                  {B, Side::buy, {{9820, 1}, {9810, 3}}}});
  full.settle();
  if (!(full.plant->current().content_digest == h.plant->current().content_digest))
    BOOST_TEST(describe(full.plant->current()) == describe(h.plant->current()));
  BOOST_TEST(full.plant->current().content_digest == h.plant->current().content_digest);
  BOOST_TEST((h.plant->current().aggregate == c::Coverage::complete));
}

namespace {
// A book that gives every recipe several labels (two B bid levels make two-lot sources
// split) so label construction and tuple evaluation each need many units.
void deep_book(Harness &h) {
  h.event({}, {{A, Side::sell, {{10000, 10}, {10010, 4}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}},
               {B, Side::sell, {{9830, 6}}},
               {C, Side::sell, {{9700, 10}, {9710, 2}}},
               {C, Side::buy, {{9690, 5}}},
               {D, Side::sell, {{9600, 7}}}});
}
} // namespace

// Regression: refresh used to test only "budget remaining > 0" before an entire label
// build or tuple, then charge its full cost afterwards, so one call could overrun the
// declared check budget (and a recipe whose label build exceeded the label budget could
// never start). Every unit is now admitted before it runs. For each small budget,
// including a single check: no call charges more than its effective limits, every call
// with work pending makes progress (no starvation), a tuple can span calls, and the final
// content and the total charged work equal one unbounded refresh of the same input.
BOOST_AUTO_TEST_CASE(small_budgets_never_overrun_and_resume_deterministically) {
  Harness full;
  full.open_all();
  deep_book(full);
  full.settle();
  const auto &reference = full.plant->counters();
  BOOST_REQUIRE((full.plant->current().aggregate == c::Coverage::complete));
  BOOST_REQUIRE(reference.checks > 0u);
  constexpr auto inf = UINT64_MAX;
  const std::vector<RefreshBudget> budgets{{inf, inf, 1}, {1, 1, 1}, {inf, 1, inf},
                                           {1, inf, 2},   {3, 2, 5}, {inf, inf, 7}};
  for (const auto &budget : budgets) {
    BOOST_TEST_CONTEXT("budget tuples=" << budget.tuples << " labels=" << budget.labels
                                        << " checks=" << budget.checks) {
      Harness h;
      h.open_all();
      deep_book(h);
      const auto &bounds = h.universe->bounds;
      const auto tuple_cap =
          std::min({budget.tuples, bounds.refresh_tuples, bounds.fairness_tuples});
      const auto check_cap =
          std::min({budget.checks, bounds.refresh_checks, bounds.fairness_checks});
      const auto label_cap = std::min(budget.labels, bounds.refresh_labels);
      std::uint64_t calls = 0, tuples = 0, labels = 0, checks = 0;
      while (h.plant->continuation_pending() && calls < 200000) {
        const auto out = h.plant->refresh(h.next_core(), budget);
        ++calls;
        BOOST_TEST(out.work.tuples <= tuple_cap);
        BOOST_TEST(out.work.checks <= check_cap);
        BOOST_TEST(out.work.labels <= label_cap);
        // Progress: some unit was charged or some recipe changed state.
        BOOST_TEST((out.work.tuples + out.work.labels + out.work.checks + out.recipes_completed) >
                   0u);
        tuples += out.work.tuples;
        labels += out.work.labels;
        checks += out.work.checks;
        if (out.continuation)
          BOOST_TEST((h.plant->current().aggregate != c::Coverage::complete));
      }
      BOOST_REQUIRE(!h.plant->continuation_pending());
      // With one check per call, every tuple (at least one slice plus one capacity key,
      // i.e. two checks) necessarily spans calls; the call count proves it.
      if (budget.checks == 1)
        BOOST_TEST(calls >= reference.checks);
      // Deterministic: identical content and identical total charged work.
      BOOST_TEST(h.plant->current().content_digest == full.plant->current().content_digest);
      BOOST_TEST(tuples == reference.tuples);
      BOOST_TEST(labels == reference.labels);
      BOOST_TEST(checks == reference.checks);
      BOOST_TEST(h.plant->counters().recipe_faults == 0u);
      BOOST_TEST(h.plant->counters().digest_buffer_overruns == 0u);
    }
  }
}

// Default budgets are still capped by core fairness per call (64 tuples / 256 checks),
// and a refreshing recipe whose label set is incomplete reports inexact remaining work.
BOOST_AUTO_TEST_CASE(fairness_caps_every_default_call) {
  Harness h;
  h.open_all();
  deep_book(h);
  const auto &bounds = h.universe->bounds;
  for (int i = 0; i < 10000 && h.plant->continuation_pending(); ++i) {
    const auto out = h.plant->refresh(h.next_core());
    BOOST_TEST(out.work.tuples <= bounds.fairness_tuples);
    BOOST_TEST(out.work.checks <= bounds.fairness_checks);
  }
  BOOST_TEST(!h.plant->continuation_pending());
  // Stop inside a label build: one check reaches the first residual level only.
  Harness p;
  p.open_all();
  deep_book(p);
  (void)p.plant->refresh(p.next_core(), RefreshBudget{UINT64_MAX, UINT64_MAX, 1});
  // The yielded call completed nothing and so published nothing; a gate-neutral lifecycle
  // tick publishes the in-progress coverage.
  bool inexact = false;
  (void)p.plant->on_lifecycle_time(p.next_core(), kBeforeCutoff);
  for (const auto &coverage : p.plant->current().recipes)
    if (coverage.state == RecipeState::refreshing)
      inexact = !coverage.remaining_is_exact && coverage.reason == Reason::remaining_unknown;
  BOOST_TEST(inexact);
}

BOOST_AUTO_TEST_CASE(mid_refresh_change_discards_provisional_rows) {
  PlantBounds bounds;
  bounds.fairness_tuples = 1;
  Harness h(bounds);
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}},
               {C, Side::sell, {{9700, 10}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}}});
  // Advance until recipe 4 (two tuples) is in progress, then change B mid-batch.
  bool changed = false;
  for (int i = 0; i < 200 && h.plant->continuation_pending(); ++i) {
    h.plant->refresh(h.next_core());
    if (h.plant->recipe_state(RecipeId(4)) == RecipeState::refreshing) {
      h.event({}, {{B, Side::buy, {{9830, 1}, {9810, 3}}}});
      changed = true;
      break;
    }
  }
  BOOST_REQUIRE(changed);
  BOOST_TEST((h.plant->recipe_state(RecipeId(4)) == RecipeState::dirty));
  BOOST_TEST(h.plant->counters().recipe_restarts >= 1u);
  h.settle();
  // Only post-change labels survive: 100 - 98.30 - 98.10 + 97 = 0.60 and 0.80.
  const auto bf = local(h.plant->current(), 4);
  BOOST_REQUIRE(bf.size() == 2u);
  BOOST_TEST(bf[0].theoretical == q(60, 100));
  BOOST_TEST(bf[1].theoretical == q(80, 100));
  for (const auto &row : bf)
    for (const auto &use : row.consumption.values())
      BOOST_TEST(use.key.price.coefficient != 9820);
}

BOOST_AUTO_TEST_CASE(publication_pool_exhaustion_latches_owner) {
  PlantBounds bounds;
  bounds.publication_slots = 2;
  bounds.snapshot_handles = 4;
  Harness h(bounds);
  h.open_all();
  calendar_book(h);
  // Lease the current publication; with two slots one free slot remains.
  auto first = h.plant->acquire_snapshot();
  BOOST_REQUIRE(bool(first));
  h.event({}, {{B, Side::buy, {{9821, 3}}}});
  auto second = h.plant->acquire_snapshot();
  BOOST_REQUIRE(bool(second));
  const auto held_digest = h.plant->view(first.value())->digest;
  // Both slots are leased: the next publication cannot stage and latches the owner.
  const auto e = h.event({}, {{B, Side::buy, {{9822, 3}}}});
  BOOST_TEST(!e.published);
  BOOST_TEST((e.publication_failure == Reason::snapshot_pool_exhausted));
  BOOST_TEST(!h.plant->adapter().owner(0).currently_available);
  // Leased bytes are unchanged.
  BOOST_TEST(h.plant->view(first.value())->digest == held_digest);
  // Releasing restores publication on the next application.
  BOOST_TEST((h.plant->release_snapshot(first.value()) == Reason::none));
  BOOST_TEST((h.plant->release_snapshot(first.value()) == Reason::stale_handle));
  BOOST_TEST(h.plant->view(first.value()) == nullptr);
  const auto ok = h.event({}, {{B, Side::buy, {{9823, 3}}}});
  BOOST_TEST(ok.published);
  BOOST_TEST(h.plant->adapter().owner(0).currently_available);
  BOOST_TEST((h.plant->release_snapshot(second.value()) == Reason::none));
}

BOOST_AUTO_TEST_CASE(snapshot_handles_are_bounded) {
  PlantBounds bounds;
  bounds.snapshot_handles = 2;
  Harness h(bounds);
  h.open_all();
  auto a = h.plant->acquire_snapshot();
  auto b = h.plant->acquire_snapshot();
  BOOST_REQUIRE(bool(a));
  BOOST_REQUIRE(bool(b));
  auto c3 = h.plant->acquire_snapshot();
  BOOST_TEST(!c3);
  BOOST_TEST((c3.error() == Reason::snapshot_pool_exhausted));
  BOOST_TEST(h.plant->counters().handle_high_water == 2u);
  (void)h.plant->release_snapshot(a.value());
  (void)h.plant->release_snapshot(b.value());
  BOOST_TEST(h.plant->counters().active_handles == 0u);
}

BOOST_AUTO_TEST_CASE(lineage_change_withdraws_and_rekeys) {
  Harness h;
  h.open_all();
  calendar_book(h);
  const auto before = local(h.plant->current(), 1);
  BOOST_REQUIRE(before.size() == 1u);
  const auto old_lineage = before[0].consumption[0].key.lineage_epoch;
  BOOST_REQUIRE(bool(h.store->advance_lineage()));
  const auto e = h.event({}, {{A, Side::sell, {{10000, 5}}}});
  BOOST_TEST(e.withdrawn_recipes >= 1u);
  h.settle();
  const auto after = local(h.plant->current(), 1);
  BOOST_REQUIRE(after.size() == 1u);
  BOOST_TEST(after[0].consumption[0].key.lineage_epoch != old_lineage);
  // Old-lineage keys no longer resolve to raw quantity.
  BOOST_TEST(!h.plant->raw_quantity(before[0].consumption[0].key).has_value());
}

BOOST_AUTO_TEST_CASE(trace_records_stages) {
  Harness h;
  h.open_all();
  calendar_book(h);
  bool accepted = false, published = false, completed = false;
  for (const auto &r : h.plant->trace().records()) {
    accepted = accepted || r.stage == PlantStage::receiver_view_accepted;
    published = published || r.stage == PlantStage::candidate_publication;
    completed = completed || r.stage == PlantStage::refresh_completed;
    BOOST_TEST(r.cause_missing);
  }
  BOOST_TEST(accepted);
  BOOST_TEST(published);
  BOOST_TEST(completed);
  BOOST_TEST(std::string(stage_name(PlantStage::candidate_publication)) == "CANDIDATE_PUBLICATION");
  BOOST_TEST(std::string(reason_name(Reason::off_grid_out_allocation_unsupported)) ==
             "OFF_GRID_OUT_ALLOCATION_UNSUPPORTED");
}
