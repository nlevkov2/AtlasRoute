// Atomic static catalog validation. References are indexed only in local temporary
// state; a const snapshot is published after every definition, policy, profile and
// conservative financial envelope succeeds. No matching or dynamic reducer lives here.
// V2 behavior is gated by CatalogData.contract_version; legacy validation stays pinned.
#include <algorithm>
#include <atlas/core/catalog.hpp>
#include <chrono>
#include <functional>
#include <limits>
#include <regex>
#include <set>
namespace atlas {
namespace {
struct Invalid {
  ValidationError error;
};
// Fail with a stable machine code and JSON-pointer-style semantic path.
void require(bool condition, const std::string &code, const std::string &path,
             const std::string &detail) {
  if (!condition)
    throw Invalid{{code, path, detail}};
}
// Obtain an exact value or promote its numeric failure to a stable catalog error.
Rational exact(Result<Rational> value, const std::string &path) {
  if (!value)
    throw Invalid{{numeric_error_name(value.error()), path, "unsupported exact numeric envelope"}};
  return value.value();
}
// Validate actual Gregorian dates rather than accepting syntactically plausible dates.
bool date(const std::string &text) {
  static const std::regex pattern("[0-9]{4}-[0-9]{2}-[0-9]{2}");
  if (!std::regex_match(text, pattern))
    return false;
  const auto y = std::stoi(text.substr(0, 4));
  const auto m = static_cast<unsigned>(std::stoul(text.substr(5, 2)));
  const auto d = static_cast<unsigned>(std::stoul(text.substr(8, 2)));
  return std::chrono::year_month_day{std::chrono::year(y), std::chrono::month(m),
                                     std::chrono::day(d)}
      .ok();
}
// Startup UTC timestamps use the explicit whole-second Z form in this baseline.
bool utc(const std::string &text) {
  static const std::regex pattern("[0-9-]{10}T[0-9]{2}:[0-9]{2}:[0-9]{2}Z");
  if (text.size() != 20 || !date(text.substr(0, 10)) || !std::regex_match(text, pattern))
    return false;
  return std::stoi(text.substr(11, 2)) < 24 && std::stoi(text.substr(14, 2)) < 60 &&
         std::stoi(text.substr(17, 2)) < 60;
}
// Require unique, nonzero u32 registry keys independently in each registry.
template <class T, class Get>
auto index(const std::vector<T> &items, Get get, const std::string &path) {
  using Key = decltype(get(items.front()));
  std::map<Key, const T *> result;
  for (std::size_t i = 0; i < items.size(); ++i) {
    const auto key = get(items[i]);
    const auto at = path + "/" + std::to_string(i) + "/id";
    require(key.value() != 0, "INVALID_ID", at, "registry zero is reserved");
    require(result.emplace(key, &items[i]).second, "DUPLICATE_ID", at, "registry identity reused");
  }
  return result;
}
// Check a reference without inserting an accidental default registry element.
template <class Map, class Key>
const auto &resolve(const Map &map, const Key &key, const std::string &path) {
  const auto it = map.find(key);
  require(it != map.end(), "UNKNOWN_REFERENCE", path, "unresolved immutable reference");
  return *it->second;
}
// Validate capability provenance without turning declared runtime features into readiness.
void support(const LocalSupport &s, const std::string &path) {
  require(!s.feature.empty() && !s.version.empty(), "CAPABILITY_METADATA", path,
          "feature and schema version required");
  require(s.state != SupportState::tested || !s.test_references.empty(), "CAPABILITY_METADATA",
          path, "TESTED requires test evidence");
}
// Validate affine dimensions, positive divisor and complete frozen/reference/side maps.
template <class Instruments, class Anchors>
void affine(const AffineQuote &a, const Instruments &instruments, const Anchors &anchors,
            const std::string &path) {
  const auto n = a.sources.size();
  require(n > 0 && n <= 26 && a.weights.size() == n && a.ask_source_sides.size() == n &&
              a.bid_source_sides.size() == n,
          "POLICY_PARAMETERS", path, "affine source/weight/side lengths must agree");
  require(a.divisor > Rational{}, "POLICY_DIVISOR", path + "/divisor", "divisor must be positive");
  for (std::size_t i = 0; i < n; ++i) {
    resolve(instruments, a.sources[i], path + "/sources/" + std::to_string(i));
    require(a.weights[i] != Rational{}, "POLICY_PARAMETERS", path + "/weights",
            "zero quote weight");
  }
  for (auto id : a.frozen_references)
    resolve(anchors, id, path + "/frozen_references");
  // Check a conservative magnitude and input-resolution envelope without executing
  // a quote rule. Signed terms may cancel economically but cannot hide an unsupported
  // intermediate; such conservative representation refusals are explicit OVERFLOWs.
  const auto absolute = [&](Rational value) {
    return value < Rational{} ? exact(subtract(Rational{}, value), path) : value;
  };
  auto bound = absolute(a.constant);
  for (std::size_t i = 0; i < n; ++i) {
    const auto &source = resolve(instruments, a.sources[i], path + "/sources");
    const auto lower =
        source.pricing.lower
            ? *source.pricing.lower
            : exact(from_scaled(std::numeric_limits<std::int64_t>::min(), source.pricing.scale),
                    path);
    const auto upper =
        source.pricing.upper
            ? *source.pricing.upper
            : exact(from_scaled(std::numeric_limits<std::int64_t>::max(), source.pricing.scale),
                    path);
    const auto magnitude = std::max(absolute(lower), absolute(upper));
    bound = exact(add(bound, exact(multiply(absolute(a.weights[i]), magnitude), path)), path);
    const auto resolution = exact(
        from_scaled(1, std::max(source.pricing.scale, source.pricing.allocation_scale)), path);
    (void)exact(divide(exact(multiply(a.weights[i], resolution), path), a.divisor), path);
  }
  (void)exact(divide(bound, a.divisor), path);
}
} // namespace
// O(N) lookup is bounded by 128 cold immutable instruments and requires no process-local slot ABI.
const InstrumentSpec *Catalog::find(InstrumentId id) const noexcept {
  for (const auto &instrument : data_.instruments)
    if (instrument.id == id)
      return &instrument;
  return nullptr;
}
// Validate the complete owned graph before exposing any read-only catalog pointer.
Result<std::shared_ptr<const Catalog>, ValidationError> Catalog::create(CatalogData data) {
  try {
    require(data.epoch.value() != 0, "INVALID_EPOCH", "/catalog_epoch",
            "catalog epoch must be nonzero");
    require(!data.instruments.empty() && data.instruments.size() <= 128, "BOUND_EXCEEDED",
            "/instruments", "compiled instrument envelope is 128");
    require(data.recipes.size() <= 256, "BOUND_EXCEEDED", "/recipes",
            "compiled recipe envelope is 256");
    const auto currencies =
        index(data.currencies, [](const auto &v) { return v.id; }, "/currencies");
    const auto factors = index(data.factors, [](const auto &v) { return v.id; }, "/factors");
    const auto bases = index(data.bases, [](const auto &v) { return v.id; }, "/bases");
    const auto anchors = index(data.anchors, [](const auto &v) { return v.id; }, "/anchors");
    const auto quotes = index(data.quotes, [](const auto &v) { return v.id; }, "/quotes");
    const auto allocations =
        index(data.allocations, [](const auto &v) { return v.id; }, "/allocations");
    const auto matching = index(data.matching, [](const auto &v) { return v.id; }, "/matching");
    const auto fees = index(data.fees, [](const auto &v) { return v.id; }, "/fees");
    const auto calendars = index(data.calendars, [](const auto &v) { return v.id; }, "/calendars");
    const auto evidence = index(data.evidence, [](const auto &v) { return v.id; }, "/evidence");
    const auto profiles = index(data.profiles, [](const auto &v) { return v.id; }, "/profiles");
    const auto recipes = index(data.recipes, [](const auto &v) { return v.id; }, "/recipes");
    std::map<InstrumentId, const InstrumentSpec *> instruments;
    std::set<std::string> aliases, codes;
    std::set<std::pair<InstrumentNamespace, std::string>> source_keys;
    for (std::size_t i = 0; i < data.instruments.size(); ++i) {
      const auto &v = data.instruments[i];
      const auto path = "/instruments/" + std::to_string(i);
      require(source_keys.emplace(v.name_space, v.source_identifier).second, "DUPLICATE_SOURCE",
              path + "/source_identifier", "namespaced external source key reused");
      require(v.id.valid(), "INVALID_ID", path + "/id", "zero identity");
      require(instruments.emplace(v.id, &v).second, "DUPLICATE_ID", path + "/id",
              "instrument identity reused");
      require(!v.aliases.empty(), "INVALID_ALIAS", path + "/aliases",
              "at least one unique alias required");
      for (const auto &alias : v.aliases)
        require(!alias.empty() && aliases.insert(alias).second, "DUPLICATE_ALIAS",
                path + "/aliases", "alias reused or empty");
    }
    for (const auto &v : data.currencies)
      require(v.code.size() == 3 && codes.insert(v.code).second && v.posting_scale <= 8, "CURRENCY",
              "/currencies", "unique ISO-style code and posting precision required");
    for (const auto &v : data.factors) {
      resolve(instruments, v.dated_instrument, "/factors/dated_instrument");
      require(!v.unit.empty() && date(v.date), "EXPOSURE_BASIS", "/factors",
              "dated whole factor unit required");
    }
    for (const auto &v : data.bases) {
      const auto path = "/bases/" + std::to_string(v.id.value());
      const auto n = v.factors.size();
      require(n > 0 && n <= 26 && v.direction.size() == n && v.progress_functional.size() == n,
              "EXPOSURE_BASIS", path, "basis dimensions differ");
      Rational dot;
      std::set<FactorId> unique;
      for (std::size_t i = 0; i < n; ++i) {
        resolve(factors, v.factors[i], path + "/factors");
        require(unique.insert(v.factors[i]).second, "EXPOSURE_BASIS", path, "duplicate factor");
        dot =
            exact(add(dot, exact(multiply(v.direction[i], v.progress_functional[i]), path)), path);
      }
      require(dot == Rational::make(1).value(), "PROGRESS_MAPPING", path,
              "g(d) must equal exactly one");
    }
    for (const auto &v : data.anchors) {
      resolve(instruments, v.instrument, "/anchors/instrument");
      require(utc(v.as_of), "ANCHOR", "/anchors/as_of", "dated anchor required");
    }
    for (const auto &v : data.fees) {
      resolve(currencies, v.currency, "/fees/currency");
      require(v.minimum >= Rational{} && v.per_unit >= Rational{} &&
                  v.minimum_notional >= Rational{} && v.posting_scale <= 8,
              "FEE_POLICY", "/fees", "nonnegative explicit fee and notional required");
      require(bool(to_scaled_exact(v.minimum, 8)) && bool(to_scaled_exact(v.per_unit, 8)) &&
                  bool(to_scaled_exact(v.minimum_notional, 8)),
              "OVERFLOW", "/fees", "unrepresentable fee money");
    }
    for (const auto &v : data.quotes) {
      const auto path = "/quotes/" + std::to_string(v.id.value());
      std::visit(
          [&](const auto &q) {
            using T = std::decay_t<decltype(q)>;
            if constexpr (std::is_same_v<T, AffineQuote>)
              affine(q, instruments, anchors, path);
            else if constexpr (std::is_same_v<T, AverageQuote>) {
              require(!q.sources.empty() && q.sources.size() <= 26 &&
                          q.divisor ==
                              Rational::make(static_cast<std::int64_t>(q.sources.size())).value(),
                      "POLICY_PARAMETERS", path, "average divisor must equal source count");
              for (auto id : q.sources)
                resolve(instruments, id, path + "/sources");
            } else if constexpr (std::is_same_v<T, GroupedQuote>) {
              require(!q.groups.empty(), "POLICY_PARAMETERS", path, "groups required");
              for (const auto &g : q.groups)
                require(!g.leg_ordinals.empty() && g.divisor > Rational{} &&
                            (g.sign == 1 || g.sign == -1),
                        "POLICY_PARAMETERS", path,
                        "positive group divisor and signed group required");
            } else if constexpr (std::is_same_v<T, SettlementRelativeQuote>) {
              affine(q.affine, instruments, anchors, path);
              require(!q.anchors.empty(), "POLICY_PARAMETERS", path, "settlement anchors required");
              for (auto id : q.anchors)
                resolve(anchors, id, path + "/anchors");
            } else if constexpr (std::is_same_v<T, MixedTickQuote>) {
              affine(q.affine, instruments, anchors, path);
              require(q.private_scale <= 12 &&
                          (q.pattern == "SP_IMPROVEMENT" || q.pattern == "BF_SPLIT_MIDDLE" ||
                           q.pattern == "BF_TWO_CALENDARS"),
                      "POLICY_PARAMETERS", path, "unknown mixed-tick pattern/precision");
            } else if constexpr (std::is_same_v<T, NonInvertedFxQuote> ||
                                 std::is_same_v<T, InvertedFxQuote>) {
              const auto &p = q.parameters;
              resolve(instruments, p.future, path + "/future");
              resolve(instruments, p.link, path + "/link");
              resolve(instruments, p.spot, path + "/spot");
              resolve(currencies, p.base, path + "/base");
              resolve(currencies, p.quote, path + "/quote");
              resolve(currencies, p.contract_currency, path + "/contract_currency");
              resolve(currencies, p.report_currency, path + "/report_currency");
              resolve(currencies, p.settlement_currency, path + "/settlement_currency");
              const auto &future = resolve(instruments, p.future, path + "/future");
              const auto &link = resolve(instruments, p.link, path + "/link");
              const auto &spot = resolve(instruments, p.spot, path + "/spot");
              require(future.kind == InstrumentKind::future &&
                          link.kind == InstrumentKind::fx_link &&
                          spot.kind == InstrumentKind::fx_spot && future.segment == spot.segment &&
                          link.segment == spot.segment && spot.base_currency == p.base &&
                          spot.quote_currency == p.quote &&
                          future.base_currency == p.contract_currency &&
                          p.report_currency == p.base && p.settlement_currency == future.currency,
                      "FX_POLICY", path,
                      "contract/report/settlement currency and pair definitions must agree");
              require(p.minimum_spot_quantity > 0 && p.residual_cancel_threshold > 0 &&
                          p.price_scale == 8 && p.spot_report_rounding == Rounding::ceil &&
                          p.futures_report_rounding == Rounding::floor &&
                          spot.quantity.step == p.report_step &&
                          spot.quantity.minimum == p.minimum_spot_quantity &&
                          future.pricing.scale == p.price_scale &&
                          spot.pricing.scale == p.price_scale,
                      "FX_POLICY", path, "master FX report/price/unit thresholds required");
              require(p.base != p.quote && p.contract_size > Rational{} &&
                          p.report_step > Rational{},
                      "FX_POLICY", path, "invalid FX units/steps");
            }
          },
          v.parameters);
    }
    for (const auto &v : data.allocations) {
      require(v.private_scale <= 12 && (!v.nonposting_view || !v.posting), "ALLOCATION_POLICY",
              "/allocations", "private precision or posting/view conflict");
      require(v.anchor_fallback == "REJECT" || v.anchor_fallback == "FROZEN_SETTLEMENT" ||
                  v.anchor_fallback == "LAST_TRADE_MIDPOINT_FROZEN_REFERENCE",
              "ALLOCATION_POLICY", "/allocations/anchor_fallback", "closed fallback required");
      for (auto id : v.anchors)
        resolve(anchors, id, "/allocations/anchors");
      if (v.tag == AllocationTag::fs_settlement || v.tag == AllocationTag::settlement_relative)
        require(!v.anchors.empty(), "ALLOCATION_POLICY", "/allocations/anchors",
                "settlement policy requires anchor");
    }
    for (const auto &v : data.allocations) {
      if (v.reporting_view) {
        const auto &view = resolve(allocations, *v.reporting_view, "/allocations/reporting_view");
        require(!view.posting && view.nonposting_view && !view.reporting_view, "ALLOCATION_POLICY",
                "/allocations/reporting_view",
                "reporting views cannot duplicate postings or form chains");
      }
      if (v.tag == AllocationTag::source_economics)
        require(v.implied && v.posting, "ALLOCATION_POLICY", "/allocations",
                "source-economic posting must be an implied economic policy");
    }
    for (const auto &v : data.matching) {
      require(!v.stages.empty() && !v.tie_order.empty(), "MATCHING_POLICY", "/matching",
              "stages and tie ordering required");
      for (const auto &s : v.stages)
        require(s.fraction >= Rational{} && s.fraction <= Rational::make(1).value() &&
                    s.minimum_allocation >= 0 && s.top_cap >= 0 && !s.implied_top && !s.implied_lmm,
                "MATCHING_POLICY", "/matching/stages",
                "invalid allocation stage or implied entitlement");
    }
    for (const auto &v : data.matching) {
      std::vector<std::string> expected;
      switch (v.algorithm) {
      case MatchingAlgorithm::f:
        expected = {"FIFO"};
        break;
      case MatchingAlgorithm::a:
        expected = {"TOP", "PRO_RATA", "FIFO"};
        break;
      case MatchingAlgorithm::c:
        expected = {"PRO_RATA", "FIFO"};
        break;
      case MatchingAlgorithm::o:
        expected = {"TOP", "THRESHOLD_PRO_RATA", "FIFO"};
        break;
      case MatchingAlgorithm::t:
        expected = {"LMM", "FIFO"};
        break;
      case MatchingAlgorithm::s:
        expected = {"TOP", "LMM", "FIFO"};
        break;
      case MatchingAlgorithm::q:
        expected = {"TOP", "LMM", "THRESHOLD_PRO_RATA", "FIFO"};
        break;
      case MatchingAlgorithm::k:
        expected = {"TOP", "LMM", "SPLIT", "PRO_RATA", "LEVELING", "FIFO"};
        break;
      }
      require(v.stages.size() == expected.size(), "MATCHING_POLICY", "/matching/stages",
              "master stage composition required");
      for (std::size_t i = 0; i < v.stages.size(); ++i) {
        const auto &stage = v.stages[i];
        require(stage.stage == expected[i] && stage.minimum_displayed >= 0, "MATCHING_POLICY",
                "/matching/stages", "invalid stage order/display threshold");
        if (stage.stage == "TOP")
          require(stage.minimum_displayed == 3 && stage.top_cap == 40 &&
                      stage.fraction == Rational::make(1).value(),
                  "MATCHING_POLICY", "/matching/stages",
                  "LAB TOP baseline is three displayed lots, cap forty, full stage entitlement");
        if (stage.stage == "PRO_RATA" || stage.stage == "THRESHOLD_PRO_RATA")
          require(stage.minimum_allocation == 2 && stage.rounding == Rounding::floor,
                  "MATCHING_POLICY", "/matching/stages",
                  "two-lot pro-rata minimum with downward integer allocation");
        if (data.contract_version == 2) {
          const bool pro = stage.stage == "PRO_RATA" || stage.stage == "THRESHOLD_PRO_RATA";
          require(stage.minimum_displayed == (stage.stage == "TOP"                  ? 3
                                              : stage.stage == "THRESHOLD_PRO_RATA" ? 10
                                                                                    : 0) &&
                      stage.top_cap == (stage.stage == "TOP" ? 40 : 0) &&
                      stage.minimum_allocation == (pro ? 2 : 1) &&
                      stage.customer_only == (stage.stage == "TOP" || stage.stage == "LMM") &&
                      stage.refresh_loses_priority &&
                      (stage.stage == "LMM" || stage.lmm_entitlements.empty()) &&
                      (stage.stage == "SPLIT" || stage.fraction == Rational::make(1).value()),
                  "MATCHING_POLICY", "/matching/stages", "v2 stage-specific fields disagree");
        }
        if (stage.stage == "SPLIT")
          require(stage.fraction == Rational::make(2, 5).value() &&
                      stage.rounding == Rounding::ceil,
                  "MATCHING_POLICY", "/matching/stages",
                  "LAB K FIFO share is forty percent rounded upward");
        if (stage.stage == "LMM")
          require((stage.options_only ||
                   (data.contract_version == 2 && (v.id.value() == 9 || v.id.value() == 10))) &&
                      stage.minimum_allocation == 1 && stage.rounding == Rounding::floor &&
                      stage.lmm_entitlements ==
                          std::vector<Rational>{Rational::make(5, 100).value(),
                                                Rational::make(6, 100).value()},
                  "MATCHING_POLICY", "/matching/stages",
                  "LAB option LMM entitlement and minimum required");
      }
      if (data.contract_version == 2)
        require(v.tie_order == (v.algorithm == MatchingAlgorithm::f
                                    ? std::vector<std::string>{"PRICE", "CUSTOMER_BEFORE_IMPLIED",
                                                               "TIME", "INSERTION_ORDINAL"}
                                    : std::vector<std::string>{"PRICE", "STAGE_PRIORITY", "TIME",
                                                               "INSERTION_ORDINAL"}),
                "MATCHING_POLICY", "/matching/tie_order",
                "effective stage priority must be truthful");
      const std::vector<std::string> comparator = {"SOURCE_GENERATION_CLASS",
                                                   "STRATEGY_RANK",
                                                   "INTERCOMMODITY_PRODUCT_RANK",
                                                   "EXPIRY_SEQUENCE",
                                                   "DESCENDING_LEG_COUNT",
                                                   "FURTHER_SPREAD_EXPIRY",
                                                   "SECURITY_ID"};
      require(v.implied_source_order == comparator && v.source_order_version == "1" &&
                  v.overlap_policy == "LAB_MATERIALIZE_NONOVERLAPPING_SLICES_V1" &&
                  (v.algorithm != MatchingAlgorithm::f || v.direct_before_implied_at_equal_price),
              "MATCHING_POLICY", "/matching/implied_source_order",
              "master source ordering and explicit LAB overlap partition required");
    }
    for (const auto &v : data.calendars)
      require(date(v.date) && utc(v.open_utc) && utc(v.close_utc) && v.open_utc < v.close_utc,
              "CALENDAR", "/calendars", "valid dated session interval required");
    for (const auto &v : data.evidence)
      require(utc(v.retrieval_utc) && (v.effective_from == "UNKNOWN" || date(v.effective_from)) &&
                  (v.effective_until == "UNKNOWN" || date(v.effective_until)) && !v.claim.empty() &&
                  !v.source_url.empty() && !v.retrieval_utc.empty() && !v.limitations.empty() &&
                  !v.provenance.empty(),
              "EVIDENCE_METADATA", "/evidence", "claim/provenance/limitations required");
    for (const auto &v : data.profiles) {
      const auto path = "/profiles/" + std::to_string(v.id.value());
      require(v.native_depth <= 2 && v.display_depth <= v.native_depth && v.client_depth <= 2 &&
                  v.implied_levels <= 10 && v.spot_levels <= 10 && v.futures_link_levels <= 10 &&
                  v.max_legs <= 26,
              "PROFILE_BOUND", path, "generation/display/leg envelope");
      require(v.rfq_wait.value() >= 0 && v.activation_window.value() >= 0 && !v.tie_order.empty(),
              "PROFILE_PARAMETERS", path, "timeouts/tie ordering required");
      for (auto id : v.native_recipes)
        resolve(recipes, id, path + "/native_recipes");
      for (auto id : v.displayed_recipes) {
        resolve(recipes, id, path + "/displayed_recipes");
        require(std::find(v.native_recipes.begin(), v.native_recipes.end(), id) !=
                    v.native_recipes.end(),
                "PROFILE_PARAMETERS", path, "display recipe must be native eligible");
      }
      for (auto id : v.matching_policies)
        resolve(matching, id, path + "/matching_policies");
      require(!v.implied_may_aggress_implied && v.cabinet_price >= Rational{} &&
                  v.cabinet_threshold >= v.cabinet_price &&
                  (!v.cabinet || v.cabinet_price > Rational{}) &&
                  (!v.quote_protection ||
                   (v.protection_execution_limit > 0 && v.protection_position_limit > 0)),
              "PROFILE_PARAMETERS", path,
              "explicit cabinet/protection and non-aggression contract required");
      if (v.name == "OPTIONS")
        require(v.rfq_requires_open_group, "PROFILE_ELIGIBILITY", path,
                "RFQ requires independently OPEN group conditions");
      support(v.matcher, path + "/matcher");
      support(v.decoder, path + "/decoder");
      if (v.name == "FUTURES_BASE")
        require(v.native_depth == 1 && v.display_depth == 1 && v.implied_levels == 2,
                "PROFILE_PARAMETERS", path, "literal base profile");
      if (v.name == "FUTURES_DEEP")
        require(v.native_depth == 2 && v.display_depth == 1 && v.client_depth == 2 &&
                    v.implied_levels == 2,
                "PROFILE_PARAMETERS", path, "literal deep profile");
      if (v.name == "FUTURES_DISABLED" || v.name == "AB_DIRECT")
        require(v.native_depth == 0 && v.display_depth == 0 && v.native_recipes.empty() &&
                    v.displayed_recipes.empty(),
                "PROFILE_ELIGIBILITY", path, "direct only");
      if (v.name == "OPTIONS")
        require(v.native_depth == 1 && v.display_depth == 1 && v.implied_levels == 1 &&
                    v.source_eligibility == SourceEligibility::direct_customer &&
                    !v.allow_recursive && !v.allow_futures_substitution &&
                    v.rfq_wait.value() == 250000000 && v.activation_window.value() == 5000000000 &&
                    !v.repeated_rfq_extends && v.non_open_ends_activation,
                "PROFILE_ELIGIBILITY", path, "options activation/direct-source contract");
      if (v.name == "FX_TRIANGLE")
        require(v.native_depth == 1 && v.display_depth == 1 && v.spot_levels == 3 &&
                    v.futures_link_levels == 2 && !v.allow_recursive &&
                    v.source_eligibility == SourceEligibility::direct_customer,
                "PROFILE_ELIGIBILITY", path, "FX direct pairs and separate displayed levels");
      if (v.name == "AI_RESTRICTED")
        require(v.same_tick_only && v.max_legs <= 4 && !v.allow_recursive &&
                    !v.allowed_constructions.empty(),
                "PROFILE_ELIGIBILITY", path, "restricted AI gates");
    }
    std::map<InstrumentId, int> colors;
    std::map<InstrumentId, std::vector<DefinitionLeg>> flattened;
    // A DFS detects definition cycles; exact ratio products and repeated-leg sums are checked.
    std::function<const std::vector<DefinitionLeg> &(InstrumentId)> flatten =
        [&](InstrumentId id) -> const std::vector<DefinitionLeg> & {
      const auto &v = resolve(instruments, id, "/instruments/legs");
      require(colors[id] != 1, "DEFINITION_CYCLE", "/instruments/legs", "cyclic static definition");
      if (colors[id] == 2)
        return flattened.at(id);
      colors[id] = 1;
      std::map<InstrumentId, std::int64_t> sums;
      require(v.legs.size() <= 26, "BOUND_EXCEEDED", "/instruments/legs",
              "26 declared legs maximum");
      if (v.legs.empty())
        sums.emplace(id, 1);
      for (const auto &leg : v.legs) {
        require(leg.signed_contract_ratio != 0, "LEG_RATIO", "/instruments/legs", "zero ratio");
        const auto &child = resolve(instruments, leg.instrument, "/instruments/legs/instrument_id");
        require(child.segment == v.segment, "CROSS_SEGMENT", "/instruments/legs",
                "native strategy crosses owner segments");
        require(child.quantity.domain == QuantityDomain::contract, "QUANTITY_DOMAIN",
                "/instruments/legs", "definition legs must be native contracts");
        for (const auto &leaf : flatten(leg.instrument)) {
          auto product = checked_mul(leg.signed_contract_ratio, leaf.signed_contract_ratio);
          require(bool(product), "OVERFLOW", "/instruments/legs", "flattened ratio overflow");
          auto sum = checked_add(sums[leaf.instrument], product.value());
          require(bool(sum), "OVERFLOW", "/instruments/legs", "flattened sum overflow");
          sums[leaf.instrument] = sum.value();
        }
      }
      auto &out = flattened[id];
      for (const auto &[key, ratio] : sums)
        if (ratio != 0)
          out.push_back({key, ratio});
      require(out.size() <= 26, "BOUND_EXCEEDED", "/instruments/flattened_exposure",
              "26 flattened economic legs maximum");
      colors[id] = 2;
      return out;
    };
    __int128 aggregate_margin = 0;
    for (std::size_t i = 0; i < data.instruments.size(); ++i) {
      auto &v = data.instruments[i];
      const auto path = "/instruments/" + std::to_string(i);
      require(v.definition_version != 0 && v.catalog_epoch == data.epoch, "INVALID_EPOCH", path,
              "definition version/catalog mismatch");
      require(!v.source_identifier.empty() && !v.product.empty() && !v.group.empty(),
              "IDENTITY_METADATA", path, "full source/product identity required");
      const auto segment = v.segment.value();
      require(segment >= 1 && segment <= 5 && v.endpoint.value() == segment, "SEGMENT_MAPPING",
              path + "/segment", "one owning endpoint per configured segment");
      require((v.kind == InstrumentKind::fund) == (segment == 5), "SEGMENT_MAPPING", path,
              "fund belongs to broker; trading contracts do not");
      require((v.group == "ENERGY" && segment == 1) || (v.group == "EQUITY" && segment == 2) ||
                  (v.group == "RATES" && segment == 3) || (v.group == "FX" && segment == 4) ||
                  (v.group == "BROKER" && segment == 5),
              "SEGMENT_MAPPING", path + "/group", "inconsistent product group owner");
      require(date(v.lifecycle.maturity) && date(v.lifecycle.settlement_date) &&
                  utc(v.lifecycle.expiry_utc) && utc(v.lifecycle.cutoff_utc) &&
                  v.lifecycle.cutoff_utc <= v.lifecycle.expiry_utc,
              "LIFECYCLE", path + "/lifecycle",
              "valid dated maturity, settlement, cutoff and expiry required");
      if (v.kind == InstrumentKind::option) {
        require(v.option.has_value(), "OPTION_DEFINITION", path + "/option",
                "option underlying, strike and type required");
        const auto &underlying =
            resolve(instruments, v.option->underlying, path + "/option/underlying");
        require(underlying.kind == InstrumentKind::future && underlying.segment == v.segment &&
                    v.option->strike >= Rational{},
                "OPTION_DEFINITION", path + "/option", "invalid option underlying/strike");
      } else
        require(!v.option, "OPTION_DEFINITION", path + "/option",
                "option fields are conditional on native option kind");
      resolve(currencies, v.currency, path + "/currency");
      resolve(calendars, v.lifecycle.calendar, path + "/calendar");
      resolve(bases, v.exposure_basis, path + "/exposure_basis");
      const auto &fee = resolve(fees, v.admission.fee_policy, path + "/fee_policy");
      require(fee.currency == v.currency && v.admission.margin.unit == v.currency, "UNIT_MISMATCH",
              path + "/admission", "fee/margin currency mismatch");
      require(v.quantity.step > Rational{} && v.quantity.minimum > 0 &&
                  v.quantity.maximum >= v.quantity.minimum && v.quantity.lot_quantum > 0 &&
                  v.quantity.minimum % v.quantity.lot_quantum == 0 &&
                  v.quantity.maximum % v.quantity.lot_quantum == 0,
              "QUANTITY_DOMAIN", path + "/quantity",
              "positive step/quantum and aligned min/max required");
      require((v.kind == InstrumentKind::fund) == (v.quantity.domain == QuantityDomain::share_step),
              "QUANTITY_DOMAIN", path + "/quantity", "fund uses share steps only");
      require((v.kind == InstrumentKind::fx_spot) ==
                  (v.quantity.domain == QuantityDomain::spot_base_step),
              "QUANTITY_DOMAIN", path + "/quantity", "spot uses base-currency report steps");
      if (v.quantity.domain == QuantityDomain::contract)
        require(v.quantity.step == Rational::make(1).value(), "QUANTITY_DOMAIN",
                path + "/quantity/step", "native contracts are indivisible lots");
      if (v.group == "FX") {
        require(v.base_currency.has_value() && v.quote_currency.has_value() &&
                    v.base_currency != v.quote_currency,
                "FX_POLICY", path, "base/quote currencies required");
        resolve(currencies, *v.base_currency, path + "/base_currency");
        resolve(currencies, *v.quote_currency, path + "/quote_currency");
      } else
        require(!v.base_currency && !v.quote_currency, "UNIT_MISMATCH", path,
                "base/quote currencies only apply to FX");
      require(v.multiplier > Rational{} && v.pricing.allocation_scale <= 12 &&
                  !v.value_policy.empty(),
              "ECONOMICS", path, "positive multiplier and explicit value policy required");
      const auto ticks =
          validate_ticks(v.pricing.bands, v.pricing.lower, v.pricing.upper, v.pricing.scale);
      require(bool(ticks), "TICK_DOMAIN", path + "/pricing/bands",
              "invalid or unrepresentable tick schedule");
      require(v.pricing.displayed_rounding == "ASK_CEIL_BID_FLOOR" &&
                  v.pricing.guard_rounding == "BUY_FLOOR_SELL_CEIL",
              "ROUNDING_POLICY", path + "/pricing",
              "explicit side-directed rounding contract required");
      const auto &quote = resolve(quotes, v.quote_policy, path + "/quote_policy");
      const auto &direct = resolve(allocations, v.direct_allocation, path + "/direct_allocation");
      const auto &implied =
          resolve(allocations, v.implied_allocation, path + "/implied_allocation");
      require(!direct.implied && implied.implied && direct.posting && implied.posting,
              "ALLOCATION_POLICY", path, "direct/implied posting policy mismatch");
      require(direct.private_scale == v.pricing.allocation_scale &&
                  implied.private_scale == v.pricing.allocation_scale,
              "ALLOCATION_POLICY", path, "private precision mismatch");
      if (v.family == Family::sa)
        require(std::holds_alternative<AverageQuote>(quote.parameters) &&
                    direct.tag == AllocationTag::sa_direct,
                "POLICY_PARAMETERS", path, "SA needs average quote and SA direct posting");
      if (v.family == Family::fs)
        require(std::holds_alternative<AverageQuote>(quote.parameters) &&
                    direct.tag == AllocationTag::fs_settlement,
                "POLICY_PARAMETERS", path, "FS needs settlement allocation distinct from SA");
      if (v.family == Family::sa || v.family == Family::fs || v.family == Family::ai ||
          v.family == Family::gd)
        require(implied.tag == AllocationTag::source_economics, "ALLOCATION_POLICY", path,
                "implied posting must preserve actual source economics");
      if (v.family == Family::gd)
        require(std::holds_alternative<GroupedQuote>(quote.parameters), "POLICY_PARAMETERS", path,
                "GD requires grouped averages");
      if (const auto *grouped = std::get_if<GroupedQuote>(&quote.parameters))
        for (const auto &g : grouped->groups)
          for (auto ordinal : g.leg_ordinals)
            require(ordinal < v.legs.size(), "POLICY_PARAMETERS", path,
                    "quote group ordinal out of range");
      // Option SA constituents are consecutive maturities of one strike/type; GD retains
      // those groups and may use a different strike in a later group.
      auto option_strip = [&](const std::vector<std::uint32_t> &ordinals) {
        const InstrumentSpec *first = nullptr;
        int previous_month = 0;
        for (auto ordinal : ordinals) {
          require(ordinal < v.legs.size(), "POLICY_PARAMETERS", path + "/groups",
                  "group ordinal out of range");
          const auto &child = resolve(instruments, v.legs[ordinal].instrument, path + "/groups");
          require(child.kind == InstrumentKind::option && child.option &&
                      date(child.lifecycle.maturity),
                  "OPTION_DEFINITION", path + "/groups",
                  "option SA requires native option legs and dated maturities");
          const int month = std::stoi(child.lifecycle.maturity.substr(0, 4)) * 12 +
                            std::stoi(child.lifecycle.maturity.substr(5, 2));
          if (first)
            require(child.group == first->group && child.product == first->product &&
                        child.option->strike == first->option->strike &&
                        child.option->type == first->option->type && month == previous_month + 1,
                    "OPTION_DEFINITION", path + "/groups",
                    "SA group strike/type/product/consecutive-expiry mismatch");
          else
            first = &child;
          previous_month = month;
        }
      };
      if (v.family == Family::sa && !v.legs.empty() &&
          resolve(instruments, v.legs.front().instrument, path).kind == InstrumentKind::option) {
        std::vector<std::uint32_t> ordinals;
        for (std::size_t i = 0; i < v.legs.size(); ++i)
          ordinals.push_back(static_cast<std::uint32_t>(i));
        option_strip(ordinals);
      }
      if (v.family == Family::gd) {
        const auto &quoted_groups = std::get<GroupedQuote>(quote.parameters).groups;
        require(quoted_groups.size() == v.groups.size(), "POLICY_PARAMETERS", path + "/groups",
                "quote and reporting group dimensions disagree");
        for (std::size_t group_index = 0; group_index < v.groups.size(); ++group_index)
          require(quoted_groups[group_index].leg_ordinals == v.groups[group_index].leg_ordinals &&
                      quoted_groups[group_index].sign == v.groups[group_index].sign &&
                      quoted_groups[group_index].divisor == v.groups[group_index].divisor,
                  "POLICY_PARAMETERS", path + "/groups",
                  "quote and reporting groups must preserve the same declared structure");
        require(!v.groups.empty() && v.groups.front().sign == 1, "POLICY_PARAMETERS",
                path + "/groups", "GD first SA must be bought");
        std::set<std::uint32_t> used;
        for (const auto &g : v.groups) {
          option_strip(g.leg_ordinals);
          require(
              g.divisor == Rational::make(static_cast<std::int64_t>(g.leg_ordinals.size())).value(),
              "POLICY_PARAMETERS", path + "/groups", "SA group divisor equals its own leg count");
          for (auto ordinal : g.leg_ordinals)
            require(used.insert(ordinal).second && v.legs[ordinal].signed_contract_ratio == g.sign,
                    "POLICY_PARAMETERS", path + "/groups",
                    "group ratio/order duplicates or sign mismatch");
        }
        require(used.size() == v.legs.size(), "POLICY_PARAMETERS", path + "/groups",
                "all GD economic legs must belong to a reporting group");
      }
      for (const auto &g : v.groups) {
        require(g.divisor > Rational{} && (g.sign == 1 || g.sign == -1) && !g.leg_ordinals.empty(),
                "POLICY_PARAMETERS", path + "/groups", "invalid reporting group");
        for (auto ordinal : g.leg_ordinals)
          require(ordinal < v.legs.size(), "POLICY_PARAMETERS", path + "/groups",
                  "report group ordinal out of range");
      }
      resolve(matching, v.matching_policy, path + "/matching_policy");
      for (auto id : v.evidence)
        resolve(evidence, id, path + "/evidence");
      for (auto id : v.legal_recipes) {
        const auto &recipe = resolve(recipes, id, path + "/legal_recipes");
        require(recipe.target == v.id, "RECIPE_TARGET", path,
                "legal recipe targets another definition");
      }
      require(!v.profiles.empty() && !v.order_types.empty() && !v.time_in_force.empty() &&
                  v.layout_channel.value() != 0,
              "CAPABILITY_METADATA", path, "profile/order/channel metadata required");
      for (auto id : v.profiles) {
        const auto &profile = resolve(profiles, id, path + "/profiles");
        if (v.kind == InstrumentKind::futures_uds || v.family == Family::ab)
          require(!v.lab_implied_eligibility && !v.implication_permission &&
                      profile.native_depth == 0,
                  "PROFILE_ELIGIBILITY", path, "futures UDS/AB are direct only");
        if (data.contract_version == 2 && v.family == Family::pk)
          require(!v.lab_implied_eligibility && !v.implication_permission &&
                      v.legal_recipes.empty(),
                  "PROFILE_ELIGIBILITY", path, "PK is direct only");
        if (v.family == Family::ai && v.lab_implied_eligibility) {
          require(v.legs.size() <= 4 && profile.same_tick_only && !profile.allow_recursive,
                  "PROFILE_ELIGIBILITY", path, "restricted AI leg/recursion gate");
        }
        if (v.kind == InstrumentKind::option || v.kind == InstrumentKind::option_uds ||
            v.family == Family::gd || v.family == Family::vertical || v.family == Family::straddle)
          require(!profile.allow_recursive && !profile.allow_futures_substitution,
                  "PROFILE_ELIGIBILITY", path, "options cannot gain recursive or futures sources");
      }
      support(v.serialization, path + "/serialization");
      support(v.matcher, path + "/matcher");
      support(v.decoder, path + "/decoder");
      require(v.format == "LAB_EXTENSION" || v.format == "DOCUMENTED_SUBSET", "CAPABILITY_METADATA",
              path + "/format", "explicit namespace for native layout versus LAB extension");
      require(v.admission.margin.coefficient >= 0 && v.admission.gross_cap > 0 &&
                  v.admission.gross_cap <= v.quantity.maximum && !v.admission.stress_rows.empty(),
              "FINANCIAL_ADMISSION", path + "/admission",
              "conservative margin/gross/stress required");
      for (const auto &row : v.admission.stress_rows) {
        resolve(factors, row.factor, path + "/stress/factor");
        require(row.limit > Rational{}, "FINANCIAL_ADMISSION", path + "/stress/limit",
                "positive stress bound required");
      }
      require(bool(order_entry_tick(v.admission.buy_guard, v.pricing.bands)) &&
                  bool(order_entry_tick(v.admission.sell_guard, v.pricing.bands)) &&
                  v.admission.sell_guard <= v.admission.buy_guard,
              "PRICE_GUARD", path + "/admission", "guards must be legal ordered ticks");
      const auto &reference = resolve(anchors, v.admission.reference, path + "/reference");
      const auto &settlement = resolve(anchors, v.admission.settlement, path + "/settlement");
      require(reference.instrument == v.id && settlement.instrument == v.id, "ANCHOR", path,
              "anchor belongs to another instrument");
      require((!v.pricing.lower ||
               (reference.value >= *v.pricing.lower && settlement.value >= *v.pricing.lower)) &&
                  (!v.pricing.upper ||
                   (reference.value < *v.pricing.upper && settlement.value < *v.pricing.upper)),
              "ANCHOR", path, "anchor outside supported price domain");
      v.flattened_exposure = flatten(v.id);
      if (!v.legs.empty()) {
        __int128 conservative = 0;
        for (const auto &leg : v.legs) {
          const auto &leaf = resolve(instruments, leg.instrument, path);
          require(leaf.currency == v.currency, "UNIT_MISMATCH", path,
                  "cross-currency strategy needs unsupported policy");
          const __int128 ratio = leg.signed_contract_ratio;
          __int128 next{};
          require(!__builtin_add_overflow(
                      conservative,
                      (ratio < 0 ? -ratio : ratio) * leaf.admission.margin.coefficient, &next),
                  "OVERFLOW", path + "/margin", "unsupported wide conservative sum");
          conservative = next;
        }
        require(conservative <= v.admission.margin.coefficient, "FINANCIAL_ADMISSION",
                path + "/margin", "strategy charge below conservative constituent sum");
      }
      const __int128 maximum_margin = __int128(v.admission.margin.coefficient) * v.quantity.maximum;
      require(maximum_margin <= std::numeric_limits<std::int64_t>::max(), "OVERFLOW",
              path + "/quantity/maximum", "maximum configured margin exceeds Money");
      aggregate_margin += maximum_margin;
      require(aggregate_margin <= std::numeric_limits<std::int64_t>::max(), "OVERFLOW",
              path + "/quantity/maximum", "worst-case configured aggregate margin exceeds Money");
      // Price coefficients must fit their catalog scale even when the rational tick is legal.
      require(bool(to_scaled_exact(v.admission.buy_guard, v.pricing.scale)) &&
                  bool(to_scaled_exact(v.admission.sell_guard, v.pricing.scale)),
              "OVERFLOW", path + "/admission", "guard exceeds scaled Price storage");
    }
    // This conservative admission calculation bounds gross constituent cash magnitudes.
    // It does not value a strategy's displayed quote or derive a matching/allocation rule.
    // Declared multiplicities remain positive here: opposing exposures cannot offset gross cash.
    std::map<InstrumentId, Rational> cash_bounds;
    std::function<Rational(InstrumentId)> cash_bound = [&](InstrumentId id) {
      if (cash_bounds.contains(id))
        return cash_bounds.at(id);
      const auto &v = resolve(instruments, id, "/instruments/admission");
      const auto path = "/instruments/admission";
      Rational bound;
      if (v.legs.empty()) {
        // Strategy source fills can use prices beyond the client's order guard.
        // Bound the full supported quote domain, falling back to scaled Price storage
        // for an open end. Unsupported magnitudes fail instead of understating cash.
        const auto lower = v.pricing.lower.value_or(
            exact(from_scaled(std::numeric_limits<std::int64_t>::min(), v.pricing.scale), path));
        const auto upper = v.pricing.upper.value_or(
            exact(from_scaled(std::numeric_limits<std::int64_t>::max(), v.pricing.scale), path));
        const auto absolute_lower =
            lower < Rational{} ? exact(subtract(Rational{}, lower), path) : lower;
        const auto absolute_upper =
            upper < Rational{} ? exact(subtract(Rational{}, upper), path) : upper;
        auto price = std::max(absolute_lower, absolute_upper);
        const auto &q = resolve(quotes, v.quote_policy, path);
        if (std::holds_alternative<NonInvertedFxQuote>(q.parameters) ||
            std::holds_alternative<InvertedFxQuote>(q.parameters)) {
          require(lower > Rational{}, "FX_POLICY", path,
                  "FX conversion requires a positive supported price domain");
          if (std::holds_alternative<InvertedFxQuote>(q.parameters))
            price = std::max(price, exact(divide(Rational::make(1).value(), lower), path));
        }
        bound = exact(multiply(exact(multiply(price, v.multiplier), path), v.quantity.step), path);
      } else {
        for (const auto &leg : v.legs) {
          auto ratio = Rational::make(leg.signed_contract_ratio).value();
          if (ratio < Rational{})
            ratio = exact(subtract(Rational{}, ratio), path);
          bound = exact(add(bound, exact(multiply(ratio, cash_bound(leg.instrument)), path)), path);
        }
      }
      cash_bounds.emplace(id, bound);
      return bound;
    };
    __int128 gross_cash = 0;
    for (const auto &v : data.instruments) {
      const auto maximum =
          exact(multiply(cash_bound(v.id), Rational::make(v.quantity.maximum).value()),
                "/instruments/quantity/maximum");
      const auto money = to_scaled_exact(maximum, 8);
      require(bool(money), "OVERFLOW", "/instruments/quantity/maximum",
              "worst-case gross constituent cash exceeds supported Money envelope");
      gross_cash += money.value();
      require(gross_cash <= std::numeric_limits<std::int64_t>::max(), "OVERFLOW",
              "/instruments/quantity/maximum",
              "aggregate gross constituent cash exceeds supported Money envelope");
      const auto &fee = resolve(fees, v.admission.fee_policy, "/instruments/fee_policy");
      const auto maximum_fee =
          exact(multiply(exact(multiply(fee.per_unit, v.quantity.step), "/fees"),
                         Rational::make(v.quantity.maximum).value()),
                "/fees");
      require(bool(to_scaled_exact(maximum_fee, 8)), "OVERFLOW", "/fees",
              "maximum fee accumulation exceeds Money");
    }
    // AI compares every actual outright tick schedule, including origins and boundaries.
    for (const auto &v : data.instruments)
      if (v.family == Family::ai && v.lab_implied_eligibility && !v.legs.empty()) {
        const auto &first =
            resolve(instruments, v.legs.front().instrument, "/instruments/legs").pricing;
        for (const auto &leg : v.legs) {
          const auto &p = resolve(instruments, leg.instrument, "/instruments/legs").pricing;
          require(p.scale == first.scale && p.bands.size() == first.bands.size(),
                  "PROFILE_ELIGIBILITY", "/instruments/legs", "AI mixed ticks disallowed");
          for (std::size_t i = 0; i < p.bands.size(); ++i)
            require(p.bands[i].lower == first.bands[i].lower &&
                        p.bands[i].upper == first.bands[i].upper &&
                        p.bands[i].origin == first.bands[i].origin &&
                        p.bands[i].step == first.bands[i].step,
                    "PROFILE_ELIGIBILITY", "/instruments/legs", "AI mixed ticks disallowed");
        }
      }
    if (data.contract_version == 2) {
      for (const auto &v : data.instruments) {
        std::set<std::uint16_t> makers;
        for (auto maker : v.lmm_ids)
          require(maker > 0 && maker <= 1000 && makers.insert(maker).second, "MATCHING_POLICY",
                  "/instruments/lmm_ids", "unknown or duplicate entitled maker");
        require(makers.size() <= 16, "BOUND_EXCEEDED", "/instruments/lmm_ids", "maker capacity");
        const auto &policy = resolve(matching, v.matching_policy, "/instruments/matching_policy");
        if (policy.id.value() == 9 || policy.id.value() == 10)
          require(v.kind == InstrumentKind::strategy &&
                      v.lmm_ids == std::vector<std::uint16_t>{1, 2},
                  "MATCHING_POLICY", "/instruments/matching_policy",
                  "futures LMM requires explicit makers");
        const auto &qp = resolve(quotes, v.quote_policy, "/instruments/quote_policy").parameters;
        if (const auto *relative = std::get_if<SettlementRelativeQuote>(&qp)) {
          require(relative->anchors.size() == relative->affine.sources.size(), "ANCHOR",
                  "/quotes/anchors", "one source settlement required");
          for (std::size_t n = 0; n < relative->anchors.size(); ++n)
            require(resolve(anchors, relative->anchors[n], "/quotes/anchors").instrument ==
                        relative->affine.sources[n],
                    "ANCHOR", "/quotes/anchors", "settlement belongs to wrong source");
        }
        if (v.family == Family::ab || v.family == Family::ai) {
          Rational sum;
          for (const auto &leg : v.legs)
            sum = exact(add(sum, resolve(anchors,
                                         resolve(instruments, leg.instrument, "/instruments/legs")
                                             .admission.reference,
                                         "/anchors")
                                     .value),
                        "/anchors");
          require(
              exact(divide(sum, Rational::make(static_cast<std::int64_t>(v.legs.size())).value()),
                    "/anchors") == resolve(anchors, v.admission.reference, "/anchors").value,
              "ANCHOR", "/anchors", "average reference mismatch");
        }
      }
    }
    for (const auto &v : data.recipes) {
      const auto path = "/recipes/" + std::to_string(v.id.value());
      const auto &target = resolve(instruments, v.target, path + "/target");
      require(v.version != 0 && v.target_quantum > 0 &&
                  v.target_quantum % target.quantity.lot_quantum == 0 && v.local_depth > 0 &&
                  v.local_depth <= 2 && !v.sources.empty() && v.sources.size() <= 32 &&
                  !v.state_gates.empty(),
              "RECIPE_PARAMETERS", path, "version/quantum/depth/source/state bounds");
      resolve(quotes, v.quote_policy, path + "/quote_policy");
      resolve(allocations, v.allocation_policy, path + "/allocation_policy");
      require(!v.displayed_eligible || v.native_eligible, "RECIPE_PARAMETERS", path,
              "displayed recipe must be natively eligible");
      if (data.contract_version == 2 && v.id.value() >= 27) {
        std::set<InstrumentId> resources;
        std::map<InstrumentId, __int128> delivered;
        for (const auto &source : v.sources) {
          require(source.instrument != v.target && resources.insert(source.instrument).second,
                  "RECIPE_PARAMETERS", path + "/sources", "reused/self source");
          const auto &source_spec = resolve(instruments, source.instrument, path);
          require(source_spec.currency == target.currency &&
                      source_spec.multiplier == target.multiplier,
                  "UNIT_MISMATCH", path, "recipe source economics differ");
          for (const auto &leaf : source_spec.flattened_exposure)
            delivered[leaf.instrument] += __int128(source.quantity) * leaf.signed_contract_ratio *
                                          (source.side == Side::buy ? 1 : -1);
        }
        for (const auto &leaf : target.flattened_exposure)
          delivered[leaf.instrument] -= __int128(v.target_quantum) * leaf.signed_contract_ratio *
                                        (v.side == Side::buy ? 1 : -1);
        for (const auto &[key, amount] : delivered) {
          (void)key;
          require(amount == 0, "RECIPE_EXPOSURE", path, "source and target exposure differ");
        }
        const auto *quote =
            std::get_if<AffineQuote>(&resolve(quotes, v.quote_policy, path).parameters);
        require(quote && quote->sources.size() == v.sources.size() &&
                    quote->constant == Rational{} && quote->frozen_references.empty() &&
                    quote->divisor == Rational::make(v.target_quantum).value(),
                "RECIPE_QUOTE", path, "source-book affine identity required");
        for (std::size_t k = 0; k < v.sources.size(); ++k) {
          const auto &source = v.sources[k];
          const auto direction = (source.side == v.side ? 1 : -1);
          require(quote->sources[k] == source.instrument &&
                      quote->weights[k] == Rational::make(direction * source.quantity).value(),
                  "RECIPE_QUOTE", path, "source quote coefficient differs from consumption");
        }
        const auto &allocation = resolve(allocations, v.allocation_policy, path);
        require(allocation.leg_price_rule == (v.direction == Composition::bf_from_calendars
                                                  ? LegPriceRule::joint_calendar_source_economics
                                                  : LegPriceRule::preserve_source_economics),
                "ALLOCATION_POLICY", path,
                "recipe allocation does not preserve construction economics");
        if (v.direction == Composition::bf_from_calendars)
          require(v.publication_policy == PublicationPolicy::strategies_only &&
                      v.sources.size() == 2 && v.local_depth == 1,
                  "RECIPE_PARAMETERS", path,
                  "two direct calendars require spread-only publication");
      }
      for (const auto &source : v.sources) {
        const auto &s = resolve(instruments, source.instrument, path + "/sources");
        require(s.segment == target.segment, "CROSS_SEGMENT", path + "/sources",
                "native recipe crosses segments");
        require(source.quantity > 0 && source.quantity <= s.quantity.maximum &&
                    source.quantity % s.quantity.lot_quantum == 0 &&
                    source.definition_version == s.definition_version,
                "RECIPE_PARAMETERS", path + "/sources", "source quantity/version mismatch");
      }
    }
    for (const auto &v : data.substitutions) {
      const auto &basis = resolve(bases, v.basis, "/substitutions/basis");
      require(v.exact_exposures.size() == v.instruments.size() &&
                  v.progress.size() == v.instruments.size(),
              "SUBSTITUTION", "/substitutions", "exact substitute dimensions");
      for (std::size_t i = 0; i < v.instruments.size(); ++i) {
        resolve(instruments, v.instruments[i], "/substitutions/instruments");
        require(v.progress[i] >= Rational{} && v.exact_exposures[i].size() == basis.factors.size(),
                "SUBSTITUTION", "/substitutions", "nonnegative exact progress required");
        for (std::size_t f = 0; f < basis.factors.size(); ++f)
          require(v.exact_exposures[i][f] ==
                      exact(multiply(v.progress[i], basis.direction[f]), "/substitutions"),
                  "SUBSTITUTION", "/substitutions", "substitute must deliver e*d");
      }
      if (v.proxy) {
        const auto &proxy = resolve(instruments, *v.proxy, "/substitutions/proxy");
        require(proxy.kind == InstrumentKind::fund && v.share_step == proxy.quantity.step &&
                    basis.factors.size() <= 2 && v.nominal.size() == basis.factors.size() &&
                    v.nominal_progress > Rational{} && !v.scenarios.empty() &&
                    v.cumulative_tolerance.size() == basis.factors.size() &&
                    v.transient_tolerance.size() == basis.factors.size(),
                "SUBSTITUTION", "/substitutions", "proxy factor/scenario/tolerance contract");
        for (std::size_t f = 0; f < basis.factors.size(); ++f)
          require(v.nominal[f] == exact(multiply(v.nominal_progress, basis.direction[f]),
                                        "/substitutions") &&
                      v.cumulative_tolerance[f] >= Rational{} &&
                      v.transient_tolerance[f] >= v.cumulative_tolerance[f],
                  "SUBSTITUTION", "/substitutions", "nominal direction or tolerance mismatch");
        for (const auto &scenario : v.scenarios)
          require(scenario.size() == basis.factors.size(), "SUBSTITUTION",
                  "/substitutions/scenarios", "scenario dimensions differ");
      }
    }
    for (const auto &v : data.holdings) {
      const auto &fund = resolve(instruments, v.instrument, "/holdings/instrument");
      require(fund.kind == InstrumentKind::fund && utc(v.as_of) && v.shares_outstanding > 0 &&
                  v.nav.unit == fund.currency && v.nav.coefficient > 0 &&
                  v.reference_price > Rational{},
              "HOLDINGS", "/holdings", "positive dated fund NAV/share count required");
      require(!v.holdings.empty(), "HOLDINGS", "/holdings",
              "complete derivative holdings required");
      for (const auto &leg : v.holdings) {
        resolve(instruments, leg.instrument, "/holdings/legs");
        require(leg.signed_contract_ratio != 0, "HOLDINGS", "/holdings/legs", "zero holding");
      }
    }
    // A proxy's frozen nominal exposure must come from the complete dated holdings,
    // not an unrelated coefficient uploaded under an otherwise valid progress basis.
    std::set<InstrumentId> held_funds;
    for (const auto &holding : data.holdings)
      require(held_funds.insert(holding.instrument).second, "HOLDINGS", "/holdings/instrument",
              "duplicate holdings publication");
    for (const auto &sub : data.substitutions)
      if (sub.proxy) {
        const auto found = std::find_if(data.holdings.begin(), data.holdings.end(),
                                        [&](const auto &h) { return h.instrument == *sub.proxy; });
        require(found != data.holdings.end(), "HOLDINGS", "/substitutions/proxy",
                "proxy requires a complete holdings publication");
        const auto &basis = resolve(bases, sub.basis, "/substitutions/basis");
        std::map<InstrumentId, Rational> actual;
        for (const auto &leg : found->holdings)
          for (const auto &leaf :
               resolve(instruments, leg.instrument, "/holdings/legs").flattened_exposure) {
            const auto amount = exact(multiply(Rational::make(leg.signed_contract_ratio).value(),
                                               Rational::make(leaf.signed_contract_ratio).value()),
                                      "/holdings/legs");
            actual[leaf.instrument] = exact(add(actual[leaf.instrument], amount), "/holdings/legs");
          }
        for (std::size_t f = 0; f < basis.factors.size(); ++f) {
          const auto &factor = resolve(factors, basis.factors[f], "/substitutions/basis");
          require(factor.unit == "NATIVE_CONTRACT", "HOLDINGS", "/substitutions/basis",
                  "proxy nominal holdings require explicit native-contract factor units");
          const auto per_share = exact(divide(actual[factor.dated_instrument],
                                              Rational::make(found->shares_outstanding).value()),
                                       "/substitutions/nominal");
          require(per_share == sub.nominal[f], "HOLDINGS", "/substitutions/nominal",
                  "nominal exposure disagrees with dated holdings/shares outstanding");
          actual.erase(factor.dated_instrument);
        }
        for (const auto &[instrument, amount] : actual) {
          (void)instrument;
          require(amount == Rational{}, "HOLDINGS", "/substitutions/basis",
                  "derivative holdings outside protected factors");
        }
      }
    for (const auto &v : data.volumes) {
      require(!v.bins.empty() && v.bins.size() <= 60 && v.prior_weight > Rational{},
              "VOLUME_PROFILE", "/volumes", "bounded bins and positive prior");
      Rational total;
      for (auto bin : v.bins) {
        require(bin >= Rational{}, "VOLUME_PROFILE", "/volumes", "negative volume");
        total = exact(add(total, bin), "/volumes");
      }
      require(total > Rational{}, "VOLUME_PROFILE", "/volumes", "zero total volume");
    }
    return std::shared_ptr<const Catalog>(new Catalog(std::move(data)));
  } catch (const Invalid &failure) {
    return Result<std::shared_ptr<const Catalog>, ValidationError>::failure(failure.error);
  }
}
} // namespace atlas
