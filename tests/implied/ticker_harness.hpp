// Shared fake-core harness for the ticker-plant tests (ticker-plant spec §§12, 14).
//
// Purpose and ownership
//   The harness plays the core owner: it loads the committed v2 catalog, compiles the
//   BASIC_CL_DEPTH1_V1 universe, owns one real receiver `market_data::BookStore` for
//   channel 1 and one `TickerPlant`, assigns strictly increasing core application order
//   and feeds every committed receiver generation to `TickerPlant::on_receiver` exactly
//   as the engine core will.
//
// What is real and what is a double
//   The BookStore (staging, report continuity, status permission gates, VALID/LIVE
//   restoration, lineage, invalidation, fencing) is the receiver's production code. The
//   native wire decoder/reducer in front of it is NOT driven here: events are supplied as
//   already-normalized `StagedEvent`s, and `ReducerOutput` is assembled by the harness
//   (commits, invalidations, trades). That reducer is the receiver workstream's tested
//   component; nothing in these tests claims integrated wire-to-plant behavior.
//   Hold overlays and parent contexts are test doubles of the agreed risk/core contracts.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/implied/planner_projection.hpp>
#include <atlas/implied/ticker_plant.hpp>

#include <boost/test/unit_test.hpp>
#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace ticker_test {

using namespace atlas;
using namespace atlas::implied;
namespace c = atlas::contracts;
namespace md = atlas::market_data;

// Committed basic-universe identities (catalog-contract-v2 foundation catalog).
inline InstrumentId iid(const char *hex) { return InstrumentId::parse(hex).value(); }
inline const InstrumentId A = iid("01000000000000000100000000000000");
inline const InstrumentId B = iid("01000000000000000200000000000000");
inline const InstrumentId C = iid("01000000000000000300000000000000");
inline const InstrumentId D = iid("01000000000000000400000000000000");
inline const InstrumentId SP = iid("01000000000000003000000000000000");
inline const InstrumentId SD = iid("01000000000000003100000000000000");
inline const InstrumentId AQ = iid("01000000000000003200000000000000");
inline const InstrumentId BF = iid("01000000000000003300000000000000");
inline const InstrumentId CF = iid("01000000000000003400000000000000");
inline const InstrumentId R = iid("01000000000000003500000000000000");
inline const InstrumentId S23 = iid("01000000000000005500000000000000");
inline const std::vector<InstrumentId> &basic_ids() {
  static const std::vector<InstrumentId> ids = [] {
    std::vector<InstrumentId> v{A, B, C, D, SP, SD, AQ, BF, CF, R, S23};
    std::sort(v.begin(), v.end());
    return v;
  }();
  return ids;
}
inline constexpr std::uint32_t kChannel = 1;
// 2026-12-08T00:00:00Z: before every basic lifecycle cutoff (earliest 2026-12-20).
inline constexpr std::int64_t kBeforeCutoff = 1796688000LL * 1000000000LL;

// Nonzero sequence/epoch counters are admitted only through `make`.
template <class T> T seq(std::uint64_t value) { return T::make(value).value(); }

// Exact rational helper.
inline Rational q(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Price at scale 2 (whole quote * 100).
inline Price px(InstrumentId id, std::int64_t hundredths) { return Price{hundredths, id}; }

// Load the committed shared bundle once.
inline std::shared_ptr<const SharedContractBundle> bundle() {
  static const auto loaded = load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                                                "scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    BOOST_FAIL(std::string("bundle unavailable: ") + loaded.error().code + " " +
               loaded.error().path + " " + loaded.error().detail);
  return loaded.value();
}
inline std::shared_ptr<const Catalog> catalog() { return bundle()->foundation->catalog; }

// Effective settings with one owner (channel 1) and the 11 basic instruments.
inline EffectiveSettings settings() {
  EffectiveSettings s;
  s.run = RunId::generated(41, 1).value();
  s.boot = BootId::generated(41, 2).value();
  s.config = ConfigEpoch::make(1).value();
  s.settings_revision = 7;
  s.producer = ProducerId(3);
  s.conflict_prefix = 0x7100;
  s.owners.push_back({ChannelId(kChannel), basic_ids(), std::nullopt});
  return s;
}
inline CatalogRef catalog_ref(const EffectiveSettings &s) {
  CatalogRef ref;
  ref.run = s.run;
  ref.config = s.config;
  ref.catalog = catalog()->definitions().epoch;
  return ref;
}

// Compile the basic universe or fail the test with the compiler's diagnostic.
inline std::shared_ptr<const CompiledUniverse>
compile_basic(PlantBounds bounds = {}, SupportSelection selection = basic_cl_selection()) {
  const auto s = settings();
  auto compiled = compile(catalog(), catalog_ref(s), s, selection, bounds);
  if (!compiled)
    BOOST_FAIL("compile refused: " + compiled.error().code + " " + compiled.error().path + " " +
               compiled.error().detail);
  return compiled.value();
}

// One resting level (whole-quote hundredths, native lots).
struct Lv {
  std::int64_t price;
  std::int64_t lots;
};
// One complete side replacement.
struct SideSet {
  InstrumentId instrument;
  Side side;
  std::vector<Lv> levels;
  c::BookDomain domain = c::BookDomain::explicit_book;
};

struct Harness {
  std::shared_ptr<const CompiledUniverse> universe;
  std::unique_ptr<md::BookStore> store;
  std::unique_ptr<TickerPlant> plant;
  std::uint64_t core = 0;
  std::uint32_t packet = 0;
  std::map<InstrumentId, std::uint64_t> reports;
  std::int64_t clock_ns = 1'000'000;

  // Build the universe, a real store with every basic instrument and the plant.
  explicit Harness(PlantBounds bounds = {}, std::uint16_t implied_depth = 2)
      : Harness(compile_basic(bounds), implied_depth) {}
  Harness(std::shared_ptr<const CompiledUniverse> u, std::uint16_t implied_depth)
      : universe(std::move(u)) {
    md::BookStore::Settings s;
    s.run = universe->settings.run;
    s.config = universe->settings.config;
    s.catalog = universe->catalog_ref;
    s.channel = ChannelId(kChannel);
    s.epoch = ChannelEpoch::make(1).value();
    std::vector<md::BookStore::InstrumentAdmission> admissions;
    for (const auto &id : basic_ids()) {
      md::BookStore::InstrumentAdmission a;
      a.instrument = id;
      a.definition_version = catalog()->find(id)->definition_version;
      a.explicit_depth = 10;
      a.implied_depth = implied_depth;
      admissions.push_back(a);
    }
    auto built = md::BookStore::create(s, admissions);
    BOOST_REQUIRE(bool(built));
    store = std::move(built.value());
    auto made = TickerPlant::create(universe);
    BOOST_REQUIRE(bool(made));
    plant = std::move(made.value());
  }

  CoreSeq next_core() { return seq<CoreSeq>(++core); }
  c::ClockStamp stamp() {
    c::ClockStamp v;
    v.clock_id = 3;
    v.epoch = ClockEpoch::make(1).value();
    v.domain = c::ClockDomain::local_monotonic;
    v.value_ns = clock_ns;
    clock_ns += 1000;
    return v;
  }
  c::ChannelCut next_cut() {
    c::ChannelCut cut;
    cut.channel = ChannelId(kChannel);
    cut.epoch = ChannelEpoch::make(1).value();
    cut.packet = seq<PacketSeq>(++packet);
    cut.message_ordinal = 1;
    cut.event_ordinal = packet;
    return cut;
  }

  // Deliver a receiver output (built from a committed generation) to the plant.
  PlantEffects deliver(md::ReducerOutput output) {
    return plant->on_receiver(next_core(), ChannelId(kChannel), output, *store);
  }

  // Stage and commit one complete event through the real store, then deliver it.
  PlantEffects event(std::vector<md::StatusOperation> statuses, const std::vector<SideSet> &sides,
                     bool restore = true, std::vector<md::CanonicalTrade> trades = {}) {
    md::StagedEvent ev;
    ev.cut = next_cut();
    ev.statuses = std::move(statuses);
    std::map<InstrumentId, std::uint64_t> last;
    for (const auto &set : sides) {
      auto push = [&](md::BookOperation op) {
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
    auto staged = store->stage(ev);
    if (!staged)
      BOOST_FAIL(std::string("stage refused: ") + md::book_error_name(staged.error().error) + " " +
                 staged.error().field);
    auto committed =
        store->commit(std::move(staged.value()), seq<CoreSeq>(core + 1), stamp(), restore);
    BOOST_REQUIRE(bool(committed));
    md::ReducerOutput out;
    out.commits.push_back(committed.value());
    out.trades = std::move(trades);
    return deliver(std::move(out));
  }

  // OPEN status with permissions for the whole universe (or a scope).
  static md::StatusOperation status(std::vector<InstrumentId> scope,
                                    TradingState state = TradingState::open, bool order = true,
                                    bool implication = true) {
    md::StatusOperation op;
    op.scope = std::move(scope);
    op.normalized = state;
    op.order_permission = order;
    op.implication_permission = implication;
    return op;
  }

  // Bring the owner to an available, all-OPEN baseline with a known lifecycle clock.
  void open_all() {
    (void)plant->on_lifecycle_time(next_core(), kBeforeCutoff);
    event({status(basic_ids())}, {});
  }

  // Refresh until no continuation remains (bounded loop to catch livelock).
  RefreshOutcome settle() {
    RefreshOutcome last;
    for (int i = 0; i < 10000 && plant->continuation_pending(); ++i)
      last = plant->refresh(next_core());
    BOOST_REQUIRE(!plant->continuation_pending());
    return last;
  }

  // Install a hold overlay (risk/core double) at the next revision.
  PlantEffects holds(std::uint64_t revision, std::vector<c::SourceHold> rows,
                     std::vector<ComponentLock> locks = {},
                     std::vector<LineageBridge> bridges = {}) {
    HoldOverlay overlay;
    overlay.run = universe->settings.run;
    overlay.catalog = universe->catalog_ref.catalog;
    overlay.revision = revision;
    overlay.holds = std::move(rows);
    overlay.locks = std::move(locks);
    overlay.bridges = std::move(bridges);
    return plant->on_holds(next_core(), overlay);
  }
  c::ConflictId owner_conflict() const { return universe->owners[0].conflict; }
  c::PrimitiveResourceKey key(InstrumentId id, Side resting, std::int64_t price) const {
    return make_key(id, resting, px(id, price), plant->adapter().owner(0).lineage);
  }
};

// Rows of one kind for a target and side in the current publication.
inline std::vector<OpportunityRecord> rows(const PlantSnapshot &s, c::OpportunityKind kind,
                                           InstrumentId target, Side side,
                                           std::optional<std::uint32_t> recipe = std::nullopt) {
  const auto &all = kind == c::OpportunityKind::direct                 ? s.direct
                    : kind == c::OpportunityKind::disseminated_implied ? s.disseminated
                                                                       : s.local;
  std::vector<OpportunityRecord> out;
  for (const auto &row : all)
    if (row.target == target && row.side == side &&
        (!recipe || (row.recipe && row.recipe->value() == *recipe)))
      out.push_back(row);
  return out;
}
// Human-readable projection of the same fields the content digest covers, so a parity
// failure prints the differing rows instead of two opaque hashes.
inline std::string describe(const PlantSnapshot &s) {
  std::string out;
  const auto row = [&](const char *kind, const OpportunityRecord &r) {
    out += std::string(kind) + " t=" + std::to_string(r.target.bytes()[8]) +
           (r.side == Side::buy ? " B" : " S") +
           " rcp=" + std::to_string(r.recipe ? r.recipe->value() : 0u) +
           " Q=" + std::to_string(r.theoretical.numerator()) + "/" +
           std::to_string(r.theoretical.denominator()) +
           " max=" + std::to_string(r.maximum_bundles) + " el=" + std::to_string(r.eligible) +
           " why=" + reason_name(r.reason) + " rank=" + std::to_string(r.level_rank) +
           " tup=" + std::to_string(r.tuple_ordinal) + " q=" + std::to_string(r.target_quantum) +
           " min=" + std::to_string(r.minimum_bundles) +
           " disp=" + (r.displayed ? std::to_string(*r.displayed) : "-") +
           " lim=" + (r.limit ? std::to_string(*r.limit) : "-") +
           " act=" + std::to_string(static_cast<int>(r.actionability)) + " keys=";
    for (const auto &u : r.consumption.values())
      out += std::to_string(u.key.instrument.bytes()[8]) + "@" +
             std::to_string(u.key.price.coefficient) + "x" + std::to_string(u.lots_per_bundle) +
             "/L" + std::to_string(u.key.lineage_epoch) + (u.key.side == Side::buy ? "b" : "s") +
             std::to_string(u.key.known_source_domain) + ",";
    out += "\n";
  };
  for (const auto &r : s.direct)
    row("D", r);
  for (const auto &r : s.disseminated)
    row("I", r);
  for (const auto &r : s.local)
    row("L", r);
  for (const auto &c : s.recipes)
    out += "cov " + std::to_string(c.recipe.value()) + " " + recipe_state_name(c.state) +
           " st=" + std::to_string(static_cast<int>(c.status)) +
           " kept=" + std::to_string(c.retained) + "\n";
  out += "agg=" + std::to_string(static_cast<int>(s.aggregate)) +
         " crossed=" + std::to_string(s.combined_crossed.size()) + "\n";
  return out;
}

inline std::vector<OpportunityRecord> local(const PlantSnapshot &s, std::uint32_t recipe) {
  std::vector<OpportunityRecord> out;
  for (const auto &row : s.local)
    if (row.recipe && row.recipe->value() == recipe)
      out.push_back(row);
  return out;
}

} // namespace ticker_test

// Boost.Test diagnostic printers for strong types (found by ADL; test-only).
namespace atlas {
inline std::ostream &boost_test_print_type(std::ostream &os, const Rational &r) {
  return os << r.numerator() << '/' << r.denominator();
}
inline std::ostream &boost_test_print_type(std::ostream &os, const ContentHash &) {
  return os << "<hash>";
}
template <class Tag> std::ostream &boost_test_print_type(std::ostream &os, const OpaqueId<Tag> &) {
  return os << "<id>";
}
namespace contracts {
inline std::ostream &boost_test_print_type(std::ostream &os, const Coverage &c) {
  return os << static_cast<int>(c);
}
inline std::ostream &boost_test_print_type(std::ostream &os, const PrimitiveResourceKey &k) {
  return os << "key(" << k.price.coefficient << ")";
}
} // namespace contracts
} // namespace atlas
