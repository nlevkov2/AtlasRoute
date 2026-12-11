// Port helpers and C1 seam implementations: NullGatewayPort (send-disabled replay),
// stable names, DirectActionPlanner (deterministic one-direct-action planner) and the
// immediate/TWAP/static-VWAP ReleaseScheduler (core-oms spec §6.4, §9.1, §12.2;
// master §8.8). Engine/core workstream. The planner runs on the worker thread over a
// copied immutable job; the scheduler runs on the core thread. Neither reads a clock,
// randomness or mutable core state.
#include <algorithm>
#include <atlas/execution/financial_port.hpp>
#include <atlas/execution/gateway_port.hpp>
#include <atlas/execution/planner_port.hpp>
#include <map>

namespace atlas::execution {

// Stable decision names for journal/log output.
const char *decision_name(DecisionKind kind) noexcept {
  switch (kind) {
  case DecisionKind::committed:
    return "COMMITTED";
  case DecisionKind::duplicate:
    return "DUPLICATE";
  case DecisionKind::refused:
    return "REFUSED";
  case DecisionKind::fault:
    return "FAULT";
  case DecisionKind::noop:
    return "NOOP";
  }
  return "UNKNOWN";
}

// Stable finance operation names for journal/trace output.
const char *finance_op_name(FinanceOpKind kind) noexcept {
  static constexpr const char *names[] = {"",
                                          "BIND_PARENT",
                                          "BIND_CHILD",
                                          "RESERVE_WAVE",
                                          "APPLY_ORIGINAL_GROUP",
                                          "APPLY_CORRECTION",
                                          "APPLY_NATIVE_STATE",
                                          "WITHDRAW_NEVER_SENT",
                                          "RECONCILE_RESERVATIONS",
                                          "RECONCILE_CORRECTION",
                                          "EXPLICIT_RESUME",
                                          "RECORD_FAULT_DEFICIT",
                                          "AMEND_PARENT",
                                          "APPLY_TRANSPORT"};
  auto index = static_cast<std::size_t>(kind);
  return index < std::size(names) ? names[index] : "UNKNOWN";
}

// Map a finance operation alternative to its key kind.
FinanceOpKind finance_op_kind(const FinanceOperation &op) noexcept {
  return std::visit(
      [](const auto &value) {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, BindParentMapping>)
          return FinanceOpKind::bind_parent;
        else if constexpr (std::is_same_v<T, AmendParentMapping>)
          return FinanceOpKind::amend_parent;
        else if constexpr (std::is_same_v<T, BindChildMapping>)
          return FinanceOpKind::bind_child;
        else if constexpr (std::is_same_v<T, ReserveWave>)
          return FinanceOpKind::reserve_wave;
        else if constexpr (std::is_same_v<T, ApplyOriginalGroup>)
          return FinanceOpKind::apply_original_group;
        else if constexpr (std::is_same_v<T, ApplyCorrection>)
          return FinanceOpKind::apply_correction;
        else if constexpr (std::is_same_v<T, ApplyNativeState>)
          return FinanceOpKind::apply_native_state;
        else if constexpr (std::is_same_v<T, WithdrawNeverSent>)
          return FinanceOpKind::withdraw_never_sent;
        else if constexpr (std::is_same_v<T, ReconcileCorrection>)
          return FinanceOpKind::reconcile_correction;
        else if constexpr (std::is_same_v<T, ExplicitResume>)
          return FinanceOpKind::explicit_resume;
        else if constexpr (std::is_same_v<T, ApplyTransport>)
          return FinanceOpKind::apply_transport;
        else
          return FinanceOpKind::record_fault_deficit;
      },
      op);
}

// Replay records would-send effects; nothing reaches a socket.
OutboxResult NullGatewayPort::try_activate(const ActivationEnvelopeV1 &activation) {
  activations.push_back(activation);
  return OutboxResult::accepted_to_lane;
}
// Replay records would-send controls.
OutboxResult NullGatewayPort::try_control(const ControlIntent &control) {
  controls.push_back(control);
  return OutboxResult::accepted_to_lane;
}
// Replay records would-publish fences.
OutboxResult NullGatewayPort::request_fence(const FenceRequestV1 &fence) {
  fences.push_back(fence);
  return OutboxResult::accepted_to_lane;
}

namespace {
// Exact rational helpers that fold failure into an absent value for the planner.
std::optional<Rational> mul(Rational a, Rational b) {
  auto r = multiply(a, b);
  return r ? std::optional<Rational>(r.value()) : std::nullopt;
}
} // namespace

// Choose one actionable candidate: lowest predicted friction per unit progress
// (compared exactly by cross-multiplication), ties by ordinal. Bundles are the
// largest integer fitting grant remainder, candidate maximum and resource capacity.
c::PlanningResult DirectActionPlanner::choose(const c::PlanningJob &job,
                                              const std::atomic<bool> &cancelled) const {
  c::PlanningResult result;
  result.job = job.id;
  result.parent = job.parent;
  result.parent_version = job.parent_version;
  result.grant_config_version = job.grant.config_version;
  result.config_hash = job.config_hash;
  result.predicted_progress = {Rational{}, job.grant.amount.unit};
  result.coverage = job.coverage;
  result.coverage.status = c::Coverage::complete;
  auto remainder = subtract(job.grant.amount.amount, job.grant.consumed.amount);
  if (remainder)
    remainder = subtract(remainder.value(), job.grant.returned.amount);
  std::optional<std::size_t> best;
  std::int64_t best_bundles = 0;
  std::uint64_t nodes = 0;
  for (std::size_t i = 0; i < job.actions.size(); ++i) {
    // Cancellation is checked every 64 counted nodes, never by reading wall time.
    if (++nodes % 64 == 0 && cancelled.load(std::memory_order_acquire)) {
      result.status = c::SearchStatus::stale_input;
      result.work.nodes = nodes;
      return result;
    }
    const auto &action = job.actions[i];
    if (action.actionability == c::Actionability::analytical_only ||
        action.delivered_progress.amount <= Rational{} || !remainder)
      continue;
    // Bundles by progress: floor(remainder / progress_per_bundle).
    auto ratio = divide(remainder.value(), action.delivered_progress.amount);
    if (!ratio)
      continue;
    auto by_grant = round_integer(ratio.value(), Rounding::floor);
    if (!by_grant)
      continue;
    std::int64_t bundles = std::min(by_grant.value(), action.maximum_bundles.value());
    // Resource capacity from the snapshotted versions. Repeated uses of one key within
    // the action add their per-bundle requirements; repeated resource rows of one key
    // (one per candidate that consumes it) describe the same capacity, so the smallest
    // advertised availability is taken, never their sum.
    std::map<c::PrimitiveResourceKey, std::int64_t> per_bundle;
    for (const auto &use : action.consumption)
      if (auto per = c::native_steps(use.lots_per_bundle); per > 0)
        per_bundle[use.key] += per;
    for (const auto &[key, per] : per_bundle) {
      std::optional<std::int64_t> available;
      for (const auto &resource : job.resources)
        if (resource.key == key)
          available = std::min(available.value_or(INT64_MAX), c::native_steps(resource.available));
      bundles = std::min(bundles, available.value_or(0) / per);
    }
    if (bundles <= 0)
      continue;
    if (!best) {
      best = i;
      best_bundles = bundles;
      continue;
    }
    // friction_i / progress_i < friction_best / progress_best, exactly.
    const auto &incumbent = job.actions[*best];
    auto lhs = mul(Rational::make(action.predicted_friction.coefficient).value(),
                   incumbent.delivered_progress.amount);
    auto rhs = mul(Rational::make(incumbent.predicted_friction.coefficient).value(),
                   action.delivered_progress.amount);
    if (lhs && rhs && *lhs < *rhs) {
      best = i;
      best_bundles = bundles;
    }
  }
  result.work.nodes = nodes;
  result.coverage.examined = nodes;
  if (!best) {
    result.status = c::SearchStatus::infeasible_in_stated_universe;
    result.exhaustive = true;
    return result;
  }
  const auto &chosen = job.actions[*best];
  result.selected.push_back(
      {static_cast<std::uint32_t>(*best), BundleCount::make(best_bundles).value()});
  auto progress = multiply(chosen.delivered_progress.amount, Rational::make(best_bundles).value());
  result.predicted_progress.amount = progress ? progress.value() : Rational{};
  // Candidate friction is per bundle; the result reports the whole selection's friction.
  result.predicted_friction = chosen.predicted_friction;
  if (auto total = checked_mul(chosen.predicted_friction.coefficient, best_bundles))
    result.predicted_friction.coefficient = total.value();
  else {
    result.selected.clear();
    result.status = c::SearchStatus::infeasible_in_stated_universe;
    return result;
  }
  result.incumbent_validated = true;
  result.status = c::SearchStatus::optimal_in_stated_universe;
  result.exhaustive = true;
  return result;
}

// floor(target * k / n) to the atom grid; k == n returns the exact target.
Result<Rational> twap_cumulative(Rational target, Rational atom, std::uint64_t k, std::uint64_t n) {
  if (n == 0 || k > n || atom <= Rational{})
    return Result<Rational>::failure(NumericError::domain);
  if (k == n)
    return target;
  auto fraction = Rational::make(static_cast<std::int64_t>(k), static_cast<std::int64_t>(n));
  if (!fraction)
    return Result<Rational>::failure(fraction.error());
  auto raw = multiply(target, fraction.value());
  if (!raw)
    return raw;
  return round_to_step(raw.value(), atom, Rounding::floor);
}

// floor(target * sum(V[0..k)) / sum(V)) to the atom grid; the final bin is exact.
Result<Rational> vwap_cumulative(Rational target, Rational atom,
                                 const std::vector<std::uint64_t> &bins, std::uint64_t k) {
  std::uint64_t total = 0, prefix = 0;
  for (std::size_t i = 0; i < bins.size(); ++i) {
    total += bins[i];
    if (i < k)
      prefix += bins[i];
  }
  if (bins.empty() || total == 0 || k > bins.size() || atom <= Rational{})
    return Result<Rational>::failure(NumericError::domain);
  if (k == bins.size())
    return target;
  auto share = Rational::make(static_cast<std::int64_t>(prefix), static_cast<std::int64_t>(total));
  if (!share)
    return Result<Rational>::failure(share.error());
  auto raw = multiply(target, share.value());
  if (!raw)
    return raw;
  return round_to_step(raw.value(), atom, Rounding::floor);
}

// Evaluate cumulative entitlement and new authority max(0, E - P - U - G), bounded by
// maximum_wave and the remaining target. Bins are equal-length divisions of
// [start, end); entitlement at time t counts completed bins (no look-ahead).
Result<ScheduleDecision, std::string> ReleaseScheduler::evaluate(const ScheduleInput &input) const {
  using R = Result<ScheduleDecision, std::string>;
  ScheduleDecision decision;
  const auto &s = input.schedule;
  auto horizon = s.end.value_ns - s.start.value_ns;
  if (s.algorithm == c::ScheduleAlgorithm::immediate) {
    decision.entitlement = input.target;
    decision.reason = "IMMEDIATE";
  } else if (s.algorithm == c::ScheduleAlgorithm::twap ||
             s.algorithm == c::ScheduleAlgorithm::static_vwap) {
    if (horizon <= 0)
      return R::failure("ZERO_ELIGIBLE_HORIZON");
    std::uint64_t bins = s.algorithm == c::ScheduleAlgorithm::twap
                             ? std::max<std::uint64_t>(1, input.volume_bins.size())
                             : input.volume_bins.size();
    if (bins == 0)
      return R::failure("MISSING_VOLUME_PROFILE");
    // Completed bins at now: floor((now - start) * bins / horizon), capped at bins.
    auto elapsed = std::max<std::int64_t>(0, input.now_ns - s.start.value_ns);
    __int128 done128 = static_cast<__int128>(elapsed) * static_cast<__int128>(bins) / horizon;
    std::uint64_t done =
        done128 >= static_cast<__int128>(bins) ? bins : static_cast<std::uint64_t>(done128);
    // Bin k's release becomes eligible at its start: entitlement after k+1 bins at bin k.
    std::uint64_t eligible = std::min<std::uint64_t>(bins, done + 1);
    auto cumulative = s.algorithm == c::ScheduleAlgorithm::twap
                          ? twap_cumulative(input.target, input.atom, eligible, bins)
                          : vwap_cumulative(input.target, input.atom, input.volume_bins, eligible);
    if (!cumulative)
      return R::failure(numeric_error_name(cumulative.error()));
    decision.entitlement = cumulative.value();
    if (eligible < bins) {
      __int128 next = static_cast<__int128>(s.start.value_ns) +
                      static_cast<__int128>(horizon) * static_cast<__int128>(eligible) /
                          static_cast<__int128>(bins);
      decision.next_timer_ns = static_cast<std::int64_t>(next);
    }
    decision.reason = s.algorithm == c::ScheduleAlgorithm::twap ? "TWAP" : "STATIC_VWAP";
  } else
    return R::failure("ADAPTIVE_VWAP_REQUIRES_SCHEDULING_WORKSTREAM");
  auto used = add(input.confirmed, input.unresolved);
  if (used)
    used = add(used.value(), input.unspent);
  if (!used)
    return R::failure("ARITHMETIC");
  auto authority = subtract(decision.entitlement, used.value());
  auto remaining = subtract(input.target, used.value());
  if (!authority || !remaining)
    return R::failure("ARITHMETIC");
  auto value = std::max(Rational{}, std::min(authority.value(), remaining.value()));
  if (s.maximum_wave.amount > Rational{})
    value = std::min(value, s.maximum_wave.amount);
  decision.new_authority = value;
  return decision;
}
} // namespace atlas::execution
