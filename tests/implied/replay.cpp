// T7 replay, incremental/full-recompute parity, determinism and shared-vector tests
// (ticker-plant spec §§8.4, 13, 15.2, 15.3 determinism gate).
//
// Purpose
//   * After every book/status/hold change, compare the incremental plant's canonical
//     content digest with an independent full recomputation built from scratch over the
//     same final state.
//   * Replay an identical recorded input journal into a fresh plant and compare every
//     logical publication digest (not only the final state).
//   * Run scenarios/ticker-plant/vectors/*.json through the real plant; the same files
//     are checked by the Python Fraction oracle (ticker-python-reference).
//   The journal here is the harness's own input log (no sends, no simulator state); the
//   sealed core/receiver/hold journal format is future coordinated work.
#define BOOST_TEST_MODULE AtlasTickerReplay
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"
#include <fstream>
#include <nlohmann/json.hpp>

using namespace ticker_test;

namespace {

// Recorded core input: a receiver event or a hold overlay.
struct Step {
  std::vector<md::StatusOperation> statuses;
  std::vector<SideSet> sides;
  std::optional<std::vector<c::SourceHold>> holds = std::nullopt;
  std::uint64_t hold_revision = 0;
};

// Independent model of the final public state for the full recompute.
struct Model {
  std::map<std::tuple<InstrumentId, Side, c::BookDomain>, std::vector<Lv>> books;
  std::map<InstrumentId, md::StatusOperation> status;
  std::vector<c::SourceHold> holds;
  void apply(const Step &step) {
    for (const auto &s : step.statuses)
      for (const auto &id : s.scope) {
        auto one = s;
        one.scope = {id};
        status[id] = one;
      }
    for (const auto &set : step.sides)
      books[{set.instrument, set.side, set.domain}] = set.levels;
    if (step.holds)
      holds = *step.holds;
  }
};

// Build a fresh plant directly at the model's final state and fully refresh it.
std::pair<ContentHash, std::string> full_recompute(const Model &model) {
  Harness fresh;
  fresh.open_all();
  std::vector<md::StatusOperation> statuses;
  for (const auto &[id, s] : model.status)
    statuses.push_back(s);
  std::vector<SideSet> sides;
  for (const auto &[k, levels] : model.books)
    if (!levels.empty())
      sides.push_back({std::get<0>(k), std::get<1>(k), levels, std::get<2>(k)});
  fresh.event(statuses, sides);
  if (!model.holds.empty())
    fresh.holds(1, model.holds);
  fresh.settle();
  return {fresh.plant->current().content_digest, describe(fresh.plant->current())};
}

c::SourceHold hold(InstrumentId id, Side resting, std::int64_t price, std::int64_t lots,
                   const Harness &h) {
  c::SourceHold out;
  out.resource = h.key(id, resting, price);
  out.quantity = ContractQty::make(lots).value();
  out.conflict = h.owner_conflict();
  return out;
}

// The recorded journal: price, size, delete, clear, status, hold and implied changes.
std::vector<Step> journal(const Harness &h) {
  std::vector<Step> steps;
  steps.push_back({{},
                   {{A, Side::sell, {{10000, 10}}},
                    {C, Side::sell, {{9700, 10}}},
                    {B, Side::buy, {{9820, 1}, {9810, 3}}}}});
  steps.push_back({{}, {{D, Side::sell, {{9550, 2}}}, {C, Side::buy, {{9690, 4}}}}});
  steps.push_back({{}, {{B, Side::buy, {{9820, 2}, {9810, 3}}}}});    // size
  steps.push_back({{}, {{A, Side::sell, {{9999, 4}, {10000, 10}}}}}); // price/rank
  steps.push_back({{}, {{R, Side::sell, {{4200, 3}}}, {B, Side::sell, {{9830, 2}}}}});
  steps.push_back({{Harness::status({C}, TradingState::halted)}, {}}); // status
  steps.push_back({{Harness::status({C})}, {}});                       // reopen
  Step held;
  held.holds = std::vector<c::SourceHold>{hold(A, Side::sell, 9999, 3, h)}; // hold
  held.hold_revision = 1;
  steps.push_back(held);
  steps.push_back({{}, {{S23, Side::sell, {{110, 4}}}, {S23, Side::buy, {{100, 2}}}}});
  steps.push_back(
      {{}, {{A, Side::sell, {{10002, 2}}, c::BookDomain::disseminated_implied}}}); // implied
  steps.push_back({{}, {{B, Side::buy, {}}}});                                     // clear
  return steps;
}

void apply(Harness &h, const Step &step) {
  if (step.holds)
    h.holds(step.hold_revision, *step.holds);
  else
    h.event(step.statuses, step.sides);
}

// Publication digests in order, from the bounded trace.
std::vector<ContentHash> publications(const Harness &h) {
  std::vector<ContentHash> out;
  for (const auto &r : h.plant->trace().records())
    if (r.stage == PlantStage::candidate_publication)
      out.push_back(r.digest);
  return out;
}

Side side_of(const std::string &s) { return s == "BUY" ? Side::buy : Side::sell; }
InstrumentId instrument_of(const std::string &s) {
  static const std::map<std::string, InstrumentId> names{
      {"A", A},   {"B", B},   {"C", C},   {"D", D}, {"SP", SP},  {"SD", SD},
      {"AQ", AQ}, {"BF", BF}, {"CF", CF}, {"R", R}, {"S23", S23}};
  return names.at(s);
}
// "98.20" -> Rational 9820/100 exactly (no floating point).
Rational decimal(const std::string &text) {
  const bool negative = !text.empty() && text[0] == '-';
  const auto body = negative ? text.substr(1) : text;
  const auto dot = body.find('.');
  std::int64_t whole = std::stoll(body.substr(0, dot)), num = 0, den = 1;
  if (dot != std::string::npos)
    for (const char ch : body.substr(dot + 1)) {
      num = num * 10 + (ch - '0');
      den *= 10;
    }
  const auto n = whole * den + num;
  return q(negative ? -n : n, den);
}
std::int64_t hundredths(const std::string &text) {
  const auto r = decimal(text);
  return multiply(r, q(100)).value().numerator();
}

} // namespace

BOOST_AUTO_TEST_CASE(incremental_matches_full_recompute_after_every_change) {
  Harness h;
  h.open_all();
  Model model;
  for (const auto &step : journal(h)) {
    apply(h, step);
    model.apply(step);
    h.settle();
    const auto full = full_recompute(model);
    if (!(h.plant->current().content_digest == full.first))
      BOOST_TEST(describe(h.plant->current()) == full.second);
    BOOST_TEST(h.plant->current().content_digest == full.first);
  }
}

BOOST_AUTO_TEST_CASE(bounded_slices_match_unbounded_at_every_step) {
  PlantBounds slow;
  slow.fairness_tuples = 1;
  Harness bounded(slow);
  Harness unbounded;
  bounded.open_all();
  unbounded.open_all();
  for (const auto &step : journal(bounded)) {
    apply(bounded, step);
    apply(unbounded, step);
    bounded.settle();
    unbounded.settle();
    if (!(bounded.plant->current().content_digest == unbounded.plant->current().content_digest))
      BOOST_TEST(describe(bounded.plant->current()) == describe(unbounded.plant->current()));
    BOOST_TEST(bounded.plant->current().content_digest ==
               unbounded.plant->current().content_digest);
  }
}

BOOST_AUTO_TEST_CASE(replay_reproduces_every_publication) {
  const auto run = [] {
    Harness h;
    h.open_all();
    for (const auto &step : journal(h)) {
      apply(h, step);
      h.settle();
    }
    return publications(h);
  };
  const auto first = run();
  const auto second = run();
  BOOST_TEST(first.size() > 10u);
  BOOST_TEST(first == second, boost::test_tools::per_element());
}

// Run one shared vector file through a plant compiled with `selection`. An expectation's
// optional "depth" (default 1) selects the construction: a DEEP_CL_DEPTH2_V1 row shares
// its outer recipe ID with the depth-one row. Returns the number of checked rows.
static std::size_t replay_vectors(const char *file, const SupportSelection &selection) {
  std::ifstream in(std::string(ATLAS_SOURCE_DIR) + "/scenarios/ticker-plant/vectors/" + file);
  BOOST_REQUIRE(in.good());
  const auto data = nlohmann::json::parse(in);
  BOOST_REQUIRE(data.at("kind") == "ATLAS_TICKER_VECTORS_V1");
  // Local rows of one (recipe, depth) construction.
  const auto local_at = [](const PlantSnapshot &s, std::uint32_t recipe, std::uint32_t depth) {
    auto out = local(s, recipe);
    out.erase(std::remove_if(out.begin(), out.end(),
                             [&](const auto &r) { return r.composition_depth != depth; }),
              out.end());
    return out;
  };
  std::size_t checked = 0;
  for (const auto &vector : data.at("vectors")) {
    BOOST_TEST_CONTEXT(file << " vector " << vector.at("id").get<std::string>()) {
      Harness h(compile_basic({}, selection), 2);
      h.open_all();
      std::map<std::pair<InstrumentId, Side>, std::vector<Lv>> books;
      for (const auto &b : vector.at("books")) {
        auto &levels = books[{instrument_of(b[0]), side_of(b[1])}];
        levels.push_back({hundredths(b[2]), b[3].get<std::int64_t>()});
      }
      std::vector<SideSet> sides;
      for (auto &[k, levels] : books) {
        // Receiver sides are ordered best first.
        std::sort(levels.begin(), levels.end(), [&](const Lv &x, const Lv &y) {
          return k.second == Side::buy ? x.price > y.price : x.price < y.price;
        });
        sides.push_back({k.first, k.second, levels});
      }
      h.event({}, sides);
      h.settle();
      for (const auto &e : vector.at("expect")) {
        const auto recipe = e.at("recipe").get<std::uint32_t>();
        const auto depth = e.value("depth", 1u);
        const auto quote = decimal(e.at("quote").get<std::string>());
        const auto all = local_at(h.plant->current(), recipe, depth);
        std::vector<OpportunityRecord> match;
        for (const auto &row : all)
          if (row.theoretical == quote)
            match.push_back(row);
        BOOST_REQUIRE(match.size() == 1u);
        const auto &row = match[0];
        BOOST_TEST(row.target_quantum == e.at("q").get<std::int64_t>());
        BOOST_TEST(row.maximum_bundles == e.at("max_bundles").get<std::int64_t>());
        BOOST_TEST(row.eligible == e.at("eligible").get<bool>());
        if (e.at("limit").is_null())
          BOOST_TEST(!row.limit.has_value());
        else
          BOOST_TEST(row.limit.value() == hundredths(e.at("limit").get<std::string>()));
        if (e.contains("display"))
          BOOST_TEST(row.displayed.value() == hundredths(e.at("display").get<std::string>()));
        if (e.contains("reason"))
          BOOST_TEST(reason_name(row.reason) == e.at("reason").get<std::string>());
        BOOST_TEST(row.consumption.size() == e.at("keys").size());
        for (const auto &k : e.at("keys")) {
          bool found = false;
          for (const auto &use : row.consumption.values())
            found = found ||
                    (use.key.instrument == instrument_of(k[0]) && use.key.side == side_of(k[1]) &&
                     use.key.price.coefficient == hundredths(k[2]) &&
                     use.lots_per_bundle == k[3].get<std::int64_t>());
          BOOST_TEST(found);
        }
        if (e.contains("friction")) {
          std::vector<AllocatedPrice> refs;
          for (const auto &[name, value] : e.at("friction").at("refs").items())
            refs.push_back({decimal(value.get<std::string>()), instrument_of(name), {}});
          const auto f = price_friction(h.plant->universe(), row, refs);
          BOOST_REQUIRE(f.has_value());
          BOOST_TEST(f->amount == decimal(e.at("friction").at("usd").get<std::string>()));
        }
        // No unlisted row of this recipe exists.
        std::size_t listed = 0;
        for (const auto &other : vector.at("expect"))
          listed +=
              other.at("recipe").get<std::uint32_t>() == recipe && other.value("depth", 1u) == depth
                  ? 1u
                  : 0u;
        BOOST_TEST(all.size() == listed);
        ++checked;
      }
      if (vector.contains("absent_recipes"))
        for (const auto &r : vector.at("absent_recipes"))
          BOOST_TEST(local_at(h.plant->current(), r.get<std::uint32_t>(), 1).empty());
    }
  }
  return checked;
}

BOOST_AUTO_TEST_CASE(shared_vectors_through_the_plant) {
  BOOST_TEST(replay_vectors("basic.json", basic_cl_selection()) >= 9u);
  // Depth-two vectors through the DEEP_CL_DEPTH2_V1 universe (matcher depth two):
  // D01 two rows, D02 two, D03 three.
  BOOST_TEST(replay_vectors("deep.json", deep_cl_selection()) == 7u);
}
