// Normalized complete-event and recovery contracts, independent of native SBE bytes.
// Physical A/B observations survive canonical selection. These records describe
// atomic publication and exact recovery cuts; this module implements validators,
// not book assembly, feed arbitration or a synchronization reducer.
#pragma once
#include <atlas/contracts/common.hpp>
namespace atlas::contracts {
enum class ObservationPath : std::uint8_t { a = 1, b = 2, ws = 3, rest = 4, historical = 5 };
enum class BookOperation : std::uint8_t {
  insert_rank = 1,
  change_rank = 2,
  delete_rank = 3,
  delete_from_rank = 4,
  clear_side = 5,
  upsert_price = 6,
  delete_price = 7
};
enum class VolumeRole : std::uint8_t {
  canonical_native = 1,
  leg_representation = 2,
  non_benchmark = 3
};
struct PhysicalObservation {
  ObservationId id;
  RunId run;
  HostId host;
  BootId boot;
  std::string adapter;
  ChannelId channel;
  ObservationPath path{};
  std::uint64_t receive_ordinal{};
  ClockStamp first_byte, final_byte;
  CommandId raw_span;
  std::optional<ClockStamp> kernel;
  std::string decode_outcome;
};
struct Definition {
  InstrumentSpec instrument;
  InstrumentNamespace source{};
  std::uint64_t capability_version{};
};
struct BookDelta {
  InstrumentId instrument;
  BookDomain domain{};
  Side side{};
  BookOperation action{};
  std::optional<std::uint16_t> rank;
  std::optional<Price> price;
  std::optional<std::int64_t> quantity;
  InstrumentSeq sequence;
  std::uint64_t definition_version{};
};
struct Trade {
  InstrumentId instrument;
  std::optional<ExecutionId> published_id;
  std::int64_t native_quantity{};
  QuantityDomain unit{};
  Price price;
  std::optional<ClockStamp> event_time;
  std::string event_time_semantics;
  std::optional<ExecutionId> correction_or_bust;
  VolumeRole volume_role{};
  InstrumentSeq sequence;
};
struct SecurityStatus {
  std::optional<InstrumentId> instrument;
  std::optional<std::uint32_t> product_group;
  std::uint16_t raw_state{};
  TradingState normalized{};
  bool order_permission{}, implication_permission{}, proxy_reference_valid{};
  std::optional<OptionActivation> activation;
  std::uint64_t capability_version{};
};
struct EventEnd {
  ChannelEpoch epoch;
  std::uint64_t event_ordinal{};
  MessageKey first, last;
  bool authoritative{};
};
struct UnknownMaterial {
  std::uint32_t schema{}, template_id{}, version{};
  std::vector<InstrumentId> known_scope;
  std::string invalidation_reason;
};
using MarketRecord =
    std::variant<Definition, BookDelta, Trade, SecurityStatus, EventEnd, UnknownMaterial>;
struct InstrumentCut {
  InstrumentId instrument;
  InstrumentSeq sequence;
};
struct CompleteMarketEvent {
  RunId run;
  ConfigEpoch config;
  ContentHash config_hash;
  CatalogRef catalog;
  ChannelId channel;
  ChannelEpoch epoch;
  std::uint64_t ordinal{};
  MessageKey first, last;
  std::vector<InstrumentCut> instrument_cuts;
  std::vector<MarketRecord> ordered_records;
  std::vector<ObservationId> observations;
  std::vector<CausalRef> causes;
  std::optional<ClockStamp> event_time;
  Validity validity{};
  std::size_t encoded_bytes{};
};
struct BookViewRef {
  InstrumentId instrument;
  BookDomain domain{};
  CatalogEpoch catalog;
  std::uint64_t lineage_epoch{}, version{};
  ChannelCut cut;
  std::uint16_t known_depth{};
  Validity validity{};
  CoverageRecord coverage;
};
struct SnapshotRequest {
  ChannelId channel;
  ChannelEpoch epoch;
  std::vector<InstrumentId> scope;
  std::optional<ChannelCut> after;
};
struct Snapshot {
  SnapshotId id;
  RunId run;
  ContentHash config_hash, catalog_hash;
  ChannelCut cut;
  std::vector<Definition> definitions;
  std::vector<SecurityStatus> states;
  std::vector<BookDelta> direct_depth, implied_depth;
  std::vector<InstrumentCut> instrument_cuts;
  std::uint16_t chunk_count{};
  ContentHash whole_hash;
};
// Validate operation-specific fields; zero quantities require an explicit source
// permission. Rank is one-based at this boundary and is never resource identity.
Check validate(const BookDelta &delta, bool source_allows_zero = false);
// Validate bounded complete-event fixtures, including authoritative final boundary,
// scoped cuts, ordering and absence of material unknowns. Does not publish a book.
Check validate(const CompleteMarketEvent &event, const AdmittedBounds &bounds);
} // namespace atlas::contracts

namespace atlas::contracts {
// Canonical entry identity retains both transport and per-instrument sequence domains.
struct CanonicalEntryKey {
  MessageKey message;
  InstrumentId instrument;
  InstrumentSeq sequence;
  std::uint32_t entry_ordinal{};
};
enum class DuplicateClassification : std::uint8_t {
  different_key = 1,
  equivalent = 2,
  integrity_failure = 3
};
// Compare only the logical protocol region supplied by the adapter, excluding
// path-specific transport metadata. Both physical observations remain journal inputs.
DuplicateClassification compare_observations(const CanonicalPacketKey &a,
                                             const CanonicalPacketKey &b,
                                             std::span<const std::uint8_t> logical_a,
                                             std::span<const std::uint8_t> logical_b) noexcept;
} // namespace atlas::contracts
