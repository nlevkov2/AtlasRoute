// Convert owned LAB catalog/configuration into simulator-only books and publishers.
// V2 policy IDs are resolved exactly; unsupported selected instruments refuse
// admission. Channel lookup includes format, preventing native additions from
// redirecting LAB traffic. This adapter grants no engine decoder capability.
#include "marketlab/lab_segments.hpp"
#include <atlas/contracts/native.hpp>

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace marketlab {

// Pin the reviewed simulator universe independently of caller-controlled JSON.
// Native publication qualification is separate from native engine consumption;
// full release qualification also requires the external native Linux TSan gate.
atlas::CompiledRunCapabilities publisher_capabilities() {
  atlas::CompiledRunCapabilities result;
  result.simulator_publisher_tested = true;
  result.native_publisher_tested = true;
  result.live_scenario_faults_tested = true;
  for (std::uint32_t id = 1; id <= 33; ++id)
    result.instruments.push_back(atlas::InstrumentId::generated(1, id).value());
  for (std::uint32_t id = 48; id <= 63; ++id)
    result.instruments.push_back(atlas::InstrumentId::generated(1, id).value());
  for (const auto id :
       {75U, 79U, 83U, 84U, 85U, 86U, 87U, 88U, 89U, 90U, 91U, 92U, 93U, 94U, 95U, 96U, 97U, 98U})
    result.instruments.push_back(atlas::InstrumentId::generated(1, id).value());
  for (std::uint32_t id = 1; id <= 9; ++id)
    result.profiles.emplace_back(id);
  return result;
}

namespace {
// Require exact frozen financial values in the destination book price scale.
Price scaled(atlas::Rational value, unsigned scale, const char *what) {
  const auto p = atlas::to_scaled_exact(value, scale);
  if (!p)
    throw std::invalid_argument(std::string("catalog value not exact at the quote scale: ") + what);
  return p.value();
}

// A futures strategy's quote as integer leg weights over a divisor, in leg order. False for quote
// policies this engine cannot price: constants, frozen references and fractional weights.
bool strategy_quote(const atlas::Catalog &catalog, const atlas::InstrumentSpec &s,
                    std::vector<std::int32_t> &weights, std::int32_t &divisor) {
  const auto &quotes = catalog.definitions().quotes;
  const auto q = std::find_if(quotes.begin(), quotes.end(),
                              [&](const auto &p) { return p.id == s.quote_policy; });
  if (q == quotes.end())
    return false;
  const auto whole = [](const atlas::Rational &r) {
    return r.denominator() == 1 && r.numerator() >= -1'000 && r.numerator() <= 1'000;
  };
  const auto set = [&](const std::vector<atlas::InstrumentId> &sources, const auto &weight,
                       const atlas::Rational &by) {
    if (sources.size() != s.legs.size() || !whole(by) || by.numerator() <= 0)
      return false;
    divisor = static_cast<std::int32_t>(by.numerator());
    for (const auto &leg : s.legs) {
      const auto at = std::find(sources.begin(), sources.end(), leg.instrument);
      if (at == sources.end() || !whole(weight(at - sources.begin())))
        return false;
      weights.push_back(static_cast<std::int32_t>(weight(at - sources.begin()).numerator()));
    }
    return true;
  };
  const auto *a = std::get_if<atlas::AffineQuote>(&q->parameters);
  if (const auto *m = std::get_if<atlas::MixedTickQuote>(&q->parameters))
    a = &m->affine;
  if (const auto *r = std::get_if<atlas::SettlementRelativeQuote>(&q->parameters))
    a = &r->affine; // direct trading only: the anchors matter to the gateway's leg prices
  if (const auto *g = std::get_if<atlas::GroupedQuote>(&q->parameters)) {
    // Signed sum of group averages: one common divisor, each leg in exactly one group.
    weights.assign(s.legs.size(), 0);
    for (const auto &group : g->groups) {
      if (!whole(group.divisor) || group.divisor.numerator() <= 0 || std::abs(group.sign) != 1 ||
          (&group != &g->groups.front() && divisor != group.divisor.numerator()))
        return false;
      divisor = static_cast<std::int32_t>(group.divisor.numerator());
      for (const auto ordinal : group.leg_ordinals) {
        if (ordinal >= weights.size() || weights[ordinal] != 0)
          return false;
        weights[ordinal] = group.sign;
      }
    }
    return std::find(weights.begin(), weights.end(), 0) == weights.end();
  }
  if (a)
    return a->constant == atlas::Rational{} && a->frozen_references.empty() &&
           a->weights.size() == a->sources.size() &&
           set(
               a->sources, [&](auto k) { return a->weights[static_cast<std::size_t>(k)]; },
               a->divisor);
  if (const auto *v = std::get_if<atlas::AverageQuote>(&q->parameters))
    return set(v->sources, [](auto) { return atlas::Rational::make(1).value(); }, v->divisor);
  return false;
}

// Strategy families in comparator rank order (LAB ranking).
constexpr atlas::Family kFamilies[] = {atlas::Family::outright,
                                       atlas::Family::sp,
                                       atlas::Family::sd,
                                       atlas::Family::aq,
                                       atlas::Family::bf,
                                       atlas::Family::cf,
                                       atlas::Family::ratio,
                                       atlas::Family::ea,
                                       atlas::Family::sa,
                                       atlas::Family::fs,
                                       atlas::Family::mixed_sp,
                                       atlas::Family::mixed_bf,
                                       atlas::Family::mixed_calendars,
                                       atlas::Family::ai,
                                       atlas::Family::ab,
                                       atlas::Family::pk,
                                       atlas::Family::option_calendar,
                                       atlas::Family::vertical,
                                       atlas::Family::diagonal,
                                       atlas::Family::straddle,
                                       atlas::Family::strangle,
                                       atlas::Family::double_pair,
                                       atlas::Family::guts,
                                       atlas::Family::risk_reversal,
                                       atlas::Family::gd};

// An option, or a strategy with an option leg.
bool is_option(const atlas::Catalog &catalog, const atlas::InstrumentSpec &s) {
  return s.kind == atlas::InstrumentKind::option ||
         std::any_of(s.legs.begin(), s.legs.end(), [&](const auto &l) {
           const auto *leg = catalog.find(l.instrument);
           return leg && leg->kind == atlas::InstrumentKind::option;
         });
}

// The FX triangle parameters of a quote policy, if it is one.
const atlas::FxQuote *fx_quote(const atlas::QuotePolicy &q) {
  if (const auto *n = std::get_if<atlas::NonInvertedFxQuote>(&q.parameters))
    return &n->parameters;
  if (const auto *i = std::get_if<atlas::InvertedFxQuote>(&q.parameters))
    return &i->parameters;
  return nullptr;
}

// Prove this definition belongs to the simulator implementation subset.
bool supported(const atlas::Catalog &catalog, const atlas::InstrumentSpec &s,
               const NativeOptions &run) {
  const bool options = run.options;
  const bool option = is_option(catalog, s);
  const bool fx = run.fx && (s.kind == atlas::InstrumentKind::fx_spot ||
                             s.kind == atlas::InstrumentKind::fx_link);
  const bool outright =
      (s.kind == atlas::InstrumentKind::future || s.kind == atlas::InstrumentKind::option || fx) &&
      s.family == atlas::Family::outright;
  bool strategy =
      s.kind == atlas::InstrumentKind::strategy || s.kind == atlas::InstrumentKind::futures_uds;
  strategy = strategy && s.family != atlas::Family::outright && !s.legs.empty() &&
             std::find(std::begin(kFamilies), std::end(kFamilies), s.family) != std::end(kFamilies);
  const bool fund = s.kind == atlas::InstrumentKind::fund; // quoted at the broker
  if ((!outright && !strategy && !fund) || (option && !options) || s.pricing.bands.empty() ||
      (s.pricing.bands.size() != 1 && !option))
    return false;
  for (const auto &l : s.legs) {
    const auto *leg = catalog.find(l.instrument);
    if (!leg || !leg->legs.empty() || !supported(catalog, *leg, run) ||
        leg->endpoint != s.endpoint ||
        leg->multiplier != catalog.find(s.legs.front().instrument)->multiplier)
      return false;
  }
  return true;
}

// The options profile of an instrument, if it has one with a cabinet price.
const atlas::ExecutionProfile *cabinet_profile(const atlas::Catalog &catalog,
                                               const atlas::InstrumentSpec &s) {
  for (const auto &p : catalog.definitions().profiles)
    if (p.cabinet && std::find(s.profiles.begin(), s.profiles.end(), p.id) != s.profiles.end())
      return &p;
  return nullptr;
}

// The strategy's IN recipe, if a profile of the strategy lets the exchange match it.
const atlas::RecipeSpec *native_in(const atlas::Catalog &catalog, const atlas::InstrumentSpec &s,
                                   bool &out_allowed) {
  out_allowed = false;
  const auto &data = catalog.definitions();
  if (!s.lab_implied_eligibility)
    return nullptr;
  for (const auto &profile : data.profiles) {
    if (std::find(s.profiles.begin(), s.profiles.end(), profile.id) == s.profiles.end() ||
        profile.native_depth == 0)
      continue;
    for (const auto &r : data.recipes)
      if (r.target == s.id && r.direction == atlas::Composition::in && r.native_eligible &&
          std::find(profile.native_recipes.begin(), profile.native_recipes.end(), r.id) !=
              profile.native_recipes.end()) {
        bool same = r.target_quantum == 1 && r.side == atlas::Side::buy &&
                    r.sources.size() == s.legs.size();
        for (const auto &l : s.legs)
          same = same && std::any_of(r.sources.begin(), r.sources.end(), [&](const auto &x) {
                   return x.instrument == l.instrument &&
                          (x.side == atlas::Side::buy ? x.quantity : -x.quantity) ==
                              l.signed_contract_ratio;
                 });
        if (!same)
          throw std::invalid_argument("catalog IN recipe differs from its strategy definition");
        out_allowed =
            std::find(profile.allowed_constructions.begin(), profile.allowed_constructions.end(),
                      atlas::Composition::out) != profile.allowed_constructions.end();
        return &r;
      }
  }
  return nullptr;
}
// Resolve an exact bound artifact role or refuse an incomplete run identity.
atlas::ContentHash artifact_hash(const std::vector<atlas::ArtifactReference> &artifacts,
                                 std::string_view role) {
  for (const auto &a : artifacts)
    if (a.role == role)
      return a.hash;
  throw std::invalid_argument("bundle has no artifact " + std::string(role));
}

// Resolve the manifest market producer without borrowing another owner namespace.
std::uint64_t market_prefix(const atlas::RunManifest &run) {
  for (const auto &p : run.producers)
    if (p.owner == "market")
      return p.prefix;
  throw std::invalid_argument("run manifest has no market producer prefix");
}
} // namespace

// Decode the catalog instrument counter only from its approved producer prefix.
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

// Resolve a configured LAB alias exactly; callers cannot invent a missing instrument.
const atlas::InstrumentSpec &instrument(const atlas::Catalog &catalog, std::string_view alias) {
  for (const auto &i : catalog.definitions().instruments)
    if (std::find(i.aliases.begin(), i.aliases.end(), alias) != i.aliases.end())
      return i;
  throw std::invalid_argument("catalog has no instrument " + std::string(alias));
}

// Resolve the frozen catalog reference on the exact book price scale.
Price reference_price(const atlas::Catalog &catalog, const atlas::InstrumentSpec &spec) {
  for (const auto &a : catalog.definitions().anchors)
    if (a.id == spec.admission.reference)
      return scaled(a.value, spec.pricing.scale, "reference price");
  throw std::invalid_argument("catalog instrument has no reference price");
}

// Compile applicable typed matching stages without choosing policy by letter.
AllocationProfile allocation_profile(const atlas::MatchingPolicy &policy, bool option) {
  AllocationProfile p;
  p.direct_first = policy.direct_before_implied_at_equal_price;
  const auto whole = [](const atlas::Rational &value, std::int64_t scale) {
    const auto v = atlas::multiply(value, atlas::Rational::make(scale).value());
    if (!v || v.value().denominator() != 1 || v.value().numerator() < 0 ||
        v.value().numerator() > scale)
      throw std::invalid_argument("matching policy fraction is not representable");
    return static_cast<std::uint32_t>(v.value().numerator());
  };
  for (const auto &stage : policy.stages) {
    if (stage.options_only && !option)
      continue;
    if (stage.stage == "TOP") {
      p.top = true;
      p.top_min_lots = stage.minimum_displayed;
      p.top_cap_lots = stage.top_cap;
    } else if (stage.stage == "LMM") {
      for (const auto &e : stage.lmm_entitlements)
        p.lmm_bp.push_back(whole(e, 10'000));
    } else if (stage.stage == "SPLIT") {
      p.fifo_share_pct = whole(stage.fraction, 100);
    } else if (stage.stage == "PRO_RATA" || stage.stage == "THRESHOLD_PRO_RATA") {
      p.pro_rata = true;
      p.pro_rata_min_lots = stage.minimum_allocation;
      p.pro_rata_threshold_lots = stage.minimum_displayed;
    } else if (stage.stage == "LEVELING") {
      p.leveling = true;
    } else if (stage.stage != "FIFO") {
      throw std::invalid_argument("matching policy has an unknown stage " + stage.stage);
    }
  }
  return p;
}

// Compile the selected simulator-supported definition/policy set before opening books.
std::vector<EngineInstrument> engine_instruments(const atlas::Catalog &catalog,
                                                 std::uint32_t endpoint,
                                                 const NativeOptions &options) {
  const auto &policies = catalog.definitions().matching;
  std::vector<EngineInstrument> out;
  unsigned finest = 0;
  for (const auto &s : catalog.definitions().instruments)
    if (s.endpoint.value() == endpoint && supported(catalog, s, options))
      finest = std::max(finest, s.pricing.scale);
  for (const auto &s : catalog.definitions().instruments) {
    if (s.endpoint.value() != endpoint)
      continue;
    if (!options.selected_instruments.empty() &&
        std::find(options.selected_instruments.begin(), options.selected_instruments.end(), s.id) ==
            options.selected_instruments.end())
      continue;
    if (!supported(catalog, s, options)) {
      if (catalog.definitions().contract_version == 2 && !options.selected_instruments.empty())
        throw std::invalid_argument(
            "UNSUPPORTED_POLICY: selected instrument is not matched by this binary");
      continue;
    }
    const unsigned scale = s.pricing.scale;
    InstrumentRules rules{scaled(s.pricing.bands.front().step, scale, "tick"),
                          s.quantity.lot_quantum, s.quantity.maximum,
                          scaled(s.admission.sell_guard, scale, "sell guard"),
                          scaled(s.admission.buy_guard, scale, "buy guard")};
    if (s.pricing.bands.size() > 1)
      for (const auto &b : s.pricing.bands) {
        if (!b.lower || !b.upper || b.origin != atlas::Rational{})
          throw std::invalid_argument("catalog tick band needs both bounds and origin zero");
        rules.bands.push_back({scaled(*b.lower, scale, "band"), scaled(*b.upper, scale, "band"),
                               scaled(b.step, scale, "tick")});
      }
    const bool option = is_option(catalog, s);
    Qty residual_cancel = 0;
    for (const auto &q : catalog.definitions().quotes)
      if (const atlas::FxQuote *fx = fx_quote(q); fx && fx->spot == s.id)
        residual_cancel = fx->residual_cancel_threshold;
    std::vector<Leg> legs;
    for (const auto &l : s.legs)
      legs.push_back({local_id(l.instrument), static_cast<std::int32_t>(l.signed_contract_ratio)});
    const auto chosen = options.matching.find(local_id(s.id));
    const auto policy = std::find_if(policies.begin(), policies.end(), [&](const auto &p) {
      const auto exact = options.matching_policies.find(local_id(s.id));
      if (exact != options.matching_policies.end())
        return p.id == exact->second;
      return chosen == options.matching.end() ? p.id == s.matching_policy
                                              : p.algorithm == chosen->second;
    });
    if (policy == policies.end())
      throw std::invalid_argument("catalog has no such matching policy");
    EngineInstrument i{local_id(s.id), rules, std::move(legs), allocation_profile(*policy, option)};
    i.residual_cancel = residual_cancel;
    i.enforce_makers = catalog.definitions().contract_version == 2;
    i.lmm_ids = s.lmm_ids;
    if (const auto *p = cabinet_profile(catalog, s); p && s.legs.empty()) {
      // The cabinet price on the instrument's smallest tick is an ordinary price.
      Price smallest = rules.tick;
      for (const TickBand &b : rules.bands)
        smallest = std::min(smallest, b.step);
      const Price cabinet = scaled(p->cabinet_price, scale, "cabinet price");
      if (!p->cabinet_minimum_tick_exception || cabinet != smallest)
        i.cabinet = cabinet;
    }
    if (option)
      for (const auto &p : catalog.definitions().profiles)
        if (p.quote_protection &&
            std::find(s.profiles.begin(), s.profiles.end(), p.id) != s.profiles.end()) {
          i.protection_executions = p.protection_execution_limit;
          i.protection_position = p.protection_position_limit;
        }
    for (unsigned k = scale; k < finest; ++k)
      i.unit *= 10;
    if (!s.legs.empty()) {
      if (!strategy_quote(catalog, s, i.weights, i.divisor)) {
        if (catalog.definitions().contract_version == 2 && !options.selected_instruments.empty())
          throw std::invalid_argument("UNSUPPORTED_POLICY: selected affine quote is not compiled");
        continue;
      }
      bool out_allowed = false;
      const auto *in = native_in(catalog, s, out_allowed);
      i.implied_in = in != nullptr;
      i.gated = in && in->require_option_activation;
      // Averaged strips and EA (quote weights differ from its ratios) imply inward only.
      i.implied_out = i.implied_in && out_allowed && s.family != atlas::Family::sa &&
                      s.family != atlas::Family::fs && s.family != atlas::Family::ea &&
                      s.family != atlas::Family::gd;
      i.split = s.family == atlas::Family::mixed_bf;
      i.round_out_improvement =
          catalog.definitions().contract_version == 2 && s.family == atlas::Family::mixed_sp;
      i.rank = static_cast<std::uint32_t>(
          std::find(std::begin(kFamilies), std::end(kFamilies), s.family) - std::begin(kFamilies));
    }
    out.push_back(std::move(i));
  }
  return out;
}

// Read the exact bound configuration artifact identity used by LAB sessions.
atlas::ContentHash config_hash(const atlas::SharedContractBundle &bundle) {
  return artifact_hash(bundle.artifacts, "CONFIGURATION");
}
// Read the immutable nested financial catalog byte identity.
atlas::ContentHash catalog_hash(const atlas::SharedContractBundle &bundle) {
  return artifact_hash(bundle.foundation->artifacts, "CATALOG");
}

const atlas::PrngStream &random_stream(const atlas::SharedContractBundle &bundle,
                                       std::string_view name) {
  for (const auto &s : bundle.configuration.streams)
    if (s.name == name) {
      if (s.algorithm != "PCG32" || s.version != "1" || s.stream > 255)
        throw std::invalid_argument("unsupported random stream " + s.name);
      return s;
    }
  throw std::invalid_argument("run manifest has no random stream " + std::string(name));
}

// Construct authoritative futures cash/positions with conservative manifest risk limits.
std::shared_ptr<FuturesAccount> make_account(const atlas::SharedContractBundle &bundle,
                                             bool gross_cap) {
  auto limits = bundle.configuration.account_limits;
  if (!gross_cap)
    limits.gross_cap.coefficient = std::numeric_limits<std::int64_t>::max();
  const auto &start = bundle.configuration.authoritative;
  const auto id = atlas::CommandId::generated(market_prefix(bundle.configuration), 1ULL << 48);
  return std::make_shared<FuturesAccount>(id.value().bytes(), bundle.foundation->catalog, start,
                                          limits);
}

// Construct the independent broker wallet from authoritative manifest cash/shares.
std::shared_ptr<BrokerAccount> make_broker_account(const atlas::SharedContractBundle &bundle) {
  const auto id =
      atlas::CommandId::generated(market_prefix(bundle.configuration), (1ULL << 48) + 1);
  return std::make_shared<BrokerAccount>(id.value().bytes(), bundle.configuration.authoritative);
}

// Resolve producer/host/boot/config identities for causal trace ownership.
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
    if (c.segment.value() == segment && c.format == "LAB_EXTENSION")
      return c;
  throw std::invalid_argument("run manifest has no market-data channel for the segment");
}

// LAB reading of the triangle (the catalog lists no recipe for it): the three books of a pair are
// one rate. Spot and link quote the spot convention, the future its contract's; an inverted pair's
// future is 1 / spot and trades the other side. Each book converts from one other book, the
// future first, then spot, then link.
// shortcut: no calendar-derived alternatives, the v1 FX segment lists no FX calendar.
void add_fx_routes(const atlas::Catalog &catalog, SegmentEngine &engine) {
  for (const auto &triangle : catalog.definitions().instruments) {
    const auto &quotes = catalog.definitions().quotes;
    const auto q = std::find_if(quotes.begin(), quotes.end(),
                                [&](const auto &p) { return p.id == triangle.quote_policy; });
    const atlas::FxQuote *fx = q == quotes.end() ? nullptr : fx_quote(*q);
    if (!fx)
      continue;
    const std::uint32_t future = local_id(fx->future), spot = local_id(fx->spot),
                        link = local_id(fx->link);
    if (!engine.has(future) || !engine.has(spot) || !engine.has(link))
      continue;
    const bool inverted = std::holds_alternative<atlas::InvertedFxQuote>(q->parameters);
    const Qty size = scaled(fx->contract_size, 0, "FX contract size");
    const Price one = scaled(atlas::Rational::make(1).value(), fx->price_scale, "FX price unit");
    const std::uint32_t policy = triangle.implied_allocation.value();
    const auto route = [&](std::uint32_t target, std::uint32_t source, bool invert, bool units) {
      engine.add_fx_route(
          target, source,
          {invert, units ? size : 0, target == spot, inverted, source != future || !inverted, one},
          policy);
    };
    route(spot, future, inverted, true);
    route(spot, link, false, true);
    route(future, spot, inverted, true);
    route(future, link, inverted, false);
    route(link, future, inverted, false);
    route(link, spot, false, true);
  }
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
    for (std::size_t k = 0; k < recipes.size(); ++k) // FX conversions are all displayed
      if (recipes[k].fx && std::find(out.begin(), out.end(), k) == out.end()) {
        out.push_back(k);
        levels = std::max<std::size_t>(levels, target.kind == atlas::InstrumentKind::fx_spot
                                                   ? profile.spot_levels
                                                   : profile.futures_link_levels);
      }
    for (const auto &r : data.recipes) {
      if (r.target != target.id || !r.displayed_eligible ||
          std::find(profile.displayed_recipes.begin(), profile.displayed_recipes.end(), r.id) ==
              profile.displayed_recipes.end())
        continue;
      for (std::size_t k = 0; k < recipes.size(); ++k) {
        const Recipe &e = recipes[k];
        const auto uses = [&](const atlas::RecipeSource &c) {
          return std::any_of(e.sources.begin(), e.sources.end(), [&](const auto &x) {
            return ids[x.slot] == local_id(c.instrument) && x.quantity == c.quantity &&
                   (x.sign > 0) == (c.side == atlas::Side::buy);
          });
        };
        if (e.depth == 1 && e.quantum == r.target_quantum && e.sources.size() == r.sources.size() &&
            std::all_of(r.sources.begin(), r.sources.end(), uses) &&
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
               SegmentEngine &engine, const std::map<std::string, std::string> &definitions,
               FundMarket *fund, const OptionActivation *activation) {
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
                          {},
                          [&engine, id] { return engine.state(id); },
                          s.quantity.domain == atlas::QuantityDomain::spot_base_step
                              ? atlas::wire::QuantityDomainCode::spot_base_step_value
                              : atlas::wire::QuantityDomainCode::contract_value};
    if (activation && activation->covers(id))
      i.activation = [activation, id] {
        return static_cast<std::uint8_t>(activation->status(id).state);
      };
    if (auto [recipes, levels] = displayed_recipes(catalog, s, engine); !recipes.empty())
      i.implied_depth = [&engine, id, recipes = std::move(recipes), levels](Side aggressor) {
        return engine.implied_depth(id, aggressor, recipes, levels);
      };
    instruments.push_back(std::move(i));
  }
  if (fund && fund->spec.layout_channel == channel.id)
    instruments.push_back({fund->spec.id,
                           fund->spec.definition_version,
                           definitions.at(fund->spec.id.hex()),
                           false,
                           &fund->book,
                           {},
                           [fund] { return fund->state; },
                           atlas::wire::QuantityDomainCode::share_step_value});
  return std::make_unique<MarketDataPublisher>(
      ChannelConfig{bundle.configuration.run.bytes(), channel.id.value(), channel.epoch.value(),
                    catalog.definitions().epoch.value(), config_hash(bundle).bytes,
                    catalog_hash(bundle).bytes, market_prefix(bundle.configuration)},
      std::move(instruments));
}

// Compile manifest session and recovery limits into bounded gateway settings.
GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint) {
  const auto &run = bundle.configuration;
  const auto &t = run.transport;
  GatewayConfig c;
  c.run_id = run.run.bytes();
  c.endpoint = endpoint;
  if (run.v2)
    c.recovery_bytes = run.v2->admitted_recovery_bytes;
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
