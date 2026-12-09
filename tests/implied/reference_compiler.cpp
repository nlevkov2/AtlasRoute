// T1 reference compiler tests (ticker-plant spec §§3.1, 5, 11.1, 15.1 V15).
//
// Purpose
//   Prove that `compile` admits exactly the 13 BASIC_CL_DEPTH1_V1 records over the
//   committed v2 catalog with the compiled quote kernels, sides, quanta and owner bindings
//   written below by hand from rules.json/catalog.json, that it is deterministic, and
//   that every unsupported selection refuses (or, in explicit analytic-partial mode, is
//   named as an exclusion). Expected values are independent of the implementation.
//   The memory-ledger cases show admission prices exactly what TickerPlant::create
//   reserves, including under a small candidate-retention cap and at the byte limit.
#define BOOST_TEST_MODULE AtlasImpliedReferenceCompiler
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {
const CompiledBasicRecipe &recipe(const CompiledUniverse &u, std::uint32_t id) {
  for (const auto &r : u.recipes)
    if (r.id.value() == id)
      return r;
  BOOST_FAIL("recipe not compiled");
  throw 0;
}
std::string compile_code(const EffectiveSettings &s, const SupportSelection &sel,
                         PlantBounds b = {}) {
  auto r = compile(catalog(), catalog_ref(s), s, sel, b);
  return r ? std::string("OK") : r.error().code;
}
} // namespace

BOOST_AUTO_TEST_CASE(basic_universe_is_exactly_thirteen_records) {
  const auto u = compile_basic();
  std::vector<std::uint32_t> ids;
  for (const auto &r : u->recipes)
    ids.push_back(r.id.value());
  BOOST_TEST((ids == std::vector<std::uint32_t>{1, 2, 3, 4, 5, 6, 7, 27, 28, 47, 48, 49, 50}));
  BOOST_TEST(u->instruments.size() == 11u);
  BOOST_TEST(u->manifest.label == "BASIC_CL_DEPTH1_V1");
  BOOST_TEST(!u->manifest.partial);
  // Deferred families are always named, never silently absent.
  BOOST_TEST(u->manifest.exclusions.size() >= 7u);
  for (const auto &i : u->instruments) {
    BOOST_TEST(i.direct_supported);
    BOOST_TEST(i.owner_index == 0u);
  }
  BOOST_TEST(u->owners.size() == 1u);
  BOOST_TEST(u->owners[0].channel.value() == kChannel);
}

BOOST_AUTO_TEST_CASE(compiled_kernels_match_hand_derived_equations) {
  const auto u = compile_basic();
  // Recipe 1: BUY SP IN = ask(A) - bid(B): source BUY A consumes A asks (resting SELL),
  // source SELL B consumes B bids (resting BUY). w = sign*n = (+1, -1), D = 1, c = 0.
  const auto &r1 = recipe(*u, 1);
  BOOST_TEST(r1.target == SP);
  BOOST_TEST((r1.side == Side::buy));
  BOOST_TEST(r1.target_quantum == 1);
  BOOST_REQUIRE(r1.sources.size() == 2u);
  BOOST_TEST(r1.sources[0].instrument == A);
  BOOST_TEST((r1.sources[0].resting_side == Side::sell));
  BOOST_TEST(r1.sources[0].weight == q(1));
  BOOST_TEST(r1.sources[1].instrument == B);
  BOOST_TEST((r1.sources[1].resting_side == Side::buy));
  BOOST_TEST(r1.sources[1].weight == q(-1));
  BOOST_TEST(r1.divisor == q(1));
  BOOST_TEST(r1.constant == q(0));
  BOOST_TEST(!r1.inverse_kernel);
  // Recipe 3: BUY AQ = -bid(A) + ask(B). Signs come from AQ's own definition.
  const auto &r3 = recipe(*u, 3);
  BOOST_TEST(r3.sources[0].weight == q(-1));
  BOOST_TEST((r3.sources[0].resting_side == Side::buy));
  BOOST_TEST(r3.sources[1].weight == q(1));
  BOOST_TEST((r3.sources[1].resting_side == Side::sell));
  // Recipe 4: BF = ask(A) - 2*bid(B) + ask(C): B quantity 2 and weight -2.
  const auto &r4 = recipe(*u, 4);
  BOOST_TEST(r4.sources[1].quantity == 2);
  BOOST_TEST(r4.sources[1].weight == q(-2));
  // Recipe 6: R = 2*ask(A) - bid(B).
  const auto &r6 = recipe(*u, 6);
  BOOST_TEST(r6.sources[0].quantity == 2);
  BOOST_TEST(r6.sources[0].weight == q(2));
  // Recipe 7: BUY A OUT q=2 from one R ask and one B ask, Q = (P_R + P_B)/2.
  const auto &r7 = recipe(*u, 7);
  BOOST_TEST(r7.target == A);
  BOOST_TEST(r7.target_quantum == 2);
  BOOST_TEST(r7.inverse_kernel);
  // Stored normalized: w/D = 1/2 per source, i.e. Q = (P_R + P_B)/2.
  BOOST_TEST(r7.sources[0].instrument == R);
  BOOST_TEST(r7.sources[0].quantity == 1);
  BOOST_TEST(divide(r7.sources[0].weight, r7.divisor).value() == q(1, 2));
  BOOST_TEST(r7.sources[1].instrument == B);
  BOOST_TEST(divide(r7.sources[1].weight, r7.divisor).value() == q(1, 2));
  // Recipe 47: BUY B OUT = ask(S23) + ask(C). Recipe 49: BUY C OUT = ask(B) - bid(S23).
  const auto &r47 = recipe(*u, 47);
  BOOST_TEST(r47.target == B);
  BOOST_TEST(r47.sources[0].weight == q(1));
  BOOST_TEST(r47.sources[1].weight == q(1));
  const auto &r49 = recipe(*u, 49);
  BOOST_TEST(r49.target == C);
  BOOST_TEST(r49.sources[0].instrument == B);
  BOOST_TEST(r49.sources[0].weight == q(1));
  BOOST_TEST(r49.sources[1].instrument == S23);
  BOOST_TEST(r49.sources[1].weight == q(-1));
  BOOST_TEST((r49.sources[1].resting_side == Side::buy));
  // Recipe 50 (SELL C OUT) reverses every transaction side: bid(B) - ask(S23).
  const auto &r50 = recipe(*u, 50);
  BOOST_TEST((r50.side == Side::sell));
  BOOST_TEST((r50.sources[0].resting_side == Side::buy));
  BOOST_TEST((r50.sources[1].resting_side == Side::sell));
}

BOOST_AUTO_TEST_CASE(proportional_value_and_exposure_proofs) {
  const auto u = compile_basic();
  // ratio*multiplier = K*w/D: CL signed-affine strategies have K = 1000, c = 0.
  for (const auto id : {SP, SD, AQ, BF, CF, R, S23}) {
    const auto &i = u->instruments[*u->slot(id)];
    BOOST_TEST(i.proportional);
    BOOST_TEST(i.value_per_quote == q(1000));
  }
  // SP exposure: +1 M01, -1 M02 per lot; outright A exposes +1 M01.
  const auto &sp = u->instruments[*u->slot(SP)].exposure;
  BOOST_REQUIRE(sp.size() == 2u);
  BOOST_TEST(sp[0].key.value() == 1u);
  BOOST_TEST(sp[0].amount == q(1));
  BOOST_TEST(sp[1].key.value() == 2u);
  BOOST_TEST(sp[1].amount == q(-1));
  // Recipe 7 per bundle delivers +2 M01 (two A), independent of the R/B consumption.
  const auto &r7 = recipe(*u, 7);
  BOOST_REQUIRE(r7.per_bundle.size() == 1u);
  BOOST_TEST(r7.per_bundle[0].amount == q(2));
  // Reverse dependencies: B feeds recipes 1..7, 27, 28, 47..50 (targets and sources).
  BOOST_TEST(u->instruments[*u->slot(B)].dependents.size() == 13u);
}

BOOST_AUTO_TEST_CASE(compile_is_deterministic) {
  const auto a = compile_basic();
  const auto b = compile_basic();
  BOOST_TEST(a->universe_digest == b->universe_digest);
  BOOST_TEST(a->universe_json == b->universe_json);
  // The memory envelope is computed from the actual record size.
  BOOST_TEST(a->envelope.record_bytes == sizeof(OpportunityRecord));
  BOOST_TEST(a->envelope.total_bytes <= a->envelope.budget_bytes);
}

BOOST_AUTO_TEST_CASE(v15_unsupported_selection_refuses_or_is_named) {
  const auto s = settings();
  // Recipe 8 (EA) is outside the basic 13: required selection refuses.
  auto sel = basic_cl_selection();
  sel.recipes.push_back(RecipeId(8));
  BOOST_TEST(compile_code(s, sel) == "UNSUPPORTED_CONSTRUCTION");
  // Explicit analytic partial mode names the exclusion and marks coverage PARTIAL.
  sel.analytic_partial = true;
  auto partial = compile(catalog(), catalog_ref(s), s, sel, {});
  BOOST_REQUIRE(bool(partial));
  BOOST_TEST(partial.value()->manifest.partial);
  BOOST_TEST(partial.value()->recipes.size() == 13u);
  // A full FUTURES_BASE profile request needs unsupported recipes.
  auto full = basic_cl_selection();
  full.require_full_profile = true;
  BOOST_TEST(compile_code(s, full) == "UNSUPPORTED_CONSTRUCTION");
  // FUTURES_DEEP (profile 2) does not list 47..50: it cannot supply profile 1's OUT
  // recipes by name.
  auto deep = basic_cl_selection();
  deep.profile = ProfileId(2);
  BOOST_TEST(compile_code(s, deep) != "OK");
  // A recipe that is not in its target's legal_recipes (recipe 9 strip) refuses too.
  auto strip = basic_cl_selection();
  strip.recipes.push_back(RecipeId(9));
  BOOST_TEST(compile_code(s, strip) == "UNSUPPORTED_CONSTRUCTION");
}

BOOST_AUTO_TEST_CASE(admission_preconditions_refuse) {
  auto s = settings();
  s.settings_revision = 0;
  BOOST_TEST(compile_code(s, basic_cl_selection()) == "UNSUPPORTED_CONSTRUCTION");
  s = settings();
  // An owner allowlist missing a source instrument is an owner mismatch.
  s.owners[0].allowlist.erase(
      std::find(s.owners[0].allowlist.begin(), s.owners[0].allowlist.end(), B));
  BOOST_TEST(compile_code(s, basic_cl_selection()) == "OWNER_MISMATCH");
  s = settings();
  auto wrong_run = catalog_ref(s);
  wrong_run.run = RunId::generated(41, 99).value();
  BOOST_TEST(!compile(catalog(), wrong_run, s, basic_cl_selection(), {}));
  auto deep_levels = basic_cl_selection();
  deep_levels.searched_levels = 6;
  BOOST_TEST(compile_code(s, deep_levels) == "UNSUPPORTED_CONSTRUCTION");
  auto depth_two = basic_cl_selection();
  depth_two.composition_depth = 2;
  BOOST_TEST(compile_code(s, depth_two) == "UNSUPPORTED_CONSTRUCTION");
  PlantBounds tiny;
  tiny.admitted.pool_bytes = 4096;
  BOOST_TEST(compile_code(s, basic_cl_selection(), tiny) == "MEMORY_ADMISSION");
}

// Regression: admission priced local rows at the capped retention bound while the plant
// reserved every recipe's full theoretical tuple capacity, so the admitted envelope
// understated the real allocation. With a tiny candidate cap and a large theoretical
// tuple total, the plant's actual reservation must now equal the admitted ledger item for
// item, local storage must be the capped shared table, and retention at runtime must stay
// inside it (deterministic retained prefix, READY_PARTIAL / CANDIDATE_LIMIT).
BOOST_AUTO_TEST_CASE(ledger_equals_reservation_under_small_retention_cap) {
  const auto base = compile_basic();
  std::uint64_t theoretical = 0, largest = 0;
  for (const auto &r : base->recipes) {
    theoretical += r.max_tuples;
    largest = std::max(largest, r.max_tuples);
  }
  PlantBounds bounds;
  bounds.admitted.candidates = static_cast<std::uint32_t>(base->envelope.direct_capacity +
                                                          base->envelope.disseminated_capacity + 3);
  Harness h(bounds);
  const auto &env = h.universe->envelope;
  BOOST_TEST(env.local_capacity == 3u);
  BOOST_TEST(env.local_retention_limited);
  BOOST_TEST(theoretical > 100u * env.local_capacity);
  BOOST_TEST(env.staging_capacity == largest);
  const std::uint64_t record = sizeof(OpportunityRecord);
  BOOST_TEST(env.working_bytes ==
             (env.direct_capacity + env.disseminated_capacity + env.local_capacity) * record);
  BOOST_TEST(env.staging_bytes == largest * record);
  // Item sums are consistent and the plant reserved exactly the admitted subtotal.
  BOOST_TEST(env.plant_reserved_bytes ==
             env.snapshot_bytes + env.working_bytes + env.staging_bytes + env.recipe_table_bytes +
                 env.hold_bytes + env.handle_bytes + env.trace_bytes + env.scratch_bytes +
                 env.adapter_bytes + env.object_bytes + env.digest_buffer_bytes + 1);
  BOOST_TEST(env.total_bytes == env.plant_reserved_bytes + env.universe_bytes + env.job_copy_bytes);
  BOOST_TEST(h.plant->reserved_bytes() == env.plant_reserved_bytes);
  BOOST_TEST(env.hold_bytes == HoldTable::ledger_bytes(env.hold_rows, env.lock_rows));
  BOOST_TEST(h.plant->holds().reserved_bytes() == env.hold_bytes);
  BOOST_TEST(h.plant->adapter().reserved_bytes() == env.adapter_bytes);

  // Runtime: more feasible tuples than the cap. Retention keeps a deterministic prefix
  // inside the shared table and never grows any reservation.
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}, {10010, 4}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}},
               {B, Side::sell, {{9830, 6}}},
               {C, Side::sell, {{9700, 10}, {9710, 2}}},
               {C, Side::buy, {{9690, 5}}}});
  h.settle();
  const auto &snapshot = h.plant->current();
  BOOST_TEST(snapshot.local.size() <= 3u);
  std::uint64_t retained = 0;
  bool partial = false;
  for (const auto &coverage : snapshot.recipes) {
    retained += coverage.retained;
    partial = partial || (coverage.state == RecipeState::ready_partial &&
                          coverage.reason == Reason::candidate_limit);
  }
  BOOST_TEST(retained == snapshot.local.size());
  BOOST_TEST(partial);
  BOOST_TEST((snapshot.aggregate != c::Coverage::complete));
  BOOST_TEST(h.plant->reserved_bytes() == env.plant_reserved_bytes);
  BOOST_TEST(h.plant->counters().digest_buffer_overruns == 0u);
  // The same input under the same bounds retains the identical prefix.
  Harness again(bounds);
  again.open_all();
  again.event({}, {{A, Side::sell, {{10000, 10}, {10010, 4}}},
                   {B, Side::buy, {{9820, 1}, {9810, 3}}},
                   {B, Side::sell, {{9830, 6}}},
                   {C, Side::sell, {{9700, 10}, {9710, 2}}},
                   {C, Side::buy, {{9690, 5}}}});
  again.settle();
  BOOST_TEST(again.plant->current().content_digest == snapshot.content_digest);
}

// Admission at the byte limit: a budget equal to the ledger total admits (and the plant
// is created inside it); one byte less refuses MEMORY_ADMISSION. The capped-retention
// configuration fits a budget that the default 8192-candidate configuration does not,
// which shows admission prices the capped table rather than theoretical capacity.
BOOST_AUTO_TEST_CASE(admission_at_the_byte_limit) {
  const auto s = settings();
  const auto base = compile_basic();
  PlantBounds small;
  small.admitted.candidates = static_cast<std::uint32_t>(base->envelope.direct_capacity +
                                                         base->envelope.disseminated_capacity + 3);
  const auto total = compile_basic(small)->envelope.total_bytes;
  BOOST_TEST(total < base->envelope.total_bytes);
  auto exact = small;
  exact.plant_byte_budget = total;
  BOOST_TEST(compile_code(s, basic_cl_selection(), exact) == "OK");
  Harness h(exact);
  BOOST_TEST(h.plant->reserved_bytes() <= h.universe->envelope.budget_bytes);
  auto under = small;
  under.plant_byte_budget = total - 1;
  BOOST_TEST(compile_code(s, basic_cl_selection(), under) == "MEMORY_ADMISSION");
  // The default retention bound does not fit the small configuration's exact budget.
  PlantBounds wide;
  wide.plant_byte_budget = total;
  BOOST_TEST(compile_code(s, basic_cl_selection(), wide) == "MEMORY_ADMISSION");
  // Every reserved item depends on its own bound: more trace records cost exactly their
  // record size each.
  auto traced = small;
  traced.trace_records = small.trace_records + 10;
  BOOST_TEST(compile_basic(traced)->envelope.total_bytes == total + 10 * sizeof(PlantTraceRecord));
}

BOOST_AUTO_TEST_CASE(utc_parser_is_exact) {
  BOOST_TEST(parse_utc_ns("1970-01-01T00:00:00Z").value() == 0);
  BOOST_TEST(parse_utc_ns("2026-12-08T00:00:00Z").value() == kBeforeCutoff);
  BOOST_TEST(!parse_utc_ns("2026-13-01T00:00:00Z"));
  BOOST_TEST(!parse_utc_ns("2026-12-08 00:00:00"));
}
