// Primitive resources, residual capacity, holds and public-proof checks
// (ticker-plant spec §§7.1-7.2, 9). Core thread only; see resource_model.hpp.
//
// Failure scope: every function returns a structured Reason; nothing here throws on a
// recoverable tuple/hold problem, and no arithmetic saturates or wraps.
#include <algorithm>
#include <atlas/implied/resource_model.hpp>
#include <map>

namespace atlas::implied {

// The known-source domain is the explicit book (numeric 1) under the shared contract
// interpretation; disseminated or local rows are never relabelled as leaves.
contracts::PrimitiveResourceKey make_key(InstrumentId instrument, Side resting, Price price,
                                         std::uint64_t lineage) noexcept {
  contracts::PrimitiveResourceKey key;
  key.instrument = instrument;
  key.known_source_domain = static_cast<std::uint32_t>(contracts::BookDomain::explicit_book);
  key.side = resting;
  key.price = price;
  key.lineage_epoch = lineage;
  return key;
}

// Insertion sort into the bounded output, then merge equal keys with checked addition.
// Repeated keys are aggregated before any capacity test so a resource used by several
// branches is charged once with its full multiplicity (§7.3 step 2).
Reason normalize_into(std::span<const ResourceUse> input,
                      BoundedVector<ResourceUse, kMaxSlices> &output) noexcept {
  output = {};
  for (const auto &row : input) {
    if (row.lots_per_bundle <= 0)
      return Reason::insufficient_source;
    bool merged = false;
    for (auto &existing : output.values())
      if (existing.key == row.key) {
        auto sum = checked_add(existing.lots_per_bundle, row.lots_per_bundle);
        if (!sum)
          return Reason::overflow;
        existing.lots_per_bundle = sum.value();
        merged = true;
        break;
      }
    if (merged)
      continue;
    // Never truncate: an oversized consumption vector is refused, not shortened.
    if (!output.try_push(row))
      return Reason::provenance_bound;
    auto values = output.values();
    for (std::size_t i = values.size() - 1; i > 0 && values[i].key < values[i - 1].key; --i)
      std::swap(values[i], values[i - 1]);
  }
  return Reason::none;
}

// Preallocate so installing an overlay does not grow storage on the core thread.
void HoldTable::reserve(std::size_t holds, std::size_t locks) {
  hold_capacity_ = holds;
  lock_capacity_ = locks;
  rows_.reserve(holds);
  staging_.reserve(holds);
  installed_holds_.reserve(holds);
  scratch_holds_.reserve(holds);
  locks_.reserve(locks);
  scratch_locks_.reserve(locks);
  bridges_.reserve(locks);
  scratch_bridges_.reserve(locks);
}

// Two aggregated-row buffers and two canonical hold buffers per admitted hold row; two
// lock and two bridge buffers per admitted lock (installed plus incoming scratch).
std::uint64_t HoldTable::ledger_bytes(std::uint64_t holds, std::uint64_t locks) noexcept {
  using Row = std::pair<contracts::PrimitiveResourceKey, std::int64_t>;
  return holds * 2 * (sizeof(Row) + sizeof(CanonicalHold)) +
         locks * 2 * (sizeof(ComponentLock) + sizeof(LineageBridge));
}

// Actual capacities; equals `ledger_bytes` after `reserve` because install only copies
// within capacity (checked by the regression tests).
std::uint64_t HoldTable::reserved_bytes() const noexcept {
  return (rows_.capacity() + staging_.capacity()) * sizeof(rows_[0]) +
         (installed_holds_.capacity() + scratch_holds_.capacity()) * sizeof(CanonicalHold) +
         (locks_.capacity() + scratch_locks_.capacity()) * sizeof(ComponentLock) +
         (bridges_.capacity() + scratch_bridges_.capacity()) * sizeof(LineageBridge);
}

// Shape validation plus canonical copy into the reserved scratch buffers. Sorting makes
// the comparison of two publications independent of row order, which carries no meaning.
Reason HoldTable::canonicalize(const HoldOverlay &overlay) {
  if (overlay.holds.size() > hold_capacity_ || overlay.locks.size() > lock_capacity_ ||
      overlay.bridges.size() > lock_capacity_)
    return Reason::byte_limit;
  scratch_holds_.clear();
  for (const auto &hold : overlay.holds) {
    // An opaque component hold must be a component lock, never a fabricated key.
    if (hold.opaque_component)
      return Reason::opaque_mode_conflict;
    if (!hold.resource.instrument.valid() || hold.resource.lineage_epoch == 0 ||
        hold.resource.known_source_domain !=
            static_cast<std::uint32_t>(contracts::BookDomain::explicit_book) ||
        contracts::native_steps(hold.quantity) <= 0 || !hold.conflict.valid())
      return Reason::fault;
    scratch_holds_.push_back(CanonicalHold{hold.resource, hold.quantity.index(),
                                           contracts::native_steps(hold.quantity), hold.conflict,
                                           hold.opaque_component});
  }
  for (const auto &lock : overlay.locks)
    if (!lock.conflict.valid() || lock.topology_revision == 0)
      return Reason::fault;
  scratch_locks_.assign(overlay.locks.begin(), overlay.locks.end());
  scratch_bridges_.assign(overlay.bridges.begin(), overlay.bridges.end());
  std::sort(scratch_holds_.begin(), scratch_holds_.end());
  std::sort(scratch_locks_.begin(), scratch_locks_.end());
  std::sort(scratch_bridges_.begin(), scratch_bridges_.end());
  return Reason::none;
}

// Validate an overlay completely before touching current state, so a refused overlay
// leaves the previous revision in force (holds are never partially applied).
Reason HoldTable::install(const HoldOverlay &overlay, RunId run, CatalogEpoch catalog) {
  if (!(overlay.run == run) || !(overlay.catalog == catalog))
    return Reason::wrong_run;
  if (overlay.revision == 0 || overlay.revision < revision_)
    return Reason::stale_revision;
  // Ordering: canonicalize only touches scratch buffers, so every refusal below leaves
  // rows_/locks_/bridges_/installed_holds_ and revision_ exactly as they were.
  if (const auto r = canonicalize(overlay); r != Reason::none)
    return overlay.revision == revision_ ? Reason::hold_revision_conflict : r;
  if (overlay.revision == revision_)
    // A retry of the installed revision is idempotent only if its complete payload is
    // identical; same counts with different keys, quantities, conflicts, locks or bridges
    // is a contradictory publication and is refused explicitly.
    return scratch_holds_ == installed_holds_ && scratch_locks_ == locks_ &&
                   scratch_bridges_ == bridges_
               ? Reason::none
               : Reason::hold_revision_conflict;
  // Aggregate H[r] in sorted key order with checked sums into the reserved staging
  // table; only a fully aggregated overlay is swapped in, so overflow leaves the
  // previous revision in force and neither buffer loses its reservation. The canonical
  // holds are already sorted by resource, so equal keys are adjacent.
  staging_.clear();
  for (const auto &hold : scratch_holds_) {
    if (!staging_.empty() && staging_.back().first == hold.resource) {
      auto sum = checked_add(staging_.back().second, hold.steps);
      if (!sum)
        return Reason::overflow;
      staging_.back().second = sum.value();
    } else
      staging_.push_back({hold.resource, hold.steps});
  }
  // Commit: swaps keep both members of each pair at their reserved capacity.
  rows_.swap(staging_);
  installed_holds_.swap(scratch_holds_);
  locks_.swap(scratch_locks_);
  bridges_.swap(scratch_bridges_);
  revision_ = overlay.revision;
  return Reason::none;
}

// Binary search of the aggregated sorted table.
std::int64_t HoldTable::held(const contracts::PrimitiveResourceKey &key) const noexcept {
  const auto found = std::lower_bound(rows_.begin(), rows_.end(), key,
                                      [](const auto &row, const auto &k) { return row.first < k; });
  return found != rows_.end() && found->first == key ? found->second : 0;
}

// Any unresolved lock (including PRIVATE_RESOLVED_PUBLIC_PENDING) blocks a new wave.
bool HoldTable::locked(const contracts::ConflictId &conflict) const noexcept {
  return std::any_of(locks_.begin(), locks_.end(), [&](const auto &lock) {
    return lock.conflict == conflict && lock.phase != contracts::WaveReconciliation::reconciled;
  });
}

// An outstanding lineage bridge keeps the owner's component blocked across recovery.
bool HoldTable::bridged(ChannelId owner) const noexcept {
  return std::any_of(bridges_.begin(), bridges_.end(),
                     [&](const auto &bridge) { return bridge.owner == owner; });
}

// b = max(0, B-H). B < H keeps the deficit reason; it never authorizes reducing H.
Residual residual(std::int64_t raw, std::int64_t held) noexcept {
  if (held > raw)
    return Residual{0, true};
  return Residual{raw - held, false};
}

// Native child cap and positive minimum in whole bundles (§7.2). A capacity below the
// positive minimum yields no executable action; zero is always the no-action option.
BundleDomain bundle_domain(std::int64_t individual, std::int64_t target_quantum,
                           std::int64_t minimum_order, std::int64_t maximum_order) noexcept {
  BundleDomain out;
  if (target_quantum <= 0 || individual < 0 || maximum_order <= 0)
    return out;
  const auto child = floor_div(maximum_order, target_quantum);
  const auto minimum = ceil_div(minimum_order < 1 ? 1 : minimum_order, target_quantum);
  if (!child || !minimum)
    return out;
  out.maximum = std::min(individual, child.value());
  out.minimum = minimum.value();
  out.executable = out.maximum >= out.minimum && out.maximum > 0;
  return out;
}

// Exact joint feasibility of one selected portfolio (§7.2, §9.1).
Reason check_portfolio(std::span<const PortfolioEntry> entries, const HoldTable &holds,
                       RawLookup raw, const void *context) {
  std::map<contracts::PrimitiveResourceKey, std::int64_t> demand;
  std::map<contracts::ConflictId, std::pair<int, int>> modes; // known, opaque counts
  for (const auto &entry : entries) {
    if (!entry.record || entry.bundles < 0)
      return Reason::fault;
    if (entry.bundles == 0)
      continue;
    const auto &record = *entry.record;
    if (entry.bundles < record.minimum_bundles || entry.bundles > record.maximum_bundles)
      return Reason::illegal_quantum;
    auto &mode = modes[record.conflict];
    if (record.kind == contracts::OpportunityKind::disseminated_implied)
      ++mode.second;
    else
      ++mode.first;
    for (const auto &use : record.consumption.values()) {
      auto product = checked_mul(use.lots_per_bundle, entry.bundles);
      if (!product)
        return Reason::overflow;
      auto sum = checked_add(demand[use.key], product.value());
      if (!sum)
        return Reason::overflow;
      demand[use.key] = sum.value();
    }
  }
  for (const auto &[conflict, counts] : modes) {
    if (holds.locked(conflict))
      return Reason::component_busy;
    // One opaque candidate alone, or known-origin actions only; never their sum.
    if (counts.second > 1 || (counts.second == 1 && counts.first > 0))
      return Reason::opaque_mode_conflict;
  }
  for (const auto &[key, amount] : demand) {
    const auto b = raw(context, key);
    if (!b)
      return Reason::source_version_changed;
    auto total = checked_add(amount, holds.held(key));
    if (!total)
      return Reason::overflow;
    if (total.value() > *b)
      return Reason::insufficient_source;
  }
  return Reason::none;
}

// Release requires private certainty, final accounting, and every watermark covered by a
// committed cut of the identical channel/epoch, or a qualifying causal-after snapshot.
// Ordinary commits are never treated as snapshot installations and epochs are never
// compared numerically across a reset (§9.3).
Reason check_release_proof(const WaveProof &proof, std::span<const CommittedCut> committed) {
  if (!proof.all_children_certain || !proof.accounting_final || proof.correction_pending)
    return Reason::public_reconciliation_required;
  if (!proof.any_economic_fill && proof.zero_effect_proven)
    return Reason::none;
  if (!proof.fence || proof.fence->watermarks.empty())
    return Reason::public_reconciliation_required;
  for (const auto &required : proof.fence->watermarks) {
    const auto owner = std::find_if(committed.begin(), committed.end(),
                                    [&](const auto &cut) { return cut.owner == required.channel; });
    if (owner == committed.end() || !owner->coherent)
      return Reason::public_reconciliation_required;
    bool satisfied = false;
    if (owner->epoch == required.epoch && owner->committed.channel == required.channel &&
        owner->committed.epoch == required.epoch)
      satisfied = contracts::covers(owner->committed, required);
    if (!satisfied) {
      // The snapshot alternative needs actual installation coverage of this owner plus
      // a documented causal-after association; wall-clock receipt order is not proof.
      for (const auto &snapshot : proof.snapshots)
        if (snapshot.owner == required.channel && snapshot.causal_after_wave &&
            owner->snapshot_installed && owner->snapshot && *owner->snapshot == snapshot.snapshot &&
            owner->snapshot_installed->epoch == snapshot.installed.epoch &&
            owner->snapshot_installed->channel == snapshot.installed.channel &&
            *owner->snapshot_installed == snapshot.installed && snapshot.lineage == owner->lineage)
          satisfied = true;
    }
    if (!satisfied)
      return owner->epoch == required.epoch ? Reason::public_reconciliation_required
                                            : Reason::fence_epoch_mismatch;
  }
  return Reason::none;
}

} // namespace atlas::implied
