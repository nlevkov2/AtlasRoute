// Engine-owned v2 correction accounting, independent of simulator books/transports.
// Frozen child-to-parent mandate mappings derive progress; gateway counters remain
// historical facts only. Pending groups fence unsent work, complete corrections
// apply recorded economics atomically, and resume always requires reconciliation.
// This component is an integration hook, not a native decoder or a full OMS service.
#pragma once
#include <atlas/contracts/execution_v2.hpp>
#include <atlas/wire/codec.hpp>
#include <map>

namespace atlas::execution {
namespace c = atlas::contracts;
struct ParentAccounting {
  ParentId id;
  BasisId basis;
  Rational admitted, confirmed, historical, residual;
  Rational maximum_still_fillable, unspent_grants, public_holds;
  c::ParentLifecycle lifecycle = c::ParentLifecycle::active;
  std::optional<c::TerminalOutcome> outcome;
  c::CorrectionState correction_state = c::CorrectionState::none;
  bool resume_required = false;
  std::uint64_t accounting_revision = 1;
  std::int64_t deadline_ns = INT64_MAX;
};
struct FrozenChildMapping {
  ChildId child;
  ParentId parent;
  InstrumentId instrument;
  QuantityDomain domain{};
  Rational progress_per_native;
  wire::OrderState native_state;
  c::ExecutionCertainty certainty = c::ExecutionCertainty::known;
  std::uint64_t historical_quantity{}, economic_quantity{};
  Side side = Side::buy;
  ContentHash accepted_semantics;
  std::uint64_t mapping_version = 1;
};
struct AccountingEntry {
  wire::EconomicGroup original;
  wire::Hash original_hash{};
  std::optional<wire::EconomicGroup> active;
  std::optional<wire::Hash> active_hash;
  std::int64_t charged_fee{};
  std::vector<wire::Id> corrections;
};
struct AppliedCorrection {
  wire::Correction association;
  wire::Hash semantic_hash{}, prior_hash{};
  std::optional<wire::Hash> replacement_hash;
};
struct ReplacementGroup {
  wire::EconomicGroup group;
  wire::Hash hash{};
};
struct FragmentRecord {
  wire::Id child{};
  std::uint32_t version{};
  wire::Hash hash{};
  std::vector<std::optional<wire::Bytes>> parts;
};
struct AccountingRecovery {
  unsigned format_version = 2;
  RunId run;
  ContentHash configuration;
  c::AccountScope scope{};
  std::string correction_policy = "ECONOMIC_REVERSAL_PAUSE_V1";
  std::string fee_policy = "RETAIN_CUMULATIVE_CHARGES_V1";
  std::string futures_cash_policy = "FEES_ONLY_NO_SETTLEMENT_V1";
  Money initial_cash, cash, fees, held_margin, reference_gross;
  std::map<InstrumentId, std::int64_t> initial_positions, positions;
  std::map<ParentId, ParentAccounting> parents;
  std::map<ChildId, FrozenChildMapping> children;
  std::map<GrantId, c::Grant> grants;
  std::map<ExecutionId, AccountingEntry> executions;
  std::map<ExecutionId, wire::Hash> retained_group_hashes;
  std::map<CommandId, AppliedCorrection> applied;
  std::map<CommandId, wire::Correction> pending;
  std::map<ExecutionId, ReplacementGroup> replacements;
  std::map<ExecutionId, FragmentRecord> fragments;
  std::uint64_t revision = 1, work_generation = 1;
  bool recovery_required = false, risk_deficit = false;
};
struct WorkToken {
  std::uint64_t accounting_revision{}, generation{};
};
class CorrectionAccounting {
public:
  // Pin wallet/run/config/catalog identity and starting recorded balances/positions.
  CorrectionAccounting(RunId run, ContentHash configuration, c::AccountScope scope, Money cash,
                       std::map<InstrumentId, std::int64_t> positions,
                       std::shared_ptr<const Catalog> catalog, AccountLimits limits,
                       std::size_t record_capacity = 65536, std::size_t retained_bytes = 33554432);
  // Admit an engine-owned parent and its frozen mandate basis before execution inputs.
  c::Check bind_parent(ParentAccounting parent);
  // Bind native child facts to the engine's own parent mapping; no gateway ParentId is trusted.
  c::Check bind_child(FrozenChildMapping child);
  // Retain explicit uncommitted grant ownership for one-time correction revocation.
  c::Check bind_grant(c::Grant grant);
  // Record a distinct original group; the byte hash must match the complete LAB carrier.
  c::Check original(const wire::EconomicGroup &group, wire::Hash content_hash);
  // Quarantine a replacement fragment/group until its validated association is complete.
  c::Check replacement(const wire::EconomicGroup &group, wire::Hash content_hash);
  // Apply a complete bust, or wait atomically for the named replacement group.
  c::Check correction(const wire::Correction &association);
  // Consume one complete LAB private-report frame with bounded fragment assembly.
  c::Check consume(std::span<const std::uint8_t> frame);
  // Reconcile the dispatch fence, pending groups, live reservations and public holds.
  c::Check reconcile(ParentId parent, std::uint64_t acknowledged_generation,
                     bool live_children_reconciled, bool public_holds_reconciled);
  // Resume only a reconciled PAUSED parent after risk/deadline/residual revalidation.
  c::Check resume(ParentId parent, std::int64_t now_ns);
  // Validate an unsent proposal against current account and explicit-resume fences.
  bool can_dispatch(ParentId parent, WorkToken token) const;
  // Freeze the account revision and dispatch generation into a planner/send proposal.
  WorkToken token() const;
  // Return owned checkpoint state; it carries v2 policies and all pending/dedup history.
  AccountingRecovery checkpoint() const;
  // Validate/rebuild a v2 checkpoint before atomically installing its corrected state.
  c::Check restore(const AccountingRecovery &checkpoint);
  // Join a validated gateway v2 recovery blob to independently retained parent/
  // child mappings; missing history or policy mismatch blocks trading atomically.
  c::Check restore_gateway(std::string_view bytes);
  // Read the corrected accounting view; no mark-derived value is treated as cash.
  const AccountingRecovery &state() const;
  // Value active entry prices at explicit marks; missing marks are unavailable, never guessed.
  Result<Rational, ValidationError> valuation(const std::map<InstrumentId, Rational> &marks) const;

private:
  // Rebuild exact positions, recorded settlement cash, fees, progress and reference risk views.
  void rebuild(AccountingRecovery &state) const;
  // Validate/rebuild a parsed gateway candidate without exposing implementation exceptions.
  c::Check rebuild_recovery(AccountingRecovery &candidate) const;
  // Apply one association against a retained active head using a staged state copy.
  void apply(AccountingRecovery &state, const wire::Correction &association) const;
  // Validate group shape/hash/owner/cash policy against the frozen catalog and mapping.
  void validate_group(const AccountingRecovery &state, const wire::EconomicGroup &group,
                      wire::Hash hash) const;
  // Invalidate unsent work immediately while preserving live/UNKNOWN/public reservations.
  void fence(AccountingRecovery &state, ParentId parent, c::CorrectionState condition) const;
  // Bound retained state without evicting correction history needed for dedup/recovery.
  void capacity(const AccountingRecovery &state) const;
  AccountingRecovery state_;
  std::shared_ptr<const Catalog> catalog_;
  AccountLimits limits_;
  std::size_t capacity_, bytes_;
};
} // namespace atlas::execution
