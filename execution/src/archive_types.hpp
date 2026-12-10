// Field lists of every runtime record serialized by the private canonical archive.
//
// Purpose: one io_fields overload per struct, listing fields in declaration order, so
// the journal, lane payloads and digests share one closed canonical representation.
// Adding a field to a record is a material schema change (new payload schema id).
// Ownership: engine/core, private to atlas_core_runtime.
#pragma once
#include "archive.hpp"
#include <atlas/execution/core_state.hpp>

namespace atlas::execution::archive {
namespace c = atlas::contracts;

// Apply io to each listed field.
#define ATLAS_FIELDS(Type, ...)                                                                    \
  template <class A> void io_fields(A &a, Type &v) {                                               \
    [&](auto &...f) { (io(a, f), ...); }(__VA_ARGS__);                                             \
  }

ATLAS_FIELDS(SessionKey, v.run, v.endpoint, v.segment, v.session, v.epoch)
ATLAS_FIELDS(PublicCursor, v.run, v.epoch, v.sequence)
ATLAS_FIELDS(c::ClockStamp, v.host, v.boot, v.clock_id, v.epoch, v.domain, v.value_ns, v.mapping)
ATLAS_FIELDS(c::ChannelCut, v.channel, v.epoch, v.packet, v.message_ordinal, v.event_ordinal)
ATLAS_FIELDS(c::PublicationFence, v.id, v.watermarks)
ATLAS_FIELDS(c::WorkBudget, v.nodes, v.tuple_pops, v.pushes, v.bytes)
ATLAS_FIELDS(c::CoverageRecord, v.status, v.universe, v.scope, v.searched_levels,
             v.composition_depth, v.examined, v.remaining, v.truncation_reasons)
ATLAS_FIELDS(c::ScheduleSpec, v.algorithm, v.calendar, v.start, v.end, v.deadline, v.maximum_wave,
             v.benchmark, v.volume_profile, v.missing_forecast_policy)
ATLAS_FIELDS(c::ParentLimits, v.price_guards, v.participation_basis, v.participation_cap,
             v.residual_tolerance, v.lifetime_fees, v.cash, v.margin, v.gross)
ATLAS_FIELDS(c::ParentSpec, v.run, v.client, v.client_instruction_id, v.mandate, v.direction,
             v.instrument, v.exposure_basis, v.target, v.allowed_instruments,
             v.substitution_profile, v.schedule, v.limits, v.completion)
ATLAS_FIELDS(c::ParentAmendment, v.target, v.allowed_instruments, v.schedule, v.limits)
ATLAS_FIELDS(DefinitionLeg, v.instrument, v.signed_contract_ratio)
ATLAS_FIELDS(c::DefinitionRequest, v.client_definition_id, v.group, v.shape, v.legs)
ATLAS_FIELDS(c::RFQRequest, v.instrument, v.request)
ATLAS_FIELDS(c::CoreCommand, v.operation, v.authenticated_client, v.authenticated_scope,
             v.run_epoch, v.idempotency_key, v.client_request_id, v.semantic_digest,
             v.original_if_match, v.resource, v.body)
ATLAS_FIELDS(c::PrimitiveResourceKey, v.instrument, v.known_source_domain, v.side, v.price,
             v.lineage_epoch)
ATLAS_FIELDS(c::ResourceConsumption, v.key, v.lots_per_bundle)
ATLAS_FIELDS(c::BookViewRef, v.instrument, v.domain, v.catalog, v.lineage_epoch, v.version, v.cut,
             v.known_depth, v.validity, v.coverage)
ATLAS_FIELDS(c::CandidateView, v.target, v.side, v.theoretical_quote, v.displayed, v.limit,
             v.target_quantum, v.maximum_bundles, v.delivered_exposure, v.delivered_progress,
             v.fee_policy, v.friction_policy, v.predicted_friction, v.consumption, v.sources,
             v.recipe, v.recipe_version, v.policy_version, v.composition_depth, v.composed_recipes,
             v.conflict, v.evidence, v.kind, v.actionability, v.opaque_origins, v.coverage)
ATLAS_FIELDS(RiskRow, v.factor, v.coefficient, v.limit)
ATLAS_FIELDS(c::SelectedAction, v.action_ordinal, v.bundles)
ATLAS_FIELDS(c::ProxySelection, v.mode_id, v.share_steps)
ATLAS_FIELDS(c::PlanningResult, v.job, v.parent, v.parent_version, v.grant_config_version,
             v.config_hash, v.selected, v.proxy, v.incumbent_validated, v.predicted_progress,
             v.predicted_friction, v.constraint_summaries, v.status, v.work, v.coverage,
             v.remaining_search_work, v.exhaustive)
ATLAS_FIELDS(PlanningResultEnvelopeV1, v.job, v.context_digest, v.lease_generation, v.result)
ATLAS_FIELDS(c::SendAttempt, v.id, v.child, v.session, v.connection, v.intended_begin,
             v.intended_end)
ATLAS_FIELDS(c::TransportOutcome, v.attempt, v.kind, v.successful_range, v.byte_cursor, v.reason)
ATLAS_FIELDS(c::FenceCursor, v.session, v.connection, v.byte_cursor)
ATLAS_FIELDS(c::FenceAck, v.run, v.boot, v.generation, v.last_started, v.connections,
             v.affected_attempts)
ATLAS_FIELDS(ActivationDisposition, v.activation, v.disposition)
ATLAS_FIELDS(FenceAckV1, v.base, v.scope, v.dispositions)
ATLAS_FIELDS(SessionFactV1, v.session, v.incarnation, v.kind, v.latest_report_seq)
ATLAS_FIELDS(GatewayInputV1, v.session, v.incarnation, v.report_seq, v.frame, v.frame_hash,
             v.previous_report_seq)
ATLAS_FIELDS(TransportObserved, v.activation, v.attempt, v.outcome, v.outcome_revision,
             v.provisional)
ATLAS_FIELDS(ApiCommandInput, v.command)
ATLAS_FIELDS(TimerFired, v.timer, v.kind, v.entity, v.generation, v.deadline_ns, v.fired_ns)
ATLAS_FIELDS(WorkerNotice, v.kind, v.job, v.lease_generation)
ATLAS_FIELDS(CandidateKey, v.target, v.side, v.kind, v.recipe, v.composition_depth, v.composed)
ATLAS_FIELDS(MarketUpdate, v.candidates, v.committed_cuts, v.invalidated, v.withdrawn)
ATLAS_FIELDS(AdminInput, v.kind, v.entities, v.deadline_ns, v.reason)
ATLAS_FIELDS(DeliveredEffect, v.effect, v.result, v.permit_slot, v.permit_generation, v.revocations)
ATLAS_FIELDS(OutboxReceipt, v.delivered)
ATLAS_FIELDS(CoreInput, v.id, v.producer, v.owner_sequence, v.first_byte_ns, v.final_byte_ns,
             v.admitted_ns, v.body)
ATLAS_FIELDS(CoreDecision, v.input, v.admission, v.commit, v.effective_ns, v.kind, v.code,
             v.finance_revision, v.state_digest, v.effects)
ATLAS_FIELDS(JobContextV1, v.run, v.epoch, v.boot, v.config_hash, v.catalog_hash, v.profile_hash,
             v.grant, v.grant_revision, v.parent, v.parent_config_version,
             v.parent_decision_version, v.account_revision, v.correction_generation,
             v.eligibility_generation, v.deadline_ns, v.attempt, v.snapshot_digest,
             v.lease_generation)
ATLAS_FIELDS(c::Grant, v.id, v.parent, v.parent_version, v.config_version, v.state, v.amount,
             v.consumed, v.returned, v.expiry)
ATLAS_FIELDS(c::SourceHold, v.resource, v.quantity, v.conflict, v.opaque_component)
// Digest-only row encodings (decision-relevant fields; shared pointers excluded).
ATLAS_FIELDS(ParentRow, v.id, v.client, v.instruction_id, v.spec, v.etag, v.decision_version,
             v.configuration_version, v.accounting_revision, v.lifecycle, v.outcome,
             v.terminal_reason, v.control_reason, v.target, v.confirmed, v.historical, v.atom,
             v.start_ns, v.end_ns, v.deadline_ns, v.admitted_ns, v.since_ns, v.live_grant,
             v.live_job, v.open_wave, v.children, v.grants, v.correction_state, v.resume_required,
             v.deficit, v.deadline_passed, v.explicit_cancel, v.failure, v.fence_generation,
             v.retry_attempts, v.parked, v.bins)
ATLAS_FIELDS(ChildRow, v.id, v.parent, v.wave, v.instrument, v.side, v.tif, v.limit, v.session,
             v.endpoint, v.domain, v.wallet, v.original, v.historical, v.economic, v.leaves,
             v.unresolved, v.lifecycle, v.cancellation, v.certainty, v.terminal_reason,
             v.activation, v.new_order_request, v.cancel_request, v.status_request,
             v.retired_requests, v.progress_per_native, v.economic_progress, v.historical_progress,
             v.cumulative_fees, v.semantics, v.mapping_version, v.reservation, v.send,
             v.native_cumulative, v.native_terminal, v.accepted_seen, v.integrity_fault,
             v.financial_released, v.status_attempts, v.authorized_ns, v.last_private_ns,
             v.transport_revision, v.fenced_through, v.terminal_reported)
ATLAS_FIELDS(WaveRow, v.id, v.parent, v.reservation, v.children, v.holds, v.components, v.state,
             v.required_fence, v.any_execution, v.opaque, v.authorized_ns, v.blocked_reason)
ATLAS_FIELDS(GrantRow, v.grant, v.revision, v.job, v.last_reason, v.attempts, v.next_retry_ns)
ATLAS_FIELDS(JobRow, v.id, v.parent, v.grant, v.state, v.context, v.context_digest, v.stale_cause,
             v.physically_released, v.result_seen, v.result_digest)
ATLAS_FIELDS(ActivationRow, v.id, v.child, v.permit_slot, v.permit_generation, v.permit_published,
             v.state, v.digest, v.not_after_ns, v.fence_generation)
ATLAS_FIELDS(FenceRequestV1, v.run, v.boot, v.generation, v.scope, v.parent, v.session, v.affected,
             v.reason, v.deadline_ns)
// Digest-only encodings of committed outbox effects and idempotent API outcomes (state
// digest layout 4). None of these records is a journal payload: CoreDecision journals
// effect ids only, so adding them changes no journal record layout or schema id.
// Sparse coefficient entries (any key type): key then exact amount.
template <class A, class Key> void io_fields(A &a, SparseEntry<Key> &v) {
  io(a, v.key);
  io(a, v.amount);
}
ATLAS_FIELDS(c::DispatchToken, v.run, v.boot, v.parent_version, v.reservation,
             v.dispatch_fence_generation)
ATLAS_FIELDS(c::ChildProjection, v.id, v.parent, v.wave, v.instrument, v.quantity_domain,
             v.original, v.filled, v.leaves, v.maximum_still_fillable, v.cumulative_fees,
             v.lifecycle, v.terminal_reason, v.cancellation, v.certainty, v.pending_requests,
             v.session, v.reconciliation, v.fence)
ATLAS_FIELDS(c::ParentProjection, v.id, v.version, v.configuration_version, v.cut,
             v.last_public_cursor, v.lifecycle, v.condition, v.reason, v.since, v.outcome,
             v.admitted, v.confirmed, v.maximum_still_fillable, v.unspent_grants, v.residual,
             v.lifetime_expenditure, v.reconciliation, v.children, v.grants, v.deficits)
ATLAS_FIELDS(c::CoreOutcome, v.command, v.http_status, v.cursor, v.cut, v.parent, v.code)
ATLAS_FIELDS(c::AuthorizedChild, v.child, v.limit, v.tif, v.token)
ATLAS_FIELDS(wire::NewOrder, v.request_id, v.child_id, v.instrument_id, v.catalog_epoch,
             v.definition_version, v.side, v.order_type, v.tif, v.quantity, v.limit_price)
ATLAS_FIELDS(ActivationEnvelopeV1, v.activation, v.child, v.token_digest, v.command_hash,
             v.parent_config_version, v.reservation_generation, v.not_after_ns, v.session,
             v.endpoint, v.request, v.order, v.permit_slot, v.permit_generation)
ATLAS_FIELDS(ControlIntent, v.kind, v.request, v.session, v.child, v.first_report, v.last_report)
ATLAS_FIELDS(c::ProfileVersion, v.id, v.version, v.content)
ATLAS_FIELDS(c::ProxyMode, v.mode_id, v.instrument, v.side, v.limit, v.depth_cap,
             v.minimum_quantity, v.fee_policy, v.substitution_profile, v.source)
ATLAS_FIELDS(c::ResourceVersion, v.key, v.view, v.available)
ATLAS_FIELDS(c::ScenarioRiskRow, v.row_id, v.scenario_id, v.output_unit, v.coefficients,
             v.current_value, v.positive_limit, v.negative_limit)
ATLAS_FIELDS(InitialPosition, v.instrument, v.domain, v.steps)
ATLAS_FIELDS(AccountSnapshot, v.futures_cash, v.broker_cash, v.positions)
ATLAS_FIELDS(c::CashAccountSnapshot, v.scope, v.balances)
ATLAS_FIELDS(c::AccountRiskSnapshot, v.native_account, v.cash_accounts, v.revision)
ATLAS_FIELDS(AllocatedPrice, v.quote_units, v.instrument, v.allocation_policy)
ATLAS_FIELDS(c::PlanningJob, v.id, v.state, v.parent, v.parent_version, v.run, v.config_hash,
             v.grant, v.catalog, v.profiles, v.actions, v.proxy_modes, v.resources, v.risk,
             v.scenario_risk, v.account, v.admission_prices, v.now, v.deadline, v.budget,
             v.coverage, v.retry_cause, v.dispatch, v.acknowledged_owner)
ATLAS_FIELDS(PlanningJobEffect, v.job, v.context, v.context_digest)
ATLAS_FIELDS(SupersedeJobEffect, v.job, v.lease_generation)
ATLAS_FIELDS(ApiOutcomeEffect, v.outcome)
ATLAS_FIELDS(Effect, v.id, v.commit, v.ordinal, v.body)
#undef ATLAS_FIELDS
} // namespace atlas::execution::archive
