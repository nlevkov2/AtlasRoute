#include "marketlab/scenario.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>

namespace marketlab {

using Json = nlohmann::json;

namespace {
constexpr std::uint32_t kScriptOwner = 0xA0; // owner ID stamped on scripted orders

[[noreturn]] void fail(const std::string &what) { throw std::runtime_error("scenario: " + what); }

void keys(const Json &j, std::initializer_list<const char *> required,
          std::initializer_list<const char *> optional, const std::string &where) {
  if (!j.is_object())
    fail(where + " is not an object");
  std::set<std::string> known;
  for (const char *k : required) {
    if (!j.contains(k))
      fail(where + " lacks " + k);
    known.insert(k);
  }
  known.insert(optional.begin(), optional.end());
  for (const auto &item : j.items())
    if (!known.contains(item.key()))
      fail(where + " has unknown key " + item.key());
}

std::string text(const Json &j, const char *key, const std::string &where) {
  if (!j.at(key).is_string())
    fail(where + "/" + key + " is not a string");
  return j.at(key).get<std::string>();
}

// Integers are decimal strings, as in the shared contracts.
std::int64_t integer(const Json &j, const char *key, const std::string &where) {
  const auto v = atlas::parse_decimal(text(j, key, where), 0, true);
  if (!v)
    fail(where + "/" + key + " is not a nonnegative integer");
  return v.value();
}

GeneratorConfig generator(const Json &j) {
  const std::string where = "background";
  GeneratorConfig c;
  const std::map<std::string, std::uint32_t *> settings{{"shock_down_bp", &c.shock_down_bp},
                                                        {"shock_up_bp", &c.shock_up_bp},
                                                        {"add_bp", &c.add_bp},
                                                        {"cancel_bp", &c.cancel_bp},
                                                        {"marketable_bp", &c.marketable_bp},
                                                        {"min_lots", &c.min_lots},
                                                        {"max_lots", &c.max_lots},
                                                        {"min_ticks", &c.min_ticks},
                                                        {"max_ticks", &c.max_ticks},
                                                        {"initial_levels", &c.initial_levels},
                                                        {"orders_per_level", &c.orders_per_level}};
  keys(j, {"seed"},
       {"shock_down_bp", "shock_up_bp", "add_bp", "cancel_bp", "marketable_bp", "min_lots",
        "max_lots", "min_ticks", "max_ticks", "initial_levels", "orders_per_level"},
       where);
  const auto seed = atlas::parse_u64(text(j, "seed", where));
  if (!seed)
    fail("background/seed is not an unsigned integer");
  c.seed = seed.value();
  for (const auto &[key, target] : settings)
    if (j.contains(key)) {
      const std::int64_t v = integer(j, key.c_str(), where);
      if (v > 1'000'000)
        fail("background/" + key + " is out of range");
      *target = static_cast<std::uint32_t>(v);
    }
  return c;
}
} // namespace

Scenario load_scenario(const std::filesystem::path &file, const atlas::Catalog &catalog) {
  std::ifstream in(file, std::ios::binary);
  const std::string bytes{std::istreambuf_iterator<char>(in), {}};
  if (!in)
    fail("cannot read " + file.string());
  const Json j = Json::parse(bytes, nullptr, false);
  if (j.is_discarded())
    fail("not valid JSON");
  keys(j, {"schema_version", "events"}, {"background", "description", "native_depth", "matching"},
       "scenario");
  if (j.at("schema_version") != "marketlab-scenario/1")
    fail("unsupported schema_version");
  if (!j.at("events").is_array())
    fail("events is not an array");

  Scenario s;
  s.hash = atlas::sha256(bytes);
  if (j.contains("background")) {
    s.background = true;
    s.generator = generator(j.at("background"));
  }

  if (j.contains("native_depth")) {
    const std::int64_t depth = integer(j, "native_depth", "scenario");
    if (depth > 2)
      fail("native_depth is above 2");
    s.native.depth = static_cast<unsigned>(depth);
  }

  const auto find_instrument = [&](const std::string &alias,
                                   const std::string &where) -> const auto & {
    for (const auto &i : catalog.definitions().instruments)
      if (std::find(i.aliases.begin(), i.aliases.end(), alias) != i.aliases.end())
        return i;
    fail(where + " names unknown instrument " + alias);
  };
  if (j.contains("matching")) {
    static const std::map<std::string, atlas::MatchingAlgorithm> kAlgorithms{
        {"F", atlas::MatchingAlgorithm::f}, {"A", atlas::MatchingAlgorithm::a},
        {"C", atlas::MatchingAlgorithm::c}, {"O", atlas::MatchingAlgorithm::o},
        {"K", atlas::MatchingAlgorithm::k}, {"Q", atlas::MatchingAlgorithm::q},
        {"S", atlas::MatchingAlgorithm::s}, {"T", atlas::MatchingAlgorithm::t}};
    if (!j.at("matching").is_object())
      fail("matching is not an object");
    for (const auto &m : j.at("matching").items()) {
      const auto a = m.value().is_string() ? kAlgorithms.find(m.value().get<std::string>())
                                           : kAlgorithms.end();
      if (a == kAlgorithms.end())
        fail("matching/" + m.key() + " is not a matching algorithm");
      const auto &spec = find_instrument(m.key(), "matching");
      if (spec.kind == atlas::InstrumentKind::fund)
        fail("matching does not apply to a fund");
      const auto loaded = engine_instruments(catalog, spec.endpoint.value());
      if (std::none_of(loaded.begin(), loaded.end(),
                       [&](const auto &i) { return i.id == local_id(spec.id); }))
        fail("matching names an instrument this build does not match");
      s.native.matching[local_id(spec.id)] = a->second;
    }
  }

  std::map<std::string, SimTime> placed;
  std::set<std::string> cancelled;
  std::map<std::uint32_t, std::vector<EngineInstrument>> engines;
  for (const auto &e : j.at("events")) {
    const std::string where = "event " + std::to_string(s.events.size());
    if (!e.is_object() || !e.contains("type") || !e.contains("time_ns"))
      fail(where + " lacks type or time_ns");
    const std::string type = text(e, "type", where);
    ScenarioEvent out;
    out.time = integer(e, "time_ns", where);

    if (type == "CANCEL") {
      keys(e, {"time_ns", "type", "ref"}, {}, where);
      out.kind = ScenarioEvent::Kind::Cancel;
      out.ref = text(e, "ref", where);
      const auto p = placed.find(out.ref);
      if (p == placed.end() || p->second > out.time || !cancelled.insert(out.ref).second)
        fail(where + " cancels an order that is not placed before it, or twice");
      s.events.push_back(std::move(out));
      continue;
    }
    const bool place = type == "PLACE";
    if (place)
      keys(e, {"time_ns", "type", "ref", "instrument", "side", "price", "quantity", "tif"},
           {"display", "lmm"}, where);
    else if (type == "STATE")
      keys(e, {"time_ns", "type", "instrument", "state"}, {}, where);
    else
      fail(where + " has unknown type " + type);

    const auto *spec = &find_instrument(text(e, "instrument", where), where);
    out.endpoint = spec->endpoint.value();
    out.instrument = local_id(spec->id);
    auto [engine, added] = engines.try_emplace(out.endpoint);
    if (added)
      engine->second = engine_instruments(catalog, out.endpoint);
    const auto loaded = std::find_if(engine->second.begin(), engine->second.end(),
                                     [&](const auto &i) { return i.id == out.instrument; });
    if (loaded == engine->second.end())
      fail(where + " names an instrument this build does not match");

    if (!place) {
      static const std::map<std::string, atlas::TradingState> kStates{
          {"CLOSED", atlas::TradingState::closed},
          {"PREOPEN", atlas::TradingState::preopen},
          {"OPEN", atlas::TradingState::open},
          {"HALTED", atlas::TradingState::halted},
          {"EXPIRED", atlas::TradingState::expired}};
      const auto state = kStates.find(text(e, "state", where));
      if (state == kStates.end())
        fail(where + " has an unknown state");
      out.kind = ScenarioEvent::Kind::State;
      out.state = state->second;
      s.events.push_back(std::move(out));
      continue;
    }

    out.ref = text(e, "ref", where);
    if (out.ref.empty() || !placed.emplace(out.ref, out.time).second)
      fail(where + " reuses an order name or has none");
    const std::string side = text(e, "side", where), tif = text(e, "tif", where);
    const auto price = atlas::parse_decimal(text(e, "price", where), spec->pricing.scale);
    if ((side != "BUY" && side != "SELL") || (tif != "DAY" && tif != "IOC") || !price)
      fail(where + " has an invalid side, tif or price");
    out.order = {kScriptOwner, side == "BUY" ? Side::Buy : Side::Sell, price.value(),
                 integer(e, "quantity", where), tif == "DAY" ? Tif::Day : Tif::Ioc};
    if (e.contains("display"))
      out.order.display = integer(e, "display", where);
    if (e.contains("lmm")) {
      const std::int64_t maker = integer(e, "lmm", where);
      if (maker < 1 || maker > 2)
        fail(where + " has an unknown lmm");
      out.order.maker = static_cast<unsigned>(maker);
    }
    if (OrderBook(loaded->rules).validate(out.order) != RejectReason::None)
      fail(where + " breaks the instrument's tick, guard or quantity rules");
    s.events.push_back(std::move(out));
  }
  return s;
}

} // namespace marketlab
