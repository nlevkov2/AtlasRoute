// Core-only receiver adapter for the ticker plant (ticker-plant spec §§2.2, 4.2, 9.3).
//
// Purpose and responsibilities
//   After each applied core input to one owner runtime, read that owner's FINAL
//   `BookStore::current()`/`available()`/`fenced()` state, fold every effect of the
//   application (invalidations, availability-only generations, commits, faults, verified
//   definitions, canonical trades, recovery results) into one coherent per-owner stamp,
//   and copy the selected instruments' rows and per-side knowledge into bounded,
//   plant-owned storage. Changed-view lists are only a hint: the full current table is
//   compared, so a change can never be lost because `commits` was empty.
//
// Architectural position and ownership
//   Core thread only, same thread as receiver effects. The adapter retains at most one
//   current const generation per owner and releases the superseded one at each ingest;
//   no reference into receiver scratch or any span over a generation escapes it. The
//   adapter never decodes, arbitrates, reduces ranks, installs snapshots or mutates
//   receiver state.
//
// Interface qualifications preserved (spec §2.2)
//   * Availability is the store's current gate, including its nonallocating fence; an
//     old generation's embedded `available=true` cannot authorize anything.
//   * Sell-side knowledge is read from the sell side; the receiver's buy-side
//     `BookViewRef.known_depth` is never reused for the other side.
//   * Observation cause graphs are not synthesized; records carry MISSING_CAUSE.
//   * Snapshot installation evidence (RecoveryResult) is kept distinct from ordinary
//     commit cuts.
//
// Failure scope
//   Nonmonotone or unrepresentable receiver tokens fence the owner (Reason::fault); the
//   availability serial stops (never wraps) on overflow and the owner stays withdrawn.
#pragma once
#include <atlas/implied/reference_compiler.hpp>
#include <atlas/implied/resource_model.hpp>
#include <atlas/market_data/book_store.hpp>
#include <atlas/market_data/owner_runtime.hpp>
#include <atlas/market_data/receiver.hpp>
#include <memory>
#include <span>
#include <vector>

namespace atlas::implied {

// One side copied from the receiver with its own knowledge.
struct SideCopy {
  BoundedVector<market_data::BookLevel, kMaxNativeLevels> levels;
  SideKnowledge knowledge;
};

// Plant-owned bounded copy of one compiled instrument's final receiver row.
struct InstrumentCopy {
  bool present = false;
  std::uint64_t definition_version = 0;
  TradingState trading_state = TradingState::unknown;
  bool order_permission = false, implication_permission = false;
  contracts::Validity validity = contracts::Validity::invalid;
  contracts::SynchronizationState synchronization = contracts::SynchronizationState::unsynchronized;
  std::uint64_t explicit_version = 0, implied_version = 0;
  bool explicit_crossed = false, implied_crossed = false;
  // EXPLICIT-BUY, EXPLICIT-SELL, IMPLIED-BUY, IMPLIED-SELL (receiver side_index order).
  std::array<SideCopy, 4> sides{};
  // Plant-local monotone revision, advanced whenever anything decision-relevant changes.
  std::uint64_t content_revision = 1;
  std::optional<ContentHash> fingerprint;
  // Sticky integrity quarantine: same identity/version with changed economics.
  bool definition_conflict = false;
  // Latest canonical public trade price (exact quote units); absent after lineage change.
  std::optional<Rational> last_trade;
};

// What one ingest changed, for the plant's synchronous withdrawal and dirty marking.
struct AdapterDelta {
  std::uint32_t owner_index = 0;
  bool owner_gate_changed = false;
  bool lineage_changed = false;
  bool definition_fault = false;
  BoundedVector<std::uint16_t, 128> changed;
  BoundedVector<std::uint16_t, 128> anchors;
  Reason reason = Reason::none;
};

class ReceiverAdapter {
public:
  // Bind to the immutable compiled universe; all storage is sized here.
  explicit ReceiverAdapter(std::shared_ptr<const CompiledUniverse> universe);
  // Ingest one applied core input for `owner`. `store` must be that owner's store.
  Result<AdapterDelta, Reason> ingest(CoreSeq applied_at, ChannelId owner,
                                      const market_data::ReducerOutput &output,
                                      const market_data::BookStore &store,
                                      std::span<const market_data::RecoveryResult> results = {});
  // Read the bounded copy of one compiled instrument.
  const InstrumentCopy &instrument(std::uint16_t slot) const noexcept { return copies_[slot]; }
  // Current owner stamps in compiled owner order.
  std::span<const OwnerStamp> owners() const noexcept { return stamps_; }
  const OwnerStamp &owner(std::uint32_t index) const noexcept { return stamps_[index]; }
  // Latch/clear the plant's own publication fence for an owner; advances the serial.
  Reason set_publication_fence(std::uint32_t owner, bool fenced);
  // Withdraw an owner at the plant level (scoped invalidate); advances the serial.
  Reason withdraw(std::uint32_t owner, Reason reason);
  // Committed public cuts for release-proof checks (ordinary commits and snapshot
  // installations kept apart).
  CommittedCut committed(std::uint32_t owner) const;
  // Bytes the constructor sizes for a universe (per-instrument copies and per-owner
  // tables), from element sizes; the plant's admission ledger uses this figure.
  static std::uint64_t ledger_bytes(const CompiledUniverse &universe) noexcept;
  // Bytes actually held by those tables now (capacities times element sizes).
  std::uint64_t reserved_bytes() const noexcept;

private:
  // Advance an owner's availability serial without allocation; stops on overflow.
  Reason bump_serial(std::uint32_t owner);
  std::shared_ptr<const CompiledUniverse> universe_;
  std::vector<InstrumentCopy> copies_;
  std::vector<OwnerStamp> stamps_;
  // At most one retained current generation per owner.
  std::vector<std::shared_ptr<const market_data::MarketGeneration>> current_;
  std::vector<std::optional<contracts::ChannelCut>> snapshot_cut_;
  std::vector<std::optional<contracts::SnapshotId>> snapshot_id_;
  // Byte flags (not vector<bool>) so the reserved size is exactly countable.
  std::vector<std::uint8_t> forced_withdrawal_;
  // The receiver's own owner gate (store.available()) at the last ingest, so lifting a
  // plant publication fence restores exactly the receiver-derived availability.
  std::vector<std::uint8_t> receiver_available_;
};

} // namespace atlas::implied
