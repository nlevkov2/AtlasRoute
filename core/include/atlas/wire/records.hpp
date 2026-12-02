// Generated owned LAB v1 carriers and ordered field traversal from protocol/lab-v1.json.
// Regenerate with tools/shared/generate_protocol.py; no native object layout is serialized.
#pragma once
#include <atlas/wire/primitives.hpp>
namespace atlas::wire {
// MoneyRecord: ordered, bounded fields; semantics are validated before publication.
struct MoneyRecord {
  std::uint32_t currency_id{};
  std::int64_t amount{};
};
// SessionLimits: ordered, bounded fields; semantics are validated before publication.
struct SessionLimits {
  std::uint64_t heartbeat_interval_ns{};
  std::uint16_t missed_intervals{};
  std::uint32_t new_rate{};
  std::uint32_t new_burst{};
  std::uint32_t control_rate{};
  std::uint32_t control_burst{};
  std::uint32_t command_capacity{};
  std::uint32_t retained_reports{};
  std::uint16_t replay_max_records{};
  std::uint32_t max_frame_bytes{};
};
// ChannelCut: ordered, bounded fields; semantics are validated before publication.
struct ChannelCut {
  std::uint32_t channel_id{};
  std::uint64_t channel_epoch{};
  std::uint64_t packet_sequence{};
  std::uint32_t message_ordinal{};
  std::uint64_t event_ordinal{};
};
// Fence: ordered, bounded fields; semantics are validated before publication.
struct Fence {
  Id fence_id{};
  List<ChannelCut, 128> watermarks{};
};
// RecoveryCut: ordered, bounded fields; semantics are validated before publication.
struct RecoveryCut {
  Id session_id{};
  std::uint64_t session_epoch{};
  std::uint64_t applied_command_seq{};
  std::uint64_t included_report_seq{};
  std::uint64_t account_revision{};
};
// OrderState: ordered, bounded fields; semantics are validated before publication.
struct OrderState {
  std::uint64_t original{};
  std::uint64_t filled{};
  std::uint64_t leaves{};
  std::uint8_t lifecycle{};
  std::optional<std::uint16_t> terminal_reason{};
  std::uint8_t cancel_state{};
  MoneyRecord cumulative_fee{};
};
// UDSLeg: ordered, bounded fields; semantics are validated before publication.
struct UDSLeg {
  Id instrument_id{};
  std::uint8_t side{};
  std::uint64_t ratio{};
};
// OriginalReport: ordered, bounded fields; semantics are validated before publication.
struct OriginalReport {
  std::uint64_t wire_sequence{};
  std::uint16_t type{};
  Blob<60000> body{};
};
// PostingLeg: ordered, bounded fields; semantics are validated before publication.
struct PostingLeg {
  Id instrument_id{};
  std::int64_t position_change{};
  Rational allocated_price{};
  std::uint32_t policy_id{};
};
// Settlement: ordered, bounded fields; semantics are validated before publication.
struct Settlement {
  std::uint32_t currency_id{};
  Rational exact{};
  MoneyRecord rounded{};
  Rational residual{};
};
// AllocationView: ordered, bounded fields; semantics are validated before publication.
struct AllocationView {
  std::uint16_t group_ordinal{};
  Id instrument_id{};
  std::int64_t signed_quantity{};
  Rational price{};
  std::uint32_t policy_id{};
  std::uint8_t role{};
};
// EconomicGroup: ordered, bounded fields; semantics are validated before publication.
struct EconomicGroup {
  Id execution_id{};
  Id child_id{};
  std::uint32_t group_version{};
  Id instrument_id{};
  std::uint64_t target_quantity{};
  Rational target_price{};
  std::uint64_t cumulative_target_quantity{};
  std::uint64_t target_leaves{};
  List<PostingLeg, 128> postings{};
  List<Settlement, 64> settlements{};
  List<MoneyRecord, 8> cumulative_fees{};
  std::optional<Fence> public_fence{};
  List<AllocationView, 128> views{};
};
// SourceTime: ordered, bounded fields; semantics are validated before publication.
struct SourceTime {
  std::uint32_t source_clock_id{};
  std::uint64_t clock_epoch{};
  std::uint8_t domain{};
  std::int64_t value_ns{};
};
// Connect: ordered, bounded fields; semantics are validated before publication.
struct Connect {
  Id session_id{};
  Id client_id{};
  std::uint64_t requested_epoch{};
  std::uint64_t last_report_applied{};
  Hash config_hash{};
  Hash catalog_hash{};
  Blob<256> credential{};
};
// SessionReady: ordered, bounded fields; semantics are validated before publication.
struct SessionReady {
  Id session_id{};
  Id account_id{};
  std::uint64_t next_command_seq{};
  std::uint64_t latest_report_seq{};
  std::uint64_t catalog_epoch{};
  Hash capabilities_hash{};
  SessionLimits limits{};
};
// NewOrder: ordered, bounded fields; semantics are validated before publication.
struct NewOrder {
  Id request_id{};
  Id child_id{};
  Id instrument_id{};
  std::uint64_t catalog_epoch{};
  std::uint64_t definition_version{};
  std::uint8_t side{};
  std::uint8_t order_type{};
  std::uint8_t tif{};
  std::uint64_t quantity{};
  std::int64_t limit_price{};
};
// CancelOrder: ordered, bounded fields; semantics are validated before publication.
struct CancelOrder {
  Id request_id{};
  Id child_id{};
};
// OrderStatus: ordered, bounded fields; semantics are validated before publication.
struct OrderStatus {
  Id request_id{};
  std::optional<Id> child_id{};
};
// ReplayReports: ordered, bounded fields; semantics are validated before publication.
struct ReplayReports {
  Id request_id{};
  std::uint64_t first_report_seq{};
  std::uint64_t last_report_seq{};
  std::uint16_t max_records{};
};
// Heartbeat: ordered, bounded fields; semantics are validated before publication.
struct Heartbeat {
  std::uint64_t heartbeat_id{};
  std::optional<std::uint64_t> echo_id{};
};
// Reject: ordered, bounded fields; semantics are validated before publication.
struct Reject {
  std::optional<Id> request_id{};
  std::optional<Id> child_id{};
  std::optional<std::uint64_t> original_command_seq{};
  std::uint16_t reason{};
  Text<256> detail{};
};
// OrderReport: ordered, bounded fields; semantics are validated before publication.
struct OrderReport {
  Id report_id{};
  Id child_id{};
  std::optional<Id> originating_request{};
  std::optional<std::uint64_t> original_command_seq{};
  OrderState state{};
  std::optional<Fence> publication_fence{};
};
// ExecutionFragment: ordered, bounded fields; semantics are validated before publication.
struct ExecutionFragment {
  Id report_id{};
  Id child_id{};
  Id execution_id{};
  std::uint32_t group_version{};
  std::uint16_t fragment_index{};
  std::uint16_t fragment_count{};
  Hash group_hash{};
  Blob<60000> fragment{};
};
// Correction: ordered, bounded fields; semantics are validated before publication.
struct Correction {
  Id report_id{};
  Id child_id{};
  Id correction_id{};
  Id prior_execution_id{};
  std::uint32_t prior_group_version{};
  std::optional<Id> replacement_execution{};
  std::uint16_t reason{};
};
// ReplayBatch: ordered, bounded fields; semantics are validated before publication.
struct ReplayBatch {
  Id request_id{};
  std::uint64_t first_original_seq{};
  std::uint64_t last_original_seq{};
  List<OriginalReport, 1024> records{};
  bool complete{};
};
// RecoveryRequired: ordered, bounded fields; semantics are validated before publication.
struct RecoveryRequired {
  Id request_id{};
  std::uint16_t reason{};
  std::optional<Id> snapshot_cut_id{};
};
// PublicationFence: ordered, bounded fields; semantics are validated before publication.
struct PublicationFence {
  Id child_id{};
  std::uint64_t terminal_report_seq{};
  Fence fence{};
};
// CreateUDS: ordered, bounded fields; semantics are validated before publication.
struct CreateUDS {
  Id request_id{};
  Id client_definition_id{};
  std::uint32_t group_id{};
  std::uint16_t shape{};
  List<UDSLeg, 26> legs{};
};
// UDSAcknowledgement: ordered, bounded fields; semantics are validated before publication.
struct UDSAcknowledgement {
  Id request_id{};
  Id definition_id{};
  Id instrument_id{};
  bool authoritative_definition_pending{};
};
// RFQ: ordered, bounded fields; semantics are validated before publication.
struct RFQ {
  Id request_id{};
  Id instrument_id{};
};
// RFQAcknowledgement: ordered, bounded fields; semantics are validated before publication.
struct RFQAcknowledgement {
  Id request_id{};
  Id instrument_id{};
  std::uint8_t activation_state{};
  std::optional<std::int64_t> wait_until{};
  std::optional<std::int64_t> active_until{};
  std::uint8_t clock_domain{};
};
// AccountSnapshotRequest: ordered, bounded fields; semantics are validated before publication.
struct AccountSnapshotRequest {
  Id request_id{};
  std::optional<std::uint64_t> after_report_seq{};
};
// RecoverySnapshotChunk: ordered, bounded fields; semantics are validated before publication.
struct RecoverySnapshotChunk {
  Id request_id{};
  Id snapshot_id{};
  RecoveryCut cut{};
  std::uint16_t chunk_index{};
  std::uint16_t chunk_count{};
  Hash total_hash{};
  Blob<60000> content{};
};
// DefinitionChunk: ordered, bounded fields; semantics are validated before publication.
struct DefinitionChunk {
  Id definition_id{};
  std::uint16_t index{};
  std::uint16_t count{};
  Hash whole_hash{};
  Blob<1024> JSON_bytes{};
};
// BookDelta: ordered, bounded fields; semantics are validated before publication.
struct BookDelta {
  Id instrument_id{};
  std::uint64_t definition_version{};
  std::uint64_t instrument_sequence{};
  std::uint8_t domain{};
  std::uint8_t side{};
  std::uint8_t action{};
  std::optional<std::uint16_t> rank{};
  std::optional<std::int64_t> price{};
  std::optional<std::uint64_t> quantity{};
};
// Trade: ordered, bounded fields; semantics are validated before publication.
struct Trade {
  Id instrument_id{};
  std::uint64_t definition_version{};
  std::uint64_t instrument_sequence{};
  std::optional<Id> trade_id{};
  std::int64_t price{};
  std::uint64_t quantity{};
  std::uint8_t quantity_domain{};
  std::optional<SourceTime> event_time{};
  std::optional<Id> correction_ref{};
  std::uint8_t volume_role{};
};
// SecurityStatus: ordered, bounded fields; semantics are validated before publication.
struct SecurityStatus {
  std::optional<Id> instrument_id{};
  std::optional<std::uint32_t> product_group_id{};
  std::uint16_t raw_state{};
  std::uint8_t normalized_state{};
  std::uint16_t permission_bits{};
  std::optional<std::uint8_t> activation_state{};
  std::uint64_t capability_version{};
};
// EventEnd: ordered, bounded fields; semantics are validated before publication.
struct EventEnd {
  std::uint32_t preceding_record_count{};
  std::uint64_t catalog_epoch{};
};
// SnapshotRequest: ordered, bounded fields; semantics are validated before publication.
struct SnapshotRequest {
  List<Id, 128> scope{};
  std::optional<ChannelCut> after_cut{};
};
// SnapshotChunk: ordered, bounded fields; semantics are validated before publication.
struct SnapshotChunk {
  Id snapshot_id{};
  ChannelCut cut{};
  std::uint16_t index{};
  std::uint16_t count{};
  Hash whole_hash{};
  Blob<60000> content{};
};
// SnapshotComplete: ordered, bounded fields; semantics are validated before publication.
struct SnapshotComplete {
  Id snapshot_id{};
  ChannelCut cut{};
  Hash whole_hash{};
};
// RecoveryReject: ordered, bounded fields; semantics are validated before publication.
struct RecoveryReject {
  std::uint16_t reason{};
  Text<256> detail{};
};
// ClockStamp: ordered, bounded fields; semantics are validated before publication.
struct ClockStamp {
  Id host_id{};
  Id boot_id{};
  std::uint32_t clock_id{};
  std::uint64_t clock_epoch{};
  std::uint8_t domain{};
  std::int64_t value_ns{};
  std::optional<Id> mapping_id{};
};
// EntityRef: ordered, bounded fields; semantics are validated before publication.
struct EntityRef {
  std::uint16_t kind{};
  Id id{};
};
// TraceNode: ordered, bounded fields; semantics are validated before publication.
struct TraceNode {
  Id node_id{};
  std::uint32_t producer_id{};
  std::uint64_t owner_sequence{};
  Id trace_id{};
  std::optional<std::uint64_t> core_sequence{};
  std::uint16_t stage{};
  ClockStamp stamp{};
  List<EntityRef, 128> entities{};
  std::uint16_t outcome{};
  Text<256> reason{};
  std::optional<ChannelCut> cut{};
  std::optional<std::int64_t> value{};
};
// TraceEdge: ordered, bounded fields; semantics are validated before publication.
struct TraceEdge {
  Id source{};
  Id destination{};
  std::uint8_t kind{};
  std::uint8_t quality{};
  Text<256> reason{};
};
// ClockMapping: ordered, bounded fields; semantics are validated before publication.
struct ClockMapping {
  Id mapping_id{};
  ClockStamp monotonic{};
  ClockStamp realtime{};
  std::int64_t valid_from{};
  std::int64_t valid_until{};
  Text<64> timescale{};
  Text<64> leap_smear{};
  std::uint64_t offset_error_ns{};
  std::uint64_t drift_error_ns{};
  std::uint64_t mapping_version{};
};
// Health: ordered, bounded fields; semantics are validated before publication.
struct Health {
  std::uint32_t producer_id{};
  std::uint64_t health_sequence{};
  ClockStamp stamp{};
  Text<64> component{};
  Text<128> scope{};
  std::uint8_t state{};
  Text<256> reason{};
  std::uint64_t queue_high_water{};
  std::uint64_t pool_high_water{};
  std::uint64_t loss_count{};
  std::uint64_t sealed_watermark{};
  std::uint64_t spool_bytes{};
  std::uint8_t upload_state{};
  std::optional<std::uint64_t> captured_length{};
  std::optional<std::uint64_t> original_length{};
  std::optional<std::uint64_t> capture_drops{};
  Text<128> unavailable_reason{};
  std::uint8_t clock_quality{};
};
// JournalInput: ordered, bounded fields; semantics are validated before publication.
struct JournalInput {
  std::uint16_t schema_kind{};
  Blob<33554426> canonical_json{};
};
// JournalFragment: ordered, bounded fields; semantics are validated before publication.
struct JournalFragment {
  Id group_id{};
  std::uint32_t group_version{};
  std::uint16_t index{};
  std::uint16_t count{};
  std::uint16_t logical_type{};
  Hash whole_hash{};
  Blob<60000> fragment{};
};
// Dequeue: ordered, bounded fields; semantics are validated before publication.
struct Dequeue {
  std::uint64_t core_sequence{};
  std::uint32_t producer_id{};
  Id input_id{};
  std::uint64_t owner_sequence{};
  ClockStamp applied_at{};
};
// Timer: ordered, bounded fields; semantics are validated before publication.
struct Timer {
  Id timer_id{};
  ClockStamp scheduled{};
  ClockStamp fired{};
  std::optional<Id> parent_id{};
};
// ChosenCopy: ordered, bounded fields; semantics are validated before publication.
struct ChosenCopy {
  std::uint32_t channel_id{};
  std::uint64_t channel_epoch{};
  std::uint64_t packet_sequence{};
  std::uint32_t message_ordinal{};
  Id chosen_observation{};
  List<Id, 16> all_observations{};
  Hash canonical_hash{};
};
// WorkerResult: ordered, bounded fields; semantics are validated before publication.
struct WorkerResult {
  Id job_id{};
  Hash result_hash{};
  std::uint64_t examined{};
  std::uint64_t remaining{};
  std::uint8_t status{};
};
enum class SideCode : std::uint16_t { buy_value = 1, sell_value = 2 };
enum class OrderTypeCode : std::uint16_t { limit_value = 1 };
enum class TIFCode : std::uint16_t { ioc_value = 1, day_value = 2 };
enum class BookDomainCode : std::uint16_t { explicit_value = 1, disseminated_implied_value = 2 };
enum class BookOperationCode : std::uint16_t {
  insert_rank_value = 1,
  change_rank_value = 2,
  delete_rank_value = 3,
  delete_from_rank_value = 4,
  clear_side_value = 5,
  upsert_price_value = 6,
  delete_price_value = 7
};
enum class ClockDomainCode : std::uint16_t {
  local_monotonic_value = 1,
  utc_realtime_value = 2,
  exchange_reported_value = 3,
  virtual_logical_value = 4
};
enum class VolumeRoleCode : std::uint16_t {
  canonical_native_value = 1,
  leg_representation_value = 2,
  non_benchmark_value = 3
};
enum class GatewayLifecycleCode : std::uint16_t {
  accepted_value = 1,
  working_value = 2,
  terminal_value = 3
};
enum class CancellationCode : std::uint16_t {
  none_value = 1,
  requested_value = 2,
  pending_value = 3,
  confirmed_value = 4,
  rejected_value = 5
};
enum class ActivationCode : std::uint16_t {
  inactive_value = 1,
  waiting_value = 2,
  active_value = 3
};
enum class TradingStateCode : std::uint16_t {
  unknown_value = 1,
  closed_value = 2,
  preopen_value = 3,
  open_value = 4,
  halted_value = 5,
  expired_value = 6
};
enum class AllocationRoleCode : std::uint16_t { summary_value = 1, leg_value = 2, group_value = 3 };
enum class StageCode : std::uint16_t {
  first_fragment_value = 1,
  final_required_byte_value = 2,
  decode_value = 3,
  event_assembly_ready_value = 4,
  complete_event_commit_value = 5,
  invalidation_value = 6,
  direct_publication_value = 7,
  implied_refresh_start_value = 8,
  implied_refresh_end_value = 9,
  coverage_publication_value = 10,
  callback_receive_value = 11,
  strategy_emit_direct_value = 12,
  strategy_emit_normalized_value = 13,
  api_receive_value = 14,
  api_queue_value = 15,
  core_apply_value = 16,
  parent_create_value = 17,
  response_delivery_value = 18,
  timer_fire_value = 19,
  grant_create_value = 20,
  grant_return_value = 21,
  worker_enqueue_value = 22,
  worker_start_value = 23,
  worker_end_value = 24,
  result_receive_value = 25,
  revalidation_value = 26,
  reservation_accept_value = 27,
  reservation_reject_value = 28,
  journal_enqueue_value = 29,
  session_enqueue_value = 30,
  send_call_begin_value = 31,
  send_call_end_value = 32,
  partial_range_value = 33,
  software_tx_value = 34,
  private_final_byte_value = 35,
  private_decode_value = 36,
  ack_receipt_value = 37,
  fill_value = 38,
  correction_value = 39,
  cancellation_value = 40,
  child_terminal_value = 41,
  public_fence_satisfied_value = 42,
  g0_value = 43,
  g1_value = 44,
  o0_value = 45,
  o1_value = 46,
  a0_value = 47,
  a1_value = 48,
  m0_value = 49,
  m1_value = 50,
  capture_probe_value = 51,
  capture_heartbeat_value = 52,
  capture_fault_value = 53,
  queue_loss_value = 54,
  stop_request_value = 55,
  fence_ack_value = 56,
  stop_commit_value = 57,
  seal_watermark_value = 58,
  drain_watermark_value = 59,
  clock_mapping_change_value = 60
};
enum class QuantityDomainCode : std::uint16_t {
  contract_value = 1,
  share_step_value = 2,
  spot_base_step_value = 3
};
enum class UDSShapeCode : std::uint16_t {
  option_calendar_value = 1,
  vertical_value = 2,
  diagonal_value = 3,
  straddle_value = 4,
  strangle_value = 5,
  double_value = 6,
  guts_value = 7,
  risk_reversal_value = 8,
  sa_value = 9,
  gd_value = 10
};
enum class EntityKindCode : std::uint16_t {
  event_value = 1,
  view_value = 2,
  command_value = 3,
  parent_value = 4,
  child_value = 5,
  grant_value = 6,
  job_value = 7,
  reservation_value = 8,
  execution_value = 9,
  packet_value = 10,
  span_value = 11
};
enum class TraceEdgeKindCode : std::uint16_t {
  causes_value = 1,
  uses_view_value = 2,
  authorizes_value = 3,
  delivers_value = 4,
  posts_value = 5,
  observes_value = 6,
  correction_value = 7,
  publication_value = 8
};
enum class CorrelationQualityCode : std::uint16_t {
  exact_value = 1,
  aggregated_value = 2,
  inferred_value = 3,
  ambiguous_value = 4,
  unmatched_value = 5
};
enum class TraceOutcomeCode : std::uint16_t {
  ok_value = 1,
  rejected_value = 2,
  unsent_value = 3,
  partial_possibly_sent_value = 4,
  unknown_value = 5,
  invalidated_value = 6,
  superseded_value = 7,
  failed_value = 8,
  waiting_value = 9
};
enum class HealthStateCode : std::uint16_t {
  ready_value = 1,
  degraded_value = 2,
  failed_value = 3,
  stopping_value = 4
};
enum class UploadStateCode : std::uint16_t {
  idle_value = 1,
  pending_value = 2,
  complete_value = 3,
  failed_value = 4
};
enum class ClockQualityCode : std::uint16_t {
  exact_local_value = 1,
  mapped_value = 2,
  unavailable_value = 3,
  invalid_value = 4
};
enum class SearchStatusCode : std::uint16_t {
  optimal_in_stated_universe_value = 1,
  infeasible_in_stated_universe_value = 2,
  feasible_budget_limit_value = 3,
  no_feasible_found_within_budget_value = 4,
  stale_input_value = 5,
  invalid_input_value = 6
};
enum class ReasonCode : std::uint16_t {
  invalid_request_value = 1,
  wrong_segment_value = 2,
  invalid_quantity_value = 3,
  invalid_price_value = 4,
  unsupported_tif_value = 5,
  unsupported_definition_value = 6,
  session_not_ready_value = 7,
  sequence_gap_value = 8,
  integrity_fault_value = 9,
  snapshot_required_value = 10,
  simulator_capacity_exceeded_value = 11,
  capacity_exceeded_value = 12,
  unknown_child_value = 13,
  risk_refused_value = 14,
  not_open_value = 15,
  unsupported_version_value = 16,
  config_mismatch_value = 17,
  cancel_rejected_value = 18,
  invalid_correction_value = 19,
  recovery_incomplete_value = 20
};
enum class TerminalReasonCode : std::uint16_t {
  filled_value = 1,
  ioc_remainder_cancelled_value = 2,
  user_cancelled_value = 3,
  day_expired_value = 4,
  rejected_value = 5,
  session_reset_value = 6,
  instrument_closed_value = 7
};
enum class CorrectionReasonCode : std::uint16_t {
  trade_bust_value = 1,
  price_adjustment_value = 2,
  quantity_adjustment_value = 3,
  allocation_adjustment_value = 4
};
using GatewayPayload =
    std::variant<Connect, SessionReady, NewOrder, CancelOrder, OrderStatus, ReplayReports,
                 Heartbeat, Reject, OrderReport, ExecutionFragment, Correction, ReplayBatch,
                 RecoveryRequired, PublicationFence, CreateUDS, UDSAcknowledgement, RFQ,
                 RFQAcknowledgement, AccountSnapshotRequest, RecoverySnapshotChunk>;
using MarketPayload = std::variant<DefinitionChunk, BookDelta, Trade, SecurityStatus, EventEnd>;
using RecoveryPayload =
    std::variant<SnapshotRequest, SnapshotChunk, SnapshotComplete, RecoveryReject>;
using JournalPayload = std::variant<JournalInput, TraceNode, TraceEdge, ClockMapping, Health,
                                    Dequeue, Timer, ChosenCopy, WorkerResult, JournalFragment>;
} // namespace atlas::wire
