// DenominationPlanner implementation (master spec §8.6; planner README).
//
// Structure: (1) screen every job action into a bounded search universe with exact
// per-bundle progress, native quantum, Money friction, fee binding, aggregated resource
// requirements and scenario-risk contributions; (2) seed single-action and greedy plans;
// (3) depth-first integer enumeration in descending progress-per-bundle order, the last
// variable completed analytically; (4) validate the chosen incumbent from scratch and
// fill the PlanningResult with honest status, work and coverage.
//
// Why the last variable can be completed analytically: every hard constraint here is
// downward closed (nonnegative resource use, grant progress, and the independent-fill
// risk envelope only widen as a bundle count grows), and delivered progress strictly
// increases with any positive bundle count. For a fixed prefix, the largest feasible
// final count therefore strictly dominates every smaller one in the primary objective.
// Earlier variables are fully enumerated because shared capacity couples them.
//
// Pruning is limited to the optimistic progress bound (grant remainder and per-action
// static maxima, ignoring coupling, so it never under-estimates attainable progress).
// There is no cost pruning: signed price friction can be negative (spec §8.6).
//
// Engine planner workstream; runs on the planning worker; pure and deterministic.
#include <algorithm>
#include <atlas/execution/financial_policy.hpp>
#include <atlas/planner/denomination_planner.hpp>
#include <limits>
#include <map>

namespace atlas::planner {
namespace {
namespace ledger = atlas::execution::ledger;

// Checked rational addition folded into an optional for search-local use.
std::optional<Rational> r_add(Rational a, Rational b) {
  auto r = add(a, b);
  return r ? std::optional<Rational>(r.value()) : std::nullopt;
}
// Checked rational subtraction folded into an optional.
std::optional<Rational> r_sub(Rational a, Rational b) {
  auto r = subtract(a, b);
  return r ? std::optional<Rational>(r.value()) : std::nullopt;
}
// Checked rational multiplication folded into an optional.
std::optional<Rational> r_mul(Rational a, Rational b) {
  auto r = multiply(a, b);
  return r ? std::optional<Rational>(r.value()) : std::nullopt;
}
// Exact integer as a Rational (always representable for i64).
Rational r_int(std::int64_t value) { return Rational::make(value).value(); }
// floor(numerator / denominator) for a strictly positive denominator; nullopt on overflow.
std::optional<std::int64_t> floor_ratio(Rational numerator, Rational denominator) {
  auto ratio = divide(numerator, denominator);
  if (!ratio)
    return std::nullopt;
  auto floored = round_integer(ratio.value(), Rounding::floor);
  return floored ? std::optional<std::int64_t>(floored.value()) : std::nullopt;
}

// One primitive resource of the job: the minimum advertised availability over every row
// with this key (the core may emit one row per consuming candidate; rows never add).
struct Resource {
  c::PrimitiveResourceKey key;
  std::size_t domain{};
  std::int64_t available{};
};

// One scenario risk row: current value and nonnegative limit magnitudes (ledger §9.3).
struct RiskRow {
  std::string id;
  Rational current, positive_limit, negative_limit;
};

// One screened action with everything the search needs in exact form.
struct Action {
  std::uint32_t ordinal{};
  const c::CandidateView *view{};
  Rational progress;                                      // per bundle, grant basis
  std::int64_t quantum{};                                 // native steps per bundle
  std::int64_t friction{};                                // Money coefficient per bundle
  const InstrumentEconomics *economics{};                 // fee policy and guards
  InstrumentSpec fee_spec;                                // carries quantity.step for F(q)
  std::vector<std::pair<std::size_t, std::int64_t>> uses; // resource index, lots/bundle
  std::vector<Rational> risk;                             // contribution per bundle per row
  std::int64_t upper{};                                   // static maximum bundles
  std::vector<std::size_t> exclusive;                     // universe indices never co-selected
};

// One complete plan in universe (search) order with its exact objective values.
struct Plan {
  std::vector<std::int64_t> bundles;
  Rational progress;
  std::int64_t friction{};
  std::size_t children{};
};

// Exact fee F(q) of one child of `bundles` bundles as a Money coefficient.
std::optional<std::int64_t> fee_money(const Action &action, std::int64_t bundles) {
  auto steps = checked_mul(bundles, action.quantum);
  if (!steps)
    return std::nullopt;
  auto fee = ledger::cumulative_fee_money(action.economics->fee, action.fee_spec, steps.value());
  return fee ? std::optional<std::int64_t>(fee.value()) : std::nullopt;
}

// Total comparable friction: sum of bundles x per-bundle friction plus each child's fee.
std::optional<std::int64_t> plan_friction(const std::vector<Action> &actions,
                                          const std::vector<std::int64_t> &bundles) {
  std::int64_t total = 0;
  for (std::size_t i = 0; i < actions.size(); ++i) {
    if (bundles[i] == 0)
      continue;
    auto price = checked_mul(bundles[i], actions[i].friction);
    auto fee = fee_money(actions[i], bundles[i]);
    if (!price || !fee)
      return std::nullopt;
    auto sum = checked_add(total, price.value());
    if (!sum)
      return std::nullopt;
    auto with_fee = checked_add(sum.value(), fee.value());
    if (!with_fee)
      return std::nullopt;
    total = with_fee.value();
  }
  return total;
}

// Total order of plans (spec §8.6 lexicographic objective plus deterministic ties):
// more progress, then less friction, then fewer children, then larger bundle counts on
// lower job ordinals. `by_ordinal` lists universe indices in ascending job ordinal.
bool better(const Plan &a, const Plan &b, const std::vector<std::size_t> &by_ordinal) {
  if (a.progress != b.progress)
    return a.progress > b.progress;
  if (a.friction != b.friction)
    return a.friction < b.friction;
  if (a.children != b.children)
    return a.children < b.children;
  for (auto i : by_ordinal)
    if (a.bundles[i] != b.bundles[i])
      return a.bundles[i] > b.bundles[i];
  return false;
}

// Bounded depth-first search over one screened universe.
class Search {
public:
  // Bind the immutable universe, the grant remainder and the work/cancellation limits.
  Search(const std::vector<Action> &actions, const std::vector<Resource> &resources,
         const std::vector<RiskRow> &rows, Rational remainder, std::uint64_t budget,
         std::uint64_t nodes, const std::atomic<bool> &cancelled, std::uint32_t retained)
      : actions_(actions), resources_(resources), rows_(rows), remainder_(remainder),
        budget_(budget), nodes_(nodes), cancelled_(cancelled), retained_(retained),
        bundles_(actions.size(), 0), used_(resources.size(), 0) {
    for (const auto &row : rows) {
      high_.push_back(row.current);
      low_.push_back(row.current);
    }
    for (std::size_t i = 0; i < actions.size(); ++i)
      by_ordinal_.push_back(i);
    std::sort(by_ordinal_.begin(), by_ordinal_.end(),
              [&](auto a, auto b) { return actions[a].ordinal < actions[b].ordinal; });
    // tail_[d] = optimistic progress of actions d.. at their static maxima, capped at the
    // grant remainder (a cap is still a valid optimistic bound).
    tail_.assign(actions.size() + 1, Rational{});
    for (std::size_t d = actions.size(); d-- > 0;) {
      auto own = r_mul(actions[d].progress, r_int(actions[d].upper));
      auto sum = own ? r_add(*own, tail_[d + 1]) : std::nullopt;
      tail_[d] = sum ? std::min(*sum, remainder) : remainder;
    }
  }

  // Count one node; false once the budget is spent or cancellation was observed.
  bool tick() {
    if (stopped())
      return false;
    if (nodes_ >= budget_) {
      budget_hit_ = true;
      return false;
    }
    ++nodes_;
    // Cancellation is sampled every 64 counted nodes, never by reading a clock.
    if (nodes_ % 64 == 0 && cancelled_.load(std::memory_order_acquire)) {
      cancelled_hit_ = true;
      return false;
    }
    return true;
  }

  // Seed plans charged to the same budget: each action alone, then a greedy fill in
  // ascending one-bundle friction per unit progress (ties by ordinal).
  void seed() {
    for (std::size_t i = 0; i < actions_.size(); ++i) {
      if (!tick())
        return;
      auto room = this->room(i);
      if (room > 0 && apply(i, room)) {
        evaluate();
        undo(i, room);
      }
    }
    std::vector<std::size_t> order(by_ordinal_);
    std::stable_sort(order.begin(), order.end(), [&](auto a, auto b) {
      auto ca = unit_cost(a), cb = unit_cost(b);
      if (!ca || !cb)
        return ca.has_value() && !cb.has_value();
      return *ca < *cb;
    });
    std::vector<std::pair<std::size_t, std::int64_t>> applied;
    for (auto i : order) {
      if (!tick())
        break;
      auto room = this->room(i);
      if (room > 0 && apply(i, room))
        applied.emplace_back(i, room);
    }
    // A budget cut mid-fill still leaves a valid (smaller) plan; cancellation does not.
    if (!cancelled_hit_)
      evaluate();
    for (auto it = applied.rbegin(); it != applied.rend(); ++it)
      undo(it->first, it->second);
  }

  // Exhaustive enumeration from the first universe variable.
  void run() {
    if (!actions_.empty())
      dfs(0);
  }

  bool stopped() const { return budget_hit_ || cancelled_hit_; }
  bool budget_hit() const { return budget_hit_; }
  bool cancelled_hit() const { return cancelled_hit_; }
  bool arithmetic_skipped() const { return arithmetic_skipped_; }
  std::uint64_t nodes() const { return nodes_; }
  const std::optional<Plan> &best() const { return best_; }
  const std::vector<Plan> &alternatives() const { return alternatives_; }
  const std::vector<std::size_t> &by_ordinal() const { return by_ordinal_; }

  // Largest feasible bundle count of action i given the current partial assignment.
  std::int64_t room(std::size_t i) {
    const auto &a = actions_[i];
    for (auto j : a.exclusive)
      if (bundles_[j] > 0)
        return 0;
    std::int64_t hi = a.upper;
    // Grant: progress_so_far + x * progress_per_bundle <= remainder.
    auto left = r_sub(remainder_, progress_);
    auto by_grant = left ? floor_ratio(*left, a.progress) : std::nullopt;
    if (!by_grant)
      return mark_arithmetic();
    hi = std::min(hi, *by_grant);
    // Aggregate shared capacity: usage of every already selected action counts.
    for (const auto &[r, lots] : a.uses)
      hi = std::min(hi, (resources_[r].available - used_[r]) / lots);
    // Independent-fill envelope: a positive contribution raises the upper bound only, a
    // negative one lowers the lower bound only; each must stay inside its limit.
    for (std::size_t k = 0; k < rows_.size(); ++k) {
      const auto &coefficient = a.risk[k];
      if (coefficient == Rational{})
        continue;
      std::optional<Rational> slack;
      std::optional<Rational> rate = coefficient;
      if (coefficient > Rational{})
        slack = r_sub(rows_[k].positive_limit, high_[k]);
      else {
        slack = r_add(low_[k], rows_[k].negative_limit);
        rate = r_sub(Rational{}, coefficient);
      }
      auto by_row = slack && rate ? floor_ratio(*slack, *rate) : std::nullopt;
      if (!by_row)
        return mark_arithmetic();
      hi = std::min(hi, *by_row);
    }
    return std::max<std::int64_t>(0, hi);
  }

private:
  // Record that an overflow made a branch unusable (it is skipped, never approximated).
  std::int64_t mark_arithmetic() {
    arithmetic_skipped_ = true;
    return 0;
  }

  // Friction of one bundle (price friction plus F(quantum)) per unit progress.
  std::optional<Rational> unit_cost(std::size_t i) const {
    auto fee = fee_money(actions_[i], 1);
    if (!fee)
      return std::nullopt;
    auto one = checked_add(actions_[i].friction, fee.value());
    if (!one)
      return std::nullopt;
    auto ratio = divide(r_int(one.value()), actions_[i].progress);
    return ratio ? std::optional<Rational>(ratio.value()) : std::nullopt;
  }

  // Add x bundles of action i to the partial sums; false (and no change) on overflow.
  bool apply(std::size_t i, std::int64_t x) {
    const auto &a = actions_[i];
    auto delta = r_mul(a.progress, r_int(x));
    auto next = delta ? r_add(progress_, *delta) : std::nullopt;
    std::vector<Rational> high(high_), low(low_);
    for (std::size_t k = 0; next && k < rows_.size(); ++k) {
      auto contribution = r_mul(a.risk[k], r_int(x));
      if (!contribution) {
        next.reset();
        break;
      }
      auto &side = a.risk[k] > Rational{} ? high[k] : low[k];
      auto moved = r_add(side, *contribution);
      if (!moved) {
        next.reset();
        break;
      }
      side = *moved;
    }
    if (!next) {
      mark_arithmetic();
      return false;
    }
    progress_ = *next;
    high_ = std::move(high);
    low_ = std::move(low);
    // room() bounded x so these sums stay within advertised capacity (no overflow).
    for (const auto &[r, lots] : a.uses)
      used_[r] += lots * x;
    bundles_[i] = x;
    return true;
  }

  // Remove x bundles of action i, restoring the exact previous partial sums.
  void undo(std::size_t i, std::int64_t x) {
    const auto &a = actions_[i];
    progress_ = r_sub(progress_, r_mul(a.progress, r_int(x)).value()).value();
    for (std::size_t k = 0; k < rows_.size(); ++k) {
      auto &side = a.risk[k] > Rational{} ? high_[k] : low_[k];
      side = r_sub(side, r_mul(a.risk[k], r_int(x)).value()).value();
    }
    for (const auto &[r, lots] : a.uses)
      used_[r] -= lots * x;
    bundles_[i] = 0;
  }

  // Score the current complete assignment; keep the incumbent and bounded alternatives.
  void evaluate() {
    if (progress_ <= Rational{})
      return; // the no-trade plan is never proposed: the core gate refuses empty waves
    auto friction = plan_friction(actions_, bundles_);
    if (!friction) {
      mark_arithmetic();
      return;
    }
    Plan plan{bundles_, progress_, *friction, 0};
    for (auto b : bundles_)
      if (b > 0)
        ++plan.children;
    if (!best_ || better(plan, *best_, by_ordinal_))
      best_ = plan;
    // Bounded, sorted, duplicate-free alternative list (seeds may repeat DFS leaves).
    for (const auto &kept : alternatives_)
      if (kept.bundles == plan.bundles)
        return;
    auto at = std::find_if(alternatives_.begin(), alternatives_.end(),
                           [&](const Plan &kept) { return better(plan, kept, by_ordinal_); });
    if (static_cast<std::size_t>(at - alternatives_.begin()) >= retained_)
      return;
    alternatives_.insert(at, plan);
    if (alternatives_.size() > retained_)
      alternatives_.pop_back();
  }

  // Enumerate counts of variable `depth` from its largest feasible value downward.
  void dfs(std::size_t depth) {
    auto hi = room(depth);
    if (depth + 1 == actions_.size()) {
      // Analytic completion of the final variable (see the file header).
      if (!tick())
        return;
      if (hi > 0 && !apply(depth, hi))
        return;
      evaluate();
      if (hi > 0)
        undo(depth, hi);
      return;
    }
    for (std::int64_t x = hi; x >= 0; --x) {
      if (!tick())
        return;
      if (best_) {
        // Optimistic progress after choosing x here; smaller x only lowers it, so a
        // strictly worse bound ends this loop. Equal bounds continue (cost ties matter).
        auto here = r_mul(actions_[depth].progress, r_int(x));
        auto bound = here ? r_add(progress_, *here) : std::nullopt;
        bound = bound ? r_add(*bound, tail_[depth + 1]) : std::nullopt;
        auto capped = bound ? std::min(*bound, remainder_) : remainder_;
        if (capped < best_->progress)
          break;
      }
      if (x > 0 && !apply(depth, x))
        continue;
      dfs(depth + 1);
      if (x > 0)
        undo(depth, x);
      if (stopped())
        return;
    }
  }

  const std::vector<Action> &actions_;
  const std::vector<Resource> &resources_;
  const std::vector<RiskRow> &rows_;
  Rational remainder_;
  std::uint64_t budget_, nodes_;
  const std::atomic<bool> &cancelled_;
  std::uint32_t retained_;
  std::vector<std::int64_t> bundles_, used_;
  std::vector<Rational> high_, low_, tail_;
  Rational progress_;
  std::vector<std::size_t> by_ordinal_;
  std::optional<Plan> best_;
  std::vector<Plan> alternatives_;
  bool budget_hit_{}, cancelled_hit_{}, arithmetic_skipped_{};
};

// Independent from-scratch check of one plan against every hard constraint the search
// enforces; the incumbent is proposed only if this passes (spec: exact incumbent check).
bool validate_plan(const std::vector<Action> &actions, const std::vector<Resource> &resources,
                   const std::vector<RiskRow> &rows, Rational remainder, const Plan &plan) {
  std::vector<std::int64_t> used(resources.size(), 0);
  std::vector<Rational> high, low;
  for (const auto &row : rows) {
    high.push_back(row.current);
    low.push_back(row.current);
  }
  Rational progress;
  for (std::size_t i = 0; i < actions.size(); ++i) {
    auto x = plan.bundles[i];
    if (x < 0 || x > actions[i].view->maximum_bundles.value())
      return false;
    if (x == 0)
      continue;
    for (auto j : actions[i].exclusive)
      if (plan.bundles[j] > 0)
        return false;
    auto delta = r_mul(actions[i].progress, r_int(x));
    auto next = delta ? r_add(progress, *delta) : std::nullopt;
    if (!next)
      return false;
    progress = *next;
    for (const auto &[r, lots] : actions[i].uses) {
      auto need = checked_mul(lots, x);
      auto sum = need ? checked_add(used[r], need.value()) : need;
      if (!sum)
        return false;
      used[r] = sum.value();
    }
    for (std::size_t k = 0; k < rows.size(); ++k) {
      auto contribution = r_mul(actions[i].risk[k], r_int(x));
      if (!contribution)
        return false;
      auto &side = actions[i].risk[k] > Rational{} ? high[k] : low[k];
      auto moved = r_add(side, *contribution);
      if (!moved)
        return false;
      side = *moved;
    }
  }
  if (progress != plan.progress || progress <= Rational{} || progress > remainder)
    return false;
  for (std::size_t r = 0; r < resources.size(); ++r)
    if (used[r] > resources[r].available)
      return false;
  for (std::size_t k = 0; k < rows.size(); ++k) {
    auto negative = r_sub(Rational{}, low[k]);
    if (high[k] > rows[k].positive_limit || !negative || *negative > rows[k].negative_limit)
      return false;
  }
  return plan_friction(actions, plan.bundles) == plan.friction;
}

// Find the configured economics binding the action's target and fee policy.
const InstrumentEconomics *find_economics(const DenominationPlannerConfig &config,
                                          const c::CandidateView &view) {
  for (const auto &entry : config.instruments)
    if (entry.instrument == view.target && entry.fee.id == view.fee_policy)
      return &entry;
  return nullptr;
}

// Find an exposure basis definition by id.
const ExposureBasis *find_basis(const DenominationPlannerConfig &config, const BasisId &id) {
  for (const auto &basis : config.bases)
    if (basis.id == id)
      return &basis;
  return nullptr;
}

// Per-bundle contribution of `view` to one scenario row: sum over delivered exposures of
// coefficient(factor) * exposure * basis direction(factor). nullopt if unmapped/overflow.
std::optional<Rational> row_contribution(const DenominationPlannerConfig &config,
                                         const c::CandidateView &view,
                                         const c::ScenarioRiskRow &row) {
  Rational total;
  for (const auto &exposure : view.delivered_exposure) {
    const auto *basis = find_basis(config, exposure.unit);
    if (!basis || basis->factors.size() != basis->direction.size())
      return std::nullopt;
    for (std::size_t f = 0; f < basis->factors.size(); ++f)
      for (const auto &entry : row.coefficients)
        if (entry.key == basis->factors[f]) {
          auto scaled = r_mul(entry.amount, exposure.amount);
          scaled = scaled ? r_mul(*scaled, basis->direction[f]) : std::nullopt;
          auto sum = scaled ? r_add(total, *scaled) : std::nullopt;
          if (!sum)
            return std::nullopt;
          total = *sum;
        }
  }
  return total;
}

// Screening outcome for one job action.
struct Screened {
  std::optional<Action> action;
  std::string code;
};

// Screen one action: legality, units, guard, fee binding, resources, risk and its static
// maximum bundle count. Pure; reads only the job and the configuration.
Screened screen(const DenominationPlannerConfig &config, const c::PlanningJob &job,
                std::uint32_t ordinal, const std::vector<Resource> &resources,
                const std::vector<RiskRow> &rows, Rational remainder,
                std::optional<CurrencyId> &currency) {
  const auto &view = job.actions[ordinal];
  if (view.actionability == c::Actionability::analytical_only)
    return {std::nullopt, "ANALYTICAL_ONLY"};
  // Progress must be expressed in the grant's (parent's) exposure basis; lots of the
  // target are never assumed to equal basis atoms (ES delivers 100 nano atoms per lot).
  if (view.delivered_progress.amount <= Rational{} ||
      view.delivered_progress.unit != job.grant.amount.unit)
    return {std::nullopt, "PROGRESS_BASIS"};
  if (c::native_steps(view.target_quantum) <= 0)
    return {std::nullopt, "QUANTUM"};
  if (view.limit.unit != view.target)
    return {std::nullopt, "LIMIT_UNIT"};
  const auto *economics = find_economics(config, view);
  if (!economics)
    return {std::nullopt, "FEE_POLICY_UNKNOWN"};
  // Static catalog guard: buy limits must not exceed it, sell limits must not undercut it.
  if (view.side == Side::buy && economics->buy_guard &&
      view.limit.coefficient > *economics->buy_guard)
    return {std::nullopt, "PRICE_GUARD"};
  if (view.side == Side::sell && economics->sell_guard &&
      view.limit.coefficient < *economics->sell_guard)
    return {std::nullopt, "PRICE_GUARD"};
  // Price friction and fees must be the same currency, and one currency per job: raw
  // amounts in different currencies are never compared.
  if (economics->fee.currency != view.predicted_friction.unit)
    return {std::nullopt, "FEE_CURRENCY_MISMATCH"};
  if (currency && *currency != view.predicted_friction.unit)
    return {std::nullopt, "CURRENCY_MISMATCH"};
  Action action;
  action.ordinal = ordinal;
  action.view = &view;
  action.progress = view.delivered_progress.amount;
  action.quantum = c::native_steps(view.target_quantum);
  action.friction = view.predicted_friction.coefficient;
  action.economics = economics;
  action.fee_spec.quantity.step = economics->quantity_step;
  // Fees must be representable on the 10^-8 Money grid for the largest child.
  if (!fee_money(action, std::max<std::int64_t>(1, view.maximum_bundles.value())))
    return {std::nullopt, "FEE_ARITHMETIC"};
  // Repeated keys inside one action add their requirements (spec §8.5 multiplicity).
  std::map<std::size_t, std::int64_t> uses;
  for (const auto &use : view.consumption) {
    auto lots = c::native_steps(use.lots_per_bundle);
    if (lots <= 0)
      return {std::nullopt, "RESOURCE_INVALID"};
    auto found = std::find_if(resources.begin(), resources.end(),
                              [&](const Resource &r) { return r.key == use.key; });
    if (found == resources.end())
      return {std::nullopt, "RESOURCE_UNADVERTISED"};
    if (found->domain != use.lots_per_bundle.index())
      return {std::nullopt, "RESOURCE_DOMAIN_MISMATCH"};
    auto &sum = uses[static_cast<std::size_t>(found - resources.begin())];
    auto added = checked_add(sum, lots);
    if (!added)
      return {std::nullopt, "RESOURCE_ARITHMETIC"};
    sum = added.value();
  }
  action.uses.assign(uses.begin(), uses.end());
  for (const auto &row : job.scenario_risk) {
    auto contribution = row_contribution(config, view, row);
    if (!contribution)
      return {std::nullopt, "RISK_MAPPING_UNKNOWN"};
    action.risk.push_back(*contribution);
  }
  // Static maximum: candidate maximum, grant remainder, each resource alone, each row.
  std::int64_t upper = view.maximum_bundles.value();
  auto by_grant = floor_ratio(remainder, action.progress);
  if (!by_grant)
    return {std::nullopt, "PROGRESS_ARITHMETIC"};
  upper = std::min(upper, *by_grant);
  for (const auto &[r, lots] : action.uses)
    upper = std::min(upper, resources[r].available / lots);
  for (std::size_t k = 0; k < rows.size(); ++k) {
    const auto &coefficient = action.risk[k];
    if (coefficient == Rational{})
      continue;
    auto slack = coefficient > Rational{} ? r_sub(rows[k].positive_limit, rows[k].current)
                                          : r_add(rows[k].current, rows[k].negative_limit);
    auto rate = coefficient > Rational{} ? std::optional<Rational>(coefficient)
                                         : r_sub(Rational{}, coefficient);
    auto by_row = slack && rate ? floor_ratio(*slack, *rate) : std::nullopt;
    if (!by_row)
      return {std::nullopt, "RISK_ARITHMETIC"};
    upper = std::min(upper, *by_row);
  }
  action.upper = std::max<std::int64_t>(0, upper);
  if (action.upper == 0)
    return {std::nullopt, "NO_CAPACITY"};
  currency = view.predicted_friction.unit;
  return {std::move(action), "SEARCHED"};
}

// Opaque-origin and shared-key exclusion pairs (mirror of the core aggregate gate): an
// opaque action may not share its conflict component or any resource with another
// selected action.
void mark_exclusions(std::vector<Action> &universe) {
  for (std::size_t i = 0; i < universe.size(); ++i)
    for (std::size_t j = i + 1; j < universe.size(); ++j) {
      const auto &a = *universe[i].view;
      const auto &b = *universe[j].view;
      if (!a.opaque_origins && !b.opaque_origins)
        continue;
      bool shared = a.conflict == b.conflict;
      for (const auto &[ra, la] : universe[i].uses)
        for (const auto &[rb, lb] : universe[j].uses)
          shared = shared || ra == rb;
      if (shared) {
        universe[i].exclusive.push_back(j);
        universe[j].exclusive.push_back(i);
      }
    }
}

// Saturating product of (upper+1) over the universe: an upper bound on naive tuples.
std::uint64_t tuple_space(const std::vector<Action> &universe) {
  unsigned __int128 product = 1;
  for (const auto &action : universe) {
    product *= static_cast<unsigned __int128>(action.upper) + 1;
    if (product > std::numeric_limits<std::uint64_t>::max())
      return std::numeric_limits<std::uint64_t>::max();
  }
  return static_cast<std::uint64_t>(product);
}

// Copy the job identity echo the core gate checks into an empty result.
c::PlanningResult empty_result(const c::PlanningJob &job) {
  c::PlanningResult result;
  result.job = job.id;
  result.parent = job.parent;
  result.parent_version = job.parent_version;
  result.grant_config_version = job.grant.config_version;
  result.config_hash = job.config_hash;
  result.predicted_progress = {Rational{}, job.grant.amount.unit};
  result.coverage = job.coverage;
  return result;
}
} // namespace

// Map catalog definitions to planner economics; guards round inward to the price grid
// (buy floor, sell ceil) so a guard never admits a limit the catalog guard would refuse.
Result<InstrumentEconomics, std::string> economics_from_catalog(const CatalogData &catalog,
                                                                const InstrumentId &instrument) {
  using R = Result<InstrumentEconomics, std::string>;
  auto spec = std::find_if(catalog.instruments.begin(), catalog.instruments.end(),
                           [&](const InstrumentSpec &s) { return s.id == instrument; });
  if (spec == catalog.instruments.end())
    return R::failure("UNKNOWN_INSTRUMENT");
  auto fee = std::find_if(catalog.fees.begin(), catalog.fees.end(),
                          [&](const FeePolicy &f) { return f.id == spec->admission.fee_policy; });
  if (fee == catalog.fees.end())
    return R::failure("UNKNOWN_FEE_POLICY");
  if (spec->pricing.scale > 18)
    return R::failure("PRICE_SCALE");
  std::int64_t power = 1;
  for (unsigned i = 0; i < spec->pricing.scale; ++i)
    power *= 10;
  InstrumentEconomics out;
  out.instrument = instrument;
  out.fee = *fee;
  out.quantity_step = spec->quantity.step;
  auto scaled_buy = multiply(spec->admission.buy_guard, r_int(power));
  auto scaled_sell = multiply(spec->admission.sell_guard, r_int(power));
  auto buy = scaled_buy ? round_integer(scaled_buy.value(), Rounding::floor)
                        : Result<std::int64_t>::failure(scaled_buy.error());
  auto sell = scaled_sell ? round_integer(scaled_sell.value(), Rounding::ceil)
                          : Result<std::int64_t>::failure(scaled_sell.error());
  if (!buy || !sell)
    return R::failure("GUARD_ARITHMETIC");
  out.buy_guard = buy.value();
  out.sell_guard = sell.value();
  return out;
}

// Own the immutable configuration.
DenominationPlanner::DenominationPlanner(DenominationPlannerConfig config)
    : config_(std::move(config)) {}

// PlannerPort entry point: the diagnostics-free view of plan().
c::PlanningResult DenominationPlanner::choose(const c::PlanningJob &job,
                                              const std::atomic<bool> &cancelled) const {
  return plan(job, cancelled).result;
}

// Screen, seed, search, validate and report one job (see the file header).
PlanDiagnostics DenominationPlanner::plan(const c::PlanningJob &job,
                                          const std::atomic<bool> &cancelled) const {
  PlanDiagnostics out;
  out.result = empty_result(job);
  auto &result = out.result;
  const std::uint64_t budget = job.budget.nodes ? job.budget.nodes : config_.default_node_budget;
  if (!job.proxy_modes.empty())
    out.deferred.push_back("PROXY_MODES_EXCLUDED");
  if (!job.risk.empty())
    out.deferred.push_back("SINGLE_FACTOR_RISK_ROWS_FINANCE_AUTHORITATIVE");
  out.deferred.push_back("CASH_MARGIN_FINANCE_AUTHORITATIVE");

  // Fail-closed input checks: a malformed grant or risk row is invalid input.
  auto remainder = subtract(job.grant.amount.amount, job.grant.consumed.amount);
  if (remainder)
    remainder = subtract(remainder.value(), job.grant.returned.amount);
  std::vector<RiskRow> rows;
  bool breached = false;
  for (const auto &row : job.scenario_risk) {
    if (row.positive_limit < Rational{} || row.negative_limit < Rational{}) {
      result.status = c::SearchStatus::invalid_input;
      out.deferred.push_back("SCENARIO_RISK_LIMIT_SIGN:" + row.row_id);
      return out;
    }
    auto negative = r_sub(Rational{}, row.current_value);
    if (row.current_value > row.positive_limit || !negative || *negative > row.negative_limit)
      breached = true;
    rows.push_back({row.row_id, row.current_value, row.positive_limit, row.negative_limit});
  }
  // The core labels amount/consumed/returned with the parent's exposure basis; a grant
  // whose rows disagree cannot define a remainder in one basis.
  if (!remainder || job.grant.consumed.unit != job.grant.amount.unit ||
      job.grant.returned.unit != job.grant.amount.unit) {
    result.status = c::SearchStatus::invalid_input;
    out.deferred.push_back("GRANT_BASIS_INCONSISTENT");
    return out;
  }

  // Resources: one entry per key holding the MINIMUM advertised availability, so rows
  // the core repeats for each consuming candidate never add capacity.
  std::vector<Resource> resources;
  for (const auto &row : job.resources) {
    auto available = std::max<std::int64_t>(0, c::native_steps(row.available));
    auto found = std::find_if(resources.begin(), resources.end(),
                              [&](const Resource &r) { return r.key == row.key; });
    if (found == resources.end())
      resources.push_back({row.key, row.available.index(), available});
    else if (found->domain != row.available.index())
      found->available = 0; // contradictory domains for one key: unusable
    else
      found->available = std::min(found->available, available);
  }

  // Screening counts one node per action and samples cancellation like the search.
  std::uint64_t nodes = 0;
  std::vector<Action> universe;
  std::optional<CurrencyId> currency;
  bool choice_truncated = false;
  for (std::uint32_t i = 0; i < job.actions.size(); ++i) {
    if (nodes >= budget) {
      result.status = c::SearchStatus::no_feasible_found_within_budget;
      result.work.nodes = nodes;
      result.coverage.status = c::Coverage::partial;
      result.coverage.examined = nodes;
      result.remaining_search_work = job.actions.size() - i;
      result.coverage.remaining = result.remaining_search_work;
      result.coverage.truncation_reasons.push_back("NODE_BUDGET");
      return out;
    }
    if (++nodes % 64 == 0 && cancelled.load(std::memory_order_acquire)) {
      result.status = c::SearchStatus::stale_input;
      result.work.nodes = nodes;
      return out;
    }
    auto screened = screen(config_, job, i, resources, rows, remainder.value(), currency);
    if (screened.action && universe.size() >= config_.max_actions) {
      choice_truncated = true;
      screened = {std::nullopt, "PLANNER_CHOICE_LIMIT"};
    }
    out.actions.push_back(
        {i, screened.code, screened.action ? screened.action->upper : std::int64_t{0}});
    if (screened.action)
      universe.push_back(std::move(*screened.action));
  }
  if (breached)
    universe.clear(); // the current state already violates a row: no plan is admissible
  // Search order: descending progress per bundle (largest denomination first, smallest
  // completed analytically last), ties by ordinal.
  std::stable_sort(universe.begin(), universe.end(),
                   [](const Action &a, const Action &b) { return a.progress > b.progress; });
  mark_exclusions(universe);

  Search search(universe, resources, rows, remainder.value(), budget, nodes, cancelled,
                config_.retained_alternatives);
  search.seed();
  if (!search.stopped())
    search.run();
  result.work.nodes = search.nodes();
  result.coverage.examined = search.nodes();
  if (search.cancelled_hit()) {
    result.status = c::SearchStatus::stale_input;
    return out;
  }
  for (auto &note : out.actions)
    if (breached && note.code == "SEARCHED")
      note.code = "SCENARIO_RISK_BREACHED";
  if (breached)
    out.deferred.push_back("SCENARIO_RISK_BREACHED");
  if (search.arithmetic_skipped())
    out.deferred.push_back("ARITHMETIC_BRANCHES_SKIPPED");

  const bool exhausted = !search.budget_hit() && !choice_truncated;
  std::optional<Plan> chosen = search.best();
  if (chosen && !validate_plan(universe, resources, rows, remainder.value(), *chosen)) {
    // Defensive: a search defect must never reach the core as a validated incumbent.
    out.deferred.push_back("INCUMBENT_VALIDATION_FAILED");
    chosen.reset();
  }
  if (exhausted) {
    result.exhaustive = true;
    result.remaining_search_work = 0;
    const bool upstream_partial = job.coverage.status == c::Coverage::partial ||
                                  job.coverage.status == c::Coverage::unavailable;
    result.coverage.status = upstream_partial ? job.coverage.status : c::Coverage::complete;
    result.status = chosen ? c::SearchStatus::optimal_in_stated_universe
                           : c::SearchStatus::infeasible_in_stated_universe;
  } else {
    result.exhaustive = false;
    auto space = tuple_space(universe);
    result.remaining_search_work = std::max<std::uint64_t>(
        1, space > search.nodes() ? space - search.nodes() : std::uint64_t{1});
    result.coverage.status = c::Coverage::partial;
    if (search.budget_hit())
      result.coverage.truncation_reasons.push_back("NODE_BUDGET");
    if (choice_truncated)
      result.coverage.truncation_reasons.push_back("PLANNER_CHOICE_LIMIT");
    result.status = chosen ? c::SearchStatus::feasible_budget_limit
                           : c::SearchStatus::no_feasible_found_within_budget;
  }
  result.coverage.remaining = result.remaining_search_work;
  result.coverage.scope = "DENOMINATION_PLANNER_V1 searched " + std::to_string(universe.size()) +
                          " of " + std::to_string(job.actions.size()) + " actions";

  // Report alternatives and the chosen plan by job ordinal (ascending).
  const auto to_selected = [&](const Plan &plan) {
    std::vector<c::SelectedAction> selected;
    for (auto i : search.by_ordinal())
      if (plan.bundles[i] > 0)
        selected.push_back({universe[i].ordinal, BundleCount::make(plan.bundles[i]).value()});
    return selected;
  };
  const CurrencyId money_unit = currency.value_or(CurrencyId{});
  for (const auto &alternative : search.alternatives())
    out.alternatives.push_back(
        {to_selected(alternative), alternative.progress, Money{alternative.friction, money_unit}});
  if (chosen) {
    result.selected = to_selected(*chosen);
    result.predicted_progress.amount = chosen->progress;
    result.predicted_friction = Money{chosen->friction, money_unit};
    result.incumbent_validated = true;
  }
  return out;
}
} // namespace atlas::planner
