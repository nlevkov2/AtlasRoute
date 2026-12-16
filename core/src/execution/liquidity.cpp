// Implementation of the pure primitive-liquidity helpers (see liquidity.hpp).
// Stateless: callers own the hold vectors and lock sets inside the core root and install any
// changes through their own atomic transition.
#include <algorithm>
#include <atlas/execution/liquidity.hpp>

namespace atlas::execution::ledger {
// Aggregate requested consumption per key; any negative per-bundle consumption is invalid
// because algebraic exposure cancellation cannot cancel resource use.
Result<CapacityDecision> check_capacity(const std::vector<ActionConsumption> &actions,
                                        const std::vector<SelectedBundles> &selected,
                                        const std::vector<LiquidityHold> &holds,
                                        const std::vector<c::ResourceVersion> &available) {
  std::map<c::PrimitiveResourceKey, std::int64_t> requested, held, capacity;
  for (const auto &choice : selected) {
    if (choice.bundles < 0)
      return Result<CapacityDecision>::failure(NumericError::domain);
    const auto action = std::find_if(actions.begin(), actions.end(), [&](const auto &a) {
      return a.action_ordinal == choice.action_ordinal;
    });
    if (action == actions.end())
      return Result<CapacityDecision>::failure(NumericError::domain);
    for (const auto &row : action->per_bundle) {
      const auto lots = c::native_steps(row.lots_per_bundle);
      if (lots < 0)
        return Result<CapacityDecision>::failure(NumericError::domain);
      const auto use = checked_mul(lots, choice.bundles);
      if (!use)
        return Result<CapacityDecision>::failure(use.error());
      const auto sum = checked_add(requested[row.key], use.value());
      if (!sum)
        return Result<CapacityDecision>::failure(sum.error());
      requested[row.key] = sum.value();
    }
  }
  // Live remainders and uncovered consumption both still occupy public capacity.
  for (const auto &hold : holds) {
    const auto steps = held_steps(hold);
    if (steps == 0)
      continue;
    const auto sum = checked_add(held[hold.key], steps);
    if (!sum)
      return Result<CapacityDecision>::failure(sum.error());
    held[hold.key] = sum.value();
  }
  for (const auto &version : available) {
    // The current available generation's validity/coverage decides usability.
    if (version.view.validity != c::Validity::valid ||
        version.view.coverage.status != c::Coverage::complete)
      continue;
    capacity[version.key] = c::native_steps(version.available);
  }
  CapacityDecision out;
  for (const auto &[key, amount] : requested) {
    if (amount == 0)
      continue;
    const auto cap = capacity.find(key);
    if (cap == capacity.end()) {
      out.unavailable.push_back(key);
      continue;
    }
    const auto uncovered = held.contains(key) ? held.at(key) : 0;
    const auto total = checked_add(amount, uncovered);
    if (!total)
      return Result<CapacityDecision>::failure(total.error());
    if (total.value() > cap->second)
      out.limiting.push_back({key, amount, uncovered, cap->second});
  }
  out.admissible = out.limiting.empty() && out.unavailable.empty();
  return out;
}

// All-or-none: check every requested component first (std::set is already stable ID order),
// then insert. A wave spanning components either locks all of them or none.
bool try_lock_components(std::set<c::ConflictId> &locked,
                         const std::vector<c::ConflictId> &requested) {
  const std::set<c::ConflictId> ordered(requested.begin(), requested.end());
  for (const auto &component : ordered)
    if (!component.valid() || locked.contains(component))
      return false;
  locked.insert(ordered.begin(), ordered.end());
  return true;
}

// A requirement vector must be nonempty and each element covered by some committed cut on the
// same channel/epoch. Two events in one packet are distinct (message ordinal is compared).
bool coverage_satisfied(const std::vector<c::ChannelCut> &required,
                        const std::vector<c::ChannelCut> &committed, bool generation_available) {
  if (!generation_available || required.empty())
    return false;
  return std::all_of(required.begin(), required.end(), [&](const auto &need) {
    return std::any_of(committed.begin(), committed.end(),
                       [&](const auto &have) { return c::covers(have, need); });
  });
}

// Merge one watermark into the union: per channel/epoch keep the cut that covers the other;
// cuts of different epochs are kept side by side (epochs are never ordered numerically).
void merge_watermark(std::vector<c::ChannelCut> &required, const c::ChannelCut &cut) {
  for (auto &have : required)
    if (have.channel == cut.channel && have.epoch == cut.epoch) {
      if (!c::covers(have, cut))
        have = cut;
      return;
    }
  required.push_back(cut);
}

// Consumption is cumulative and monotone; each new consumed step invalidates prior coverage
// until its own watermark is covered too.
c::Check observe_hold_fill(LiquidityHold &hold, std::int64_t cumulative,
                           const std::optional<std::vector<c::ChannelCut>> &watermark) {
  if (hold.phase == HoldPhase::retired)
    return c::invalid("HOLD_RETIRED", "/hold/phase", "fill observed after the hold retired");
  if (cumulative < hold.consumed || cumulative > hold.steps)
    return c::invalid("HOLD_CONSUMPTION", "/hold/consumed",
                      "consumption is not monotone within the reserved steps");
  if (cumulative == hold.consumed)
    return true; // duplicate observation
  if (hold.terminal && hold.history_complete)
    return c::invalid("HOLD_HISTORY_CONTRADICTION", "/hold/history_complete",
                      "fill observed after complete terminal history was asserted");
  hold.consumed = cumulative;
  hold.consumed_covered = false;
  if (!watermark || watermark->empty())
    hold.watermark_missing = true; // no evidence can ever prove this depletion covered
  else
    for (const auto &cut : *watermark)
      merge_watermark(hold.required, cut);
  hold.phase = HoldPhase::consumed_uncovered;
  return true;
}

// Terminal evidence latches; completeness may be proven later but is never withdrawn.
void observe_hold_terminal(LiquidityHold &hold, bool history_complete) {
  hold.terminal = true;
  hold.history_complete = hold.history_complete || history_complete;
}

// Live remainder (released only by complete terminal history) plus uncovered consumption.
std::int64_t held_steps(const LiquidityHold &hold) noexcept {
  if (hold.phase == HoldPhase::retired)
    return 0;
  const auto live = hold.terminal && hold.history_complete ? 0 : hold.steps - hold.consumed;
  return live + (hold.consumed_covered ? 0 : hold.consumed);
}

// Hold phases only move forward; a bust or correction never resurrects retired capacity.
HoldPhase advance_hold(LiquidityHold &hold, const std::vector<c::ChannelCut> &committed,
                       bool generation_available) {
  if (hold.phase == HoldPhase::retired)
    return hold.phase;
  if (hold.consumed > 0)
    hold.consumed_covered = !hold.watermark_missing &&
                            coverage_satisfied(hold.required, committed, generation_available);
  const bool final_history = hold.terminal && hold.history_complete;
  // No-match proof: complete terminal history with zero consumption needs no fence.
  if (final_history && (hold.consumed == 0 || hold.consumed_covered))
    hold.phase = HoldPhase::retired;
  else
    hold.phase = hold.consumed > 0 ? HoldPhase::consumed_uncovered : HoldPhase::live;
  return hold.phase;
}
} // namespace atlas::execution::ledger
