// Receiver journal format: ATJR file version two, file kind three.
//
// Purpose and responsibilities
//   Encode and decode the receiver's own journal, which the version-one ATJR material
//   payload allowlist cannot represent: native datagrams, receiver timers, ingress
//   faults, ALRC transport events, canonical selections and receiver outcomes. The
//   physical envelope keeps version one's length, owner, identity and CRC32C
//   conventions and its bounded fragmentation; only the version, the file kind and the
//   three new record tags are new.
//
// Role in the architecture
//   Evidence and replay boundary of the receiver. A version-dispatching reader accepts
//   version-one files unchanged and refuses unsupported future versions; the
//   version-one encoder, its bytes, its datasets and its field validation are not
//   touched by anything here.
//
// Ownership and assumptions
//   * Header version chooses the record decoder. There is no automatic downgrade and no
//     per-record mixed version-one and version-two parsing, so a bare record decoder
//     requires its file context.
//   * Core input-admission records are the sole replay order. A trace or I/O producer
//     file may retain physical observations through the reused version-one type-one
//     route with schema kind four, but it cannot introduce a second competing core
//     input order.
//   * A logical record larger than the direct form is split into consecutive
//     60,000-byte fragments of one contiguous group with a constant owner sequence and
//     record identity, and the whole-body hash covers the schema kind and length prefix
//     as well as the JSON. A smaller body must use its direct tag, so there is exactly
//     one canonical encoding per record.
//   * Reassembly validates the hash, the type and schema pairing, the exact length, the
//     canonical JSON and the semantics before exporting one logical row. A truncated
//     tail stays incomplete and never becomes a partial row.
#pragma once
#include <atlas/wire/export.hpp>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace atlas::wire {

// The file and record versions of the receiver journal, and its file kind. These are
// the values `protocol/md-receiver-v1.json` registers; the version-one binary accepts
// only file kinds one and two and is unchanged.
inline constexpr std::uint16_t kReceiverFileVersion = 2;
inline constexpr std::uint16_t kReceiverRecordVersion = 2;
inline constexpr std::uint16_t kReceiverFileKind = 3;
// The physical record overhead of both versions: header fields plus the trailing CRC.
inline constexpr std::size_t kReceiverRecordOverhead = 40;
// The physical record ceiling, unchanged from version one.
inline constexpr std::size_t kReceiverRecordCeiling = 65536;
// A logical body is the six-byte schema prefix plus its canonical JSON. The direct
// physical form is allowed exactly while the body fits one record.
inline constexpr std::size_t kReceiverDirectBodyCeiling =
    kReceiverRecordCeiling - kReceiverRecordOverhead;
// Fragment content width, matching the version-one convention.
inline constexpr std::size_t kReceiverFragmentWidth = 60000;
// A logical body's own ceiling, within the admitted journal-group limits.
inline constexpr std::size_t kReceiverLogicalBodyCeiling = 1048576;
// The reused version-one fragment tag, and its group version.
inline constexpr std::uint16_t kReceiverFragmentType = 10;
inline constexpr std::uint32_t kReceiverFragmentGroupVersion = 1;
// The exact 92-byte version-two file header width, unchanged from version one.
inline constexpr std::size_t kReceiverHeaderBytes = 92;

// The three new record tags, appended after the committed journal tags one to ten.
enum class ReceiverRecordType : std::uint16_t {
  receiver_input = 11,
  receiver_selection = 12,
  receiver_outcome = 13
};
// The three new JSON payload identities, appended after the frozen identities one to
// six. Each is valid only for its corresponding record tag.
enum class ReceiverSchemaKind : std::uint16_t {
  receiver_input = 7,
  receiver_selection = 8,
  receiver_outcome = 9
};
// Return the one schema identity a record tag may carry, or absent for an unknown tag.
std::optional<ReceiverSchemaKind> receiver_schema_for(ReceiverRecordType type) noexcept;
// Return the stable registry spelling of a record tag.
const char *receiver_record_name(ReceiverRecordType type) noexcept;

// The version-two file header.
//
// `config_hash` is the receiver's effective binding hash, not a publisher CONFIGURATION
// hash: the source context is reached through that binding.
struct ReceiverJournalHeader {
  Id run_id{}, host_id{}, boot_id{};
  // The registered IO or CORE producer from the effective binding.
  std::uint32_t producer_id{};
  Hash config_hash{};
};
// Encode the exact 92-byte version-two header.
Result<Bytes, Error> encode(const ReceiverJournalHeader &header);
// Decode and validate a version-two header. A version-one header, an unexpected file
// kind or a zero producer refuses rather than being reinterpreted.
Decoded<ReceiverJournalHeader> decode_receiver_journal_header(std::span<const std::uint8_t> bytes);

// One logical receiver journal record.
struct ReceiverJournalRecord {
  // Logical owner sequences strictly increase per producer file; the physical fragments
  // of one logical group repeat the same sequence and identity.
  std::uint64_t owner_sequence{};
  Id record_id{};
  ReceiverRecordType type{};
  ReceiverSchemaKind schema_kind{};
  // Canonical UTF-8 JSON with no trailing line feed.
  Bytes canonical_json;
};

// Encode one logical record as its physical records, in write order.
//
// Returns exactly one record when the body fits the direct form, and otherwise the
// consecutive fragments of one contiguous group. A body that would fit the direct form
// is never fragmented, so each logical record has exactly one canonical encoding.
Result<std::vector<Bytes>, Error>
encode_receiver_journal_record(const ReceiverJournalRecord &record);

// Decode one physical version-two record's framing.
//
// `type` is the registry tag actually present, which lets the caller distinguish a
// direct record from a fragment of a logical group. The payload bytes are returned
// unparsed; the reader below assembles and validates them.
struct ReceiverPhysicalRecord {
  std::uint16_t type{};
  std::uint64_t owner_sequence{};
  Id record_id{};
  Bytes payload;
};
Decoded<ReceiverPhysicalRecord>
decode_receiver_physical_record(std::span<const std::uint8_t> bytes);

// Validate one receiver journal payload against its trusted closed schema.
//
// The frozen version-one validator is untouched: this function accepts only the three
// receiver identities and only canonical bytes, so a reserialized or noncanonical
// document is refused rather than normalized.
Result<bool, Error> validate_receiver_journal_json(ReceiverSchemaKind schema_kind,
                                                   std::span<const std::uint8_t> bytes);

// Scan a complete version-two receiver journal file and export its logical rows.
//
// Records are exported into the versioned `receiver_events` sidecar dataset, whose rows
// carry the run, the receiver effective hash, the producer, the owner sequence, the
// record identity, the record type, the schema identity and the exact validated payload
// object. The scan records a last verified byte offset; an incomplete fragment group or
// a corrupt tail yields a scan error at that offset rather than a row with missing
// fields.
JournalScan export_receiver_journal(std::span<const std::uint8_t> bytes);

} // namespace atlas::wire
