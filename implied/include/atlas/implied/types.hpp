// Public additive ticker-plant contract types (docs/specs/ticker-plant.md §4.3).
//
// Purpose and responsibilities
//   Declare the local, additive wrappers the core-owned ticker plant uses between the
//   receiver's immutable market publications and a future planner/OMS/risk: owner and
//   view stamps, per-side knowledge, sparse factor deltas, compiled-recipe identities,
//   allocation witnesses, opportunity records, hold overlays, action constraints,
//   refresh/revalidation outcomes and the proposed internal reason vocabulary.
//
// Architectural position and ownership
//   These are plain owned values. Nothing here points into receiver scratch, a mutable
//   plant, a ledger or a reservation table. The plant (core thread) creates every
//   record; risk/core create `HoldOverlay`; core supplies `ParentContext`. Existing
//   shared records (`CandidateView`, `PlanningJob`, `SourceHold`, `BookViewRef`,
//   `PrimitiveResourceKey`) are reused unchanged; nothing in this header changes a wire
//   schema, enum number or fixture byte.
//
// Shared-contract interpretation (must stay in step with §4.4 and fixtures)
//   * `CandidateView.side` / `OpportunityRecord.side` is the TARGET AGGRESSOR side: a BUY
//     candidate consumes asks.
//   * `RecipeSource.side` / `Slice.transaction_side` is a SOURCE TRANSACTION side.
//   * `PrimitiveResourceKey.side` is the RESTING BOOK side: a BUY source transaction on A
//     consumes A's SELL (ask) resource, so the key carries Side::sell.
//   * `PrimitiveResourceKey.known_source_domain` is `BookDomain::explicit_book` (1). The
//     disseminated-implied and local-derived domains are never relabelled as leaves.
//
// Bounds and invariants
//   Hot records use `BoundedVector` with the basic-increment limits below so valuation
//   and publication never grow heap storage per tuple. The shared `CandidateView`
//   (which owns heap vectors/strings) is only materialized at the planner projection
//   boundary. All prices/quantities are exact integers or reduced rationals.
#pragma once
#include <array>
#include <atlas/contracts/candidate.hpp>
#include <atlas/contracts/execution.hpp>
#include <atlas/core/bounded_vector.hpp>
#include <atlas/core/catalog.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace atlas::implied {

// Basic-increment structural limits (§3.1, §11.1). These are support limits inside the
// broader shared representation, never a reduction of `AdmittedBounds`.
inline constexpr std::size_t kMaxRecipeSources = 4;
inline constexpr std::int64_t kMaxSourceMultiplicity = 2;
inline constexpr std::size_t kMaxSearchedLevels = 5;
// Four sources of at most two lots each: the maximum number of positive primitive slices.
inline constexpr std::size_t kMaxSlices = 8;
// Count vectors of two lots over five levels: 5 single-level plus 10 split labels.
inline constexpr std::size_t kMaxLabelsPerSource = 15;
inline constexpr std::size_t kMaxFactors = 32;
// One stamp per source plus the target view (initial recipes need at most five).
inline constexpr std::size_t kMaxStamps = kMaxRecipeSources + 1;
inline constexpr std::size_t kMaxProvenanceAlternatives = 16;
// Native MBP retained-depth ceiling inherited from the receiver (kMaxBookLevels).
inline constexpr std::size_t kMaxNativeLevels = 10;
// Internal support label; a descriptive capability name, not a registered ProfileId.
inline constexpr const char *kBasicSupportLabel = "BASIC_CL_DEPTH1_V1";
// Direct-only equity denominations (LAB:ES/MES/NES:DEC26 on their own segment): no
// recipe, native explicit levels only, exact exposure conversion through the catalog's
// exact substitution profile. A descriptive capability name, not a ProfileId.
inline constexpr const char *kEquityDirectLabel = "LAB_EQUITY_DIRECT_V1";
// The one supported composition-depth-two construction (recipe 7 with its LAB:CL:M02
// source replaced by recipe 47), executable only when the run's matcher composes at
// depth two, and never disseminated (published construction depth stays one).
inline constexpr const char *kDeepSupportLabel = "DEEP_CL_DEPTH2_V1";
// Component recipes of one composed construction: outer recipe first, then the inner
// recipe that supplies one of the outer recipe's sources.
inline constexpr std::size_t kMaxComposition = 2;
using ComposedRecipes = BoundedVector<RecipeId, kMaxComposition>;
// Internal versioned name for the exact price-friction calculation (§6.5).
inline constexpr const char *kFrictionPolicy = "ATLAS_TICKER_PRICE_FRICTION_V1";

// Proposed internal reason codes (§11.3). Stable symbolic names come from
// `reason_name`; no numeric wire registration is implied by the enumerator order.
enum class Reason : std::uint16_t {
  none,
  // Admission / reference.
  unsupported_construction,
  recipe_exposure,
  recipe_quote,
  definition_missing,
  definition_conflict,
  owner_mismatch,
  profile_mismatch,
  unsupported_quote_inverse,
  memory_admission,
  eligibility_disabled,
  unsupported_target,
  // Current input.
  owner_unavailable,
  stale_input,
  permission_disabled,
  lifecycle_cutoff,
  combined_crossed,
  source_crossed,
  unknown_depth,
  source_version_changed,
  // Tuple / financial.
  insufficient_source,
  illegal_quantum,
  source_limit,
  price_domain,
  allocation_precision,
  off_grid_out_allocation_unsupported,
  overflow,
  unit_mismatch,
  self_support,
  opposing_source_use,
  // Capacity / reconciliation.
  component_busy,
  opaque_mode_conflict,
  hold_revision_changed,
  depletion_deficit,
  public_reconciliation_required,
  fence_epoch_mismatch,
  // Coverage / resources.
  work_budget,
  label_limit,
  candidate_limit,
  byte_limit,
  snapshot_pool_exhausted,
  planner_choice_limit,
  remaining_unknown,
  provenance_bound,
  provenance_alternatives_limit,
  // Boundary / ownership.
  wrong_run,
  stale_revision,
  stale_handle,
  fault,
  origin_scope_owner_fallback,
  missing_cause,
  not_found,
  recipe_disabled,
  recipe_pending,
  analytical_only,
  // A hold overlay repeated the installed revision with a different payload (proposed
  // internal code; the installed overlay stays in force).
  hold_revision_conflict
};
// Return the stable uppercase symbolic name used in traces, digests and tests.
const char *reason_name(Reason reason) noexcept;

// Core-owned per-owner availability stamp (§4.3 OwnerStamp). The serial starts at one
// and advances on every withdrawal, restoration, fence or owner replacement; it is a
// plain counter that never allocates.
struct OwnerStamp {
  ChannelId owner;
  ChannelEpoch epoch;
  contracts::ChannelCut cut;
  std::uint64_t availability_serial = 1;
  std::uint64_t lineage = 0;
  contracts::Validity validity = contracts::Validity::invalid;
  contracts::SynchronizationState synchronization = contracts::SynchronizationState::unsynchronized;
  bool currently_available = false;
  // Receiver `BookStore::fenced()` observed at this application, and the plant's own
  // publication fence (snapshot pool exhaustion). Either one withdraws the owner.
  bool receiver_fenced = false;
  bool publication_fenced = false;
  // Core application that produced this stamp.
  CoreSeq applied_at;
  // Generation the stamp was read from; zero before the first coherent baseline.
  std::uint64_t generation_core_sequence = 0;
  Reason reason = Reason::owner_unavailable;
};

// Knowledge about one resting side of one domain (§4.3 SideKnowledge). Read from the
// side itself; the buy-side `BookViewRef.known_depth` never stands in for the sell side.
struct SideKnowledge {
  contracts::BookDomain domain = contracts::BookDomain::explicit_book;
  Side resting_side = Side::buy;
  std::uint16_t retained_ceiling = 0;
  std::uint16_t occupied = 0;
  std::uint16_t searched = 0;
  bool tail_known_empty = false;
  // False when the feed publishes no such domain (ceiling zero): unpublished scope is
  // unavailable, never zero locally calculable liquidity.
  bool published = false;
  auto operator<=>(const SideKnowledge &) const = default;
};

// Compact dependency stamp retained by every record, sufficient to rebuild a shared
// `BookViewRef` and to detect any later change of the view it depended on.
struct SourceStamp {
  InstrumentId instrument;
  contracts::BookDomain domain = contracts::BookDomain::explicit_book;
  Side resting_side = Side::buy;
  std::uint64_t view_version = 0;
  std::uint64_t lineage = 0;
  std::uint64_t availability_serial = 0;
  std::uint64_t definition_version = 0;
  contracts::ChannelCut cut;
  SideKnowledge knowledge;
  auto operator<=>(const SourceStamp &) const = default;
};

// Sorted sparse factor delta per legal bundle (§4.3 FactorDelta).
using FactorDelta = BoundedVector<SparseEntry<FactorId>, kMaxFactors>;

// One positive consumed primitive slice of a source requirement, at its exact level.
struct Slice {
  InstrumentId instrument;
  Side transaction_side = Side::buy;
  // Native steps consumed per bundle at this exact level.
  std::int64_t lots = 0;
  Price price;
  // Exact whole-unit quote of `price` at the owning instrument's scale.
  Rational quote;
  contracts::PrimitiveResourceKey key;
};

// One predicted economic leaf leg (instrument, signed native lots, exact price).
struct LegAllocation {
  InstrumentId instrument;
  std::int64_t signed_lots = 0;
  Rational price;
  // Posting roles are tagged separately from nonposting views (§6.4); predictions are
  // never ledger postings regardless of this flag.
  bool posting = true;
};

// Frozen anchor choice for a predicted direct strategy leg (§6.3 anchor hierarchy).
enum class AnchorSource : std::uint8_t { canonical_trade, explicit_midpoint, frozen_reference };
struct FrozenAnchor {
  InstrumentId instrument;
  Rational value;
  AnchorSource source = AnchorSource::frozen_reference;
};

// Prediction of the economic allocation of one bundle (§4.3 AllocationWitness). It is a
// prediction, never a private fill, and never enters a ledger.
struct AllocationWitness {
  BoundedVector<Slice, kMaxSlices> sources;
  // Target-side leaf legs used for friction: for IN constructions these are the
  // consumed source leaves; for OUT and direct outright targets the target itself.
  BoundedVector<LegAllocation, kMaxSlices> target_leaves;
  Rational target_quote;
  std::int64_t target_lots = 0;
  QuotePolicyId quote_policy;
  AllocationPolicyId allocation_policy;
  // Source-limit inequalities: BUY source fills >= its ask, SELL <= its bid. Equality
  // holds for source-preserving constructions; recorded as checked, not assumed.
  bool source_limits_hold = false;
  // Exact private-scale and target-grid results of the allocated target price.
  bool private_scale_ok = false;
  bool target_grid_ok = false;
  // Direct strategies: optional anchor-allocated predicted legs. Unsupported means the
  // exact scalar economics remain valid but no leg prediction is offered.
  bool predicted_legs_supported = false;
  BoundedVector<FrozenAnchor, kMaxSlices> anchors;
  BoundedVector<LegAllocation, kMaxSlices> predicted_legs;
};

// Target valuation inputs for exact friction (§6.5). For a proportional target the
// scalar identity value = K * (Q - Qref) per target contract has been proved at
// compile time; leaf vectors are kept so the general formula is also available.
struct TargetEconomics {
  bool proportional = false;
  // Value per whole quote unit per target contract, in `currency`.
  Rational value_per_quote;
  CurrencyId currency;
  // sign(side) * q: signed native target contracts delivered per bundle.
  std::int64_t signed_target_lots = 0;
  Rational quote;
};

// Internal opportunity record (§4.3 OpportunityRecord). It carries every field the
// shared `CandidateView` needs in bounded form plus the companion economics. Diagnostic
// rows carry `eligible=false` and a reason; they never enter planner actions.
struct ResourceUse {
  contracts::PrimitiveResourceKey key;
  std::int64_t lots_per_bundle = 0;
};
struct OpportunityRecord {
  contracts::OpportunityKind kind = contracts::OpportunityKind::direct;
  contracts::Actionability actionability = contracts::Actionability::analytical_only;
  bool eligible = false;
  Reason reason = Reason::none;
  InstrumentId target;
  Side side = Side::buy;
  Rational theoretical;
  std::optional<std::int64_t> displayed;
  std::optional<std::int64_t> limit;
  std::int64_t target_quantum = 0;
  // Individual source capacity before the native child cap, and the bounded result.
  std::int64_t individual_capacity = 0;
  std::int64_t maximum_bundles = 0;
  std::int64_t minimum_bundles = 0;
  bool depletion_deficit = false;
  BoundedVector<ResourceUse, kMaxSlices> consumption;
  BoundedVector<SourceStamp, kMaxStamps> sources;
  SourceStamp target_stamp;
  std::optional<RecipeId> recipe;
  std::uint64_t recipe_version = 0;
  std::uint32_t composition_depth = 0;
  // Component chain of a composed (depth-two) local row, outer recipe first; empty for
  // direct, disseminated and depth-one rows. `recipe` then names the outer recipe.
  ComposedRecipes composed;
  FactorDelta per_bundle;
  AllocationWitness witness;
  TargetEconomics economics;
  std::uint32_t owner_index = 0;
  contracts::ConflictId conflict;
  // Rank of the native level for direct/disseminated rows (one-based), else zero.
  std::uint16_t level_rank = 0;
  // Deterministic mixed-radix tuple ordinal for local rows.
  std::uint64_t tuple_ordinal = 0;
  BoundedVector<std::uint64_t, kMaxProvenanceAlternatives> alternatives;
  bool alternatives_truncated = false;
};

// Opaque disseminated capacity (§4.3 OpaqueCapacity): no invented primitive key.
struct OpaqueCapacity {
  InstrumentId target;
  Side side = Side::buy;
  std::int64_t price = 0;
  std::int64_t quantity = 0;
  SourceStamp view;
  contracts::ConflictId conflict;
  std::uint64_t topology_revision = 0;
};

// Per-recipe internal state (§8.3); new local states, not shared enum renumberings.
enum class RecipeState : std::uint8_t {
  disabled,
  unavailable_input,
  dirty,
  refreshing,
  ready_complete,
  ready_partial,
  faulted
};
const char *recipe_state_name(RecipeState state) noexcept;

// Per-recipe coverage with the exact work charged (§8.4).
struct RecipeCoverage {
  RecipeId recipe;
  // Composition depth of the compiled construction. A composed recipe shares its outer
  // recipe's ID, so (recipe, composition_depth) identifies one coverage row.
  std::uint32_t composition_depth = 1;
  RecipeState state = RecipeState::unavailable_input;
  contracts::Coverage status = contracts::Coverage::unavailable;
  std::uint64_t examined_tuples = 0, labels = 0, retained = 0, rejected = 0;
  std::uint64_t remaining = 0;
  bool remaining_is_exact = true;
  std::uint64_t dependency_revision = 0;
  Reason reason = Reason::recipe_pending;
};

// Component mode chosen for a wave (§9.1).
enum class ComponentMode : std::uint8_t { known = 1, opaque = 2 };

// Risk/core-owned component lock companion (§9.1). Never a fabricated SourceHold.
struct ComponentLock {
  contracts::ConflictId conflict;
  std::uint64_t topology_revision = 0;
  WaveId wave;
  ReservationId reservation;
  ComponentMode mode = ComponentMode::known;
  contracts::WaveReconciliation phase = contracts::WaveReconciliation::open;
  // Total order over every field: used to compare two overlays published under the same
  // revision as sets (identical retry versus contradictory payload).
  auto operator<=>(const ComponentLock &) const = default;
};
// Retained old-lineage bridge: an outstanding hold whose lineage was retired by recovery.
struct LineageBridge {
  ChannelId owner;
  std::uint64_t retired_lineage = 0;
  contracts::ConflictId conflict;
  WaveId wave;
  // Total order over every field (see ComponentLock).
  auto operator<=>(const LineageBridge &) const = default;
};
// Immutable hold overlay produced by risk/core (§4.3 HoldOverlay). The plant cannot
// release or mutate reservations; it only reads committed revisions in order.
struct HoldOverlay {
  RunId run;
  CatalogEpoch catalog;
  std::uint64_t revision = 0;
  std::vector<contracts::SourceHold> holds;
  std::vector<ComponentLock> locks;
  std::vector<LineageBridge> bridges;
};

// Parent mandate kind (§4.4). TARGET_INSTRUMENT is the initial exact named target;
// TARGET_EXPOSURE asks for every admitted denomination of an exposure basis that has an
// exact catalog conversion (LAB_EQUITY_DIRECT_V1: basis LAB:SP500:NANO).
enum class ParentMandate : std::uint8_t { target_instrument, target_exposure };

// Immutable parent context supplied by core for one projection (§10.1). The plant does
// not manufacture parent/grant/risk/account/dispatch fields.
struct ParentContext {
  RunId run;
  ParentId parent;
  std::uint64_t parent_version = 0;
  JobId job;
  // Initial mandates are exact named targets (§4.4).
  InstrumentId target;
  Side side = Side::buy;
  // Parent basis. For a named target it must be the target's own catalog exposure basis
  // or an exact compiled conversion containing the target; any other basis is refused
  // UNIT_MISMATCH rather than labelling lots with a basis they do not measure.
  BasisId basis;
  // Remaining admitted named-target progress, in native target lots.
  std::int64_t remaining_target_lots = 0;
  // Frozen admission reference vector Pref (exact whole quote units).
  std::vector<AllocatedPrice> admission_prices;
  std::uint32_t choice_limit = 12;
  // TARGET_EXPOSURE only (ignored for TARGET_INSTRUMENT, where `target` and
  // `remaining_target_lots` apply): `basis` names the exposure basis, `target` is
  // ignored, `allowed_instruments` restricts the denominations (empty = every member of
  // the basis conversion) and `remaining_progress` is the remaining admitted progress in
  // basis units. A bundle delivers the catalog progress per contract times q, and whole
  // bundles never exceed `remaining_progress`.
  ParentMandate mandate = ParentMandate::target_instrument;
  std::vector<InstrumentId> allowed_instruments;
  Rational remaining_progress;
};

// Companion constraints for one projected action (§4.3 ActionConstraints).
struct ActionConstraints {
  std::uint32_t ordinal = 0;
  std::int64_t minimum_bundles = 0, maximum_bundles = 0;
  std::int64_t maximum_native_order = 0, lot_quantum = 0, target_quantum = 0;
  EndpointId endpoint;
  SegmentId segment;
  ComponentMode mode = ComponentMode::known;
  contracts::ConflictId conflict;
  std::uint64_t topology_revision = 0;
  FactorDelta per_bundle;
  // Exact per-bundle price friction and whether CandidateView carries a ceiling rounding.
  ExactSettlement exact_friction;
  bool friction_rounded = false;
  // Fee input: native target contracts per bundle under `fee_policy` (§6.5).
  std::int64_t fee_contracts_per_bundle = 0;
  FeePolicyId fee_policy;
  contracts::OpportunityKind kind = contracts::OpportunityKind::direct;
  std::optional<RecipeId> recipe;
  std::uint64_t recipe_version = 0;
  std::uint64_t tuple_ordinal = 0;
  std::uint16_t level_rank = 0;
  // Identity of the exact current record this action was projected from.
  ContentHash canonical_key;
  // Construction depth (zero for direct/opaque rows) and, for a composed row, its
  // component recipes (outer first). `recipe` alone cannot tell recipe 7 at depth one
  // from the 7-with-47 composition, so a consumer keying on recipes must use both.
  std::uint32_t composition_depth = 0;
  ComposedRecipes composed_recipes;
  // Target instrument of this action: the parent target for TARGET_INSTRUMENT, one
  // denomination per action for TARGET_EXPOSURE.
  InstrumentId target;
  // Exact delivered progress per bundle in the parent basis: per-contract progress
  // (the target's own-basis progress, or the conversion member's) times q.
  Rational progress_per_bundle;
};

// Owned planner-facing market inputs (§4.3 PlanningMarketInputs).
struct PlanningMarketInputs {
  RunId run;
  ParentId parent;
  std::uint64_t parent_version = 0;
  JobId job;
  ContentHash universe_digest;
  ContentHash snapshot_digest;
  std::uint64_t publication_revision = 0;
  std::uint64_t hold_revision = 0;
  std::vector<OwnerStamp> owners;
  std::vector<contracts::CandidateView> actions;
  std::vector<ActionConstraints> constraints;
  std::vector<OpportunityRecord> records;
  std::vector<contracts::ResourceVersion> resources;
  contracts::CoverageRecord coverage;
  bool remaining_is_exact = true;
  std::uint64_t omitted_eligible = 0;
  // Digest of the selected-universe projection (actions + constraints + stamps).
  ContentHash digest;
};

// Refresh outcome with actual charged work (§4.3 RefreshOutcome).
struct RefreshWork {
  std::uint64_t tuples = 0, labels = 0, pushes = 0, checks = 0;
};
struct RefreshOutcome {
  std::uint64_t published_revision = 0;
  bool published = false;
  RefreshWork work;
  bool continuation = false;
  std::uint32_t recipes_completed = 0, recipes_restarted = 0;
  std::array<std::uint64_t, 64> reason_counts{};
  contracts::Coverage aggregate = contracts::Coverage::unavailable;
};

// Portfolio revalidation outcome (§4.3 RevalidationOutcome). Grants and reservations
// are never mutated by revalidation.
struct RevalidationOutcome {
  bool accepted = false;
  Reason reason = Reason::none;
  std::string path;
  bool fast_path = false;
  std::vector<OpportunityRecord> current;
  std::uint64_t publication_revision = 0, hold_revision = 0;
};

// Effects of one synchronous plant input (gate changes always precede publication).
struct PlantEffects {
  CoreSeq applied_at;
  std::uint64_t gate_serial = 0;
  bool published = false;
  std::uint64_t publication_revision = 0;
  Reason publication_failure = Reason::none;
  // Recipes withdrawn (made non-actionable) by this application.
  std::uint32_t withdrawn_recipes = 0;
  std::uint32_t dirtied_recipes = 0;
  bool owner_withdrawn = false;
  Reason reason = Reason::none;
};

} // namespace atlas::implied
