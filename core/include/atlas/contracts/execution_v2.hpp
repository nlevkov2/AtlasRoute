// Version-two execution projections and native gateway recovery ownership.
// Historical activity and effective economics are distinct. Gateway records omit
// engine parent/progress mappings; only the engine owns a frozen mandate basis.
// These records authorize no ledger mutation, dispatch or automatic correction resume.
#pragma once
#include <atlas/contracts/execution.hpp>

namespace atlas::contracts {
enum class CorrectionState { none, pending_group, reconciling, reconciled };
struct ChildProjectionV2 {
  ChildId id;
  ParentId parent;
  WaveId wave;
  InstrumentId instrument;
  QuantityDomain quantity_domain{};
  std::int64_t original{}, historical_filled{}, economic_filled{}, leaves{},
      maximum_still_fillable{};
  Progress economic_progress;
  std::uint64_t accounting_revision{};
  Money cumulative_fees;
  ChildLifecycle lifecycle{};
  std::optional<std::string> terminal_reason;
  Cancellation cancellation{};
  ExecutionCertainty certainty{};
  std::vector<CommandId> pending_requests;
  SessionKey session;
  WaveReconciliation reconciliation{};
  std::optional<PublicationFence> fence;
};
struct ParentProjectionV2 {
  ParentId id;
  std::uint64_t version{}, configuration_version{}, accounting_revision{};
  CoreSeq cut;
  PublicCursor last_public_cursor;
  ParentLifecycle lifecycle{};
  OperationalCondition condition{};
  std::string reason;
  ClockStamp since;
  std::optional<TerminalOutcome> outcome;
  Progress admitted, confirmed, maximum_still_fillable, unspent_grants, residual;
  Progress historical_executed_progress;
  Money lifetime_expenditure;
  WaveReconciliation reconciliation{};
  CorrectionState correction_state{};
  bool correction_resume_required = false;
  std::vector<ChildProjectionV2> children;
  std::vector<Grant> grants;
  std::vector<RiskRow> deficits;
};
struct GatewayChildAccounting {
  ChildId child;
  InstrumentId instrument;
  QuantityDomain domain{};
  std::int64_t original{}, historical_filled{}, economic_filled{}, leaves{},
      maximum_still_fillable{};
  ChildLifecycle lifecycle{};
  Cancellation cancellation{};
  std::optional<std::string> terminal_reason;
  Money cumulative_fees;
  SessionKey session;
  ContentHash accepted_semantic_hash;
  std::uint64_t accounting_revision{};
};
struct NativeEconomicGroup {
  ExecutionId execution;
  ChildId child;
  std::uint32_t version{};
  InstrumentId target;
  std::int64_t target_quantity{}, cumulative_target_quantity{}, target_leaves{};
  Rational target_price;
  std::vector<PostingLeg> postings;
  std::vector<SettlementPosting> settlements;
  std::vector<Money> cumulative_fees;
  std::optional<PublicationFence> fence;
  std::vector<AllocationView> nonposting_views;
};
struct RetainedEconomicGroup {
  NativeEconomicGroup group;
  ContentHash content;
};
struct ExecutionLineageRecord {
  ExecutionId origin;
  ChildId child;
  InstrumentId instrument;
  QuantityDomain domain{};
  RetainedEconomicGroup original;
  std::int64_t historical_target_quantity{};
  std::optional<RetainedEconomicGroup> active;
  std::int64_t economic_target_quantity{};
  std::vector<CommandId> applied_corrections;
};
// Validate corrected native quantities without reopening terminal order leaves.
Check validate(const ChildProjectionV2 &child);
// Validate corrected progress/residual and monotone terminal/cancellation semantics.
Check validate(const ParentProjectionV2 &parent);
// Validate complete native lineage content and the pinned cash policy by wallet.
Check validate(const ExecutionLineageRecord &lineage, AccountScope scope);
} // namespace atlas::contracts
