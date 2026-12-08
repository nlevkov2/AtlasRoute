// Generated ordered v1 field traversal. The handwritten codec owns primitive safety,
// framing and semantic checks; this file only expands the reviewed field registry.
#pragma once
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,MoneyRecord &v) {
  io(v.currency_id);
  io(v.amount);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SessionLimits &v) {
  io(v.heartbeat_interval_ns);
  io(v.missed_intervals);
  io(v.new_rate);
  io(v.new_burst);
  io(v.control_rate);
  io(v.control_burst);
  io(v.command_capacity);
  io(v.retained_reports);
  io(v.replay_max_records);
  io(v.max_frame_bytes);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ChannelCut &v) {
  io(v.channel_id);
  io(v.channel_epoch);
  io(v.packet_sequence);
  io(v.message_ordinal);
  io(v.event_ordinal);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Fence &v) {
  io(v.fence_id);
  io(v.watermarks);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RecoveryCut &v) {
  io(v.session_id);
  io(v.session_epoch);
  io(v.applied_command_seq);
  io(v.included_report_seq);
  io(v.account_revision);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,OrderState &v) {
  io(v.original);
  io(v.filled);
  io(v.leaves);
  io(v.lifecycle);
  io(v.terminal_reason);
  io(v.cancel_state);
  io(v.cumulative_fee);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,UDSLeg &v) {
  io(v.instrument_id);
  io(v.side);
  io(v.ratio);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,OriginalReport &v) {
  io(v.wire_sequence);
  io(v.type);
  io(v.body);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,PostingLeg &v) {
  io(v.instrument_id);
  io(v.position_change);
  io(v.allocated_price);
  io(v.policy_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Settlement &v) {
  io(v.currency_id);
  io(v.exact);
  io(v.rounded);
  io(v.residual);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,AllocationView &v) {
  io(v.group_ordinal);
  io(v.instrument_id);
  io(v.signed_quantity);
  io(v.price);
  io(v.policy_id);
  io(v.role);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,EconomicGroup &v) {
  io(v.execution_id);
  io(v.child_id);
  io(v.group_version);
  io(v.instrument_id);
  io(v.target_quantity);
  io(v.target_price);
  io(v.cumulative_target_quantity);
  io(v.target_leaves);
  io(v.postings);
  io(v.settlements);
  io(v.cumulative_fees);
  io(v.public_fence);
  io(v.views);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SourceTime &v) {
  io(v.source_clock_id);
  io(v.clock_epoch);
  io(v.domain);
  io(v.value_ns);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Connect &v) {
  io(v.session_id);
  io(v.client_id);
  io(v.requested_epoch);
  io(v.last_report_applied);
  io(v.config_hash);
  io(v.catalog_hash);
  io(v.credential);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SessionReady &v) {
  io(v.session_id);
  io(v.account_id);
  io(v.next_command_seq);
  io(v.latest_report_seq);
  io(v.catalog_epoch);
  io(v.capabilities_hash);
  io(v.limits);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,NewOrder &v) {
  io(v.request_id);
  io(v.child_id);
  io(v.instrument_id);
  io(v.catalog_epoch);
  io(v.definition_version);
  io(v.side);
  io(v.order_type);
  io(v.tif);
  io(v.quantity);
  io(v.limit_price);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,CancelOrder &v) {
  io(v.request_id);
  io(v.child_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,OrderStatus &v) {
  io(v.request_id);
  io(v.child_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ReplayReports &v) {
  io(v.request_id);
  io(v.first_report_seq);
  io(v.last_report_seq);
  io(v.max_records);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Heartbeat &v) {
  io(v.heartbeat_id);
  io(v.echo_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Reject &v) {
  io(v.request_id);
  io(v.child_id);
  io(v.original_command_seq);
  io(v.reason);
  io(v.detail);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,OrderReport &v) {
  io(v.report_id);
  io(v.child_id);
  io(v.originating_request);
  io(v.original_command_seq);
  io(v.state);
  io(v.publication_fence);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ExecutionFragment &v) {
  io(v.report_id);
  io(v.child_id);
  io(v.execution_id);
  io(v.group_version);
  io(v.fragment_index);
  io(v.fragment_count);
  io(v.group_hash);
  io(v.fragment);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Correction &v) {
  io(v.report_id);
  io(v.child_id);
  io(v.correction_id);
  io(v.prior_execution_id);
  io(v.prior_group_version);
  io(v.replacement_execution);
  io(v.reason);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ReplayBatch &v) {
  io(v.request_id);
  io(v.first_original_seq);
  io(v.last_original_seq);
  io(v.records);
  io(v.complete);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RecoveryRequired &v) {
  io(v.request_id);
  io(v.reason);
  io(v.snapshot_cut_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,PublicationFence &v) {
  io(v.child_id);
  io(v.terminal_report_seq);
  io(v.fence);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,CreateUDS &v) {
  io(v.request_id);
  io(v.client_definition_id);
  io(v.group_id);
  io(v.shape);
  io(v.legs);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,UDSAcknowledgement &v) {
  io(v.request_id);
  io(v.definition_id);
  io(v.instrument_id);
  io(v.authoritative_definition_pending);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RFQ &v) {
  io(v.request_id);
  io(v.instrument_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RFQAcknowledgement &v) {
  io(v.request_id);
  io(v.instrument_id);
  io(v.activation_state);
  io(v.wait_until);
  io(v.active_until);
  io(v.clock_domain);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,AccountSnapshotRequest &v) {
  io(v.request_id);
  io(v.after_report_seq);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RecoverySnapshotChunk &v) {
  io(v.request_id);
  io(v.snapshot_id);
  io(v.cut);
  io(v.chunk_index);
  io(v.chunk_count);
  io(v.total_hash);
  io(v.content);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,DefinitionChunk &v) {
  io(v.definition_id);
  io(v.index);
  io(v.count);
  io(v.whole_hash);
  io(v.JSON_bytes);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,BookDelta &v) {
  io(v.instrument_id);
  io(v.definition_version);
  io(v.instrument_sequence);
  io(v.domain);
  io(v.side);
  io(v.action);
  io(v.rank);
  io(v.price);
  io(v.quantity);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Trade &v) {
  io(v.instrument_id);
  io(v.definition_version);
  io(v.instrument_sequence);
  io(v.trade_id);
  io(v.price);
  io(v.quantity);
  io(v.quantity_domain);
  io(v.event_time);
  io(v.correction_ref);
  io(v.volume_role);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SecurityStatus &v) {
  io(v.instrument_id);
  io(v.product_group_id);
  io(v.raw_state);
  io(v.normalized_state);
  io(v.permission_bits);
  io(v.activation_state);
  io(v.capability_version);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,EventEnd &v) {
  io(v.preceding_record_count);
  io(v.catalog_epoch);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SnapshotRequest &v) {
  io(v.scope);
  io(v.after_cut);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SnapshotChunk &v) {
  io(v.snapshot_id);
  io(v.cut);
  io(v.index);
  io(v.count);
  io(v.whole_hash);
  io(v.content);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,SnapshotComplete &v) {
  io(v.snapshot_id);
  io(v.cut);
  io(v.whole_hash);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,RecoveryReject &v) {
  io(v.reason);
  io(v.detail);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ClockStamp &v) {
  io(v.host_id);
  io(v.boot_id);
  io(v.clock_id);
  io(v.clock_epoch);
  io(v.domain);
  io(v.value_ns);
  io(v.mapping_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,EntityRef &v) {
  io(v.kind);
  io(v.id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,TraceNode &v) {
  io(v.node_id);
  io(v.producer_id);
  io(v.owner_sequence);
  io(v.trace_id);
  io(v.core_sequence);
  io(v.stage);
  io(v.stamp);
  io(v.entities);
  io(v.outcome);
  io(v.reason);
  io(v.cut);
  io(v.value);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,TraceEdge &v) {
  io(v.source);
  io(v.destination);
  io(v.kind);
  io(v.quality);
  io(v.reason);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ClockMapping &v) {
  io(v.mapping_id);
  io(v.monotonic);
  io(v.realtime);
  io(v.valid_from);
  io(v.valid_until);
  io(v.timescale);
  io(v.leap_smear);
  io(v.offset_error_ns);
  io(v.drift_error_ns);
  io(v.mapping_version);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Health &v) {
  io(v.producer_id);
  io(v.health_sequence);
  io(v.stamp);
  io(v.component);
  io(v.scope);
  io(v.state);
  io(v.reason);
  io(v.queue_high_water);
  io(v.pool_high_water);
  io(v.loss_count);
  io(v.sealed_watermark);
  io(v.spool_bytes);
  io(v.upload_state);
  io(v.captured_length);
  io(v.original_length);
  io(v.capture_drops);
  io(v.unavailable_reason);
  io(v.clock_quality);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,JournalInput &v) {
  io(v.schema_kind);
  io(v.canonical_json);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,JournalFragment &v) {
  io(v.group_id);
  io(v.group_version);
  io(v.index);
  io(v.count);
  io(v.logical_type);
  io(v.whole_hash);
  io(v.fragment);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Dequeue &v) {
  io(v.core_sequence);
  io(v.producer_id);
  io(v.input_id);
  io(v.owner_sequence);
  io(v.applied_at);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,Timer &v) {
  io(v.timer_id);
  io(v.scheduled);
  io(v.fired);
  io(v.parent_id);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,ChosenCopy &v) {
  io(v.channel_id);
  io(v.channel_epoch);
  io(v.packet_sequence);
  io(v.message_ordinal);
  io(v.chosen_observation);
  io(v.all_observations);
  io(v.canonical_hash);
}
// Visit every field in normative byte order, with no omitted trailing fields.
template<class IO> void fields(IO &io,WorkerResult &v) {
  io(v.job_id);
  io(v.result_hash);
  io(v.examined);
  io(v.remaining);
  io(v.status);
}
