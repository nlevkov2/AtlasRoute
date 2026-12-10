// Cold legal-recipe compilation for the basic ticker plant (ticker-plant spec §§3, 5, 6.3).
//
// Purpose and responsibilities
//   Turn the admitted immutable catalog, its catalog reference, the frozen effective
//   settings, an explicit support selection and the admitted bounds into one immutable
//   `CompiledUniverse`: dense instrument/recipe slots, exact exposure proofs, normalized
//   quote kernels (including recipe 7's compiled inverse), allocation/precision gates,
//   proportional value proofs (K), reverse dependency adjacency, owner bindings and the
//   conservative per-owner conflict components, a support manifest with exclusions, the
//   memory envelope, and the universe digest.
//   Additive named profiles: DEEP_CL_DEPTH2_V1 (the single composition recipe 7 with
//   recipe 47, flattened and re-proved on explicit leaves, executable only at declared
//   matcher depth two) and LAB_EQUITY_DIRECT_V1 (recipe-free LAB:ES/MES/NES:DEC26 direct
//   targets plus exact single-factor exposure conversions read from the catalog's
//   substitution profiles, e.g. LAB:SP500:NANO). A pure basic selection is unchanged.
//
// Architectural position and ownership
//   Ticker/reference owner, run on the core thread at run admission only. The output is
//   immutable for the run (§5.4): a material reference change requires a new catalog/
//   configuration barrier and a fresh compilation, never an in-place reinterpretation.
//   The catalog is retained by shared ownership so every `InstrumentSpec*` stays valid.
//
// Failure scope
//   Compilation is atomic and deterministic. Any refused proof returns one
//   `ValidationError{code,path,detail}` with a proposed internal code from §11.3 and no
//   partially usable graph. `Catalog::create` is not treated as an implication license:
//   all 13 basic recipes are re-proved here, including IDs below 27.
#pragma once
#include <atlas/implied/types.hpp>
#include <memory>
#include <string>
#include <vector>

namespace atlas::implied {

// The receiver owner (incremental publication channel) that owns a set of instruments,
// its selected allowlist, and the catalog layout channel it publishes.
//
// `channel` is the receiver owner channel the plant ingests (`on_receiver` owner, the
// BookStore channel): 101/102/103 for the native DOCUMENTED_SUBSET streams, or 1..4 for
// LAB_EXTENSION channels. `layout_channel` is the catalog `InstrumentSpec::layout_channel`
// group that owner publishes: the native channel's `native.source_channel_id` in the
// admitted configuration (101 -> 1, 102 -> 2, 103 -> 3). Unset means the two are the
// same number (LAB_EXTENSION channels). Each layout channel must be bound to exactly one
// owner, and every allowlisted instrument must belong to its owner's layout channel.
// The owner epoch is deliberately not bound here: it is carried by every receiver
// application (OwnerStamp) and may advance on receiver recovery within one run.
struct OwnerBinding {
  ChannelId channel;
  std::vector<InstrumentId> allowlist;
  std::optional<ChannelId> layout_channel;
};

// One explicitly selected depth-two composition: the source of `outer` whose instrument
// is `inner`'s target (same transaction side) is supplied by whole bundles of `inner`.
// Both recipes must also be admitted at depth one in the same selection.
struct CompositionSelection {
  RecipeId outer;
  RecipeId inner;
};

// Explicit support selection (§3.1). `recipes` is the required selection; with
// `analytic_partial` an unsupported selection is recorded as an exclusion instead of
// refusing, and coverage is then PARTIAL. `require_full_profile` asks for every native
// recipe of the profile and therefore refuses with UNSUPPORTED_CONSTRUCTION.
//
// Additive fields (all default to the BASIC_CL_DEPTH1_V1 meaning):
//   * `direct_instruments`: LAB_EQUITY_DIRECT_V1 targets that have no recipe and are
//     projected from their native explicit levels only. Only LAB:ES/MES/NES:DEC26 are
//     supported; anything else refuses UNSUPPORTED_TARGET.
//   * `exposure_bases`: bases whose exact catalog substitution profile becomes a
//     compiled conversion for TARGET_EXPOSURE projection.
//   * `compositions`, `composition_depth == 2`, `matching_depth`, `depth_profile`:
//     DEEP_CL_DEPTH2_V1. `matching_depth` is the run's declared simulator matching depth
//     (scenario `native_depth`); below two the composed rows are ANALYTICAL_ONLY, which
//     is the paired depth-one run. `depth_profile` must name a catalog profile that
//     declares recursive depth-two native construction with display depth one.
struct SupportSelection {
  ProfileId profile{1};
  std::vector<RecipeId> recipes;
  bool analytic_partial = false;
  bool require_full_profile = false;
  unsigned searched_levels = 5;
  unsigned composition_depth = 1;
  std::vector<InstrumentId> direct_instruments;
  std::vector<BasisId> exposure_bases;
  std::vector<CompositionSelection> compositions;
  unsigned matching_depth = 1;
  ProfileId depth_profile{0};
};
// The exact 13 declared records of `BASIC_CL_DEPTH1_V1` against profile 1.
SupportSelection basic_cl_selection();
// LAB_EQUITY_DIRECT_V1 alone: ES/MES/NES direct targets plus the exact conversion of
// basis 201 (LAB:SP500:NANO). Instruments are resolved by catalog alias.
SupportSelection equity_direct_selection(const Catalog &catalog);
// BASIC_CL_DEPTH1_V1 plus DEEP_CL_DEPTH2_V1 (7 with 47) under FUTURES_DEEP (profile 2)
// recursion, for a run whose matcher composes at `matching_depth`.
SupportSelection deep_cl_selection(unsigned matching_depth = 2);
// The demo universe: BASIC_CL_DEPTH1_V1 + DEEP_CL_DEPTH2_V1 + LAB_EQUITY_DIRECT_V1.
SupportSelection demo_selection(const Catalog &catalog, unsigned matching_depth = 2);

// Frozen effective settings that qualify every compiled record.
struct EffectiveSettings {
  RunId run;
  BootId boot;
  ConfigEpoch config;
  ContentHash config_hash;
  // Nonzero frozen financial-settings revision; becomes CandidateView.policy_version.
  std::uint64_t settings_revision = 0;
  ProducerId producer;
  // Assigned run-local producer prefix used to generate ConflictId values.
  std::uint64_t conflict_prefix = 0;
  std::vector<OwnerBinding> owners;
  // Bytes already reserved by the receiver in the combined engine byte ledger.
  std::uint64_t receiver_reserved_bytes = 0;
};

// Admitted plant bounds (§11.1). Defaults are the specified initial values.
struct PlantBounds {
  AdmittedBounds admitted;
  std::uint32_t snapshot_handles = 4;
  std::uint32_t publication_slots = 6;
  std::uint64_t refresh_tuples = 4096, refresh_labels = 4096, refresh_pushes = 65536,
                refresh_checks = 262144;
  // Core fairness: yield after this much work inside one refresh call.
  std::uint64_t fairness_tuples = 64, fairness_checks = 256;
  // Zero means the remainder of `pool_bytes` after the receiver reservation.
  std::uint64_t plant_byte_budget = 0;
  std::uint32_t trace_records = 1024;
};

// One compiled recipe source requirement.
struct CompiledSource {
  std::uint16_t slot = 0;
  InstrumentId instrument;
  // Positive native steps per bundle (n) and the source TRANSACTION side.
  std::int64_t quantity = 0;
  Side transaction_side = Side::buy;
  // The RESTING side whose levels the transaction consumes (opposite of transaction).
  Side resting_side = Side::sell;
  // Quote coefficient w in Q=(c+sum(w*Pbar))/D. Not an instruction to consume w lots.
  Rational weight;
  std::uint64_t definition_version = 0;
};

// One compiled basic recipe (§4.3 CompiledBasicRecipe).
struct CompiledBasicRecipe {
  RecipeId id;
  std::uint64_t version = 0;
  std::uint16_t slot = 0;
  std::uint16_t target_slot = 0;
  InstrumentId target;
  Side side = Side::buy;
  Composition direction = Composition::in;
  std::int64_t target_quantum = 0;
  BoundedVector<CompiledSource, kMaxRecipeSources> sources;
  Rational constant, divisor;
  // True for recipe 7's compiled inverse of the validated R=2A-B identity.
  bool inverse_kernel = false;
  QuotePolicyId quote_policy;
  AllocationPolicyId allocation_policy;
  unsigned private_scale = 0;
  bool allow_private_off_tick = false;
  bool native_eligible = false, displayed_eligible = false;
  // Static LAB definition-eligibility conjunction (require_definition_eligibility).
  bool eligibility_ok = false;
  PublicationPolicy publication = PublicationPolicy::native_and_required_leg_trades;
  FactorDelta per_bundle;
  std::uint64_t max_labels = 0, max_tuples = 0;
  std::uint32_t owner_index = 0;
  ContentHash content;
  // Depth-two composition (DEEP_CL_DEPTH2_V1). `id`/`version` stay the outer recipe's
  // (it delivers the target and owns quote/allocation policy); `sources` are the
  // flattened explicit leaves; `composed` lists outer then inner. The replaced
  // intermediate instrument (the inner target) is never consumed, but its OPEN and
  // implication gates are required conservatively, so it is also a dependency.
  std::uint32_t composition_depth = 1;
  ComposedRecipes composed;
  std::optional<std::uint16_t> intermediate_slot;
  InstrumentId intermediate;
};

// Exact denomination conversion of one single-factor exposure basis (§8.6), compiled
// from the catalog's exact substitution profile (no proxy, no nominal scenarios). Each
// member delivers `exposure` basis-factor units and `progress` basis progress per native
// contract. Admission proves progress = progress_functional * exposure, one currency,
// one maturity/settlement date equal to the basis factor date, and one constant value
// per exposure unit (exposure / multiplier equal for every member).
struct CompiledConversion {
  BasisId basis;
  std::string profile;
  struct Member {
    InstrumentId instrument;
    std::uint16_t slot = 0;
    Rational exposure, progress;
  };
  std::vector<Member> members;
  // Find a member by instrument; nullptr when it is not a denomination of this basis.
  const Member *member(InstrumentId id) const noexcept;
};

// One compiled instrument slot. Slots are process-local indices, never serialized IDs.
struct CompiledInstrument {
  InstrumentId id;
  const InstrumentSpec *spec = nullptr;
  std::uint16_t slot = 0;
  std::uint32_t owner_index = 0;
  std::uint64_t definition_version = 0;
  // Flattened dated-factor exposure of one native lot.
  FactorDelta exposure;
  // Direct/disseminated projection is executable only for the basic instrument set
  // with proved target economics.
  bool basic = false;
  bool direct_supported = false;
  Reason direct_reason = Reason::unsupported_target;
  // Proportional value proof: value = K * quote per contract, K = value_per_quote.
  bool proportional = false;
  Rational value_per_quote;
  // Target quote kernel used for Qref (affine weights over definition legs).
  BoundedVector<InstrumentId, kMaxRecipeSources> quote_legs;
  BoundedVector<Rational, kMaxRecipeSources> quote_weights;
  Rational quote_constant, quote_divisor;
  // Lifecycle cutoff in UTC nanoseconds since the Unix epoch.
  std::int64_t cutoff_ns = 0;
  // Reverse adjacency: every recipe slot that uses this instrument as source or target.
  BoundedVector<std::uint16_t, 32> dependents;
  // Frozen catalog reference anchor for predicted legs, if any (§6.3 fallback).
  std::optional<Rational> frozen_reference;
  // Exact progress (and exposure amount) of one native lot in `spec->exposure_basis` (1
  // for every committed CL outright/spread and equity basis); nullopt when the lot is not
  // a multiple of the basis direction or the basis functional does not normalize its
  // direction to 1, in which case a named-target parent in that basis is refused.
  std::optional<Rational> own_basis_progress;
};

// Conservative per-owner liquidity component (§9.1, ORIGIN_SCOPE_OWNER_FALLBACK).
struct CompiledOwner {
  // Receiver owner channel, and the catalog layout channel it publishes (equal unless
  // the binding named a different layout channel).
  ChannelId channel;
  ChannelId layout_channel;
  contracts::ConflictId conflict;
  std::uint64_t topology_revision = 1;
  ContentHash member_digest;
};

// Explicit support manifest: included records and named exclusions (§3.1).
struct SupportManifest {
  std::string label;
  ProfileId profile;
  std::vector<RecipeId> included;
  struct Exclusion {
    std::string scope, reason;
  };
  std::vector<Exclusion> exclusions;
  bool partial = false;
  // Admission notes that qualify an included construction without excluding it (for
  // example a catalog gap the admitted interpretation depends on).
  std::vector<std::string> notes;
};

// Admitted byte/retention envelope (§11.1). One itemized ledger serves both admission
// (`compile` refuses MEMORY_ADMISSION when `total_bytes > budget_bytes`) and the plant's
// reservations: `TickerPlant::account` fills every byte item from the same counts that
// `TickerPlant::create` reserves, and `create` refuses if its actual reservation differs.
struct MemoryEnvelope {
  std::uint64_t record_bytes = 0;
  // Row counts. `local_capacity` is the single shared local-row table across all recipes
  // (min of the theoretical tuple total and the candidate bound left after native rows);
  // `staging_capacity` is the largest single recipe's tuple count, because one recipe's
  // complete tuple set is staged before canonical merge and retention.
  std::uint64_t direct_capacity = 0, disseminated_capacity = 0, local_capacity = 0;
  std::uint64_t staging_capacity = 0;
  std::uint64_t publication_slots = 0;
  // Admitted hold-table rows (children * slices) and lock/bridge rows (parents + owners).
  std::uint64_t hold_rows = 0, lock_rows = 0;
  // Itemized bytes.
  std::uint64_t snapshot_bytes = 0;     // every publication slot's reserved collections
  std::uint64_t working_bytes = 0;      // direct/disseminated working rows + local table
  std::uint64_t staging_bytes = 0;      // one recipe's staged tuples
  std::uint64_t recipe_table_bytes = 0; // per-recipe runtime records
  std::uint64_t hold_bytes = 0;         // hold aggregation, canonical copies, locks
  std::uint64_t handle_bytes = 0;       // external snapshot handles
  std::uint64_t trace_bytes = 0;        // bounded trace queue
  std::uint64_t scratch_bytes = 0;      // touched/flag bitmaps
  std::uint64_t adapter_bytes = 0;      // receiver-adapter copies and owner tables
  std::uint64_t object_bytes = 0;       // plant + adapter objects (labels, cursors inline)
  std::uint64_t digest_buffer_bytes = 0;
  // Subtotal reserved by TickerPlant::create; equals TickerPlant::reserved_bytes().
  std::uint64_t plant_reserved_bytes = 0;
  // Accounted but owned elsewhere: compiled universe tables (reverse adjacency, recipes)
  // and the admitted maximum of concurrently live planner job copies.
  std::uint64_t universe_bytes = 0, job_copy_bytes = 0;
  std::uint64_t total_bytes = 0, budget_bytes = 0;
  bool local_retention_limited = false;
};

class CompiledUniverse {
public:
  std::shared_ptr<const Catalog> catalog;
  CatalogRef catalog_ref;
  EffectiveSettings settings;
  SupportSelection selection;
  PlantBounds bounds;
  std::vector<CompiledInstrument> instruments;
  std::vector<CompiledBasicRecipe> recipes;
  std::vector<CompiledOwner> owners;
  SupportManifest manifest;
  MemoryEnvelope envelope;
  ContentHash universe_digest;
  std::string universe_json;
  // Exact exposure conversions selected by `selection.exposure_bases`.
  std::vector<CompiledConversion> conversions;
  // Resolve an instrument slot by serialized identity; nullopt means not compiled.
  std::optional<std::uint16_t> slot(InstrumentId id) const noexcept;
  // Resolve the compiled conversion of a basis; nullptr when none was admitted.
  const CompiledConversion *conversion(BasisId basis) const noexcept;
};

// Compile the immutable basic universe (§4.3 `compile`). Cold, atomic, deterministic.
Result<std::shared_ptr<const CompiledUniverse>, ValidationError>
compile(std::shared_ptr<const Catalog> catalog, const CatalogRef &catalog_ref,
        const EffectiveSettings &settings, const SupportSelection &selection,
        const PlantBounds &bounds);

// Parse an RFC 3339 `YYYY-MM-DDTHH:MM:SSZ` UTC instant to Unix nanoseconds.
Result<std::int64_t> parse_utc_ns(std::string_view text) noexcept;

} // namespace atlas::implied
