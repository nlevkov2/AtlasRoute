// Planning job dispatch, leases, supersession and proposal revalidation/authorization
// (core-oms spec §6.3, §7.1).
//
// Purpose: freeze immutable owned planning snapshots for AVAILABLE grants (oldest
// first, one outstanding job per parent, one physical worker lease), apply worker
// Started/Released notices and results, supersede jobs on control/version/deadline
// changes, and run the full proposal acceptance gate before atomically preparing the
// wave reservation, binding frozen child mappings, committing the grant transfer,
// installing children/wave/source holds/component locks and staging activations.
// A failed gate never reuses the result: the grant returns to AVAILABLE with a stable
// reason and bounded retry.
// Ownership: core owner. Thread/role: core thread inside a transaction.
// Bounds: 12 native children per wave, 64 unresolved waves, 256 active children.
// Replay: worker results are recorded inputs; revalidation is deterministic.
#pragma once
#include <atlas/execution/planner_port.hpp>
#include <atlas/execution/transaction.hpp>

namespace atlas::execution {

// Dispatch at most one job when the worker lease is free.
void dispatch_jobs(CoreTransaction &txn);
// Apply a worker Started/Released notice for the current or a retired lease.
void apply_worker_notice(CoreTransaction &txn, const WorkerNotice &notice);
// Evaluate a result once: stale/duplicate/no-feasible/refused/authorized.
void apply_worker_result(CoreTransaction &txn, const PlanningResultEnvelopeV1 &envelope);
// QUEUED/RUNNING -> SUPERSEDED; result loses authority; buffers retained until release.
void supersede_job(CoreTransaction &txn, const JobId &id, const std::string &cause);
// Canonical digest of a job context (echoed by the worker result envelope).
ContentHash context_digest(const JobContextV1 &context);
} // namespace atlas::execution
