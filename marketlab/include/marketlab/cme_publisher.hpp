// Six-template LAB native publisher, independent of the engine-native decoder.
// V1 callers retain their original packet bytes and loop numbering. Explicit v2
// options bind a separate source LAB channel, allowlist, effective matching IDs,
// continuous auxiliary sequences and complete-event ALRC cuts. One owner thread;
// source XML audit and publisher qualification are required before live admission.
#pragma once
#include "marketlab/md_publisher.hpp"

#include <atlas/contracts/native.hpp>
#include <atlas/core/catalog.hpp>

#include <map>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace marketlab {

// One channel's futures market in CME MDP 3.0 bytes (schema 1 version 13, spec §9.7), rebuilt only
// from the LAB packets of the same committed events. Templates: SecurityStatus 30, book 46, trade
// summary 48, snapshot 52, future 54 and spread 56 definitions. Byte layout: cme-mdp3-v13.json.
//
// Prices are scaled by DisplayFactor, as CME does. Instruments keep LAB identities: the exchange is
// XLAB and SecurityID is the local ID. The fund is not a CME product and is left out. What LAB
// packets do not say is null, or 0 where CME allows no null: order counts and aggressor sides.
// Times are UTC nanoseconds given by the caller. Single owner thread.
class CmePublisher {
public:
  static constexpr std::size_t kMaxPacket = 1'420; // the largest in the reference captures

  // Frozen owner context for native recovery mode V2.
  //
  // Every field is an admitted immutable fact supplied by the owning run manifest,
  // configuration and shared bundle. The publisher copies them into the aggregate; it
  // never derives them from observed bytes or from the ALRC request. Mode V2 also uses
  // the owner's channel epoch for its cut and remaps both the source LAB channel and
  // the source LAB epoch when delegating, because the two epoch domains are
  // independent and are never compared numerically.
  struct OwnerContext {
    atlas::wire::Id run_id{};
    std::uint32_t owner_channel_id = 0;
    std::uint64_t channel_epoch = 1;
    std::uint32_t source_lab_channel_id = 0;
    std::uint64_t source_lab_epoch = 1;
    atlas::wire::Hash run_manifest_sha256{}, shared_bundle_root{}, config_hash{}, catalog_hash{},
        native_layout_sha256{}, recovery_schema_sha256{};
  };

  struct Options {
    std::uint32_t incremental_channel = 0;
    std::vector<atlas::InstrumentId> allowlist;
    std::map<std::uint32_t, atlas::MatchingPolicyId> matching_policies;
    unsigned implied_depth = 1;
    // The incremental channel's epoch from the run manifest. It seeds the native cut in
    // both modes; mode V2 additionally requires it to equal `owner->channel_epoch`, so
    // the cut can never disagree with the admitted owner context. Every committed
    // manifest binds epoch 1, which keeps mode V1's released bytes unchanged.
    std::uint64_t epoch = 1;
    // Mode V1 is the released legacy output and stays byte identical. Mode V2 emits the
    // versioned native aggregate in which a report baseline of zero is NEVER_UPDATED,
    // and requires `owner` to be supplied.
    //
    // Field order matters to aggregate initialization: callers use designated
    // initializers, so reordering these fields fails to compile instead of shifting values.
    atlas::contracts::NativeRecoveryMode recovery_mode =
        atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v1;
    std::optional<OwnerContext> owner;
  };
  // Bind explicit v2 stream identity and allowlisted effective policies.
  CmePublisher(const atlas::Catalog &catalog, std::uint32_t source_channel, Options options);

  // `catalog` must outlive the publisher.
  CmePublisher(const atlas::Catalog &catalog, std::uint32_t channel);

  // Incremental feed: apply one LAB packet, in sequence. Returns the CME packets of the event it
  // completes; none if the event shows nothing CME carries.
  Packets apply(std::span<const std::uint8_t> packet, std::uint64_t utc);
  // One loop of the instrument definition feed, and one of the snapshot feed. Legacy loops restart
  // at 1; v2 loops continue independent packet sequences and never wrap. A snapshot names the last
  // incremental packet it includes.
  Packets definitions(std::uint64_t utc) const;
  // Freeze native book state at the last complete incremental cut for one auxiliary loop.
  Packets snapshot(std::uint64_t utc) const;
  // Read canonical definition delivery high-water, independently of incremental cuts.
  std::uint32_t definition_sequence() const { return definition_sequence_; }
  // Read canonical snapshot delivery high-water; it is not an actionable ChannelCut.
  std::uint32_t snapshot_sequence() const { return snapshot_sequence_; }
  // Return a hash-checked ALRC snapshot at the native incremental cut, filtered to
  // the native allowlist. Source state is read only at a complete owner boundary.
  Packets recover(std::span<const std::uint8_t> request, MarketDataPublisher &source);
  // Expose the last complete native incremental event, never an auxiliary delivery cut.
  const atlas::wire::ChannelCut &cut() const { return cut_; }

private:
  // The acceptance fixture may place counters at their terminal values without
  // emitting billions of packets; this grants no runtime configuration surface.
  friend struct CmeSequenceBoundaryTest;
  struct Instrument {
    const atlas::InstrumentSpec *spec = nullptr;
    std::string asset;
    char algorithm = 0;
    int implied_levels = 0;
    bool shows_implied = false;
    std::map<Price, std::uint64_t> depth[2][2]; // [explicit, implied][buy, sell]
    std::optional<std::uint8_t> status;         // unset: not traded in this run
    std::uint32_t sequence = 0;                 // RptSeq
    std::uint64_t updated = 0;
  };
  struct Entry {
    std::uint32_t security;
    std::uint32_t sequence;
    std::int64_t price;
    std::uint64_t quantity;
    std::uint8_t level, action;
    char type;
  };
  struct Event {
    std::vector<const Instrument *> statuses;
    std::vector<Entry> trades, quotes, implied;
  };
  // Resolve the selected book without transferring ownership or constructing missing depth.
  void book(Instrument &i, const atlas::wire::BookDelta &b);
  // Flush the owned output and refuse incomplete persistent evidence.
  Packets finish(std::uint64_t utc);
  // Build the versioned native recovery aggregate for mode V2.
  //
  // `source_json` is the reassembled source snapshot aggregate and `snapshot_id` the
  // envelope identity. The result replaces the legacy `instrument_cuts` with explicitly
  // named `native_report_baselines`, in which zero means NEVER_UPDATED, restores the
  // native cut, adds the frozen owner context and the cut packet's message count,
  // orders every array canonically and validates the aggregate before it is hashed and
  // chunked. Returns an empty string when the owner boundary cannot produce a complete
  // aggregate, which the caller turns into an explicit reject rather than a partial
  // reply. No raw source `instrument_cuts` survives in mode V2. JSON stays private to
  // the implementation: this boundary exchanges owned strings only.
  std::string native_aggregate(std::string_view source_json,
                               const atlas::wire::Id &snapshot_id) const;

  std::uint32_t channel_;
  std::map<atlas::wire::Id, Instrument> instruments_;
  std::uint32_t sequence_ = 0; // of the incremental feed
  Event event_;
  Options options_;
  mutable std::uint32_t definition_sequence_ = 0, snapshot_sequence_ = 0;
  atlas::wire::ChannelCut cut_{};
  std::uint32_t cut_packet_messages_ = 0; // complete messages in the cut's packet
};

} // namespace marketlab
