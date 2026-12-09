// Core-only receiver adapter implementation (ticker-plant spec §§2.2, 4.2, 9.3).
//
// Ownership: core thread. Storage is sized at construction from the compiled universe;
// ingest copies bounded rows and replaces at most one retained generation per owner.
// See receiver_adapter.hpp for the full contract.
#include <algorithm>
#include <atlas/implied/receiver_adapter.hpp>

namespace atlas::implied {
namespace {

// Map the receiver's side array index back to (domain, resting side).
constexpr std::pair<contracts::BookDomain, Side> kSideOrder[4] = {
    {contracts::BookDomain::explicit_book, Side::buy},
    {contracts::BookDomain::explicit_book, Side::sell},
    {contracts::BookDomain::disseminated_implied, Side::buy},
    {contracts::BookDomain::disseminated_implied, Side::sell}};

// Compare the decision-relevant content of two copies (everything except the plant's own
// revision counter, the fingerprint provenance and the trade anchor).
bool same_content(const InstrumentCopy &a, const InstrumentCopy &b) {
  if (a.present != b.present || a.definition_version != b.definition_version ||
      a.trading_state != b.trading_state || a.order_permission != b.order_permission ||
      a.implication_permission != b.implication_permission || a.validity != b.validity ||
      a.synchronization != b.synchronization || a.explicit_version != b.explicit_version ||
      a.implied_version != b.implied_version || a.explicit_crossed != b.explicit_crossed ||
      a.implied_crossed != b.implied_crossed || a.definition_conflict != b.definition_conflict)
    return false;
  for (std::size_t i = 0; i < 4; ++i) {
    const auto &x = a.sides[i];
    const auto &y = b.sides[i];
    if (x.levels.size() != y.levels.size() || !(x.knowledge == y.knowledge))
      return false;
    for (std::size_t l = 0; l < x.levels.size(); ++l)
      if (!(x.levels[l] == y.levels[l]))
        return false;
  }
  return true;
}

} // namespace

// Size every per-instrument and per-owner table once.
ReceiverAdapter::ReceiverAdapter(std::shared_ptr<const CompiledUniverse> universe)
    : universe_(std::move(universe)) {
  copies_.resize(universe_->instruments.size());
  stamps_.resize(universe_->owners.size());
  current_.resize(universe_->owners.size());
  snapshot_cut_.resize(universe_->owners.size());
  snapshot_id_.resize(universe_->owners.size());
  forced_withdrawal_.assign(universe_->owners.size(), 0);
  receiver_available_.assign(universe_->owners.size(), 0);
  for (std::size_t i = 0; i < stamps_.size(); ++i) {
    stamps_[i].owner = universe_->owners[i].channel;
    stamps_[i].availability_serial = 1;
    stamps_[i].reason = Reason::owner_unavailable;
  }
}

// Per-instrument copy plus, per owner: stamp, retained generation pointer, snapshot cut,
// snapshot id and two byte flags. Retained receiver generations themselves are receiver
// memory, covered by the receiver's own reservation, not by this figure.
std::uint64_t ReceiverAdapter::ledger_bytes(const CompiledUniverse &universe) noexcept {
  const std::uint64_t owners = universe.owners.size();
  return universe.instruments.size() * sizeof(InstrumentCopy) +
         owners *
             (sizeof(OwnerStamp) + sizeof(std::shared_ptr<const market_data::MarketGeneration>) +
              sizeof(std::optional<contracts::ChannelCut>) +
              sizeof(std::optional<contracts::SnapshotId>) + 2 * sizeof(std::uint8_t));
}

// Actual table capacities (equal to `ledger_bytes`: the tables are sized once and never
// resized after construction).
std::uint64_t ReceiverAdapter::reserved_bytes() const noexcept {
  return copies_.capacity() * sizeof(InstrumentCopy) + stamps_.capacity() * sizeof(OwnerStamp) +
         current_.capacity() * sizeof(current_[0]) +
         snapshot_cut_.capacity() * sizeof(snapshot_cut_[0]) +
         snapshot_id_.capacity() * sizeof(snapshot_id_[0]) + forced_withdrawal_.capacity() +
         receiver_available_.capacity();
}

// Serials are plain counters: advancing never allocates, and an exhausted serial stops
// the owner rather than wrapping into an old token.
Reason ReceiverAdapter::bump_serial(std::uint32_t owner) {
  auto &stamp = stamps_[owner];
  if (stamp.availability_serial == UINT64_MAX) {
    stamp.currently_available = false;
    stamp.reason = Reason::overflow;
    return Reason::overflow;
  }
  ++stamp.availability_serial;
  return Reason::none;
}

// Snapshot-pool exhaustion latches the owner unavailable without a publication.
Reason ReceiverAdapter::set_publication_fence(std::uint32_t owner, bool fenced) {
  auto &stamp = stamps_[owner];
  if (stamp.publication_fenced == fenced)
    return Reason::none;
  stamp.publication_fenced = fenced;
  if (fenced) {
    stamp.currently_available = false;
    stamp.reason = Reason::snapshot_pool_exhausted;
  } else {
    // Lifting the plant fence never grants more than the receiver gate last observed,
    // and a pending core withdrawal still holds until the next coherent ingest.
    stamp.currently_available = receiver_available_[owner] && !forced_withdrawal_[owner];
    stamp.reason = stamp.currently_available   ? Reason::none
                   : forced_withdrawal_[owner] ? stamp.reason
                                               : Reason::owner_unavailable;
  }
  return bump_serial(owner);
}

// Plant-level scoped withdrawal (core invalidation). It holds until the next coherent
// ingest of the owner re-reads the store's own gate.
Reason ReceiverAdapter::withdraw(std::uint32_t owner, Reason reason) {
  auto &stamp = stamps_[owner];
  forced_withdrawal_[owner] = true;
  stamp.currently_available = false;
  stamp.reason = reason;
  return bump_serial(owner);
}

// Fold one core application's receiver effects into the owner stamp and row copies.
Result<AdapterDelta, Reason> ReceiverAdapter::ingest(
    CoreSeq applied_at, ChannelId owner, const market_data::ReducerOutput &output,
    const market_data::BookStore &store, std::span<const market_data::RecoveryResult> results) {
  using Failure = Result<AdapterDelta, Reason>;
  const auto found = std::find_if(universe_->owners.begin(), universe_->owners.end(),
                                  [&](const auto &row) { return row.channel == owner; });
  if (found == universe_->owners.end())
    return Failure::failure(Reason::owner_mismatch);
  const auto index = static_cast<std::uint32_t>(found - universe_->owners.begin());
  auto &stamp = stamps_[index];
  AdapterDelta delta;
  delta.owner_index = index;

  // Core application order is strictly increasing; a nonmonotone token fences the owner.
  if (applied_at.value() == 0 ||
      (stamp.applied_at.value() != 0 && !(stamp.applied_at < applied_at))) {
    (void)withdraw(index, Reason::fault);
    return Failure::failure(Reason::fault);
  }
  const auto generation = store.current();
  if (generation && !(generation->channel == owner)) {
    (void)withdraw(index, Reason::fault);
    return Failure::failure(Reason::owner_mismatch);
  }
  // Lineage only increases (recovery advances it); a regression is an integrity fault.
  if (generation && generation->lineage_epoch < stamp.lineage) {
    (void)withdraw(index, Reason::fault);
    return Failure::failure(Reason::fault);
  }
  const bool lineage_changed =
      generation && stamp.lineage != 0 && generation->lineage_epoch != stamp.lineage;
  const bool epoch_changed =
      generation && stamp.epoch.value() != 0 && !(generation->epoch == stamp.epoch);

  // Scope of this application's explicit withdrawals: empty instrument lists mean the
  // whole owner. Withdrawal-then-restoration inside one application still advances the
  // gate serial, so a stale token from before the application cannot be revalidated.
  // Scope membership is tested by scanning the receiver's own lists, so marking the
  // withdrawal allocates nothing.
  bool whole_owner = false;
  for (const auto &change : output.invalidations)
    whole_owner = whole_owner || change.instruments.empty();
  for (const auto &fault : output.faults)
    whole_owner = whole_owner || fault.instruments.empty();
  const auto scoped_contains = [&](InstrumentId id) {
    for (const auto &change : output.invalidations)
      if (std::find(change.instruments.begin(), change.instruments.end(), id) !=
          change.instruments.end())
        return true;
    for (const auto &fault : output.faults)
      if (std::find(fault.instruments.begin(), fault.instruments.end(), id) !=
          fault.instruments.end())
        return true;
    return false;
  };
  const bool scoped_effects = !output.invalidations.empty() || !output.faults.empty() ||
                              !output.availability_generations.empty();

  // Verified definitions: version mismatch or changed fingerprint under the same version
  // is a static change, quarantined until a run/catalog barrier recompiles (§5.4).
  for (const auto &definition : output.definitions) {
    const auto slot = universe_->slot(definition.instrument);
    if (!slot || universe_->instruments[*slot].owner_index != index)
      continue;
    auto &copy = copies_[*slot];
    if (definition.definition_version != universe_->instruments[*slot].definition_version ||
        (copy.fingerprint && !(*copy.fingerprint == definition.native_fingerprint))) {
      copy.definition_conflict = true;
      delta.definition_fault = true;
    } else
      copy.fingerprint = definition.native_fingerprint;
  }

  // Copy every selected instrument of this owner from the final generation.
  for (const auto &compiled : universe_->instruments) {
    if (compiled.owner_index != index)
      continue;
    InstrumentCopy next = copies_[compiled.slot];
    next.present = false;
    if (generation) {
      const auto row = std::lower_bound(
          generation->instruments.begin(), generation->instruments.end(), compiled.id,
          [](const auto &state, InstrumentId key) { return state.instrument < key; });
      if (row != generation->instruments.end() && row->instrument == compiled.id) {
        next.present = true;
        next.definition_version = row->definition_version;
        next.trading_state = row->trading_state;
        next.order_permission = row->order_permission;
        next.implication_permission = row->implication_permission;
        next.validity = row->validity;
        next.synchronization = row->synchronization;
        next.explicit_version = row->explicit_version;
        next.implied_version = row->implied_version;
        next.explicit_crossed = row->explicit_crossed;
        next.implied_crossed = row->implied_crossed;
        for (std::size_t i = 0; i < 4; ++i) {
          const auto &side = row->sides[i];
          auto &copy = next.sides[i];
          copy.levels = side.levels;
          // Knowledge comes from this exact side, never from the opposite side's view.
          copy.knowledge.domain = kSideOrder[i].first;
          copy.knowledge.resting_side = kSideOrder[i].second;
          copy.knowledge.retained_ceiling = side.depth_limit;
          copy.knowledge.occupied = static_cast<std::uint16_t>(side.levels.size());
          copy.knowledge.searched = static_cast<std::uint16_t>(
              std::min<std::size_t>(side.levels.size(), universe_->selection.searched_levels));
          copy.knowledge.tail_known_empty = side.tail_known_empty;
          copy.knowledge.published = side.depth_limit != 0;
        }
      }
    }
    const bool in_scope = whole_owner || scoped_contains(compiled.id);
    if (lineage_changed)
      // A recovery interval is lost benchmark coverage: trade anchors fall back.
      next.last_trade.reset();
    if (!same_content(next, copies_[compiled.slot]) || in_scope || lineage_changed ||
        epoch_changed) {
      if (next.content_revision == UINT64_MAX) {
        (void)withdraw(index, Reason::overflow);
        return Failure::failure(Reason::overflow);
      }
      ++next.content_revision;
      (void)delta.changed.try_push(compiled.slot);
    }
    copies_[compiled.slot] = next;
  }

  // Canonical public trades update anchors only; recovered replays are exported once as
  // recovered observations and do not become a "latest trade" across the lost interval.
  for (const auto &trade : output.trades) {
    const auto slot = universe_->slot(trade.instrument);
    if (!slot || universe_->instruments[*slot].owner_index != index || trade.recovered)
      continue;
    auto price =
        from_scaled(trade.price.coefficient, universe_->instruments[*slot].spec->pricing.scale);
    if (!price)
      continue;
    copies_[*slot].last_trade = price.value();
    (void)delta.anchors.try_push(*slot);
  }

  // Installation evidence is retained separately from ordinary commit cuts.
  for (const auto &result : results)
    if (result.channel == owner && result.result == market_data::RecoveryResultKind::ok &&
        result.snapshot_cut && result.snapshot) {
      snapshot_cut_[index] = result.snapshot_cut;
      snapshot_id_[index] = result.snapshot;
    }

  // Fold into the owner stamp: one serial increment for the whole application.
  const bool available = store.available();
  receiver_available_[index] = available;
  const bool fenced = store.fenced();
  const auto validity = generation ? generation->validity : contracts::Validity::invalid;
  const auto synchronization =
      generation ? generation->synchronization : contracts::SynchronizationState::unsynchronized;
  const bool was_forced = forced_withdrawal_[index];
  forced_withdrawal_[index] = false;
  const bool gate_changed = available != stamp.currently_available ||
                            fenced != stamp.receiver_fenced || lineage_changed || epoch_changed ||
                            validity != stamp.validity ||
                            synchronization != stamp.synchronization || scoped_effects ||
                            delta.definition_fault || was_forced;
  if (generation) {
    stamp.epoch = generation->epoch;
    stamp.cut = generation->cut;
    stamp.lineage = generation->lineage_epoch;
    stamp.generation_core_sequence = generation->core_sequence.value();
  }
  stamp.validity = validity;
  stamp.synchronization = synchronization;
  stamp.receiver_fenced = fenced;
  stamp.applied_at = applied_at;
  if (gate_changed) {
    delta.owner_gate_changed = true;
    if (bump_serial(index) != Reason::none) {
      current_[index] = generation;
      return Failure::failure(Reason::overflow);
    }
  }
  stamp.currently_available = available && !stamp.publication_fenced;
  stamp.reason = stamp.currently_available  ? Reason::none
                 : stamp.publication_fenced ? Reason::snapshot_pool_exhausted
                                            : Reason::owner_unavailable;
  delta.lineage_changed = lineage_changed;
  // Retain only the current generation; the superseded one is released here.
  current_[index] = generation;
  return delta;
}

// Committed cuts come from generations (complete-event commits); snapshot coverage only
// from successful recovery results. Coherence requires a current available owner.
CommittedCut ReceiverAdapter::committed(std::uint32_t owner) const {
  CommittedCut cut;
  const auto &stamp = stamps_[owner];
  cut.owner = stamp.owner;
  cut.epoch = stamp.epoch;
  cut.committed = stamp.cut;
  cut.lineage = stamp.lineage;
  cut.coherent = stamp.currently_available && current_[owner] != nullptr;
  cut.snapshot_installed = snapshot_cut_[owner];
  cut.snapshot = snapshot_id_[owner];
  return cut;
}

} // namespace atlas::implied
