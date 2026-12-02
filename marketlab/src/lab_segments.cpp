#include "marketlab/lab_segments.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {

namespace {
Price scaled(atlas::Rational value, unsigned scale, const char *what) {
  const auto p = atlas::to_scaled_exact(value, scale);
  if (!p)
    throw std::invalid_argument(std::string("catalog value not exact at the quote scale: ") + what);
  return p.value();
}

bool supported(const atlas::Catalog &catalog, const atlas::InstrumentSpec &s) {
  const bool outright =
      s.kind == atlas::InstrumentKind::future && s.family == atlas::Family::outright;
  const bool spread =
      s.family == atlas::Family::sp && std::all_of(s.legs.begin(), s.legs.end(), [](const auto &l) {
        return l.signed_contract_ratio == 1 || l.signed_contract_ratio == -1;
      });
  if ((!outright && !spread) || s.pricing.bands.size() != 1)
    return false;
  const auto &policies = catalog.definitions().matching;
  const auto m = std::find_if(policies.begin(), policies.end(),
                              [&](const auto &p) { return p.id == s.matching_policy; });
  return m != policies.end() && m->algorithm == atlas::MatchingAlgorithm::f;
}
atlas::ContentHash artifact_hash(const std::vector<atlas::ArtifactReference> &artifacts,
                                 std::string_view role) {
  for (const auto &a : artifacts)
    if (a.role == role)
      return a.hash;
  throw std::invalid_argument("bundle has no artifact " + std::string(role));
}

std::uint64_t market_prefix(const atlas::RunManifest &run) {
  for (const auto &p : run.producers)
    if (p.owner == "market")
      return p.prefix;
  throw std::invalid_argument("run manifest has no market producer prefix");
}
} // namespace

std::uint32_t local_id(const atlas::InstrumentId &id) {
  std::uint64_t prefix = 0, counter = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    prefix |= static_cast<std::uint64_t>(id.bytes()[i]) << (8 * i);
    counter |= static_cast<std::uint64_t>(id.bytes()[8 + i]) << (8 * i);
  }
  if (prefix != 1 || counter == 0 || counter > UINT32_MAX)
    throw std::invalid_argument("local_id: not a LAB catalog instrument ID");
  return static_cast<std::uint32_t>(counter);
}

const atlas::InstrumentSpec &instrument(const atlas::Catalog &catalog, std::string_view alias) {
  for (const auto &i : catalog.definitions().instruments)
    if (std::find(i.aliases.begin(), i.aliases.end(), alias) != i.aliases.end())
      return i;
  throw std::invalid_argument("catalog has no instrument " + std::string(alias));
}

Price reference_price(const atlas::Catalog &catalog, const atlas::InstrumentSpec &spec) {
  for (const auto &a : catalog.definitions().anchors)
    if (a.id == spec.admission.reference)
      return scaled(a.value, spec.pricing.scale, "reference price");
  throw std::invalid_argument("catalog instrument has no reference price");
}

std::vector<EngineInstrument> engine_instruments(const atlas::Catalog &catalog,
                                                 std::uint32_t endpoint) {
  std::vector<EngineInstrument> out;
  for (const auto &s : catalog.definitions().instruments) {
    if (s.endpoint.value() != endpoint || !supported(catalog, s))
      continue;
    const unsigned scale = s.pricing.scale;
    const InstrumentRules rules{scaled(s.pricing.bands.front().step, scale, "tick"),
                                s.quantity.lot_quantum, s.quantity.maximum,
                                scaled(s.admission.sell_guard, scale, "sell guard"),
                                scaled(s.admission.buy_guard, scale, "buy guard")};
    std::vector<Leg> legs;
    for (const auto &l : s.legs)
      legs.push_back({local_id(l.instrument), static_cast<std::int32_t>(l.signed_contract_ratio)});
    out.push_back({local_id(s.id), rules, std::move(legs), AllocationProfile::F()});
  }
  return out;
}

atlas::ContentHash config_hash(const atlas::SharedContractBundle &bundle) {
  return artifact_hash(bundle.artifacts, "CONFIGURATION");
}
atlas::ContentHash catalog_hash(const atlas::SharedContractBundle &bundle) {
  return artifact_hash(bundle.foundation->artifacts, "CATALOG");
}

std::shared_ptr<FuturesAccount> make_account(const atlas::SharedContractBundle &bundle) {
  const auto &start = bundle.configuration.authoritative;
  if (!start.positions.empty())
    throw std::invalid_argument("seeded starting positions are not supported");
  const auto id = atlas::CommandId::generated(market_prefix(bundle.configuration), 1ULL << 48);
  return std::make_shared<FuturesAccount>(id.value().bytes(), start.futures_cash.unit.value(),
                                          start.futures_cash.coefficient);
}

StageTrace::Identity trace_identity(const atlas::SharedContractBundle &bundle) {
  const auto &run = bundle.configuration;
  const auto host = std::find_if(run.hosts.begin(), run.hosts.end(),
                                 [](const auto &h) { return h.role == "MARKET"; });
  const auto producer = std::find_if(run.producers.begin(), run.producers.end(),
                                     [](const auto &p) { return p.owner == "market"; });
  if (host == run.hosts.end() || producer == run.producers.end())
    throw std::invalid_argument("run manifest has no market host or producer");
  return {run.run.bytes(),    host->host.bytes(),
          host->boot.bytes(), producer->producer.value(),
          producer->prefix,   config_hash(bundle).bytes};
}

const atlas::ChannelBinding &channel_binding(const atlas::SharedContractBundle &bundle,
                                             std::uint32_t segment) {
  for (const auto &c : bundle.configuration.channels)
    if (c.segment.value() == segment)
      return c;
  throw std::invalid_argument("run manifest has no market-data channel for the segment");
}

namespace {
// Engine recipes of `target` that its profiles allow to be displayed, and how many price levels.
std::pair<std::vector<std::size_t>, std::size_t>
displayed_recipes(const atlas::Catalog &catalog, const atlas::InstrumentSpec &target,
                  const SegmentEngine &engine) {
  std::vector<std::size_t> out;
  std::size_t levels = 0;
  const auto &data = catalog.definitions();
  const auto ids = engine.instruments();
  const auto &recipes = engine.recipes(local_id(target.id));
  for (const auto &profile : data.profiles) {
    if (std::find(target.profiles.begin(), target.profiles.end(), profile.id) ==
        target.profiles.end())
      continue;
    levels = std::max<std::size_t>(levels, profile.implied_levels);
    for (const auto &r : data.recipes) {
      if (r.target != target.id || !r.displayed_eligible || r.sources.size() != 2 ||
          std::find(profile.displayed_recipes.begin(), profile.displayed_recipes.end(), r.id) ==
              profile.displayed_recipes.end())
        continue;
      for (std::size_t k = 0; k < recipes.size(); ++k) {
        const auto uses = [&](const atlas::RecipeSource &s) {
          return std::any_of(recipes[k].sources.begin(), recipes[k].sources.end(),
                             [&](const auto &e) { return ids[e.slot] == local_id(s.instrument); });
        };
        if (uses(r.sources[0]) && uses(r.sources[1]) &&
            std::find(out.begin(), out.end(), k) == out.end())
          out.push_back(k);
      }
    }
  }
  return {out, levels};
}
} // namespace

std::unique_ptr<MarketDataPublisher>
make_publisher(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint,
               SegmentEngine &engine, const std::map<std::string, std::string> &definitions) {
  const auto &catalog = *bundle.foundation->catalog;
  const auto &channel = channel_binding(bundle, endpoint);
  std::vector<PublishedInstrument> instruments;
  for (const auto &s : catalog.definitions().instruments) {
    const std::uint32_t id = s.endpoint.value() == endpoint ? local_id(s.id) : 0;
    if (id == 0 || !engine.has(id))
      continue;
    PublishedInstrument i{s.id,
                          s.definition_version,
                          definitions.at(s.id.hex()),
                          !engine.recipes(id).empty(),
                          &engine.book(id),
                          {}};
    if (auto [recipes, levels] = displayed_recipes(catalog, s, engine); !recipes.empty())
      i.implied_depth = [&engine, id, recipes = std::move(recipes), levels](Side aggressor) {
        return engine.implied_depth(id, aggressor, recipes, levels);
      };
    instruments.push_back(std::move(i));
  }
  return std::make_unique<MarketDataPublisher>(
      ChannelConfig{bundle.configuration.run.bytes(), channel.id.value(), channel.epoch.value(),
                    catalog.definitions().epoch.value(), config_hash(bundle).bytes,
                    catalog_hash(bundle).bytes, market_prefix(bundle.configuration)},
      std::move(instruments));
}

GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint) {
  const auto &run = bundle.configuration;
  const auto &t = run.transport;
  GatewayConfig c;
  c.run_id = run.run.bytes();
  c.endpoint = endpoint;
  c.config_hash = config_hash(bundle).bytes;
  c.catalog_hash = catalog_hash(bundle).bytes;
  c.producer_prefix = market_prefix(run);
  c.limits.heartbeat_interval_ns = static_cast<std::uint64_t>(t.heartbeat.value());
  c.limits.missed_intervals = static_cast<std::uint16_t>(t.heartbeat_misses);
  c.limits.new_rate = t.new_credit_rate;
  c.limits.new_burst = t.new_credit_burst;
  c.limits.control_rate = t.control_credit_rate;
  c.limits.control_burst = t.control_credit_burst;
  c.limits.command_capacity = t.gateway_queue;
  c.limits.retained_reports = t.report_retention;
  c.limits.replay_max_records = static_cast<std::uint16_t>(t.replay_batch);
  return c;
}

} // namespace marketlab
