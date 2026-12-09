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
// below that the ticker marks them ANALYTICAL_ONLY itself.
Result<im::SupportSelection, std::string>
support_selection(const std::string &name, const Catalog &catalog, unsigned matching_depth) {
  using R = Result<im::SupportSelection, std::string>;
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

// Decision-relevant fields joined into one comparable string.
std::string candidate_signature(const c::CandidateView &view) {
  std::ostringstream out;
  out << view.target.hex() << '|' << static_cast<int>(view.side) << '|' << view.limit.coefficient
      << '|' << c::native_steps(view.target_quantum) << '|' << view.maximum_bundles.value() << '|'
      << static_cast<int>(view.kind) << '|' << static_cast<int>(view.actionability) << '|'
      << (view.recipe ? view.recipe->value() : 0u) << '|' << view.conflict.hex() << '|'
      << view.predicted_friction.coefficient;
  for (const auto &use : view.consumption)
    out << "|u" << use.key.instrument.hex() << ':' << static_cast<int>(use.key.side) << ':'
        << use.key.price.coefficient << ':' << use.key.lineage_epoch << ':'
        << c::native_steps(use.lots_per_bundle);
  for (const auto &source : view.sources)
    out << "|s" << source.instrument.hex() << ':' << source.version << ':' << source.lineage_epoch
        << ':' << source.cut.packet.value() << ':' << source.cut.event_ordinal;
  return out.str();
}

const std::vector<AllocatedPrice> *
CandidatePublisher::references(const ParentId &parent) const noexcept {
  auto found = references_.find(parent);
  return found == references_.end() ? nullptr : &found->second;
}

// Freeze one parent's admission reference vector from current published direct rows: the
// best row per instrument on the parent's side, else on the other side.
void CandidatePublisher::freeze(const ParentId &parent, Side side,
                                const im::PlantSnapshot &snapshot) {
  std::map<InstrumentId, Rational> same, other;
  for (const auto &row : snapshot.direct) {
    auto &table = row.side == side ? same : other;
    // Rows are published in the plant's deterministic order (side-adjusted quote first),
    // so the first row seen per instrument and side is its best.
    table.emplace(row.target, row.theoretical);
  }
  std::vector<AllocatedPrice> prices;
  for (const auto &[instrument, quote] : other)
    if (!same.contains(instrument))
      same.emplace(instrument, quote);
  for (const auto &[instrument, quote] : same)
    prices.push_back({quote, instrument, AllocationPolicyId{}});
  if (!prices.empty())
    references_[parent] = std::move(prices);
}

// Forget published targets the core already erased.
// Record targets withdrawn by an instrument-scoped receiver invalidation.
void CandidatePublisher::quarantine(ChannelId owner, std::span<const InstrumentId> targets) {
  for (const auto &target : targets)
    quarantined_.insert_or_assign(target, owner);
}

// Lift the quarantine of every target `owner` withdrew, after its recovery installed.
void CandidatePublisher::release_owner(ChannelId owner) {
  std::erase_if(quarantined_, [owner](const auto &entry) { return entry.second == owner; });
}

void CandidatePublisher::forget(std::span<const InstrumentId> targets) {
  for (const auto &target : targets)
    std::erase_if(signatures_, [&](const auto &entry) { return entry.first.target == target; });
}

// The core key of a ticker construction (same fields as `candidate_key` of its view).
ex::CandidateKey key_of(const im::ConstructionKey &construction) {
  return {construction.target, construction.side, construction.kind,
          construction.recipe ? construction.recipe->value() : 0u, construction.composition_depth};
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
    if (!references_.contains(id))
      freeze(id, side, snapshot);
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

// Project every live parent and diff against the last publication.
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
    // A parent over several allowed instruments (a basis target such as LAB:SP500:NANO
    // with ES/MES/NES) is projected as one TARGET_EXPOSURE mandate per plant: every
    // denomination delivers the catalog progress per contract in the parent basis and
    // whole bundles never exceed the remaining progress.
    if (parent.spec.allowed_instruments.size() > 1) {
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
        if (!references_.contains(id))
          freeze(id, parent.spec.direction, snapshot);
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
  ex::MarketUpdate withdraw, install;
  // Rows the plant offered as executable in its previous publication and no longer does
  // (F5): every published construction they name is withdrawn, so no capacity outlives
  // the view that advertised it. The previous snapshot is an owned copy per plant.
  std::set<ex::CandidateKey> retracted;
  for (auto *service : plants) {
    const auto &current = service->plant().current();
    auto previous = previous_.find(service);
    if (previous != previous_.end() &&
        previous->second.publication_revision != current.publication_revision)
      for (const auto &gone : im::withdrawn_actions(previous->second, current))
        if (signatures_.contains(key_of(gone.construction)))
          retracted.insert(key_of(gone.construction));
    if (previous == previous_.end() ||
        previous->second.publication_revision != current.publication_revision)
      previous_.insert_or_assign(service, current);
  }
  for (const auto &[key, signature] : signatures_) {
    auto fresh = next.find(key);
    // A changed row is withdrawn first (separate input, by construction key), then
    // installed again, so the core supersedes jobs that captured the old view and never
    // keeps a stale capacity.
    if (fresh == next.end() || candidate_signature(fresh->second.view) != signature ||
        retracted.contains(key))
      withdraw.withdrawn.push_back(key);
  }
  for (const auto &key : withdraw.withdrawn)
    signatures_.erase(key);
  for (const auto &[key, candidate] : next)
    if (!signatures_.contains(key)) {
      install.candidates.push_back(candidate.view);
      signatures_[key] = candidate_signature(candidate.view);
    }
  published_ = std::move(next);
  // Drop frozen references of parents that are no longer live (bounded table).
  for (auto it = references_.begin(); it != references_.end();) {
    auto parent = state.parents.find(it->first);
    if (parent == state.parents.end() || parent->second->lifecycle == c::ParentLifecycle::terminal)
      it = references_.erase(it);
    else
      ++it;
  }
  std::vector<ex::MarketUpdate> updates;
  if (!withdraw.withdrawn.empty())
    updates.push_back(std::move(withdraw));
  if (!install.candidates.empty())
    updates.push_back(std::move(install));
  return updates;
}

} // namespace atlas::engine
