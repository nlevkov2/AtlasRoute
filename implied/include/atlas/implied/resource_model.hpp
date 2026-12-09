// Primitive resources, residual capacity, hold overlays and public-proof checks
// (ticker-plant spec §§7.1-7.2, 9).
//
// Purpose and responsibilities
//   * Build `PrimitiveResourceKey`s with the resting-side interpretation (§4.4).
//   * Normalize per-bundle consumption in fixed scratch with exactly the sort/add/domain
//     semantics of `contracts::normalize_resources` but without heap allocation, so the
//     live tuple loop never calls the allocating helper.
//   * Hold a risk-published `HoldOverlay` as an aggregated, sorted, preallocated table and
//     compute residual capacity b = max(0, B-H) with a retained depletion-deficit flag.
//   * Check a selected known-origin portfolio: sum_d c[d,r]*x[d] + H[r] <= B[r] for every
//     primitive r, with opaque-mode exclusivity and component locks.
//   * Decide whether a wave's accumulated public proof qualifies for hold release.
//
// Ownership
//   Mutated only by the core-owned plant. Risk owns hold *mutation*: the plant consumes
//   overlays in revision order and can never release or reduce a hold. `check_release_proof`
//   is a pure function risk/core call; it never changes state.
//
// Invariants
//   Resource consumption is positive and additive; opposing exposure never cancels it.
//   Rank, view version, observed quantity and physical path are not resource identity.
//   A new lineage never cancels old holds; a later observed sequence alone proves nothing.
#pragma once
#include <atlas/implied/types.hpp>
#include <span>
#include <vector>

namespace atlas::implied {

// Build the reused shared key for one explicit-book level. `resting` is the side whose
// level is consumed (a BUY transaction consumes the SELL side).
contracts::PrimitiveResourceKey make_key(InstrumentId instrument, Side resting, Price price,
                                         std::uint64_t lineage) noexcept;

// Normalize consumption into a bounded output without allocation: sort by key, sum
// repeated keys with checked addition, and refuse non-positive amounts. Mirrors the
// semantics of `contracts::normalize_resources` exactly.
Reason normalize_into(std::span<const ResourceUse> input,
                      BoundedVector<ResourceUse, kMaxSlices> &output) noexcept;

// One overlay hold row in canonical, totally ordered form. Used only to decide whether
// an overlay repeating the installed revision is the identical publication: the quantity
// variant alternative and its native steps are both part of the payload.
struct CanonicalHold {
  contracts::PrimitiveResourceKey resource;
  std::size_t quantity_kind = 0;
  std::int64_t steps = 0;
  contracts::ConflictId conflict;
  bool opaque_component = false;
  auto operator<=>(const CanonicalHold &) const = default;
};

// Aggregated hold table built from one overlay revision.
class HoldTable {
public:
  // Reserve storage for the admitted maximum number of hold rows and locks. Every buffer
  // used by `install` (aggregation staging, canonical copies for duplicate comparison) is
  // reserved here, so installing never grows storage on the core thread.
  void reserve(std::size_t holds, std::size_t locks);
  // Bytes `reserve(holds, locks)` reserves, from element sizes; admission uses this so
  // the ledger and the actual reservation are the same function of the same counts.
  static std::uint64_t ledger_bytes(std::uint64_t holds, std::uint64_t locks) noexcept;
  // Bytes actually reserved now (container capacities times element sizes).
  std::uint64_t reserved_bytes() const noexcept;
  // Validate and install an overlay. Refuses wrong run/catalog (WRONG_RUN) and older
  // revisions (STALE_REVISION). An equal revision is accepted as an idempotent no-op only
  // when its complete payload (hold rows, locks, bridges, compared as canonical sets)
  // equals the installed one; any difference is HOLD_REVISION_CONFLICT. Every refusal
  // leaves the installed overlay untouched. Returns the refusal reason or Reason::none.
  Reason install(const HoldOverlay &overlay, RunId run, CatalogEpoch catalog);
  // Current total known-source hold on a key (zero when none).
  std::int64_t held(const contracts::PrimitiveResourceKey &key) const noexcept;
  // Whether a component currently has an unresolved wave lock.
  bool locked(const contracts::ConflictId &conflict) const noexcept;
  // Whether an old-lineage bridge is outstanding for an owner.
  bool bridged(ChannelId owner) const noexcept;
  // Current overlay revision (zero before any overlay).
  std::uint64_t revision() const noexcept { return revision_; }
  // Read-only aggregated rows, sorted by key.
  std::span<const std::pair<contracts::PrimitiveResourceKey, std::int64_t>> rows() const noexcept {
    return rows_;
  }
  // Installed component locks in canonical (sorted) order.
  std::span<const ComponentLock> locks() const noexcept { return locks_; }

private:
  // Validate an overlay's shape and copy it into the canonical scratch buffers.
  Reason canonicalize(const HoldOverlay &overlay);

  std::vector<std::pair<contracts::PrimitiveResourceKey, std::int64_t>> rows_, staging_;
  // Installed payload and the scratch copy of an incoming one, both canonically sorted.
  std::vector<CanonicalHold> installed_holds_, scratch_holds_;
  std::vector<ComponentLock> locks_, scratch_locks_;
  std::vector<LineageBridge> bridges_, scratch_bridges_;
  std::uint64_t revision_ = 0;
  std::size_t hold_capacity_ = 0, lock_capacity_ = 0;
};

// Residual capacity of one primitive: b = max(0, B-H) plus whether B < H was observed.
struct Residual {
  std::int64_t available = 0;
  bool deficit = false;
};
Residual residual(std::int64_t raw, std::int64_t held) noexcept;

// Bundle domain for one action (§7.2). `individual` is min_r floor(b[r]/c[r]).
struct BundleDomain {
  std::int64_t maximum = 0;
  std::int64_t minimum = 0;
  bool executable = false;
};
BundleDomain bundle_domain(std::int64_t individual, std::int64_t target_quantum,
                           std::int64_t minimum_order, std::int64_t maximum_order) noexcept;

// One selected action of a portfolio for the shared-resource inequality.
struct PortfolioEntry {
  const OpportunityRecord *record = nullptr;
  std::int64_t bundles = 0;
};
// Raw current book quantity of a primitive (B), or nullopt if the key's level is gone.
using RawLookup = std::optional<std::int64_t> (*)(const void *context,
                                                  const contracts::PrimitiveResourceKey &key);
// Check every shared-resource inequality and the opaque-mode/lock rules once for the
// whole selected portfolio. Uses raw B and current total H (never the residual that was
// already published, so holds are not subtracted twice). Returns Reason::none if feasible.
Reason check_portfolio(std::span<const PortfolioEntry> entries, const HoldTable &holds,
                       RawLookup raw, const void *context);

// Committed public state of one owner at the current core cut, as the adapter observes it.
struct CommittedCut {
  ChannelId owner;
  ChannelEpoch epoch;
  contracts::ChannelCut committed;
  std::uint64_t lineage = 0;
  bool coherent = false;
  // Recovery-installation coverage, distinct from ordinary commit cuts.
  std::optional<contracts::ChannelCut> snapshot_installed;
  std::optional<contracts::SnapshotId> snapshot;
};
// Recovery-snapshot alternative proof (§9.3): installation coverage plus a documented
// causal-after association to the wave's final mutations.
struct SnapshotProof {
  contracts::SnapshotId snapshot;
  ChannelId owner;
  ChannelEpoch epoch;
  contracts::ChannelCut installed;
  std::uint64_t lineage = 0;
  bool causal_after_wave = false;
};
// Accumulated private/public evidence for one wave, supplied by risk/gateway.
struct WaveProof {
  WaveId wave;
  bool all_children_certain = false;
  bool accounting_final = false;
  bool correction_pending = false;
  bool any_economic_fill = false;
  // True only when the session/ledger contract proves no source mutation is pending.
  bool zero_effect_proven = false;
  std::optional<contracts::PublicationFence> fence;
  std::vector<SnapshotProof> snapshots;
};
// Decide whether a wave's holds may be released (§9.3). Returns Reason::none when every
// required watermark is covered by a committed cut of the identical owner channel/epoch
// (or by a qualifying causal-after installed snapshot) and private certainty holds.
Reason check_release_proof(const WaveProof &proof, std::span<const CommittedCut> committed);

} // namespace atlas::implied
