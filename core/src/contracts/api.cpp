// Pure API-to-core boundary projection. Authentication and reducer admission remain
// future work; this module checks exact units, catalog references, semantic identity
// and one-time UTC mapping before constructing an owned SubmitParent proposal.
#include <algorithm>
#include <atlas/contracts/api.hpp>
#include <chrono>
#include <nlohmann/json.hpp>
#include <regex>
namespace atlas::contracts {
namespace {
using Json = nlohmann::json;
struct Bad {
  ValidationError error;
};
// Convert failed primitives to a stable request field without parser-owned references.
template <class T> T value(Result<T> v, const std::string &path) {
  if (!v)
    throw Bad{{numeric_error_name(v.error()), path, "unsupported exact value"}};
  return v.value();
}
// Material request failures cannot be downgraded to an ordinary no-feasible result.
void ensure(bool condition, std::string code, std::string path) {
  if (!condition)
    throw Bad{{std::move(code), std::move(path), "invalid API contract input"}};
}
// Resolve public instrument names only against frozen definitions/aliases.
const InstrumentSpec &instrument(const Catalog &catalog, const std::string &name) {
  for (const auto &i : catalog.definitions().instruments)
    if (i.id.hex() == name ||
        std::find(i.aliases.begin(), i.aliases.end(), name) != i.aliases.end())
      return i;
  throw Bad{{"UNKNOWN_REFERENCE", "/allowed_instruments", "unknown catalog instrument"}};
}
// Convert canonical decimal text through Task 1A primitives, preserving exactness.
std::pair<std::string, unsigned> decimal_text(std::string input) {
  auto dot = input.find('.');
  if (dot != input.npos) {
    while (input.back() == '0')
      input.pop_back();
    if (input.back() == '.')
      input.pop_back();
  }
  dot = input.find('.');
  const auto scale = dot == input.npos ? 0U : static_cast<unsigned>(input.size() - dot - 1);
  auto coefficient = value(parse_decimal(input, scale), "/decimal");
  return {value(format_decimal(coefficient, scale), "/decimal"), scale};
}
// Parse at the actual required scale so whole money/counter values do not acquire
// an artificial 10^12 multiplier and lose their supported i64 range.
Rational decimal(const Json &j) {
  auto [s, scale] = decimal_text(j.get<std::string>());
  return value(from_scaled(value(parse_decimal(s, scale), "/decimal"), scale), "/decimal");
}
// UTC schedule input is deliberately strict and bounded; no locale/timezone fallback.
std::int64_t utc_ns(const std::string &s) {
  static const std::regex pattern(
      "^([0-9]{4})-([0-9]{2})-([0-9]{2})T([0-9]{2}):([0-9]{2}):([0-9]{2})Z$");
  std::smatch m;
  ensure(std::regex_match(s, m, pattern), "SCHEDULE_TIME", "/schedule");
  const auto y = std::stoi(m[1]), mo = std::stoi(m[2]), d = std::stoi(m[3]), h = std::stoi(m[4]),
             mi = std::stoi(m[5]), se = std::stoi(m[6]);
  const std::chrono::year_month_day date{std::chrono::year(y),
                                         std::chrono::month(static_cast<unsigned>(mo)),
                                         std::chrono::day(static_cast<unsigned>(d))};
  ensure(date.ok() && h < 24 && mi < 60 && se < 60, "SCHEDULE_TIME", "/schedule");
  const __int128 ns =
      static_cast<__int128>(std::chrono::sys_days(date).time_since_epoch().count()) *
          86400000000000LL +
      static_cast<__int128>(h * 3600 + mi * 60 + se) * 1000000000;
  ensure(ns >= INT64_MIN && ns <= INT64_MAX, "OVERFLOW", "/schedule");
  return static_cast<std::int64_t>(ns);
}
// Map UTC once, or admit a logical simulation timestamp; domains cannot be mixed.
ClockStamp time(const std::string &s, const ApiContext &c, ClockMode mode) {
  ClockStamp out = c.monotonic_origin;
  if (mode == ClockMode::virtual_time) {
    ensure(out.domain == ClockDomain::virtual_logical, "SCHEDULE_CLOCK", "/schedule");
    out.value_ns = value(parse_decimal(s, 0), "/schedule");
  } else {
    ensure(out.domain == ClockDomain::local_monotonic, "SCHEDULE_CLOCK", "/schedule");
    ensure(out.mapping && out.mapping->valid(), "SCHEDULE_CLOCK_MAPPING", "/schedule");
    const __int128 n = static_cast<__int128>(utc_ns(s)) - c.realtime_origin_ns + out.value_ns;
    ensure(n >= INT64_MIN && n <= INT64_MAX, "OVERFLOW", "/schedule");
    out.value_ns = static_cast<std::int64_t>(n);
  }
  return out;
}
// Normalize only schema-designated decimal fields; opaque client strings stay exact.
void normalize(Json &j, const std::string &key = {}) {
  if (j.is_object())
    for (auto it = j.begin(); it != j.end(); ++it) {
      if (it.key() == "price_guards")
        for (auto &p : it.value())
          p = decimal_text(p.get<std::string>()).first;
      else
        normalize(it.value(), it.key());
    }
  else if (j.is_array())
    for (auto &v : j)
      normalize(v, key);
  else if (j.is_string() &&
           (key == "quantity" || key == "max_wave_progress" || key.starts_with("max_")))
    j = decimal_text(j.get<std::string>()).first;
}
} // namespace
Result<ParentCommandProjection, ValidationError>
project_parent_request(std::string_view bytes, const ApiContext &c, const FoundationBundle &f) {
  try {
    ensure(bytes.size() <= f.configuration.transport.api_body_bytes, "BODY_LIMIT", "/");
    auto checked = validate_shared_json("ParentRequest", bytes);
    if (!checked)
      return Result<ParentCommandProjection, ValidationError>::failure(checked.error());
    auto j = Json::parse(checked.value());
    ensure(c.client.valid() && c.scope == "trade" && !c.idempotency_key.empty() &&
               c.idempotency_key.size() <= 128 && !c.client_request_id.empty() &&
               !c.operation_resource.empty(),
           "AUTHENTICATED_CONTEXT", "/context");
    ParentSpec p;
    p.run = value(RunId::parse(j.at("run_id").get<std::string>()), "/run_id");
    ensure(p.run == f.configuration.run, "RUN_EXPIRED", "/run_id");
    p.client = c.client;
    p.client_instruction_id = j.at("client_instruction_id");
    const std::string mandate = j.at("mandate");
    p.mandate = mandate == "TARGET_EXPOSURE"    ? Mandate::target_exposure
                : mandate == "CLOSE_INSTRUMENT" ? Mandate::close_instrument
                                                : Mandate::execute_listed_strategy;
    p.direction = j.at("direction") == "BUY" ? Side::buy : Side::sell;
    const auto &target = j.at("target");
    if (target.contains("instrument_id")) {
      const auto &i = instrument(*f.catalog, target.at("instrument_id"));
      p.instrument = i.id;
      p.exposure_basis = i.exposure_basis;
    }
    if (target.contains("exposure_basis")) {
      bool found = false;
      for (const auto &b : f.catalog->definitions().bases)
        if (b.label == target.at("exposure_basis").get<std::string>()) {
          p.exposure_basis = b.id;
          found = true;
        }
      ensure(found, "UNKNOWN_REFERENCE", "/target/exposure_basis");
    }
    ensure(p.exposure_basis.value() != 0, "MANDATE", "/target");
    if (p.mandate != Mandate::target_exposure)
      ensure(p.instrument.has_value() && !target.contains("exposure_basis"), "MANDATE", "/target");
    else
      ensure(target.contains("exposure_basis") && !target.contains("instrument_id"), "MANDATE",
             "/target");
    p.target = {decimal(target.at("quantity")), p.exposure_basis};
    for (const auto &name : j.at("allowed_instruments"))
      p.allowed_instruments.push_back(instrument(*f.catalog, name).id);
    if (j.contains("substitution_profile")) {
      p.substitution_profile = j.at("substitution_profile");
      ensure(std::any_of(f.catalog->definitions().substitutions.begin(),
                         f.catalog->definitions().substitutions.end(),
                         [&](const auto &s) {
                           return s.id == *p.substitution_profile && s.basis == p.exposure_basis;
                         }),
             "SUBSTITUTION_PROFILE", "/substitution_profile");
    }
    // Allowed instruments form a set. Canonical identity must not depend on which
    // catalog alias or enumeration order the client used for the same mandate.
    std::sort(p.allowed_instruments.begin(), p.allowed_instruments.end());
    ensure(std::adjacent_find(p.allowed_instruments.begin(), p.allowed_instruments.end()) ==
               p.allowed_instruments.end(),
           "DUPLICATE_INSTRUMENT", "/allowed_instruments");
    for (const auto &allowed : p.allowed_instruments) {
      bool approved = p.instrument && allowed == *p.instrument;
      if (p.mandate == Mandate::target_exposure) {
        const auto *i = f.catalog->find(allowed);
        approved = i && i->exposure_basis == p.exposure_basis;
        for (const auto &profile : f.catalog->definitions().substitutions)
          if (profile.basis == p.exposure_basis &&
              (!p.substitution_profile || profile.id == *p.substitution_profile)) {
            approved = approved ||
                       std::find(profile.instruments.begin(), profile.instruments.end(), allowed) !=
                           profile.instruments.end() ||
                       (profile.proxy && *profile.proxy == allowed);
          }
      }
      ensure(approved, "MANDATE_INSTRUMENT", "/allowed_instruments");
    }
    const auto &schedule = j.at("schedule");
    const std::string algorithm = schedule.at("algorithm");
    p.schedule.algorithm = algorithm == "IMMEDIATE"     ? ScheduleAlgorithm::immediate
                           : algorithm == "TWAP"        ? ScheduleAlgorithm::twap
                           : algorithm == "STATIC_VWAP" ? ScheduleAlgorithm::static_vwap
                                                        : ScheduleAlgorithm::adaptive_vwap;
    if (schedule.contains("clock_domain"))
      ensure(schedule.at("clock_domain") == (f.configuration.clock_mode == ClockMode::virtual_time
                                                 ? "VIRTUAL_LOGICAL"
                                                 : "UTC_REALTIME"),
             "SCHEDULE_CLOCK", "/schedule/clock_domain");
    p.schedule.start = time(schedule.at("start_time"), c, f.configuration.clock_mode);
    p.schedule.end = time(schedule.at("end_time"), c, f.configuration.clock_mode);
    p.schedule.deadline =
        time(schedule.value("deadline", schedule.at("end_time").get<std::string>()), c,
             f.configuration.clock_mode);
    bool calendar = false;
    for (const auto &v : f.catalog->definitions().calendars)
      if (schedule.at("calendar_id").get<std::string>() == std::to_string(v.id.value())) {
        p.schedule.calendar = v.id;
        calendar = true;
      }
    ensure(calendar, "UNKNOWN_REFERENCE", "/schedule/calendar_id");
    p.schedule.maximum_wave = {decimal(schedule.at("max_wave_progress")), p.exposure_basis};
    ensure(p.schedule.maximum_wave.amount <=
               Rational::make(f.configuration.bounds.wave_atoms).value(),
           "INDIVISIBLE_WAVE_BOUND", "/schedule/max_wave_progress");
    if (schedule.contains("benchmark_id"))
      p.schedule.benchmark = schedule.at("benchmark_id");
    if (schedule.contains("volume_profile_id"))
      p.schedule.volume_profile = schedule.at("volume_profile_id");
    p.schedule.missing_forecast_policy = schedule.value("missing_forecast_policy", "PAUSE");
    const auto &limits = j.at("limits");
    for (auto it = limits.at("price_guards").begin(); it != limits.at("price_guards").end(); ++it) {
      const auto &i = instrument(*f.catalog, it.key());
      ensure(std::find(p.allowed_instruments.begin(), p.allowed_instruments.end(), i.id) !=
                 p.allowed_instruments.end(),
             "PRICE_GUARD", "/limits/price_guards");
      auto price = value(parse_decimal(it.value().get<std::string>(), i.pricing.scale),
                         "/limits/price_guards");
      auto quote = value(from_scaled(price, i.pricing.scale), "/limits/price_guards");
      const auto guard =
          value(guard_tick(quote, i.pricing.bands, p.direction), "/limits/price_guards");
      price = value(to_scaled_exact(guard, i.pricing.scale), "/limits/price_guards");
      ensure(std::none_of(p.limits.price_guards.begin(), p.limits.price_guards.end(),
                          [&](const auto &g) { return g.unit == i.id; }),
             "DUPLICATE_GUARD", "/limits/price_guards");
      p.limits.price_guards.push_back({price, i.id});
    }
    p.limits.participation_cap = decimal(limits.at("max_participation"));
    p.limits.participation_basis = p.exposure_basis;
    bool volume_basis = false;
    for (const auto &basis : f.catalog->definitions().bases)
      if (basis.id == p.exposure_basis &&
          limits.at("participation_basis").get<std::string>() == basis.label + ":VOLUME")
        volume_basis = true;
    ensure(volume_basis, "PARTICIPATION_BASIS", "/limits/participation_basis");
    p.limits.residual_tolerance = {decimal(limits.at("max_terminal_residual")), p.exposure_basis};
    p.limits.lifetime_fees = {
        value(parse_decimal(limits.at("max_fee_usd").get<std::string>(), 8, true),
              "/limits/max_fee_usd"),
        CurrencyId(1)};
    p.limits.margin = {
        value(parse_decimal(limits.at("max_simulated_margin_usd").get<std::string>(), 8, true),
              "/limits/max_simulated_margin_usd"),
        CurrencyId(1)};
    p.limits.cash =
        limits.contains("max_cash_usd")
            ? Money{value(parse_decimal(limits.at("max_cash_usd").get<std::string>(), 8, true),
                          "/limits/max_cash_usd"),
                    CurrencyId(1)}
            : f.configuration.account_limits.gross_cap;
    p.limits.gross =
        limits.contains("max_gross_usd")
            ? Money{value(parse_decimal(limits.at("max_gross_usd").get<std::string>(), 8, true),
                          "/limits/max_gross_usd"),
                    CurrencyId(1)}
            : f.configuration.account_limits.gross_cap;
    p.completion = j.at("completion_policy") == "CANCEL_REMAINDER_AT_END"
                       ? CompletionPolicy::cancel_remainder_at_end
                       : CompletionPolicy::fail_with_residual;
    auto valid = validate(p);
    if (!valid)
      return Result<ParentCommandProjection, ValidationError>::failure(valid.error());
    normalize(j);
    // Hash the resolved typed semantics, including effective defaults and inward
    // snapped guards. Formatting, aliases and an off-grid spelling that implies
    // the same legal guard cannot create a second financial command identity.
    if (p.instrument)
      j["target"]["instrument_id"] = p.instrument->hex();
    if (j["target"].contains("exposure_basis"))
      j["target"]["exposure_basis"] = std::to_string(p.exposure_basis.value());
    j["allowed_instruments"] = Json::array();
    for (const auto &i : p.allowed_instruments)
      j["allowed_instruments"].push_back(i.hex());
    Json guards = Json::object();
    for (const auto &guard : p.limits.price_guards)
      guards[guard.unit.hex()] =
          value(format_decimal(guard.coefficient, f.catalog->find(guard.unit)->pricing.scale),
                "/limits/price_guards");
    j["limits"]["price_guards"] = std::move(guards);
    j["schedule"]["calendar_id"] = std::to_string(p.schedule.calendar.value());
    j["schedule"]["clock_domain"] =
        f.configuration.clock_mode == ClockMode::virtual_time ? "VIRTUAL_LOGICAL" : "UTC_REALTIME";
    j["schedule"]["deadline"] =
        j["schedule"].value("deadline", j["schedule"].at("end_time").get<std::string>());
    j["schedule"]["missing_forecast_policy"] = p.schedule.missing_forecast_policy;
    j["limits"]["max_cash_usd"] =
        value(format_decimal(p.limits.cash.coefficient, 8), "/limits/max_cash_usd");
    j["limits"]["max_gross_usd"] =
        value(format_decimal(p.limits.gross.coefficient, 8), "/limits/max_gross_usd");
    Json semantics = {{"client_id", c.client.hex()},
                      {"run_epoch", std::to_string(f.configuration.epoch.value())},
                      {"operation_resource", c.operation_resource},
                      {"body", j},
                      {"headers", Json::object()}};
    if (c.original_if_match)
      semantics["headers"]["if-match"] = *c.original_if_match;
    auto normalized = semantics.dump();
    CoreCommand command;
    command.operation = CoreOperation::submit_parent;
    command.authenticated_client = c.client;
    command.authenticated_scope = c.scope;
    command.run_epoch = f.configuration.epoch;
    command.idempotency_key = c.idempotency_key;
    command.client_request_id = c.client_request_id;
    command.semantic_digest = sha256(normalized);
    command.original_if_match = c.original_if_match;
    command.body = p;
    return ParentCommandProjection{p, std::move(command), std::move(normalized)};
  } catch (const Bad &b) {
    return Result<ParentCommandProjection, ValidationError>::failure(b.error);
  } catch (const Json::exception &) {
    return Result<ParentCommandProjection, ValidationError>::failure(
        {"SCHEMA_TYPE", "/", "malformed request"});
  }
}
// Emit a closed owned-core representation. Replay uses these mapped times directly;
// it does not normalize the original API UTC request against a different mapping.
Result<std::string, ValidationError> serialize_parent_spec(const ParentSpec &p) {
  auto checked = validate(p);
  if (!checked)
    return Result<std::string, ValidationError>::failure(checked.error());
  const auto rat = [](Rational x) {
    return Json{{"n", std::to_string(x.numerator())}, {"d", std::to_string(x.denominator())}};
  };
  const auto progress = [&](Progress x) {
    return Json{{"amount", rat(x.amount)}, {"basis_id", x.unit.value()}};
  };
  const auto money = [](Money x) {
    return Json{{"currency", x.unit.value()}, {"amount", format_decimal(x.coefficient, 8).value()}};
  };
  const auto clock = [](const ClockStamp &x) {
    const std::array<const char *, 4> names = {"LOCAL_MONOTONIC", "UTC_REALTIME",
                                               "EXCHANGE_REPORTED", "VIRTUAL_LOGICAL"};
    const auto index = static_cast<unsigned>(x.domain);
    Json j = {{"host_id", x.host.hex()},
              {"boot_id", x.boot.hex()},
              {"clock_id", x.clock_id},
              {"clock_epoch", std::to_string(x.epoch.value())},
              {"domain", index >= 1 && index <= 4 ? names[index - 1] : "INVALID"},
              {"value_ns", std::to_string(x.value_ns)}};
    if (x.mapping)
      j["mapping_id"] = x.mapping->hex();
    return j;
  };
  Json schedule = {{"algorithm", p.schedule.algorithm == ScheduleAlgorithm::immediate ? "IMMEDIATE"
                                 : p.schedule.algorithm == ScheduleAlgorithm::twap    ? "TWAP"
                                 : p.schedule.algorithm == ScheduleAlgorithm::static_vwap
                                     ? "STATIC_VWAP"
                                     : "ADAPTIVE_VWAP"},
                   {"calendar_id", p.schedule.calendar.value()},
                   {"start", clock(p.schedule.start)},
                   {"end", clock(p.schedule.end)},
                   {"deadline", clock(p.schedule.deadline)},
                   {"maximum_wave", progress(p.schedule.maximum_wave)},
                   {"missing_forecast_policy", p.schedule.missing_forecast_policy}};
  if (p.schedule.benchmark)
    schedule["benchmark_id"] = *p.schedule.benchmark;
  if (p.schedule.volume_profile)
    schedule["volume_profile_id"] = *p.schedule.volume_profile;
  Json guards = Json::array();
  for (const auto &g : p.limits.price_guards)
    guards.push_back(
        {{"instrument_id", g.unit.hex()}, {"coefficient", std::to_string(g.coefficient)}});
  Json limits = {{"price_guards", guards},
                 {"participation_basis_id", p.limits.participation_basis.value()},
                 {"participation_cap", rat(p.limits.participation_cap)},
                 {"residual_tolerance", progress(p.limits.residual_tolerance)},
                 {"lifetime_fees", money(p.limits.lifetime_fees)},
                 {"cash", money(p.limits.cash)},
                 {"margin", money(p.limits.margin)},
                 {"gross", money(p.limits.gross)}};
  Json ids = Json::array();
  for (const auto &i : p.allowed_instruments)
    ids.push_back(i.hex());
  Json result = {{"run_id", p.run.hex()},
                 {"client_id", p.client.hex()},
                 {"client_instruction_id", p.client_instruction_id},
                 {"mandate", p.mandate == Mandate::close_instrument  ? "CLOSE_INSTRUMENT"
                             : p.mandate == Mandate::target_exposure ? "TARGET_EXPOSURE"
                                                                     : "EXECUTE_LISTED_STRATEGY"},
                 {"direction", p.direction == Side::buy ? "BUY" : "SELL"},
                 {"exposure_basis_id", p.exposure_basis.value()},
                 {"target", progress(p.target)},
                 {"allowed_instrument_ids", ids},
                 {"schedule", schedule},
                 {"limits", limits},
                 {"completion_policy", p.completion == CompletionPolicy::cancel_remainder_at_end
                                           ? "CANCEL_REMAINDER_AT_END"
                                           : "FAIL_WITH_RESIDUAL"}};
  if (p.instrument)
    result["instrument_id"] = p.instrument->hex();
  if (p.substitution_profile)
    result["substitution_profile"] = *p.substitution_profile;
  return validate_shared_json("NormalizedParentSpec", result.dump());
}
std::string configuration_etag(std::string_view s) { return "\"" + hash_hex(sha256(s)) + "\""; }
std::string encode_cursor(const PublicCursor &c) {
  return c.run.hex() + ":" + std::to_string(c.epoch.value()) + ":" +
         std::to_string(c.sequence.value());
}
Result<PublicCursor, ValidationError> decode_cursor(std::string_view s, const PublicCursor &latest,
                                                    std::uint64_t first) {
  auto a = s.find(':'), b = a == s.npos ? s.npos : s.find(':', a + 1);
  if (a == s.npos || b == s.npos)
    return Result<PublicCursor, ValidationError>::failure(
        {"RESNAPSHOT_REQUIRED", "/cursor", "invalid cursor"});
  auto run = RunId::parse(s.substr(0, a));
  auto epoch = parse_u64(s.substr(a + 1, b - a - 1));
  auto seq = parse_u64(s.substr(b + 1));
  if (!run || !epoch || !seq || run.value() != latest.run ||
      epoch.value() != latest.epoch.value() || seq.value() > latest.sequence.value() ||
      (first > 0 && seq.value() < first - 1))
    return Result<PublicCursor, ValidationError>::failure(
        {"RESNAPSHOT_REQUIRED", "/cursor", "cross-run, expired or future cursor"});
  // Cursor zero is the initial public cut; it is not an applied API event sequence.
  PublicCursor out{run.value(), latest.epoch, {}};
  if (seq.value())
    out.sequence = ApiEventSeq::make(seq.value()).value();
  return out;
}
} // namespace atlas::contracts
