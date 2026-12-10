// Ticker plant composition and candidate publication. See candidates.hpp.
// Ownership: engine host workstream; core thread only.
#include <algorithm>
#include <atlas/engine/candidates.hpp>
#include <atlas/implied/reference_compiler.hpp>
#include <map>
#include <set>
#include <sstream>

namespace atlas::engine {
namespace c = atlas::contracts;
namespace im = atlas::implied;
namespace ex = atlas::execution;

// The named selection. Depth-two composed rows are executable only at matcher depth two;
// below that the ticker marks them ANALYTICAL_ONLY itself. Matcher depth 0 is refused for
// every selection with recipes.
Result<im::SupportSelection, std::string>
support_selection(const std::string &name, const Catalog &catalog, unsigned matching_depth) {
  using R = Result<im::SupportSelection, std::string>;
  // A matcher that implies nothing (scenario native_depth 0) cannot execute recipe rows;
  // only the recipe-free equity selection may run against it.
  if (matching_depth == 0 && name != "equity_direct")
    return R::failure("TICKER_CONFIG: scenario native_depth 0 implies nothing; selection " + name +
                      " compiles executable recipe rows");
  if (name == "basic_cl")
    return im::basic_cl_selection();
  if (name == "deep_cl")
    return im::deep_cl_selection(matching_depth);
  if (name == "equity_direct")
    return im::equity_direct_selection(catalog);
  if (name == "demo")
    return im::demo_selection(catalog, matching_depth);
  return R::failure("TICKER_CONFIG: unknown selection " + name);
}

// Compile the configured selection over every owner and create the plant.
Result<std::unique_ptr<TickerService>, std::string>
TickerService::create(std::shared_ptr<const Catalog> catalog, const TickerRunIdentity &identity,
                      const TickerConfig &config, std::span<const TickerOwnerScope> owners,
                      unsigned matching_depth) {
  using Failure = Result<std::unique_ptr<TickerService>, std::string>;
  im::EffectiveSettings settings;
  settings.run = identity.run;
  settings.boot = identity.boot;
  settings.config = identity.config;
  settings.config_hash = identity.config_hash;
  settings.settings_revision = config.settings_revision;
  settings.producer = identity.producer;
  settings.conflict_prefix = config.conflict_prefix;
  // Each owner binding names the receiver owner channel whose store the plant reads and
  // its allowlist: the configured subset or the owner's whole admitted allowlist.
  std::vector<TickerOwnerScope> narrowed;
  for (const auto &scope : owners) {
    const auto configured =
        std::find_if(config.owners.begin(), config.owners.end(),
                     [&](const auto &o) { return o.owner_channel == scope.owner.value(); });
    TickerOwnerScope bound = scope;
    if (configured != config.owners.end() && !configured->instruments.empty()) {
      bound.allowlist.clear();
      for (const auto &hex : configured->instruments) {
        auto id = InstrumentId::parse(hex);
        if (!id)
          return Failure::failure("TICKER_CONFIG: invalid instrument id " + hex);
        if (std::find(scope.allowlist.begin(), scope.allowlist.end(), id.value()) ==
            scope.allowlist.end())
          return Failure::failure("TICKER_CONFIG: instrument " + hex +
                                  " is not in the receiver owner's admitted allowlist");
        bound.allowlist.push_back(id.value());
      }
    }
    std::sort(bound.allowlist.begin(), bound.allowlist.end());
    // The explicit owner -> layout channel binding; the compiler validates it (one owner
    // per layout channel, every allowlisted instrument on its owner's layout channel).
    settings.owners.push_back({bound.owner, bound.allowlist, bound.layout_channel});
    narrowed.push_back(std::move(bound));
  }
  // The plant compiles against the original catalog (the receiver's and the core's).
  auto selection = support_selection(config.selection, *catalog, matching_depth);
  if (!selection)
    return Failure::failure(selection.error());
  auto compiled =
      im::compile(catalog, identity.catalog, settings, selection.value(), im::PlantBounds{});
  if (!compiled)
    return Failure::failure("TICKER_COMPILE: " + compiled.error().code + " " +
                            compiled.error().path + " " + compiled.error().detail);
  auto plant = im::TickerPlant::create(compiled.value());
  if (!plant)
    return Failure::failure("TICKER_CREATE: " + plant.error().code + " " + plant.error().detail);
  std::unique_ptr<TickerService> service(new TickerService());
  for (const auto &scope : narrowed)
    service->owners_.push_back(scope.owner);
  service->matching_depth_ = matching_depth;
  service->selection_ = config.selection;
  service->plant_ = std::move(plant.value());
  return service;
}

// The `source` channel of the owner's native binding (its catalog layout channel).
std::optional<ChannelId> native_layout_channel(const SharedContractBundle &bundle,
                                               ChannelId owner) {
  if (!bundle.configuration.v2)
    return std::nullopt;
  for (const auto &native : bundle.configuration.v2->native)
    if (native.incremental == owner)
      return native.source;
  return std::nullopt;
}

// Ingest one committed owner application (withdrawal precedes publication in the plant).
im::PlantEffects TickerService::on_receiver(CoreSeq applied_at, const OwnerApplication &application,
                                            const market_data::BookStore &store) {
  return plant_->on_receiver(applied_at, application.owner, application.output.reducer, store,
                             application.output.results);
}

// Refresh in bounded slices until the plant reports no continuation or the slice cap.
im::RefreshOutcome TickerService::refresh(CoreSeq applied_at, std::uint32_t max_slices) {
  im::RefreshOutcome last;
  for (std::uint32_t slice = 0; slice < max_slices; ++slice) {
    last = plant_->refresh(applied_at);
    if (!last.continuation)
      break;
  }
  return last;
}

im::PlantEffects TickerService::on_holds(CoreSeq applied_at, const im::HoldOverlay &overlay) {
  return plant_->on_holds(applied_at, overlay);
}

im::PlantEffects TickerService::on_lifecycle_time(CoreSeq applied_at, std::int64_t utc_ns) {
  return plant_->on_lifecycle_time(applied_at, utc_ns);
}

// Every published field, so any change (including capacity or source cuts) is visible.
std::string candidate_signature(const c::CandidateView &view) {
  std::ostringstream out;
  out << decision_signature(view) << "|m" << view.maximum_bundles.value() << "|f"
      << view.predicted_friction.coefficient;
  for (const auto &source : view.sources)
    out << "|s" << source.instrument.hex() << ':' << source.version << ':'
        << source.cut.packet.value() << ':' << source.cut.event_ordinal;
  return out.str();
}

// Fields the core gate requires to be unchanged for a plan made over this view.
std::string decision_signature(const c::CandidateView &view) {
  std::ostringstream out;
  out << view.target.hex() << '|' << static_cast<int>(view.side) << '|'
      << static_cast<int>(view.kind) << '|' << (view.recipe ? view.recipe->value() : 0u) << '|'
      << view.composition_depth << '|' << view.limit.coefficient << '|'
      << c::native_steps(view.target_quantum) << '|' << view.conflict.hex() << '|'
      << static_cast<int>(view.actionability) << '|' << view.opaque_origins << '|'
      << view.delivered_progress.amount.numerator() << '/'
      << view.delivered_progress.amount.denominator() << '@'
      << view.delivered_progress.unit.value();
  for (const auto &use : view.consumption)
    out << "|u" << use.key.instrument.hex() << ':' << use.key.known_source_domain << ':'
        << static_cast<int>(use.key.side) << ':' << use.key.price.coefficient << ':'
        << use.key.lineage_epoch << ':' << c::native_steps(use.lots_per_bundle);
  for (const auto &source : view.sources)
    out << "|b" << source.instrument.hex() << ':' << source.lineage_epoch;
  return out.str();
}

// Catalog admission reference anchors of the given instruments.
Result<std::vector<AllocatedPrice>, std::string>
admission_references(const CatalogData &catalog, std::span<const InstrumentId> instruments) {
  using R = Result<std::vector<AllocatedPrice>, std::string>;
  std::vector<AllocatedPrice> prices;
  for (const auto &id : instruments) {
    const auto spec = std::find_if(catalog.instruments.begin(), catalog.instruments.end(),
                                   [&](const auto &row) { return row.id == id; });
    if (spec == catalog.instruments.end())
      return R::failure("PREF: instrument " + id.hex() + " is not in the catalog");
    const auto anchor =
        std::find_if(catalog.anchors.begin(), catalog.anchors.end(),
                     [&](const auto &row) { return row.id == spec->admission.reference; });
    if (anchor == catalog.anchors.end())
      return R::failure("PREF: instrument " + id.hex() + " names no reference anchor");
    if (anchor->instrument != id)
      return R::failure("PREF: reference anchor of " + id.hex() + " belongs to " +
                        anchor->instrument.hex());
    prices.push_back({anchor->value, id, AllocationPolicyId{}});
  }
  std::sort(prices.begin(), prices.end(),
            [](const auto &x, const auto &y) { return x.instrument < y.instrument; });
  return prices;
}

// Union of the plants' compiled target universes.
std::vector<InstrumentId> compiled_instruments(std::span<TickerService *const> plants) {
  std::set<InstrumentId> ids;
  for (const auto *service : plants)
    for (const auto &instrument : service->plant().universe().instruments)
      ids.insert(instrument.id);
  return {ids.begin(), ids.end()};
}

CandidatePublisher::CandidatePublisher(std::uint64_t job_prefix,
                                       std::vector<AllocatedPrice> references)
    : job_prefix_(job_prefix) {
  if (!references.empty())
    table_ = std::make_shared<const std::vector<AllocatedPrice>>(std::move(references));
}

const std::vector<AllocatedPrice> *
CandidatePublisher::references(const ParentId &parent) const noexcept {
  auto found = references_.find(parent);
  return found == references_.end() ? nullptr : found->second.get();
}

// The run's catalog Pref table, frozen for `parent` at its first projection.
void CandidatePublisher::freeze(const ParentId &parent) {
  if (!table_ || references_.contains(parent))
    return;
  references_.emplace(parent, table_);
  frozen_.push_back(parent);
}

std::vector<ParentId> CandidatePublisher::take_frozen() {
  std::vector<ParentId> taken;
  taken.swap(frozen_);
  return taken;
}

// Target, consumed resource or source book of `view` on a quarantined instrument.
bool CandidatePublisher::blocked(const c::CandidateView &view) const {
  if (quarantined_.contains(view.target))
    return true;
  for (const auto &use : view.consumption)
    if (quarantined_.contains(use.key.instrument))
      return true;
  for (const auto &source : view.sources)
    if (quarantined_.contains(source.instrument))
      return true;
  return false;
}

// Record instruments withdrawn by an instrument-scoped receiver invalidation.
void CandidatePublisher::quarantine(ChannelId owner, std::span<const InstrumentId> instruments) {
  for (const auto &instrument : instruments)
    quarantined_.insert_or_assign(instrument, owner);
}

// Lift the quarantine of every target `owner` withdrew, after its recovery installed.
void CandidatePublisher::release_owner(ChannelId owner) {
  std::erase_if(quarantined_, [owner](const auto &entry) { return entry.second == owner; });
}

// Drop the signatures of every published row that depends on a withdrawn instrument.
void CandidatePublisher::forget(std::span<const InstrumentId> instruments) {
  // The core erased every view naming one of them (target, consumption or source); the
  // same test on our published views keeps both sides in step, so an unchanged row is
  // installed again after the owner recovers.
  std::vector<InstrumentId> gone(instruments.begin(), instruments.end());
  std::sort(gone.begin(), gone.end());
  gone.erase(std::unique(gone.begin(), gone.end()), gone.end());
  for (const auto &[key, candidate] : published_)
    if (ex::view_references_any(candidate.view, gone))
      signatures_.erase(key);
  std::erase_if(signatures_, [&](const auto &entry) {
    return std::binary_search(gone.begin(), gone.end(), entry.first.target);
  });
}

// One TARGET_EXPOSURE projection per plant over the parent's allowed instruments that
// plant compiles; each (target, side) is offered for its oldest parent only and a
// quarantined target never. Executable best rows per construction go into `next`.
void CandidatePublisher::project_exposure(std::span<TickerService *const> plants,
                                          const ParentId &id, const ex::ParentRow &parent,
                                          const Rational &open,
                                          std::set<std::pair<InstrumentId, Side>> &owned,
                                          std::map<ex::CandidateKey, PublishedCandidate> &next) {
  const auto side = parent.spec.direction;
  for (auto *service : plants) {
    auto &plant = service->plant();
    std::vector<InstrumentId> served;
    for (const auto &target : parent.spec.allowed_instruments)
      if (plant.universe().slot(target) && !owned.contains({target, side}) &&
          !quarantined_.contains(target))
        served.push_back(target);
    if (served.empty())
      continue;
    const auto &snapshot = plant.current();
    freeze(id);
    const auto *prices = references(id);
    if (!prices)
      continue;
    im::ParentContext context;
    context.run = parent.spec.run;
    context.parent = id;
    context.parent_version = parent.decision_version;
    context.job = JobId::generated(job_prefix_, ++job_counter_).value();
    context.side = side;
    context.basis = parent.spec.exposure_basis;
    context.mandate = im::ParentMandate::target_exposure;
    context.allowed_instruments = served;
    context.remaining_progress = open;
    context.admission_prices = *prices;
    auto projected = im::project_for_parent(plant, snapshot, context);
    if (!projected)
      continue;
    for (const auto &target : served)
      owned.insert({target, side});
    const auto &actions = projected.value().actions;
    for (const auto ordinal : im::best_per_construction(projected.value())) {
      const auto &action = actions[ordinal];
      if (action.side == side && action.actionability != c::Actionability::analytical_only &&
          std::find(served.begin(), served.end(), action.target) != served.end())
        next[ex::candidate_key(action)] = {id, action, snapshot.publication_revision,
                                           projected.value().digest};
    }
  }
}

// Several allowed instruments, or a single target whose own exposure basis is not the
// parent's basis.
bool is_basis_target(std::span<TickerService *const> plants, const c::ParentSpec &spec) {
  if (spec.allowed_instruments.size() != 1)
    return spec.allowed_instruments.size() > 1;
  const auto &target = spec.allowed_instruments.front();
  for (const auto *service : plants) {
    const auto &universe = service->plant().universe();
    if (const auto slot = universe.slot(target))
      return universe.instruments[*slot].spec->exposure_basis != spec.exposure_basis;
  }
  return false;
}

// Quarantine filter, then the decision/in-place diff against the last publication.
std::vector<ex::MarketUpdate>
CandidatePublisher::publish(std::map<ex::CandidateKey, PublishedCandidate> next) {
  // A row is offered only while every instrument it depends on is free of a receiver gap.
  std::erase_if(next, [&](const auto &entry) { return blocked(entry.second.view); });
  ex::MarketUpdate withdraw, install;
  // Gone or decision-changed rows are withdrawn first (separate input, by construction
  // key), so the core supersedes jobs that captured the old view and never keeps a
  // stale capacity; a changed row is then installed again below.
  for (const auto &[key, signatures] : signatures_) {
    auto fresh = next.find(key);
    if (fresh == next.end() || decision_signature(fresh->second.view) != signatures.decision)
      withdraw.withdrawn.push_back(key);
  }
  for (const auto &key : withdraw.withdrawn)
    signatures_.erase(key);
  for (const auto &[key, candidate] : next) {
    auto full = candidate_signature(candidate.view);
    auto known = signatures_.find(key);
    if (known == signatures_.end()) {
      install.candidates.push_back(candidate.view);
      signatures_[key] = {decision_signature(candidate.view), std::move(full)};
    } else if (known->second.full != full) {
      // Same decision fields, newer capacity/friction/cuts: replaced in place; a job that
      // captured the old view is revalidated exactly by the core gate, not superseded.
      install.candidates.push_back(candidate.view);
      known->second.full = std::move(full);
    }
  }
  published_ = std::move(next);
  std::vector<ex::MarketUpdate> updates;
  if (!withdraw.withdrawn.empty())
    updates.push_back(std::move(withdraw));
  if (!install.candidates.empty())
    updates.push_back(std::move(install));
  return updates;
}

// Project every live parent, then publish the change against the last publication.
std::vector<ex::MarketUpdate> CandidatePublisher::update(std::vector<TickerService *> plants,
                                                         const ex::CoreState &state) {
  std::map<ex::CandidateKey, PublishedCandidate> next;
  // (target, side) pairs already projected for an older parent.
  std::set<std::pair<InstrumentId, Side>> owned;
  // Parent ids are allocated monotonically, so map order is oldest first.
  for (const auto &[id, row] : state.parents) {
    const auto &parent = *row;
    if (parent.lifecycle != c::ParentLifecycle::active)
      continue;
    // Remaining named-target progress P_remaining = T - C - U (exact); whole lots only.
    auto remaining = subtract(parent.target, parent.confirmed);
    if (!remaining)
      continue;
    auto open = subtract(remaining.value(), ex::unresolved_progress(state, parent));
    if (!open || open.value() <= Rational{})
      continue;
    // A basis target (LAB:SP500:NANO with ES/MES/NES, or a single-member substitution
    // profile) is projected as one TARGET_EXPOSURE mandate per plant: every denomination
    // delivers the catalog progress per contract in the parent basis and whole bundles
    // never exceed the remaining progress (never lots = floor(basis units)).
    if (is_basis_target(plants, parent.spec)) {
      project_exposure(plants, id, parent, open.value(), owned, next);
      continue;
    }
    auto lots = floor_div(open.value().numerator(), open.value().denominator());
    if (!lots || lots.value() <= 0)
      continue;
    for (const auto &target : parent.spec.allowed_instruments) {
      // An older parent already owns this (target, side): the same constructions would
      // be published twice. A quarantined target (receiver gap without recovery) is
      // never offered.
      if (owned.contains({target, parent.spec.direction}) || quarantined_.contains(target))
        continue;
      owned.insert({target, parent.spec.direction});
      for (auto *service : plants) {
        auto &plant = service->plant();
        const auto slot = plant.universe().slot(target);
        // Any compiled target: direct, recipe and composed coverage all project.
        if (!slot)
          continue;
        const auto &snapshot = plant.current();
        freeze(id);
        const auto *prices = references(id);
        if (!prices)
          continue;
        im::ParentContext context;
        context.run = parent.spec.run;
        context.parent = id;
        context.parent_version = parent.decision_version;
        context.job = JobId::generated(job_prefix_, ++job_counter_).value();
        context.target = target;
        context.side = parent.spec.direction;
        context.basis = parent.spec.exposure_basis;
        context.remaining_target_lots = lots.value();
        context.admission_prices = *prices;
        auto projected = im::project_for_parent(plant, snapshot, context);
        if (!projected)
          continue;
        // The core keys candidates by construction (target, side, kind, recipe, depth),
        // so the ticker's best row of EACH construction is published
        // (`best_per_construction`): direct, depth-one and depth-two rows coexist.
        // ANALYTICAL_ONLY rows are not executable and are never published.
        const auto &actions = projected.value().actions;
        for (const auto ordinal : im::best_per_construction(projected.value())) {
          const auto &action = actions[ordinal];
          if (action.target == target && action.side == parent.spec.direction &&
              action.actionability != c::Actionability::analytical_only)
            next[ex::candidate_key(action)] = {id, action, snapshot.publication_revision,
                                               projected.value().digest};
        }
        break;
      }
    }
  }
  auto updates = publish(std::move(next));
  // Drop frozen references of parents that are no longer live (bounded table).
  for (auto it = references_.begin(); it != references_.end();) {
    auto parent = state.parents.find(it->first);
    if (parent == state.parents.end() || parent->second->lifecycle == c::ParentLifecycle::terminal)
      it = references_.erase(it);
    else
      ++it;
  }
  return updates;
}

} // namespace atlas::engine
