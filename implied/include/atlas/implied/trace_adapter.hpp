// Bounded ticker-plant stage records, counters and replay comparison hooks
// (ticker-plant spec §13).
//
// Purpose and responsibilities
//   Keep a fixed-capacity ring of owned plant stage records (receiver view accepted,
//   invalidation applied, refresh started/yielded/restarted/completed, publication,
//   projection, revalidation, hold overlay applied, component blocked, snapshot
//   acquired/released) and monotone counters/gauges. Each record identifies core
//   application order, publication/gate revisions, the universe and output digests,
//   actual work counts and an explicit reason/missing-quality field.
//
// Architectural position and ownership
//   Core thread only. The plant appends; an asynchronous journal writer (future,
//   coordinated) drains copies. No synchronous disk access, no numeric stage/payload
//   registration and no change to receiver/ATJR schemas is made here: symbolic stage
//   names are local until a versioned registry is coordinated.
//
// Failure scope
//   A full ring overwrites nothing: the append is refused and `dropped` counts it, so a
//   capture can report incomplete evidence rather than silently losing transitions.
#pragma once
#include <atlas/implied/types.hpp>
#include <vector>

namespace atlas::implied {

enum class PlantStage : std::uint8_t {
  receiver_view_accepted,
  invalidation_applied,
  refresh_started,
  refresh_yielded,
  refresh_restarted,
  refresh_completed,
  candidate_publication,
  publication_refused,
  parent_projection,
  portfolio_revalidation,
  hold_overlay_applied,
  hold_overlay_refused,
  component_blocked,
  snapshot_acquired,
  snapshot_released,
  lifecycle_applied
};
const char *stage_name(PlantStage stage) noexcept;

struct PlantTraceRecord {
  PlantStage stage = PlantStage::receiver_view_accepted;
  CoreSeq core_sequence;
  std::uint64_t publication_revision = 0;
  std::uint64_t gate_serial = 0;
  std::uint64_t hold_revision = 0;
  std::int32_t recipe = -1;
  std::uint64_t dependency_revision = 0;
  ContentHash digest;
  RefreshWork work;
  Reason reason = Reason::none;
  // Observation cause links are not synthesized: the receiver generation carries no
  // cause graph, so records name MISSING_CAUSE explicitly (§2.2 item 4).
  bool cause_missing = true;
};

// Monotone counters, except the row gauges (direct/disseminated/local/eligible/analytical
// rows and depletion_deficits) and active_handles, which describe the current state.
struct PlantCounters {
  std::uint64_t publications = 0, publication_refusals = 0;
  std::uint64_t direct_rows = 0, disseminated_rows = 0, local_rows = 0;
  std::uint64_t eligible_rows = 0, analytical_rows = 0;
  std::uint64_t tuples = 0, labels = 0, checks = 0, failed_tuples = 0;
  std::uint64_t recipe_restarts = 0, recipe_completions = 0, recipe_faults = 0;
  std::uint64_t dirty_recipes = 0;
  std::uint64_t hold_overlays = 0, hold_refusals = 0, depletion_deficits = 0;
  std::uint64_t component_blocks = 0, opaque_conflicts = 0;
  std::uint64_t snapshot_acquired = 0, snapshot_refused = 0, snapshot_released = 0,
                snapshot_stale_release = 0, active_handles = 0, handle_high_water = 0;
  std::uint64_t revalidation_fast = 0, revalidation_exact = 0, revalidation_rejected = 0;
  std::uint64_t projection_omissions = 0, projections = 0;
  std::uint64_t trace_dropped = 0;
  // Canonical digest output that outgrew its admitted buffer (a ledger violation; the
  // regression suites require zero).
  std::uint64_t digest_buffer_overruns = 0;
  std::array<std::uint64_t, 64> reasons{};
};

class PlantTrace {
public:
  // Reserve the fixed ring capacity at admission.
  explicit PlantTrace(std::size_t capacity);
  // Append one record; refused (and counted) when full.
  bool append(const PlantTraceRecord &record) noexcept;
  // Drain all retained records into `out` (oldest first) and clear the ring.
  void drain(std::vector<PlantTraceRecord> &out);
  // Read retained records without draining.
  const std::vector<PlantTraceRecord> &records() const noexcept { return records_; }
  std::uint64_t dropped() const noexcept { return dropped_; }

private:
  std::vector<PlantTraceRecord> records_;
  std::size_t capacity_ = 0;
  std::uint64_t dropped_ = 0;
};

} // namespace atlas::implied
