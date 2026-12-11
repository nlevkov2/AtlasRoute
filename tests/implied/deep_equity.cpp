// DEEP_CL_DEPTH2_V1 and LAB_EQUITY_DIRECT_V1 ticker-plant tests (ticker-plant spec
// §§3.1, 5.3, 8.6; engine demo T4).
//
// Purpose
//   Independent hand-computed expectations for the two capabilities added on top of
//   BASIC_CL_DEPTH1_V1:
//   - one legal depth-two local construction, recipe 7 (BUY 2 LAB:CL:M01 = BUY RATIO +
//     BUY M02) whose M02 source is supplied by recipe 47 (BUY M02 = BUY CAL:M02_M03 +
//     BUY M03), computed only from received explicit levels, never from a disseminated
//     implied quote, with exact provenance, shared primitive-resource accounting,
//     stale-source withdrawal and the matcher-depth gate; and
//   - second-segment direct targets LAB:ES/MES/NES:DEC26 on channel 2 with their native
//     ticks, multipliers, fee policy, endpoints and the exact LAB:SP500:NANO conversion
//     used by a TARGET_EXPOSURE parent.
//   Every expected number below is derived in the comment beside it from the committed
//   catalog values (CL multiplier 1000, tick 0.01; ES/MES/NES multipliers 50/5/0.5, ticks
//   0.25/0.25/0.50; SP500 nano exposure 100/10/1 per contract) rather than read back from
//   the plant.
//
// What is real and what is a double
//   Two real receiver `market_data::BookStore`s (channels 1 and 2, independent packet and
//   instrument sequence domains) feed one real `TickerPlant`, as in ticker_harness.hpp.
//   The wire decoder, the simulator matcher and the core are not driven; parent contexts
//   and hold overlays are doubles of the agreed contracts. These tests therefore prove the
//   plant's computation, not that the simulator executes the construction live (see
//   scenarios/ticker-plant/deep-demo/README.md for the live scenario).
#define BOOST_TEST_MODULE AtlasTickerDeepEquity
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {

// Second-segment identities (catalog-contract-v2 foundation catalog, channel 2).
const InstrumentId ES = iid("01000000000000001b00000000000000");
const InstrumentId MES = iid("01000000000000001c00000000000000");
const InstrumentId NES = iid("01000000000000001d00000000000000");
const std::vector<InstrumentId> kEquity{ES, MES, NES}; // already in serialized-ID order
constexpr std::uint32_t kEquityChannel = 2;
const BasisId kNano{201};

// Settings with both owners: channel 1 (the 11 CL instruments) and channel 2 (equity).
EffectiveSettings desk_settings() {
  auto s = settings();
  s.owners.push_back({ChannelId(kEquityChannel), kEquity, std::nullopt});
  return s;
}

// Native receiver owners from the admitted publisher configuration
// (scenarios/catalog-contract-v2/publisher/configuration.json): DOCUMENTED_SUBSET channel
// 101 has native.source_channel_id 1 (the CL layout group) and channel 102 has
// source_channel_id 2 (ES/MES/NES). The catalog keeps layout channels 1 and 2.
constexpr std::uint32_t kNativeCl = 101, kNativeEquity = 102;
EffectiveSettings native_settings() {
  auto s = settings();
  s.owners.clear();
  s.owners.push_back({ChannelId(kNativeCl), basic_ids(), ChannelId(1)});
  s.owners.push_back({ChannelId(kNativeEquity), kEquity, ChannelId(2)});
  return s;
}

// Compile a selection against the given settings (two identity owners by default),
// returning the refusal if any.
Result<std::shared_ptr<const CompiledUniverse>, ValidationError>
try_compile(const SupportSelection &selection, const EffectiveSettings &s = desk_settings()) {
  return compile(catalog(), catalog_ref(s), s, selection, PlantBounds{});
}
std::shared_ptr<const CompiledUniverse> compile_desk(const SupportSelection &selection,
                                                     const EffectiveSettings &s = desk_settings()) {
  auto compiled = try_compile(selection, s);
  if (!compiled)
    BOOST_FAIL("compile refused: " + compiled.error().code + " " + compiled.error().path + " " +
               compiled.error().detail);
  return compiled.value();
}

// Two-channel fake core: one real BookStore per owner, one plant, one core order.
struct Desk {
  std::shared_ptr<const CompiledUniverse> universe;
  std::map<std::uint32_t, std::unique_ptr<md::BookStore>> stores;
  std::map<std::uint32_t, std::uint32_t> packets;
  std::unique_ptr<TickerPlant> plant;
  std::uint64_t core = 0;
  std::map<InstrumentId, std::uint64_t> reports;
  std::int64_t clock_ns = 1'000'000;

  // Build one store per owner of the compiled universe (each with its own admissions).
  explicit Desk(std::shared_ptr<const CompiledUniverse> u) : universe(std::move(u)) {
    for (const auto &owner : universe->settings.owners) {
      md::BookStore::Settings s;
      s.run = universe->settings.run;
      s.config = universe->settings.config;
      s.catalog = universe->catalog_ref;
      s.channel = owner.channel;
      s.epoch = ChannelEpoch::make(1).value();
      std::vector<md::BookStore::InstrumentAdmission> admissions;
      for (const auto &id : owner.allowlist) {
        md::BookStore::InstrumentAdmission a;
        a.instrument = id;
        a.definition_version = catalog()->find(id)->definition_version;
        a.explicit_depth = 10;
        a.implied_depth = 2;
        admissions.push_back(a);
      }
      auto built = md::BookStore::create(s, admissions);
      BOOST_REQUIRE(bool(built));
      stores[owner.channel.value()] = std::move(built.value());
    }
    auto made = TickerPlant::create(universe);
    BOOST_REQUIRE(bool(made));
    plant = std::move(made.value());
  }

  c::ClockStamp stamp() {
    c::ClockStamp v;
    v.clock_id = 3;
    v.epoch = ClockEpoch::make(1).value();
    v.domain = c::ClockDomain::local_monotonic;
    v.value_ns = clock_ns;
    clock_ns += 1000;
    return v;
  }

  // Stage and commit one complete event on `channel`'s own store and sequence domain,
  // then deliver it to the plant under the next core order.
  PlantEffects event(std::uint32_t channel, std::vector<md::StatusOperation> statuses,
                     const std::vector<SideSet> &sides) {
    auto &store = *stores.at(channel);
    md::StagedEvent ev;
    ev.cut.channel = ChannelId(channel);
    ev.cut.epoch = ChannelEpoch::make(1).value();
    ev.cut.packet = seq<PacketSeq>(++packets[channel]);
    ev.cut.message_ordinal = 1;
    ev.cut.event_ordinal = packets[channel];
    ev.statuses = std::move(statuses);
    std::map<InstrumentId, std::uint64_t> last;
    for (const auto &set : sides) {
      const auto push = [&](md::BookOperation op) {
        op.instrument = set.instrument;
        op.domain = set.domain;
        op.side = set.side;
        op.sequence = seq<InstrumentSeq>(++reports[set.instrument]);
        last[set.instrument] = reports[set.instrument];
        ev.operations.push_back(op);
      };
      md::BookOperation clear;
      clear.action = c::BookOperation::clear_side;
      push(clear);
      for (const auto &lv : set.levels) {
        md::BookOperation up;
        up.action = c::BookOperation::upsert_price;
        up.price = px(set.instrument, lv.price);
        up.quantity = lv.lots;
        push(up);
      }
    }
    for (const auto &[id, last_seq] : last)
      ev.instrument_cuts.push_back({id, seq<InstrumentSeq>(last_seq)});
    auto staged = store.stage(ev);
    if (!staged)
      BOOST_FAIL(std::string("stage refused: ") + md::book_error_name(staged.error().error) + " " +
                 staged.error().field);
    auto committed = store.commit(std::move(staged.value()), seq<CoreSeq>(core + 1), stamp(), true);
    BOOST_REQUIRE(bool(committed));
    md::ReducerOutput out;
    out.commits.push_back(committed.value());
    return plant->on_receiver(seq<CoreSeq>(++core), ChannelId(channel), out, store);
  }

  // All-OPEN baseline on every owner with a lifecycle clock before every cutoff.
  void open_all() {
    (void)plant->on_lifecycle_time(seq<CoreSeq>(++core), kBeforeCutoff);
    for (const auto &owner : universe->settings.owners)
      event(owner.channel.value(), {Harness::status(owner.allowlist)}, {});
  }
  void settle() {
    for (int i = 0; i < 10000 && plant->continuation_pending(); ++i)
      (void)plant->refresh(seq<CoreSeq>(++core));
    BOOST_REQUIRE(!plant->continuation_pending());
  }
  std::uint32_t owner_index(std::uint32_t channel) const {
    for (std::uint32_t i = 0; i < universe->owners.size(); ++i)
      if (universe->owners[i].channel.value() == channel)
        return i;
    BOOST_FAIL("owner not compiled");
    return 0;
  }
  // Resource key on the lineage of the owner that publishes the instrument's layout group.
  c::PrimitiveResourceKey key(InstrumentId id, Side resting, std::int64_t price) const {
    const auto layout = catalog()->find(id)->layout_channel;
    std::uint32_t index = 0;
    for (std::uint32_t i = 0; i < universe->owners.size(); ++i)
      if (universe->owners[i].layout_channel == layout)
        index = i;
    return make_key(id, resting, px(id, price), plant->adapter().owner(index).lineage);
  }
};

// Local rows of one (recipe, depth) construction on a target/side.
std::vector<OpportunityRecord> constructed(const PlantSnapshot &s, InstrumentId target,
                                           std::uint32_t recipe, std::uint32_t depth) {
  std::vector<OpportunityRecord> out;
  for (const auto &row : s.local)
    if (row.target == target && row.side == Side::buy && row.recipe &&
        row.recipe->value() == recipe && row.composition_depth == depth)
      out.push_back(row);
  return out;
}

// Lots a row consumes per bundle from one primitive resource (0 when not used).
std::int64_t uses(const OpportunityRecord &row, const c::PrimitiveResourceKey &key) {
  for (const auto &use : row.consumption.values())
    if (use.key == key)
      return use.lots_per_bundle;
  return 0;
}

ParentContext parent_for(const Desk &d, InstrumentId target, std::int64_t remaining,
                         std::vector<AllocatedPrice> refs) {
  ParentContext p;
  p.run = d.universe->settings.run;
  p.parent = ParentId::generated(9, 1).value();
  p.parent_version = 1;
  p.job = JobId::generated(9, 2).value();
  p.target = target;
  p.side = Side::buy;
  // The target's own catalog basis (LAB:CL:M01 is basis 1).
  p.basis = catalog()->find(target) ? catalog()->find(target)->exposure_basis : BasisId{};
  p.remaining_target_lots = remaining;
  p.admission_prices = std::move(refs);
  return p;
}

ParentContext exposure_parent(const Desk &d, Side side, Rational remaining,
                              std::vector<AllocatedPrice> refs) {
  auto p = parent_for(d, InstrumentId{}, 0, std::move(refs));
  p.mandate = ParentMandate::target_exposure;
  p.basis = kNano;
  p.side = side;
  p.remaining_progress = remaining;
  return p;
}

c::SelectedAction pick(std::uint32_t ordinal, std::int64_t bundles) {
  c::SelectedAction a;
  a.action_ordinal = ordinal;
  a.bundles = BundleCount::make(bundles).value();
  return a;
}

// Demo CL books (whole-quote hundredths): RATIO ask 70.10 x3, CAL:M02_M03 ask 0.20 x4,
// M03 ask 69.70 x5, M01 direct ask 70.40 x1, no M02 offer.
std::vector<SideSet> deep_books() {
  return {{R, Side::sell, {{7010, 3}}},
          {S23, Side::sell, {{20, 4}}},
          {C, Side::sell, {{6970, 5}}},
          {A, Side::sell, {{7040, 1}}}};
}

} // namespace

BOOST_AUTO_TEST_CASE(compiler_deep_and_equity_manifest) {
  const auto u = compile_desk(demo_selection(*catalog()));
  BOOST_TEST(u->manifest.label == "BASIC_CL_DEPTH1_V1+DEEP_CL_DEPTH2_V1+LAB_EQUITY_DIRECT_V1");
  // 13 basic records plus the one composed construction.
  BOOST_REQUIRE(u->recipes.size() == 14u);
  const CompiledBasicRecipe *deep = nullptr;
  for (const auto &r : u->recipes)
    if (r.composition_depth == 2)
      deep = &r;
  BOOST_REQUIRE(deep != nullptr);
  BOOST_TEST(deep->id.value() == 7u);
  BOOST_TEST(deep->target == A);
  BOOST_TEST(deep->target_quantum == 2);
  BOOST_TEST(deep->intermediate == B);
  BOOST_REQUIRE(deep->composed.size() == 2u);
  BOOST_TEST(deep->composed[0].value() == 7u);
  BOOST_TEST(deep->composed[1].value() == 47u);
  BOOST_TEST(!deep->displayed_eligible);
  BOOST_TEST(deep->native_eligible);
  // Flattened leaves: RATIO and M03 and CAL each BUY one lot. Recipe 7 weights are 1/2 on
  // RATIO and M02 (D = 1); recipe 47 weights CAL and M03 at 1 with D = 1, so the
  // substituted M02 weight 1/2 becomes 1/2 * 1 / 1 = 1/2 on each of CAL and M03.
  BOOST_REQUIRE(deep->sources.size() == 3u);
  for (const auto &s : deep->sources.values()) {
    BOOST_TEST((s.instrument == R || s.instrument == S23 || s.instrument == C));
    BOOST_TEST((s.transaction_side == Side::buy));
    BOOST_TEST(s.quantity == 1);
    BOOST_TEST(s.weight == q(1, 2));
  }
  BOOST_TEST(deep->constant == Rational{});
  BOOST_TEST(deep->divisor == q(1));
  // Recursion legality is recorded against the catalog gap rather than assumed.
  BOOST_TEST(std::any_of(u->manifest.notes.begin(), u->manifest.notes.end(), [](const auto &n) {
    return n.find("omits recipe 47") != std::string::npos;
  }));

  // LAB:SP500:NANO: exposure and progress per contract straight from the catalog's exact
  // substitution profile: 100 / 10 / 1 (ES 50 x 2, MES 5 x 2, NES 0.5 x 2 USD per atom).
  const auto *conv = u->conversion(kNano);
  BOOST_REQUIRE(conv != nullptr);
  BOOST_TEST(conv->profile == "LAB:SP500_DENOMINATIONS");
  BOOST_REQUIRE(conv->members.size() == 3u);
  BOOST_TEST(conv->member(ES)->progress == q(100));
  BOOST_TEST(conv->member(MES)->progress == q(10));
  BOOST_TEST(conv->member(NES)->progress == q(1));
  BOOST_TEST(conv->member(NES)->exposure == q(1));
  BOOST_TEST(conv->member(A) == nullptr);
  // Native ticks and multipliers are the targets' own catalog values.
  for (const auto id : kEquity) {
    const auto slot = u->slot(id);
    BOOST_REQUIRE(bool(slot));
    BOOST_TEST(u->instruments[*slot].direct_supported);
  }
  BOOST_TEST(catalog()->find(NES)->pricing.bands[0].step == q(1, 2));
  BOOST_TEST(catalog()->find(ES)->pricing.bands[0].step == q(1, 4));
  BOOST_TEST(u->instruments[*u->slot(ES)].value_per_quote == q(50));
  BOOST_TEST(u->instruments[*u->slot(MES)].value_per_quote == q(5));
  BOOST_TEST(u->instruments[*u->slot(NES)].value_per_quote == q(1, 2));
  BOOST_TEST(u->owners.size() == 2u);

  // The pure basic universe keeps its label, has no composition and no conversion.
  const auto basic = compile_desk(basic_cl_selection());
  BOOST_TEST(basic->manifest.label == "BASIC_CL_DEPTH1_V1");
  BOOST_TEST(basic->recipes.size() == 13u);
  BOOST_TEST(basic->conversions.empty());
  BOOST_TEST(!(basic->universe_digest == u->universe_digest));
}

BOOST_AUTO_TEST_CASE(compiler_refuses_unsupported_depth_and_targets) {
  // Any other composition is refused (never widened); analytic_partial names it.
  auto other = deep_cl_selection();
  other.compositions = {{RecipeId{7}, RecipeId{48}}};
  const auto refused = try_compile(other);
  BOOST_REQUIRE(!refused);
  BOOST_TEST(refused.error().code == "UNSUPPORTED_CONSTRUCTION");
  other.analytic_partial = true;
  const auto partial = try_compile(other);
  BOOST_REQUIRE(bool(partial));
  BOOST_TEST(partial.value()->manifest.partial);
  BOOST_TEST(partial.value()->manifest.label == "BASIC_CL_DEPTH1_V1");
  // Depth two without the explicit composition list, and compositions at depth one.
  auto bare = basic_cl_selection();
  bare.composition_depth = 2;
  BOOST_TEST(try_compile(bare).error().code == "UNSUPPORTED_CONSTRUCTION");
  auto shallow = deep_cl_selection();
  shallow.composition_depth = 1;
  BOOST_TEST(try_compile(shallow).error().code == "UNSUPPORTED_CONSTRUCTION");
  // FUTURES_BASE (profile 1) declares native depth 1 and no recursion.
  auto base_profile = deep_cl_selection();
  base_profile.depth_profile = ProfileId{1};
  BOOST_TEST(try_compile(base_profile).error().code == "PROFILE_MISMATCH");
  // A CL instrument is not a LAB_EQUITY_DIRECT_V1 target.
  auto wrong_direct = equity_direct_selection(*catalog());
  wrong_direct.direct_instruments.push_back(A);
  BOOST_TEST(try_compile(wrong_direct).error().code == "UNSUPPORTED_TARGET");
  // A conversion whose members are not compiled direct targets is refused.
  auto bases_only = basic_cl_selection();
  bases_only.exposure_bases = {kNano};
  BOOST_TEST(try_compile(bases_only).error().code == "UNSUPPORTED_TARGET");
  // The equity owner must be selected: without channel 2 the targets have no owner.
  const auto one_owner = settings();
  const auto no_owner = compile(catalog(), catalog_ref(one_owner), one_owner,
                                equity_direct_selection(*catalog()), {});
  BOOST_REQUIRE(!no_owner);
  BOOST_TEST(no_owner.error().code == "OWNER_MISMATCH");
  // A direct-only selection compiles with zero recipes.
  const auto direct_only = compile_desk(equity_direct_selection(*catalog()));
  BOOST_TEST(direct_only->recipes.empty());
  BOOST_TEST(direct_only->manifest.label == "LAB_EQUITY_DIRECT_V1");
}

BOOST_AUTO_TEST_CASE(depth_two_price_quantity_and_provenance) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  d.event(kChannel, {}, deep_books());
  d.settle();
  const auto &s = d.plant->current();
  // BUY 2 M01 = BUY RATIO + BUY CAL + BUY M03: Q = (70.10 + 0.20 + 69.70) / 2 = 70.00.
  // Capacity per bundle is one lot of each source: min(3, 4, 5) = 3 bundles.
  const auto deep = constructed(s, A, 7, 2);
  BOOST_REQUIRE(deep.size() == 1u);
  const auto &row = deep[0];
  BOOST_TEST(row.eligible);
  BOOST_TEST(row.theoretical == q(70));
  BOOST_TEST(row.target_quantum == 2);
  BOOST_TEST(row.maximum_bundles == 3);
  BOOST_TEST((row.kind == c::OpportunityKind::local_derived));
  BOOST_TEST((row.actionability == c::Actionability::lab_native));
  BOOST_REQUIRE(row.composed.size() == 2u);
  BOOST_TEST(row.composed[1].value() == 47u);
  // Provenance: exactly the three explicit offers, resting SELL, one lot per bundle; the
  // intermediate M02 book (no offer at all) is never a resource.
  BOOST_REQUIRE(row.consumption.size() == 3u);
  BOOST_TEST(uses(row, d.key(R, Side::sell, 7010)) == 1);
  BOOST_TEST(uses(row, d.key(S23, Side::sell, 20)) == 1);
  BOOST_TEST(uses(row, d.key(C, Side::sell, 6970)) == 1);
  for (const auto &stamp : row.sources.values()) {
    BOOST_TEST(!(stamp.instrument == B));
    BOOST_TEST((stamp.domain == c::BookDomain::explicit_book));
  }
  // Depth one: recipe 47 alone implies BUY M02 at 0.20 + 69.70 = 69.90; recipe 7 alone
  // has no M02 offer to use, so it is absent.
  const auto inner = constructed(s, B, 47, 1);
  BOOST_REQUIRE(inner.size() == 1u);
  BOOST_TEST(inner[0].theoretical == q(6990, 100));
  BOOST_TEST(constructed(s, A, 7, 1).empty());
  // Nothing is disseminated for M01 (display depth one; the harness publishes no
  // implied book), and coverage is reported per (recipe, depth).
  BOOST_TEST(rows(s, c::OpportunityKind::disseminated_implied, A, Side::buy).empty());
  const auto *coverage = d.plant->coverage(RecipeId{7}, 2);
  BOOST_REQUIRE(coverage != nullptr);
  BOOST_TEST(coverage->composition_depth == 2u);
  BOOST_TEST(d.plant->coverage(RecipeId{7})->composition_depth == 1u);

  // The named-target parent sees the composed row first: 70.00 < direct 70.40. Friction
  // against Pref 69.50 is 2 lots x 1000 x (70.00 - 69.50) = 1000 USD per bundle.
  const auto projected =
      project_for_parent(*d.plant, s, parent_for(d, A, 10, {{q(6950, 100), A, {}}}));
  BOOST_REQUIRE(bool(projected));
  const auto &in = projected.value();
  BOOST_REQUIRE(in.actions.size() == 2u);
  BOOST_TEST(in.actions[0].composition_depth == 2u);
  BOOST_TEST(in.actions[0].theoretical_quote == q(70));
  BOOST_TEST(in.constraints[0].exact_friction.amount == q(1000));
  BOOST_TEST(in.constraints[0].composition_depth == 2u);
  BOOST_TEST(in.constraints[0].composed_recipes.size() == 2u);
  // The projected view states the chain the core keys it by, outer recipe first; the
  // direct row states none.
  BOOST_REQUIRE(in.actions[0].composed_recipes.size() == 2u);
  BOOST_TEST(in.actions[0].composed_recipes[0].value() == 7u);
  BOOST_TEST(in.actions[0].composed_recipes[1].value() == 47u);
  BOOST_TEST(in.actions[1].composed_recipes.empty());
  BOOST_TEST(in.constraints[0].progress_per_bundle == q(2));
  BOOST_TEST(in.actions[0].delivered_progress.amount == q(2));
  BOOST_TEST((in.actions[1].kind == c::OpportunityKind::direct));
  BOOST_TEST(!(in.constraints[0].canonical_key == canonical_key(inner[0])));
}

BOOST_AUTO_TEST_CASE(shared_source_double_use_is_joint) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  auto books = deep_books();
  // An M02 offer 70.50 x2 enables recipe 7 at depth one: (70.10 + 70.50) / 2 = 70.30, two
  // bundles. It rests on the same RATIO 70.10 x3 offer as the composed row.
  books.push_back({B, Side::sell, {{7050, 2}}});
  d.event(kChannel, {}, books);
  d.settle();
  const auto &s = d.plant->current();
  const auto deep = constructed(s, A, 7, 2);
  const auto flat = constructed(s, A, 7, 1);
  BOOST_REQUIRE(deep.size() == 1u);
  BOOST_REQUIRE(flat.size() == 1u);
  BOOST_TEST(flat[0].theoretical == q(7030, 100));
  BOOST_TEST(flat[0].maximum_bundles == 2);
  const auto ratio = d.key(R, Side::sell, 7010);
  BOOST_TEST(uses(deep[0], ratio) == 1);
  BOOST_TEST(uses(flat[0], ratio) == 1);
  // Individually 3 and 2 bundles are available, but RATIO holds only 3 lots in total.
  const auto in =
      project_for_parent(*d.plant, s, parent_for(d, A, 20, {{q(6950, 100), A, {}}})).value();
  BOOST_REQUIRE(in.actions.size() == 3u); // 70.00 composed, 70.30 depth one, 70.40 direct
  BOOST_TEST(in.constraints[0].composition_depth == 2u);
  BOOST_TEST(in.constraints[1].composition_depth == 1u);
  // A depth-one row states no chain (validate() accepts empty); the composed row its two.
  BOOST_TEST(in.actions[0].composed_recipes.size() == 2u);
  BOOST_TEST(in.actions[1].composed_recipes.empty());
  // The planner sees RATIO once with its raw 3 lots, not once per row.
  std::size_t ratio_rows = 0;
  for (const auto &r : in.resources)
    if (r.key == ratio) {
      ++ratio_rows;
      BOOST_TEST(c::native_steps(r.available) == 3);
    }
  BOOST_TEST(ratio_rows == 1u);
  // 3 composed + 1 depth-one bundles need 4 RATIO lots: refused jointly.
  const auto over =
      revalidate(*d.plant, in, std::vector<c::SelectedAction>{pick(0, 3), pick(1, 1)});
  BOOST_TEST(!over.accepted);
  BOOST_TEST((over.reason == Reason::insufficient_source));
  // 2 + 1 uses exactly the 3 lots.
  BOOST_TEST(
      revalidate(*d.plant, in, std::vector<c::SelectedAction>{pick(0, 2), pick(1, 1)}).accepted);
  // One candidate per target: the composed 70.00 row. One per construction: all three
  // (depth two, depth one and direct), the first two sharing recipe ID 7.
  BOOST_TEST(best_per_target(in) == std::vector<std::uint32_t>{0});
  BOOST_TEST(best_per_construction(in) == (std::vector<std::uint32_t>{0, 1, 2}));
  BOOST_TEST((in.actions[0].recipe == in.actions[1].recipe));
  BOOST_TEST(!(construction_key(in.records[0]) == construction_key(in.records[1])));
}

BOOST_AUTO_TEST_CASE(stale_or_invalid_sources_withdraw_the_composition) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  d.event(kChannel, {}, deep_books());
  d.settle();
  BOOST_REQUIRE(constructed(d.plant->current(), A, 7, 2).size() == 1u);
  const auto eligible_deep = [&] {
    const auto found = constructed(d.plant->current(), A, 7, 2);
    return std::any_of(found.begin(), found.end(), [](const auto &r) { return r.eligible; });
  };
  // A halted leaf (CAL) withdraws the composed row, and the withdrawal is observable as
  // its canonical identity (the recipe-47 row for M02 uses CAL too and goes with it).
  const PlantSnapshot before = d.plant->current();
  const auto composed_key = canonical_key(constructed(before, A, 7, 2)[0]);
  d.event(kChannel, {Harness::status({S23}, TradingState::halted, false, false)}, {});
  d.settle();
  BOOST_TEST(!eligible_deep());
  const auto gone = withdrawn_actions(before, d.plant->current());
  BOOST_TEST(std::any_of(gone.begin(), gone.end(), [&](const WithdrawnAction &w) {
    return w.key == composed_key && w.construction.composition_depth == 2u;
  }));
  BOOST_TEST(std::any_of(gone.begin(), gone.end(), [&](const WithdrawnAction &w) {
    return w.construction.target == B && w.construction.recipe == RecipeId{47};
  }));
  // The halted CAL book's own direct offer goes too; the unrelated direct M01 offer
  // does not.
  BOOST_TEST(std::any_of(gone.begin(), gone.end(), [](const WithdrawnAction &w) {
    return w.construction.kind == c::OpportunityKind::direct && w.construction.target == S23;
  }));
  BOOST_TEST(std::none_of(gone.begin(), gone.end(), [](const WithdrawnAction &w) {
    return w.construction.target == A && w.construction.kind == c::OpportunityKind::direct;
  }));
  BOOST_TEST(withdrawn_actions(before, before).empty());
  d.event(kChannel, {Harness::status({S23})}, {});
  d.settle();
  BOOST_TEST(eligible_deep());
  // The intermediate M02 losing implication permission withdraws it too (conservative:
  // the matcher never consumes M02, but its gate is a declared dependency).
  d.event(kChannel, {Harness::status({B}, TradingState::open, true, false)}, {});
  d.settle();
  BOOST_TEST(!eligible_deep());
  d.event(kChannel, {Harness::status({B})}, {});
  d.settle();
  BOOST_TEST(eligible_deep());
  // A leaf price change replaces the row: the old provenance never survives. M03 69.80:
  // Q = (70.10 + 0.20 + 69.80) / 2 = 70.05.
  d.event(kChannel, {}, {{C, Side::sell, {{6980, 5}}}});
  d.settle();
  const auto moved = constructed(d.plant->current(), A, 7, 2);
  BOOST_REQUIRE(moved.size() == 1u);
  BOOST_TEST(moved[0].theoretical == q(7005, 100));
  BOOST_TEST(uses(moved[0], d.key(C, Side::sell, 6970)) == 0);
  BOOST_TEST(uses(moved[0], d.key(C, Side::sell, 6980)) == 1);
  // Removing the CAL offer leaves nothing to compose.
  d.event(kChannel, {}, {{S23, Side::sell, {}}});
  d.settle();
  BOOST_TEST(constructed(d.plant->current(), A, 7, 2).empty());
}

BOOST_AUTO_TEST_CASE(matching_depth_one_keeps_composition_analytical) {
  // The paired depth-one run: the same construction is computed but never executable.
  Desk d(compile_desk(demo_selection(*catalog(), 1)));
  BOOST_TEST(
      std::any_of(d.universe->manifest.notes.begin(), d.universe->manifest.notes.end(),
                  [](const auto &n) { return n.find("ANALYTICAL_ONLY") != std::string::npos; }));
  d.open_all();
  d.event(kChannel, {}, deep_books());
  d.settle();
  const auto deep = constructed(d.plant->current(), A, 7, 2);
  BOOST_REQUIRE(deep.size() == 1u);
  BOOST_TEST(deep[0].theoretical == q(70));
  BOOST_TEST((deep[0].actionability == c::Actionability::analytical_only));
  const auto in = project_for_parent(*d.plant, d.plant->current(),
                                     parent_for(d, A, 10, {{q(6950, 100), A, {}}}))
                      .value();
  // Only the direct M01 offer remains executable (direct rows carry depth 0).
  BOOST_REQUIRE(in.actions.size() == 1u);
  BOOST_TEST((in.actions[0].kind == c::OpportunityKind::direct));
  BOOST_TEST(in.actions[0].composition_depth != 2u);
}

BOOST_AUTO_TEST_CASE(equity_exposure_candidates_and_progress) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  // ES asks 7000.25 x2, 7000.50 x3; MES ask 7000.25 x5; NES ask 7000.50 x20.
  d.event(kEquityChannel, {},
          {{ES, Side::sell, {{700025, 2}, {700050, 3}}},
           {MES, Side::sell, {{700025, 5}}},
           {NES, Side::sell, {{700050, 20}}}});
  d.settle();
  const auto refs =
      std::vector<AllocatedPrice>{{q(7000), ES, {}}, {q(7000), MES, {}}, {q(7000), NES, {}}};
  // BUY 127 nano: progress per bundle ES 100, MES 10, NES 1, so whole-bundle caps are
  // floor(127/100) = 1, floor(127/10) = 12 and 127.
  const auto projected =
      project_for_parent(*d.plant, d.plant->current(), exposure_parent(d, Side::buy, q(127), refs));
  BOOST_REQUIRE(bool(projected));
  const auto &in = projected.value();
  // Cash per nano atom Q * K / progress: ES 7000.25 x 50 / 100 = 3500.125, MES
  // 7000.25 x 5 / 10 = 3500.125, ES 7000.50 -> 3500.25, NES 7000.50 x 0.5 / 1 = 3500.25.
  // Ties keep publication order (ES before MES before NES).
  BOOST_REQUIRE(in.actions.size() == 4u);
  const InstrumentId order[] = {ES, MES, ES, NES};
  const std::int64_t prices[] = {700025, 700025, 700050, 700050};
  const std::int64_t maxima[] = {1, 5, 1, 20};
  const std::int64_t progress[] = {100, 10, 100, 1};
  // Friction vs 7000 per bundle: ES 50 x 0.25 = 12.50, MES 5 x 0.25 = 1.25,
  // ES 50 x 0.50 = 25, NES 0.5 x 0.50 = 0.25 USD.
  const Rational friction[] = {q(25, 2), q(5, 4), q(25), q(1, 4)};
  for (std::size_t i = 0; i < 4; ++i) {
    const auto &a = in.actions[i];
    const auto &k = in.constraints[i];
    BOOST_TEST(a.target == order[i]);
    BOOST_TEST(a.limit.coefficient == prices[i]);
    BOOST_TEST(a.maximum_bundles.value() == maxima[i]);
    BOOST_TEST(a.delivered_progress.amount == q(progress[i]));
    BOOST_TEST((a.delivered_progress.unit == kNano));
    BOOST_REQUIRE(a.delivered_exposure.size() == 1u);
    BOOST_TEST(a.delivered_exposure[0].amount == q(progress[i]));
    BOOST_TEST(k.exact_friction.amount == friction[i]);
    BOOST_TEST(k.progress_per_bundle == q(progress[i]));
    BOOST_TEST(k.target == order[i]);
    BOOST_TEST(k.endpoint.value() == 2u);
    BOOST_TEST(k.segment.value() == 2u);
    BOOST_TEST(k.fee_policy.value() == 1u);
    BOOST_TEST(k.fee_contracts_per_bundle == 1);
    BOOST_TEST(bool(c::validate(a, d.universe->bounds.admitted)));
  }
  // Allowed instruments restrict denominations; a CL instrument is not a member.
  auto only_nes = exposure_parent(d, Side::buy, q(127), refs);
  only_nes.allowed_instruments = {NES};
  const auto nes = project_for_parent(*d.plant, d.plant->current(), only_nes).value();
  BOOST_REQUIRE(nes.actions.size() == 1u);
  BOOST_TEST(nes.actions[0].target == NES);
  auto with_cl = only_nes;
  with_cl.allowed_instruments = {NES, A};
  BOOST_TEST(!project_for_parent(*d.plant, d.plant->current(), with_cl));
  // Remaining 5 nano: ES and MES cannot deliver a whole bundle; NES caps at 5.
  const auto small =
      project_for_parent(*d.plant, d.plant->current(), exposure_parent(d, Side::buy, q(5), refs))
          .value();
  BOOST_REQUIRE(small.actions.size() == 1u);
  BOOST_TEST(small.actions[0].target == NES);
  BOOST_TEST(small.actions[0].maximum_bundles.value() == 5);
  // Named targets: ES in its own basis 27 delivers 1 per contract; in LAB:SP500:NANO it
  // delivers 100 per contract; a CL target in the nano basis has no exact conversion and
  // is refused UNIT_MISMATCH instead of being labelled with that basis.
  auto es_own = parent_for(d, ES, 10, refs);
  es_own.basis = BasisId(27);
  const auto own = project_for_parent(*d.plant, d.plant->current(), es_own).value();
  BOOST_REQUIRE(!own.actions.empty());
  BOOST_TEST(own.actions[0].delivered_progress.amount == q(1));
  auto es_nano = es_own;
  es_nano.basis = kNano;
  const auto nano = project_for_parent(*d.plant, d.plant->current(), es_nano).value();
  BOOST_REQUIRE(!nano.actions.empty());
  BOOST_TEST(nano.actions[0].delivered_progress.amount == q(100));
  BOOST_TEST(nano.actions[0].delivered_exposure[0].amount == q(100));
  auto cl_nano = parent_for(d, A, 10, {});
  cl_nano.basis = kNano;
  BOOST_TEST(
      (project_for_parent(*d.plant, d.plant->current(), cl_nano).error() == Reason::unit_mismatch));
  // An unknown basis is refused.
  auto unknown = exposure_parent(d, Side::buy, q(5), refs);
  unknown.basis = BasisId(27);
  BOOST_TEST(!project_for_parent(*d.plant, d.plant->current(), unknown));
}

BOOST_AUTO_TEST_CASE(equity_native_tick_guard) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  // 7000.25 is legal for ES/MES (0.25 tick) but not for NES (0.50 tick): the NES level is
  // a PRICE_DOMAIN diagnostic without a limit, never an executable row.
  d.event(kEquityChannel, {}, {{NES, Side::sell, {{700025, 4}, {700050, 6}}}});
  d.settle();
  const auto direct = rows(d.plant->current(), c::OpportunityKind::direct, NES, Side::buy);
  BOOST_REQUIRE(direct.size() == 2u);
  BOOST_TEST(!direct[0].eligible);
  BOOST_TEST((direct[0].reason == Reason::price_domain));
  BOOST_TEST(!direct[0].limit);
  BOOST_TEST(direct[1].eligible);
  BOOST_TEST(*direct[1].limit == 700050);
}

BOOST_AUTO_TEST_CASE(segments_are_independent) {
  Desk d(compile_desk(demo_selection(*catalog())));
  d.open_all();
  d.event(kChannel, {}, deep_books());
  d.event(kEquityChannel, {}, {{ES, Side::sell, {{700025, 2}}}});
  d.settle();
  const auto before = constructed(d.plant->current(), A, 7, 2);
  BOOST_REQUIRE(before.size() == 1u);
  const auto cl = d.owner_index(kChannel), eq = d.owner_index(kEquityChannel);
  BOOST_TEST(cl != eq);
  const auto cl_serial = d.plant->adapter().owner(cl).availability_serial;
  // Halting the whole equity segment leaves channel 1 rows and serial untouched.
  d.event(kEquityChannel, {Harness::status(kEquity, TradingState::halted, false, false)}, {});
  d.settle();
  const auto &s = d.plant->current();
  BOOST_TEST((rows(s, c::OpportunityKind::direct, ES, Side::buy).empty() ||
              !rows(s, c::OpportunityKind::direct, ES, Side::buy)[0].eligible));
  const auto after = constructed(s, A, 7, 2);
  BOOST_REQUIRE(after.size() == 1u);
  BOOST_TEST(after[0].eligible);
  BOOST_TEST(canonical_key(after[0]) == canonical_key(before[0]));
  BOOST_TEST(d.plant->adapter().owner(cl).availability_serial == cl_serial);
  // Channel 2's packet sequence runs independently of channel 1's.
  BOOST_TEST(d.packets[kChannel] == 2u);
  BOOST_TEST(d.packets[kEquityChannel] == 3u);
}

BOOST_AUTO_TEST_CASE(native_owner_binding_maps_layout_channels) {
  // Receiver owners 101/102 publish catalog layout channels 1/2: the compiler maps
  // through the binding instead of needing a relabelled catalog copy.
  const auto u = compile_desk(demo_selection(*catalog()), native_settings());
  BOOST_REQUIRE(u->owners.size() == 2u);
  BOOST_TEST(u->owners[0].channel.value() == kNativeCl);
  BOOST_TEST(u->owners[0].layout_channel.value() == 1u);
  BOOST_TEST(u->owners[1].channel.value() == kNativeEquity);
  BOOST_TEST(u->owners[1].layout_channel.value() == 2u);
  // Every CL instrument (including the recipe-7/47 sources) belongs to owner 101, the
  // equity denominations to owner 102.
  for (const auto id : basic_ids())
    BOOST_TEST(u->instruments[*u->slot(id)].owner_index == 0u);
  for (const auto id : kEquity)
    BOOST_TEST(u->instruments[*u->slot(id)].owner_index == 1u);
  // Economics are unchanged by the binding: same recipes and conversion as identity owners.
  const auto identity = compile_desk(demo_selection(*catalog()));
  BOOST_TEST(u->recipes.size() == identity->recipes.size());
  BOOST_TEST(u->manifest.label == identity->manifest.label);
  // The binding is part of the universe identity.
  BOOST_TEST(!(u->universe_digest == identity->universe_digest));

  // Live path: events arrive on receiver owners 101 and 102 with their own sequences.
  Desk d(u);
  d.open_all();
  d.event(kNativeCl, {}, deep_books());
  d.event(kNativeEquity, {}, {{ES, Side::sell, {{700025, 2}}}});
  d.settle();
  // Same hand-computed depth-two row as with identity owners: 70.00, 3 bundles.
  const auto deep = constructed(d.plant->current(), A, 7, 2);
  BOOST_REQUIRE(deep.size() == 1u);
  BOOST_TEST(deep[0].eligible);
  BOOST_TEST(deep[0].theoretical == q(70));
  BOOST_TEST(deep[0].maximum_bundles == 3);
  BOOST_TEST(deep[0].owner_index == 0u);
  BOOST_TEST(uses(deep[0], d.key(R, Side::sell, 7010)) == 1);
  const auto es = rows(d.plant->current(), c::OpportunityKind::direct, ES, Side::buy);
  BOOST_REQUIRE(es.size() == 1u);
  BOOST_TEST(es[0].eligible);
  BOOST_TEST(es[0].owner_index == 1u);
  // Segment independence: halting owner 102 leaves owner 101's rows and serial alone.
  const auto cl_serial = d.plant->adapter().owner(0).availability_serial;
  d.event(kNativeEquity, {Harness::status(kEquity, TradingState::halted, false, false)}, {});
  d.settle();
  const auto after = constructed(d.plant->current(), A, 7, 2);
  BOOST_REQUIRE(after.size() == 1u);
  BOOST_TEST(after[0].eligible);
  BOOST_TEST(d.plant->adapter().owner(0).availability_serial == cl_serial);
}

BOOST_AUTO_TEST_CASE(mismatched_owner_bindings_are_refused) {
  const auto refused = [](const EffectiveSettings &s, const SupportSelection &selection) {
    const auto out = try_compile(selection, s);
    BOOST_REQUIRE(!out);
    BOOST_TEST(out.error().code == "OWNER_MISMATCH");
    return out.error();
  };
  // Owner 101 without a layout binding means layout channel 101: the CL allowlist is on
  // layout channel 1, so it is refused (this is the case the host's relabelled catalog
  // used to paper over).
  auto unbound = native_settings();
  unbound.owners[0].layout_channel.reset();
  const auto e1 = refused(unbound, basic_cl_selection());
  BOOST_TEST(e1.detail.find("layout channel 1") != std::string::npos);
  // Two owners cannot both publish layout channel 1.
  auto twice = native_settings();
  twice.owners[1].layout_channel = ChannelId(1);
  twice.owners[1].allowlist = {A};
  const auto e2 = refused(twice, basic_cl_selection());
  BOOST_TEST(e2.detail.find("more than one receiver owner") != std::string::npos);
  // An equity owner cannot allowlist a CL instrument.
  auto foreign = native_settings();
  foreign.owners[1].allowlist = {A, ES};
  refused(foreign, basic_cl_selection());
  // Equity targets with no owner bound to layout channel 2 are refused with the reason.
  auto cl_only = native_settings();
  cl_only.owners.pop_back();
  const auto e3 = refused(cl_only, demo_selection(*catalog()));
  BOOST_TEST(e3.detail.find("layout channel 2 has no receiver owner binding") != std::string::npos);
  // The CL-only native binding still compiles the basic and deep CL universes.
  BOOST_TEST(bool(try_compile(deep_cl_selection(), cl_only)));
}
