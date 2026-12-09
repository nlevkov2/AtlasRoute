// Engine command translation. See commands.hpp.
// Ownership: engine host workstream; core thread only.
#include <atlas/engine/commands.hpp>
#include <charconv>

namespace atlas::engine {
namespace c = atlas::contracts;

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
  parent.allowed_instruments = {inputs.instrument};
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
