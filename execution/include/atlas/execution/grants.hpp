// Exact grant conservation and transitions (core-oms spec §6.1–§6.2).
//
// Purpose: create scheduling authority from cumulative entitlement, move it into
// planning, commit the authorized portion and return the remainder exactly once.
//   P + U + G <= T,  amount = consumed + returned + live_remainder  (all >= 0)
// A consumed amount is a transfer to an authorized wave, never resurrected on cancel.
// Ownership: core/scheduler owner. Thread/role: core thread inside a transaction.
// Units: Rational progress in the parent basis. Bounds: one live grant per parent and
// RuntimePolicyV1::live_grants overall. Replay: deterministic.
#pragma once
#include <atlas/execution/planner_port.hpp>
#include <atlas/execution/transaction.hpp>

namespace atlas::execution {

// Live unspent remainder of one grant: amount - consumed - returned.
Rational grant_remainder(const c::Grant &grant);
// Release new authority for every eligible ACTIVE parent (one live grant per parent).
void release_grants(CoreTransaction &txn, const SchedulerPort &scheduler);
// AVAILABLE/IN_PLANNING -> RETURNED; returned += remainder exactly once.
void return_grant(CoreTransaction &txn, const GrantId &id, const std::string &reason);
// IN_PLANNING -> COMMITTED with consumed = authorized progress; remainder returned.
void commit_grant(CoreTransaction &txn, const GrantId &id, Rational consumed);
// IN_PLANNING -> AVAILABLE with bounded retry timer (1,2,4,8,16 ms then 100 ms park).
void retry_grant(CoreTransaction &txn, const GrantId &id, const std::string &reason);
// Check P+U+G<=T and per-grant conservation; returns a violation code or empty.
std::string conservation_violation(const CoreState &state, const ParentRow &parent);
} // namespace atlas::execution
