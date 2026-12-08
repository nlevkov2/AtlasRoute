// Generated named JSON projection of reviewed binary fields; integers >=64 bits
// remain decimal strings. This is used only by the non-sending fixture exporter.
[[maybe_unused]] Json project_record(const MoneyRecord &v);
[[maybe_unused]] Json project_record(const SessionLimits &v);
[[maybe_unused]] Json project_record(const ChannelCut &v);
[[maybe_unused]] Json project_record(const Fence &v);
[[maybe_unused]] Json project_record(const RecoveryCut &v);
[[maybe_unused]] Json project_record(const OrderState &v);
[[maybe_unused]] Json project_record(const UDSLeg &v);
[[maybe_unused]] Json project_record(const OriginalReport &v);
[[maybe_unused]] Json project_record(const PostingLeg &v);
[[maybe_unused]] Json project_record(const Settlement &v);
[[maybe_unused]] Json project_record(const AllocationView &v);
[[maybe_unused]] Json project_record(const EconomicGroup &v);
[[maybe_unused]] Json project_record(const SourceTime &v);
[[maybe_unused]] Json project_record(const Connect &v);
[[maybe_unused]] Json project_record(const SessionReady &v);
[[maybe_unused]] Json project_record(const NewOrder &v);
[[maybe_unused]] Json project_record(const CancelOrder &v);
[[maybe_unused]] Json project_record(const OrderStatus &v);
[[maybe_unused]] Json project_record(const ReplayReports &v);
[[maybe_unused]] Json project_record(const Heartbeat &v);
[[maybe_unused]] Json project_record(const Reject &v);
[[maybe_unused]] Json project_record(const OrderReport &v);
[[maybe_unused]] Json project_record(const ExecutionFragment &v);
[[maybe_unused]] Json project_record(const Correction &v);
[[maybe_unused]] Json project_record(const ReplayBatch &v);
[[maybe_unused]] Json project_record(const RecoveryRequired &v);
[[maybe_unused]] Json project_record(const PublicationFence &v);
[[maybe_unused]] Json project_record(const CreateUDS &v);
[[maybe_unused]] Json project_record(const UDSAcknowledgement &v);
[[maybe_unused]] Json project_record(const RFQ &v);
[[maybe_unused]] Json project_record(const RFQAcknowledgement &v);
[[maybe_unused]] Json project_record(const AccountSnapshotRequest &v);
[[maybe_unused]] Json project_record(const RecoverySnapshotChunk &v);
[[maybe_unused]] Json project_record(const DefinitionChunk &v);
[[maybe_unused]] Json project_record(const BookDelta &v);
[[maybe_unused]] Json project_record(const Trade &v);
[[maybe_unused]] Json project_record(const SecurityStatus &v);
[[maybe_unused]] Json project_record(const EventEnd &v);
[[maybe_unused]] Json project_record(const SnapshotRequest &v);
[[maybe_unused]] Json project_record(const SnapshotChunk &v);
[[maybe_unused]] Json project_record(const SnapshotComplete &v);
[[maybe_unused]] Json project_record(const RecoveryReject &v);
[[maybe_unused]] Json project_record(const ClockStamp &v);
[[maybe_unused]] Json project_record(const EntityRef &v);
[[maybe_unused]] Json project_record(const TraceNode &v);
[[maybe_unused]] Json project_record(const TraceEdge &v);
[[maybe_unused]] Json project_record(const ClockMapping &v);
[[maybe_unused]] Json project_record(const Health &v);
[[maybe_unused]] Json project_record(const JournalInput &v);
[[maybe_unused]] Json project_record(const JournalFragment &v);
[[maybe_unused]] Json project_record(const Dequeue &v);
[[maybe_unused]] Json project_record(const Timer &v);
[[maybe_unused]] Json project_record(const ChosenCopy &v);
[[maybe_unused]] Json project_record(const WorkerResult &v);
// Route an owned composite value through its named projection overload.
template<class T> requires (!std::is_integral_v<T>) Json project(const T &v) { return project_record(v); }
// Export every material MoneyRecord field under its registry name.
[[maybe_unused]] Json project_record(const MoneyRecord &v) { return Json{{"currency_id",project(v.currency_id)},{"amount",project(v.amount)}}; }
// Export every material SessionLimits field under its registry name.
[[maybe_unused]] Json project_record(const SessionLimits &v) { return Json{{"heartbeat_interval_ns",project(v.heartbeat_interval_ns)},{"missed_intervals",project(v.missed_intervals)},{"new_rate",project(v.new_rate)},{"new_burst",project(v.new_burst)},{"control_rate",project(v.control_rate)},{"control_burst",project(v.control_burst)},{"command_capacity",project(v.command_capacity)},{"retained_reports",project(v.retained_reports)},{"replay_max_records",project(v.replay_max_records)},{"max_frame_bytes",project(v.max_frame_bytes)}}; }
// Export every material ChannelCut field under its registry name.
[[maybe_unused]] Json project_record(const ChannelCut &v) { return Json{{"channel_id",project(v.channel_id)},{"channel_epoch",project(v.channel_epoch)},{"packet_sequence",project(v.packet_sequence)},{"message_ordinal",project(v.message_ordinal)},{"event_ordinal",project(v.event_ordinal)}}; }
// Export every material Fence field under its registry name.
[[maybe_unused]] Json project_record(const Fence &v) { return Json{{"fence_id",project(v.fence_id)},{"watermarks",project(v.watermarks)}}; }
// Export every material RecoveryCut field under its registry name.
[[maybe_unused]] Json project_record(const RecoveryCut &v) { return Json{{"session_id",project(v.session_id)},{"session_epoch",project(v.session_epoch)},{"applied_command_seq",project(v.applied_command_seq)},{"included_report_seq",project(v.included_report_seq)},{"account_revision",project(v.account_revision)}}; }
// Export every material OrderState field under its registry name.
[[maybe_unused]] Json project_record(const OrderState &v) { return Json{{"original",project(v.original)},{"filled",project(v.filled)},{"leaves",project(v.leaves)},{"lifecycle",project(v.lifecycle)},{"terminal_reason",project(v.terminal_reason)},{"cancel_state",project(v.cancel_state)},{"cumulative_fee",project(v.cumulative_fee)}}; }
// Export every material UDSLeg field under its registry name.
[[maybe_unused]] Json project_record(const UDSLeg &v) { return Json{{"instrument_id",project(v.instrument_id)},{"side",project(v.side)},{"ratio",project(v.ratio)}}; }
// Export every material OriginalReport field under its registry name.
[[maybe_unused]] Json project_record(const OriginalReport &v) { return Json{{"wire_sequence",project(v.wire_sequence)},{"type",project(v.type)},{"body",project(v.body)}}; }
// Export every material PostingLeg field under its registry name.
[[maybe_unused]] Json project_record(const PostingLeg &v) { return Json{{"instrument_id",project(v.instrument_id)},{"position_change",project(v.position_change)},{"allocated_price",project(v.allocated_price)},{"policy_id",project(v.policy_id)}}; }
// Export every material Settlement field under its registry name.
[[maybe_unused]] Json project_record(const Settlement &v) { return Json{{"currency_id",project(v.currency_id)},{"exact",project(v.exact)},{"rounded",project(v.rounded)},{"residual",project(v.residual)}}; }
// Export every material AllocationView field under its registry name.
[[maybe_unused]] Json project_record(const AllocationView &v) { return Json{{"group_ordinal",project(v.group_ordinal)},{"instrument_id",project(v.instrument_id)},{"signed_quantity",project(v.signed_quantity)},{"price",project(v.price)},{"policy_id",project(v.policy_id)},{"role",project(v.role)}}; }
// Export every material EconomicGroup field under its registry name.
[[maybe_unused]] Json project_record(const EconomicGroup &v) { return Json{{"execution_id",project(v.execution_id)},{"child_id",project(v.child_id)},{"group_version",project(v.group_version)},{"instrument_id",project(v.instrument_id)},{"target_quantity",project(v.target_quantity)},{"target_price",project(v.target_price)},{"cumulative_target_quantity",project(v.cumulative_target_quantity)},{"target_leaves",project(v.target_leaves)},{"postings",project(v.postings)},{"settlements",project(v.settlements)},{"cumulative_fees",project(v.cumulative_fees)},{"public_fence",project(v.public_fence)},{"views",project(v.views)}}; }
// Export every material SourceTime field under its registry name.
[[maybe_unused]] Json project_record(const SourceTime &v) { return Json{{"source_clock_id",project(v.source_clock_id)},{"clock_epoch",project(v.clock_epoch)},{"domain",project(v.domain)},{"value_ns",project(v.value_ns)}}; }
// Export every material Connect field under its registry name.
[[maybe_unused]] Json project_record(const Connect &v) { return Json{{"session_id",project(v.session_id)},{"client_id",project(v.client_id)},{"requested_epoch",project(v.requested_epoch)},{"last_report_applied",project(v.last_report_applied)},{"config_hash",project(v.config_hash)},{"catalog_hash",project(v.catalog_hash)},{"credential",project(v.credential)}}; }
// Export every material SessionReady field under its registry name.
[[maybe_unused]] Json project_record(const SessionReady &v) { return Json{{"session_id",project(v.session_id)},{"account_id",project(v.account_id)},{"next_command_seq",project(v.next_command_seq)},{"latest_report_seq",project(v.latest_report_seq)},{"catalog_epoch",project(v.catalog_epoch)},{"capabilities_hash",project(v.capabilities_hash)},{"limits",project(v.limits)}}; }
// Export every material NewOrder field under its registry name.
[[maybe_unused]] Json project_record(const NewOrder &v) { return Json{{"request_id",project(v.request_id)},{"child_id",project(v.child_id)},{"instrument_id",project(v.instrument_id)},{"catalog_epoch",project(v.catalog_epoch)},{"definition_version",project(v.definition_version)},{"side",project(v.side)},{"order_type",project(v.order_type)},{"tif",project(v.tif)},{"quantity",project(v.quantity)},{"limit_price",project(v.limit_price)}}; }
// Export every material CancelOrder field under its registry name.
[[maybe_unused]] Json project_record(const CancelOrder &v) { return Json{{"request_id",project(v.request_id)},{"child_id",project(v.child_id)}}; }
// Export every material OrderStatus field under its registry name.
[[maybe_unused]] Json project_record(const OrderStatus &v) { return Json{{"request_id",project(v.request_id)},{"child_id",project(v.child_id)}}; }
// Export every material ReplayReports field under its registry name.
[[maybe_unused]] Json project_record(const ReplayReports &v) { return Json{{"request_id",project(v.request_id)},{"first_report_seq",project(v.first_report_seq)},{"last_report_seq",project(v.last_report_seq)},{"max_records",project(v.max_records)}}; }
// Export every material Heartbeat field under its registry name.
[[maybe_unused]] Json project_record(const Heartbeat &v) { return Json{{"heartbeat_id",project(v.heartbeat_id)},{"echo_id",project(v.echo_id)}}; }
// Export every material Reject field under its registry name.
[[maybe_unused]] Json project_record(const Reject &v) { return Json{{"request_id",project(v.request_id)},{"child_id",project(v.child_id)},{"original_command_seq",project(v.original_command_seq)},{"reason",project(v.reason)},{"detail",project(v.detail)}}; }
// Export every material OrderReport field under its registry name.
[[maybe_unused]] Json project_record(const OrderReport &v) { return Json{{"report_id",project(v.report_id)},{"child_id",project(v.child_id)},{"originating_request",project(v.originating_request)},{"original_command_seq",project(v.original_command_seq)},{"state",project(v.state)},{"publication_fence",project(v.publication_fence)}}; }
// Export every material ExecutionFragment field under its registry name.
[[maybe_unused]] Json project_record(const ExecutionFragment &v) { return Json{{"report_id",project(v.report_id)},{"child_id",project(v.child_id)},{"execution_id",project(v.execution_id)},{"group_version",project(v.group_version)},{"fragment_index",project(v.fragment_index)},{"fragment_count",project(v.fragment_count)},{"group_hash",project(v.group_hash)},{"fragment",project(v.fragment)}}; }
// Export every material Correction field under its registry name.
[[maybe_unused]] Json project_record(const Correction &v) { return Json{{"report_id",project(v.report_id)},{"child_id",project(v.child_id)},{"correction_id",project(v.correction_id)},{"prior_execution_id",project(v.prior_execution_id)},{"prior_group_version",project(v.prior_group_version)},{"replacement_execution",project(v.replacement_execution)},{"reason",project(v.reason)}}; }
// Export every material ReplayBatch field under its registry name.
[[maybe_unused]] Json project_record(const ReplayBatch &v) { return Json{{"request_id",project(v.request_id)},{"first_original_seq",project(v.first_original_seq)},{"last_original_seq",project(v.last_original_seq)},{"records",project(v.records)},{"complete",project(v.complete)}}; }
// Export every material RecoveryRequired field under its registry name.
[[maybe_unused]] Json project_record(const RecoveryRequired &v) { return Json{{"request_id",project(v.request_id)},{"reason",project(v.reason)},{"snapshot_cut_id",project(v.snapshot_cut_id)}}; }
// Export every material PublicationFence field under its registry name.
[[maybe_unused]] Json project_record(const PublicationFence &v) { return Json{{"child_id",project(v.child_id)},{"terminal_report_seq",project(v.terminal_report_seq)},{"fence",project(v.fence)}}; }
// Export every material CreateUDS field under its registry name.
[[maybe_unused]] Json project_record(const CreateUDS &v) { return Json{{"request_id",project(v.request_id)},{"client_definition_id",project(v.client_definition_id)},{"group_id",project(v.group_id)},{"shape",project(v.shape)},{"legs",project(v.legs)}}; }
// Export every material UDSAcknowledgement field under its registry name.
[[maybe_unused]] Json project_record(const UDSAcknowledgement &v) { return Json{{"request_id",project(v.request_id)},{"definition_id",project(v.definition_id)},{"instrument_id",project(v.instrument_id)},{"authoritative_definition_pending",project(v.authoritative_definition_pending)}}; }
// Export every material RFQ field under its registry name.
[[maybe_unused]] Json project_record(const RFQ &v) { return Json{{"request_id",project(v.request_id)},{"instrument_id",project(v.instrument_id)}}; }
// Export every material RFQAcknowledgement field under its registry name.
[[maybe_unused]] Json project_record(const RFQAcknowledgement &v) { return Json{{"request_id",project(v.request_id)},{"instrument_id",project(v.instrument_id)},{"activation_state",project(v.activation_state)},{"wait_until",project(v.wait_until)},{"active_until",project(v.active_until)},{"clock_domain",project(v.clock_domain)}}; }
// Export every material AccountSnapshotRequest field under its registry name.
[[maybe_unused]] Json project_record(const AccountSnapshotRequest &v) { return Json{{"request_id",project(v.request_id)},{"after_report_seq",project(v.after_report_seq)}}; }
// Export every material RecoverySnapshotChunk field under its registry name.
[[maybe_unused]] Json project_record(const RecoverySnapshotChunk &v) { return Json{{"request_id",project(v.request_id)},{"snapshot_id",project(v.snapshot_id)},{"cut",project(v.cut)},{"chunk_index",project(v.chunk_index)},{"chunk_count",project(v.chunk_count)},{"total_hash",project(v.total_hash)},{"content",project(v.content)}}; }
// Export every material DefinitionChunk field under its registry name.
[[maybe_unused]] Json project_record(const DefinitionChunk &v) { return Json{{"definition_id",project(v.definition_id)},{"index",project(v.index)},{"count",project(v.count)},{"whole_hash",project(v.whole_hash)},{"JSON_bytes",project(v.JSON_bytes)}}; }
// Export every material BookDelta field under its registry name.
[[maybe_unused]] Json project_record(const BookDelta &v) { return Json{{"instrument_id",project(v.instrument_id)},{"definition_version",project(v.definition_version)},{"instrument_sequence",project(v.instrument_sequence)},{"domain",project(v.domain)},{"side",project(v.side)},{"action",project(v.action)},{"rank",project(v.rank)},{"price",project(v.price)},{"quantity",project(v.quantity)}}; }
// Export every material Trade field under its registry name.
[[maybe_unused]] Json project_record(const Trade &v) { return Json{{"instrument_id",project(v.instrument_id)},{"definition_version",project(v.definition_version)},{"instrument_sequence",project(v.instrument_sequence)},{"trade_id",project(v.trade_id)},{"price",project(v.price)},{"quantity",project(v.quantity)},{"quantity_domain",project(v.quantity_domain)},{"event_time",project(v.event_time)},{"correction_ref",project(v.correction_ref)},{"volume_role",project(v.volume_role)}}; }
// Export every material SecurityStatus field under its registry name.
[[maybe_unused]] Json project_record(const SecurityStatus &v) { return Json{{"instrument_id",project(v.instrument_id)},{"product_group_id",project(v.product_group_id)},{"raw_state",project(v.raw_state)},{"normalized_state",project(v.normalized_state)},{"permission_bits",project(v.permission_bits)},{"activation_state",project(v.activation_state)},{"capability_version",project(v.capability_version)}}; }
// Export every material EventEnd field under its registry name.
[[maybe_unused]] Json project_record(const EventEnd &v) { return Json{{"preceding_record_count",project(v.preceding_record_count)},{"catalog_epoch",project(v.catalog_epoch)}}; }
// Export every material SnapshotRequest field under its registry name.
[[maybe_unused]] Json project_record(const SnapshotRequest &v) { return Json{{"scope",project(v.scope)},{"after_cut",project(v.after_cut)}}; }
// Export every material SnapshotChunk field under its registry name.
[[maybe_unused]] Json project_record(const SnapshotChunk &v) { return Json{{"snapshot_id",project(v.snapshot_id)},{"cut",project(v.cut)},{"index",project(v.index)},{"count",project(v.count)},{"whole_hash",project(v.whole_hash)},{"content",project(v.content)}}; }
// Export every material SnapshotComplete field under its registry name.
[[maybe_unused]] Json project_record(const SnapshotComplete &v) { return Json{{"snapshot_id",project(v.snapshot_id)},{"cut",project(v.cut)},{"whole_hash",project(v.whole_hash)}}; }
// Export every material RecoveryReject field under its registry name.
[[maybe_unused]] Json project_record(const RecoveryReject &v) { return Json{{"reason",project(v.reason)},{"detail",project(v.detail)}}; }
// Export every material ClockStamp field under its registry name.
[[maybe_unused]] Json project_record(const ClockStamp &v) { return Json{{"host_id",project(v.host_id)},{"boot_id",project(v.boot_id)},{"clock_id",project(v.clock_id)},{"clock_epoch",project(v.clock_epoch)},{"domain",project(v.domain)},{"value_ns",project(v.value_ns)},{"mapping_id",project(v.mapping_id)}}; }
// Export every material EntityRef field under its registry name.
[[maybe_unused]] Json project_record(const EntityRef &v) { return Json{{"kind",project(v.kind)},{"id",project(v.id)}}; }
// Export every material TraceNode field under its registry name.
[[maybe_unused]] Json project_record(const TraceNode &v) { return Json{{"node_id",project(v.node_id)},{"producer_id",project(v.producer_id)},{"owner_sequence",project(v.owner_sequence)},{"trace_id",project(v.trace_id)},{"core_sequence",project(v.core_sequence)},{"stage",project(v.stage)},{"stamp",project(v.stamp)},{"entities",project(v.entities)},{"outcome",project(v.outcome)},{"reason",project(v.reason)},{"cut",project(v.cut)},{"value",project(v.value)}}; }
// Export every material TraceEdge field under its registry name.
[[maybe_unused]] Json project_record(const TraceEdge &v) { return Json{{"source",project(v.source)},{"destination",project(v.destination)},{"kind",project(v.kind)},{"quality",project(v.quality)},{"reason",project(v.reason)}}; }
// Export every material ClockMapping field under its registry name.
[[maybe_unused]] Json project_record(const ClockMapping &v) { return Json{{"mapping_id",project(v.mapping_id)},{"monotonic",project(v.monotonic)},{"realtime",project(v.realtime)},{"valid_from",project(v.valid_from)},{"valid_until",project(v.valid_until)},{"timescale",project(v.timescale)},{"leap_smear",project(v.leap_smear)},{"offset_error_ns",project(v.offset_error_ns)},{"drift_error_ns",project(v.drift_error_ns)},{"mapping_version",project(v.mapping_version)}}; }
// Export every material Health field under its registry name.
[[maybe_unused]] Json project_record(const Health &v) { return Json{{"producer_id",project(v.producer_id)},{"health_sequence",project(v.health_sequence)},{"stamp",project(v.stamp)},{"component",project(v.component)},{"scope",project(v.scope)},{"state",project(v.state)},{"reason",project(v.reason)},{"queue_high_water",project(v.queue_high_water)},{"pool_high_water",project(v.pool_high_water)},{"loss_count",project(v.loss_count)},{"sealed_watermark",project(v.sealed_watermark)},{"spool_bytes",project(v.spool_bytes)},{"upload_state",project(v.upload_state)},{"captured_length",project(v.captured_length)},{"original_length",project(v.original_length)},{"capture_drops",project(v.capture_drops)},{"unavailable_reason",project(v.unavailable_reason)},{"clock_quality",project(v.clock_quality)}}; }
// Export every material JournalInput field under its registry name.
[[maybe_unused]] Json project_record(const JournalInput &v) { return Json{{"schema_kind",project(v.schema_kind)},{"canonical_json",project(v.canonical_json)}}; }
// Export every material JournalFragment field under its registry name.
[[maybe_unused]] Json project_record(const JournalFragment &v) { return Json{{"group_id",project(v.group_id)},{"group_version",project(v.group_version)},{"index",project(v.index)},{"count",project(v.count)},{"logical_type",project(v.logical_type)},{"whole_hash",project(v.whole_hash)},{"fragment",project(v.fragment)}}; }
// Export every material Dequeue field under its registry name.
[[maybe_unused]] Json project_record(const Dequeue &v) { return Json{{"core_sequence",project(v.core_sequence)},{"producer_id",project(v.producer_id)},{"input_id",project(v.input_id)},{"owner_sequence",project(v.owner_sequence)},{"applied_at",project(v.applied_at)}}; }
// Export every material Timer field under its registry name.
[[maybe_unused]] Json project_record(const Timer &v) { return Json{{"timer_id",project(v.timer_id)},{"scheduled",project(v.scheduled)},{"fired",project(v.fired)},{"parent_id",project(v.parent_id)}}; }
// Export every material ChosenCopy field under its registry name.
[[maybe_unused]] Json project_record(const ChosenCopy &v) { return Json{{"channel_id",project(v.channel_id)},{"channel_epoch",project(v.channel_epoch)},{"packet_sequence",project(v.packet_sequence)},{"message_ordinal",project(v.message_ordinal)},{"chosen_observation",project(v.chosen_observation)},{"all_observations",project(v.all_observations)},{"canonical_hash",project(v.canonical_hash)}}; }
// Export every material WorkerResult field under its registry name.
[[maybe_unused]] Json project_record(const WorkerResult &v) { return Json{{"job_id",project(v.job_id)},{"result_hash",project(v.result_hash)},{"examined",project(v.examined)},{"remaining",project(v.remaining)},{"status",project(v.status)}}; }
