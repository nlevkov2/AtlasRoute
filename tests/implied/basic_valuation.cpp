// T2/T3 known-answer valuation tests (ticker-plant spec §§6, 7, 15.1 V01–V09, V14).
//
// Purpose
//   Drive the real receiver BookStore and the plant with the worked §6.6 inputs and
//   compare published rows with values derived by hand in the comments (exact
//   rationals; no floating point). Quote, native quantities, capacity, resource keys,
//   value/fee quantities and display/limit semantics are asserted separately.
#define BOOST_TEST_MODULE AtlasImpliedBasic
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"
#include <atlas/core/ticks.hpp>

using namespace ticker_test;

namespace {
// The one row for a local recipe, asserting uniqueness when requested.
std::vector<OpportunityRecord> settled_local(Harness &h, std::uint32_t recipe) {
  h.settle();
  return local(h.plant->current(), recipe);
}
bool has_key(const OpportunityRecord &row, InstrumentId id, Side resting, std::int64_t price,
             std::int64_t lots) {
  for (const auto &use : row.consumption.values())
    if (use.key.instrument == id && use.key.side == resting && use.key.price.coefficient == price &&
        use.lots_per_bundle == lots &&
        use.key.known_source_domain == static_cast<std::uint32_t>(c::BookDomain::explicit_book))
      return true;
  return false;
}
} // namespace

BOOST_AUTO_TEST_CASE(v01_calendar_buy) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}}, {B, Side::buy, {{9820, 3}}}});
  const auto rows1 = settled_local(h, 1);
  BOOST_REQUIRE(rows1.size() == 1u);
  const auto &row = rows1[0];
  // ask(A) - bid(B) = 100 - 98.20 = 1.80, q = 1, capacity min(5, 3) = 3 bundles.
  BOOST_TEST(row.theoretical == q(180, 100));
  BOOST_TEST(row.target_quantum == 1);
  BOOST_TEST(row.maximum_bundles == 3);
  BOOST_TEST(row.minimum_bundles == 1);
  BOOST_TEST(row.eligible);
  BOOST_TEST((row.actionability == c::Actionability::lab_native));
  BOOST_TEST(row.limit.value() == 180);
  BOOST_TEST(row.displayed.value() == 180);
  // Keys name the RESTING side: A/explicit/SELL/100 and B/explicit/BUY/98.20.
  BOOST_REQUIRE(row.consumption.size() == 2u);
  BOOST_TEST(has_key(row, A, Side::sell, 10000, 1));
  BOOST_TEST(has_key(row, B, Side::buy, 9820, 1));
  // Delivered leaf vector (1, -1) per bundle at exact source prices.
  BOOST_REQUIRE(row.witness.target_leaves.size() == 2u);
  BOOST_TEST(row.witness.target_leaves[0].signed_lots == 1);
  BOOST_TEST(row.witness.target_leaves[0].price == q(100));
  BOOST_TEST(row.witness.target_leaves[1].signed_lots == -1);
  BOOST_TEST(row.witness.target_leaves[1].price == q(9820, 100));
  // Friction against references 99/98: 1000*((100-99) - (98.20-98)) = 800 USD.
  const std::vector<AllocatedPrice> refs{{q(99), A, {}}, {q(98), B, {}}};
  const auto friction = price_friction(h.plant->universe(), row, refs);
  BOOST_REQUIRE(friction.has_value());
  BOOST_TEST(friction->amount == q(800));
  // Not the displayed spread 1.80, and not 1800 USD.
  BOOST_TEST(friction->amount != q(1800));
  // No SP SELL row exists: no SELL SP recipe is declared.
  BOOST_TEST(rows(h.plant->current(), c::OpportunityKind::local_derived, SP, Side::sell).empty());
}

BOOST_AUTO_TEST_CASE(v02_reverse_calendar_and_aq) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::buy, {{9990, 4}}}, {B, Side::sell, {{9830, 4}}}});
  h.settle();
  const auto &s = h.plant->current();
  // Mathematical SP bid 99.90-98.30 = 1.60 exists, but no declared SELL SP recipe: no
  // executable SP SELL row, and recipe 1 (BUY SP) has no A ask / B bid to consume.
  BOOST_TEST(rows(s, c::OpportunityKind::local_derived, SP, Side::sell).empty());
  BOOST_TEST(local(s, 1).empty());
  // AQ BUY = -bid(A) + ask(B) = -99.90 + 98.30 = -1.60.
  const auto aq = local(s, 3);
  BOOST_REQUIRE(aq.size() == 1u);
  BOOST_TEST(aq[0].theoretical == q(-160, 100));
  BOOST_TEST(aq[0].limit.value() == -160);
  BOOST_TEST(aq[0].eligible);
  BOOST_TEST(has_key(aq[0], A, Side::buy, 9990, 1));
  BOOST_TEST(has_key(aq[0], B, Side::sell, 9830, 1));
}

BOOST_AUTO_TEST_CASE(v03_second_calendar_out) {
  Harness h;
  h.open_all();
  h.event({}, {{S23, Side::sell, {{110, 4}}},
               {S23, Side::buy, {{100, 2}}},
               {C, Side::sell, {{9700, 6}}},
               {B, Side::sell, {{9820, 3}}}});
  h.settle();
  const auto &s = h.plant->current();
  // Recipe 47 BUY B = ask(S23) + ask(C) = 1.10 + 97 = 98.10, capacity min(4, 6) = 4.
  const auto r47 = local(s, 47);
  BOOST_REQUIRE(r47.size() == 1u);
  BOOST_TEST(r47[0].theoretical == q(9810, 100));
  BOOST_TEST(r47[0].maximum_bundles == 4);
  BOOST_TEST(has_key(r47[0], S23, Side::sell, 110, 1));
  BOOST_TEST(has_key(r47[0], C, Side::sell, 9700, 1));
  // Recipe 49 BUY C = ask(B) - bid(S23) = 98.20 - 1.00 = 97.20, capacity min(3, 2) = 2.
  const auto r49 = local(s, 49);
  BOOST_REQUIRE(r49.size() == 1u);
  BOOST_TEST(r49[0].theoretical == q(9720, 100));
  BOOST_TEST(r49[0].maximum_bundles == 2);
  BOOST_TEST(has_key(r49[0], B, Side::sell, 9820, 1));
  BOOST_TEST(has_key(r49[0], S23, Side::buy, 100, 1));
  // Reverse records 48/50 need bids of C / B: none exist, so no row is fabricated from
  // the ask side.
  BOOST_TEST(local(s, 48).empty());
  BOOST_TEST(local(s, 50).empty());
  // OUT target leaf is the target itself, sign*q at the solved price.
  BOOST_REQUIRE(r47[0].witness.target_leaves.size() == 1u);
  BOOST_TEST(r47[0].witness.target_leaves[0].instrument == B);
  BOOST_TEST(r47[0].witness.target_leaves[0].signed_lots == 1);
}

BOOST_AUTO_TEST_CASE(v03_reverse_side_records_use_bids) {
  Harness h;
  h.open_all();
  // SELL B OUT (48) = bid(S23) + bid(C); SELL C OUT (50) = bid(B) - ask(S23).
  h.event({}, {{S23, Side::buy, {{100, 5}}},
               {S23, Side::sell, {{120, 5}}},
               {C, Side::buy, {{9690, 2}}},
               {B, Side::buy, {{9800, 7}}}});
  h.settle();
  const auto &s = h.plant->current();
  const auto r48 = local(s, 48);
  BOOST_REQUIRE(r48.size() == 1u);
  BOOST_TEST(r48[0].theoretical == q(9790, 100)); // 1.00 + 96.90
  BOOST_TEST(r48[0].maximum_bundles == 2);
  BOOST_TEST((r48[0].side == Side::sell));
  const auto r50 = local(s, 50);
  BOOST_REQUIRE(r50.size() == 1u);
  BOOST_TEST(r50[0].theoretical == q(9680, 100)); // 98.00 - 1.20
  BOOST_TEST(r50[0].maximum_bundles == 5);
  BOOST_TEST(r50[0].witness.target_leaves[0].signed_lots == -1);
}

BOOST_AUTO_TEST_CASE(v04_split_butterfly) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}},
               {C, Side::sell, {{9700, 10}}},
               {B, Side::buy, {{9820, 1}, {9810, 3}}}});
  const auto bf = settled_local(h, 4);
  // Split: 100 - 98.20 - 98.10 + 97 = 0.70 (cap 1); homogeneous lower: 100 - 2*98.10 + 97
  // = 0.80 (cap floor(3/2) = 1). The two-at-98.20 tuple is impossible (one lot) and the
  // fictitious average 98.15 never appears as a resource.
  BOOST_REQUIRE(bf.size() == 2u);
  BOOST_TEST(bf[0].theoretical == q(70, 100));
  BOOST_TEST(bf[0].maximum_bundles == 1);
  BOOST_TEST(has_key(bf[0], B, Side::buy, 9820, 1));
  BOOST_TEST(has_key(bf[0], B, Side::buy, 9810, 1));
  BOOST_TEST(bf[1].theoretical == q(80, 100));
  BOOST_TEST(bf[1].maximum_bundles == 1);
  BOOST_TEST(has_key(bf[1], B, Side::buy, 9810, 2));
  for (const auto &row : bf)
    for (const auto &use : row.consumption.values())
      BOOST_TEST(use.key.price.coefficient != 9815);
  // Joint B use (1 at 98.20, 3 at 98.10) admits one of each, but not two 0.80 bundles.
  const auto lookup = [](const void *p, const c::PrimitiveResourceKey &k) {
    return static_cast<const TickerPlant *>(p)->raw_quantity(k);
  };
  std::vector<PortfolioEntry> both{{&bf[0], 1}, {&bf[1], 1}};
  BOOST_TEST((check_portfolio(both, h.plant->holds(), lookup, h.plant.get()) == Reason::none));
  std::vector<PortfolioEntry> twice{{&bf[1], 2}};
  BOOST_TEST(
      (check_portfolio(twice, h.plant->holds(), lookup, h.plant.get()) == Reason::illegal_quantum));
  // Split witness keeps two economic B lots at their own prices.
  BOOST_TEST(bf[0].witness.target_leaves.size() == 4u);
}

BOOST_AUTO_TEST_CASE(v05_condor_keeps_four_sources) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 2}}},
               {B, Side::buy, {{9820, 2}}},
               {C, Side::buy, {{9710, 2}}},
               {D, Side::sell, {{9550, 2}}}});
  const auto cf = settled_local(h, 5);
  BOOST_REQUIRE(cf.size() == 1u);
  // 100 - 98.20 - 97.10 + 95.50 = 0.20, q 1, cap 2, four distinct sources.
  BOOST_TEST(cf[0].theoretical == q(20, 100));
  BOOST_TEST(cf[0].maximum_bundles == 2);
  BOOST_TEST(cf[0].consumption.size() == 4u);
  BOOST_TEST(cf[0].sources.size() == 4u);
  BOOST_TEST(has_key(cf[0], D, Side::sell, 9550, 1));
}

BOOST_AUTO_TEST_CASE(v06_ratio_in_and_out) {
  {
    // R IN: two A asks at 70 and one B bid at 98 give R ask 2*70 - 98 = 42.
    Harness h;
    h.open_all();
    h.event({}, {{A, Side::sell, {{7000, 4}}}, {B, Side::buy, {{9800, 3}}}});
    const auto r6 = settled_local(h, 6);
    BOOST_REQUIRE(r6.size() == 1u);
    BOOST_TEST(r6[0].theoretical == q(42));
    BOOST_TEST(has_key(r6[0], A, Side::sell, 7000, 2));
    BOOST_TEST(r6[0].maximum_bundles == 2); // floor(4/2) A, 3 B
  }
  Harness h;
  h.open_all();
  h.event({}, {{R, Side::sell, {{4200, 3}}}, {B, Side::sell, {{9800, 2}}}});
  const auto r7 = settled_local(h, 7);
  BOOST_REQUIRE(r7.size() == 1u);
  const auto &row = r7[0];
  // BUY A OUT = (42 + 98)/2 = 70, q = 2, two bundles (B limits), four delivered A.
  BOOST_TEST(row.theoretical == q(70));
  BOOST_TEST(row.target_quantum == 2);
  BOOST_TEST(row.maximum_bundles == 2);
  BOOST_TEST(row.eligible);
  BOOST_TEST(row.limit.value() == 7000);
  // One R and one B per bundle: never 1.5 R or quote weights used as lots.
  BOOST_TEST(has_key(row, R, Side::sell, 4200, 1));
  BOOST_TEST(has_key(row, B, Side::sell, 9800, 1));
  BOOST_TEST(row.witness.target_leaves[0].signed_lots == 2);
  // Exposure per bundle: +2 M01.
  BOOST_TEST(row.per_bundle[0].amount == q(2));
}

BOOST_AUTO_TEST_CASE(v07_off_grid_ratio_is_analytical) {
  Harness h;
  h.open_all();
  h.event({}, {{R, Side::sell, {{4201, 3}}}, {B, Side::sell, {{9802, 2}}}});
  const auto r7 = settled_local(h, 7);
  BOOST_REQUIRE(r7.size() == 1u);
  const auto &row = r7[0];
  // (42.01 + 98.02)/2 = 140.03/2 = 70.015; display BUY ceiling 70.02; no limit.
  BOOST_TEST(row.theoretical == q(14003, 200));
  BOOST_TEST(row.displayed.value() == 7002);
  BOOST_TEST(!row.limit.has_value());
  BOOST_TEST(row.target_quantum == 2);
  BOOST_TEST(!row.eligible);
  BOOST_TEST((row.reason == Reason::off_grid_out_allocation_unsupported));
  BOOST_TEST((row.actionability == c::Actionability::analytical_only));
}

BOOST_AUTO_TEST_CASE(v08_repeated_key_normalizes) {
  const auto key = make_key(A, Side::sell, px(A, 10000), 1);
  const auto other = make_key(B, Side::buy, px(B, 9800), 1);
  const ResourceUse input[] = {{key, 3}, {other, 1}, {key, 2}};
  BoundedVector<ResourceUse, kMaxSlices> out;
  BOOST_TEST((normalize_into(input, out) == Reason::none));
  BOOST_REQUIRE(out.size() == 2u);
  // Aggregated r = 5 per bundle; with B[r] = 11, capacity floor(11/5) = 2, not 3.
  const auto &r = out[0].key == key ? out[0] : out[1];
  BOOST_TEST(r.lots_per_bundle == 5);
  BOOST_TEST(floor_div(residual(11, 0).available, r.lots_per_bundle).value() == 2);
  // Nonpositive consumption cannot erase usage (opposing exposure is not resource credit).
  const ResourceUse negative[] = {{key, 3}, {key, -3}};
  BOOST_TEST((normalize_into(negative, out) == Reason::insufficient_source));
  // Same instrument/price on a different resting side or lineage is a different key.
  BOOST_TEST(!(make_key(A, Side::buy, px(A, 10000), 1) == key));
  BOOST_TEST(!(make_key(A, Side::sell, px(A, 10000), 2) == key));
}

BOOST_AUTO_TEST_CASE(v09_negative_rounding) {
  const auto &bands = catalog()->find(SP)->pricing.bands;
  const auto theory = q(-1005, 1000);
  BOOST_TEST(displayed_tick(theory, bands, Side::buy).value() == q(-100, 100));
  BOOST_TEST(displayed_tick(theory, bands, Side::sell).value() == q(-101, 100));
  BOOST_TEST(guard_tick(theory, bands, Side::buy).value() == q(-101, 100));
  BOOST_TEST(guard_tick(theory, bands, Side::sell).value() == q(-100, 100));
  BOOST_TEST(!legal_tick(theory, bands).value());
}

BOOST_AUTO_TEST_CASE(v14_aggregate_above_child_cap_and_bounds) {
  Harness h;
  h.open_all();
  // A large MBP aggregate (5000 lots) remains observable while the child cap is enforced.
  h.event({}, {{B, Side::buy, {{9800, 5000}}}});
  const auto direct = rows(h.plant->current(), c::OpportunityKind::direct, B, Side::sell);
  BOOST_REQUIRE(direct.size() == 1u);
  BOOST_TEST(direct[0].individual_capacity == 5000);
  BOOST_TEST(direct[0].maximum_bundles == 1000); // catalog max order 1000 / q 1
  BOOST_TEST(*h.plant->raw_quantity(h.key(B, Side::buy, 9800)) == 5000);
  // Exact helpers refuse rather than saturate.
  const auto huge = make_key(A, Side::sell, px(A, 1), 1);
  const ResourceUse overflow[] = {{huge, INT64_MAX}, {huge, 1}};
  BoundedVector<ResourceUse, kMaxSlices> out;
  BOOST_TEST((normalize_into(overflow, out) == Reason::overflow));
  BOOST_TEST(!bundle_domain(10, 0, 1, 1000).executable);
  BOOST_TEST(!bundle_domain(0, 2, 1, 1000).executable);      // no whole bundle available
  BOOST_TEST(!bundle_domain(1, 2, 3, 1000).executable);      // minimum order 3 needs 2 bundles
  BOOST_TEST(bundle_domain(600, 2, 1, 1000).maximum == 500); // child cap floor(1000/2)
  BOOST_TEST(bundle_domain(7, 2, 1, 1000).maximum == 7);
  BOOST_TEST(bundle_domain(7, 2, 3, 1000).minimum == 2); // ceil(3/2)
  const auto deficit = residual(4, 6);
  BOOST_TEST(deficit.available == 0);
  BOOST_TEST(deficit.deficit);
}

BOOST_AUTO_TEST_CASE(direct_rows_use_native_levels) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}, {10001, 7}}}, {A, Side::buy, {{9990, 2}}}});
  const auto &s = h.plant->current();
  const auto buys = rows(s, c::OpportunityKind::direct, A, Side::buy);
  BOOST_REQUIRE(buys.size() == 2u);
  // Direct displayed/limit equal the observed native level; rank is retained.
  BOOST_TEST(buys[0].limit.value() == 10000);
  BOOST_TEST(buys[0].displayed.value() == 10000);
  BOOST_TEST(buys[0].maximum_bundles == 5);
  BOOST_TEST(buys[1].limit.value() == 10001);
  BOOST_TEST(buys[1].level_rank == 2u);
  const auto sells = rows(s, c::OpportunityKind::direct, A, Side::sell);
  BOOST_REQUIRE(sells.size() == 1u);
  BOOST_TEST(has_key(sells[0], A, Side::buy, 9990, 1));
}

BOOST_AUTO_TEST_CASE(disseminated_rows_are_opaque) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10002, 5}}, c::BookDomain::disseminated_implied}});
  const auto opaque =
      rows(h.plant->current(), c::OpportunityKind::disseminated_implied, A, Side::buy);
  BOOST_REQUIRE(opaque.size() == 1u);
  // No fabricated primitive origin: consumption is empty; capacity is the level size.
  BOOST_TEST(opaque[0].consumption.size() == 0u);
  BOOST_TEST(opaque[0].maximum_bundles == 5);
  BOOST_TEST(opaque[0].limit.value() == 10002);
  // With no implied feed published (depth 0) no opaque row is fabricated.
  Harness none(PlantBounds{}, 0);
  none.open_all();
  BOOST_TEST(none.plant->current().disseminated.empty());
}

BOOST_AUTO_TEST_CASE(direct_strategy_predicted_legs_use_anchor_hierarchy) {
  Harness h;
  h.open_all();
  // SP direct ask 1.81. No trade and no two-sided A book: A's anchor falls back to the
  // catalog frozen reference (70), so the solved B leg is 70 - 1.81 = 68.19.
  h.event({}, {{SP, Side::sell, {{181, 2}}}});
  auto sp = rows(h.plant->current(), c::OpportunityKind::direct, SP, Side::buy);
  BOOST_REQUIRE(sp.size() == 1u);
  BOOST_REQUIRE(sp[0].witness.predicted_legs_supported);
  BOOST_TEST((sp[0].witness.anchors[0].source == AnchorSource::frozen_reference));
  BOOST_TEST(sp[0].witness.anchors[0].value == q(70));
  BOOST_REQUIRE(sp[0].witness.predicted_legs.size() == 2u);
  BOOST_TEST(sp[0].witness.predicted_legs[0].price == q(70));
  BOOST_TEST(sp[0].witness.predicted_legs[1].price == q(6819, 100));
  // A noncrossed explicit A midpoint (99.90/100.10 -> 100) outranks the frozen reference.
  h.event({}, {{A, Side::buy, {{9990, 1}}}, {A, Side::sell, {{10010, 1}}}});
  sp = rows(h.plant->current(), c::OpportunityKind::direct, SP, Side::buy);
  BOOST_TEST((sp[0].witness.anchors[0].source == AnchorSource::explicit_midpoint));
  BOOST_TEST(sp[0].witness.predicted_legs[1].price == q(9819, 100));
  // A recovered trade is never adopted as an anchor; a live canonical trade is.
  md::CanonicalTrade recovered;
  recovered.instrument = A;
  recovered.price = px(A, 10050);
  recovered.native_quantity = 1;
  recovered.recovered = true;
  h.event({}, {}, true, {recovered});
  sp = rows(h.plant->current(), c::OpportunityKind::direct, SP, Side::buy);
  BOOST_TEST((sp[0].witness.anchors[0].source == AnchorSource::explicit_midpoint));
  auto live = recovered;
  live.recovered = false;
  live.price = px(A, 10020);
  h.event({}, {}, true, {live});
  sp = rows(h.plant->current(), c::OpportunityKind::direct, SP, Side::buy);
  BOOST_TEST((sp[0].witness.anchors[0].source == AnchorSource::canonical_trade));
  BOOST_TEST(sp[0].witness.predicted_legs[0].price == q(10020, 100));
  BOOST_TEST(sp[0].witness.predicted_legs[1].price == q(9839, 100));
  // A lineage change (lost benchmark coverage) drops the trade anchor.
  BOOST_REQUIRE(bool(h.store->advance_lineage()));
  h.event({}, {{SP, Side::sell, {{181, 2}}}});
  sp = rows(h.plant->current(), c::OpportunityKind::direct, SP, Side::buy);
  BOOST_TEST((sp[0].witness.anchors[0].source != AnchorSource::canonical_trade));
  // The scalar friction is anchor independent: 1000 * (1.81 - (99 - 98)) = 810 USD.
  const std::vector<AllocatedPrice> refs{{q(99), A, {}}, {q(98), B, {}}};
  BOOST_TEST(price_friction(h.plant->universe(), sp[0], refs)->amount == q(810));
}
