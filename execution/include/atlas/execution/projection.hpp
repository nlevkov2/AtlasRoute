// Coherent immutable v2 projections at one committed core cut (core-oms spec §11.2).
//
// Purpose: SnapshotProjectionV2 derives every row from ONE installed root and its
// financial handle: run/epoch/boot/config identities, applied CoreSeq, last public
// cursor, financial revision and account snapshot, ParentProjectionV2 rows, unresolved
// ChildProjectionV2 rows, grants/jobs/waves summaries, source holds, correction
// blockers and readiness. Existing v1 SnapshotProjection embeds v1 types, so this
// explicit v2 wrapper is proposed (spec §13) rather than widening v1 meanings.
// Ownership: core with API owner. Thread/role: built from an immutable root; safe to
// hand to the API reactor. Bounds: unresolved children and live summaries only;
// lifetime history is paginated elsewhere.
#pragma once
#include <atlas/execution/core_state.hpp>

namespace atlas::execution {

struct JobSummary {
  JobId id;
  ParentId parent;
  GrantId grant;
  c::JobState state{};
  std::string stale_cause;
};
struct WaveSummary {
  WaveId id;
  ParentId parent;
  c::WaveReconciliation state{};
  std::size_t children{}, holds{};
};
struct SnapshotProjectionV2 {
  RunId run;
  RunEpoch epoch;
  BootId boot;
  ContentHash config_hash;
  std::uint64_t cut{};
  PublicCursor last_public_cursor;
  std::uint64_t finance_revision{};
  c::AccountRiskSnapshot account;
  RunLifecycle lifecycle{};
  std::vector<c::ParentProjectionV2> parents;
  std::vector<c::ChildProjectionV2> unresolved_children;
  std::vector<c::Grant> live_grants;
  std::vector<JobSummary> jobs;
  std::vector<WaveSummary> waves;
  std::vector<std::string> readiness;
};

// Build the v2 parent row of one parent from the committed root.
c::ParentProjectionV2 project_parent(const CoreState &state, const RuntimePolicyV1 &policy,
                                     const ParentRow &parent);
// Build the v2 child row; terminal_reason is always present for terminal children.
c::ChildProjectionV2 project_child(const CoreState &state, const ParentRow &parent,
                                   const ChildRow &child);
// Build a coherent snapshot from one root and the finance port's account view.
SnapshotProjectionV2 project_snapshot(const CoreState &state, const RuntimePolicyV1 &policy,
                                      const FinancialPort &finance);
} // namespace atlas::execution
