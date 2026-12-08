// Execution, scheduling, planning and API-to-core data contracts. Orthogonal states
// preserve cancellation and UNKNOWN send uncertainty after partial fills. This file
// provides owned proposals/projections only: no planner, reservation, OMS, ledger,
// scheduler, HTTP service or order transport is implemented by these declarations.
#pragma once
#include <atlas/contracts/candidate.hpp>
namespace atlas::contracts {
enum class ParentLifecycle : std::uint8_t {
  active = 1,
  pause_requested = 2,
  paused = 3,
  cancel_requested = 4,
  terminal = 5
};
enum class OperationalCondition : std::uint8_t {
  ready = 1,
  waiting_for_data = 2,
  waiting_for_reconciliation = 3,
  blocked_unknown_child = 4,
  blocked_risk = 5,
  deadline_reached = 6
};
enum class TerminalOutcome : std::uint8_t {
  filled = 1,
  cancelled_with_residual = 2,
  failed_with_residual = 3
};
enum class GrantState : std::uint8_t {
  available = 1,
  in_planning = 2,
  committed = 3,
  returned = 4
};
enum class JobState : std::uint8_t { queued = 1, running = 2, superseded = 3, completed = 4 };
enum class ChildLifecycle : std::uint8_t {
  authorized = 1,
  queued = 2,
  submitted = 3,
  working = 4,
  terminal = 5
};
enum class Cancellation : std::uint8_t {
  none = 1,
  requested = 2,
  pending = 3,
  confirmed = 4,
  rejected = 5
};
enum class ExecutionCertainty : std::uint8_t { not_sent = 1, known = 2, unknown = 3 };
enum class WaveReconciliation : std::uint8_t {
  open = 1,
  private_resolved_public_pending = 2,
  reconciled = 3,
  blocked = 4
};
enum class TransportOutcomeKind : std::uint8_t {
  rejected_before_send = 1,
  zero_bytes_sent = 2,
  partial_possibly_sent = 3,
  frame_submitted = 4,
  transport_failed_unknown = 5
};
enum class Mandate : std::uint8_t {
  close_instrument = 1,
  target_exposure = 2,
  execute_listed_strategy = 3
};
enum class ScheduleAlgorithm : std::uint8_t {
  immediate = 1,
  twap = 2,
  static_vwap = 3,
  adaptive_vwap = 4
};
enum class CompletionPolicy : std::uint8_t { cancel_remainder_at_end = 1, fail_with_residual = 2 };
enum class CoreOperation : std::uint8_t {
  submit_parent = 1,
  pause_parent = 2,
  resume_parent = 3,
  cancel_parent = 4,
  amend_paused_parent = 5,
  create_definition = 6,
  request_rfq = 7,
  read_projection = 8,
  read_snapshot = 9
};
struct ScheduleSpec {
  ScheduleAlgorithm algorithm{};
  CalendarId calendar;
  ClockStamp start, end, deadline;
  Progress maximum_wave;
  std::optional<std::string> benchmark, volume_profile;
  std::string missing_forecast_policy;
};
struct ParentLimits {
  std::vector<OrderLimit> price_guards;
  BasisId participation_basis;
  Rational participation_cap;
  Progress residual_tolerance;
  Money lifetime_fees, cash, margin, gross;
};
struct ParentSpec {
  RunId run;
  ClientId client;
  std::string client_instruction_id;
  Mandate mandate{};
  Side direction{};
  std::optional<InstrumentId> instrument;
  BasisId exposure_basis;
  Progress target;
  std::vector<InstrumentId> allowed_instruments;
  std::optional<std::string> substitution_profile;
  ScheduleSpec schedule;
  ParentLimits limits;
  CompletionPolicy completion{};
};
// PATCH carries only the editable fields; identity/mandate/direction/basis have no
// representation here and cannot be accidentally amended by an API projection.
struct ParentAmendment {
  std::optional<Progress> target;
  std::optional<std::vector<InstrumentId>> allowed_instruments;
  std::optional<ScheduleSpec> schedule;
  std::optional<ParentLimits> limits;
};
// Profile hashes/versions qualify an immutable planning snapshot independently of
// catalog epoch and the package/wire version.
struct ProfileVersion {
  ProfileId id;
  std::uint64_t version{};
  ContentHash content;
};
// A risk row can span several protected factors in a named scenario. Static 1A
// single-factor admission rows remain imported separately; they are not an implicit
// claim that multi-factor partial-fill risk is separable.
struct ScenarioRiskRow {
  std::string row_id, scenario_id, output_unit;
  std::vector<SparseEntry<FactorId>> coefficients;
  Rational current_value, positive_limit, negative_limit;
};
struct Grant {
  GrantId id;
  ParentId parent;
  std::uint64_t parent_version{}, config_version{};
  GrantState state{};
  Progress amount, consumed, returned;
  ClockStamp expiry;
};
struct ChildProjection {
  ChildId id;
  ParentId parent;
  WaveId wave;
  InstrumentId instrument;
  QuantityDomain quantity_domain{};
  std::int64_t original{}, filled{}, leaves{}, maximum_still_fillable{};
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
struct ParentProjection {
  ParentId id;
  std::uint64_t version{}, configuration_version{};
  CoreSeq cut;
  PublicCursor last_public_cursor;
  ParentLifecycle lifecycle{};
  OperationalCondition condition{};
  std::string reason;
  ClockStamp since;
  std::optional<TerminalOutcome> outcome;
  Progress admitted, confirmed, maximum_still_fillable, unspent_grants, residual;
  Money lifetime_expenditure;
  WaveReconciliation reconciliation{};
  std::vector<ChildProjection> children;
  std::vector<Grant> grants;
  std::vector<RiskRow> deficits;
};
// Account-wide planning snapshots retain the imported native cash/position view
// and separate currency balances for futures and broker wallets. Currency equality
// never permits a planner to spend one wallet's cash from the other.
enum class AccountScope : std::uint8_t { futures = 1, broker = 2 };
struct CashAccountSnapshot {
  AccountScope scope{};
  std::vector<Money> balances;
};
struct AccountRiskSnapshot {
  AccountSnapshot native_account;
  std::vector<CashAccountSnapshot> cash_accounts;
  std::uint64_t revision{};
};
// One fractional proxy is selected independently of the twelve native choices.
// Each admitted mode fixes a broker price/depth cut; exposure/fee coefficients
// come only from the named immutable substitution/catalog policy.
struct ProxyMode {
  std::uint32_t mode_id{};
  InstrumentId instrument;
  Side side{};
  OrderLimit limit;
  ShareQty depth_cap;
  std::optional<ShareQty> minimum_quantity;
  FeePolicyId fee_policy;
  std::string substitution_profile;
  BookViewRef source;
};
struct ProxySelection {
  std::uint32_t mode_id{};
  ShareQty share_steps;
};
struct PlanningJob {
  JobId id;
  JobState state{};
  ParentId parent;
  std::uint64_t parent_version{};
  RunId run;
  ContentHash config_hash;
  Grant grant;
  CatalogEpoch catalog;
  std::vector<ProfileVersion> profiles;
  std::vector<CandidateView> actions;
  std::vector<ProxyMode> proxy_modes;
  std::vector<ResourceVersion> resources;
  std::vector<RiskRow> risk;
  std::vector<ScenarioRiskRow> scenario_risk;
  AccountRiskSnapshot account;
  std::vector<AllocatedPrice> admission_prices;
  ClockStamp now, deadline;
  WorkBudget budget;
  CoverageRecord coverage;
  std::string retry_cause;
  DispatchToken dispatch;
  std::uint64_t acknowledged_owner{};
};
struct SelectedAction {
  std::uint32_t action_ordinal{};
  BundleCount bundles;
};
struct PlanningResult {
  JobId job;
  ParentId parent;
  std::uint64_t parent_version{}, grant_config_version{};
  ContentHash config_hash;
  std::vector<SelectedAction> selected;
  std::optional<ProxySelection> proxy;
  bool incumbent_validated{};
  Progress predicted_progress;
  Money predicted_friction;
  std::vector<RiskRow> constraint_summaries;
  SearchStatus status{};
  WorkBudget work;
  CoverageRecord coverage;
  std::uint64_t remaining_search_work{};
  bool exhaustive{};
};
struct SourceHold {
  PrimitiveResourceKey resource;
  NativeQuantity quantity;
  ConflictId conflict;
  bool opaque_component{};
};
struct Reservation {
  ReservationId id;
  ParentId parent;
  WaveId wave;
  std::vector<ChildId> children;
  std::vector<SourceHold> holds;
  Progress maximum_progress;
  Money cash, margin, fees;
  std::vector<PositionQty> inventory;
  std::vector<ScenarioRiskRow> positive_rows, negative_rows;
};
struct AuthorizedChild {
  ChildProjection child;
  OrderLimit limit;
  TimeInForce tif{};
  DispatchToken token;
};
struct SendAttempt {
  AttemptId id;
  ChildId child;
  SessionKey session;
  ConnectionIncarnation connection;
  std::uint64_t intended_begin{}, intended_end{};
};
struct TransportOutcome {
  AttemptId attempt;
  TransportOutcomeKind kind{};
  std::optional<std::pair<std::uint64_t, std::uint64_t>> successful_range;
  std::uint64_t byte_cursor{};
  std::string reason;
};
struct FenceCursor {
  SessionKey session;
  ConnectionIncarnation connection;
  std::uint64_t byte_cursor{};
};
struct FenceAck {
  RunId run;
  BootId boot;
  std::uint64_t generation{};
  std::optional<AttemptId> last_started;
  std::vector<FenceCursor> connections;
  std::vector<AttemptId> affected_attempts;
};
struct PostingLeg {
  PositionQty position;
  AllocatedPrice price;
  std::string posting_role;
};
struct AllocationView {
  std::uint16_t group_ordinal{};
  PositionQty quantity;
  AllocatedPrice price;
  std::string role;
};
struct EconomicExecutionGroup {
  ExecutionId execution;
  ChildId child;
  std::uint32_t version{};
  InstrumentId target;
  std::int64_t target_quantity{}, cumulative_target_quantity{}, target_leaves{};
  Rational target_price;
  std::vector<PostingLeg> postings;
  std::vector<SettlementPosting> settlements;
  std::vector<Money> cumulative_fees;
  Progress exact_progress;
  std::optional<PublicationFence> fence;
  std::vector<AllocationView> nonposting_views;
};
struct ExecutionReport {
  ReportId report;
  ReportSeq transport_sequence;
  std::optional<ExecutionId> economic_execution;
  ChildProjection child;
  std::optional<EconomicExecutionGroup> complete_group;
};
struct Correction {
  ReportId report;
  CommandId correction;
  ChildId child;
  ExecutionId prior_execution;
  std::uint32_t prior_version{};
  std::optional<ExecutionId> replacement;
  std::string reason;
};
struct DefinitionRequest {
  std::string client_definition_id;
  std::uint32_t group{};
  Family shape{};
  std::vector<DefinitionLeg> legs;
};
struct RFQRequest {
  InstrumentId instrument;
  CommandId request;
};
struct CoreCommand {
  CoreOperation operation{};
  ClientId authenticated_client;
  std::string authenticated_scope;
  RunEpoch run_epoch;
  std::string idempotency_key, client_request_id;
  ContentHash semantic_digest;
  std::optional<std::string> original_if_match;
  std::optional<ParentId> resource;
  std::variant<ParentSpec, ParentAmendment, DefinitionRequest, RFQRequest, std::monostate> body;
};
struct CoreOutcome {
  CommandId command;
  std::uint16_t http_status{};
  PublicCursor cursor;
  CoreSeq cut;
  std::optional<ParentProjection> parent;
  std::string code;
};
struct SnapshotProjection {
  RunId run;
  CoreSeq cut;
  PublicCursor last_public_cursor;
  AccountSnapshot account;
  std::vector<CashAccountSnapshot> cash_accounts;
  std::vector<ParentProjection> parents;
  std::vector<ChildProjection> unresolved_children;
  std::vector<std::string> readiness;
};
// Validate rational grant conservation and orthogonal lifecycle representation.
Check validate(const ParentProjection &parent);
// Check report group bounds and settlement conservation; no ledger posting occurs.
Check validate(const EconomicExecutionGroup &group);
// Check clock domains and mandatory parent mandate/schedule fields.
Check validate(const ParentSpec &parent);
// Check proposal status cannot claim exhaustiveness after a budget cutoff.
Check validate(const PlanningResult &result);
} // namespace atlas::contracts
