// Scenario adapters for legacy simulator inputs and owned atlas-scenario/1 events.
// V2 admission uses shared bounded/hash-bound validation before converting to book
// handles and transport controls. Legacy parsing remains explicit for pinned runs.
#include "marketlab/scenario.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <stdexcept>
#include <type_traits>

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

// Require the exact typed scenario string field and retain its diagnostic context.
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

constexpr SimTime kLongest = 3'600'000'000'000; // one hour: longer delays are script errors
// Parse optional nonnegative scenario time without unchecked multiplication.
SimTime optional_time(const Json &j, const char *key, const std::string &where, SimTime otherwise) {
  if (!j.contains(key))
    return otherwise;
  const std::int64_t v = integer(j, key, where);
  if (v > kLongest)
    fail(where + "/" + key + " is above one hour");
  return v;
}

// Validate a closed legacy fault payload without silently accepting unknown transport controls.
Fault fault(const Json &e, const std::string &where, std::uint32_t broker,
            const std::set<std::uint32_t> &gateways) {
  using K = Fault::Kind;
  struct Form {
    K kind;
    std::vector<const char *> keys; // besides time_ns, type and fault
  };
  static const std::map<std::string, Form> kForms{
      {"FEED", {K::Feed, {"channel", "path", "loss_bp", "delay_ns", "jitter_ns"}}},
      {"DISCONNECT", {K::Disconnect, {"endpoint"}}},
      {"OUTAGE", {K::Outage, {"endpoint", "duration_ns"}}},
      {"REPORT_DELAY", {K::ReportDelay, {"endpoint", "delay_ns"}}},
      {"REPORT_DROP", {K::ReportDrop, {"endpoint", "count"}}},
      {"REPORT_DUPLICATE", {K::ReportDuplicate, {"endpoint", "count"}}},
      {"PARTIAL_WRITE", {K::PartialWrite, {"endpoint"}}},
      {"FORWARDING_HOLD", {K::ForwardingHold, {"endpoint", "delay_ns"}}},
      {"STALE_HOLDINGS", {K::StaleHoldings, {"stale"}}},
      {"STALL", {K::Stall, {"duration_ns"}}},
      {"FENCE_DROP", {K::FenceDrop, {"endpoint", "count"}}},
      {"LATE_GROUP", {K::LateGroup, {"endpoint"}}}};
  Fault f;
  f.name = text(e, "fault", where);
  const auto form = kForms.find(f.name);
  if (form == kForms.end())
    fail(where + " has an unknown fault " + f.name);
  f.kind = form->second.kind;
  std::set<std::string> allowed{"time_ns", "type", "fault"};
  for (const char *k : form->second.keys) {
    if (!e.contains(k))
      fail(where + " lacks " + k);
    allowed.insert(k);
  }
  for (const auto &item : e.items())
    if (!allowed.contains(item.key()))
      fail(where + " has unknown key " + item.key());

  f.delay = optional_time(e, "delay_ns", where, 0);
  f.jitter = optional_time(e, "jitter_ns", where, 0);
  f.duration = optional_time(e, "duration_ns", where, 0);
  const auto small = [&](const char *key, std::int64_t most) -> std::uint32_t {
    if (!e.contains(key))
      return 0;
    const std::int64_t v = integer(e, key, where);
    if (v > most)
      fail(where + "/" + key + " is out of range");
    return static_cast<std::uint32_t>(v);
  };
  f.loss_bp = small("loss_bp", 10'000);
  f.count = small("count", 1'000'000);
  if (f.kind == K::Feed) {
    f.endpoint = small("channel", 1'000);
    const std::string path = text(e, "path", where);
    f.path_a = path == "A" || path == "BOTH";
    f.path_b = path == "B" || path == "BOTH";
    if ((!f.path_a && !f.path_b) || !gateways.contains(f.endpoint))
      fail(where + " names an unknown path or channel");
  } else if (e.contains("endpoint")) {
    f.endpoint = small("endpoint", 1'000);
    if (f.endpoint != broker && !gateways.contains(f.endpoint))
      fail(where + " names an endpoint this build does not run");
  }
  if (f.kind == K::StaleHoldings) {
    const std::string stale = text(e, "stale", where);
    if (stale != "TRUE" && stale != "FALSE")
      fail(where + "/stale is not TRUE or FALSE");
    f.stale = stale == "TRUE";
  }
  if (f.kind == K::Stall && f.duration > 5'000'000'000)
    fail(where + " stalls for more than 5 s");
  return f;
}

// Validate legacy background settings before constructing the deterministic generator.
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
                                                        {"orders_per_level", &c.orders_per_level},
                                                        {"add_latency_ms", &c.add_latency_ms}};
  keys(j, {"seed"},
       {"shock_down_bp", "shock_up_bp", "add_bp", "cancel_bp", "marketable_bp", "min_lots",
        "max_lots", "min_ticks", "max_ticks", "initial_levels", "orders_per_level",
        "add_latency_ms"},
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

// Parse explicitly legacy scenario input without reinterpreting it as shared v2.
Scenario load_scenario(const std::filesystem::path &file, const atlas::Catalog &catalog) {
  std::ifstream in(file, std::ios::binary);
  const std::string bytes{std::istreambuf_iterator<char>(in), {}};
  if (!in)
    fail("cannot read " + file.string());
  const Json j = Json::parse(bytes, nullptr, false);
  if (j.is_discarded())
    fail("not valid JSON");
  keys(j, {"schema_version", "events"},
       {"background", "description", "native_depth", "matching", "public_feeds",
        "implied_tie_order", "options", "fx"},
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

  if (j.contains("fx")) {
    const std::string fx = text(j, "fx", "scenario");
    if (fx != "TRUE" && fx != "FALSE")
      fail("fx is not TRUE or FALSE");
    s.native.fx = fx == "TRUE";
  }
  if (j.contains("options")) {
    const std::string options = text(j, "options", "scenario");
    if (options != "TRUE" && options != "FALSE")
      fail("options is not TRUE or FALSE");
    s.native.options = options == "TRUE";
  }

  if (j.contains("implied_tie_order")) {
    const std::string order = text(j, "implied_tie_order", "scenario");
    if (order != "STANDARD" && order != "REVERSED")
      fail("implied_tie_order is not STANDARD or REVERSED");
    s.native.reverse_ties = order == "REVERSED";
  }
  if (j.contains("public_feeds")) {
    const Json &f = j.at("public_feeds");
    keys(f, {"profile"}, {"interval_ns", "delay_ns", "jitter_ns"}, "public_feeds");
    const std::string profile = text(f, "profile", "public_feeds");
    if (profile != "PRECISE" && profile != "CONFLATED")
      fail("public_feeds has an unknown profile");
    s.feeds.conflated = profile == "CONFLATED";
    s.feeds.interval = optional_time(f, "interval_ns", "public_feeds", s.feeds.interval);
    s.feeds.delay = optional_time(f, "delay_ns", "public_feeds", 0);
    s.feeds.jitter = optional_time(f, "jitter_ns", "public_feeds", 0);
    if (s.feeds.interval < 1'000'000)
      fail("public_feeds interval is below 1 ms");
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
      const auto loaded = engine_instruments(catalog, spec.endpoint.value(), s.native);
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

    if (type == "FAULT") {
      out.kind = ScenarioEvent::Kind::Fault;
      out.fault = fault(e, where, 5, {1, 2, 3}); // the endpoints and channels this build runs
      s.events.push_back(std::move(out));
      continue;
    }
    if (type == "CORRECT") {
      keys(e, {"time_ns", "type", "endpoint"}, {"price"}, where);
      const std::int64_t endpoint = integer(e, "endpoint", where);
      if ((endpoint < 1 || endpoint > 3) && endpoint != 5)
        fail(where + " names an endpoint this build does not run");
      out.kind = ScenarioEvent::Kind::Correct;
      out.endpoint = static_cast<std::uint32_t>(endpoint);
      if (e.contains("price")) {
        const auto price = atlas::parse_decimal(text(e, "price", where), 8);
        if (!price)
          fail(where + " has an invalid price");
        out.price = atlas::from_scaled(price.value(), 8).value();
      }
      s.events.push_back(std::move(out));
      continue;
    }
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
    else if (type == "RFQ")
      keys(e, {"time_ns", "type", "instrument"}, {}, where);
    else
      fail(where + " has unknown type " + type);

    const auto *spec = &find_instrument(text(e, "instrument", where), where);
    out.endpoint = spec->endpoint.value();
    out.instrument = local_id(spec->id);
    auto [engine, added] = engines.try_emplace(out.endpoint);
    if (added)
      engine->second = engine_instruments(catalog, out.endpoint, s.native);
    const auto loaded = std::find_if(engine->second.begin(), engine->second.end(),
                                     [&](const auto &i) { return i.id == out.instrument; });
    if (loaded == engine->second.end())
      fail(where + " names an instrument this build does not match");

    if (type == "RFQ") {
      out.kind = ScenarioEvent::Kind::Rfq;
      s.events.push_back(std::move(out));
      continue;
    }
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

namespace marketlab {
// Adapt the validated owned shared object without re-parsing aliases or choosing policies by
// letter.
Scenario load_shared_scenario(const std::filesystem::path &file,
                              const atlas::SharedContractBundle &bundle, bool live_transport) {
  namespace c = atlas::contracts;
  if (!bundle.configuration.v2)
    throw std::invalid_argument("SCENARIO_BINDING: v2 configuration required");
  const auto &run = bundle.configuration;
  const auto &catalog = *bundle.foundation->catalog;
  c::ScenarioSupport support;
  support.live_transport = live_transport;
  support.instruments = run.v2->instruments;
  for (const auto &stream : run.v2->channels)
    if (std::find(run.v2->publication_channels.begin(), run.v2->publication_channels.end(),
                  stream.channel_id) != run.v2->publication_channels.end())
      support.streams.push_back(stream);
  std::set<atlas::EndpointId> selected_endpoints;
  for (const auto &id : run.v2->instruments)
    selected_endpoints.insert(catalog.find(id)->endpoint);
  for (const auto &endpoint : run.segments)
    if (selected_endpoints.contains(endpoint.id))
      support.endpoints.push_back(endpoint.id);
  support.endpoints.push_back(run.broker.id);
  auto loaded = c::load_scenario_artifact(file, catalog, run, support);
  if (!loaded)
    throw std::invalid_argument(loaded.error().code + ":" + loaded.error().path + ":" +
                                loaded.error().detail);
  const auto &shared = *loaded.value();
  Scenario result;
  result.hash = shared.exact_bytes_hash;
  result.native.depth = shared.native_depth;
  result.generator.seed = random_stream(bundle, "background").seed;
  result.generator.stream = random_stream(bundle, "background").stream;
  result.native.reverse_ties = shared.reversed_ties;
  result.native.selected_instruments = run.v2->instruments;
  for (const auto &[instrument_id, policy] : shared.matching)
    result.native.matching_policies.emplace(local_id(instrument_id), policy);
  if (shared.background) {
    result.background = true;
    const auto &b = *shared.background;
    result.background_instruments = b.instruments;
    const auto &stream = random_stream(bundle, b.stream_name);
    result.generator.seed = stream.seed;
    result.generator.stream = stream.stream;
#define ATLAS_ADAPT_BACKGROUND(field)                                                              \
  result.generator.field = static_cast<decltype(result.generator.field)>(b.field)
    ATLAS_ADAPT_BACKGROUND(shock_down_bp);
    ATLAS_ADAPT_BACKGROUND(shock_up_bp);
    ATLAS_ADAPT_BACKGROUND(add_bp);
    ATLAS_ADAPT_BACKGROUND(cancel_bp);
    ATLAS_ADAPT_BACKGROUND(marketable_bp);
    ATLAS_ADAPT_BACKGROUND(min_lots);
    ATLAS_ADAPT_BACKGROUND(max_lots);
    ATLAS_ADAPT_BACKGROUND(min_ticks);
    ATLAS_ADAPT_BACKGROUND(max_ticks);
    ATLAS_ADAPT_BACKGROUND(initial_levels);
    ATLAS_ADAPT_BACKGROUND(orders_per_level);
    ATLAS_ADAPT_BACKGROUND(add_latency_ms);
#undef ATLAS_ADAPT_BACKGROUND
    result.generator.max_resting = run.v2->limits.resting_orders;
  }
  if (shared.public_feeds) {
    const auto &f = *shared.public_feeds;
    result.feeds = {f.conflated, static_cast<SimTime>(f.interval_ns),
                    static_cast<SimTime>(f.delay_ns), static_cast<SimTime>(f.jitter_ns)};
  }
  for (const auto &input : shared.events) {
    ScenarioEvent event;
    event.time = static_cast<SimTime>(input.time_ns);
    std::visit(
        [&](const auto &action) {
          using T = std::decay_t<decltype(action)>;
          if constexpr (std::is_same_v<T, c::ScenarioPlace>) {
            event.kind = ScenarioEvent::Kind::Place;
            event.ref = action.ref;
            const auto *spec = catalog.find(action.instrument);
            event.endpoint = spec->endpoint.value();
            event.instrument = local_id(spec->id);
            const auto price = atlas::to_scaled_exact(action.price, spec->pricing.scale);
            if (!price)
              throw std::invalid_argument("ALLOCATION_PRECISION: shared scenario price");
            event.order = {kScriptOwner,
                           action.side == atlas::Side::buy ? Side::Buy : Side::Sell,
                           price.value(),
                           action.quantity,
                           action.day ? Tif::Day : Tif::Ioc,
                           action.display,
                           action.lmm};
          } else if constexpr (std::is_same_v<T, c::ScenarioCancel>) {
            event.kind = ScenarioEvent::Kind::Cancel;
            event.ref = action.ref;
          } else if constexpr (std::is_same_v<T, c::ScenarioState>) {
            event.kind = ScenarioEvent::Kind::State;
            event.state = action.state;
            event.instrument = local_id(action.instrument);
            event.endpoint = catalog.find(action.instrument)->endpoint.value();
          } else if constexpr (std::is_same_v<T, c::ScenarioCorrect>) {
            event.kind = ScenarioEvent::Kind::Correct;
            event.endpoint = action.endpoint.value();
            event.price = action.price;
          } else {
            event.kind = ScenarioEvent::Kind::Fault;
            auto &fault = event.fault;
            if constexpr (std::is_same_v<T, c::FeedFault>) {
              fault.kind = Fault::Kind::Feed;
              fault.name = "FEED";
              fault.endpoint = action.channel.value();
              fault.path_a = action.path != c::FeedFault::Path::b;
              fault.path_b = action.path != c::FeedFault::Path::a;
              fault.loss_bp = action.loss_bp;
              fault.delay = static_cast<SimTime>(action.delay_ns);
              fault.jitter = static_cast<SimTime>(action.jitter_ns);
            } else if constexpr (std::is_same_v<T, c::StaleHoldingsFault>) {
              fault.kind = Fault::Kind::StaleHoldings;
              fault.name = "STALE_HOLDINGS";
              fault.stale = action.stale;
            } else if constexpr (std::is_same_v<T, c::StallFault>) {
              fault.kind = Fault::Kind::Stall;
              fault.name = "STALL";
              fault.duration = static_cast<SimTime>(action.duration_ns);
            } else if constexpr (std::is_same_v<T, c::EndpointFault>) {
              const std::map<c::EndpointFault::Kind, std::pair<Fault::Kind, const char *>> names = {
                  {c::EndpointFault::Kind::disconnect, {Fault::Kind::Disconnect, "DISCONNECT"}},
                  {c::EndpointFault::Kind::outage, {Fault::Kind::Outage, "OUTAGE"}},
                  {c::EndpointFault::Kind::report_delay,
                   {Fault::Kind::ReportDelay, "REPORT_DELAY"}},
                  {c::EndpointFault::Kind::report_duplicate,
                   {Fault::Kind::ReportDuplicate, "REPORT_DUPLICATE"}},
                  {c::EndpointFault::Kind::report_drop, {Fault::Kind::ReportDrop, "REPORT_DROP"}},
                  {c::EndpointFault::Kind::partial_write,
                   {Fault::Kind::PartialWrite, "PARTIAL_WRITE"}},
                  {c::EndpointFault::Kind::forwarding_hold,
                   {Fault::Kind::ForwardingHold, "FORWARDING_HOLD"}},
                  // atlas-scenario/2 (v3) faults, applied by Exchange::scripted.
                  {c::EndpointFault::Kind::fence_drop, {Fault::Kind::FenceDrop, "FENCE_DROP"}},
                  {c::EndpointFault::Kind::late_group, {Fault::Kind::LateGroup, "LATE_GROUP"}}};
              const auto selected = names.at(action.kind);
              fault.kind = selected.first;
              fault.name = selected.second;
              fault.endpoint = action.endpoint.value();
              if (action.kind == c::EndpointFault::Kind::outage)
                fault.duration = static_cast<SimTime>(action.value);
              else if (action.kind == c::EndpointFault::Kind::report_duplicate ||
                       action.kind == c::EndpointFault::Kind::report_drop ||
                       action.kind == c::EndpointFault::Kind::fence_drop)
                fault.count = static_cast<std::uint32_t>(action.value);
              else if (action.kind == c::EndpointFault::Kind::late_group) {
                // LATE_GROUP has no field: its value is unused (always 0).
              } else
                fault.delay = static_cast<SimTime>(action.value);
            }
          }
        },
        input.action);
    result.events.push_back(std::move(event));
  }
  return result;
}
} // namespace marketlab
