// Core-owned MBP book/status scratch state and bounded immutable market generations.
//
// Purpose and responsibilities
//   Maintain, per (InstrumentId, book domain, side), the retained price levels and
//   knowledge of what lies beyond them; apply one complete native event as an
//   all-or-nothing scratch transaction; and publish an accepted transaction as one
//   immutable `MarketGeneration` that readers lease.
//
// Role in the architecture
//   Fourth core-owned stage, after the receiver reducer has assembled and validated a
//   complete event. The store knows nothing about sockets, packets, arbitration or
//   recovery transport: it receives normalized operations and returns either a
//   transaction or a scoped error. It is deliberately not a matcher: there are no
//   order identities, no reservations, no implied calculation and no allocation here.
//
// Ownership and assumptions
//   * Published generations are immutable and shared by `shared_ptr<const ...>`. No
//     consumer ever receives a pointer into the mutable scratch arrays.
//   * `stage` mutates nothing observable. It returns a transaction holding the
//     complete post-state of exactly the touched instruments, so a later validation
//     failure discards the whole event with no half-applied row.
//   * Retention is bounded: at most `generations` published generations are kept and
//     at most `leases` simultaneous reader leases exist. Exhausting either prevents
//     the next publication rather than growing memory, because a delayed immutable
//     reader must not cause unbounded retention.
//   * Depth beyond the retained levels is explicitly unknown unless a complete
//     snapshot or a fully known shallow side proves it empty. `KNOWN_EMPTY` is a
//     proof, not a default.
//   * Crossed opposite sides stay observable and flagged. The store never deletes a
//     level, moves a price or combines the explicit and implied domains to repair a
//     cross; it only refuses to call the combined quote actionable.
//   * A recovery installation is one transaction over a private copy of the table:
//     `begin_recovery` replaces every instrument's four sides, trading state and report
//     baseline at the snapshot cut, `apply_scratch` replays successor events on top of
//     that copy without publishing anything, and only `finish_recovery` publishes the
//     result, under a new lineage, as VALID/LIVE. `abort_recovery` restores the table
//     exactly as it was, so a rejected candidate leaves no trace in published state.
//   * Availability has a bounded fence that needs no allocation. When retention or
//     leases are exhausted, the next immutable generation cannot be published, so an
//     invalidation cannot appear as a new generation. `fence` then latches the owner
//     unavailable in place, and `available()` (the check every use makes, per §5)
//     reports false even though `current()` is still the last diagnostic generation.
//     Held generations are untouched. The fence clears only when a later generation
//     publishes successfully.
//   * Recovery publication applies the owner's availability gates. `finish_recovery`
//     always installs the coherent baseline, but publishes it VALID/LIVE only when the
//     caller says every gate passes; otherwise the rows are STALE/SNAPSHOT_PENDING and a
//     later `commit(..., restore_availability)` makes them available. Quarantined
//     instruments are INVALID in either case.
//   * Validity and trading permission are separate fields. Restoring VALID/LIVE never
//     grants an order or implication permission that the instrument's own trading state
//     does not grant, so a synchronized HALTED or CLOSED market stays nontradable.
#pragma once
#include <atlas/contracts/market.hpp>
#include <atlas/core/bounded_vector.hpp>
#include <atlas/core/catalog.hpp>
#include <atlas/core/identity.hpp>
#include <atlas/core/quantity.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// The inherited MBP depth bound. Ten retained levels per side is a format/profile
// ceiling, not a configurable receiver limit.
inline constexpr std::size_t kMaxBookLevels = 10;
// Four sides per instrument: explicit buy/sell and disseminated-implied buy/sell, in
// that fixed order. No native row populates the local-derived domain.
inline constexpr std::size_t kSidesPerInstrument = 4;

// Stable book-reducer fault codes, exported in evidence and journals.
enum class BookError : std::uint16_t {
  none = 0,
  // The named rank does not exist on that side.
  rank_absent = 1,
  // An insert at that rank would leave an unexplained hole below it.
  rank_hole = 2,
  // The resulting side would not strictly descend (buy) or ascend (sell).
  side_order = 3,
  // Insert, change and snapshot depth all require a positive size; zero is never an
  // implicit delete.
  nonpositive_size = 4,
  // A change supplied a price other than the existing level's price. A price move is
  // delete plus insert, never a change at the same rank.
  price_move_at_rank = 5,
  // A delete supplied a nonnull old price that does not match the level.
  price_mismatch = 6,
  // The retained depth ceiling or the admitted level count was exceeded.
  depth = 7,
  // The entry type, update action or book domain is outside the admitted subset.
  unsupported_operation = 8,
  // A value is not exactly representable in its financial domain.
  numeric = 9,
  // The instrument has no verified definition, so no row may be applied to it.
  unknown_instrument = 10,
  // The event's report numbers are not exactly baseline+1..baseline+n.
  report_continuity = 11,
  // A generation or lease counter is exhausted; publication must stop, not wrap.
  retention_exhausted = 12,
  // A staged transaction was built against a superseded generation or lineage.
  stale_transaction = 13
};
// Return the stable spelling used in journals, evidence and tests.
const char *book_error_name(BookError error) noexcept;

// One failure with its narrowest scope. An absent instrument means the failure's scope
// could not be identified and the caller must fence the owning group.
struct BookFault {
  BookError error = BookError::none;
  std::string field;
  std::optional<InstrumentId> instrument;
  std::optional<contracts::BookDomain> domain;
  std::optional<Side> side;
  std::optional<std::uint16_t> rank;
};

// One retained price level. Quantity is an aggregated native step count, which may
// legitimately exceed the instrument's per-order maximum.
struct BookLevel {
  Price price;
  std::int64_t quantity = 0;
  auto operator<=>(const BookLevel &) const = default;
};

// One side of one book domain for one instrument.
struct BookSide {
  contracts::BookDomain domain{};
  Side side{};
  // Retained depth ceiling from the catalog/profile/GBX/GBI declarations.
  std::uint16_t depth_limit = 0;
  // Occupied levels, best first: buy prices strictly descend, sell strictly ascend.
  BoundedVector<BookLevel, kMaxBookLevels> levels;
  // True only when absence beyond the occupied levels is proved within this domain,
  // either by a complete snapshot or by a side that was never depth capped.
  bool tail_known_empty = false;
};

// One instrument's complete receiver state. This is the row readers lease.
struct InstrumentState {
  InstrumentId instrument;
  // Catalog definition version actually verified for this instrument.
  std::uint64_t definition_version = 0;
  // Absent means NeverUpdated: no trade or book row has been applied. An incremental
  // report of zero is always invalid, so absence is not `InstrumentSeq(0)`.
  std::optional<InstrumentSeq> report_baseline;
  TradingState trading_state = TradingState::unknown;
  // Raw source status code and halt reason retained as metadata.
  std::uint16_t raw_state = 0;
  std::uint8_t halt_reason = 0;
  bool order_permission = false, implication_permission = false;
  contracts::Validity validity = contracts::Validity::invalid;
  contracts::SynchronizationState synchronization = contracts::SynchronizationState::unsynchronized;
  // Per-domain view versions, advanced only when that domain's content or state
  // actually changes.
  std::uint64_t explicit_version = 0, implied_version = 0;
  // Separate per-domain crossed flags: a cross in one domain does not flag the other.
  bool explicit_crossed = false, implied_crossed = false;
  // EXPLICIT-BUY, EXPLICIT-SELL, DISSEMINATED_IMPLIED-BUY, DISSEMINATED_IMPLIED-SELL.
  std::array<BookSide, kSidesPerInstrument> sides{};
};

// Return the fixed index of one (domain, side) pair in `InstrumentState::sides`.
std::size_t side_index(contracts::BookDomain domain, Side side) noexcept;

// One immutable published table. Readers lease the whole generation, so every
// instrument they see belongs to the same complete-event cut.
struct MarketGeneration {
  RunId run;
  ConfigEpoch config;
  ContentHash config_hash;
  CatalogRef catalog;
  // Owning incremental channel and its epoch.
  ChannelId channel;
  ChannelEpoch epoch;
  // Committed complete-event cut. It advances for every accepted native event,
  // including status-only and trade-only events.
  contracts::ChannelCut cut;
  // Recovery increments the lineage so an older version cannot silently revive.
  std::uint64_t lineage_epoch = 1;
  CoreSeq core_sequence;
  contracts::ClockStamp commit_stamp;
  // References to exactly the views whose content, state or validity changed.
  std::vector<contracts::BookViewRef> changed_views;
  // The complete coherent instrument table at this cut.
  std::vector<InstrumentState> instruments;
  // Aggregate channel validity and synchronization, and whether this generation is
  // actionable at all. Availability requires LIVE and VALID plus every other gate.
  contracts::Validity validity = contracts::Validity::invalid;
  contracts::SynchronizationState synchronization = contracts::SynchronizationState::unsynchronized;
  bool available = false;
  // Digest of the canonical state projection, used by journal and replay assertions.
  ContentHash state_digest;
};

// One normalized operation the reducer asks the store to apply.
//
// These are the receiver's internal normalized operations, not additional native action
// codes: a native delete is normalized here with price and quantity absent, and the
// raw wire fields stay in the event's provenance.
struct BookOperation {
  InstrumentId instrument;
  contracts::BookDomain domain{};
  Side side{};
  contracts::BookOperation action{};
  // One-based rank for the rank-addressed native actions.
  std::optional<std::uint16_t> rank;
  std::optional<Price> price;
  std::optional<std::int64_t> quantity;
  // The report number this row carries, used for per-instrument continuity.
  InstrumentSeq sequence;
};

// One normalized status change the reducer asks the store to apply.
struct StatusOperation {
  // Exactly the instruments this status applies to. A group/asset-scoped status is
  // expanded by the resolver before it reaches the store.
  std::vector<InstrumentId> scope;
  TradingState normalized = TradingState::unknown;
  std::uint16_t raw_state = 0;
  std::uint8_t halt_reason = 0;
  // Permissions the source status would allow, before the store applies its own gates.
  bool order_permission = false, implication_permission = false;
};

// One complete native event's normalized effect, in the order the store must apply it.
//
// Statuses are applied first, then instrument rows in deterministic InstrumentId and
// report order. The cut is the event's authoritative end.
struct StagedEvent {
  contracts::ChannelCut cut;
  std::vector<StatusOperation> statuses;
  std::vector<BookOperation> operations;
  // Report numbers consumed by the event's trade-summary rows, one entry per trade row
  // (instrument, RptSeq). `RptSeq` is one per-instrument revision across trade and book
  // rows (§6.4), and the publisher numbers a trade before the book rows it causes, so
  // continuity is checked over these together with `operations`. They change no depth.
  std::vector<contracts::InstrumentCut> trade_reports;
  // Instruments whose report baselines this event advances, with the final report
  // number of the event. Status-only instruments are absent: they are never assigned a
  // fake revision.
  std::vector<contracts::InstrumentCut> instrument_cuts;
  // True when this event is part of a recovery installation, which replaces the whole
  // owner scope's baselines and increments the lineage.
  bool recovery_installation = false;
};

// A staged, not yet published, transaction.
//
// It owns the complete post-state of exactly the touched instruments plus the changed
// view set. Discarding it leaves the store's scratch state untouched, which is how the
// no-half-event invariant is enforced.
class BookTransaction {
public:
  // Return the cut this transaction would commit.
  const contracts::ChannelCut &cut() const noexcept { return cut_; }
  // Return the instruments whose state this transaction changes.
  const std::vector<InstrumentState> &changed() const noexcept { return changed_; }
  // Return the generation this transaction was staged against, for staleness checks.
  std::uint64_t staged_against() const noexcept { return staged_against_; }

private:
  friend class BookStore;
  contracts::ChannelCut cut_{};
  std::vector<InstrumentState> changed_;
  std::uint64_t staged_against_ = 0;
  bool recovery_installation_ = false;
};

class BookStore {
public:
  // Bounded retention and publication identity.
  struct Settings {
    RunId run;
    ConfigEpoch config;
    ContentHash config_hash;
    CatalogRef catalog;
    ChannelId channel;
    ChannelEpoch epoch;
    // At least two publishable generations are required at admission so a reader can
    // hold the previous generation while the next one is published.
    std::uint32_t generations = 8;
    std::uint32_t leases = 32;
  };

  // Construct a store for one owning incremental channel.
  //
  // `instruments` is the owner's full allowlist in serialized InstrumentId order, with
  // each instrument's per-domain retained depth ceilings. Every allowlisted instrument
  // exists in the table from the start, INVALID and UNSYNCHRONIZED, so a missing
  // instrument is distinguishable from an empty one.
  struct InstrumentAdmission {
    InstrumentId instrument;
    std::uint64_t definition_version = 0;
    std::uint16_t explicit_depth = 0;
    // Zero means the instrument publishes no implied feed yet; absence of implied
    // depth does not promise zero locally calculable liquidity.
    std::uint16_t implied_depth = 0;
  };
  static Result<std::unique_ptr<BookStore>, BookFault>
  create(Settings settings, std::vector<InstrumentAdmission> instruments);

  // Stage one complete event against the current generation.
  //
  // Validation order matters: report continuity is checked for the whole event before
  // any row is applied, then each row is validated against its neighbours and the
  // staged side is validated again before the transaction is returned. Any failure
  // returns a fault and leaves the store unchanged.
  Result<BookTransaction, BookFault> stage(const StagedEvent &event);

  // Publish a staged transaction as one immutable generation.
  //
  // `core_sequence` is assigned by the core adapter and `commit_stamp` is the core's
  // own commit time. A transaction staged against a superseded generation is refused
  // rather than applied out of order. Retention exhaustion refuses publication instead
  // of evicting a generation a reader still holds.
  //
  // `restore_availability` is set by the reducer only when every owner-level gate has
  // passed (definitions verified, no open hole, no pending recovery, no integrity
  // failure). It returns every instrument that is not already VALID/LIVE to VALID/LIVE
  // in the same generation, so availability is restored atomically with the event that
  // proved it, never in a separate publication a reader could observe out of order.
  // It does not change any trading permission.
  Result<std::shared_ptr<const MarketGeneration>, BookFault>
  commit(BookTransaction transaction, CoreSeq core_sequence, contracts::ClockStamp commit_stamp,
         bool restore_availability = false);

  // Begin one recovery installation over a private copy of the scratch table.
  //
  // Every allowlisted instrument is replaced at the snapshot cut: all four sides are
  // cleared, the report baselines are replaced for the entire owner scope (zero is
  // NeverUpdated, never `InstrumentSeq(0)`), the snapshot's statuses are applied and
  // its ranked rows are installed. An instrument or side the snapshot does not mention
  // therefore becomes empty rather than keeping obsolete liquidity. Nothing is
  // published; a failure restores the previous table before returning.
  Result<bool, BookFault>
  begin_recovery(const StagedEvent &snapshot,
                 const std::vector<std::pair<InstrumentId, std::uint32_t>> &baselines);
  // Apply one staged successor event to the recovery copy without publishing it.
  Result<bool, BookFault> apply_scratch(BookTransaction transaction);
  // Publish the recovery copy as one generation under a new lineage, VALID/LIVE.
  //
  // `final_cut` is the last replayed complete event's cut, or the snapshot cut when no
  // successor completed. A failure (for example retention exhaustion) restores the
  // pre-recovery table and lineage, so the caller sees either the whole installation or
  // nothing.
  //
  // `available` says whether every owner availability gate passes at the moment of
  // installation. When it does not, the installed rows are STALE/SNAPSHOT_PENDING, so no
  // actionable generation is ever published, even briefly. Rows named in `quarantined`
  // are INVALID/UNSYNCHRONIZED either way.
  Result<std::shared_ptr<const MarketGeneration>, BookFault>
  finish_recovery(const contracts::ChannelCut &final_cut, CoreSeq core_sequence,
                  contracts::ClockStamp commit_stamp, bool available,
                  const std::vector<InstrumentId> &quarantined);
  // Discard the recovery copy and restore the table exactly as it was before.
  void abort_recovery() noexcept;
  // Return whether a recovery installation is open.
  bool recovering() const noexcept { return recovery_backup_.has_value(); }

  // Withdraw availability for a scope and publish the invalidation.
  //
  // Invalidation is published before any derived refresh, so a dependent consumer can
  // never act on an invalidated view. Passing an empty scope invalidates the whole
  // owning channel.
  Result<std::shared_ptr<const MarketGeneration>, BookFault>
  invalidate(const std::vector<InstrumentId> &scope, contracts::Validity validity,
             contracts::SynchronizationState synchronization, CoreSeq core_sequence,
             contracts::ClockStamp commit_stamp);

  // Replace the entire owner scope's report baselines, as a recovery installation does.
  //
  // There is no max(old, new) merge and no omission of untouched instruments: the
  // supplied map must name every allowlisted instrument exactly once, with zero
  // meaning NeverUpdated.
  Result<bool, BookFault>
  replace_baselines(const std::vector<std::pair<InstrumentId, std::uint32_t>> &baselines);

  // Return the current published generation, or nullptr before the first publication.
  // Pointer publication alone is not permission to use it: check `available()`.
  std::shared_ptr<const MarketGeneration> current() const noexcept { return current_; }
  // Return whether the owner is actionable now: a current generation exists, it is
  // available, and no availability fence is latched. This is the recheck every use of a
  // leased generation makes.
  bool available() const noexcept { return current_ && current_->available && !fenced_; }
  // Latch the owner unavailable without publishing a generation. It cannot fail and
  // allocates nothing, so it works when retention or leases are exhausted. The fence
  // stays until a later publication succeeds.
  void fence(contracts::Validity validity,
             contracts::SynchronizationState synchronization) noexcept;
  // Return whether an availability fence is latched, and the state it records.
  bool fenced() const noexcept { return fenced_; }
  contracts::Validity fence_validity() const noexcept { return fence_validity_; }
  contracts::SynchronizationState fence_synchronization() const noexcept {
    return fence_synchronization_;
  }
  // Return the current lineage epoch; recovery increments it.
  std::uint64_t lineage_epoch() const noexcept { return lineage_epoch_; }
  // Begin the next lineage, so versions from the previous lineage cannot revive.
  Result<bool, BookFault> advance_lineage();
  // Return the read-only scratch state of one instrument, for reducer validation.
  const InstrumentState *state(InstrumentId instrument) const noexcept;
  // Return how many generations are retained, for resource evidence.
  std::size_t retained() const noexcept { return retained_.size(); }

private:
  // Only `create` constructs a validated store.
  BookStore() = default;

  Settings settings_{};
  // Scratch state in serialized InstrumentId order.
  std::vector<InstrumentState> scratch_;
  std::map<std::array<std::uint8_t, 16>, std::size_t> index_;
  std::shared_ptr<const MarketGeneration> current_;
  // Retained published generations, oldest first. The current and previous generations
  // are always among them while retention allows.
  std::vector<std::shared_ptr<const MarketGeneration>> retained_;
  std::uint64_t lineage_epoch_ = 1;
  // Monotone counter so a staged transaction can detect a superseded base.
  std::uint64_t generation_counter_ = 0;
  // The table as it was when a recovery installation began; present exactly while one
  // is open. Restoring it is the whole rollback, because nothing is published before
  // `finish_recovery`.
  std::optional<std::vector<InstrumentState>> recovery_backup_;
  // The bounded availability fence (see `fence`).
  bool fenced_ = false;
  contracts::Validity fence_validity_ = contracts::Validity::invalid;
  contracts::SynchronizationState fence_synchronization_ =
      contracts::SynchronizationState::unsynchronized;
};

} // namespace atlas::market_data
