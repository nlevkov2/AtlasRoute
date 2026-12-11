// Core-owned ticker plant implementation (ticker-plant spec §§4.2, 7.3, 8, 9.1, 11).
//
// Ownership and thread
//   Every mutator runs on the core thread that applies receiver effects. There is no
//   second book-owner thread and no lock: single-thread ownership is the concurrency
//   design. Readers see immutable publication slots through generation-checked handles.
//
// Ordering invariant (gate before publication)
//   on_receiver/on_holds/on_lifecycle_time/invalidate first change gates and withdraw
//   affected rows synchronously (bounded by the admitted graph), then rebuild the cheap
//   direct/disseminated projection, then publish. A failed publication latches the owner
//   fence instead, so withdrawal is never lost. Local refresh happens only in `refresh`.
//
// Bounds
//   All tables are reserved in `create` from the compiled memory envelope; the hot path
//   copies within reserved capacity. The digest buffer is reserved too.
#include <algorithm>
#include <atlas/implied/canonical.hpp>
#include <atlas/implied/ticker_plant.hpp>

namespace atlas::implied {
namespace {

// Publication order (§7.3 step 6): target, side, side-adjusted exact quote, normalized
// resource vector, recipe ID/version, tuple ordinal. Never pointer or hash order.
bool row_less(const OpportunityRecord &a, const OpportunityRecord &b) {
  if (!(a.target == b.target))
    return a.target < b.target;
  if (a.side != b.side)
    return a.side < b.side;
  if (a.theoretical != b.theoretical)
    return a.side == Side::buy ? a.theoretical < b.theoretical : a.theoretical > b.theoretical;
  const auto n = std::min(a.consumption.size(), b.consumption.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (!(a.consumption[i].key == b.consumption[i].key))
      return a.consumption[i].key < b.consumption[i].key;
    if (a.consumption[i].lots_per_bundle != b.consumption[i].lots_per_bundle)
      return a.consumption[i].lots_per_bundle < b.consumption[i].lots_per_bundle;
  }
  if (a.consumption.size() != b.consumption.size())
    return a.consumption.size() < b.consumption.size();
  const auto ra = a.recipe ? a.recipe->value() : 0u;
  const auto rb = b.recipe ? b.recipe->value() : 0u;
  if (ra != rb)
    return ra < rb;
  if (a.recipe_version != b.recipe_version)
    return a.recipe_version < b.recipe_version;
  // A composed row shares its outer recipe's ID; depth one sorts first.
  if (a.composition_depth != b.composition_depth)
    return a.composition_depth < b.composition_depth;
  if (a.level_rank != b.level_rank)
    return a.level_rank < b.level_rank;
  return a.tuple_ordinal < b.tuple_ordinal;
}

// Truly equivalent candidates (same target/side/q/quote/limit/consumption/recipe and
// witness economics) are merged; capacities are never added (§7.3 step 5).
bool equivalent(const OpportunityRecord &a, const OpportunityRecord &b) {
  if (!(a.target == b.target) || a.side != b.side || a.target_quantum != b.target_quantum ||
      a.theoretical != b.theoretical || a.limit != b.limit || a.recipe != b.recipe ||
      a.recipe_version != b.recipe_version || a.composition_depth != b.composition_depth ||
      a.consumption.size() != b.consumption.size() ||
      a.witness.target_leaves.size() != b.witness.target_leaves.size())
    return false;
  for (std::size_t i = 0; i < a.consumption.size(); ++i)
    if (!(a.consumption[i].key == b.consumption[i].key) ||
        a.consumption[i].lots_per_bundle != b.consumption[i].lots_per_bundle)
      return false;
  for (std::size_t i = 0; i < a.witness.target_leaves.size(); ++i)
    if (!(a.witness.target_leaves[i].instrument == b.witness.target_leaves[i].instrument) ||
        a.witness.target_leaves[i].signed_lots != b.witness.target_leaves[i].signed_lots ||
        a.witness.target_leaves[i].price != b.witness.target_leaves[i].price)
      return false;
  return true;
}

// Stable symbolic names for digests.
const char *coverage_name(contracts::Coverage coverage) {
  switch (coverage) {
  case contracts::Coverage::complete:
    return "COMPLETE";
  case contracts::Coverage::partial:
    return "PARTIAL";
  case contracts::Coverage::unavailable:
    return "UNAVAILABLE";
  }
  return "UNKNOWN";
}
// Stable symbolic name used in canonical digests.
const char *kind_name(contracts::OpportunityKind kind) {
  switch (kind) {
  case contracts::OpportunityKind::direct:
    return "DIRECT";
  case contracts::OpportunityKind::disseminated_implied:
    return "DISSEMINATED_IMPLIED";
  case contracts::OpportunityKind::local_derived:
    return "LOCAL_DERIVED";
  }
  return "UNKNOWN";
}
// Stable symbolic name used in canonical digests.
const char *actionability_name(contracts::Actionability value) {
  switch (value) {
  case contracts::Actionability::native_verified:
    return "NATIVE_VERIFIED";
  case contracts::Actionability::lab_native:
    return "LAB_NATIVE";
  case contracts::Actionability::analytical_only:
    return "ANALYTICAL_ONLY";
  }
  return "UNKNOWN";
}

// Canonical encoding of one row (sorted keys; decision-relevant fields only).
void write_row(CanonicalWriter &w, const OpportunityRecord &row) {
  w.begin_object();
  w.key("actionability");
  w.string(actionability_name(row.actionability));
  w.key("consumption");
  w.begin_array();
  for (const auto &use : row.consumption.values()) {
    w.begin_object();
    w.key("domain");
    w.unsigned_integer(use.key.known_source_domain);
    w.key("instrument");
    w.id_bytes(use.key.instrument.bytes());
    w.key("lineage");
    w.unsigned_integer(use.key.lineage_epoch);
    w.key("lots");
    w.integer(use.lots_per_bundle);
    w.key("price");
    w.integer(use.key.price.coefficient);
    w.key("side");
    w.string(use.key.side == Side::buy ? "BUY" : "SELL");
    w.end_object();
  }
  w.end_array();
  // Only composed rows carry a depth key, so depth-one digests are byte-identical to
  // the BASIC_CL_DEPTH1_V1 projection.
  if (row.composition_depth > 1) {
    w.key("depth");
    w.unsigned_integer(row.composition_depth);
  }
  w.key("displayed");
  if (row.displayed)
    w.integer(*row.displayed);
  else
    w.null();
  w.key("eligible");
  w.boolean(row.eligible);
  w.key("kind");
  w.string(kind_name(row.kind));
  w.key("limit");
  if (row.limit)
    w.integer(*row.limit);
  else
    w.null();
  w.key("maximum_bundles");
  w.integer(row.maximum_bundles);
  w.key("minimum_bundles");
  w.integer(row.minimum_bundles);
  w.key("q");
  w.integer(row.target_quantum);
  w.key("rank");
  w.unsigned_integer(row.level_rank);
  w.key("reason");
  w.string(reason_name(row.reason));
  w.key("recipe");
  if (row.recipe)
    w.unsigned_integer(row.recipe->value());
  else
    w.null();
  w.key("side");
  w.string(row.side == Side::buy ? "BUY" : "SELL");
  w.key("target");
  w.id_bytes(row.target.bytes());
  w.key("theoretical");
  w.rational(row.theoretical);
  w.key("tuple");
  w.unsigned_integer(row.tuple_ordinal);
  w.end_object();
}

} // namespace

// Checked 64-bit byte arithmetic for the ledger: a figure that cannot be represented is
// an admission refusal, never a wrapped (small) number.
namespace {
bool mul_add(std::uint64_t &total, std::uint64_t count, std::uint64_t size) noexcept {
  std::uint64_t product = 0;
  return !__builtin_mul_overflow(count, size, &product) &&
         !__builtin_add_overflow(total, product, &total);
}
} // namespace

// Price every table `create` reserves, item by item, from the envelope's row counts. The
// items mirror `create` and `reserved_bytes` one-for-one; keep the three in step.
bool TickerPlant::account(const CompiledUniverse &universe, MemoryEnvelope &env) noexcept {
  const std::uint64_t owners = universe.owners.size();
  const std::uint64_t recipes = universe.recipes.size();
  const std::uint64_t instruments = universe.instruments.size();
  const std::uint64_t record = sizeof(OpportunityRecord);
  const std::uint64_t rows = env.direct_capacity + env.disseminated_capacity + env.local_capacity;
  bool ok = true;
  // One publication slot: three row collections, owner stamps, coverage, crossed list.
  std::uint64_t per_slot = 0;
  ok = ok && mul_add(per_slot, rows, record) && mul_add(per_slot, owners, sizeof(OwnerStamp)) &&
       mul_add(per_slot, recipes, sizeof(RecipeCoverage)) &&
       mul_add(per_slot, instruments, sizeof(InstrumentId)) && mul_add(per_slot, 1, sizeof(Slot));
  env.snapshot_bytes = 0;
  ok = ok && mul_add(env.snapshot_bytes, env.publication_slots, per_slot);
  env.working_bytes = 0;
  ok = ok && mul_add(env.working_bytes, rows, record);
  env.staging_bytes = 0;
  ok = ok && mul_add(env.staging_bytes, env.staging_capacity, record);
  env.recipe_table_bytes = recipes * sizeof(RecipeRuntime);
  env.hold_bytes = HoldTable::ledger_bytes(env.hold_rows, env.lock_rows);
  env.handle_bytes = static_cast<std::uint64_t>(universe.bounds.snapshot_handles) * sizeof(Handle);
  env.trace_bytes = 0;
  ok = ok && mul_add(env.trace_bytes, universe.bounds.trace_records, sizeof(PlantTraceRecord));
  env.scratch_bytes = recipes + instruments; // touched_ and flags_ (one byte each)
  env.adapter_bytes = ReceiverAdapter::ledger_bytes(universe);
  env.object_bytes = sizeof(TickerPlant) + sizeof(ReceiverAdapter);
  // std::string reserves one extra byte for its terminator.
  const std::uint64_t digest = env.digest_buffer_bytes + 1;
  env.plant_reserved_bytes = 0;
  for (const auto item : {env.snapshot_bytes, env.working_bytes, env.staging_bytes,
                          env.recipe_table_bytes, env.hold_bytes, env.handle_bytes, env.trace_bytes,
                          env.scratch_bytes, env.adapter_bytes, env.object_bytes, digest})
    ok = ok && !__builtin_add_overflow(env.plant_reserved_bytes, item, &env.plant_reserved_bytes);
  // Compiled tables (reverse adjacency is inline in CompiledInstrument), including the
  // exact exposure conversions (a handful of members each).
  env.universe_bytes = sizeof(CompiledUniverse) + instruments * sizeof(CompiledInstrument) +
                       recipes * sizeof(CompiledBasicRecipe) + owners * sizeof(CompiledOwner);
  for (const auto &conversion : universe.conversions)
    ok = ok && mul_add(env.universe_bytes, 1, sizeof(CompiledConversion)) &&
         mul_add(env.universe_bytes, conversion.members.size(),
                 sizeof(CompiledConversion::Member)) &&
         mul_add(env.universe_bytes, conversion.profile.size(), 1);
  // Admitted concurrently live planner job copies: each is one owned projection of at
  // most `native_choices` actions (view, constraints, record, up to kMaxSlices resources)
  // plus the owner stamps. Allocated by the job owner, accounted here.
  std::uint64_t per_choice = 0, per_job = sizeof(PlanningMarketInputs);
  ok = ok && mul_add(per_choice, 1, sizeof(contracts::CandidateView)) &&
       mul_add(per_choice, 1, sizeof(ActionConstraints)) && mul_add(per_choice, 1, record) &&
       mul_add(per_choice, kMaxSlices, sizeof(contracts::ResourceVersion)) &&
       mul_add(per_job, universe.bounds.admitted.native_choices, per_choice) &&
       mul_add(per_job, owners, sizeof(OwnerStamp));
  env.job_copy_bytes = 0;
  ok = ok && mul_add(env.job_copy_bytes, universe.bounds.admitted.parents, per_job);
  env.total_bytes = env.plant_reserved_bytes;
  ok = ok && !__builtin_add_overflow(env.total_bytes, env.universe_bytes, &env.total_bytes) &&
       !__builtin_add_overflow(env.total_bytes, env.job_copy_bytes, &env.total_bytes);
  return ok;
}

// Actual reservation from container capacities, item for item with `account`.
std::uint64_t TickerPlant::reserved_bytes() const noexcept {
  const std::uint64_t record = sizeof(OpportunityRecord);
  std::uint64_t total = slots_.capacity() * sizeof(Slot);
  for (const auto &slot : slots_) {
    const auto &snapshot = slot.snapshot;
    total += (snapshot.direct.capacity() + snapshot.disseminated.capacity() +
              snapshot.local.capacity()) *
                 record +
             snapshot.owners.capacity() * sizeof(OwnerStamp) +
             snapshot.recipes.capacity() * sizeof(RecipeCoverage) +
             snapshot.combined_crossed.capacity() * sizeof(InstrumentId);
  }
  total += (direct_.capacity() + disseminated_.capacity() + local_rows_.capacity()) * record;
  total += staging_.capacity() * record;
  total += recipes_.capacity() * sizeof(RecipeRuntime);
  total += holds_.reserved_bytes();
  total += handles_.capacity() * sizeof(Handle);
  total += trace_.records().capacity() * sizeof(PlantTraceRecord);
  total += touched_.capacity() + flags_.capacity();
  total += adapter_->reserved_bytes();
  total += sizeof(TickerPlant) + sizeof(ReceiverAdapter);
  total += digest_buffer_.capacity() + 1;
  return total;
}

// Reserve every hot-path table and install an initial (unavailable) publication. Every
// reservation below uses exactly the count `account` priced.
Result<std::unique_ptr<TickerPlant>, ValidationError>
TickerPlant::create(std::shared_ptr<const CompiledUniverse> universe) {
  using Failure = Result<std::unique_ptr<TickerPlant>, ValidationError>;
  if (!universe)
    return Failure::failure({"FAULT", "/universe", "no compiled universe"});
  auto plant = std::unique_ptr<TickerPlant>(new TickerPlant());
  plant->universe_ = universe;
  plant->adapter_ = std::make_unique<ReceiverAdapter>(universe);
  const auto &bounds = universe->bounds;
  const auto &env = universe->envelope;
  plant->holds_.reserve(env.hold_rows, env.lock_rows);
  plant->recipes_.resize(universe->recipes.size());
  for (std::size_t r = 0; r < universe->recipes.size(); ++r) {
    const auto &compiled = universe->recipes[r];
    auto &rt = plant->recipes_[r];
    rt.coverage.recipe = compiled.id;
    rt.coverage.composition_depth = compiled.composition_depth;
    rt.state = compiled.eligibility_ok ? RecipeState::unavailable_input : RecipeState::disabled;
    rt.reason = compiled.eligibility_ok ? Reason::owner_unavailable : Reason::eligibility_disabled;
    rt.coverage.state = rt.state;
    rt.coverage.reason = rt.reason;
    rt.coverage.remaining_is_exact = false;
  }
  plant->direct_.reserve(env.direct_capacity);
  plant->disseminated_.reserve(env.disseminated_capacity);
  plant->local_rows_.reserve(env.local_capacity);
  plant->staging_.reserve(env.staging_capacity);
  plant->slots_.resize(bounds.publication_slots);
  for (auto &slot : plant->slots_) {
    auto &snapshot = slot.snapshot;
    snapshot.owners.reserve(universe->owners.size());
    snapshot.direct.reserve(env.direct_capacity);
    snapshot.disseminated.reserve(env.disseminated_capacity);
    snapshot.local.reserve(env.local_capacity);
    snapshot.recipes.reserve(universe->recipes.size());
    snapshot.combined_crossed.reserve(universe->instruments.size());
  }
  plant->handles_.resize(bounds.snapshot_handles);
  plant->digest_buffer_.reserve(env.digest_buffer_bytes);
  plant->touched_.assign(universe->recipes.size(), 0);
  plant->flags_.assign(universe->instruments.size(), 0);
  plant->trace_ = PlantTrace(bounds.trace_records);
  // The admitted ledger is the ceiling: a library that rounds a reservation up beyond the
  // priced figure would put the plant outside its admission, so refuse rather than run.
  if (plant->reserved_bytes() > env.plant_reserved_bytes)
    return Failure::failure({"MEMORY_ADMISSION", "/envelope/plant_reserved_bytes",
                             "actual reservation exceeds the admitted ledger"});
  // Baseline: no coherent receiver baseline exists yet, so nothing is actionable.
  auto &baseline = plant->slots_[0].snapshot;
  baseline.run = universe->settings.run;
  baseline.boot = universe->settings.boot;
  baseline.config_hash = universe->settings.config_hash;
  baseline.catalog = universe->catalog_ref;
  baseline.universe_digest = universe->universe_digest;
  baseline.owners.assign(plant->adapter_->owners().begin(), plant->adapter_->owners().end());
  for (const auto &rt : plant->recipes_)
    baseline.recipes.push_back(rt.coverage);
  baseline.partial_universe = universe->manifest.partial;
  return plant;
}

// Recipe input gates (§5.1 runtime gate, §8.1): target needs OPEN with order and
// implication permission; every source needs OPEN with order/implication permission and
// must not be crossed. Static LAB eligibility disables the recipe entirely. A composed
// recipe also needs its intermediate (the inner recipe's target) OPEN with implication
// permission: the matcher does not consume that book, so this is deliberately more
// conservative than the simulator and can only withhold, never add, liquidity.
Reason TickerPlant::recipe_gate(const CompiledBasicRecipe &recipe) const {
  if (!recipe.eligibility_ok)
    return Reason::eligibility_disabled;
  if (const auto r = instrument_gate(*universe_, recipe.target_slot, *adapter_, gates_, true, true);
      r != Reason::none)
    return r;
  if (recipe.intermediate_slot)
    if (const auto r =
            instrument_gate(*universe_, *recipe.intermediate_slot, *adapter_, gates_, false, true);
        r != Reason::none)
      return r;
  for (const auto &source : recipe.sources.values()) {
    if (const auto r = instrument_gate(*universe_, source.slot, *adapter_, gates_, true, true);
        r != Reason::none)
      return r;
    // A crossed source domain or native envelope blocks use as a local source.
    if (source_crossed(*universe_, source.slot, *adapter_))
      return Reason::source_crossed;
  }
  return Reason::none;
}

// Synchronous withdrawal of one recipe (§8.3): advance its dependency revision, discard
// any in-progress provisional rows (never mixing pre- and post-change labels), mark every
// retained row non-actionable, and classify DIRTY or UNAVAILABLE_INPUT.
void TickerPlant::touch_recipe(std::uint16_t r, PlantEffects &effects) {
  auto &rt = recipes_[r];
  if (rt.state == RecipeState::disabled || touched_[r])
    return;
  touched_[r] = 1;
  const auto &recipe = universe_->recipes[r];
  if (rt.dependency_revision == UINT64_MAX) {
    rt.state = RecipeState::faulted;
    rt.reason = Reason::overflow;
  } else
    ++rt.dependency_revision;
  if (active_ && *active_ == r) {
    // Discard all provisional work, including a half-built label set or tuple.
    active_.reset();
    staging_.clear();
    label_progress_ = {};
    tuple_progress_ = {};
    ++counters_.recipe_restarts;
    trace(PlantStage::refresh_restarted, effects.applied_at, Reason::source_version_changed,
          static_cast<std::int32_t>(recipe.id.value()));
  }
  const auto gate = recipe_gate(recipe);
  const auto begin = local_begin(r);
  for (std::size_t i = begin; i < begin + rt.row_count; ++i)
    if (auto &row = local_rows_[i]; row.eligible) {
      row.eligible = false;
      row.reason = gate == Reason::none ? Reason::source_version_changed : gate;
    }
  if (rt.state != RecipeState::faulted || rt.reason != Reason::overflow) {
    if (gate == Reason::definition_conflict) {
      // Same identity/version with changed economics is quarantine pending a barrier.
      rt.state = RecipeState::faulted;
      rt.reason = gate;
    } else {
      rt.state = gate == Reason::none ? RecipeState::dirty : RecipeState::unavailable_input;
      rt.reason = gate == Reason::none ? Reason::recipe_pending : gate;
    }
  }
  // Rows computed from inputs that are no longer usable are discarded rather than kept as
  // history: published content must be a function of current state only, so an
  // incremental plant and a fresh full recompute agree. DIRTY rows stay (withdrawn)
  // only until the next completed refresh replaces them atomically.
  if (rt.state != RecipeState::dirty) {
    erase_local(r);
    rt.coverage.retained = 0;
    rt.coverage.rejected = 0;
    rt.coverage.examined_tuples = 0;
    rt.coverage.labels = 0;
  }
  rt.coverage.state = rt.state;
  rt.coverage.status = contracts::Coverage::unavailable;
  rt.coverage.reason = rt.reason;
  rt.coverage.dependency_revision = rt.dependency_revision;
  rt.coverage.remaining = 0;
  rt.coverage.remaining_is_exact = false;
  ++effects.withdrawn_recipes;
  if (rt.state == RecipeState::dirty) {
    ++effects.dirtied_recipes;
    ++counters_.dirty_recipes;
  }
}

// Recipes' segments are laid out in slot order, so the offset is a prefix sum over at
// most the admitted recipe count.
std::size_t TickerPlant::local_begin(std::uint16_t r) const noexcept {
  std::size_t begin = 0;
  for (std::uint16_t o = 0; o < r; ++o)
    begin += recipes_[o].row_count;
  return begin;
}

// Erasing within a vector shifts later segments down and never reallocates.
void TickerPlant::erase_local(std::uint16_t r) {
  auto &rt = recipes_[r];
  const auto begin = static_cast<std::ptrdiff_t>(local_begin(r));
  local_rows_.erase(local_rows_.begin() + begin,
                    local_rows_.begin() + begin + static_cast<std::ptrdiff_t>(rt.row_count));
  rt.row_count = 0;
}

// O(N*L) rebuild of the native projection: cheap, synchronous and independent of the
// local refresh budget, so direct/disseminated rows keep flowing under refresh pressure.
void TickerPlant::rebuild_native_rows() {
  direct_.clear();
  disseminated_.clear();
  for (const auto &instrument : universe_->instruments) {
    if (!instrument.basic)
      continue;
    // Direct and opaque targets need OPEN plus order permission, not local support.
    const auto gate = instrument_gate(*universe_, instrument.slot, *adapter_, gates_, true, false);
    for (const auto side : {Side::buy, Side::sell}) {
      const auto first_direct = direct_.size();
      build_direct_rows(*universe_, instrument.slot, side, *adapter_, holds_, direct_);
      const auto first_opaque = disseminated_.size();
      build_disseminated_rows(*universe_, instrument.slot, side, *adapter_, disseminated_);
      if (gate == Reason::none)
        continue;
      for (std::size_t i = first_direct; i < direct_.size(); ++i)
        if (direct_[i].eligible) {
          direct_[i].eligible = false;
          direct_[i].reason = gate;
        }
      for (std::size_t i = first_opaque; i < disseminated_.size(); ++i)
        if (disseminated_[i].eligible) {
          disseminated_[i].eligible = false;
          disseminated_[i].reason = gate;
        }
    }
  }
}

// Canonical output and content digests (§8.4). The content digest omits revisions,
// serials, core order and the universe/bounds identity so a full recompute, or a plant
// run under different refresh budgets, can be compared with incremental state.
void TickerPlant::digest(PlantSnapshot &snapshot) {
  const auto rows = [&](CanonicalWriter &w) {
    w.key("rows");
    w.begin_object();
    w.key("direct");
    w.begin_array();
    for (const auto &row : snapshot.direct)
      write_row(w, row);
    w.end_array();
    w.key("disseminated");
    w.begin_array();
    for (const auto &row : snapshot.disseminated)
      write_row(w, row);
    w.end_array();
    w.key("local");
    w.begin_array();
    for (const auto &row : snapshot.local)
      write_row(w, row);
    w.end_array();
    w.end_object();
  };
  {
    CanonicalWriter w(digest_buffer_);
    w.begin_object();
    w.key("aggregate");
    w.string(coverage_name(snapshot.aggregate));
    w.key("combined_crossed");
    w.begin_array();
    for (const auto &id : snapshot.combined_crossed)
      w.id_bytes(id.bytes());
    w.end_array();
    w.key("projection");
    w.string("ATLAS_TICKER_CONTENT_V1");
    w.key("recipes");
    w.begin_array();
    for (const auto &coverage : snapshot.recipes) {
      w.begin_object();
      if (coverage.composition_depth > 1) { // depth-one coverage digests unchanged
        w.key("depth");
        w.unsigned_integer(coverage.composition_depth);
      }
      w.key("id");
      w.unsigned_integer(coverage.recipe.value());
      w.key("retained");
      w.unsigned_integer(coverage.retained);
      w.key("state");
      w.string(recipe_state_name(coverage.state));
      w.key("status");
      w.string(coverage_name(coverage.status));
      w.end_object();
    }
    w.end_array();
    rows(w);
    w.end_object();
    snapshot.content_digest = w.digest();
  }
  CanonicalWriter w(digest_buffer_);
  w.begin_object();
  w.key("content");
  w.hash(snapshot.content_digest);
  w.key("core_sequence");
  w.unsigned_integer(snapshot.core_sequence.value());
  w.key("hold_revision");
  w.unsigned_integer(snapshot.hold_revision);
  w.key("owners");
  w.begin_array();
  for (const auto &owner : snapshot.owners) {
    w.begin_object();
    w.key("available");
    w.boolean(owner.currently_available);
    w.key("channel");
    w.unsigned_integer(owner.owner.value());
    w.key("cut");
    w.begin_object();
    w.key("epoch");
    w.unsigned_integer(owner.cut.epoch.value());
    w.key("event");
    w.unsigned_integer(owner.cut.event_ordinal);
    w.key("message");
    w.unsigned_integer(owner.cut.message_ordinal);
    w.key("packet");
    w.unsigned_integer(owner.cut.packet.value());
    w.end_object();
    w.key("lineage");
    w.unsigned_integer(owner.lineage);
    w.key("serial");
    w.unsigned_integer(owner.availability_serial);
    w.end_object();
  }
  w.end_array();
  w.key("projection");
  w.string("ATLAS_TICKER_SNAPSHOT_V1");
  w.key("publication_revision");
  w.unsigned_integer(snapshot.publication_revision);
  w.key("recipes");
  w.begin_array();
  for (const auto &coverage : snapshot.recipes) {
    w.begin_object();
    w.key("dependency_revision");
    w.unsigned_integer(coverage.dependency_revision);
    if (coverage.composition_depth > 1) { // depth-one digests unchanged
      w.key("depth");
      w.unsigned_integer(coverage.composition_depth);
    }
    w.key("examined");
    w.unsigned_integer(coverage.examined_tuples);
    w.key("id");
    w.unsigned_integer(coverage.recipe.value());
    w.key("remaining");
    w.unsigned_integer(coverage.remaining);
    w.key("remaining_is_exact");
    w.boolean(coverage.remaining_is_exact);
    w.end_object();
  }
  w.end_array();
  // The universe digest (catalog, selection, settings and admitted bounds) qualifies the
  // full publication; it is kept out of the content digest so that plants differing
  // only in work budgets can be compared for identical content.
  w.key("universe");
  w.hash(snapshot.universe_digest);
  w.end_object();
  snapshot.digest = w.digest();
}

// Stage one immutable publication into a free preallocated slot. Masks applied here are
// current-state gates (owner, component lock/bridge, combined cross); rows keep their
// original kind and numeric content as diagnostics.
bool TickerPlant::publish(CoreSeq applied_at, PlantEffects &effects) {
  std::optional<std::uint32_t> free;
  for (std::uint32_t s = 0; s < slots_.size(); ++s)
    if (s != current_slot_ && slots_[s].leases == 0) {
      free = s;
      break;
    }
  if (!free || publication_revision_ == UINT64_MAX) {
    // No allocation: latch every owner unavailable so no old snapshot looks fresh.
    for (std::uint32_t o = 0; o < universe_->owners.size(); ++o)
      (void)adapter_->set_publication_fence(o, true);
    effects.publication_failure = Reason::snapshot_pool_exhausted;
    ++counters_.publication_refusals;
    ++gate_serial_;
    trace(PlantStage::publication_refused, applied_at, Reason::snapshot_pool_exhausted);
    return false;
  }
  // A slot is free: clear any publication fence before stamping the new publication so
  // the stamps it carries are the ones current after this call.
  for (std::uint32_t o = 0; o < universe_->owners.size(); ++o)
    (void)adapter_->set_publication_fence(o, false);
  auto &snapshot = slots_[*free].snapshot;
  snapshot.run = universe_->settings.run;
  snapshot.boot = universe_->settings.boot;
  snapshot.config_hash = universe_->settings.config_hash;
  snapshot.catalog = universe_->catalog_ref;
  snapshot.universe_digest = universe_->universe_digest;
  snapshot.core_sequence = applied_at;
  snapshot.publication_revision = ++publication_revision_;
  snapshot.hold_revision = holds_.revision();
  snapshot.partial_universe = universe_->manifest.partial;
  snapshot.owners.assign(adapter_->owners().begin(), adapter_->owners().end());
  snapshot.direct.assign(direct_.begin(), direct_.end());
  snapshot.disseminated.assign(disseminated_.begin(), disseminated_.end());
  snapshot.local.clear();
  snapshot.recipes.clear();
  std::size_t enabled = 0, complete = 0, ready = 0;
  for (std::size_t r = 0; r < recipes_.size(); ++r) {
    const auto &rt = recipes_[r];
    const bool is_ready =
        rt.state == RecipeState::ready_complete || rt.state == RecipeState::ready_partial;
    const auto begin = local_begin(static_cast<std::uint16_t>(r));
    for (std::size_t i = begin; i < begin + rt.row_count; ++i) {
      const auto &row = local_rows_[i];
      // Cannot trigger: snapshot.local and local_rows_ share the admitted capacity.
      if (snapshot.local.size() == snapshot.local.capacity())
        break;
      snapshot.local.push_back(row);
      if (!is_ready && snapshot.local.back().eligible) {
        snapshot.local.back().eligible = false;
        snapshot.local.back().reason = rt.reason;
      }
    }
    auto coverage = rt.coverage;
    coverage.state = rt.state;
    coverage.reason = rt.reason;
    coverage.dependency_revision = rt.dependency_revision;
    if (active_ && *active_ == r) {
      if (label_progress_.done) {
        coverage.remaining = labels_.tuples - cursor_;
        coverage.remaining_is_exact = true;
      } else {
        // The tuple count is not known until every source's labels exist: report the
        // documented lower bound (zero, never read as exhaustion) as inexact.
        coverage.remaining = 0;
        coverage.remaining_is_exact = false;
        coverage.reason = Reason::remaining_unknown;
      }
    }
    snapshot.recipes.push_back(coverage);
    if (rt.state != RecipeState::disabled)
      ++enabled;
    complete += rt.state == RecipeState::ready_complete ? 1u : 0u;
    ready += is_ready ? 1u : 0u;
  }
  // A recipe-free (LAB_EQUITY_DIRECT_V1-only) universe has no local discovery to do, so
  // its discovery coverage is complete; direct rows still carry their own gates.
  snapshot.aggregate =
      (recipes_.empty() || (enabled != 0 && complete == enabled)) && !snapshot.partial_universe
          ? contracts::Coverage::complete
      : ready != 0 ? contracts::Coverage::partial
                   : contracts::Coverage::unavailable;

  // Owner and component masks.
  const auto mask = [&](std::vector<OpportunityRecord> &rows) {
    for (auto &row : rows) {
      if (!row.eligible)
        continue;
      const auto &owner = snapshot.owners[row.owner_index];
      if (!owner.currently_available) {
        row.eligible = false;
        row.reason = owner.reason == Reason::none ? Reason::owner_unavailable : owner.reason;
      } else if (holds_.locked(row.conflict)) {
        row.eligible = false;
        row.reason = Reason::component_busy;
      } else if (holds_.bridged(owner.owner)) {
        row.eligible = false;
        row.reason = Reason::public_reconciliation_required;
      }
    }
  };
  mask(snapshot.direct);
  mask(snapshot.disseminated);
  mask(snapshot.local);
  std::sort(snapshot.local.begin(), snapshot.local.end(), row_less);

  // Combined crossed envelope per target from eligible native quotes and completed
  // numerically eligible local rows, without adding quantities. A crossed or locked
  // envelope withholds every new native action on that target (§8.2); rows remain as
  // analytical diagnostics of their original kind.
  snapshot.combined_crossed.clear();
  for (const auto &instrument : universe_->instruments) {
    std::optional<Rational> best_ask, best_bid;
    const auto scan = [&](const std::vector<OpportunityRecord> &rows) {
      for (const auto &row : rows) {
        if (!row.eligible || !(row.target == instrument.id))
          continue;
        // A BUY row lifts an ask; a SELL row hits a bid.
        if (row.side == Side::buy && (!best_ask || row.theoretical < *best_ask))
          best_ask = row.theoretical;
        if (row.side == Side::sell && (!best_bid || row.theoretical > *best_bid))
          best_bid = row.theoretical;
      }
    };
    scan(snapshot.direct);
    scan(snapshot.disseminated);
    scan(snapshot.local);
    if (!best_ask || !best_bid || *best_bid < *best_ask)
      continue;
    snapshot.combined_crossed.push_back(instrument.id);
    for (auto *rows : {&snapshot.direct, &snapshot.disseminated, &snapshot.local})
      for (auto &row : *rows)
        if (row.target == instrument.id && row.eligible) {
          row.eligible = false;
          row.reason = Reason::combined_crossed;
        }
  }

  // Ledger check: the canonical encoder must stay inside the admitted digest buffer.
  const auto digest_capacity = digest_buffer_.capacity();
  digest(snapshot);
  if (digest_buffer_.capacity() != digest_capacity)
    ++counters_.digest_buffer_overruns;
  current_slot_ = *free;
  effects.published = true;
  effects.publication_revision = snapshot.publication_revision;
  ++counters_.publications;
  counters_.direct_rows = snapshot.direct.size();
  counters_.disseminated_rows = snapshot.disseminated.size();
  counters_.local_rows = snapshot.local.size();
  // Row gauges describe the current publication only.
  counters_.eligible_rows = 0;
  counters_.analytical_rows = 0;
  counters_.depletion_deficits = 0;
  for (const auto *rows : {&snapshot.direct, &snapshot.disseminated, &snapshot.local})
    for (const auto &row : *rows) {
      counters_.eligible_rows += row.eligible ? 1u : 0u;
      counters_.analytical_rows +=
          row.actionability == contracts::Actionability::analytical_only ? 1u : 0u;
      counters_.depletion_deficits += row.depletion_deficit ? 1u : 0u;
    }
  PlantTraceRecord record;
  record.stage = PlantStage::candidate_publication;
  record.core_sequence = applied_at;
  record.publication_revision = snapshot.publication_revision;
  record.gate_serial = gate_serial_;
  record.hold_revision = snapshot.hold_revision;
  record.digest = snapshot.digest;
  if (!trace_.append(record))
    ++counters_.trace_dropped;
  return true;
}

// Apply one receiver application: adapter ingest (gates), synchronous withdrawal of the
// reverse-dependency closure, native rebuild, then publication.
PlantEffects TickerPlant::on_receiver(CoreSeq applied_at, ChannelId owner,
                                      const market_data::ReducerOutput &output,
                                      const market_data::BookStore &store,
                                      std::span<const market_data::RecoveryResult> results) {
  PlantEffects effects;
  effects.applied_at = applied_at;
  std::fill(touched_.begin(), touched_.end(), 0);
  auto delta = adapter_->ingest(applied_at, owner, output, store, results);
  if (!delta) {
    effects.reason = delta.error();
    // The adapter already withdrew the owner; withdraw every recipe it owns.
    for (std::uint32_t o = 0; o < universe_->owners.size(); ++o)
      if (universe_->owners[o].channel == owner)
        for (std::uint16_t r = 0; r < universe_->recipes.size(); ++r)
          if (universe_->recipes[r].owner_index == o)
            touch_recipe(r, effects);
    effects.owner_withdrawn = true;
  } else {
    const auto &d = delta.value();
    for (const auto slot : d.changed.values())
      for (const auto r : universe_->instruments[slot].dependents.values())
        touch_recipe(r, effects);
    if (d.owner_gate_changed || d.lineage_changed)
      for (std::uint16_t r = 0; r < universe_->recipes.size(); ++r)
        if (universe_->recipes[r].owner_index == d.owner_index)
          touch_recipe(r, effects);
    effects.owner_withdrawn = !adapter_->owner(d.owner_index).currently_available;
  }
  if (effects.withdrawn_recipes != 0 || effects.owner_withdrawn)
    ++gate_serial_;
  effects.gate_serial = gate_serial_;
  trace(PlantStage::receiver_view_accepted, applied_at, effects.reason);
  if (effects.withdrawn_recipes != 0)
    trace(PlantStage::invalidation_applied, applied_at, Reason::source_version_changed);
  rebuild_native_rows();
  publish(applied_at, effects);
  return effects;
}

// Apply a committed hold overlay. A refused overlay changes nothing. Any accepted change
// withdraws the residual capacity of every recipe touching an instrument in the old or
// new hold set immediately; newly freed capacity appears only after fresh refresh.
PlantEffects TickerPlant::on_holds(CoreSeq applied_at, const HoldOverlay &overlay) {
  PlantEffects effects;
  effects.applied_at = applied_at;
  std::fill(touched_.begin(), touched_.end(), 0);
  std::fill(flags_.begin(), flags_.end(), 0);
  const auto previous = holds_.revision();
  for (const auto &row : holds_.rows())
    if (const auto slot = universe_->slot(row.first.instrument))
      flags_[*slot] = 1;
  const auto reason =
      holds_.install(overlay, universe_->settings.run, universe_->catalog_ref.catalog);
  if (reason != Reason::none) {
    effects.reason = reason;
    ++counters_.hold_refusals;
    trace(PlantStage::hold_overlay_refused, applied_at, reason);
    return effects;
  }
  if (holds_.revision() == previous)
    return effects;
  ++counters_.hold_overlays;
  for (const auto &row : holds_.rows())
    if (const auto slot = universe_->slot(row.first.instrument))
      flags_[*slot] = 1;
  for (std::uint16_t s = 0; s < flags_.size(); ++s)
    if (flags_[s])
      for (const auto r : universe_->instruments[s].dependents.values())
        touch_recipe(r, effects);
  for (const auto &lock : holds_.locks())
    if (lock.phase != contracts::WaveReconciliation::reconciled)
      ++counters_.component_blocks;
  ++gate_serial_;
  effects.gate_serial = gate_serial_;
  trace(PlantStage::hold_overlay_applied, applied_at, Reason::none);
  rebuild_native_rows();
  publish(applied_at, effects);
  return effects;
}

// The core applies lifecycle time in order; regressions are refused. Recipes whose gate
// classification changes are withdrawn or dirtied; no refresh can grant permission.
PlantEffects TickerPlant::on_lifecycle_time(CoreSeq applied_at, std::int64_t utc_ns) {
  PlantEffects effects;
  effects.applied_at = applied_at;
  if (gates_.lifecycle_known && utc_ns < gates_.lifecycle_ns) {
    effects.reason = Reason::stale_revision;
    return effects;
  }
  gates_.lifecycle_known = true;
  gates_.lifecycle_ns = utc_ns;
  std::fill(touched_.begin(), touched_.end(), 0);
  for (std::uint16_t r = 0; r < universe_->recipes.size(); ++r) {
    const auto &rt = recipes_[r];
    const auto gate = recipe_gate(universe_->recipes[r]);
    const bool available =
        rt.state != RecipeState::unavailable_input && rt.state != RecipeState::disabled;
    if ((gate == Reason::none) != available ||
        (gate != Reason::none && gate != rt.reason && !available))
      touch_recipe(r, effects);
  }
  if (effects.withdrawn_recipes != 0)
    ++gate_serial_;
  effects.gate_serial = gate_serial_;
  trace(PlantStage::lifecycle_applied, applied_at, Reason::none);
  rebuild_native_rows();
  publish(applied_at, effects);
  return effects;
}

// Scoped invalidation: nonallocating gate change first, publication second.
PlantEffects TickerPlant::invalidate(CoreSeq applied_at, ChannelId owner, Reason cause) {
  PlantEffects effects;
  effects.applied_at = applied_at;
  std::fill(touched_.begin(), touched_.end(), 0);
  for (std::uint32_t o = 0; o < universe_->owners.size(); ++o) {
    if (!(universe_->owners[o].channel == owner))
      continue;
    (void)adapter_->withdraw(o, cause);
    effects.owner_withdrawn = true;
    for (std::uint16_t r = 0; r < universe_->recipes.size(); ++r)
      if (universe_->recipes[r].owner_index == o)
        touch_recipe(r, effects);
  }
  if (!effects.owner_withdrawn) {
    effects.reason = Reason::owner_mismatch;
    return effects;
  }
  ++gate_serial_;
  effects.gate_serial = gate_serial_;
  trace(PlantStage::invalidation_applied, applied_at, cause);
  rebuild_native_rows();
  publish(applied_at, effects);
  return effects;
}

// Canonicalize, merge true equivalents, apply retention bounds and commit the active
// recipe's rows atomically.
void TickerPlant::complete_active() {
  const auto r = *active_;
  auto &rt = recipes_[r];
  std::sort(staging_.begin(), staging_.end(), row_less);
  std::size_t kept = 0;
  for (std::size_t i = 0; i < staging_.size(); ++i) {
    if (kept != 0 && equivalent(staging_[kept - 1], staging_[i])) {
      auto &representative = staging_[kept - 1];
      if (!representative.alternatives.try_push(staging_[i].tuple_ordinal))
        representative.alternatives_truncated = true;
      continue;
    }
    if (kept != i)
      staging_[kept] = staging_[i];
    ++kept;
  }
  // Global local retention: other recipes' rows share the one admitted table, so this
  // recipe may keep only what they leave of `local_capacity`.
  const std::uint64_t others = local_rows_.size() - rt.row_count;
  const auto budget =
      universe_->envelope.local_capacity > others ? universe_->envelope.local_capacity - others : 0;
  bool truncated = false;
  if (kept > budget) {
    // Deterministic retained prefix, published only at this recipe's completed boundary.
    kept = static_cast<std::size_t>(budget);
    truncated = true;
  }
  // Atomic replacement of this recipe's segment. others + kept <= local_capacity ==
  // capacity(), so the insert stays inside the reservation (no reallocation).
  erase_local(r);
  const auto begin = static_cast<std::ptrdiff_t>(local_begin(r));
  local_rows_.insert(local_rows_.begin() + begin, staging_.begin(),
                     staging_.begin() + static_cast<std::ptrdiff_t>(kept));
  rt.row_count = static_cast<std::uint32_t>(kept);
  std::uint64_t rejected = 0;
  for (std::size_t i = 0; i < kept; ++i)
    rejected += local_rows_[static_cast<std::size_t>(begin) + i].eligible ? 0u : 1u;
  rt.state = truncated ? RecipeState::ready_partial : RecipeState::ready_complete;
  rt.reason = truncated ? Reason::candidate_limit : Reason::none;
  rt.coverage.state = rt.state;
  rt.coverage.status = truncated ? contracts::Coverage::partial : contracts::Coverage::complete;
  rt.coverage.examined_tuples = active_work_.tuples;
  rt.coverage.labels = active_work_.labels;
  rt.coverage.retained = kept;
  rt.coverage.rejected = rejected;
  rt.coverage.remaining = 0;
  rt.coverage.remaining_is_exact = true;
  rt.coverage.dependency_revision = rt.dependency_revision;
  rt.coverage.reason = rt.reason;
  ++counters_.recipe_completions;
  active_.reset();
  staging_.clear();
}

// Deterministic bounded refresh: round robin over DIRTY recipes by recipe slot, one
// recipe in progress at a time. Every unit (residual check, label, tuple start, slice or
// capacity check, staging push) is admitted against the remaining allowance before it
// runs, so charged work never exceeds the effective limits; the first exhausted bound
// ends the slice and the label/tuple progress records resume it on the next call.
RefreshOutcome TickerPlant::refresh(CoreSeq applied_at, RefreshBudget budget) {
  RefreshOutcome out;
  const auto &bounds = universe_->bounds;
  // Effective per-call limits: caller budget, admitted refresh slice, core fairness.
  WorkAllowance allowance;
  allowance.tuples = std::min({budget.tuples, bounds.refresh_tuples, bounds.fairness_tuples});
  allowance.checks = std::min({budget.checks, bounds.refresh_checks, bounds.fairness_checks});
  allowance.labels = std::min(budget.labels, bounds.refresh_labels);
  std::uint64_t pushes_left = bounds.refresh_pushes;
  RefreshWork used;
  bool completed = false, yielded = false;
  const auto n = static_cast<std::uint16_t>(recipes_.size());
  // Fault the active recipe: no rows of a faulted refresh are ever published.
  const auto fault_active = [&](Reason reason) {
    const auto r = *active_;
    auto &rt = recipes_[r];
    rt.state = RecipeState::faulted;
    rt.reason = reason == Reason::none ? Reason::fault : reason;
    rt.coverage.state = rt.state;
    rt.coverage.reason = rt.reason;
    ++counters_.recipe_faults;
    active_.reset();
    staging_.clear();
    label_progress_ = {};
    tuple_progress_ = {};
    round_robin_ = static_cast<std::uint16_t>((r + 1) % n);
    completed = true;
  };
  while (!yielded) {
    if (!active_) {
      std::optional<std::uint16_t> next;
      for (std::uint16_t k = 0; k < n; ++k) {
        const auto idx = static_cast<std::uint16_t>((round_robin_ + k) % n);
        if (recipes_[idx].state == RecipeState::dirty) {
          next = idx;
          break;
        }
      }
      if (!next)
        break;
      // Activation itself is free; it only freezes the dependency revision.
      auto &rt = recipes_[*next];
      active_ = *next;
      rt.state = RecipeState::refreshing;
      rt.frozen_revision = rt.dependency_revision;
      cursor_ = 0;
      staging_.clear();
      active_work_ = {};
      label_progress_ = {};
      tuple_progress_ = {};
      trace(PlantStage::refresh_started, applied_at, Reason::none,
            static_cast<std::int32_t>(universe_->recipes[*next].id.value()));
    }
    const auto r = *active_;
    auto &rt = recipes_[r];
    const auto &recipe = universe_->recipes[r];
    // A dependency change since freezing would already have discarded this recipe;
    // this check makes the continuation rule explicit (§7.3 continuation tokens).
    if (rt.frozen_revision != rt.dependency_revision) {
      active_.reset();
      staging_.clear();
      label_progress_ = {};
      tuple_progress_ = {};
      ++out.recipes_restarted;
      continue;
    }
    // Phase 1: labels (resumable per residual check and per label).
    if (!label_progress_.done) {
      RefreshWork work;
      const auto reason = advance_labels(*universe_, recipe, *adapter_, holds_, labels_,
                                         label_progress_, allowance, work);
      used.labels += work.labels;
      used.checks += work.checks;
      active_work_.labels += work.labels;
      active_work_.checks += work.checks;
      if (reason != Reason::none) {
        trace(PlantStage::refresh_started, applied_at, reason,
              static_cast<std::int32_t>(recipe.id.value()));
        fault_active(reason);
        continue;
      }
      if (!label_progress_.done) {
        yielded = true;
        break;
      }
    }
    // Phase 2: tuples (resumable per tuple start and per slice/capacity check).
    bool faulted = false;
    while (cursor_ < labels_.tuples) {
      if (!tuple_progress_.active) {
        // A tuple starts only if its staging push is also admissible this call.
        if (allowance.tuples == 0 || pushes_left == 0) {
          yielded = true;
          break;
        }
        RefreshWork work;
        const auto reason = begin_tuple(*universe_, recipe, labels_, cursor_, tuple_progress_,
                                        tuple_row_, allowance, work);
        used.tuples += work.tuples;
        active_work_.tuples += work.tuples;
        if (reason != Reason::none) {
          fault_active(reason);
          faulted = true;
          break;
        }
      }
      RefreshWork work;
      const auto reason = advance_tuple(*universe_, recipe, labels_, *adapter_, holds_,
                                        tuple_progress_, tuple_row_, allowance, work);
      used.checks += work.checks;
      active_work_.checks += work.checks;
      if (reason != Reason::none ||
          (!tuple_progress_.active && staging_.size() == staging_.capacity())) {
        fault_active(reason);
        faulted = true;
        break;
      }
      if (tuple_progress_.active) {
        // Check allowance exhausted mid-tuple: resume this tuple next call.
        yielded = true;
        break;
      }
      if (!tuple_row_.eligible) {
        ++counters_.failed_tuples;
        ++out.reason_counts[static_cast<std::size_t>(tuple_row_.reason) % out.reason_counts.size()];
      }
      staging_.push_back(tuple_row_);
      --pushes_left;
      ++used.pushes;
      ++active_work_.pushes;
      ++cursor_;
    }
    if (faulted || yielded)
      continue;
    complete_active();
    ++out.recipes_completed;
    completed = true;
    round_robin_ = static_cast<std::uint16_t>((r + 1) % n);
    label_progress_ = {};
    trace(PlantStage::refresh_completed, applied_at, rt.reason,
          static_cast<std::int32_t>(recipe.id.value()),
          RefreshWork{rt.coverage.examined_tuples, rt.coverage.labels, 0, 0});
  }
  counters_.tuples += used.tuples;
  counters_.labels += used.labels;
  counters_.checks += used.checks;
  if (yielded)
    trace(PlantStage::refresh_yielded, applied_at, Reason::work_budget, -1, used);
  // Publish only when a recipe's state changed (completed or faulted).
  PlantEffects effects;
  effects.applied_at = applied_at;
  if (completed && publish(applied_at, effects)) {
    out.published = true;
    out.published_revision = effects.publication_revision;
  }
  out.work = used;
  out.continuation = continuation_pending();
  out.aggregate = current().aggregate;
  return out;
}

// Work remains when a recipe is in progress or any recipe is DIRTY.
bool TickerPlant::continuation_pending() const noexcept {
  if (active_)
    return true;
  return std::any_of(recipes_.begin(), recipes_.end(),
                     [](const auto &rt) { return rt.state == RecipeState::dirty; });
}

// Look up one recipe's state by identity.
RecipeState TickerPlant::recipe_state(RecipeId id) const noexcept {
  for (std::size_t r = 0; r < recipes_.size(); ++r)
    if (universe_->recipes[r].id == id)
      return recipes_[r].state;
  return RecipeState::disabled;
}

// Look up one recipe's coverage by identity.
const RecipeCoverage *TickerPlant::coverage(RecipeId id) const noexcept {
  for (std::size_t r = 0; r < recipes_.size(); ++r)
    if (universe_->recipes[r].id == id)
      return &recipes_[r].coverage;
  return nullptr;
}

// Look up one construction's state by (outer recipe identity, composition depth).
RecipeState TickerPlant::recipe_state(RecipeId id, std::uint32_t depth) const noexcept {
  for (std::size_t r = 0; r < recipes_.size(); ++r)
    if (universe_->recipes[r].id == id && universe_->recipes[r].composition_depth == depth)
      return recipes_[r].state;
  return RecipeState::disabled;
}

// Look up one construction's coverage by (outer recipe identity, composition depth).
const RecipeCoverage *TickerPlant::coverage(RecipeId id, std::uint32_t depth) const noexcept {
  for (std::size_t r = 0; r < recipes_.size(); ++r)
    if (universe_->recipes[r].id == id && universe_->recipes[r].composition_depth == depth)
      return &recipes_[r].coverage;
  return nullptr;
}

// B for a key: the current explicit level at that exact price in the key's own lineage.
std::optional<std::int64_t>
TickerPlant::raw_quantity(const contracts::PrimitiveResourceKey &key) const noexcept {
  const auto slot = universe_->slot(key.instrument);
  if (!slot ||
      key.known_source_domain != static_cast<std::uint32_t>(contracts::BookDomain::explicit_book))
    return std::nullopt;
  const auto &owner = adapter_->owner(universe_->instruments[*slot].owner_index);
  if (owner.lineage != key.lineage_epoch)
    return std::nullopt;
  const auto &side =
      adapter_->instrument(*slot)
          .sides[market_data::side_index(contracts::BookDomain::explicit_book, key.side)];
  for (const auto &level : side.levels.values())
    if (level.price == key.price)
      return level.quantity;
  return std::nullopt;
}

// Hand out a generation-checked lease on the current publication.
Result<contracts::PoolHandle, Reason> TickerPlant::acquire_snapshot() {
  for (std::uint32_t h = 0; h < handles_.size(); ++h) {
    auto &handle = handles_[h];
    if (handle.active)
      continue;
    handle.active = true;
    handle.slot = current_slot_;
    ++slots_[current_slot_].leases;
    contracts::PoolHandle out;
    out.pool = 1;
    out.slot = h;
    out.generation = handle.generation;
    out.owner = slots_[current_slot_].snapshot.publication_revision;
    const auto &snapshot = slots_[current_slot_].snapshot;
    out.bytes = (snapshot.direct.size() + snapshot.disseminated.size() + snapshot.local.size()) *
                sizeof(OpportunityRecord);
    ++counters_.snapshot_acquired;
    ++counters_.active_handles;
    counters_.handle_high_water = std::max(counters_.handle_high_water, counters_.active_handles);
    trace(PlantStage::snapshot_acquired, last_applied_, Reason::none);
    return out;
  }
  ++counters_.snapshot_refused;
  return Result<contracts::PoolHandle, Reason>::failure(Reason::snapshot_pool_exhausted);
}

// Resolve a handle to its immutable snapshot; stale or foreign handles resolve to null.
const PlantSnapshot *TickerPlant::view(const contracts::PoolHandle &handle) const noexcept {
  if (handle.pool != 1 || handle.slot >= handles_.size())
    return nullptr;
  const auto &entry = handles_[handle.slot];
  if (!entry.active || entry.generation != handle.generation)
    return nullptr;
  return &slots_[entry.slot].snapshot;
}

// Generation-checked release. A stale or double release is a fault and reclaims nothing.
Reason TickerPlant::release_snapshot(const contracts::PoolHandle &handle) {
  if (handle.pool != 1 || handle.slot >= handles_.size()) {
    ++counters_.snapshot_stale_release;
    return Reason::stale_handle;
  }
  auto &entry = handles_[handle.slot];
  if (!entry.active || entry.generation != handle.generation) {
    ++counters_.snapshot_stale_release;
    return Reason::stale_handle;
  }
  entry.active = false;
  if (entry.generation == UINT64_MAX)
    return Reason::overflow;
  ++entry.generation;
  --slots_[entry.slot].leases;
  --counters_.active_handles;
  ++counters_.snapshot_released;
  trace(PlantStage::snapshot_released, last_applied_, Reason::none);
  return Reason::none;
}

// Projection/revalidation bookkeeping supplied by planner_projection.cpp.
void TickerPlant::note(PlantStage stage, Reason reason, bool fast_path) {
  if (stage == PlantStage::portfolio_revalidation) {
    if (reason != Reason::none)
      ++counters_.revalidation_rejected;
    else if (fast_path)
      ++counters_.revalidation_fast;
    else
      ++counters_.revalidation_exact;
  } else if (stage == PlantStage::parent_projection)
    ++counters_.projections;
  ++counters_.reasons[static_cast<std::size_t>(reason) % counters_.reasons.size()];
  trace(stage, last_applied_, reason);
}

// Append a bounded stage record; refusal is counted, never silent.
void TickerPlant::trace(PlantStage stage, CoreSeq seq, Reason reason, std::int32_t recipe,
                        const RefreshWork &work) {
  if (seq.value() != 0)
    last_applied_ = seq;
  PlantTraceRecord record;
  record.stage = stage;
  record.core_sequence = seq;
  record.publication_revision = publication_revision_;
  record.gate_serial = gate_serial_;
  record.hold_revision = holds_.revision();
  record.recipe = recipe;
  record.work = work;
  record.reason = reason;
  if (recipe >= 0)
    for (std::size_t r = 0; r < recipes_.size(); ++r)
      if (universe_->recipes[r].id.value() == static_cast<std::uint32_t>(recipe))
        record.dependency_revision = recipes_[r].dependency_revision;
  if (!trace_.append(record))
    ++counters_.trace_dropped;
}

} // namespace atlas::implied
