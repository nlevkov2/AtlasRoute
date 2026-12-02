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

GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint) {
  const auto &run = bundle.configuration;
  const auto &t = run.transport;
  GatewayConfig c;
  c.run_id = run.run.bytes();
  c.endpoint = endpoint;
  c.config_hash = bundle.root.bytes;
  c.catalog_hash = bundle.foundation->root.bytes;
  const auto market = std::find_if(run.producers.begin(), run.producers.end(),
                                   [](const auto &p) { return p.owner == "market"; });
  if (market == run.producers.end())
    throw std::invalid_argument("run manifest has no market producer prefix");
  c.producer_prefix = market->prefix;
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
