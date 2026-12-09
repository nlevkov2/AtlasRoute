// Ticker plant composition and candidate publication. See candidates.hpp.
// Ownership: engine host workstream; core thread only.
#include <algorithm>
#include <atlas/engine/candidates.hpp>
#include <set>
#include <sstream>

namespace atlas::engine {
namespace c = atlas::contracts;
namespace im = atlas::implied;
namespace ex = atlas::execution;

// Compile the basic support selection over the owner's admitted allowlist.
Result<std::unique_ptr<TickerService>, std::string>
TickerService::create(std::shared_ptr<const Catalog> catalog, const TickerRunIdentity &identity,
                      const TickerConfig &config, std::span<const InstrumentId> owner_allowlist) {
  using Failure = Result<std::unique_ptr<TickerService>, std::string>;
  im::EffectiveSettings settings;
  settings.run = identity.run;
  settings.boot = identity.boot;
  settings.config = identity.config;
  settings.config_hash = identity.config_hash;
  settings.settings_revision = config.settings_revision;
  settings.producer = identity.producer;
  settings.conflict_prefix = config.conflict_prefix;
  // The owner binding names the receiver owner channel whose store the plant reads, and
  // its allowlist: either the configured subset or the owner's whole admitted allowlist.
  im::OwnerBinding owner;
  owner.channel = ChannelId(config.owner_channel);
  if (config.instruments.empty())
    owner.allowlist.assign(owner_allowlist.begin(), owner_allowlist.end());
  else
    for (const auto &hex : config.instruments) {
      auto id = InstrumentId::parse(hex);
      if (!id)
        return Failure::failure("TICKER_CONFIG: invalid instrument id " + hex);
      if (std::find(owner_allowlist.begin(), owner_allowlist.end(), id.value()) ==
          owner_allowlist.end())
        return Failure::failure("TICKER_CONFIG: instrument " + hex +
                                " is not in the receiver owner's admitted allowlist");
      owner.allowlist.push_back(id.value());
    }
  std::sort(owner.allowlist.begin(), owner.allowlist.end());
  settings.owners.push_back(owner);
  // Interim shim: give the plant a catalog view whose owning channel is the receiver's.
  auto mapped = owner_mapped_catalog(*catalog, owner.channel, owner.allowlist);
  if (!mapped)
    return Failure::failure("TICKER_OWNER_MAP: " + mapped.error());
  catalog = mapped.value();
  auto compiled =
      im::compile(catalog, identity.catalog, settings, im::basic_cl_selection(), im::PlantBounds{});
  if (!compiled)
    return Failure::failure("TICKER_COMPILE: " + compiled.error().code + " " +
                            compiled.error().path + " " + compiled.error().detail);
  auto plant = im::TickerPlant::create(compiled.value());
  if (!plant)
    return Failure::failure("TICKER_CREATE: " + plant.error().code + " " + plant.error().detail);
  std::unique_ptr<TickerService> service(new TickerService());
  service->owner_ = owner.channel;
  service->plant_ = std::move(plant.value());
  return service;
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
    signatures_.erase(target);
}

// True when `a` is a better limit than `b` for `side` (buy: lower, sell: higher).
static bool better_limit(const c::CandidateView &a, const c::CandidateView &b, Side side) {
  return side == Side::buy ? a.limit.coefficient < b.limit.coefficient
                           : a.limit.coefficient > b.limit.coefficient;
}

// Project every live parent and diff against the last publication.
std::vector<ex::MarketUpdate> CandidatePublisher::update(std::vector<TickerService *> plants,
                                                         const ex::CoreState &state) {
  std::map<InstrumentId, PublishedCandidate> next;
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
    auto lots = floor_div(open.value().numerator(), open.value().denominator());
    if (!lots || lots.value() <= 0)
      continue;
    for (const auto &target : parent.spec.allowed_instruments) {
      // The core keys candidates by target: an older parent already owns this target.
      // A quarantined target (receiver gap without recovery) is never offered.
      if (next.contains(target) || quarantined_.contains(target))
        continue;
      for (auto *service : plants) {
        auto &plant = service->plant();
        const auto slot = plant.universe().slot(target);
        if (!slot || !plant.universe().instruments[*slot].direct_supported)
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
        // Exactly one DIRECT executable row per (target, side): the best limit.
        const c::CandidateView *best = nullptr;
        for (const auto &action : projected.value().actions)
          if (action.kind == c::OpportunityKind::direct &&
              action.actionability != c::Actionability::analytical_only &&
              action.target == target && action.side == parent.spec.direction &&
              (!best || better_limit(action, *best, parent.spec.direction)))
            best = &action;
        if (best)
          next[target] = {id, *best, snapshot.publication_revision, projected.value().digest};
        break;
      }
    }
  }
  ex::MarketUpdate withdraw, install;
  for (const auto &[target, signature] : signatures_) {
    auto fresh = next.find(target);
    // A changed row is withdrawn first (separate input), then installed again, so the
    // core supersedes jobs that captured the old view and never keeps a stale capacity.
    if (fresh == next.end() || candidate_signature(fresh->second.view) != signature)
      withdraw.invalidated.push_back(target);
  }
  for (const auto &target : withdraw.invalidated)
    signatures_.erase(target);
  for (const auto &[target, candidate] : next)
    if (!signatures_.contains(target)) {
      install.candidates.push_back(candidate.view);
      signatures_[target] = candidate_signature(candidate.view);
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
  if (!withdraw.invalidated.empty())
    updates.push_back(std::move(withdraw));
  if (!install.candidates.empty())
    updates.push_back(std::move(install));
  return updates;
}

// Copy the catalog with the allowlisted instruments' layout channel group mapped to
// `owner`: every instrument sharing a layout channel with an allowlisted one moves with
// it, so recipe targets and sources stay on one owning channel as the compiler requires.
Result<std::shared_ptr<const Catalog>, std::string>
owner_mapped_catalog(const Catalog &catalog, ChannelId owner,
                     std::span<const InstrumentId> allowlist) {
  using R = Result<std::shared_ptr<const Catalog>, std::string>;
  auto data = catalog.definitions();
  std::set<std::uint32_t> layouts;
  for (const auto &instrument : data.instruments)
    if (std::find(allowlist.begin(), allowlist.end(), instrument.id) != allowlist.end())
      layouts.insert(instrument.layout_channel.value());
  // One owner maps exactly one layout channel; anything else is not a simple relabel.
  if (layouts.size() != 1)
    return R::failure("allowlist spans " + std::to_string(layouts.size()) + " layout channels");
  for (auto &instrument : data.instruments)
    if (instrument.layout_channel.value() == *layouts.begin())
      instrument.layout_channel = owner;
  auto mapped = Catalog::create(std::move(data));
  if (!mapped)
    return R::failure(mapped.error().code + " " + mapped.error().path + " " +
                      mapped.error().detail);
  return mapped.value();
}

} // namespace atlas::engine
