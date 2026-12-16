// Pure validation of version-two historical/economic projection and lineage records.
// The original execution is immutable, terminal IOC leaves stay zero after a bust,
// and futures settlements are empty under the pinned fees-only cash policy.
// Reducers must separately verify content hashes, mandate mappings and ledger risk.
#include <algorithm>
#include <atlas/contracts/execution_v2.hpp>
#include <set>

namespace atlas::contracts {
// Reject inconsistent child accounting while preserving distinct historical counters.
Check validate(const ChildProjectionV2 &child) {
  if (!child.id.valid() || !child.parent.valid() || !child.instrument.valid() ||
      child.accounting_revision == 0 || child.original <= 0 || child.historical_filled < 0 ||
      child.economic_filled < 0 || child.economic_filled > child.historical_filled ||
      child.historical_filled > child.original || child.leaves < 0 ||
      child.maximum_still_fillable < 0 || child.economic_progress.amount < Rational{} ||
      child.economic_progress.unit.value() == 0)
    return invalid("ECONOMIC_QUANTITY", "/child", "invalid historical/economic native accounting");
  if (child.lifecycle == ChildLifecycle::terminal &&
      (child.leaves != 0 || child.maximum_still_fillable != 0 || !child.terminal_reason))
    return invalid("LIFECYCLE", "/child", "terminal correction cannot create executable leaves");
  return true;
}
// Confirm the exact economic residual; positive residual never retains FILLED outcome.
Check validate(const ParentProjectionV2 &parent) {
  if (!parent.id.valid() || !parent.accounting_revision || parent.admitted.unit.value() == 0 ||
      parent.confirmed.unit != parent.admitted.unit ||
      parent.residual.unit != parent.admitted.unit ||
      parent.historical_executed_progress.unit != parent.admitted.unit ||
      parent.confirmed.amount < Rational{} ||
      parent.confirmed.amount > parent.historical_executed_progress.amount)
    return invalid("PROGRESS_MAPPING", "/parent", "incompatible or invalid economic progress");
  auto residual = subtract(parent.admitted.amount, parent.confirmed.amount);
  if (!residual || parent.residual.amount != std::max(Rational{}, residual.value()))
    return invalid("PROGRESS_MAPPING", "/parent/residual",
                   "residual must reflect corrected progress");
  if (parent.lifecycle == ParentLifecycle::terminal && parent.residual.amount > Rational{} &&
      parent.outcome == TerminalOutcome::filled)
    return invalid("LIFECYCLE", "/parent/outcome",
                   "corrected terminal residual invalidates FILLED");
  for (const auto &child : parent.children) {
    auto checked = validate(child);
    if (!checked)
      return checked;
    if (child.parent != parent.id || child.economic_progress.unit != parent.admitted.unit)
      return invalid("PROGRESS_MAPPING", "/parent/children", "child mandate mapping mismatch");
  }
  return true;
}
// Gateway lineages express native economics only and cannot invent engine progress.
Check validate(const ExecutionLineageRecord &lineage, AccountScope scope) {
  if (!lineage.origin.valid() || !lineage.child.valid() || !lineage.instrument.valid() ||
      lineage.original.group.execution != lineage.origin ||
      lineage.original.group.child != lineage.child || lineage.historical_target_quantity <= 0 ||
      lineage.economic_target_quantity < 0 ||
      lineage.economic_target_quantity > lineage.historical_target_quantity)
    return invalid("EXECUTION_LINEAGE", "/lineage", "invalid immutable origin/native quantities");
  if ((!lineage.active && lineage.economic_target_quantity != 0) ||
      (lineage.active &&
       (lineage.active->group.child != lineage.child ||
        lineage.active->group.target != lineage.instrument ||
        lineage.active->group.target_quantity != lineage.economic_target_quantity)))
    return invalid("EXECUTION_LINEAGE", "/lineage/active_group",
                   "active head differs from native accounting");
  if (scope == AccountScope::futures &&
      (!lineage.original.group.settlements.empty() ||
       (lineage.active && !lineage.active->group.settlements.empty())))
    return invalid("SETTLEMENT_POLICY_MISMATCH", "/lineage/settlements",
                   "futures have no principal/valuation cash settlement");
  std::set<CommandId> corrections;
  for (auto correction : lineage.applied_corrections)
    if (!correction.valid() || !corrections.insert(correction).second)
      return invalid("CORRECTION_IDENTITY", "/lineage/applied_correction_ids",
                     "duplicate or missing correction identity");
  return true;
}
} // namespace atlas::contracts
