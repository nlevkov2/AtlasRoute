// Strict JSON-only startup loading, schema enforcement, typed conversion and bundle
// hashing. Parsing is cold, bounded and atomic. The compiled schema hash prevents an
// input bundle from replacing its validator with a weaker schema under the same version.
// V2 shape dispatch requires an explicit v2: namespace and trusted embedded rules.
#include <algorithm>
#include <atlas/contracts/native.hpp>
#include <atlas/contracts/scenario.hpp>
#include <atlas/core/config.hpp>
#include <chrono>
#include <fstream>
#include <limits>
#include <nlohmann/json.hpp>
#include <regex>
#include <set>
#include <sstream>
namespace atlas {
namespace {
using Json = nlohmann::json;
// Classify one owning artifact's package tag; defined with the artifact helpers below.
unsigned owning_tag(const Json &document);
struct Invalid {
  ValidationError error;
};
// Report deterministic code/path/detail without exposing parser implementation text.
[[noreturn]] void fail(std::string code, std::string path, std::string detail) {
  throw Invalid{{std::move(code), std::move(path), std::move(detail)}};
}
// Promote checked primitive results at a named configuration boundary.
template <class T> T numeric(Result<T> value, const std::string &path) {
  if (!value)
    fail(numeric_error_name(value.error()), path, "invalid exact primitive");
  return value.value();
}
// Build escaped JSON pointer tokens, including unusual unknown/duplicate keys.
std::string token(std::string value) {
  std::string out;
  for (char c : value) {
    if (c == '~')
      out += "~0";
    else if (c == '/')
      out += "~1";
    else
      out += c;
  }
  return out;
}
// Parse strict UTF-8, rejecting duplicates, excessive nesting and BOM before publication.
Json parse(std::string_view bytes, const std::string &path) {
  if (bytes.starts_with("\xef\xbb\xbf"))
    fail("INVALID_UNICODE", path, "UTF-8 BOM is not admitted");
  std::vector<std::set<std::string>> keys;
  try {
    return Json::parse(bytes, [&](int depth, Json::parse_event_t event, Json &value) {
      if (depth > 32)
        fail("NESTING_LIMIT", path, "maximum JSON nesting is 32");
      if (event == Json::parse_event_t::object_start)
        keys.emplace_back();
      if (event == Json::parse_event_t::key && !keys.back().insert(value.get<std::string>()).second)
        fail("DUPLICATE_KEY", path + "/" + token(value.get<std::string>()),
             "duplicate JSON member");
      if (event == Json::parse_event_t::object_end)
        keys.pop_back();
      return true;
    });
  } catch (const Json::exception &) {
    fail("INVALID_JSON", path, "invalid JSON syntax or Unicode");
  }
}
// Check the deliberately restricted project schema vocabulary (all authored schemas
// are independently checked using the complete pinned Python 2020-12 implementation).
void schema_impl(const Json &value, const Json &rule, const Json &root, const std::string &path,
                 std::map<std::string, std::regex> &patterns) {
  if (rule.is_boolean()) {
    if (!rule.get<bool>())
      fail("SCHEMA_CONDITION", path, "field is not applicable to this definition kind");
    return;
  }
  if (rule.contains("allOf"))
    for (const auto &part : rule.at("allOf"))
      schema_impl(value, part, root, path, patterns);
  if (rule.contains("if")) {
    bool matches = true;
    try {
      schema_impl(value, rule.at("if"), root, path, patterns);
    } catch (const Invalid &) {
      matches = false;
    }
    if (matches && rule.contains("then"))
      schema_impl(value, rule.at("then"), root, path, patterns);
    if (!matches && rule.contains("else"))
      schema_impl(value, rule.at("else"), root, path, patterns);
  }
  if (rule.contains("$ref")) {
    const auto reference = rule.at("$ref").get<std::string>();
    if (!reference.starts_with("#/$defs/"))
      fail("SCHEMA_REFERENCE", path, "only bundled local schema definitions permitted");
    schema_impl(value, root.at("$defs").at(reference.substr(8)), root, path, patterns);
    const auto name = reference.substr(8);
    if (name == "PositiveCounter") {
      if (numeric(parse_u64(value.get<std::string>()), path) == 0)
        fail("DOMAIN", path, "nonzero counter required");
    }
    if (name == "Decimal") {
      auto s = value.get<std::string>();
      auto dot = s.find('.');
      const auto scale = dot == s.npos ? 0U : static_cast<unsigned>(s.size() - dot - 1);
      numeric(parse_decimal(s, scale), path);
    }
    if (name == "i64")
      numeric(parse_decimal(value.get<std::string>(), 0), path);
    if (name == "u64") {
      const auto number = numeric(parse_u64(value.get<std::string>()), path);
      if (number == 0 && (path.ends_with("_epoch") || path.ends_with("/epoch") ||
                          path.ends_with("/definition_version") || path.ends_with("/version")))
        fail("INVALID_EPOCH", path, "zero generated version/epoch");
    }
    if (name == "id")
      numeric(parse_id_bytes(value.get<std::string>()), path);
    if (name == "hash")
      numeric(parse_hash(value.get<std::string>()), path);
    if (name == "money")
      numeric(parse_decimal(value.at("amount").get<std::string>(), 8), path + "/amount");
    if (name == "rat") {
      const auto denominator = numeric(parse_u64(value.at("d").get<std::string>()), path + "/d");
      if (denominator > std::uint64_t(std::numeric_limits<std::int64_t>::max()))
        fail("OVERFLOW", path + "/d", "rational denominator exceeds i64");
      numeric(
          Rational::make(numeric(parse_decimal(value.at("n").get<std::string>(), 0), path + "/n"),
                         static_cast<std::int64_t>(denominator)),
          path);
    }
    return;
  }
  if (rule.contains("oneOf")) {
    unsigned matches = 0;
    std::optional<ValidationError> best;
    for (const auto &alternative : rule.at("oneOf")) {
      // Tagged variants preserve the selected alternative's useful field path.
      if (value.is_object() && value.contains("tag") && alternative.contains("properties") &&
          alternative.at("properties").contains("tag") &&
          alternative.at("properties").at("tag").at("enum").at(0) == value.at("tag")) {
        schema_impl(value, alternative, root, path, patterns);
        return;
      }
      try {
        schema_impl(value, alternative, root, path, patterns);
        ++matches;
      } catch (const Invalid &e) {
        best = e.error;
      }
    }
    if (matches != 1)
      fail("SCHEMA_VARIANT", path,
           best ? "unsupported or malformed policy tag" : "variant mismatch");
    return;
  }
  if (rule.contains("const") && value != rule.at("const"))
    fail("SCHEMA_CONST", path, "fixed contract value differs");
  if (rule.contains("enum") &&
      std::find(rule.at("enum").begin(), rule.at("enum").end(), value) == rule.at("enum").end())
    fail("SCHEMA_ENUM", path, "unsupported closed enumeration value");
  if (rule.contains("type")) {
    const auto type = rule.at("type").get<std::string>();
    // JSON Schema's integer type includes exact integral JSON numbers such as 1.0.
    // Only small bounded registry/count fields use numbers; every financial value and
    // u64 counter remains a strictly parsed string. Range-check before narrowing.
    const bool integer_value =
        value.is_number_integer() ||
        (value.is_number_float() && rule.contains("minimum") && rule.contains("maximum") &&
         value >= rule.at("minimum") && value <= rule.at("maximum") &&
         value == Json(value.get<std::int64_t>()));
    const bool good =
        (type == "object" && value.is_object()) || (type == "array" && value.is_array()) ||
        (type == "string" && value.is_string()) || (type == "boolean" && value.is_boolean()) ||
        (type == "integer" && integer_value) || (type == "null" && value.is_null());
    if (!good)
      fail("SCHEMA_TYPE", path, "wrong JSON type (financial values/counters are strings)");
  }
  if (value.is_object()) {
    if ((rule.contains("minProperties") &&
         value.size() < rule.at("minProperties").get<std::size_t>()) ||
        (rule.contains("maxProperties") &&
         value.size() > rule.at("maxProperties").get<std::size_t>()))
      fail("SCHEMA_BOUND", path, "object field count exceeds bound");
    if (rule.contains("required"))
      for (const auto &key : rule.at("required"))
        if (!value.contains(key.get<std::string>()))
          fail("MISSING_FIELD", path + "/" + token(key.get<std::string>()),
               "required material field missing");
    for (auto it = value.begin(); it != value.end(); ++it) {
      const auto child = path + "/" + token(it.key());
      if (rule.contains("properties") && rule.at("properties").contains(it.key()))
        schema_impl(it.value(), rule.at("properties").at(it.key()), root, child, patterns);
      else if (rule.contains("additionalProperties")) {
        const auto &additional = rule.at("additionalProperties");
        if (additional.is_boolean()) {
          if (!additional.get<bool>())
            fail("UNKNOWN_FIELD", child, "unknown material field");
        } else
          schema_impl(it.value(), additional, root, child, patterns);
      }
    }
  }
  if (value.is_array()) {
    if (rule.value("uniqueItems", false)) {
      std::set<std::string> unique;
      for (const auto &entry : value)
        if (!unique.insert(entry.dump()).second)
          fail("SCHEMA_UNIQUE", path, "duplicate array member");
    }
    if ((rule.contains("minItems") && value.size() < rule.at("minItems").get<std::size_t>()) ||
        (rule.contains("maxItems") && value.size() > rule.at("maxItems").get<std::size_t>()))
      fail("SCHEMA_BOUND", path, "array exceeds schema envelope");
    if (rule.contains("items"))
      for (std::size_t i = 0; i < value.size(); ++i)
        schema_impl(value[i], rule.at("items"), root, path + "/" + std::to_string(i), patterns);
  }
  if (value.is_string()) {
    const auto &s = value.get_ref<const std::string &>();
    // JSON Schema length counts Unicode code points; file/frame budgets count bytes.
    const auto characters = static_cast<std::size_t>(std::count_if(s.begin(), s.end(), [](char c) {
      return (static_cast<unsigned char>(c) & 0xc0U) != 0x80U;
    }));
    if ((rule.contains("minLength") && characters < rule.at("minLength").get<std::size_t>()) ||
        (rule.contains("maxLength") && characters > rule.at("maxLength").get<std::size_t>()))
      fail("SCHEMA_BOUND", path, "string exceeds schema envelope");
    if (rule.contains("pattern")) {
      const auto expression = rule.at("pattern").get<std::string>();
      auto found = patterns.find(expression);
      if (found == patterns.end())
        found = patterns.emplace(expression, std::regex(expression)).first;
      if (!std::regex_match(s, found->second))
        fail("SCHEMA_PATTERN", path, "noncanonical field spelling");
    }
  }
  if (value.is_number_integer()) {
    if ((rule.contains("minimum") && value < rule.at("minimum")) ||
        (rule.contains("maximum") && value > rule.at("maximum")))
      fail("BOUND_EXCEEDED", path, "configured count exceeds compiled envelope");
  }
}
// Validate with a fresh owned cache; the trusted schema has only a fixed small set
// of lexical patterns, each compiled once rather than once per financial field.
void schema(const Json &value, const Json &rule, const Json &root, const std::string &path) {
  std::map<std::string, std::regex> patterns;
  schema_impl(value, rule, root, path, patterns);
}
// Read only regular files inside the immutable bundle, rejecting traversal and symlink escapes.
std::string read(const std::filesystem::path &base, const std::string &relative,
                 std::uint64_t limit = 8388608) {
  const std::filesystem::path part(relative);
  if (part.empty() || part.is_absolute())
    fail("PATH_ESCAPE", "/artifacts/" + relative, "only bundle-relative files are permitted");
  for (const auto &component : part)
    if (component == ".." || component == ".")
      fail("PATH_ESCAPE", "/artifacts/" + relative, "dot path components are not permitted");
  const auto canonical_base = std::filesystem::canonical(base);
  const auto path = std::filesystem::weakly_canonical(canonical_base / part);
  const auto within = path.lexically_relative(canonical_base);
  if (within.empty() || *within.begin() == "..")
    fail("PATH_ESCAPE", "/artifacts/" + relative, "resolved path leaves bundle");
  std::error_code error;
  const auto size = std::filesystem::file_size(path, error);
  if (error || !std::filesystem::is_regular_file(path))
    fail("MISSING_ARTIFACT", "/artifacts/" + relative, "referenced file is unavailable");
  if (size > limit)
    fail("FILE_SIZE_LIMIT", "/artifacts/" + relative, "configured file byte limit exceeded");
  std::ifstream file(path, std::ios::binary);
  std::string bytes(static_cast<std::size_t>(size), '\0');
  if (!file.read(bytes.data(), static_cast<std::streamsize>(bytes.size())) ||
      file.peek() != std::char_traits<char>::eof())
    fail("FILE_CHANGED", "/artifacts/" + relative, "file changed while being read");
  return bytes;
}
// Extract a strict i64 scalar string at a stable path.
std::int64_t integer(const Json &j, const std::string &path = "/integer") {
  return numeric(parse_decimal(j.get<std::string>(), 0), path);
}
// Extract the complete u64 domain; zero is checked separately for identity/counter fields.
std::uint64_t counter(const Json &j, const std::string &path = "/counter") {
  return numeric(parse_u64(j.get<std::string>()), path);
}
// Decode a nonzero independently typed sequence or epoch.
template <class T> T epoch(const Json &j, const std::string &path = "/epoch") {
  return numeric(T::make(counter(j, path)), path);
}
// Decode a domain-specific opaque 128-bit identity.
template <class T> T id(const Json &j, const std::string &path = "/id") {
  return numeric(T::parse(j.get<std::string>()), path);
}
// Decode a small registry reference only after schema range validation.
template <class T> T reg(const Json &j) { return T(j.get<std::uint32_t>()); }
// Exact rational components are strings and denominators must fit positive signed i64.
Rational rat(const Json &j) {
  const auto d = counter(j.at("d"), "/rational/d");
  if (d > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()))
    fail("OVERFLOW", "/rational/d", "denominator exceeds i64");
  return numeric(Rational::make(integer(j.at("n"), "/rational/n"), static_cast<std::int64_t>(d)),
                 "/rational");
}
// Decode whole currency text directly at Money's fixed eight-digit storage scale.
Money money(const Json &j) {
  return {numeric(parse_decimal(j.at("amount").get<std::string>(), 8), "/money/amount"),
          reg<CurrencyId>(j.at("currency"))};
}
// Preserve optional open price-domain boundaries; zero remains an ordinary valid price.
std::optional<Rational> optional_rat(const Json &j, const char *key) {
  if (!j.contains(key))
    return {};
  return rat(j.at(key));
}
// Map a closed enum table; schema validation and typed conversion both reject unknown tags.
template <class T>
T enumeration(const Json &j, std::initializer_list<std::pair<std::string_view, T>> values) {
  const auto text = j.get<std::string>();
  for (const auto &[name, value] : values)
    if (text == name)
      return value;
  fail("UNSUPPORTED_TAG", "/enum", text);
}
#define MAP_ENUM(type, ...)                                                                        \
  template <> type en<type>(const Json &j) { return enumeration<type>(j, {__VA_ARGS__}); }
// Typed enum conversion has no permissive numeric casts or fallback values.
template <class T> T en(const Json &j);
MAP_ENUM(OptionType, {"CALL", OptionType::call}, {"PUT", OptionType::put})
MAP_ENUM(Side, {"BUY", Side::buy}, {"SELL", Side::sell})
MAP_ENUM(QuantityDomain, {"CONTRACT", QuantityDomain::contract},
         {"SHARE_STEP", QuantityDomain::share_step},
         {"SPOT_BASE_STEP", QuantityDomain::spot_base_step})
MAP_ENUM(InstrumentNamespace, {"LAB", InstrumentNamespace::lab},
         {"CME_IMPORTED", InstrumentNamespace::cme_imported},
         {"HISTORICAL_PROVIDER", InstrumentNamespace::historical_provider})
MAP_ENUM(InstrumentKind, {"FUTURE", InstrumentKind::future}, {"STRATEGY", InstrumentKind::strategy},
         {"OPTION", InstrumentKind::option}, {"FUND", InstrumentKind::fund},
         {"FX_SPOT", InstrumentKind::fx_spot}, {"FX_LINK", InstrumentKind::fx_link},
         {"FUTURES_UDS", InstrumentKind::futures_uds}, {"OPTION_UDS", InstrumentKind::option_uds})
MAP_ENUM(EvidenceState, {"VERIFIED_TRUE", EvidenceState::verified_true},
         {"VERIFIED_FALSE", EvidenceState::verified_false}, {"UNKNOWN", EvidenceState::unknown},
         {"HISTORICAL", EvidenceState::historical})
MAP_ENUM(SupportState, {"DECLARED", SupportState::declared},
         {"IMPLEMENTED", SupportState::implemented}, {"TESTED", SupportState::tested})
MAP_ENUM(TradingState, {"UNKNOWN", TradingState::unknown}, {"CLOSED", TradingState::closed},
         {"PREOPEN", TradingState::preopen}, {"OPEN", TradingState::open},
         {"HALTED", TradingState::halted}, {"EXPIRED", TradingState::expired})
MAP_ENUM(OptionActivation, {"INACTIVE", OptionActivation::inactive},
         {"WAITING", OptionActivation::waiting}, {"ACTIVE", OptionActivation::active})
MAP_ENUM(SettlementKind, {"CASH", SettlementKind::cash}, {"PHYSICAL", SettlementKind::physical},
         {"PREMIUM", SettlementKind::premium}, {"SPOT", SettlementKind::spot},
         {"NAV", SettlementKind::nav})
MAP_ENUM(AllocationTag, {"SOURCE_ECONOMICS", AllocationTag::source_economics},
         {"OUTRIGHT", AllocationTag::outright}, {"SA_DIRECT", AllocationTag::sa_direct},
         {"FS_SETTLEMENT", AllocationTag::fs_settlement},
         {"SIGNED_LEGS", AllocationTag::signed_legs}, {"GROUPED", AllocationTag::grouped},
         {"SETTLEMENT_RELATIVE", AllocationTag::settlement_relative},
         {"MIXED_TICK", AllocationTag::mixed_tick},
         {"FX_NON_INVERTED", AllocationTag::fx_non_inverted},
         {"FX_INVERTED", AllocationTag::fx_inverted})
MAP_ENUM(ResidualPolicy, {"EXACT", ResidualPolicy::exact},
         {"NEAREST_EVEN_CENT", ResidualPolicy::nearest_even_cent},
         {"CARRY_EXACT", ResidualPolicy::carry_exact})
MAP_ENUM(Rounding, {"FLOOR", Rounding::floor}, {"CEIL", Rounding::ceil},
         {"NEAREST_TIES_EVEN", Rounding::nearest_ties_even})
MAP_ENUM(SourceEligibility, {"DIRECT_CUSTOMER", SourceEligibility::direct_customer},
         {"DIRECT_LEAVES", SourceEligibility::direct_leaves}, {"NONE", SourceEligibility::none})
MAP_ENUM(Composition, {"IN", Composition::in}, {"OUT", Composition::out},
         {"BF_FROM_CALENDARS", Composition::bf_from_calendars},
         {"AI_ALLOWED", Composition::ai_allowed}, {"FX_TRIANGLE", Composition::fx_triangle})
MAP_ENUM(MatchingAlgorithm, {"F", MatchingAlgorithm::f}, {"A", MatchingAlgorithm::a},
         {"C", MatchingAlgorithm::c}, {"O", MatchingAlgorithm::o}, {"K", MatchingAlgorithm::k},
         {"Q", MatchingAlgorithm::q}, {"S", MatchingAlgorithm::s}, {"T", MatchingAlgorithm::t})
MAP_ENUM(Environment, {"SYNTHETIC_MARKET", Environment::synthetic_market},
         {"REPLAY_DRIVEN_SIMULATION", Environment::replay_driven_simulation},
         {"HISTORICAL_OBSERVATION", Environment::historical_observation})
MAP_ENUM(ClockMode, {"VIRTUAL", ClockMode::virtual_time},
         {"SOCKET_MONOTONIC", ClockMode::socket_monotonic})
MAP_ENUM(QualificationMode, {"CORRECTNESS_ONLY", QualificationMode::correctness_only},
         {"OVERHEAD_CONTROL", QualificationMode::overhead_control},
         {"CAPTURED_QUALIFICATION", QualificationMode::captured_qualification})
MAP_ENUM(Protocol, {"LAB_GATEWAY_V1", Protocol::lab_gateway_v1}, {"LAB_MD_V1", Protocol::lab_md_v1},
         {"DOCUMENTED_SUBSET", Protocol::documented_subset}, {"UDP_UNICAST", Protocol::udp_unicast},
         {"TCP", Protocol::tcp}, {"HTTP", Protocol::http}, {"SSE", Protocol::sse},
         {"WEBSOCKET", Protocol::websocket}, {"HTTPS", Protocol::https},
         {"GENEVE", Protocol::geneve})
MAP_ENUM(Family, {"OUTRIGHT", Family::outright}, {"SP", Family::sp}, {"SD", Family::sd},
         {"AQ", Family::aq}, {"BF", Family::bf}, {"CF", Family::cf}, {"SA", Family::sa},
         {"FS", Family::fs}, {"AB", Family::ab}, {"PK", Family::pk}, {"AI", Family::ai},
         {"RATIO", Family::ratio}, {"EA", Family::ea}, {"OPTION_CALENDAR", Family::option_calendar},
         {"VERTICAL", Family::vertical}, {"DIAGONAL", Family::diagonal},
         {"STRADDLE", Family::straddle}, {"STRANGLE", Family::strangle},
         {"DOUBLE", Family::double_pair}, {"GUTS", Family::guts},
         {"RISK_REVERSAL", Family::risk_reversal}, {"GD", Family::gd},
         {"MIXED_SP", Family::mixed_sp}, {"MIXED_BF", Family::mixed_bf},
         {"MIXED_CALENDARS", Family::mixed_calendars}, {"FX_NON_INVERTED", Family::fx_non_inverted},
         {"FX_INVERTED", Family::fx_inverted}, {"FUND", Family::fund})
#undef MAP_ENUM
// Convert a validated array using a caller-provided domain conversion function.
template <class Fn> auto vector(const Json &array, Fn convert) {
  using T = decltype(convert(array.front()));
  std::vector<T> values;
  values.reserve(array.size());
  for (const auto &j : array)
    values.push_back(convert(j));
  return values;
}
// Decode registry arrays without sharing registries across semantic domains.
template <class T> std::vector<T> registries(const Json &j) {
  return vector(j, [](const auto &v) { return reg<T>(v); });
}
// Decode ordered whole-unit rational vectors, preserving factor/reporting order.
std::vector<Rational> rationals(const Json &j) { return vector(j, rat); }
// Preserve exact strings in evidence, aliases, test provenance and tie metadata.
std::vector<std::string> strings(const Json &j) { return j.get<std::vector<std::string>>(); }
// Decode independent local implementation/test provenance.
LocalSupport support(const Json &j) {
  return {en<SupportState>(j.at("state")), j.at("feature"), j.at("version"),
          strings(j.at("test_references"))};
}
// Retain declared reporting order and integer quantity ratios independently of quote weights.
DefinitionLeg leg(const Json &j) {
  return {id<InstrumentId>(j.at("instrument_id")), integer(j.at("signed_contract_ratio"))};
}
// Decode group membership as original leg ordinals, never a reordered exposure map.
DefinitionGroup group(const Json &j) {
  return {j.at("leg_ordinals").get<std::vector<std::uint32_t>>(), j.at("sign").get<std::int32_t>(),
          rat(j.at("divisor"))};
}
// Decode explicitly dimensioned conservative risk metadata, not an executing risk reducer.
RiskRow risk(const Json &j) {
  return {reg<FactorId>(j.at("factor")), rat(j.at("coefficient")), rat(j.at("limit"))};
}
// Decode a closed affine record with frozen references and explicit side mapping.
AffineQuote affine(const Json &j) {
  return {vector(j.at("sources"), [](const auto &v) { return id<InstrumentId>(v); }),
          rationals(j.at("weights")),
          rat(j.at("divisor")),
          rat(j.at("constant")),
          registries<ReferenceId>(j.at("frozen_references")),
          vector(j.at("ask_source_sides"), en<Side>),
          vector(j.at("bid_source_sides"), en<Side>)};
}
// Decode FX dimensions without conflating report/base quantity and contract equivalent.
FxQuote fx(const Json &j) {
  return {id<InstrumentId>(j.at("future")),
          id<InstrumentId>(j.at("link")),
          id<InstrumentId>(j.at("spot")),
          reg<CurrencyId>(j.at("base")),
          reg<CurrencyId>(j.at("quote")),
          reg<CurrencyId>(j.at("contract_currency")),
          reg<CurrencyId>(j.at("report_currency")),
          reg<CurrencyId>(j.at("settlement_currency")),
          rat(j.at("contract_size")),
          rat(j.at("report_step")),
          integer(j.at("minimum_spot_quantity")),
          integer(j.at("residual_cancel_threshold")),
          j.at("price_scale").get<unsigned>(),
          en<Rounding>(j.at("spot_report_rounding")),
          en<Rounding>(j.at("futures_report_rounding"))};
}
// Select a closed quote variant; no expression interpreter or generic fallback exists.
QuotePolicy quote(const Json &j) {
  QuotePolicy out;
  out.id = reg<QuotePolicyId>(j.at("id"));
  const auto tag = j.at("tag").get<std::string>();
  const auto &p = j.at("parameters");
  if (tag == "OUTRIGHT")
    out.parameters = OutrightQuote{};
  else if (tag == "AFFINE")
    out.parameters = affine(p);
  else if (tag == "AVERAGE_STRIP")
    out.parameters =
        AverageQuote{vector(p.at("sources"), [](const auto &v) { return id<InstrumentId>(v); }),
                     rat(p.at("divisor"))};
  else if (tag == "GROUPED_SIGNED_AVERAGES")
    out.parameters = GroupedQuote{vector(p.at("groups"), group)};
  else if (tag == "SETTLEMENT_RELATIVE")
    out.parameters =
        SettlementRelativeQuote{affine(p.at("affine")), registries<ReferenceId>(p.at("anchors"))};
  else if (tag == "MIXED_TICK")
    out.parameters = MixedTickQuote{affine(p.at("affine")), p.at("pattern"),
                                    p.at("private_scale").get<unsigned>()};
  else if (tag == "FX_NON_INVERTED")
    out.parameters = NonInvertedFxQuote{fx(p)};
  else if (tag == "FX_INVERTED")
    out.parameters = InvertedFxQuote{fx(p)};
  else
    fail("UNSUPPORTED_TAG", "/quotes/tag", tag);
  return out;
}
// Decode an immutable complete instrument definition into strongly typed ownership/economics.
InstrumentSpec instrument(const Json &j) {
  InstrumentSpec v;
  v.id = id<InstrumentId>(j.at("id"));
  if (j.contains("lmm_ids"))
    for (const auto &maker : j.at("lmm_ids"))
      v.lmm_ids.push_back(maker.get<std::uint16_t>());
  v.name_space = en<InstrumentNamespace>(j.at("namespace"));
  v.source_identifier = j.at("source_identifier");
  v.aliases = strings(j.at("aliases"));
  v.definition_version = counter(j.at("definition_version"));
  v.catalog_epoch = epoch<CatalogEpoch>(j.at("catalog_epoch"));
  v.kind = en<InstrumentKind>(j.at("kind"));
  v.product = j.at("product");
  v.group = j.at("group");
  v.segment = reg<SegmentId>(j.at("segment"));
  v.endpoint = reg<EndpointId>(j.at("endpoint"));
  v.currency = reg<CurrencyId>(j.at("currency"));
  if (j.contains("base_currency"))
    v.base_currency = reg<CurrencyId>(j.at("base_currency"));
  if (j.contains("quote_currency"))
    v.quote_currency = reg<CurrencyId>(j.at("quote_currency"));
  const auto &l = j.at("lifecycle");
  v.lifecycle = {l.at("maturity"),
                 l.at("expiry_utc"),
                 l.at("cutoff_utc"),
                 l.at("settlement_date"),
                 en<SettlementKind>(l.at("settlement_kind")),
                 reg<CalendarId>(l.at("calendar")),
                 l.at("session")};
  if (j.contains("option")) {
    const auto &o = j.at("option");
    v.option = OptionDefinition{id<InstrumentId>(o.at("underlying")), rat(o.at("strike")),
                                en<OptionType>(o.at("type"))};
  }
  const auto &q = j.at("quantity");
  v.quantity = {en<QuantityDomain>(q.at("domain")), rat(q.at("step")), integer(q.at("minimum")),
                integer(q.at("maximum")), integer(q.at("lot_quantum"))};
  const auto &p = j.at("pricing");
  v.pricing = {p.at("quote_unit"),
               p.at("scale").get<unsigned>(),
               p.at("allocation_scale").get<unsigned>(),
               optional_rat(p, "lower"),
               optional_rat(p, "upper"),
               vector(p.at("bands"),
                      [](const auto &b) {
                        return TickBand{optional_rat(b, "lower"), optional_rat(b, "upper"),
                                        rat(b.at("origin")), rat(b.at("step"))};
                      }),
               p.at("displayed_rounding"),
               p.at("guard_rounding"),
               p.at("settlement_rounding")};
  v.multiplier = rat(j.at("multiplier"));
  v.value_policy = j.at("value_policy");
  v.exposure_basis = reg<BasisId>(j.at("exposure_basis"));
  v.legs = vector(j.at("legs"), leg);
  v.groups = vector(j.at("groups"), group);
  v.family = en<Family>(j.at("family"));
  v.quote_policy = reg<QuotePolicyId>(j.at("quote_policy"));
  v.direct_allocation = reg<AllocationPolicyId>(j.at("direct_allocation"));
  v.implied_allocation = reg<AllocationPolicyId>(j.at("implied_allocation"));
  v.matching_policy = reg<MatchingPolicyId>(j.at("matching_policy"));
  v.legal_recipes = registries<RecipeId>(j.at("legal_recipes"));
  v.profiles = registries<ProfileId>(j.at("profiles"));
  if (j.contains("source_implied_eligibility"))
    v.source_implied_eligibility = j.at("source_implied_eligibility").get<bool>();
  v.lab_implied_eligibility = j.at("lab_implied_eligibility");
  v.diagnostic_state = en<TradingState>(j.at("diagnostic_state"));
  v.source_state_code = j.at("source_state_code");
  v.order_permission = j.at("order_permission");
  v.implication_permission = j.at("implication_permission");
  v.option_group_open = j.at("option_group_open");
  v.option_activation = en<OptionActivation>(j.at("option_activation"));
  v.order_types = vector(j.at("order_types"), [](const auto &) { return OrderType::limit; });
  v.time_in_force = vector(j.at("time_in_force"), [](const auto &x) {
    return x == "IOC" ? TimeInForce::ioc : TimeInForce::day;
  });
  v.serialization = support(j.at("serialization"));
  v.matcher = support(j.at("matcher"));
  v.decoder = support(j.at("decoder"));
  v.evidence = registries<EvidenceId>(j.at("evidence"));
  v.layout_channel = reg<ChannelId>(j.at("layout_channel"));
  v.format = j.at("format");
  const auto &a = j.at("admission");
  v.admission = {reg<FeePolicyId>(a.at("fee_policy")),
                 money(a.at("margin")),
                 vector(a.at("stress_rows"), risk),
                 integer(a.at("gross_cap")),
                 rat(a.at("buy_guard")),
                 rat(a.at("sell_guard")),
                 reg<ReferenceId>(a.at("reference")),
                 reg<ReferenceId>(a.at("settlement"))};
  return v;
}
// Decode literal execution parameters without asserting that their matcher exists.
ExecutionProfile profile(const Json &j) {
  ExecutionProfile v;
  v.id = reg<ProfileId>(j.at("id"));
  v.name = j.at("name");
  v.native_depth = j.at("native_depth").get<decltype(v.native_depth)>();
  v.display_depth = j.at("display_depth").get<decltype(v.display_depth)>();
  v.client_depth = j.at("client_depth").get<decltype(v.client_depth)>();
  v.implied_levels = j.at("implied_levels").get<decltype(v.implied_levels)>();
  v.spot_levels = j.at("spot_levels").get<decltype(v.spot_levels)>();
  v.futures_link_levels = j.at("futures_link_levels").get<decltype(v.futures_link_levels)>();
  v.max_legs = j.at("max_legs").get<decltype(v.max_legs)>();
  v.repeated_rfq_extends = j.at("repeated_rfq_extends").get<decltype(v.repeated_rfq_extends)>();
  v.non_open_ends_activation =
      j.at("non_open_ends_activation").get<decltype(v.non_open_ends_activation)>();
  v.cabinet = j.at("cabinet").get<decltype(v.cabinet)>();
  v.variable_ticks = j.at("variable_ticks").get<decltype(v.variable_ticks)>();
  v.quote_protection = j.at("quote_protection").get<decltype(v.quote_protection)>();
  v.allow_recursive = j.at("allow_recursive").get<decltype(v.allow_recursive)>();
  v.same_tick_only = j.at("same_tick_only").get<decltype(v.same_tick_only)>();
  v.allow_futures_substitution =
      j.at("allow_futures_substitution").get<decltype(v.allow_futures_substitution)>();

  v.source_eligibility = en<SourceEligibility>(j.at("source_eligibility"));
  v.native_recipes = registries<RecipeId>(j.at("native_recipes"));
  v.displayed_recipes = registries<RecipeId>(j.at("displayed_recipes"));
  v.allowed_constructions = vector(j.at("allowed_constructions"), en<Composition>);
  v.matching_policies = registries<MatchingPolicyId>(j.at("matching_policies"));
  v.tie_order = strings(j.at("tie_order"));
  v.rfq_wait = numeric(DurationNs::timeout(integer(j.at("rfq_wait_ns"))), "/profiles/rfq_wait_ns");
  v.activation_window = numeric(DurationNs::timeout(integer(j.at("activation_window_ns"))),
                                "/profiles/activation_window_ns");
  v.cabinet_price = rat(j.at("cabinet_price"));
  v.cabinet_threshold = rat(j.at("cabinet_threshold"));
  v.protection_execution_limit = j.at("protection_execution_limit").get<unsigned>();
  v.protection_position_limit = integer(j.at("protection_position_limit"));
  v.cabinet_minimum_tick_exception = j.at("cabinet_minimum_tick_exception");
  v.aggregate_priority = j.at("aggregate_priority");
  v.source_priority = j.at("source_priority");
  v.rfq_requires_open_group = j.at("rfq_requires_open_group");
  v.implied_may_aggress_implied = j.at("implied_may_aggress_implied");
  v.matcher = support(j.at("matcher"));
  v.decoder = support(j.at("decoder"));
  return v;
}
// Convert all separately hashed definition registries into one candidate immutable snapshot.
CatalogData catalog(const std::map<std::string, Json> &files) {
  const auto &j = files.at("CATALOG");
  CatalogData d;
  d.epoch = epoch<CatalogEpoch>(j.at("catalog_epoch"));
  d.currencies = vector(j.at("currencies"), [](const auto &v) {
    return CurrencySpec{reg<CurrencyId>(v.at("id")), v.at("code"),
                        v.at("posting_scale").template get<unsigned>()};
  });
  d.factors = vector(j.at("factors"), [](const auto &v) {
    return EconomicFactor{reg<FactorId>(v.at("id")), id<InstrumentId>(v.at("instrument")),
                          v.at("date"), v.at("unit")};
  });
  d.bases = vector(j.at("bases"), [](const auto &v) {
    return ExposureBasis{reg<BasisId>(v.at("id")), v.at("label"),
                         registries<FactorId>(v.at("factors")), rationals(v.at("direction")),
                         rationals(v.at("progress_functional"))};
  });
  d.anchors = vector(j.at("anchors"), [](const auto &v) {
    return ReferenceAnchor{reg<ReferenceId>(v.at("id")), id<InstrumentId>(v.at("instrument")),
                           rat(v.at("value")), v.at("as_of")};
  });
  d.quotes = vector(j.at("quotes"), quote);
  d.allocations = vector(j.at("allocations"), [](const auto &v) {
    AllocationPolicy a{reg<AllocationPolicyId>(v.at("id")),
                       en<AllocationTag>(v.at("tag")),
                       v.at("implied"),
                       v.at("posting"),
                       registries<ReferenceId>(v.at("anchors")),
                       v.at("anchor_fallback"),
                       v.at("private_scale").template get<unsigned>(),
                       en<ResidualPolicy>(v.at("residual")),
                       v.at("nonposting_view"),
                       {}};
    if (v.contains("reporting_view"))
      a.reporting_view = reg<AllocationPolicyId>(v.at("reporting_view"));
    return a;
  });
  d.matching = vector(j.at("matching"), [](const auto &v) {
    return MatchingPolicy{reg<MatchingPolicyId>(v.at("id")),
                          en<MatchingAlgorithm>(v.at("algorithm")),
                          vector(v.at("stages"),
                                 [](const auto &a) {
                                   return MatchingStage{a.at("stage"),
                                                        rat(a.at("fraction")),
                                                        integer(a.at("minimum_allocation")),
                                                        integer(a.at("top_cap")),
                                                        integer(a.at("minimum_displayed")),
                                                        en<Rounding>(a.at("rounding")),
                                                        rationals(a.at("lmm_entitlements")),
                                                        a.at("options_only"),
                                                        a.at("customer_only"),
                                                        a.at("implied_top"),
                                                        a.at("implied_lmm"),
                                                        a.at("refresh_loses_priority")};
                                 }),
                          strings(v.at("tie_order")),
                          strings(v.at("implied_source_order")),
                          v.at("source_order_version"),
                          v.at("overlap_policy"),
                          v.at("direct_before_implied_at_equal_price")};
  });
  d.instruments = vector(j.at("instruments"), instrument);
  d.fees = vector(files.at("FEES_MARGIN").at("fees"), [](const auto &v) {
    return FeePolicy{reg<FeePolicyId>(v.at("id")),   reg<CurrencyId>(v.at("currency")),
                     rat(v.at("minimum")),           rat(v.at("per_unit")),
                     rat(v.at("minimum_notional")),  v.at("posting_scale").template get<unsigned>(),
                     en<Rounding>(v.at("rounding")), v.at("cumulative")};
  });
  d.calendars = vector(files.at("CALENDARS").at("calendars"), [](const auto &v) {
    return CalendarSpec{reg<CalendarId>(v.at("id")), v.at("timezone"), v.at("date"),
                        v.at("open_utc"), v.at("close_utc")};
  });
  d.evidence = vector(files.at("EVIDENCE").at("evidence"), [](const auto &v) {
    RuleEvidence e{reg<EvidenceId>(v.at("id")),
                   en<EvidenceState>(v.at("state")),
                   v.at("claim"),
                   v.at("product"),
                   v.at("shape"),
                   v.at("direction"),
                   v.at("source_url"),
                   v.at("retrieval_utc"),
                   {},
                   v.at("effective_from"),
                   v.at("effective_until"),
                   v.at("limitations"),
                   v.at("provenance")};
    if (v.contains("retained_hash"))
      e.retained_hash = numeric(parse_hash(v.at("retained_hash").template get<std::string>()),
                                "/evidence/retained_hash");
    return e;
  });
  d.profiles = vector(files.at("PROFILES").at("profiles"), profile);
  d.recipes = vector(files.at("RULES").at("recipes"), [](const auto &v) {
    return RecipeSpec{reg<RecipeId>(v.at("id")),
                      counter(v.at("version")),
                      id<InstrumentId>(v.at("target")),
                      en<Side>(v.at("side")),
                      en<Composition>(v.at("direction")),
                      vector(v.at("sources"),
                             [](const auto &s) {
                               return RecipeSource{id<InstrumentId>(s.at("instrument")),
                                                   counter(s.at("definition_version")),
                                                   integer(s.at("quantity")),
                                                   en<Side>(s.at("side"))};
                             }),
                      integer(v.at("target_quantum")),
                      reg<QuotePolicyId>(v.at("quote_policy")),
                      reg<AllocationPolicyId>(v.at("allocation_policy")),
                      vector(v.at("state_gates"), en<TradingState>),
                      v.at("require_definition_eligibility"),
                      v.at("require_option_activation"),
                      v.at("local_depth").template get<unsigned>(),
                      v.at("native_eligible"),
                      v.at("displayed_eligible")};
  });
  const auto &h = files.at("HOLDINGS_SCENARIOS");
  d.holdings = vector(h.at("holdings"), [](const auto &v) {
    return FundHoldings{id<InstrumentId>(v.at("instrument")),
                        v.at("as_of"),
                        integer(v.at("shares_outstanding")),
                        vector(v.at("holdings"), leg),
                        money(v.at("nav")),
                        rat(v.at("reference_price")),
                        rat(v.at("cash_accrual")),
                        rat(v.at("expense"))};
  });
  d.substitutions = vector(h.at("substitutions"), [](const auto &v) {
    SubstitutionProfile s{
        v.at("id"),
        reg<BasisId>(v.at("basis")),
        vector(v.at("instruments"), [](const auto &x) { return id<InstrumentId>(x); }),
        vector(v.at("exact_exposures"), rationals),
        rationals(v.at("progress")),
        {},
        rationals(v.at("nominal")),
        vector(v.at("scenarios"), rationals),
        rat(v.at("nominal_progress")),
        rat(v.at("share_step")),
        rationals(v.at("cumulative_tolerance")),
        rationals(v.at("transient_tolerance"))};
    if (v.contains("proxy"))
      s.proxy = id<InstrumentId>(v.at("proxy"));
    return s;
  });
  d.volumes = vector(files.at("VOLUME_PROFILES").at("volumes"), [](const auto &v) {
    return VolumeProfile{v.at("id"), rationals(v.at("bins")), rat(v.at("prior_weight"))};
  });
  d.contract_version = j.at("schema_version") == "atlas-contracts/2.0.0" ? 2U : 1U;
  if (d.contract_version == 2) {
    for (std::size_t k = 0; k < d.allocations.size(); ++k) {
      const auto &a = j.at("allocations").at(k);
      const std::map<std::string, LegPriceRule> modes = {
          {"EXISTING_TAG_RULE", LegPriceRule::existing_tag_rule},
          {"EQUAL_SHIFT_FROZEN", LegPriceRule::equal_shift_frozen},
          {"ANCHOR_ALL_BUT_LAST_FROZEN", LegPriceRule::anchor_all_but_last_frozen},
          {"PRESERVE_SOURCE_ECONOMICS", LegPriceRule::preserve_source_economics},
          {"JOINT_CALENDAR_SOURCE_ECONOMICS", LegPriceRule::joint_calendar_source_economics}};
      d.allocations[k].leg_price_rule = modes.at(a.at("leg_price_rule"));
      d.allocations[k].allow_private_off_tick = a.at("allow_private_off_tick");
    }
    for (std::size_t k = 0; k < d.recipes.size(); ++k)
      d.recipes[k].publication_policy =
          files.at("RULES").at("recipes").at(k).at("publication_policy") == "STRATEGIES_ONLY"
              ? PublicationPolicy::strategies_only
              : PublicationPolicy::native_and_required_leg_trades;
  }
  return d;
}
// Decode an independently sequenced endpoint's immutable identity and explicit protocol.
EndpointBinding endpoint(const Json &j) {
  return {reg<EndpointId>(j.at("id")),
          reg<SegmentId>(j.at("segment")),
          j.at("address"),
          j.at("port").get<std::uint16_t>(),
          en<Protocol>(j.at("protocol")),
          reg<SessionId>(j.at("session")),
          epoch<SessionEpoch>(j.at("session_epoch")),
          epoch<ConnectionIncarnation>(j.at("connection"))};
}
// Decode separately authoritative/client positions; no sharing mutable account state.
AccountSnapshot account(const Json &j) {
  return {money(j.at("futures_cash")), money(j.at("broker_cash")),
          vector(j.at("positions"), [](const auto &p) {
            return InitialPosition{id<InstrumentId>(p.at("instrument")),
                                   en<QuantityDomain>(p.at("domain")), integer(p.at("steps"))};
          })};
}
// Decode complete run metadata; readiness is checked separately against artifact/capability scope.
RunManifest manifest(const Json &j) {
  RunManifest v;
  const auto &s = j.at("software");
  v.software = {
      s.at("contract_version"),
      s.at("config_version"),
      s.at("revision"),
      s.at("dirty_tree"),
      s.at("toolchain"),
      numeric(parse_hash(s.at("software_hash").get<std::string>()), "/software/software_hash"),
      numeric(parse_hash(s.at("build_hash").get<std::string>()), "/software/build_hash"),
      numeric(parse_hash(s.at("lock_hash").get<std::string>()), "/software/lock_hash")};
  v.run = id<RunId>(j.at("run_id"));
  v.epoch = epoch<RunEpoch>(j.at("run_epoch"));
  v.config = epoch<ConfigEpoch>(j.at("config_epoch"));
  v.environment = en<Environment>(j.at("environment"));
  v.clock_mode = en<ClockMode>(j.at("clock_mode"));
  v.qualification = en<QualificationMode>(j.at("qualification"));
  const auto &b = j.at("bounds");
  v.bounds.instruments = b.at("instruments").get<decltype(v.bounds.instruments)>();
  v.bounds.mbp_levels = b.at("mbp_levels").get<decltype(v.bounds.mbp_levels)>();
  v.bounds.searched_levels = b.at("searched_levels").get<decltype(v.bounds.searched_levels)>();
  v.bounds.recipes = b.at("recipes").get<decltype(v.bounds.recipes)>();
  v.bounds.local_depth = b.at("local_depth").get<decltype(v.bounds.local_depth)>();
  v.bounds.primitive_sources =
      b.at("primitive_sources").get<decltype(v.bounds.primitive_sources)>();
  v.bounds.resources = b.at("resources").get<decltype(v.bounds.resources)>();
  v.bounds.strategy_legs = b.at("strategy_legs").get<decltype(v.bounds.strategy_legs)>();
  v.bounds.candidates = b.at("candidates").get<decltype(v.bounds.candidates)>();
  v.bounds.parents = b.at("parents").get<decltype(v.bounds.parents)>();
  v.bounds.children = b.at("children").get<decltype(v.bounds.children)>();
  v.bounds.native_choices = b.at("native_choices").get<decltype(v.bounds.native_choices)>();
  v.bounds.proxies = b.at("proxies").get<decltype(v.bounds.proxies)>();
  v.bounds.wave_atoms = b.at("wave_atoms").get<decltype(v.bounds.wave_atoms)>();
  v.bounds.search_nodes = b.at("search_nodes").get<decltype(v.bounds.search_nodes)>();
  v.bounds.schedule_bins = b.at("schedule_bins").get<decltype(v.bounds.schedule_bins)>();

  v.bounds.frame_bytes = counter(b.at("frame_bytes"), "/bounds/frame_bytes");
  v.bounds.config_bytes = counter(b.at("config_bytes"), "/bounds/config_bytes");
  v.bounds.event_bytes = counter(b.at("event_bytes"), "/bounds/event_bytes");
  v.bounds.records_per_event = counter(b.at("records_per_event"), "/bounds/records_per_event");
  v.bounds.successor_packets = counter(b.at("successor_packets"), "/bounds/successor_packets");
  v.bounds.pool_bytes = counter(b.at("pool_bytes"), "/bounds/pool_bytes");

  const AdmittedBounds compiled;
  if (v.bounds.frame_bytes == 0 || v.bounds.frame_bytes > compiled.frame_bytes)
    fail("BOUND_EXCEEDED", "/bounds/frame_bytes",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.config_bytes == 0 || v.bounds.config_bytes > compiled.config_bytes)
    fail("BOUND_EXCEEDED", "/bounds/config_bytes",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.event_bytes == 0 || v.bounds.event_bytes > compiled.event_bytes)
    fail("BOUND_EXCEEDED", "/bounds/event_bytes",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.records_per_event == 0 || v.bounds.records_per_event > compiled.records_per_event)
    fail("BOUND_EXCEEDED", "/bounds/records_per_event",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.successor_packets == 0 || v.bounds.successor_packets > compiled.successor_packets)
    fail("BOUND_EXCEEDED", "/bounds/successor_packets",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.pool_bytes == 0 || v.bounds.pool_bytes > compiled.pool_bytes)
    fail("BOUND_EXCEEDED", "/bounds/pool_bytes",
         "configured byte/count bound exceeds compiled envelope");
  if (v.bounds.searched_levels > v.bounds.mbp_levels || v.bounds.frame_bytes < 44 ||
      v.bounds.event_bytes < v.bounds.frame_bytes || v.bounds.pool_bytes < v.bounds.event_bytes)
    fail("BOUND_RELATION", "/bounds", "inconsistent searched/transport/event/pool limits");
  v.segments = vector(j.at("segments"), endpoint);
  v.broker = endpoint(j.at("broker"));
  v.channels = vector(j.at("channels"), [](const auto &c) {
    return ChannelBinding{reg<ChannelId>(c.at("id")),
                          reg<SegmentId>(c.at("segment")),
                          epoch<ChannelEpoch>(c.at("epoch")),
                          endpoint(c.at("path_a")),
                          endpoint(c.at("path_b")),
                          endpoint(c.at("recovery")),
                          c.at("format")};
  });
  v.websocket = endpoint(j.at("websocket"));
  v.rest = endpoint(j.at("rest"));
  v.external_api = endpoint(j.at("external_api"));
  const auto &t = j.at("transport");
  v.transport.gateway_queue = t.at("gateway_queue").get<decltype(v.transport.gateway_queue)>();
  v.transport.report_retention =
      t.at("report_retention").get<decltype(v.transport.report_retention)>();
  v.transport.replay_batch = t.at("replay_batch").get<decltype(v.transport.replay_batch)>();
  v.transport.heartbeat_misses =
      t.at("heartbeat_misses").get<decltype(v.transport.heartbeat_misses)>();
  v.transport.new_credit_rate =
      t.at("new_credit_rate").get<decltype(v.transport.new_credit_rate)>();
  v.transport.new_credit_burst =
      t.at("new_credit_burst").get<decltype(v.transport.new_credit_burst)>();
  v.transport.control_credit_rate =
      t.at("control_credit_rate").get<decltype(v.transport.control_credit_rate)>();
  v.transport.control_credit_burst =
      t.at("control_credit_burst").get<decltype(v.transport.control_credit_burst)>();
  v.transport.api_body_bytes = t.at("api_body_bytes").get<decltype(v.transport.api_body_bytes)>();
  v.transport.api_connections =
      t.at("api_connections").get<decltype(v.transport.api_connections)>();
  v.transport.api_command_queue =
      t.at("api_command_queue").get<decltype(v.transport.api_command_queue)>();
  v.transport.api_retained_events =
      t.at("api_retained_events").get<decltype(v.transport.api_retained_events)>();
  v.transport.api_subscriber_bytes =
      t.at("api_subscriber_bytes").get<decltype(v.transport.api_subscriber_bytes)>();
  v.transport.idempotency_entries =
      t.at("idempotency_entries").get<decltype(v.transport.idempotency_entries)>();
  v.transport.safety_keys = t.at("safety_keys").get<decltype(v.transport.safety_keys)>();
  v.transport.planning_jobs = t.at("planning_jobs").get<decltype(v.transport.planning_jobs)>();
  v.transport.trace_queue = t.at("trace_queue").get<decltype(v.transport.trace_queue)>();
  v.transport.event_queue = t.at("event_queue").get<decltype(v.transport.event_queue)>();
  v.transport.retry_limit = t.at("retry_limit").get<decltype(v.transport.retry_limit)>();
  v.transport.catchup_limit = t.at("catchup_limit").get<decltype(v.transport.catchup_limit)>();

  v.transport.heartbeat =
      numeric(DurationNs::timeout(integer(t.at("heartbeat_ns"))), "/transport/heartbeat_ns");
  v.transport.report_timeout = numeric(DurationNs::timeout(integer(t.at("report_timeout_ns"))),
                                       "/transport/report_timeout_ns");
  v.transport.proxy_stale =
      numeric(DurationNs::timeout(integer(t.at("proxy_stale_ns"))), "/transport/proxy_stale_ns");
  v.transport.retry =
      numeric(DurationNs::timeout(integer(t.at("retry_ns"))), "/transport/retry_ns");
  v.transport.capture_health = numeric(DurationNs::timeout(integer(t.at("capture_health_ns"))),
                                       "/transport/capture_health_ns");

  if (v.transport.heartbeat.value() == 0 || v.transport.capture_health.value() == 0 ||
      v.transport.replay_batch > v.transport.report_retention ||
      v.transport.safety_keys >= v.transport.idempotency_entries)
    fail("TRANSPORT_LIMIT", "/transport", "inconsistent timeout/replay/safety capacity");
  v.transport.staleness_policy = t.at("staleness_policy");
  v.transport.retry_policy = t.at("retry_policy");
  v.transport.catchup_policy = t.at("catchup_policy");
  const __int128 queues =
      __int128(v.transport.gateway_queue) * 4 * 64 + __int128(v.transport.planning_jobs) * 128 +
      __int128(v.transport.trace_queue + std::uint64_t(v.transport.event_queue)) * 64;
  if (queues > v.bounds.pool_bytes)
    fail("POOL_BUDGET", "/bounds/pool_bytes", "descriptor queue budget exceeds pool capacity");
  v.streams = vector(j.at("streams"), [](const auto &r) {
    return PrngStream{r.at("name"), r.at("algorithm"), r.at("version"), counter(r.at("seed")),
                      counter(r.at("stream"))};
  });
  v.tie_order = j.at("tie_order");
  v.authoritative = account(j.at("authoritative"));
  v.client = account(j.at("client"));
  const auto &a = j.at("account_limits");
  v.account_limits = {money(a.at("margin_cap")), money(a.at("fee_cap")), money(a.at("gross_cap")),
                      vector(a.at("stress"), risk)};
  v.parent_restrictions = strings(j.at("parent_restrictions"));
  v.producers = vector(j.at("producers"), [](const auto &p) {
    return ProducerPrefix{reg<ProducerId>(p.at("producer")), counter(p.at("prefix")),
                          p.at("owner")};
  });
  v.hosts = vector(j.at("hosts"), [](const auto &h) {
    return HostIdentity{h.at("role"), id<HostId>(h.at("host")), id<BootId>(h.at("boot")),
                        epoch<ClockEpoch>(h.at("clock")), h.at("clock_domain")};
  });
  const auto &top = j.at("topology");
  v.topology = {id<HostId>(top.at("execution_host")),
                id<HostId>(top.at("market_host")),
                id<HostId>(top.at("collector_host")),
                top.at("consumer_vpc_reference"),
                top.at("producer_vpc_reference"),
                top.at("mirroring_mode"),
                top.at("mirror_transport"),
                top.at("api_access"),
                top.at("archive_private")};
  const auto &c = j.at("capture");
  v.capture = {c.at("scope"),
               c.at("storage_reference"),
               c.at("retention_days").get<std::uint32_t>(),
               counter(c.at("spool_bytes")),
               registries<ProducerId>(c.at("expected_health")),
               c.at("failure_policy")};
  v.secret_references = strings(j.at("secret_references"));
  // Tag three keeps every v2 material field and adds only the native recovery-mode
  // binding and scenario format two, so the same typed projection serves both tags.
  const auto configuration_tag = owning_tag(j);
  if (configuration_tag >= 2) {
    auto data = std::make_shared<contracts::V2RunConfiguration>();
    const auto &selection = j.at("selection");
    data->instruments =
        vector(selection.at("instrument_ids"), [](const auto &x) { return id<InstrumentId>(x); });
    data->profiles = registries<ProfileId>(selection.at("profile_ids"));
    data->publication_channels = registries<ChannelId>(selection.at("publication_channel_ids"));
    data->engine_channels = registries<ChannelId>(selection.at("engine_channel_ids"));
    data->correction_policy = j.at("correction_policy");
    data->correction_fee_policy = j.at("correction_fee_policy");
    data->futures_cash_policy = j.at("futures_cash_policy");
    const auto &binding = j.at("scenario_binding");
    // Scenario format two exists only in the v3 vocabulary. The tag-two schema already
    // pins format_version to atlas-scenario/1; this keeps the typed projection from
    // ever carrying format two under an older owning tag even if called unvalidated.
    data->scenario_format = binding.at("format_version") == "atlas-scenario/2" ? 2U : 1U;
    if (data->scenario_format == 2 && configuration_tag < 3)
      fail("SCENARIO_BINDING", "/scenario_binding/format_version",
           "atlas-scenario/2 requires the tag-three owning contract");
    data->source_clock_id = binding.at("source_clock_id");
    data->effective_configuration_hash =
        numeric(parse_hash(binding.at("effective_configuration_sha256").get<std::string>()),
                "/scenario_binding/effective_configuration_sha256");
    const auto &limits = binding.at("limits");
#define ATLAS_V2_COUNT(field) data->limits.field = limits.at(#field).get<std::uint32_t>()
#define ATLAS_V2_BYTES(field)                                                                      \
  data->limits.field = counter(limits.at(#field), "/scenario_binding/limits/" #field)
    ATLAS_V2_COUNT(event_count);
    ATLAS_V2_COUNT(event_payload_bytes);
    ATLAS_V2_COUNT(order_refs);
    ATLAS_V2_COUNT(json_depth);
    ATLAS_V2_COUNT(report_fault_count);
    ATLAS_V2_COUNT(pending_kernel_events);
    ATLAS_V2_COUNT(resting_orders);
    ATLAS_V2_COUNT(pending_feed_packets);
    ATLAS_V2_BYTES(file_bytes);
    ATLAS_V2_BYTES(horizon_ns);
    ATLAS_V2_BYTES(max_delay_ns);
    ATLAS_V2_BYTES(max_jitter_ns);
    ATLAS_V2_BYTES(max_outage_ns);
    ATLAS_V2_BYTES(max_stall_ns);
    ATLAS_V2_BYTES(pending_feed_bytes);
#undef ATLAS_V2_COUNT
#undef ATLAS_V2_BYTES
    for (const auto &channel : j.at("channels")) {
      if (!channel.contains("native"))
        continue;
      const auto &n = channel.at("native");
      // Tag two declares the legacy mode by constant and carries no schema hash; tag
      // three selects the mode explicitly. A V2 mode under a tag-two manifest is
      // rejected rather than accepted by widening the old constant.
      const auto declared = n.value("recovery_mode", std::string("LAB_ALRC_NATIVE_CUT_V1"));
      auto mode = contracts::NativeRecoveryMode::lab_alrc_native_cut_v1;
      if (declared == "LAB_ALRC_NATIVE_CUT_V2") {
        if (configuration_tag < 3)
          fail("RECOVERY_MODE_MISMATCH", "/channels/native/recovery_mode",
               "native recovery mode V2 requires the tag-three owning contract");
        mode = contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
      } else if (declared != "LAB_ALRC_NATIVE_CUT_V1")
        fail("RECOVERY_MODE_MISMATCH", "/channels/native/recovery_mode",
             "unknown native recovery mode");
      std::optional<ContentHash> schema_hash;
      if (n.contains("recovery_schema_sha256"))
        schema_hash = numeric(parse_hash(n.at("recovery_schema_sha256").get<std::string>()),
                              "/channels/native/recovery_schema_sha256");
      data->native.push_back(
          {reg<ChannelId>(channel.at("id")), reg<ChannelId>(n.at("definition_channel_id")),
           reg<ChannelId>(n.at("snapshot_channel_id")), reg<ChannelId>(n.at("source_channel_id")),
           n.at("layout_id"),
           numeric(parse_hash(n.at("layout_sha256").get<std::string>()),
                   "/channels/native/layout_sha256"),
           vector(n.at("instrument_ids"), [](const auto &x) { return id<InstrumentId>(x); }),
           endpoint(n.at("definition_a")), endpoint(n.at("definition_b")),
           endpoint(n.at("snapshot_a")), endpoint(n.at("snapshot_b")),
           counter(n.at("definition_interval_ns")), counter(n.at("snapshot_interval_ns")),
           n.at("max_datagram_bytes"), mode, schema_hash});
    }
    const auto layout_hash =
        data->native.empty() ? sha256("LAB-only registry") : data->native.front().layout_hash;
    auto resolved = contracts::resolve_channel_streams(v.channels, data->native, layout_hash);
    if (!resolved)
      throw Invalid{resolved.error()};
    data->channels = resolved.value();
    v.v2 = data;
  }
  return v;
}
// Validate topology uniqueness, isolated segment/session domains, PRNG assignments and secrets.
void validate_configuration(const RunManifest &v, const Catalog &catalog) {
  if (v.v2) {
    auto selected = contracts::validate_v2_selection(v, catalog);
    if (!selected)
      throw Invalid{selected.error()};
  }
  std::set<SegmentId> segments;
  std::set<EndpointId> endpoints;
  std::set<SessionId> sessions;
  std::set<std::pair<std::string, std::uint16_t>> bindings;
  auto bind = [&](const EndpointBinding &e) {
    if (!endpoints.insert(e.id).second || !bindings.emplace(e.address, e.port).second)
      fail("ENDPOINT_COLLISION", "/topology", "endpoint IDs/address bindings must be unique");
  };
  for (const auto &e : v.segments) {
    if (e.segment.value() < 1 || e.segment.value() > 4 || e.id.value() != e.segment.value() ||
        !segments.insert(e.segment).second || !sessions.insert(e.session).second ||
        e.protocol != Protocol::lab_gateway_v1)
      fail("SEGMENT_MAPPING", "/segments",
           "four independently sequenced segment endpoints required");
    bind(e);
  }
  if (v.broker.segment.value() != 5 || v.broker.id.value() != 5 ||
      v.broker.protocol != Protocol::lab_gateway_v1 || !sessions.insert(v.broker.session).second)
    fail("SEGMENT_MAPPING", "/broker", "broker is an independent endpoint/session");
  bind(v.broker);
  std::set<ChannelId> channels;
  for (const auto &c : v.channels) {
    if (!channels.insert(c.id).second || !segments.contains(c.segment) ||
        c.path_a.segment != c.segment || c.path_b.segment != c.segment ||
        c.recovery.segment != c.segment || c.path_a.protocol != Protocol::udp_unicast ||
        c.path_b.protocol != Protocol::udp_unicast || c.recovery.protocol != Protocol::tcp)
      fail("CHANNEL_BINDING", "/channels", "explicit A/B/recovery binding required");
    bind(c.path_a);
    bind(c.path_b);
    bind(c.recovery);
  }
  bind(v.websocket);
  bind(v.rest);
  bind(v.external_api);
  if (v.websocket.protocol != Protocol::websocket || v.rest.protocol != Protocol::http ||
      (v.external_api.protocol != Protocol::http && v.external_api.protocol != Protocol::https))
    fail("ENDPOINT_PROTOCOL", "/topology", "WS/REST/API protocol mismatch");
  std::set<std::string> names;
  std::set<std::uint64_t> streams, prefixes;
  std::set<ProducerId> producers;
  for (const auto &r : v.streams)
    if (!names.insert(r.name).second || !streams.insert(r.stream).second)
      fail("PRNG_STREAM", "/streams", "independent named streams must be unique");
  for (const auto &p : v.producers)
    if (p.prefix == 0 || !prefixes.insert(p.prefix).second || !producers.insert(p.producer).second)
      fail("PRODUCER_PREFIX", "/producers", "nonzero prefixes and assignments must be run-unique");
  for (auto id : v.capture.expected_health)
    if (!producers.contains(id))
      fail("UNKNOWN_REFERENCE", "/capture/expected_health", "unknown health producer");
  std::set<HostId> hosts;
  std::set<BootId> boots;
  std::set<std::string> roles;
  for (const auto &h : v.hosts)
    if (!hosts.insert(h.host).second || !boots.insert(h.boot).second ||
        !roles.insert(h.role).second)
      fail("HOST_IDENTITY", "/hosts", "execution/market/collector incarnations must be distinct");
  if (!hosts.contains(v.topology.execution_host) || !hosts.contains(v.topology.market_host) ||
      !hosts.contains(v.topology.collector_host) ||
      v.topology.execution_host == v.topology.market_host ||
      v.topology.execution_host == v.topology.collector_host ||
      v.topology.market_host == v.topology.collector_host)
    fail("HOST_IDENTITY", "/topology", "topology must bind three distinct configured hosts");
  for (const auto &host : v.hosts)
    if ((host.role == "EXECUTION" && host.host != v.topology.execution_host) ||
        (host.role == "MARKET" && host.host != v.topology.market_host) ||
        (host.role == "COLLECTOR" && host.host != v.topology.collector_host))
      fail("HOST_IDENTITY", "/topology", "host role and topology identity disagree");
  if (std::set<std::string>(v.parent_restrictions.begin(), v.parent_restrictions.end()).size() != 4)
    fail("CAPABILITY_METADATA", "/parent_restrictions",
         "each declared mandate restriction must be represented once");
  for (const auto &s : v.secret_references)
    if (!s.starts_with("secret://") || s.size() <= 9 || s.find_first_of("?@#\r\n\t ") != s.npos)
      fail("SECRET_REFERENCE", "/secret_references", "only secret references, never credentials");
  const auto &data = catalog.definitions();
  if (data.instruments.size() > v.bounds.instruments || data.recipes.size() > v.bounds.recipes)
    fail("BOUND_EXCEEDED", "/bounds/instruments", "catalog exceeds admitted count");
  for (const auto &i : data.instruments) {
    if (i.legs.size() > v.bounds.strategy_legs ||
        i.flattened_exposure.size() > v.bounds.strategy_legs)
      fail("BOUND_EXCEEDED", "/bounds/strategy_legs", "definition exceeds admitted legs");
    if (!channels.contains(i.layout_channel))
      fail("UNKNOWN_REFERENCE", "/instruments/layout_channel", "unbound definition channel");
  }
  for (const auto &r : data.recipes)
    if (r.local_depth > v.bounds.local_depth || r.sources.size() > v.bounds.primitive_sources)
      fail("BOUND_EXCEEDED", "/bounds/primitive_sources",
           "recipe exceeds admitted source/depth envelope");
  for (const auto &p : data.profiles)
    if (p.native_depth > v.bounds.local_depth || p.display_depth > v.bounds.local_depth ||
        p.implied_levels > v.bounds.mbp_levels || p.spot_levels > v.bounds.mbp_levels ||
        p.futures_link_levels > v.bounds.mbp_levels)
      fail("BOUND_EXCEEDED", "/bounds/local_depth", "profile exceeds admitted depth/levels");
  for (const auto &volume : data.volumes)
    if (volume.bins.size() > v.bounds.schedule_bins)
      fail("BOUND_EXCEEDED", "/bounds/schedule_bins", "volume schedule exceeds admitted bins");
  const auto currency_exists = [&](CurrencyId id) {
    return std::any_of(data.currencies.begin(), data.currencies.end(),
                       [&](const auto &c) { return c.id == id; });
  };
  for (const auto *a : {&v.authoritative, &v.client}) {
    if (!currency_exists(a->futures_cash.unit) || !currency_exists(a->broker_cash.unit) ||
        a->futures_cash.coefficient < 0 || a->broker_cash.coefficient < 0)
      fail("ACCOUNT_BALANCE", "/accounts",
           "explicit nonnegative cash in known currencies required");
    std::set<InstrumentId> seen;
    for (const auto &p : a->positions) {
      const auto *i = catalog.find(p.instrument);
      if (!i || p.domain != i->quantity.domain || !seen.insert(p.instrument).second ||
          (p.domain == QuantityDomain::share_step && p.steps < 0))
        fail("ACCOUNT_POSITION", "/accounts/positions",
             "invalid position identity/unit or fractional short");
    }
  }
  if (v.account_limits.margin_cap.coefficient < 0 || v.account_limits.fee_cap.coefficient < 0 ||
      v.account_limits.gross_cap.coefficient <= 0 ||
      !currency_exists(v.account_limits.margin_cap.unit) ||
      !currency_exists(v.account_limits.fee_cap.unit) ||
      !currency_exists(v.account_limits.gross_cap.unit))
    fail("ACCOUNT_LIMIT", "/account_limits", "invalid explicit cash/margin/gross limits");
}
// Parse one artifact record, preserving the exact-byte hash rather than semantic normalization.
ArtifactReference artifact(const Json &a) {
  return {a.at("role"), a.at("path"), counter(a.at("length"), "/artifacts/length"),
          numeric(parse_hash(a.at("sha256").get<std::string>()), "/artifacts/sha256")};
}
// Load and hash every declared immutable artifact before any typed publication.
std::map<std::string, std::string> artifacts(const Json &descriptor,
                                             const std::filesystem::path &base,
                                             std::vector<ArtifactReference> &references,
                                             std::string &canonical_index) {
  std::map<std::string, std::string> bytes;
  std::set<std::string> paths;
  std::uint64_t total = 0;
  for (const auto &entry : descriptor.at("artifacts")) {
    const auto a = artifact(entry);
    if (bytes.contains(a.role) || !paths.insert(a.path).second)
      fail("DUPLICATE_ARTIFACT", "/artifacts", "duplicate role/path");
    auto content = read(base, a.path);
    if (content.size() != a.length || sha256(content) != a.hash)
      fail("HASH_MISMATCH", "/artifacts/" + a.path, "exact immutable bytes differ");
    total += content.size();
    if (total > 134217728)
      fail("POOL_BUDGET", "/artifacts", "bundle byte envelope exceeded");
    references.push_back(a);
    bytes.emplace(a.role, std::move(content));
  }
  auto sorted = references;
  std::sort(sorted.begin(), sorted.end(),
            [](const auto &a, const auto &b) { return a.path < b.path; });
  Json index = Json::array();
  for (const auto &a : sorted)
    index.push_back(
        {{"path", a.path}, {"length", std::to_string(a.length)}, {"sha256", hash_hex(a.hash)}});
  canonical_index = index.dump();
  return bytes;
}
// Classify one owning artifact's package tag.
//
// Only the owning run manifest, configuration and shared bundle move to tag three;
// imported foundation, catalog, profile and economic artifacts keep their own tags and
// are still validated by their original trusted schema. An unknown future tag refuses
// rather than falling back to tag two.
unsigned owning_tag(const Json &document) {
  const auto version = document.value("schema_version", std::string{});
  if (version == "atlas-contracts/3.0.0")
    return 3;
  if (version == "atlas-contracts/2.0.0")
    return 2;
  return 1;
}
// Find the trusted schema and verify it against the version compiled into this loader.
//
// Tag three has its own foundation root, so each tag binds a different compiled hash.
// A user-supplied replacement with the same identity but different bytes is refused.
Json trusted_schema(const std::map<std::string, std::string> &bytes, unsigned tag = 1) {
  if (!bytes.contains("CONFIG_SCHEMA"))
    fail("MISSING_ARTIFACT", "/artifacts/CONFIG_SCHEMA", "foundation schema required");
  const auto &content = bytes.at("CONFIG_SCHEMA");
  const char *expected =
      tag == 3 ? ATLAS_SCHEMA_V3_HASH : (tag == 2 ? ATLAS_SCHEMA_V2_HASH : ATLAS_SCHEMA_HASH);
  if (hash_hex(sha256(content)) != expected)
    fail("SCHEMA_IDENTITY", "/artifacts/CONFIG_SCHEMA", "schema differs from compiled baseline");
  return parse(content, "/schema");
}
// Verify the native recovery aggregate schema binding of every selected channel.
//
// A mode-V1 channel must bind no schema, which keeps the released legacy behavior
// byte identical. A mode-V2 channel requires the owning artifact set to carry the exact
// aggregate schema bytes under the NATIVE_RECOVERY_SCHEMA role and the binding to name
// those bytes, so a forged mode string or a same-identity replacement schema cannot be
// admitted. Until the role is supplied, V2 admission fails with
// RECOVERY_CONTRACT_UNAVAILABLE rather than silently falling back to V1.
void validate_recovery_schema_binding(const std::map<std::string, std::string> &bytes,
                                      const RunManifest &run) {
  if (!run.v2)
    return;
  bool any_v2 = false;
  for (const auto &binding : run.v2->native)
    if (binding.recovery_mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2)
      any_v2 = true;
  if (!any_v2) {
    // No channel selects V2, so the role must be absent: a legacy manifest cannot
    // reference a contract it does not use.
    if (bytes.contains("NATIVE_RECOVERY_SCHEMA"))
      fail("RECOVERY_MODE_MISMATCH", "/artifacts/NATIVE_RECOVERY_SCHEMA",
           "native recovery schema supplied without any mode V2 channel");
    return;
  }
  if (!bytes.contains("NATIVE_RECOVERY_SCHEMA"))
    fail("RECOVERY_CONTRACT_UNAVAILABLE", "/artifacts/NATIVE_RECOVERY_SCHEMA",
         "native recovery mode V2 requires the aggregate schema artifact");
  const std::string trusted =
#include "native_snapshot_v2_schema.inc"
      ;
  if (bytes.at("NATIVE_RECOVERY_SCHEMA") != trusted + "\n")
    fail("SCHEMA_IDENTITY", "/artifacts/NATIVE_RECOVERY_SCHEMA",
         "native recovery schema differs from compiled baseline");
  const auto supplied = sha256(bytes.at("NATIVE_RECOVERY_SCHEMA"));
  for (const auto &binding : run.v2->native) {
    const bool v2_mode =
        binding.recovery_mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
    if (v2_mode != binding.recovery_schema_hash.has_value())
      fail("RECOVERY_MODE_MISMATCH", "/channels/native/recovery_schema_sha256",
           "schema hash is bound exactly to native recovery mode V2");
    if (v2_mode && *binding.recovery_schema_hash != supplied)
      fail("HASH_MISMATCH", "/channels/native/recovery_schema_sha256",
           "channel binds different native recovery schema bytes");
  }
}
// Bind the source run manifest a shared bundle carries under SOURCE_RUN_MANIFEST.
//
// The native publisher must stamp the admitted source run-manifest hash into every mode-V2
// recovery aggregate, but it is given only the shared bundle. A tag-three bundle therefore
// carries the exact manifest bytes as an artifact, and the publisher reads their hash like
// config_hash/catalog_hash. Whenever any channel selects mode V2 the artifact is required
// (RECOVERY_CONTRACT_UNAVAILABLE otherwise); under mode V1 it is optional. When present:
//   * it must be a tag-three manifest that admits on its own (CONTRACT_ONLY); its own
//     refusal is reported with its path prefixed by /SOURCE_RUN_MANIFEST;
//   * it must describe exactly the run the bundle configures: the manifest document
//     without `kind` and `artifacts` must equal the bundle's CONFIGURATION document
//     without `kind` (run, epochs, lock, every channel and native binding, selection,
//     limits, scenario binding: nothing may differ);
//   * every artifact it references must be the bundle's admitted artifact of that role.
//     CONFIGURATION may be either the bundle's own owning configuration or the imported
//     foundation's. CONFIG_SCHEMA is skipped: it is the manifest's own owning schema,
//     which its loader pins to the compiled tag-three bytes.
// The manifest never references the bundle (the RunManifest artifact enum has no such
// role), so the binding is one-directional and cannot form a hash cycle. The role has no
// meaning below tag three, so a tag-two bundle naming it is refused, not ignored.
void validate_source_run_manifest(const std::map<std::string, std::string> &bytes,
                                  const std::vector<ArtifactReference> &refs,
                                  const std::filesystem::path &base,
                                  const RunManifest &configuration,
                                  const FoundationBundle &foundation, unsigned tag) {
  const char *const where = "/artifacts/SOURCE_RUN_MANIFEST";
  const bool any_v2 = configuration.v2 &&
                      std::any_of(configuration.v2->native.begin(), configuration.v2->native.end(),
                                  [](const auto &binding) {
                                    return binding.recovery_mode ==
                                           contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
                                  });
  if (!bytes.contains("SOURCE_RUN_MANIFEST")) {
    if (any_v2)
      fail("RECOVERY_CONTRACT_UNAVAILABLE", where,
           "native recovery mode V2 requires the admitted source run manifest");
    return;
  }
  if (tag < 3)
    fail("SOURCE_MANIFEST_BINDING", where,
         "the source run-manifest role exists only under atlas-contracts/3.0.0");
  auto document = parse(bytes.at("SOURCE_RUN_MANIFEST"), where);
  if (owning_tag(document) != 3)
    fail("SOURCE_MANIFEST_BINDING", where, "source run manifest must use atlas-contracts/3.0.0");
  const auto ref = std::find_if(refs.begin(), refs.end(),
                                [](const auto &a) { return a.role == "SOURCE_RUN_MANIFEST"; });
  // The manifest's own loader repeats every exact-byte, schema, economics, native and
  // scenario check. Its refusal keeps its code; the path is prefixed so an operator can
  // tell it came from the carried manifest (whose artifact paths are relative to it).
  auto loaded = load_run_manifest(base / ref->path, RunConsumer::contract_only);
  if (!loaded) {
    auto error = loaded.error();
    error.path = "/SOURCE_RUN_MANIFEST" + error.path;
    throw Invalid{error};
  }
  // The manifest loader read the file again; the bytes it admitted must still be the
  // bytes this bundle hashed, or the bundle would vouch for a manifest it never checked.
  if (sha256(read(base, ref->path)) != ref->hash)
    fail("HASH_MISMATCH", where, "source run manifest changed while it was admitted");
  // Exact agreement with the owning configuration. The two documents differ only in
  // `kind` (RUN_MANIFEST vs the configuration kind) and the manifest's artifact list, so
  // any other difference (a channel epoch, endpoint, interval, selection or limit) would
  // let aggregates stamped with this manifest's hash describe a different run.
  auto owning = parse(bytes.at("CONFIGURATION"), "/CONFIGURATION");
  document.erase("kind");
  document.erase("artifacts");
  owning.erase("kind");
  if (document != owning)
    fail("SOURCE_MANIFEST_BINDING", where,
         "source run manifest does not describe the run the bundle configures");
  // Each manifest artifact must be the exact artifact the bundle admitted under that role.
  const auto admitted = [&](const ArtifactReference &wanted) {
    const auto same = [&](const ArtifactReference &a) {
      return a.role == wanted.role && a.hash == wanted.hash && a.length == wanted.length;
    };
    const auto own = std::find_if(refs.begin(), refs.end(),
                                  [&](const auto &a) { return a.role == wanted.role; });
    // A role the bundle itself carries binds to that artifact, except CONFIGURATION, which
    // may also be the imported foundation's (a different, equally admitted file).
    if (own != refs.end() && (same(*own) || wanted.role != "CONFIGURATION"))
      return same(*own);
    return std::any_of(foundation.artifacts.begin(), foundation.artifacts.end(), same);
  };
  for (const auto &artifact : loaded.value().artifacts)
    if (artifact.role != "CONFIG_SCHEMA" && !admitted(artifact))
      fail("SOURCE_MANIFEST_BINDING", where,
           "source run manifest references " + artifact.role + " bytes the bundle did not admit");
}
// Verify v2/v3 native manifest metadata against the retained pinned byte descriptor.
// Acquisition is necessary for audit promotion; declaration alone grants no binary capability.
//
// `tag` is the owning artifact's tag (2 or 3). SHARED_SCHEMA must be the exact compiled
// schema of that tag, which load_shared_bundle also requires, so a tag-three bundle is
// admissible at all. SCENARIO_SCHEMA must be the compiled schema of the scenario format
// the configuration binds (scenario-v1 for atlas-scenario/1, scenario-v2 for /2).
void validate_native_artifacts(const std::map<std::string, std::string> &bytes,
                               const RunManifest &run, unsigned tag) {
  for (const auto *role :
       {"SHARED_SCHEMA", "NATIVE_LAYOUT", "NATIVE_BYTE_LAYOUT", "SCENARIO_SCHEMA", "SCENARIO"})
    if (!bytes.contains(role))
      fail("MISSING_ARTIFACT", std::string("/artifacts/") + role, "v2 immutable artifact required");
  // Each registry is parsed only on the branch that selects it.
  const std::string trusted = tag == 3 ? std::string(
#include "shared_v3_schema.inc"
                                             )
                                       : std::string(
#include "shared_v2_schema.inc"
                                         );
  if (bytes.at("SHARED_SCHEMA") != trusted + "\n")
    fail("SCHEMA_IDENTITY", "/artifacts/SHARED_SCHEMA",
         tag == 3 ? "untrusted v3 schema" : "untrusted v2 schema");
  const char *scenario_schema =
      run.v2->scenario_format == 2 ? ATLAS_SCENARIO_V2_SCHEMA_HASH : ATLAS_SCENARIO_SCHEMA_HASH;
  if (hash_hex(sha256(bytes.at("SCENARIO_SCHEMA"))) != scenario_schema)
    fail("SCHEMA_IDENTITY", "/artifacts/SCENARIO_SCHEMA", "untrusted shared scenario schema");
  const auto &descriptor_bytes = bytes.at("NATIVE_BYTE_LAYOUT");
  if (hash_hex(sha256(descriptor_bytes)) !=
      "7e5b4c7607c3f3f830e6070209463fe7bffaf055311e2f1605e7134fe19f0eff")
    fail("SCHEMA_IDENTITY", "/artifacts/NATIVE_BYTE_LAYOUT",
         "descriptor is not the pinned reviewed input");
  const auto descriptor = parse(descriptor_bytes, "/NATIVE_BYTE_LAYOUT");
  auto validated = validate_shared_json("v2:NativeLayout", bytes.at("NATIVE_LAYOUT"));
  if (!validated)
    throw Invalid{validated.error()};
  const auto layout = parse(validated.value(), "/NATIVE_LAYOUT");
  if (layout.at("byte_layout").at("sha256") != hash_hex(sha256(descriptor_bytes)) ||
      layout.at("byte_layout").at("length") != std::to_string(descriptor_bytes.size()))
    fail("HASH_MISMATCH", "/NATIVE_LAYOUT/byte_layout", "descriptor binding mismatch");
  if (layout.at("source").at("sha256") != descriptor.at("source").at("sha256") ||
      layout.at("source").at("length") !=
          std::to_string(descriptor.at("source").at("length").get<std::uint64_t>()))
    fail("HASH_MISMATCH", "/NATIVE_LAYOUT/source",
         "recorded source identity differs from pinned descriptor");
  if (layout.at("audited").get<bool>() ||
      layout.at("source").at("retrieval_status") != "NOT_ACQUIRED" ||
      layout.at("publisher").at("state") == "TESTED") {
    if (!bytes.contains("NATIVE_SCHEMA_SOURCE") ||
        sha256(bytes.at("NATIVE_SCHEMA_SOURCE")) !=
            numeric(parse_hash(layout.at("source").at("sha256").get<std::string>()),
                    "/NATIVE_LAYOUT/source/sha256") ||
        std::to_string(bytes.at("NATIVE_SCHEMA_SOURCE").size()) !=
            layout.at("source").at("length").get<std::string>())
      fail("NATIVE_SOURCE_UNVERIFIED", "/NATIVE_LAYOUT/source",
           "verified retained XML required before promotion");
  }
  std::set<unsigned> templates;
  for (const auto &entry : layout.at("layouts")) {
    const auto template_id = entry.at("template_id").get<unsigned>();
    if (!templates.insert(template_id).second)
      fail("DUPLICATE_ID", "/NATIVE_LAYOUT/layouts", "duplicate template");
    const auto &pinned = descriptor.at("messages").at(std::to_string(template_id));
    if (entry.at("block_length") != pinned.at("block_length") ||
        entry.at("groups").size() != pinned.at("groups").size())
      fail("NATIVE_LAYOUT_MISMATCH", "/NATIVE_LAYOUT/layouts", "root/group layout differs");
    const auto fields = [&](const Json &actual, const Json &source, const std::string &path) {
      if (actual.size() != source.size())
        fail("NATIVE_LAYOUT_MISMATCH", path, "field inventory differs");
      for (std::size_t n = 0; n < source.size(); ++n) {
        const auto &a = actual.at(n);
        const auto &b = source.at(n);
        if (a.at("name") != b.at("name") || a.at("offset") != b.at("offset") ||
            a.at("primitive") != b.at("type") || a.at("length") != b.at("length") ||
            a.contains("null") != b.contains("null") ||
            a.contains("exponent") != b.contains("exponent") ||
            (a.contains("null") && a.at("null") != b.at("null").dump()) ||
            (a.contains("exponent") && a.at("exponent") != b.at("exponent")))
          fail("NATIVE_LAYOUT_MISMATCH", path + "/" + std::to_string(n),
               "field offset/type/width/null/exponent differs");
      }
    };
    const auto coverage = [&](const Json &fields_value, const Json &padding, std::size_t block) {
      std::vector<bool> occupied(block, false);
      const std::map<std::string, std::size_t> widths = {
          {"char", 1},  {"int8", 1},   {"uint8", 1}, {"int16", 2}, {"uint16", 2},
          {"int32", 4}, {"uint32", 4}, {"int64", 8}, {"uint64", 8}};
      const auto mark = [&](std::size_t offset, std::size_t length) {
        if (offset > block || length > block - offset)
          fail("NATIVE_LAYOUT_MISMATCH", "/NATIVE_LAYOUT/layouts/padding",
               "field/padding exceeds block");
        for (std::size_t n = offset; n < offset + length; ++n) {
          if (occupied[n])
            fail("NATIVE_LAYOUT_MISMATCH", "/NATIVE_LAYOUT/layouts/padding", "overlapping bytes");
          occupied[n] = true;
        }
      };
      for (const auto &field : fields_value)
        mark(field.at("offset").get<std::size_t>(),
             widths.at(field.at("primitive")) * field.at("length").get<std::size_t>());
      for (const auto &interval : padding)
        mark(interval.at("offset").get<std::size_t>(), interval.at("length").get<std::size_t>());
      if (std::find(occupied.begin(), occupied.end(), false) != occupied.end())
        fail("NATIVE_LAYOUT_MISMATCH", "/NATIVE_LAYOUT/layouts/padding", "unaccounted bytes");
    };
    fields(entry.at("fields"), pinned.at("fields"), "/NATIVE_LAYOUT/layouts/fields");
    coverage(entry.at("fields"), entry.at("padding"), entry.at("block_length").get<std::size_t>());
    for (std::size_t n = 0; n < entry.at("groups").size(); ++n) {
      const auto &g = entry.at("groups").at(n);
      const auto &p = pinned.at("groups").at(n);
      if (g.at("name") != p.at("name") || g.at("entry_block_length") != p.at("block_length") ||
          g.at("count_offset") != p.at("count_offset"))
        fail("NATIVE_LAYOUT_MISMATCH", "/NATIVE_LAYOUT/layouts/groups",
             "group order/dimensions differ");
      fields(g.at("fields"), p.at("fields"), "/NATIVE_LAYOUT/layouts/groups/fields");
      coverage(g.at("fields"), g.at("padding"), g.at("entry_block_length").get<std::size_t>());
    }
  }
  for (const auto &binding : run.v2->native)
    if (binding.layout_hash != sha256(bytes.at("NATIVE_LAYOUT")))
      fail("HASH_MISMATCH", "/channels/native/layout_sha256", "channel binds a different layout");
}
} // namespace
// Load a full contract-only fixture bundle; no object escapes until every check succeeds.
Result<std::shared_ptr<const FoundationBundle>, ValidationError>
load_foundation_bundle(const std::filesystem::path &path) {
  try {
    const auto base = std::filesystem::canonical(
        path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path());
    const auto descriptor = parse(read(base, path.filename().string()), "/bundle");
    if (!descriptor.is_object() || !descriptor.contains("artifacts") ||
        !descriptor.at("artifacts").is_array() || descriptor.at("artifacts").size() > 32)
      fail("SCHEMA_TYPE", "/artifacts", "bounded artifact array required");
    std::vector<ArtifactReference> refs;
    std::string index;
    const auto bytes = artifacts(descriptor, base, refs, index);
    // A foundation bundle's own tag selects its trusted root. Classifying it as a tag
    // rather than a boolean keeps tag three distinguishable from tag two, which a
    // bool-to-unsigned conversion would silently collapse.
    const auto rules = trusted_schema(bytes, owning_tag(descriptor));
    schema(descriptor, rules.at("$defs").at("bundle"), rules, "");
    if (hash_hex(sha256(index)) != descriptor.at("root").get<std::string>())
      fail("BUNDLE_ROOT", "/root", "deterministic artifact index root differs");
    const std::vector<std::pair<std::string, std::string>> roles = {
        {"CATALOG", "catalog"},
        {"PROFILES", "profiles"},
        {"EVIDENCE", "evidence"},
        {"RULES", "rules"},
        {"CALENDARS", "calendars"},
        {"FEES_MARGIN", "fees_margin"},
        {"HOLDINGS_SCENARIOS", "holdings_scenarios"},
        {"VOLUME_PROFILES", "volume_profiles"},
        {"FIXTURES", "fixtures"},
        {"WORKLOAD", "workload"},
        {"FAULT_SCRIPT", "fault_script"},
        {"CONFIGURATION", "configuration"}};
    std::map<std::string, Json> files;
    for (const auto &[role, name] : roles) {
      if (!bytes.contains(role))
        fail("MISSING_ARTIFACT", "/artifacts/" + role, "required foundation registry");
      auto document = parse(bytes.at(role), "/" + role);
      schema(document, rules.at("$defs").at(name), rules, "");
      files.emplace(role, std::move(document));
    }
    if (!bytes.contains("BUILD_LOCK"))
      fail("MISSING_ARTIFACT", "/artifacts/BUILD_LOCK", "dependency lock required");
    auto configuration = manifest(files.at("CONFIGURATION"));
    if (configuration.qualification != QualificationMode::correctness_only)
      fail("CONTRACT_ONLY", "/qualification", "foundation fixtures cannot open a trading run");
    if (configuration.software.lock != sha256(bytes.at("BUILD_LOCK")))
      fail("HASH_MISMATCH", "/software/lock_hash",
           "configuration does not bind actual dependency lock");
    for (const auto &[role, content] : bytes)
      if (content.size() > configuration.bounds.config_bytes)
        fail("FILE_SIZE_LIMIT", "/bounds/config_bytes",
             "artifact " + role + " exceeds admitted file bytes");
    // Only the documented JSON definition representation is available in 1A.
    // Check its exact compact byte size plus the master-defined 44-byte frame header;
    // no native C++ sizeof or guessed 1B binary body size is used as a codec contract.
    for (const auto &definition : files.at("CATALOG").at("instruments"))
      if (definition.dump().size() + 44U > configuration.bounds.frame_bytes)
        fail("BOUND_EXCEEDED", "/bounds/frame_bytes",
             "contract-only JSON definition exceeds admitted frame envelope");
    auto created = Catalog::create(catalog(files));
    if (!created)
      return Result<std::shared_ptr<const FoundationBundle>, ValidationError>::failure(
          created.error());
    const auto declared_margin_cap = money(files.at("FEES_MARGIN").at("margin_cap"));
    if (configuration.account_limits.margin_cap.unit != declared_margin_cap.unit ||
        configuration.account_limits.margin_cap.coefficient > declared_margin_cap.coefficient ||
        declared_margin_cap.coefficient < 0)
      fail("ACCOUNT_LIMIT", "/account_limits/margin_cap",
           "configured account margin exceeds reviewed fee/margin fixture cap");
    validate_configuration(configuration, *created.value());
    configuration.artifacts = refs;
    return std::shared_ptr<const FoundationBundle>(new FoundationBundle{
        created.value(), std::move(configuration), std::move(refs), sha256(index), index});
  } catch (const Invalid &e) {
    return Result<std::shared_ptr<const FoundationBundle>, ValidationError>::failure(e.error);
  } catch (const std::filesystem::filesystem_error &) {
    return Result<std::shared_ptr<const FoundationBundle>, ValidationError>::failure(
        {"FILE_IO", "/bundle", "bundle path unavailable"});
  } catch (const Json::exception &) {
    return Result<std::shared_ptr<const FoundationBundle>, ValidationError>::failure(
        {"SCHEMA_TYPE", "/bundle", "malformed typed configuration"});
  }
}
// Validate a named shared-contract representation using trusted compiled schema data.
// Parsing, schema and exact numeric checks finish before canonical JSON is returned.
Result<std::string, ValidationError> validate_shared_json(std::string_view kind,
                                                          std::string_view bytes) {
  try {
    if (bytes.size() > 33554432)
      fail("FILE_SIZE_LIMIT", "/shared", "shared aggregate exceeds 32 MiB");
    // An explicit prefix selects the trusted registry; there is no implicit fallback
    // from a newer tag to an older schema, and no network `$ref` is ever fetched.
    const bool native = kind.starts_with("native:");
    const bool receiver = kind.starts_with("receiver:");
    const bool journal = kind.starts_with("mdjournal:");
    const bool v3 = kind.starts_with("v3:");
    const bool v2 = kind.starts_with("v2:");
    if (native)
      kind.remove_prefix(std::string_view("native:").size());
    else if (receiver)
      kind.remove_prefix(std::string_view("receiver:").size());
    else if (journal)
      kind.remove_prefix(std::string_view("mdjournal:").size());
    else if (v3 || v2)
      kind.remove_prefix(3);
    // Each registry is parsed only on the branch that selects it, so an unrelated
    // registry is never built for a request that cannot use it.
    Json rules;
    if (native)
      rules = Json::parse(
#include "native_snapshot_v2_schema.inc"
      );
    else if (receiver)
      rules = Json::parse(
#include "receiver_schema.inc"
      );
    else if (journal)
      rules = Json::parse(
#include "receiver_journal_schema.inc"
      );
    else if (v3)
      rules = Json::parse(
#include "shared_v3_schema.inc"
      );
    else if (v2)
      rules = Json::parse(
#include "shared_v2_schema.inc"
      );
    else
      rules = Json::parse(
#include "shared_schema.inc"
      );
    if (!rules.at("$defs").contains(std::string(kind)))
      fail("SCHEMA_REFERENCE", "/shared", "unknown shared schema");
    auto value = parse(bytes, "/shared");
    if (v2 && kind == "AccountRecovery" && value.is_object() &&
        value.value("account_scope", "") == "FUTURES" && value.contains("executions") &&
        value.at("executions").is_array())
      for (const auto &entry : value.at("executions"))
        for (const auto *field : {"original_group", "active_group"})
          if (entry.contains(field) && entry.at(field).is_object() &&
              entry.at(field).contains("group")) {
            const auto &group = entry.at(field).at("group");
            if (group.contains("settlements") && group.at("settlements").is_array() &&
                !group.at("settlements").empty())
              fail("SETTLEMENT_POLICY_MISMATCH", "/executions/settlements",
                   "fees-only futures executions require empty settlement vectors");
          }
    schema(value, rules.at("$defs").at(std::string(kind)), rules, "");
    return value.dump();
  } catch (const Invalid &e) {
    return Result<std::string, ValidationError>::failure(e.error);
  } catch (const Json::exception &) {
    return Result<std::string, ValidationError>::failure(
        {"SCHEMA_TYPE", "/shared", "malformed shared document"});
  }
}
// Load all immutable 1B artifacts and the unchanged nested 1A foundation atomically.
Result<std::shared_ptr<const SharedContractBundle>, ValidationError>
load_shared_bundle(const std::filesystem::path &path) {
  try {
    const auto base = std::filesystem::canonical(
        path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path());
    const auto content = read(base, path.filename().string());
    const auto tag = owning_tag(parse(content, "/bundle"));
    const char *bundle_kind =
        tag == 3 ? "v3:SharedBundle" : (tag == 2 ? "v2:SharedBundle" : "SharedBundle");
    auto checked = validate_shared_json(bundle_kind, content);
    if (!checked)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          checked.error());
    const auto j = parse(content, "/bundle");
    std::vector<ArtifactReference> refs;
    std::string index;
    const auto bytes = artifacts(j, base, refs, index);
    if (hash_hex(sha256(index)) != j.at("root").get<std::string>())
      fail("BUNDLE_ROOT", "/root", "shared index root differs");
    for (const auto *role :
         {"FOUNDATION_BUNDLE", "SHARED_SCHEMA", "LAB_SCHEMA", "NATIVE_LAYOUT", "OPENAPI",
          "DOMAIN_REGISTRY", "ANALYTICS_SCHEMA", "API_EXAMPLES", "OBSERVABILITY_FIXTURES",
          "GOLDEN_VECTORS", "LIMITS", "CONFIGURATION", "CLOCK_REGISTRY"})
      if (!bytes.contains(role))
        fail("MISSING_ARTIFACT", std::string("/artifacts/") + role, "required shared artifact");
    // The bundle's own SHARED_SCHEMA artifact must be the exact compiled bytes of the
    // schema its tag names. A same-identity replacement cannot relax constraints.
    const std::string trusted = tag == 3 ? std::string(
#include "shared_v3_schema.inc"
                                               ) +
                                               "\n"
                                         : (tag == 2 ? std::string(
#include "shared_v2_schema.inc"
                                                           ) +
                                                           "\n"
                                                     : std::string(
#include "shared_schema.inc"
                                                           ));
    if (bytes.at("SHARED_SCHEMA") != trusted)
      fail("SCHEMA_IDENTITY", "/artifacts/SHARED_SCHEMA",
           "shared schema differs from compiled baseline");
    const std::string expected_lab = ATLAS_LAB_HASH;
    if (hash_hex(sha256(bytes.at("LAB_SCHEMA"))) != expected_lab)
      fail("SCHEMA_IDENTITY", "/artifacts/LAB_SCHEMA",
           "wire registry differs from compiled baseline");
    auto native = validate_shared_json(tag >= 2 ? "v2:NativeLayout" : "NativeLayout",
                                       bytes.at("NATIVE_LAYOUT"));
    if (!native)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          native.error());
    auto limits = validate_shared_json("PoolLimits", bytes.at("LIMITS"));
    if (!limits)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          limits.error());
    auto l = parse(limits.value(), "/limits");
    if (l != j.at("limits"))
      fail("LIMIT_BINDING", "/limits", "descriptor and immutable pool limits differ");
    if (counter(l.at("admitted_recovery_bytes"), "/limits") >
            counter(l.at("snapshot_bytes"), "/limits") ||
        l.at("admitted_recovery_chunks").get<unsigned>() > l.at("snapshot_chunks").get<unsigned>())
      fail("RECOVERY_BOUND", "/limits", "admitted state cannot fit snapshot horizon");
    const auto foundation_path = j.at("foundation_path").get<std::string>();
    if (!std::any_of(refs.begin(), refs.end(), [&](const auto &a) {
          return a.role == "FOUNDATION_BUNDLE" && a.path == foundation_path;
        }))
      fail("FOUNDATION_BINDING", "/foundation_path", "foundation descriptor must be hash bound");
    // read() applies the same symlink/traversal/file constraints as every artifact.
    (void)read(base, foundation_path);
    auto foundation = load_foundation_bundle(base / foundation_path);
    if (!foundation)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          foundation.error());
    if (hash_hex(foundation.value()->root) != j.at("foundation_root").get<std::string>())
      fail("FOUNDATION_BINDING", "/foundation_root", "wrong foundation economics");
    const char *configuration_kind =
        tag == 3 ? "v3:configuration" : (tag == 2 ? "v2:configuration" : "configuration");
    auto config_checked = validate_shared_json(configuration_kind, bytes.at("CONFIGURATION"));
    if (!config_checked)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          config_checked.error());
    auto configuration = manifest(parse(config_checked.value(), "/CONFIGURATION"));
    validate_configuration(configuration, *foundation.value()->catalog);
    if (configuration.run != foundation.value()->configuration.run ||
        configuration.epoch != foundation.value()->configuration.epoch ||
        configuration.software.lock != foundation.value()->configuration.software.lock)
      fail("CONFIGURATION_BINDING", "/CONFIGURATION",
           "shared configuration must bind imported run and build lock");
    if (configuration.transport.safety_keys != 1024 || configuration.transport.trace_queue != 16384)
      fail("CAPACITY_BINDING", "/CONFIGURATION/transport",
           "1B API safety and per-producer trace defaults required for this fixture");
    auto clock_checked = validate_shared_json("ClockRegistry", bytes.at("CLOCK_REGISTRY"));
    if (!clock_checked)
      return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
          clock_checked.error());
    const auto clocks = parse(clock_checked.value(), "/CLOCK_REGISTRY");
    if (clocks.at("run_id").get<std::string>() != configuration.run.hex())
      fail("CLOCK_BINDING", "/CLOCK_REGISTRY/run_id", "wrong clock registry run");
    for (const auto &clock : clocks.at("local_clocks")) {
      const auto known = std::find_if(
          configuration.hosts.begin(), configuration.hosts.end(), [&](const auto &host) {
            return clock.at("host_id").get<std::string>() == host.host.hex() &&
                   clock.at("boot_id").get<std::string>() == host.boot.hex() &&
                   clock.at("initial_epoch").get<std::string>() ==
                       std::to_string(host.clock.value());
          });
      if (known == configuration.hosts.end())
        fail("CLOCK_BINDING", "/CLOCK_REGISTRY/local_clocks", "unknown host/boot/initial epoch");
    }
    configuration.artifacts = refs;
    if (tag >= 2) {
      validate_native_artifacts(bytes, configuration, tag);
      for (const auto *role : {"NATIVE_BYTE_LAYOUT", "SCENARIO_SCHEMA", "SCENARIO"})
        if (!bytes.contains(role))
          fail("MISSING_ARTIFACT", std::string("/artifacts/") + role,
               "v2 runtime binding required");
      if (hash_hex(sha256(bytes.at("NATIVE_BYTE_LAYOUT"))) !=
          "7e5b4c7607c3f3f830e6070209463fe7bffaf055311e2f1605e7134fe19f0eff")
        fail("SCHEMA_IDENTITY", "/artifacts/NATIVE_BYTE_LAYOUT", "unreviewed native descriptor");
      const auto layout = parse(native.value(), "/NATIVE_LAYOUT");
      auto admitted = std::make_shared<contracts::V2RunConfiguration>(*configuration.v2);
      admitted->admitted_recovery_bytes = static_cast<std::size_t>(
          counter(l.at("admitted_recovery_bytes"), "/limits/admitted_recovery_bytes"));
      admitted->native_audited = layout.at("audited").get<bool>();
      admitted->publisher_tested = layout.at("publisher").at("state") == "TESTED";
      for (const auto &mapping : clocks.at("mappings"))
        if (mapping.at("monotonic").at("clock_id") == admitted->source_clock_id &&
            mapping.at("monotonic").at("value_ns") == "0" &&
            mapping.at("realtime").at("domain") == "UTC_REALTIME") {
          if (admitted->native_utc_origin)
            fail("CLOCK_BINDING", "/CLOCK_REGISTRY/mappings", "ambiguous native origin");
          admitted->native_utc_origin = counter(mapping.at("realtime").at("value_ns"),
                                                "/CLOCK_REGISTRY/mappings/realtime/value_ns");
        }
      configuration.v2 = admitted;
      const auto byte_ref = layout.at("byte_layout");
      if (hash_hex(sha256(bytes.at("NATIVE_BYTE_LAYOUT"))) !=
              byte_ref.at("sha256").get<std::string>() ||
          std::to_string(bytes.at("NATIVE_BYTE_LAYOUT").size()) !=
              byte_ref.at("length").get<std::string>())
        fail("HASH_MISMATCH", "/NATIVE_LAYOUT/byte_layout", "layout descriptor binding mismatch");
      if (layout.at("audited").get<bool>() || layout.at("publisher").at("state") == "TESTED") {
        if (!bytes.contains("NATIVE_SCHEMA_SOURCE") ||
            sha256(bytes.at("NATIVE_SCHEMA_SOURCE")) !=
                numeric(parse_hash(layout.at("source").at("sha256").get<std::string>()),
                        "/NATIVE_LAYOUT/source/sha256") ||
            std::to_string(bytes.at("NATIVE_SCHEMA_SOURCE").size()) !=
                layout.at("source").at("length").get<std::string>())
          fail("NATIVE_SOURCE_UNVERIFIED", "/NATIVE_LAYOUT/source",
               "audited capability requires exact retained source");
      }
      for (const auto &binding : configuration.v2->native)
        if (binding.layout_hash != sha256(bytes.at("NATIVE_LAYOUT")))
          fail("HASH_MISMATCH", "/channels/native/layout_sha256",
               "channel binds a different native manifest");
      // Whenever any channel selects native recovery mode V2, the owning artifact set
      // must carry the exact aggregate schema under its own v3 role and every V2
      // binding must name those bytes. The role exists only in the v3 vocabulary, so a
      // tag-two bundle cannot reference it at all.
      validate_recovery_schema_binding(bytes, configuration);
      // The publisher reads the admitted run-manifest hash from the bundle's
      // SOURCE_RUN_MANIFEST artifact, required whenever any channel selects mode V2.
      validate_source_run_manifest(bytes, refs, base, configuration, *foundation.value(), tag);
      const auto scenario_ref = std::find_if(refs.begin(), refs.end(),
                                             [](const auto &a) { return a.role == "SCENARIO"; });
      contracts::ScenarioSupport support;
      support.metadata_only = true;
      support.instruments = configuration.v2->instruments;
      support.streams = configuration.v2->channels;
      for (const auto &e : configuration.segments)
        support.endpoints.push_back(e.id);
      support.endpoints.push_back(configuration.broker.id);
      auto scenario = contracts::load_scenario_artifact(
          base / scenario_ref->path, *foundation.value()->catalog, configuration, support);
      if (!scenario)
        return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
            scenario.error());
    }
    return std::shared_ptr<const SharedContractBundle>(new SharedContractBundle{
        foundation.value(), std::move(configuration), std::move(refs), sha256(index)});
  } catch (const Invalid &e) {
    return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(e.error);
  } catch (const Json::exception &) {
    return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
        {"SCHEMA_TYPE", "/bundle", "malformed shared bundle"});
  } catch (const std::filesystem::filesystem_error &) {
    return Result<std::shared_ptr<const SharedContractBundle>, ValidationError>::failure(
        {"FILE_IO", "/bundle", "shared bundle unavailable"});
  }
}
// Full manifests must bind all eventual schemas; absence is never a blank/default hash.
static Result<RunManifest, ValidationError>
load_run_manifest_impl(const std::filesystem::path &path, RunConsumer consumer,
                       const CompiledRunCapabilities *compiled) {
  try {
    const auto base = std::filesystem::canonical(
        path.parent_path().empty() ? std::filesystem::path(".") : path.parent_path());
    const auto j = parse(read(base, path.filename().string()), "/manifest");
    if (!j.is_object() || !j.contains("artifacts") || !j.at("artifacts").is_array() ||
        j.at("artifacts").size() > 32)
      fail("MISSING_FIELD", "/artifacts", "full immutable artifact references required");
    std::vector<ArtifactReference> refs;
    std::string index;
    const auto bytes = artifacts(j, base, refs, index);
    const auto tag = owning_tag(j);
    const auto rules = trusted_schema(bytes, tag);
    schema(j, rules.at("$defs").at(tag >= 2 ? "RunManifest" : "run_manifest"), rules, "");
    if (tag >= 2)
      for (const auto *role :
           {"SHARED_SCHEMA", "NATIVE_BYTE_LAYOUT", "SCENARIO_SCHEMA", "SCENARIO"})
        if (!bytes.contains(role))
          fail("MISSING_ARTIFACT", std::string("/artifacts/") + role,
               "runtime artifact required by this owning tag");
    for (const auto *role : {"CATALOG", "PROFILES", "EVIDENCE", "RULES", "CALENDARS", "FEES_MARGIN",
                             "HOLDINGS_SCENARIOS", "VOLUME_PROFILES", "FIXTURES", "WORKLOAD",
                             "FAULT_SCRIPT", "BUILD_LOCK", "NATIVE_LAYOUT", "LAB_SCHEMA"})
      if (!bytes.contains(role))
        fail("MISSING_ARTIFACT", std::string("/artifacts/") + role,
             "required immutable trading-run artifact");
    if (hash_hex(sha256(bytes.at("LAB_SCHEMA"))) != ATLAS_LAB_HASH)
      fail("SCHEMA_IDENTITY", "/artifacts/LAB_SCHEMA",
           "wire registry differs from compiled baseline");
    auto native = validate_shared_json(tag >= 2 ? "v2:NativeLayout" : "NativeLayout",
                                       bytes.at("NATIVE_LAYOUT"));
    if (!native)
      return Result<RunManifest, ValidationError>::failure(native.error());
    // Validate the imported economics and manifest before refusing unavailable runtime
    // capabilities. A schema-complete foundation cannot enable DECLARED decoders.
    std::map<std::string, Json> files;
    for (const auto &[role, name] : std::vector<std::pair<std::string, std::string>>{
             {"CATALOG", "catalog"},
             {"PROFILES", "profiles"},
             {"EVIDENCE", "evidence"},
             {"RULES", "rules"},
             {"CALENDARS", "calendars"},
             {"FEES_MARGIN", "fees_margin"},
             {"HOLDINGS_SCENARIOS", "holdings_scenarios"},
             {"VOLUME_PROFILES", "volume_profiles"}}) {
      auto document = parse(bytes.at(role), "/" + role);
      schema(document, rules.at("$defs").at(name), rules, "");
      files.emplace(role, std::move(document));
    }
    auto created = Catalog::create(catalog(files));
    if (!created)
      return Result<RunManifest, ValidationError>::failure(created.error());
    auto configuration = manifest(j);
    validate_configuration(configuration, *created.value());
    if (configuration.software.lock != sha256(bytes.at("BUILD_LOCK")))
      fail("HASH_MISMATCH", "/software/lock_hash", "wrong build lock");
    configuration.artifacts = refs;
    if (tag >= 2) {
      validate_native_artifacts(bytes, configuration, tag);
      validate_recovery_schema_binding(bytes, configuration);
    }
    if (tag >= 2 && (consumer == RunConsumer::contract_only || compiled)) {
      auto admitted = std::make_shared<contracts::V2RunConfiguration>(*configuration.v2);
      const auto native_layout = parse(bytes.at("NATIVE_LAYOUT"), "/NATIVE_LAYOUT");
      admitted->native_audited = native_layout.at("audited").get<bool>();
      admitted->publisher_tested = compiled && compiled->native_publisher_tested &&
                                   native_layout.at("publisher").at("state") == "TESTED";
      const auto clock_check = validate_shared_json("ClockRegistry", bytes.at("CLOCK_REGISTRY"));
      if (!clock_check)
        return Result<RunManifest, ValidationError>::failure(clock_check.error());
      const auto clocks = parse(clock_check.value(), "/CLOCK_REGISTRY");
      if (clocks.at("run_id") != configuration.run.hex())
        fail("CLOCK_BINDING", "/CLOCK_REGISTRY/run_id", "wrong run identity");
      if (std::none_of(clocks.at("source_clocks").begin(), clocks.at("source_clocks").end(),
                       [&](const auto &clock) {
                         return clock.at("source_clock_id") == admitted->source_clock_id;
                       }))
        fail("CLOCK_BINDING", "/scenario_binding/source_clock_id", "clock not registered");
      for (const auto &mapping : clocks.at("mappings"))
        if (mapping.at("monotonic").at("clock_id") == admitted->source_clock_id &&
            mapping.at("monotonic").at("value_ns") == "0" &&
            mapping.at("realtime").at("domain") == "UTC_REALTIME") {
          if (admitted->native_utc_origin)
            fail("CLOCK_BINDING", "/CLOCK_REGISTRY/mappings", "ambiguous UTC origin");
          admitted->native_utc_origin = counter(mapping.at("realtime").at("value_ns"),
                                                "/CLOCK_REGISTRY/mappings/realtime/value_ns");
        }
      configuration.v2 = admitted;
      if (consumer != RunConsumer::contract_only) {
        const bool publisher = consumer == RunConsumer::simulator_publisher;
        if (!(publisher ? compiled->simulator_publisher_tested : compiled->engine_trading_tested))
          fail(publisher ? "PUBLISHER_CAPABILITY_UNAVAILABLE" : "TRADING_CAPABILITY_UNAVAILABLE",
               "/capabilities", "selected binary service is untested");
        for (const auto id : configuration.v2->instruments)
          if (std::find(compiled->instruments.begin(), compiled->instruments.end(), id) ==
              compiled->instruments.end())
            fail("UNSUPPORTED_CAPABILITY", "/selection/instrument_ids",
                 "selected definition is not supported by this binary");
        for (const auto id : configuration.v2->profiles)
          if (std::find(compiled->profiles.begin(), compiled->profiles.end(), id) ==
              compiled->profiles.end())
            fail("UNSUPPORTED_CAPABILITY", "/selection/profile_ids",
                 "selected profile is not supported by this binary");
        std::vector<ChannelId> native_selected;
        for (const auto &binding : configuration.v2->native)
          for (const auto id : {binding.incremental, binding.definition, binding.snapshot})
            if (std::find(configuration.v2->publication_channels.begin(),
                          configuration.v2->publication_channels.end(),
                          id) != configuration.v2->publication_channels.end())
              native_selected.push_back(id);
        if (!native_selected.empty()) {
          const auto layout = parse(bytes.at("NATIVE_LAYOUT"), "/NATIVE_LAYOUT");
          contracts::NativeReadiness readiness{layout.at("audited").get<bool>(),
                                               compiled->native_publisher_tested &&
                                                   layout.at("publisher").at("state") == "TESTED",
                                               compiled->engine_native_decoder_tested,
                                               native_selected, configuration.v2->engine_channels};
          const auto selected = contracts::validate_native_readiness(
              configuration.v2->channels, readiness,
              publisher ? contracts::ConsumerRole::simulator_publisher
                        : contracts::ConsumerRole::engine_trading);
          if (!selected)
            return Result<RunManifest, ValidationError>::failure(selected.error());
        }
      }
      const auto scenario_ref = std::find_if(refs.begin(), refs.end(),
                                             [](const auto &a) { return a.role == "SCENARIO"; });
      contracts::ScenarioSupport support;
      support.metadata_only = consumer == RunConsumer::contract_only;
      support.live_transport = compiled && compiled->live_scenario_faults_tested;
      support.instruments = configuration.v2->instruments;
      support.streams = configuration.v2->channels;
      for (const auto &e : configuration.segments)
        support.endpoints.push_back(e.id);
      support.endpoints.push_back(configuration.broker.id);
      auto scenario = contracts::load_scenario_artifact(base / scenario_ref->path, *created.value(),
                                                        configuration, support);
      if (!scenario)
        return Result<RunManifest, ValidationError>::failure(scenario.error());
      return configuration;
    }
    fail(consumer == RunConsumer::simulator_publisher ? "PUBLISHER_CAPABILITY_UNAVAILABLE"
                                                      : "TRADING_CAPABILITY_UNAVAILABLE",
         "/capabilities",
         "consumer runtime capability requires its own implementation and qualification evidence");
  } catch (const Invalid &e) {
    return Result<RunManifest, ValidationError>::failure(e.error);
  } catch (const std::filesystem::filesystem_error &) {
    return Result<RunManifest, ValidationError>::failure(
        {"FILE_IO", "/manifest", "manifest path unavailable"});
  } catch (const Json::exception &) {
    return Result<RunManifest, ValidationError>::failure(
        {"SCHEMA_TYPE", "/manifest", "malformed manifest"});
  }
}
// Preserve conservative default readiness for every legacy/no-capability caller.
Result<RunManifest, ValidationError> load_run_manifest(const std::filesystem::path &path,
                                                       RunConsumer consumer) {
  return load_run_manifest_impl(path, consumer, nullptr);
}
// Explicit binary support cannot bypass source audit, selection or scenario admission.
Result<RunManifest, ValidationError>
load_run_manifest(const std::filesystem::path &path, RunConsumer consumer,
                  const CompiledRunCapabilities &capabilities) {
  return load_run_manifest_impl(path, consumer, &capabilities);
}
// Restricted semantic identity demonstration: known financial string fields normalize,
// while original semantic headers and opaque/client strings retain their exact meaning.
Result<std::string, ValidationError> canonical_semantic_json(std::string_view bytes) {
  try {
    if (bytes.size() > 65536)
      fail("FILE_SIZE_LIMIT", "/semantic", "semantic example exceeds 64 KiB");
    auto value = parse(bytes, "/semantic");
    const std::set<std::string> decimal_fields = {"quantity",
                                                  "price",
                                                  "amount",
                                                  "max_fee_usd",
                                                  "max_simulated_margin_usd",
                                                  "max_participation",
                                                  "max_terminal_residual",
                                                  "max_wave_progress"};
    std::function<void(Json &, const std::string &, bool)> normalize =
        [&](Json &j, const std::string &key, bool headers) {
          if (j.is_object()) {
            for (auto it = j.begin(); it != j.end(); ++it)
              normalize(it.value(), it.key(), headers || it.key() == "headers");
          } else if (j.is_array())
            for (auto &entry : j)
              normalize(entry, key, headers);
          else if (!headers && decimal_fields.contains(key)) {
            if (!j.is_string())
              fail("SCHEMA_TYPE", "/" + key, "decimal string required");
            auto number = numeric(parse_decimal(j.get<std::string>(), 8), "/" + key);
            j = numeric(format_decimal(number, 8), "/" + key);
          }
        };
    normalize(value, "", false);
    return value.dump();
  } catch (const Invalid &e) {
    return Result<std::string, ValidationError>::failure(e.error);
  }
}
} // namespace atlas

namespace atlas {
// Emit normalized typed economic records, using whole-unit rationals and decimal strings.
// This development projection has no operational command/event or readiness semantics.
std::string describe_bundle(const FoundationBundle &bundle) {
  nlohmann::json instruments = nlohmann::json::array();
  for (const auto &v : bundle.catalog->definitions().instruments) {
    nlohmann::json legs = nlohmann::json::array();
    for (const auto &leg : v.flattened_exposure)
      legs.push_back({{"instrument_id", leg.instrument.hex()},
                      {"signed_contract_ratio", std::to_string(leg.signed_contract_ratio)}});
    instruments.push_back({{"id", v.id.hex()},
                           {"aliases", v.aliases},
                           {"segment", v.segment.value()},
                           {"price_scale", v.pricing.scale},
                           {"multiplier",
                            {{"n", std::to_string(v.multiplier.numerator())},
                             {"d", std::to_string(v.multiplier.denominator())}}},
                           {"quantity_step",
                            {{"n", std::to_string(v.quantity.step.numerator())},
                             {"d", std::to_string(v.quantity.step.denominator())}}},
                           {"flattened_exposure", legs},
                           {"runtime_support", "DECLARED"}});
  }
  nlohmann::json hashes = nlohmann::json::object();
  for (const auto &a : bundle.artifacts)
    hashes[a.role] = hash_hex(a.hash);
  return nlohmann::json{{"scope", "CONTRACT_ONLY"},
                        {"contract_version", bundle.configuration.software.contract_version},
                        {"root", hash_hex(bundle.root)},
                        {"hashes", hashes},
                        {"instruments", instruments}}
      .dump();
}
} // namespace atlas

namespace atlas::contracts {
namespace {
// Parse a whole-unit decimal exactly at the catalog/private scale, without rounding.
Rational decimal_rat(const Json &j, unsigned scale, const std::string &path) {
  return numeric(from_scaled(numeric(parse_decimal(j.get<std::string>(), scale), path), scale),
                 path);
}
// Narrow bounded string counters only after proving their destination range.
template <class T> T scenario_scalar(const Json &j, const std::string &path) {
  const auto n = counter(j, path);
  if (n > static_cast<std::uint64_t>(std::numeric_limits<T>::max()))
    fail("OVERFLOW", path, "counter narrowing");
  return static_cast<T>(n);
}
} // namespace
// Load a complete scenario before execution; exact bytes and resolved settings are distinct
// identities. The configuration's scenario binding selects atlas-scenario/1 (v2 `Scenario`)
// or, under a tag-three owning contract only, atlas-scenario/2 (v3 `ScenarioV2`, which adds
// the FENCE_DROP and LATE_GROUP simulator faults).
Result<std::shared_ptr<const Scenario>, ValidationError>
load_scenario_artifact(const std::filesystem::path &path, const Catalog &catalog,
                       const RunManifest &run, const ScenarioSupport &support) {
  try {
    if (!run.v2)
      fail("SCENARIO_BINDING", "/scenario_binding", "v2 manifest required");
    const auto &v = *run.v2;
    const auto ref = std::find_if(run.artifacts.begin(), run.artifacts.end(),
                                  [](const auto &a) { return a.role == "SCENARIO"; });
    if (ref == run.artifacts.end())
      fail("MISSING_ARTIFACT", "/artifacts/SCENARIO", "scenario must be bound");
    if (std::filesystem::file_size(path) > v.limits.file_bytes)
      fail("FILE_SIZE_LIMIT", "/scenario", "scenario exceeds pre-read admission");
    const auto bytes =
        read(std::filesystem::canonical(path.parent_path()), path.filename().string());
    if (bytes.size() != ref->length || sha256(bytes) != ref->hash)
      fail("HASH_MISMATCH", "/artifacts/SCENARIO", "CLI input differs from bound exact bytes");
    // The configuration's bound format selects the trusted definition; the definition's
    // own schema_version const then refuses a document carrying the other tag.
    auto checked =
        validate_shared_json(v.scenario_format == 2 ? "v3:ScenarioV2" : "v2:Scenario", bytes);
    if (!checked)
      return Result<std::shared_ptr<const Scenario>, ValidationError>::failure(checked.error());
    const auto j = parse(checked.value(), "/scenario");
    // The compiled parser protects its own envelope; this walk enforces reviewed
    // lower limits before any runtime-owned event or reference is constructed.
    const auto check_depth = [&](const auto &self, const Json &node, std::uint32_t depth) -> void {
      if (depth > v.limits.json_depth)
        fail("BOUND_EXCEEDED", "/scenario", "JSON depth exceeds bound");
      if (node.is_structured())
        for (const auto &child : node)
          self(self, child, depth + 1);
    };
    check_depth(check_depth, j, 0);
    if (j.at("events").size() > v.limits.event_count)
      fail("BOUND_EXCEEDED", "/events", "event capacity exceeded");
    auto result = std::make_shared<Scenario>();
    result->exact_bytes_hash = sha256(bytes);
    result->native_depth = unsigned(std::stoul(j.value("native_depth", "1")));
    if (result->native_depth > run.bounds.local_depth)
      fail("BOUND_EXCEEDED", "/native_depth", "selected depth exceeds manifest");
    result->reversed_ties = j.value("implied_tie_order", "STANDARD") == "REVERSED";
    Json effective = {{"native_depth", result->native_depth},
                      {"matching", Json::object()},
                      {"implied_tie_order", result->reversed_ties ? "REVERSED" : "STANDARD"},
                      {"background", nullptr},
                      {"public_feeds", nullptr},
                      {"correction_policy", v.correction_policy},
                      {"correction_fee_policy", v.correction_fee_policy},
                      {"futures_cash_policy", v.futures_cash_policy}};
    for (const auto &spec : catalog.definitions().instruments)
      if (std::binary_search(v.instruments.begin(), v.instruments.end(), spec.id))
        result->matching.emplace(spec.id, spec.matching_policy);
    if (j.contains("matching"))
      for (auto entry = j.at("matching").begin(); entry != j.at("matching").end(); ++entry) {
        const auto instrument_id = numeric(InstrumentId::parse(entry.key()), "/matching");
        const auto *spec = catalog.find(instrument_id);
        if (!spec || !result->matching.contains(instrument_id))
          fail("UNKNOWN_REFERENCE", "/matching", "override instrument not selected");
        const auto policy = reg<MatchingPolicyId>(entry.value());
        bool applicable = false;
        for (const auto &profile : catalog.definitions().profiles)
          if (std::find(spec->profiles.begin(), spec->profiles.end(), profile.id) !=
                  spec->profiles.end() &&
              std::find(v.profiles.begin(), v.profiles.end(), profile.id) != v.profiles.end() &&
              std::find(profile.matching_policies.begin(), profile.matching_policies.end(),
                        policy) != profile.matching_policies.end())
            applicable = true;
        if (!applicable)
          fail("MATCHING_POLICY", "/matching", "policy not applicable to selected profile");
        result->matching[instrument_id] = policy;
      }
    for (const auto &[instrument_id, policy] : result->matching)
      effective["matching"][instrument_id.hex()] = policy.value();
    // Normalized background contains all normative defaults; absence means disabled.
    if (j.contains("background")) {
      const auto &b = j.at("background");
      ScenarioBackground background;
      background.stream_name = b.at("stream_name");
      const auto stream = std::find_if(run.streams.begin(), run.streams.end(), [&](const auto &s) {
        return s.name == background.stream_name && s.algorithm == "PCG32" && s.version == "1";
      });
      if (stream == run.streams.end())
        fail("PRNG_STREAM", "/background/stream_name", "manifest PCG32 stream required");
      Json normalized = b;
      std::set<InstrumentId> members;
      InstrumentId previous;
      for (const auto &member : b.at("instruments")) {
        auto instrument_id = id<InstrumentId>(member.at("instrument_id"));
        if (!members.insert(instrument_id).second || !result->matching.contains(instrument_id))
          fail("SELECTION", "/background/instruments",
               "duplicate or unselected background instrument");
        if (previous.valid() && !(previous < instrument_id))
          fail("SELECTION", "/background/instruments", "members must be sorted");
        previous = instrument_id;
        const auto *spec = catalog.find(instrument_id);
        if (!spec || spec->kind == InstrumentKind::option || spec->kind == InstrumentKind::fund ||
            spec->pricing.bands.size() != 1)
          fail("UNSUPPORTED_CAPABILITY", "/background/instruments",
               "background member unsupported");
        background.instruments.emplace_back(instrument_id,
                                            member.at("factor_group").get<std::uint32_t>());
      }
#define ATLAS_BACKGROUND(field)                                                                    \
  background.field =                                                                               \
      b.contains(#field)                                                                           \
          ? scenario_scalar<decltype(background.field)>(b.at(#field), "/background/" #field)       \
          : background.field;                                                                      \
  normalized[#field] = std::to_string(background.field)
      ATLAS_BACKGROUND(shock_down_bp);
      ATLAS_BACKGROUND(shock_up_bp);
      ATLAS_BACKGROUND(add_bp);
      ATLAS_BACKGROUND(cancel_bp);
      ATLAS_BACKGROUND(marketable_bp);
      ATLAS_BACKGROUND(min_lots);
      ATLAS_BACKGROUND(max_lots);
      ATLAS_BACKGROUND(min_ticks);
      ATLAS_BACKGROUND(max_ticks);
      ATLAS_BACKGROUND(initial_levels);
      ATLAS_BACKGROUND(orders_per_level);
      ATLAS_BACKGROUND(add_latency_ms);
#undef ATLAS_BACKGROUND
      if (background.shock_down_bp + std::uint64_t(background.shock_up_bp) > 10000 ||
          background.add_bp + std::uint64_t(background.cancel_bp) + background.marketable_bp >
              10000 ||
          background.min_lots <= 0 || background.max_lots < background.min_lots ||
          background.min_ticks <= 0 || background.max_ticks < background.min_ticks ||
          background.initial_levels == 0 || background.initial_levels > 10 ||
          background.orders_per_level == 0 || background.orders_per_level > 100 ||
          background.add_latency_ms > v.limits.horizon_ns / 1000000 ||
          background.instruments.size() * background.initial_levels * background.orders_per_level *
                  2 >
              v.limits.resting_orders)
        fail("BOUND_EXCEEDED", "/background", "background settings exceed admitted capacity");
      for (const auto &[instrument_id, group] : background.instruments) {
        (void)group;
        const auto *spec = catalog.find(instrument_id);
        if (background.min_lots < spec->quantity.minimum ||
            background.max_lots > spec->quantity.maximum ||
            background.min_lots % spec->quantity.lot_quantum ||
            background.max_lots % spec->quantity.lot_quantum || background.max_ticks > INT32_MAX ||
            background.max_lots > INT32_MAX)
          fail("BOUND_EXCEEDED", "/background",
               "generator values cannot narrow or violate member quantity");
      }
      result->background = background;
      effective["background"] = normalized;
    }
    if (j.contains("public_feeds")) {
      const auto &p = j.at("public_feeds");
      ScenarioPublicFeeds feeds;
      feeds.conflated = p.at("profile") == "CONFLATED";
      if (p.contains("interval_ns"))
        feeds.interval_ns = counter(p.at("interval_ns"));
      if (p.contains("delay_ns"))
        feeds.delay_ns = counter(p.at("delay_ns"));
      if (p.contains("jitter_ns"))
        feeds.jitter_ns = counter(p.at("jitter_ns"));
      if (feeds.interval_ns < 1000000 || feeds.delay_ns > v.limits.max_delay_ns ||
          feeds.jitter_ns > v.limits.max_jitter_ns)
        fail("BOUND_EXCEEDED", "/public_feeds", "public feed settings outside envelope");
      result->public_feeds = feeds;
      effective["public_feeds"] = {{"profile", feeds.conflated ? "CONFLATED" : "PRECISE"},
                                   {"interval_ns", std::to_string(feeds.interval_ns)},
                                   {"delay_ns", std::to_string(feeds.delay_ns)},
                                   {"jitter_ns", std::to_string(feeds.jitter_ns)}};
    }
    std::uint32_t reference_count = 0;
    for (std::size_t index = 0; index < j.at("events").size(); ++index) {
      const auto &e = j.at("events").at(index);
      const auto event_path = "/events/" + std::to_string(index);
      if (e.dump().size() > v.limits.event_payload_bytes)
        fail("BOUND_EXCEEDED", event_path, "event byte capacity");
      ScenarioEvent event;
      event.time_ns = counter(e.at("time_ns"));
      if (event.time_ns > v.limits.horizon_ns)
        fail("BOUND_EXCEEDED", event_path + "/time_ns", "scenario horizon");
      const auto type = e.at("type").get<std::string>();
      if (type == "PLACE" || type == "STATE") {
        const auto instrument_id = id<InstrumentId>(e.at("instrument"));
        const auto *spec = catalog.find(instrument_id);
        if (!spec || !result->matching.contains(instrument_id))
          fail("SELECTION", event_path + "/instrument", "not selected");
        if (type == "STATE")
          event.action = ScenarioState{instrument_id, en<TradingState>(e.at("state"))};
        else {
          if (++reference_count > v.limits.order_refs)
            fail("BOUND_EXCEEDED", event_path + "/ref", "retained reference capacity");
          const auto price = decimal_rat(e.at("price"), spec->pricing.scale, event_path + "/price");
          const auto quantity = integer(e.at("quantity"));
          const auto display = e.contains("display") ? integer(e.at("display")) : 0;
          const auto lmm = e.contains("lmm") ? counter(e.at("lmm")) : 0;
          auto ticks = legal_tick(price, spec->pricing.bands);
          if (!ticks || !ticks.value() || price < spec->admission.sell_guard ||
              price > spec->admission.buy_guard || quantity < spec->quantity.minimum ||
              quantity > spec->quantity.maximum || quantity % spec->quantity.lot_quantum ||
              display < 0 || display > quantity || display % spec->quantity.lot_quantum)
            fail("SCENARIO_ORDER", event_path, "price/quantity/display outside catalog");
          if (lmm && (lmm > 1000 || std::find(spec->lmm_ids.begin(), spec->lmm_ids.end(), lmm) ==
                                        spec->lmm_ids.end()))
            fail("MATCHING_POLICY", event_path + "/lmm", "maker not entitled");
          if (lmm) {
            const auto &policies = catalog.definitions().matching;
            const auto chosen = std::find_if(policies.begin(), policies.end(), [&](const auto &p) {
              return p.id == result->matching.at(instrument_id);
            });
            const bool option =
                spec->kind == InstrumentKind::option || spec->kind == InstrumentKind::option_uds;
            if (chosen == policies.end() ||
                std::none_of(chosen->stages.begin(), chosen->stages.end(), [&](const auto &stage) {
                  return stage.stage == "LMM" && (!stage.options_only || option);
                }))
              fail("MATCHING_POLICY", event_path + "/lmm",
                   "selected policy grants no applicable LMM stage");
          }
          event.action = ScenarioPlace{
              e.at("ref"), instrument_id, en<Side>(e.at("side")), price,
              quantity,    display,       e.at("tif") == "DAY",   static_cast<std::uint16_t>(lmm)};
        }
      } else if (type == "CANCEL")
        event.action = ScenarioCancel{e.at("ref")};
      else if (type == "CORRECT") {
        std::optional<Rational> price;
        if (e.contains("price"))
          price = decimal_rat(e.at("price"), 8, event_path + "/price");
        event.action = ScenarioCorrect{
            EndpointId(scenario_scalar<std::uint32_t>(e.at("endpoint"), event_path + "/endpoint")),
            price};
      } else {
        const auto fault = e.at("fault").get<std::string>();
        if (fault == "FEED") {
          const auto kind = e.at("feed") == "DEFINITION" ? FeedKind::definition
                            : e.at("feed") == "SNAPSHOT" ? FeedKind::snapshot
                                                         : FeedKind::incremental;
          const auto side = e.at("path") == "A"   ? FeedFault::Path::a
                            : e.at("path") == "B" ? FeedFault::Path::b
                                                  : FeedFault::Path::both;
          event.action = FeedFault{
              ChannelId(scenario_scalar<std::uint32_t>(e.at("channel"), event_path + "/channel")),
              kind,
              side,
              scenario_scalar<std::uint32_t>(e.at("loss_bp"), event_path + "/loss_bp"),
              counter(e.at("delay_ns")),
              counter(e.at("jitter_ns"))};
        } else if (fault == "STALE_HOLDINGS")
          event.action = StaleHoldingsFault{e.at("stale") == "TRUE"};
        else if (fault == "STALL")
          event.action = StallFault{counter(e.at("duration_ns"))};
        else {
          const std::map<std::string, EndpointFault::Kind> kinds = {
              {"DISCONNECT", EndpointFault::Kind::disconnect},
              {"OUTAGE", EndpointFault::Kind::outage},
              {"REPORT_DELAY", EndpointFault::Kind::report_delay},
              {"REPORT_DUPLICATE", EndpointFault::Kind::report_duplicate},
              {"REPORT_DROP", EndpointFault::Kind::report_drop},
              {"PARTIAL_WRITE", EndpointFault::Kind::partial_write},
              {"FORWARDING_HOLD", EndpointFault::Kind::forwarding_hold},
              // atlas-scenario/2 only: the v1 schema already refused these names.
              {"FENCE_DROP", EndpointFault::Kind::fence_drop},
              {"LATE_GROUP", EndpointFault::Kind::late_group}};
          const auto value = e.contains("duration_ns") ? counter(e.at("duration_ns"))
                             : e.contains("delay_ns")  ? counter(e.at("delay_ns"))
                             : e.contains("count")     ? counter(e.at("count"))
                                                       : 0;
          event.action = EndpointFault{kinds.at(fault),
                                       EndpointId(scenario_scalar<std::uint32_t>(
                                           e.at("endpoint"), event_path + "/endpoint")),
                                       value};
        }
      }
      // Reviewed lower limits apply to the exact fault variant before scheduling.
      std::visit(
          [&](const auto &action) {
            using T = std::decay_t<decltype(action)>;
            bool bounded = true;
            if constexpr (std::is_same_v<T, FeedFault>)
              bounded = action.delay_ns <= v.limits.max_delay_ns &&
                        action.jitter_ns <= v.limits.max_jitter_ns;
            if constexpr (std::is_same_v<T, StallFault>)
              bounded = action.duration_ns <= v.limits.max_stall_ns;
            if constexpr (std::is_same_v<T, EndpointFault>) {
              using K = EndpointFault::Kind;
              auto limit = v.limits.max_delay_ns;
              if (action.kind == K::outage)
                limit = v.limits.max_outage_ns;
              if (action.kind == K::report_duplicate || action.kind == K::report_drop ||
                  action.kind == K::fence_drop)
                limit = v.limits.report_fault_count;
              bounded = action.value <= limit;
            }
            if (!bounded)
              fail("BOUND_EXCEEDED", event_path, "fault exceeds reviewed limit");
          },
          event.action);
      result->events.push_back(std::move(event));
    }
    std::size_t control_events =
        2 + (result->background ? 1 : 0) +
        std::min<std::size_t>(16, std::max<std::size_t>(1, v.limits.pending_kernel_events / 4));
    for (const auto &binding : v.native)
      if (std::find(v.publication_channels.begin(), v.publication_channels.end(),
                    binding.incremental) != v.publication_channels.end())
        control_events += 2;
    if (result->events.size() + control_events > v.limits.pending_kernel_events)
      fail("BOUND_EXCEEDED", "/events", "pending kernel events");
    auto valid = validate_scenario_events(*result, support);
    if (!valid)
      return Result<std::shared_ptr<const Scenario>, ValidationError>::failure(valid.error());
    result->effective_configuration_hash = sha256(effective.dump());
    if (result->effective_configuration_hash != v.effective_configuration_hash)
      fail("HASH_MISMATCH", "/scenario_binding/effective_configuration_sha256",
           "normalized settings differ");
    return std::shared_ptr<const Scenario>(result);
  } catch (const Invalid &e) {
    return Result<std::shared_ptr<const Scenario>, ValidationError>::failure(e.error);
  } catch (const Json::exception &) {
    return Result<std::shared_ptr<const Scenario>, ValidationError>::failure(
        {"SCHEMA_TYPE", "/scenario", "invalid typed scenario"});
  } catch (const std::filesystem::filesystem_error &) {
    return Result<std::shared_ptr<const Scenario>, ValidationError>::failure(
        {"FILE_IO", "/scenario", "scenario file unavailable"});
  }
}
} // namespace atlas::contracts
