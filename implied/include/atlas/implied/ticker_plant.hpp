// Core-owned ticker plant (ticker-plant spec §§4, 7.3, 8, 9.1, 11).
//
// Purpose and responsibilities
//   One plant per run, mutated only on the core thread that applies receiver effects,
//   private reports, commands and timers. It
//   * ingests each applied receiver application through `ReceiverAdapter`, withdraws all
//     affected rows synchronously (before any refresh, callback or authorization), then
//     publishes the direct/disseminated projection and coverage;
//   * runs the per-recipe dirty reducer (DISABLED, UNAVAILABLE_INPUT, DIRTY, REFRESHING,
//     READY_COMPLETE, READY_PARTIAL, FAULTED) with frozen dependency revisions;
//   * refreshes local-derived rows in bounded, deterministic, round-robin slices whose
//     every tuple/label/check is charged, discarding a recipe's provisional rows whenever
//     any dependency changes mid-refresh;
//   * applies the conservative crossed policy and component locks at publication;
//   * owns a bounded publication/snapshot broker (generation-checked handles).
//
// Ownership and lifetime
//   Publications are preallocated slots; a published `PlantSnapshot` is immutable until
//   every external handle on it is released and it is no longer current. Readers get
//   const access through a generation-checked handle; no receiver scratch, BookStore
//   pointer or mutable plant pointer escapes. Workers receive owned `PlanningMarketInputs`
//   (planner_projection.hpp), never a snapshot reference.
//
// Failure scope
//   If no publication slot is free, the owner gate is latched unavailable without
//   allocation (SNAPSHOT_POOL_EXHAUSTED) and withdrawal still applies. Arithmetic or
//   invariant faults mark the affected recipe FAULTED and publish no approximation.
#pragma once
#include <atlas/implied/basic_valuation.hpp>
#include <atlas/implied/trace_adapter.hpp>
#include <memory>

namespace atlas::implied {

// Immutable plant publication (§4.3 PlantSnapshot). Three separately tagged collections.
struct PlantSnapshot {
  RunId run;
  BootId boot;
  ContentHash config_hash;
  CatalogRef catalog;
  ContentHash universe_digest;
  CoreSeq core_sequence;
  std::uint64_t publication_revision = 0;
  std::uint64_t hold_revision = 0;
  std::vector<OwnerStamp> owners;
  std::vector<OpportunityRecord> direct, disseminated, local;
  std::vector<RecipeCoverage> recipes;
  std::vector<InstrumentId> combined_crossed;
  contracts::Coverage aggregate = contracts::Coverage::unavailable;
  bool partial_universe = false;
  // Full output digest (includes revisions/serials) and a content digest over rows and
  // coverage only, used for incremental-versus-full-recompute parity.
  ContentHash digest, content_digest;
};

// Per-call refresh budget; the effective limit is also capped by the admitted bounds and
// the core fairness yield (first exhausted bound ends the slice).
struct RefreshBudget {
  std::uint64_t tuples = UINT64_MAX, labels = UINT64_MAX, checks = UINT64_MAX;
};

class TickerPlant {
public:
  // Build a plant over an admitted universe, reserving every hot-path table.
  // Refuses MEMORY_ADMISSION if the reservation it actually made exceeds the admitted
  // ledger (`universe->envelope.plant_reserved_bytes`).
  static Result<std::unique_ptr<TickerPlant>, ValidationError>
  create(std::shared_ptr<const CompiledUniverse> universe);
  // Price every table `create` reserves (plus the universe tables and admitted planner
  // job copies) from the row counts already set in `envelope`, filling its byte items,
  // `plant_reserved_bytes` and `total_bytes`. Called by `compile` before the budget test.
  // Returns false if a byte figure overflows 64 bits.
  static bool account(const CompiledUniverse &universe, MemoryEnvelope &envelope) noexcept;
  // Bytes this plant actually reserved, from container capacities (same items as the
  // ledger's `plant_reserved_bytes`; the regression tests require equality).
  std::uint64_t reserved_bytes() const noexcept;

  // Apply one receiver application of `owner` (spec `on_receiver`). Synchronous
  // withdrawal precedes publication; publication failure cannot suppress withdrawal.
  PlantEffects on_receiver(CoreSeq applied_at, ChannelId owner,
                           const market_data::ReducerOutput &output,
                           const market_data::BookStore &store,
                           std::span<const market_data::RecoveryResult> results = {});
  // Apply a committed hold overlay revision (spec `on_holds`).
  PlantEffects on_holds(CoreSeq applied_at, const HoldOverlay &overlay);
  // Apply the core-journaled lifecycle clock (cutoff gates).
  PlantEffects on_lifecycle_time(CoreSeq applied_at, std::int64_t utc_ns);
  // Scoped synchronous invalidation of one owner (spec `invalidate`).
  PlantEffects invalidate(CoreSeq applied_at, ChannelId owner, Reason cause);
  // Bounded deterministic refresh slice (spec `refresh`).
  RefreshOutcome refresh(CoreSeq applied_at, RefreshBudget budget = {});

  // Snapshot broker (spec `acquire_snapshot` / `release_snapshot`).
  Result<contracts::PoolHandle, Reason> acquire_snapshot();
  const PlantSnapshot *view(const contracts::PoolHandle &handle) const noexcept;
  Reason release_snapshot(const contracts::PoolHandle &handle);

  // Core-only reads.
  const PlantSnapshot &current() const noexcept { return slots_[current_slot_].snapshot; }
  const CompiledUniverse &universe() const noexcept { return *universe_; }
  std::shared_ptr<const CompiledUniverse> universe_ptr() const noexcept { return universe_; }
  const ReceiverAdapter &adapter() const noexcept { return *adapter_; }
  const HoldTable &holds() const noexcept { return holds_; }
  const GateContext &gates() const noexcept { return gates_; }
  // By recipe ID these return the first (depth-one) construction with that ID; a composed
  // DEEP_CL_DEPTH2_V1 construction shares its outer recipe's ID, so use the overloads
  // taking the composition depth to reach it.
  RecipeState recipe_state(RecipeId id) const noexcept;
  const RecipeCoverage *coverage(RecipeId id) const noexcept;
  RecipeState recipe_state(RecipeId id, std::uint32_t composition_depth) const noexcept;
  const RecipeCoverage *coverage(RecipeId id, std::uint32_t composition_depth) const noexcept;
  const PlantCounters &counters() const noexcept { return counters_; }
  PlantTrace &trace() noexcept { return trace_; }
  std::uint64_t gate_serial() const noexcept { return gate_serial_; }
  bool continuation_pending() const noexcept;
  // Raw current explicit quantity of a primitive key (B), nullopt if its level is gone or
  // its lineage retired. Used by portfolio revalidation (never the residual).
  std::optional<std::int64_t>
  raw_quantity(const contracts::PrimitiveResourceKey &key) const noexcept;
  // Record projection/revalidation counters and trace (called by planner_projection).
  void note(PlantStage stage, Reason reason, bool fast_path = false);

private:
  TickerPlant() = default;
  struct RecipeRuntime {
    RecipeState state = RecipeState::unavailable_input;
    std::uint64_t dependency_revision = 1;
    std::uint64_t frozen_revision = 0;
    Reason reason = Reason::recipe_pending;
    // This recipe's rows are `row_count` consecutive entries of the shared `local_rows_`
    // table, after the rows of every lower recipe slot (see local_begin).
    std::uint32_t row_count = 0;
    RecipeCoverage coverage;
  };
  struct Slot {
    PlantSnapshot snapshot;
    std::uint32_t leases = 0;
    std::uint64_t generation = 1;
  };
  struct Handle {
    bool active = false;
    std::uint32_t slot = 0;
    std::uint64_t generation = 1;
  };
  // Re-evaluate a recipe's input gates and move it to DIRTY/UNAVAILABLE_INPUT.
  void touch_recipe(std::uint16_t recipe, PlantEffects &effects);
  // Evaluate target/source gates for one recipe.
  Reason recipe_gate(const CompiledBasicRecipe &recipe) const;
  // Rebuild direct/disseminated working rows from current copies, holds and gates.
  void rebuild_native_rows();
  // Stage and publish one immutable snapshot; latches the publication fence on failure.
  bool publish(CoreSeq applied_at, PlantEffects &effects);
  // Write the canonical output digests of a staged snapshot.
  void digest(PlantSnapshot &snapshot);
  // Finish the active recipe: canonicalize, retain within bounds, commit atomically.
  void complete_active();
  // Offset of recipe `r`'s segment in `local_rows_` (sum of lower slots' row counts).
  std::size_t local_begin(std::uint16_t r) const noexcept;
  // Drop recipe `r`'s rows from the shared table, keeping later segments contiguous.
  void erase_local(std::uint16_t r);
  void trace(PlantStage stage, CoreSeq seq, Reason reason, std::int32_t recipe = -1,
             const RefreshWork &work = {});

  std::shared_ptr<const CompiledUniverse> universe_;
  std::unique_ptr<ReceiverAdapter> adapter_;
  HoldTable holds_;
  GateContext gates_;
  std::vector<RecipeRuntime> recipes_;
  std::vector<OpportunityRecord> direct_, disseminated_;
  // One local-row table for all recipes, reserved at `envelope.local_capacity` (the
  // admitted candidate bound left after native rows), segmented by recipe slot.
  std::vector<OpportunityRecord> local_rows_;
  // Single in-progress recipe and its frozen labels/staging. Label construction and the
  // tuple at `cursor_` resume from their progress records across refresh calls.
  std::optional<std::uint16_t> active_;
  RecipeLabels labels_;
  LabelProgress label_progress_;
  TupleProgress tuple_progress_;
  OpportunityRecord tuple_row_;
  std::uint64_t cursor_ = 0;
  std::vector<OpportunityRecord> staging_;
  RefreshWork active_work_;
  std::uint16_t round_robin_ = 0;
  std::vector<Slot> slots_;
  std::uint32_t current_slot_ = 0;
  std::vector<Handle> handles_;
  std::uint64_t publication_revision_ = 0;
  std::uint64_t gate_serial_ = 0;
  CoreSeq last_applied_;
  std::string digest_buffer_;
  std::vector<std::uint8_t> touched_, flags_;
  PlantCounters counters_;
  PlantTrace trace_{0};
};

} // namespace atlas::implied
