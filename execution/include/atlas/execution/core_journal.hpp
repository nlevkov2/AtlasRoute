// Proposed atlas-core-journal/1 codec, writer and verifying reader (core-oms spec §12.1).
//
// Purpose: encode every admitted CoreInput (full typed payload or retained exact
// bytes) and its CoreDecision into a versioned binary journal that replay consumes
// in recorded application order. The same closed input codec also serializes owned
// payloads into pool slots for SPSC lane transfer (engine_host).
// Format (proposed, NOT a released registry fact): 92-byte file header shaped like
// ATJR (magic "ATJR", file version 6, file kind 4, run/host/boot ids, producer,
// config hash, 16 reserved bytes) followed by records:
//   u32 length | u16 tag (14 CoreInput, 15 CoreDecision, 16 CoreCheckpoint reserved)
//   | u16 schema (13 input, 11 decision; 12 reserved for the checkpoint) | u64 core sequence |
//   payload | u32 CRC32C(tag..payload)
// Physical record ceiling 32 MiB logical; ordinary transitions are far smaller. Old
// ATJR v1/v2 readers refuse version 3+; this reader refuses every other version.
// Version history: v3 / input schema 10 predates the T10 payload changes
// (CandidateView.composed_recipes, CandidateKey.composed); v4 / input schema 13
// carries them. v5 (T10c) keeps every record layout but changes the meaning of the
// decision's state_digest (state digest layout 3: complete, count-prefixed tables), so
// a v4 journal would replay as a false digest divergence; it is refused instead.
// v6 (T10d) likewise keeps every record layout but embeds state digest layout 4
// (candidate view content, session applied-report hashes, full outbox effects and
// idempotent outcomes), so v5 journals are refused for the same reason.
// Older journals are refused with UNSUPPORTED_VERSION, never misdecoded.
// Ownership: core owner with shared/API-data owners for registry reservation.
// Thread/role: encode/decode are pure; the writer is owned by one producer.
// Failure: a truncated/corrupt/unsupported journal returns the last verified complete
// record and INCOMPLETE status; no half input or decision is ever returned.
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <span>

namespace atlas::execution {

inline constexpr std::uint16_t kCoreJournalVersion = 6, kCoreJournalKind = 4;
inline constexpr std::uint16_t kTagCoreInput = 14, kTagCoreDecision = 15, kTagCoreCheckpoint = 16;
inline constexpr std::uint16_t kSchemaCoreInput = 13, kSchemaCoreDecision = 11;
inline constexpr std::size_t kCoreJournalHeaderBytes = 92;
inline constexpr std::uint32_t kMaxJournalRecordBytes = 32u << 20;

// Encode one owned input into canonical closed bytes (no pointers, explicit LE).
Result<wire::Bytes, std::string> encode_input(const CoreInput &input);
// Decode canonical input bytes; refuses trailing bytes and unknown variants.
Result<CoreInput, std::string> decode_input(std::span<const std::uint8_t> bytes);
// Encode/decode one decision record.
Result<wire::Bytes, std::string> encode_decision(const CoreDecision &decision);
Result<CoreDecision, std::string> decode_decision(std::span<const std::uint8_t> bytes);

// Receives journal records in core application order (writer lane producer side).
class JournalSink {
public:
  virtual ~JournalSink() = default;
  // Record an admitted input at its admission CoreSeq; false means material loss.
  virtual bool input(std::uint64_t admission, const CoreInput &input) = 0;
  // Record the decision of that input; false means material loss.
  virtual bool decision(const CoreDecision &decision) = 0;
};

// In-memory journal writer producing the exact file bytes (header + records).
class MemoryJournal final : public JournalSink {
public:
  // Write the file header binding run/host/boot/config identity.
  MemoryJournal(const RunId &run, const HostId &host, const BootId &boot, ContentHash config);
  bool input(std::uint64_t admission, const CoreInput &input) override;
  bool decision(const CoreDecision &decision) override;
  // Complete journal bytes written so far.
  const wire::Bytes &bytes() const noexcept { return bytes_; }

private:
  // Append one framed, checksummed record.
  bool append(std::uint16_t tag, std::uint16_t schema, std::uint64_t sequence,
              const wire::Bytes &payload);
  wire::Bytes bytes_;
};

struct JournalEntry {
  std::uint64_t admission{};
  CoreInput input;
  std::optional<CoreDecision> decision;
};
enum class JournalStatus : std::uint8_t { complete = 1, incomplete = 2, unsupported = 3 };
struct JournalRead {
  JournalStatus status{};
  RunId run;
  HostId host;
  BootId boot;
  ContentHash config;
  std::vector<JournalEntry> entries;
  std::uint64_t last_verified_offset{};
  std::uint64_t last_verified_sequence{};
  std::string reason;
};
// Verify header and every record CRC/schema; stop at the last complete verified record.
JournalRead read_journal(std::span<const std::uint8_t> bytes);
} // namespace atlas::execution
