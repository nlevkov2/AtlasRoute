// Pure explicit little-endian LAB framing, payload and journal codecs. Decoders
// return NEED_MORE without consuming partial input, and consume exactly one verified
// frame when several are supplied. No codec advances sessions, posts fills, commits
// books or allocates from attacker-provided lengths before checking fixed limits.
#pragma once
#include <atlas/wire/records.hpp>
namespace atlas::wire {
struct GatewayFrame {
  Id run_id{};
  std::uint64_t session_epoch{}, wire_sequence{};
  std::uint32_t endpoint_id{};
  GatewayPayload payload;
};
struct MarketMessage {
  std::uint64_t event_ordinal{};
  MarketPayload payload;
};
struct MarketDatagram {
  Id run_id{};
  std::uint32_t channel_id{};
  std::uint64_t channel_epoch{}, packet_sequence{};
  std::vector<MarketMessage> messages;
};
struct RecoveryFrame {
  Id run_id{};
  std::uint32_t channel_id{};
  std::uint64_t channel_epoch{};
  Id request_id{};
  RecoveryPayload payload;
};
struct JournalHeader {
  std::uint16_t kind{};
  Id run_id{}, host_id{}, boot_id{};
  std::uint32_t producer_id{};
  Hash config_hash{};
};
struct JournalRecord {
  std::uint64_t owner_sequence{};
  Id record_id{};
  JournalPayload payload;
};
// Encode each fully validated payload; result is bounded by its protocol frame limit.
Result<Bytes, Error> encode(const GatewayFrame &frame);
Result<Bytes, Error> encode(const MarketDatagram &frame, std::size_t mtu = 1200);
Result<Bytes, Error> encode(const RecoveryFrame &frame);
Result<Bytes, Error> encode(const EconomicGroup &group);
Result<Bytes, Error> encode(const JournalHeader &header);
Result<Bytes, Error> encode(const JournalRecord &record);
// Decode one frame/group with strict body consumption; errors never expose a value.
Decoded<GatewayFrame> decode_gateway(std::span<const std::uint8_t> bytes);
Decoded<MarketDatagram> decode_market(std::span<const std::uint8_t> bytes, std::size_t mtu = 1200);
Decoded<RecoveryFrame> decode_recovery(std::span<const std::uint8_t> bytes);
Decoded<EconomicGroup> decode_group(std::span<const std::uint8_t> bytes);
Decoded<JournalHeader> decode_journal_header(std::span<const std::uint8_t> bytes);
Decoded<JournalRecord> decode_journal_record(std::span<const std::uint8_t> bytes);
// Logical journal inputs can exceed a physical 64 KiB record. Encode once, split
// into JournalFragment records sharing logical owner sequence/record ID, and use
// ChunkAssembly plus this decoder after full hash verification. Max aggregate 32 MiB.
Result<Bytes, Error> encode_journal_input(const JournalInput &input);
Decoded<JournalInput> decode_journal_input(std::span<const std::uint8_t> bytes);
// CRC32C uses the published reflected Castagnoli parameters; not a durability claim.
std::uint32_t crc32c(std::span<const std::uint8_t> bytes) noexcept;
// Verify an order against immutable instrument permissions after byte validation.
// A codec alone cannot know segment, quantity steps, tick or TIF capabilities.
Result<bool, Error> validate_order(const NewOrder &order, std::uint32_t endpoint,
                                   const Catalog &catalog);
// ALRC recovery snapshot bounds (lab-v1 RecoverySnapshotChunk): the whole assembled snapshot,
// and its chunk count. Senders and receivers share them; frame limits are separate.
inline constexpr std::size_t kRecoverySnapshotBytes = 33'554'432, kRecoverySnapshotChunks = 1'024;
// Bounded staging for one execution/definition/snapshot group. Metadata contains
// canonical cut/epoch/version bytes, so equal IDs cannot mix different cuts.
class ChunkAssembly {
  std::size_t max_count_, max_bytes_, bytes_{};
  Id id_{};
  Hash hash_{};
  Bytes metadata_;
  std::vector<std::optional<Bytes>> parts_;

public:
  // Limits come from admitted configuration, e.g. 64 execution or 1024 snapshot chunks.
  ChunkAssembly(std::size_t max_count, std::size_t max_bytes);
  // Add a chunk, rejecting conflicting duplicates/metadata and total-byte overflow.
  Result<bool, Error> add(Id id, std::uint16_t index, std::uint16_t count, Hash whole_hash,
                          std::span<const std::uint8_t> content,
                          std::span<const std::uint8_t> metadata = {});
  // Return a hash-verified complete aggregate only; no partial install/posting is allowed.
  Result<Bytes, Error> complete() const;
};
// Validate canonical typed journal JSON before accepting a material input record.
// Payload schema IDs 1..4 are fixed in protocol/lab-v1.json, never arbitrary blobs.
Result<bool, Error> validate_journal_json(std::uint16_t schema_kind,
                                          std::span<const std::uint8_t> bytes);
} // namespace atlas::wire

namespace atlas::wire {
// Validate a hash-verified aggregate against its typed schema and exact requested
// run/channel complete-event cut. Canonical JSON is returned only as an owned value;
// installing that snapshot remains the future recovery owner's responsibility.
Result<std::string, Error> validate_market_snapshot(std::span<const std::uint8_t> content,
                                                    Id expected_run,
                                                    const ChannelCut &recognized_complete_cut);
// Validate account snapshot identities, original-report cut and deduplication history.
// An explicitly incomplete history is preserved and cannot authorize replay/resend.
Result<std::string, Error> validate_account_snapshot(std::span<const std::uint8_t> content,
                                                     Id expected_run,
                                                     const RecoveryCut &expected_cut);
} // namespace atlas::wire
