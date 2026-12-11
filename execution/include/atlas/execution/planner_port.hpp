// Planner and scheduler seams consumed by the core (core-oms spec §6.4, §8.8 master).
//
// Purpose: PlannerPort is the pure bounded calculation run on the planning worker from
// an immutable owned PlanningJob; its result is advisory until the core revalidates.
// DirectActionPlanner is the C1 deterministic one-direct-action planner: it selects a
// single native/LAB actionable candidate with exact integer bundles and never reads a
// clock or randomness. SchedulerPort evaluates cumulative entitlement; the built-in
// ReleaseScheduler implements the immediate, TWAP and static-VWAP release arithmetic
// the core needs for grant creation. Adaptive VWAP forecasting and multi-action
// shared-resource search are the scheduling/allocation workstreams' algorithms and
// plug in behind these same ports.
//
// Ownership: core owns the ports and C1 implementations; other workstreams own
// advanced algorithms. Thread/role: PlannerPort::choose runs on the worker thread over
// copied data; SchedulerPort runs on the core thread. Neither mutates core state.
// Units: progress Rational in the parent basis; bundles are integer counts.
// Bounds: search work counted in nodes, at most RuntimePolicyV1::search_nodes.
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <atomic>

namespace atlas::execution {

class PlannerPort {
public:
  virtual ~PlannerPort() = default;
  // Bounded pure choice; checks `cancelled` every 64 counted nodes; no reservation.
  virtual c::PlanningResult choose(const c::PlanningJob &job,
                                   const std::atomic<bool> &cancelled) const = 0;
};

// Deterministic one-direct-action planner for the C1 vertical path.
class DirectActionPlanner final : public PlannerPort {
public:
  // Select the cheapest-friction actionable candidate and the largest legal bundle
  // count fitting the grant, the candidate maximum and every primitive resource.
  c::PlanningResult choose(const c::PlanningJob &job,
                           const std::atomic<bool> &cancelled) const override;
};

// Schedule input: frozen parent schedule plus recorded time and P/U/G (spec §6.4).
struct ScheduleInput {
  c::ScheduleSpec schedule;
  Rational target, confirmed, unresolved, unspent;
  std::int64_t now_ns{};
  Rational atom;
  std::vector<std::uint64_t> volume_bins; // static VWAP prior-bin volumes
};
// Cumulative entitlement and next boundary; cannot create a grant itself.
struct ScheduleDecision {
  Rational entitlement, new_authority;
  std::optional<std::int64_t> next_timer_ns;
  std::string reason;
};

class SchedulerPort {
public:
  virtual ~SchedulerPort() = default;
  // Evaluate cumulative entitlement at recorded time; pure and deterministic.
  virtual Result<ScheduleDecision, std::string> evaluate(const ScheduleInput &input) const = 0;
};

// Immediate/TWAP/static-VWAP cumulative release arithmetic (master §8.8).
class ReleaseScheduler final : public SchedulerPort {
public:
  // Immediate: full target; TWAP: floor_to_atom(T*elapsed/horizon) at equal bins
  // boundaries; static VWAP: cumulative floor_to_atom over prior-bin volume shares.
  Result<ScheduleDecision, std::string> evaluate(const ScheduleInput &input) const override;
};

// Exact cumulative TWAP target at bin k of n (k in 0..n), floored to the atom.
Result<Rational> twap_cumulative(Rational target, Rational atom, std::uint64_t k, std::uint64_t n);
// Exact cumulative static VWAP target after bin k, floored to the atom except the last.
Result<Rational> vwap_cumulative(Rational target, Rational atom,
                                 const std::vector<std::uint64_t> &bins, std::uint64_t k);
} // namespace atlas::execution
