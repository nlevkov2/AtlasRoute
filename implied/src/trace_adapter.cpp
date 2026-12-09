// Bounded plant stage records and stable symbolic names (ticker-plant spec §§11.3, 13).
//
// Ownership: core thread. The ring is reserved once; appends never grow it.
#include <atlas/implied/trace_adapter.hpp>

namespace atlas::implied {

// Stable uppercase symbolic names; the enumerator order is not a wire registration.
const char *reason_name(Reason reason) noexcept {
  switch (reason) {
  case Reason::none:
    return "NONE";
  case Reason::unsupported_construction:
    return "UNSUPPORTED_CONSTRUCTION";
  case Reason::recipe_exposure:
    return "RECIPE_EXPOSURE";
  case Reason::recipe_quote:
    return "RECIPE_QUOTE";
  case Reason::definition_missing:
    return "DEFINITION_MISSING";
  case Reason::definition_conflict:
    return "DEFINITION_CONFLICT";
  case Reason::owner_mismatch:
    return "OWNER_MISMATCH";
  case Reason::profile_mismatch:
    return "PROFILE_MISMATCH";
  case Reason::unsupported_quote_inverse:
    return "UNSUPPORTED_QUOTE_INVERSE";
  case Reason::memory_admission:
    return "MEMORY_ADMISSION";
  case Reason::eligibility_disabled:
    return "ELIGIBILITY_DISABLED";
  case Reason::unsupported_target:
    return "UNSUPPORTED_TARGET";
  case Reason::owner_unavailable:
    return "OWNER_UNAVAILABLE";
  case Reason::stale_input:
    return "STALE_INPUT";
  case Reason::permission_disabled:
    return "PERMISSION_DISABLED";
  case Reason::lifecycle_cutoff:
    return "LIFECYCLE_CUTOFF";
  case Reason::combined_crossed:
    return "COMBINED_CROSSED";
  case Reason::source_crossed:
    return "SOURCE_CROSSED";
  case Reason::unknown_depth:
    return "UNKNOWN_DEPTH";
  case Reason::source_version_changed:
    return "SOURCE_VERSION_CHANGED";
  case Reason::insufficient_source:
    return "INSUFFICIENT_SOURCE";
  case Reason::illegal_quantum:
    return "ILLEGAL_QUANTUM";
  case Reason::source_limit:
    return "SOURCE_LIMIT";
  case Reason::price_domain:
    return "PRICE_DOMAIN";
  case Reason::allocation_precision:
    return "ALLOCATION_PRECISION";
  case Reason::off_grid_out_allocation_unsupported:
    return "OFF_GRID_OUT_ALLOCATION_UNSUPPORTED";
  case Reason::overflow:
    return "OVERFLOW";
  case Reason::unit_mismatch:
    return "UNIT_MISMATCH";
  case Reason::self_support:
    return "SELF_SUPPORT";
  case Reason::opposing_source_use:
    return "OPPOSING_SOURCE_USE";
  case Reason::component_busy:
    return "COMPONENT_BUSY";
  case Reason::opaque_mode_conflict:
    return "OPAQUE_MODE_CONFLICT";
  case Reason::hold_revision_changed:
    return "HOLD_REVISION_CHANGED";
  case Reason::depletion_deficit:
    return "DEPLETION_DEFICIT";
  case Reason::public_reconciliation_required:
    return "PUBLIC_RECONCILIATION_REQUIRED";
  case Reason::fence_epoch_mismatch:
    return "FENCE_EPOCH_MISMATCH";
  case Reason::work_budget:
    return "WORK_BUDGET";
  case Reason::label_limit:
    return "LABEL_LIMIT";
  case Reason::candidate_limit:
    return "CANDIDATE_LIMIT";
  case Reason::byte_limit:
    return "BYTE_LIMIT";
  case Reason::snapshot_pool_exhausted:
    return "SNAPSHOT_POOL_EXHAUSTED";
  case Reason::planner_choice_limit:
    return "PLANNER_CHOICE_LIMIT";
  case Reason::remaining_unknown:
    return "REMAINING_UNKNOWN";
  case Reason::provenance_bound:
    return "PROVENANCE_BOUND";
  case Reason::provenance_alternatives_limit:
    return "PROVENANCE_ALTERNATIVES_LIMIT";
  case Reason::wrong_run:
    return "WRONG_RUN";
  case Reason::stale_revision:
    return "STALE_REVISION";
  case Reason::stale_handle:
    return "STALE_HANDLE";
  case Reason::fault:
    return "FAULT";
  case Reason::origin_scope_owner_fallback:
    return "ORIGIN_SCOPE_OWNER_FALLBACK";
  case Reason::missing_cause:
    return "MISSING_CAUSE";
  case Reason::not_found:
    return "NOT_FOUND";
  case Reason::recipe_disabled:
    return "RECIPE_DISABLED";
  case Reason::recipe_pending:
    return "RECIPE_PENDING";
  case Reason::analytical_only:
    return "ANALYTICAL_ONLY";
  case Reason::hold_revision_conflict:
    return "HOLD_REVISION_CONFLICT";
  }
  return "UNKNOWN_REASON";
}

// Stable spelling of the local recipe states.
const char *recipe_state_name(RecipeState state) noexcept {
  switch (state) {
  case RecipeState::disabled:
    return "DISABLED";
  case RecipeState::unavailable_input:
    return "UNAVAILABLE_INPUT";
  case RecipeState::dirty:
    return "DIRTY";
  case RecipeState::refreshing:
    return "REFRESHING";
  case RecipeState::ready_complete:
    return "READY_COMPLETE";
  case RecipeState::ready_partial:
    return "READY_PARTIAL";
  case RecipeState::faulted:
    return "FAULTED";
  }
  return "UNKNOWN_STATE";
}

// Stable symbolic stage names; numeric registration is future coordinated work.
const char *stage_name(PlantStage stage) noexcept {
  switch (stage) {
  case PlantStage::receiver_view_accepted:
    return "RECEIVER_VIEW_ACCEPTED";
  case PlantStage::invalidation_applied:
    return "LOCAL_INVALIDATION_APPLIED";
  case PlantStage::refresh_started:
    return "REFRESH_STARTED";
  case PlantStage::refresh_yielded:
    return "REFRESH_YIELDED";
  case PlantStage::refresh_restarted:
    return "REFRESH_RESTARTED";
  case PlantStage::refresh_completed:
    return "REFRESH_COMPLETED";
  case PlantStage::candidate_publication:
    return "CANDIDATE_PUBLICATION";
  case PlantStage::publication_refused:
    return "PUBLICATION_REFUSED";
  case PlantStage::parent_projection:
    return "PARENT_PROJECTION";
  case PlantStage::portfolio_revalidation:
    return "PORTFOLIO_REVALIDATION";
  case PlantStage::hold_overlay_applied:
    return "HOLD_OVERLAY_APPLIED";
  case PlantStage::hold_overlay_refused:
    return "HOLD_OVERLAY_REFUSED";
  case PlantStage::component_blocked:
    return "COMPONENT_BLOCKED";
  case PlantStage::snapshot_acquired:
    return "SNAPSHOT_ACQUIRED";
  case PlantStage::snapshot_released:
    return "SNAPSHOT_RELEASED";
  case PlantStage::lifecycle_applied:
    return "LIFECYCLE_APPLIED";
  }
  return "UNKNOWN_STAGE";
}

// Reserve the ring once at admission.
PlantTrace::PlantTrace(std::size_t capacity) : capacity_(capacity) { records_.reserve(capacity); }

// Refuse rather than overwrite: a dropped stage is counted, never hidden.
bool PlantTrace::append(const PlantTraceRecord &record) noexcept {
  if (records_.size() >= capacity_) {
    ++dropped_;
    return false;
  }
  records_.push_back(record);
  return true;
}

// Hand retained records to the writer and keep the reservation.
void PlantTrace::drain(std::vector<PlantTraceRecord> &out) {
  out.insert(out.end(), records_.begin(), records_.end());
  records_.clear();
}

} // namespace atlas::implied
