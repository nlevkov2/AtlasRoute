// Engine command translation. See commands.hpp.
// Ownership: engine host workstream; core thread only.
#include <algorithm>
#include <atlas/engine/commands.hpp>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <numeric>
#include <sstream>

namespace atlas::engine {
namespace c = atlas::contracts;

// Scale exact bins to the smallest integer weights with the same ratios.
Result<std::vector<std::uint64_t>, std::string> profile_weights(const VolumeProfile &profile) {
  using R = Result<std::vector<std::uint64_t>, std::string>;
  constexpr std::int64_t kMaxWeight = 1'000'000'000;
  if (profile.bins.empty() || profile.bins.size() > 60)
    return R::failure("VOLUME_PROFILE: " + profile.id + " needs 1..60 bins");
  std::int64_t scale = 1; // lcm of the denominators
  for (const auto &bin : profile.bins) {
    if (bin <= Rational{})
      return R::failure("VOLUME_PROFILE: " + profile.id + " has a non-positive bin");
    scale = std::lcm(scale, bin.denominator());
    if (scale > kMaxWeight)
      return R::failure("VOLUME_PROFILE: " + profile.id + " denominators too large");
  }
  std::vector<std::int64_t> scaled;
  std::int64_t divisor = 0;
  for (const auto &bin : profile.bins) {
    // numerator * (scale / denominator) is exact; both factors are bounded by 10^9 only
    // after the check, so the product is formed in 128 bits.
    const auto weight = static_cast<__int128>(bin.numerator()) * (scale / bin.denominator());
    if (weight > kMaxWeight)
      return R::failure("VOLUME_PROFILE: " + profile.id + " weight exceeds 10^9");
    scaled.push_back(static_cast<std::int64_t>(weight));
    divisor = std::gcd(divisor, scaled.back());
  }
  std::vector<std::uint64_t> weights;
  for (const auto weight : scaled)
    weights.push_back(static_cast<std::uint64_t>(weight / divisor));
  return weights;
}

// Configured profiles plus the catalog's, and the profile `vwap` submissions name.
Result<ScheduleConfig, std::string> resolve_schedule(const ScheduleConfig &configured,
                                                     const CatalogData &catalog) {
  using R = Result<ScheduleConfig, std::string>;
  auto resolved = configured;
  for (const auto &profile : catalog.volumes) {
    if (resolved.volume_profiles.contains(profile.id))
      return R::failure("SCHEDULE_CONFIG: volume profile " + profile.id +
                        " is defined by the catalog and the configuration");
    auto weights = profile_weights(profile);
    if (!weights)
      return R::failure(weights.error());
    resolved.volume_profiles[profile.id] = std::move(weights.value());
  }
  if (resolved.vwap_profile.empty() && catalog.volumes.size() == 1 &&
      configured.volume_profiles.empty())
    resolved.vwap_profile = catalog.volumes.front().id;
  if (!resolved.vwap_profile.empty() && !resolved.volume_profiles.contains(resolved.vwap_profile))
    return R::failure("SCHEDULE_CONFIG: vwap_profile " + resolved.vwap_profile +
                      " is neither a configured nor a catalog volume profile");
  return resolved;
}

// Named instrument first (id, source identifier, alias), then an exposure-basis label.
Result<ResolvedTarget, std::string> resolve_target(const CatalogData &catalog,
                                                   const std::string &text) {
  using R = Result<ResolvedTarget, std::string>;
  const auto parsed = InstrumentId::parse(text);
  for (const auto &instrument : catalog.instruments) {
    const bool named = (parsed && parsed.value() == instrument.id) ||
                       instrument.source_identifier == text ||
                       std::find(instrument.aliases.begin(), instrument.aliases.end(), text) !=
                           instrument.aliases.end();
    if (named)
      return ResolvedTarget{instrument.id, instrument.exposure_basis, {instrument.id}, {}};
  }
  for (const auto &basis : catalog.bases) {
    if (basis.label != text)
      continue;
    const SubstitutionProfile *found = nullptr;
    for (const auto &profile : catalog.substitutions)
      if (profile.basis == basis.id) {
        // Two profiles over one basis would make the allowed set a guess.
        if (found)
          return R::failure("AMBIGUOUS_SUBSTITUTION");
        found = &profile;
      }
    if (!found)
      return R::failure("NO_SUBSTITUTION_PROFILE");
    ResolvedTarget target{std::nullopt, basis.id, found->instruments, found->id};
    std::sort(target.allowed.begin(), target.allowed.end());
    return target;
  }
  return R::failure("UNKNOWN_INSTRUMENT");
}

std::vector<std::string> command_words(const std::string &line) {
  std::istringstream in(line);
  std::vector<std::string> words;
  for (std::string word; in >> word;)
    words.push_back(std::move(word));
  return words;
}

// Whole token must be a number (strtod end pointer at the end), finite and in range.
std::optional<double> parse_seconds(const std::string &text) {
  if (text.empty())
    return std::nullopt;
  char *end = nullptr;
  const double value = std::strtod(text.c_str(), &end);
  if (end != text.c_str() + text.size() || !std::isfinite(value) || value < 0 || value > 86400)
    return std::nullopt;
  return value;
}

// Every token is checked; nothing falls back to a default once it was given.
Result<SubmitCommand, std::string> parse_submit(const std::vector<std::string> &arguments) {
  using R = Result<SubmitCommand, std::string>;
  if (arguments.size() < 4 || arguments.size() > 7)
    return R::failure("ARGUMENTS");
  SubmitCommand command;
  command.instruction = arguments[0];
  if (arguments[1] != "BUY" && arguments[1] != "SELL")
    return R::failure("INVALID_SIDE");
  command.side = arguments[1] == "SELL" ? Side::sell : Side::buy;
  command.instrument = arguments[2];
  command.quantity = arguments[3];
  if (arguments.size() > 4) {
    const auto &word = arguments[4];
    if (word == "immediate")
      command.algorithm = c::ScheduleAlgorithm::immediate;
    else if (word == "twap")
      command.algorithm = c::ScheduleAlgorithm::twap;
    else if (word == "vwap")
      command.algorithm = c::ScheduleAlgorithm::static_vwap;
    else
      return R::failure("INVALID_ALGORITHM");
  }
  double duration = 4;
  if (arguments.size() > 5) {
    const auto parsed = parse_seconds(arguments[5]);
    if (!parsed || *parsed <= 0)
      return R::failure("INVALID_DURATION");
    duration = *parsed;
  }
  if (arguments.size() > 6)
    command.price_guard = arguments[6];
  command.duration_ns = static_cast<std::int64_t>(duration * 1e9);
  command.deadline_ns = std::max<std::int64_t>(command.duration_ns * 2, 60'000'000'000);
  return command;
}

// Configured settings replace the core defaults; profiles are added by name.
void apply_schedule(execution::RuntimePolicyV1 &policy, const ScheduleConfig &schedule) {
  policy.twap_bins = schedule.twap_bins;
  for (const auto &[name, bins] : schedule.volume_profiles)
    policy.volume_profiles[name] = bins;
}

// Parse a positive exact integer or fraction (no decimals, no sign).
std::optional<Rational> parse_exact(const std::string &text) {
  const auto slash = text.find('/');
  const auto whole = [](std::string_view part) -> std::optional<std::int64_t> {
    std::int64_t value = 0;
    auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value);
    if (error != std::errc{} || end != part.data() + part.size() || part.empty())
      return std::nullopt;
    return value;
  };
  const auto numerator = whole(std::string_view(text).substr(0, slash));
  const auto denominator = slash == std::string::npos
                               ? std::optional<std::int64_t>(1)
                               : whole(std::string_view(text).substr(slash + 1));
  if (!numerator || !denominator || *denominator <= 0)
    return std::nullopt;
  auto value = Rational::make(*numerator, *denominator);
  if (!value || value.value() <= Rational{})
    return std::nullopt;
  return value.value();
}

// Build the exact parent spec of one submission.
Result<c::ParentSpec, std::string> build_parent_spec(const SubmitCommand &command,
                                                     const ParentInputs &inputs,
                                                     const ScheduleConfig &schedule) {
  using R = Result<c::ParentSpec, std::string>;
  const auto quantity = parse_exact(command.quantity);
  if (!quantity)
    return R::failure("INVALID_QUANTITY");
  if (command.duration_ns <= 0 || command.deadline_ns < command.duration_ns)
    return R::failure("INVALID_DURATION");
  const auto at = [&](std::int64_t value_ns) {
    auto stamp = inputs.clock;
    stamp.value_ns = value_ns;
    return stamp;
  };
  c::ParentSpec parent;
  parent.run = inputs.run;
  parent.client = inputs.client;
  parent.client_instruction_id = command.instruction;
  parent.mandate = c::Mandate::target_exposure;
  parent.direction = command.side;
  parent.exposure_basis = inputs.basis;
  parent.target = {*quantity, inputs.basis};
  parent.allowed_instruments =
      inputs.allowed.empty() ? std::vector<InstrumentId>{inputs.instrument} : inputs.allowed;
  parent.schedule.algorithm = command.algorithm;
  parent.schedule.start = at(inputs.now_ns);
  parent.schedule.end = at(inputs.now_ns + command.duration_ns);
  parent.schedule.deadline = at(inputs.now_ns + command.deadline_ns);
  // One wave may carry the whole target; the schedule's cumulative entitlement is what
  // limits each grant (TWAP equal bins, VWAP the named profile's prior-bin weights).
  parent.schedule.maximum_wave = {*quantity, inputs.basis};
  if (command.algorithm == c::ScheduleAlgorithm::static_vwap) {
    if (schedule.vwap_profile.empty())
      return R::failure("NO_VOLUME_PROFILE");
    parent.schedule.volume_profile = schedule.vwap_profile;
  }
  parent.limits.residual_tolerance = {Rational{}, inputs.basis};
  if (command.price_guard) {
    if (inputs.instrument == InstrumentId{})
      return R::failure("INVALID_PRICE_GUARD");
    std::int64_t guard = 0;
    const auto &text = *command.price_guard;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), guard);
    if (error != std::errc{} || end != text.data() + text.size())
      return R::failure("INVALID_PRICE_GUARD");
    parent.limits.price_guards.push_back({guard, inputs.instrument});
  }
  parent.completion = c::CompletionPolicy::cancel_remainder_at_end;
  return parent;
}

} // namespace atlas::engine
