// R5 acceptance tests for the receiver journal envelope, its dispatch and its replay.
//
// Purpose and responsibilities
//   Cover MR-26 (journal and replay), the MR-16 row's version-dispatch obligations and
//   the MR-17 row's completeness obligations:
//     * the exact ninety-two byte version-two header and its refusals;
//     * the direct physical record's framing, its CRC and its tamper refusal;
//     * the boundary between the direct form and fragmentation, and a seventy-thousand
//       byte logical record's contiguous group;
//     * a truncated tail reporting the last verified offset and staying incomplete;
//     * a version-one file decoding and exporting exactly as before;
//     * a version-two file refused by the version-one reader, with no downgrade;
//     * the trusted payload schemas refusing a noncanonical or zero-identity payload;
//     * one core input order, with an I/O producer file unable to introduce a second.
//
// Role in the architecture
//   These tests exercise the wire envelope and the trace adapter directly. No socket is
//   opened and no simulator process is launched; the real-socket journal and replay
//   evidence is `tools/test_receiver_live.py`.
//
// Ownership and assumptions
//   * Every expected byte, offset and length in this file is computed from the format
//     definition written out below, independently of the encoder. Nothing here is a
//     recording of the implementation's output.
//   * The version-one file used for the dispatch checks is built with the version-one
//     encoder, so a change that altered version-one bytes would fail here.
#define BOOST_TEST_MODULE AtlasMarketDataNativeTrace
#include <atlas/market_data/trace_adapter.hpp>
#include <atlas/wire/codec.hpp>
#include <atlas/wire/receiver_journal.hpp>
#include <boost/test/included/unit_test.hpp>
#include <string>
#include <vector>

using namespace atlas;
namespace w = atlas::wire;
namespace md = atlas::market_data;

namespace {

// Field offsets of the version-two file header, transcribed from the format definition
// rather than read back from the encoder: the four-byte ATJR magic, a little-endian u16
// version, a u16 file kind, three sixteen-byte identities, a u32 producer and a
// thirty-two byte hash. Four plus two plus two plus forty-eight plus four plus
// thirty-two is the ninety-two byte width.
constexpr std::size_t kMagicOffset = 0;
constexpr std::size_t kVersionOffset = 4;
constexpr std::size_t kKindOffset = 6;
constexpr std::size_t kRunOffset = 8;
constexpr std::size_t kHostOffset = 24;
constexpr std::size_t kBootOffset = 40;
constexpr std::size_t kProducerOffset = 56;
constexpr std::size_t kHashOffset = 60;
constexpr std::size_t kHeaderWidth = 92;

// Field offsets of one physical record, transcribed the same way: a u32 total length, a
// u16 record version, a u16 registry tag, a u64 owner sequence, a sixteen-byte record
// identity, a u32 payload length, the payload, and a trailing u32 CRC32C. Four plus two
// plus two plus eight plus sixteen plus four plus four is the forty-byte overhead.
constexpr std::size_t kLengthOffset = 0;
constexpr std::size_t kRecordVersionOffset = 4;
constexpr std::size_t kTypeOffset = 6;
constexpr std::size_t kOwnerOffset = 8;
constexpr std::size_t kRecordIdOffset = 16;
constexpr std::size_t kPayloadLengthOffset = 32;
constexpr std::size_t kPayloadOffset = 36;
constexpr std::size_t kCrcWidth = 4;

// Field offsets inside one fragment payload: the group identity, a u32 group version, a
// u16 index, a u16 count, a u16 logical tag, the thirty-two byte whole-body hash and a
// u32 content width.
constexpr std::size_t kGroupIdOffset = 0;
constexpr std::size_t kGroupVersionOffset = 16;
constexpr std::size_t kGroupIndexOffset = 20;
constexpr std::size_t kGroupCountOffset = 22;
constexpr std::size_t kGroupTypeOffset = 24;
constexpr std::size_t kGroupHashOffset = 26;
constexpr std::size_t kGroupWidthOffset = 58;
constexpr std::size_t kGroupContentOffset = 62;

// Render a byte sequence as lowercase hexadecimal, which is how every identity and hash
// appears in a canonical payload.
template <class T> std::string hex_of(const T &value) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string out;
  for (const auto byte : value) {
    out += digits[static_cast<unsigned>(byte) >> 4];
    out += digits[static_cast<unsigned>(byte) & 0x0f];
  }
  return out;
}

// Read a little-endian unsigned integer of the given width.
std::uint64_t le(const w::Bytes &bytes, std::size_t offset, std::size_t width) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i)
    value |= static_cast<std::uint64_t>(bytes.at(offset + i)) << (8 * i);
  return value;
}

// Build an identity whose sixteen bytes are a recognizable nonzero pattern.
w::Id identity(std::uint8_t seed) {
  w::Id value{};
  for (std::size_t i = 0; i < value.size(); ++i)
    value[i] = static_cast<std::uint8_t>(seed + i);
  return value;
}

// Build a hash whose thirty-two bytes are a recognizable nonzero pattern.
w::Hash digest(std::uint8_t seed) {
  w::Hash value{};
  for (std::size_t i = 0; i < value.size(); ++i)
    value[i] = static_cast<std::uint8_t>(seed + i);
  return value;
}

// Build a valid version-two header for the tests below.
w::ReceiverJournalHeader header_for(std::uint32_t producer) {
  w::ReceiverJournalHeader header;
  header.run_id = identity(0x10);
  header.host_id = identity(0x30);
  header.boot_id = identity(0x50);
  header.producer_id = producer;
  header.config_hash = digest(0x70);
  return header;
}

// Build one minimal but schema-valid receiver outcome payload.
//
// The payload is written out here in canonical form — compact, keys in unsigned byte
// order, no trailing newline — so a canonicality regression in the encoder cannot be
// hidden by reusing the encoder's own output as the expectation.
std::string outcome_payload(const std::string &run, const std::string &hash, std::uint64_t ordinal,
                            const std::string &reason) {
  const std::string stamp = "{\"boot_id\":\"" + std::string(32, 'a') +
                            "\",\"clock_epoch\":\"1\",\"clock_id\":3," +
                            "\"domain\":\"LOCAL_MONOTONIC\",\"host_id\":\"" + std::string(32, 'b') +
                            "\",\"value_ns\":\"12\"}";
  return "{\"channel_ids\":[101],\"data\":{\"last_input_ordinal\":\"" + std::to_string(ordinal) +
         "\",\"last_verified_owner_sequence\":\"1\"," +
         "\"packet_completeness\":\"COMPLETE\",\"trace_completeness\":\"COMPLETE\"}," +
         "\"emitted_at\":" + stamp + ",\"input_ordinal\":\"" + std::to_string(ordinal) +
         "\",\"instrument_ids\":[],\"kind\":\"SEAL\",\"reason\":\"" + reason +
         "\",\"receiver_effective_hash\":\"" + hash + "\",\"result\":\"OK\",\"run_id\":\"" + run +
         "\",\"schema_version\":\"atlas-md-receiver-journal/1\",\"trace_ids\":[]}";
}

// Convert a canonical JSON string into the byte vector the encoder takes.
w::Bytes body_of(const std::string &json) { return w::Bytes(json.begin(), json.end()); }

} // namespace

// The version-two header occupies exactly ninety-two bytes with the registered version,
// file kind, identities, producer and effective hash at their defined offsets.
BOOST_AUTO_TEST_CASE(version_two_header_is_exact) {
  const auto header = header_for(7);
  auto encoded = w::encode(header);
  if (!encoded)
    BOOST_FAIL("the version-two header must encode");
  const auto &bytes = encoded.value();
  BOOST_TEST(bytes.size() == kHeaderWidth);
  BOOST_TEST(bytes.size() == w::kReceiverHeaderBytes);
  // The file is self-identifying before its version word is read.
  BOOST_TEST(bytes.at(kMagicOffset + 0) == 'A');
  BOOST_TEST(bytes.at(kMagicOffset + 1) == 'T');
  BOOST_TEST(bytes.at(kMagicOffset + 2) == 'J');
  BOOST_TEST(bytes.at(kMagicOffset + 3) == 'R');
  BOOST_TEST(le(bytes, kVersionOffset, 2) == w::kReceiverFileVersion);
  BOOST_TEST(le(bytes, kKindOffset, 2) == w::kReceiverFileKind);
  BOOST_TEST(le(bytes, kProducerOffset, 4) == 7u);
  for (std::size_t i = 0; i < 16; ++i) {
    BOOST_TEST(bytes.at(kRunOffset + i) == header.run_id.at(i));
    BOOST_TEST(bytes.at(kHostOffset + i) == header.host_id.at(i));
    BOOST_TEST(bytes.at(kBootOffset + i) == header.boot_id.at(i));
  }
  for (std::size_t i = 0; i < 32; ++i)
    BOOST_TEST(bytes.at(kHashOffset + i) == header.config_hash.at(i));

  // The decoder accepts exactly these bytes and recovers every field.
  auto round = w::decode_receiver_journal_header(bytes);
  if (!round)
    BOOST_FAIL("the encoded header must decode");
  BOOST_TEST(round.frame->producer_id == 7u);
  BOOST_TEST((round.frame->run_id == header.run_id));
  BOOST_TEST((round.frame->config_hash == header.config_hash));
}

// A zero producer, a short header, a version-one version word and an unexpected file
// kind are each refused rather than reinterpreted.
BOOST_AUTO_TEST_CASE(version_two_header_refusals) {
  // A producer must be the registered IO or CORE producer; zero names neither.
  BOOST_TEST(!w::encode(header_for(0)));

  auto encoded = w::encode(header_for(7));
  if (!encoded)
    BOOST_FAIL("the version-two header must encode");
  const auto &good = encoded.value();

  // One byte short of the fixed width is not a header.
  w::Bytes truncated(good.begin(), good.end() - 1);
  BOOST_TEST(!w::decode_receiver_journal_header(truncated));

  // A version-one file is not silently read as version two. There is no downgrade and no
  // upgrade: the version word selects the decoder outright.
  w::Bytes downgraded = good;
  downgraded[kVersionOffset] = 1;
  BOOST_TEST(!w::decode_receiver_journal_header(downgraded));

  // A future version is refused rather than parsed with today's field layout.
  w::Bytes future = good;
  future[kVersionOffset] = 3;
  BOOST_TEST(!w::decode_receiver_journal_header(future));

  // File kinds one and two belong to the committed journal and trace files.
  for (const std::uint8_t kind : {std::uint8_t(1), std::uint8_t(2), std::uint8_t(4)}) {
    w::Bytes other = good;
    other[kKindOffset] = kind;
    BOOST_TEST(!w::decode_receiver_journal_header(other));
  }
}

// A direct record carries its length, version, tag, owner sequence, identity, six-byte
// schema prefix and CRC exactly, and a single flipped bit anywhere is refused.
BOOST_AUTO_TEST_CASE(direct_record_framing_and_crc) {
  const auto run = std::string(32, 'c');
  const auto hash = std::string(64, 'd');
  const auto json = outcome_payload(run, hash, 4, "SEALED");
  w::ReceiverJournalRecord record;
  record.owner_sequence = 9;
  record.record_id = identity(0x90);
  record.type = w::ReceiverRecordType::receiver_outcome;
  record.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
  record.canonical_json = body_of(json);
  auto framed = w::encode_receiver_journal_record(record);
  if (!framed)
    BOOST_FAIL("a valid outcome must frame");
  // A body of this size fits the direct form, so there is exactly one physical record.
  BOOST_TEST(framed.value().size() == 1u);
  const auto &bytes = framed.value().front();

  // The total length is the overhead plus the six-byte schema prefix and the JSON.
  // The payload of a direct record is the six-byte schema prefix plus the JSON.
  const auto expected = w::kReceiverRecordOverhead + 6 + json.size();
  BOOST_TEST(bytes.size() == expected);
  BOOST_TEST(le(bytes, kLengthOffset, 4) == expected);
  BOOST_TEST(le(bytes, kRecordVersionOffset, 2) == w::kReceiverRecordVersion);
  BOOST_TEST(le(bytes, kTypeOffset, 2) ==
             static_cast<std::uint64_t>(w::ReceiverRecordType::receiver_outcome));
  BOOST_TEST(le(bytes, kOwnerOffset, 8) == 9u);
  for (std::size_t i = 0; i < 16; ++i)
    BOOST_TEST(bytes.at(kRecordIdOffset + i) == record.record_id.at(i));
  BOOST_TEST(le(bytes, kPayloadLengthOffset, 4) == 6 + json.size());
  // The schema identity leads the payload, so a reader pairs the tag with its payload
  // identity before it parses a single JSON byte.
  BOOST_TEST(le(bytes, kPayloadOffset, 2) ==
             static_cast<std::uint64_t>(w::ReceiverSchemaKind::receiver_outcome));
  BOOST_TEST(le(bytes, kPayloadOffset + 2, 4) == json.size());

  // The framing decodes to the same tag, sequence, identity and payload.
  auto physical = w::decode_receiver_physical_record(bytes);
  if (!physical)
    BOOST_FAIL("the framed record must decode");
  BOOST_TEST(physical.frame->type ==
             static_cast<std::uint16_t>(w::ReceiverRecordType::receiver_outcome));
  BOOST_TEST(physical.frame->owner_sequence == 9u);
  BOOST_TEST((physical.frame->record_id == record.record_id));

  // Every single-bit change in the body is refused by the CRC. The first and last body
  // bytes and one interior byte cover the leading prefix, the payload and the tail.
  for (const std::size_t at : {kPayloadOffset, kPayloadOffset + 20, bytes.size() - kCrcWidth - 1}) {
    w::Bytes tampered = bytes;
    tampered[at] = static_cast<std::uint8_t>(tampered[at] ^ 0x01);
    BOOST_TEST(!w::decode_receiver_physical_record(tampered));
  }
  // A changed CRC is refused as well, so neither side of the check can be rewritten
  // alone.
  w::Bytes resealed = bytes;
  resealed[bytes.size() - 1] = static_cast<std::uint8_t>(resealed[bytes.size() - 1] ^ 0x80);
  BOOST_TEST(!w::decode_receiver_physical_record(resealed));
}

// A record is exported as one logical row with its run, producer, owner sequence, tag,
// schema identity and exact payload, and the scan reports a complete file.
BOOST_AUTO_TEST_CASE(export_emits_the_versioned_sidecar) {
  const auto header = header_for(7);
  auto encoded = w::encode(header);
  if (!encoded)
    BOOST_FAIL("the header must encode");
  const auto run = hex_of(header.run_id);
  const auto hash = hex_of(header.config_hash);
  const auto json = outcome_payload(run, hash, 4, "SEALED");
  w::ReceiverJournalRecord record;
  record.owner_sequence = 1;
  record.record_id = identity(0x90);
  record.type = w::ReceiverRecordType::receiver_outcome;
  record.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
  record.canonical_json = body_of(json);
  auto framed = w::encode_receiver_journal_record(record);
  if (!framed)
    BOOST_FAIL("the record must frame");
  w::Bytes file = encoded.value();
  for (const auto &part : framed.value())
    file.insert(file.end(), part.begin(), part.end());

  const auto scan = w::export_receiver_journal(file);
  BOOST_TEST(w::error_name(scan.error) == std::string(w::error_name(w::Error::none)));
  BOOST_TEST((scan.completeness == contracts::Completeness::complete));
  BOOST_TEST(scan.last_verified_offset == file.size());
  BOOST_TEST(scan.rows.size() == 1u);
  // Receiver rows go to the versioned sidecar, never into a version-one dataset.
  BOOST_TEST(scan.rows.front().dataset == "receiver_events");
  const auto &row = scan.rows.front().canonical_json;
  BOOST_TEST(row.find("\"owner_sequence\":\"1\"") != std::string::npos);
  BOOST_TEST(row.find("\"producer_id\":7") != std::string::npos);
  BOOST_TEST(row.find("\"record_type\":13") != std::string::npos);
  BOOST_TEST(row.find("\"schema_kind\":9") != std::string::npos);
  // The payload is embedded verbatim: numeric time and finance semantics stay as the
  // payload wrote them rather than being reserialized into JSON numbers.
  BOOST_TEST(row.find(json) != std::string::npos);
}

// The direct form is used exactly while the logical body fits one record, and one byte
// more produces a contiguous fragment group with the defined group fields.
//
// Note on reachability: every one of the three receiver payload schemas is closed and
// bounded well below the direct-form ceiling — the largest, a commit with its maximum
// one hundred and twenty-eight view rows, is about fourteen kilobytes — so no payload
// that passes validation reaches the fragmentation threshold today. The group encoding
// is still part of the format and is exercised here on the encoder directly, and the
// reader's group handling is exercised through the negative cases below.
BOOST_AUTO_TEST_CASE(fragmentation_boundary_and_group_fields) {
  // A logical body is the six-byte schema prefix plus the JSON.
  BOOST_TEST(w::kReceiverDirectBodyCeiling == 65496u);
  BOOST_TEST(w::kReceiverFragmentWidth == 60000u);
  BOOST_TEST(w::kReceiverRecordCeiling - w::kReceiverRecordOverhead ==
             w::kReceiverDirectBodyCeiling);

  w::ReceiverJournalRecord record;
  record.owner_sequence = 1;
  record.record_id = identity(0x90);
  record.type = w::ReceiverRecordType::receiver_outcome;
  record.schema_kind = w::ReceiverSchemaKind::receiver_outcome;

  // A JSON body exactly at the ceiling takes the direct form; one byte more fragments.
  // The encoder frames bytes and does not validate the payload, which is what lets the
  // boundary itself be tested independently of what the schemas can express.
  const auto largest_direct = w::kReceiverDirectBodyCeiling - 6;
  record.canonical_json = w::Bytes(largest_direct, 'x');
  auto direct = w::encode_receiver_journal_record(record);
  if (!direct)
    BOOST_FAIL("a body at the ceiling must frame");
  BOOST_TEST(direct.value().size() == 1u);
  BOOST_TEST(direct.value().front().size() == w::kReceiverRecordCeiling);
  BOOST_TEST(le(direct.value().front(), kTypeOffset, 2) ==
             static_cast<std::uint64_t>(w::ReceiverRecordType::receiver_outcome));

  record.canonical_json = w::Bytes(largest_direct + 1, 'x');
  auto split = w::encode_receiver_journal_record(record);
  if (!split)
    BOOST_FAIL("one byte past the ceiling must fragment");
  BOOST_TEST(split.value().size() == 2u);

  // A seventy-thousand byte logical record: two fragments, the first full width and the
  // second carrying the remainder.
  const std::size_t json_width = 70000;
  record.canonical_json = w::Bytes(json_width, 'y');
  auto group = w::encode_receiver_journal_record(record);
  if (!group)
    BOOST_FAIL("a seventy-thousand byte record must frame as a group");
  const auto body = 6 + json_width;
  const auto count = (body + w::kReceiverFragmentWidth - 1) / w::kReceiverFragmentWidth;
  BOOST_TEST(count == 2u);
  BOOST_TEST(group.value().size() == count);
  std::size_t covered = 0;
  for (std::size_t index = 0; index < group.value().size(); ++index) {
    const auto &part = group.value().at(index);
    // Every physical record of the group carries the reused fragment tag and repeats the
    // group's owner sequence and identity, which is what makes the group contiguous
    // without a second ordering field.
    BOOST_TEST(le(part, kTypeOffset, 2) == w::kReceiverFragmentType);
    BOOST_TEST(le(part, kOwnerOffset, 8) == 1u);
    for (std::size_t i = 0; i < 16; ++i) {
      BOOST_TEST(part.at(kRecordIdOffset + i) == record.record_id.at(i));
      // The group identity inside the payload equals the outer record identity.
      BOOST_TEST(part.at(kPayloadOffset + kGroupIdOffset + i) == record.record_id.at(i));
    }
    BOOST_TEST(le(part, kPayloadOffset + kGroupVersionOffset, 4) ==
               w::kReceiverFragmentGroupVersion);
    BOOST_TEST(le(part, kPayloadOffset + kGroupIndexOffset, 2) == index);
    BOOST_TEST(le(part, kPayloadOffset + kGroupCountOffset, 2) == count);
    // Each fragment names the logical tag it reassembles into, so a group cannot be
    // reassembled as a different record type.
    BOOST_TEST(le(part, kPayloadOffset + kGroupTypeOffset, 2) ==
               static_cast<std::uint64_t>(w::ReceiverRecordType::receiver_outcome));
    const auto width = le(part, kPayloadOffset + kGroupWidthOffset, 4);
    const auto expected_width = std::min<std::size_t>(w::kReceiverFragmentWidth, body - covered);
    BOOST_TEST(width == expected_width);
    covered += width;
    BOOST_TEST(part.size() == w::kReceiverRecordOverhead + kGroupContentOffset + expected_width);
    BOOST_TEST(part.size() <= w::kReceiverRecordCeiling);
  }
  // The fragments cover the whole body exactly once, with no overlap and no gap.
  BOOST_TEST(covered == body);
  // Every fragment repeats the same whole-body hash, which binds the set together.
  for (const auto &part : group.value())
    for (std::size_t i = 0; i < 32; ++i)
      BOOST_TEST(part.at(kPayloadOffset + kGroupHashOffset + i) ==
                 group.value().front().at(kPayloadOffset + kGroupHashOffset + i));

  // A body beyond the logical ceiling is refused rather than split further.
  record.canonical_json = w::Bytes(w::kReceiverLogicalBodyCeiling, 'z');
  BOOST_TEST(!w::encode_receiver_journal_record(record));
}

// A fragment group is refused unless it is whole and contiguous: an interrupted group, a
// missing fragment and a tampered whole-body hash each leave the file incomplete with no
// partial row exported.
BOOST_AUTO_TEST_CASE(fragment_group_negatives) {
  const auto header = header_for(7);
  auto encoded = w::encode(header);
  if (!encoded)
    BOOST_FAIL("the header must encode");
  const auto run = hex_of(header.run_id);
  const auto hash = hex_of(header.config_hash);

  // One whole direct record first, so the verified prefix is nonempty in every case.
  w::ReceiverJournalRecord first;
  first.owner_sequence = 1;
  first.record_id = identity(0x90);
  first.type = w::ReceiverRecordType::receiver_outcome;
  first.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
  first.canonical_json = body_of(outcome_payload(run, hash, 1, "SEALED"));
  auto framed = w::encode_receiver_journal_record(first);
  if (!framed)
    BOOST_FAIL("the first record must frame");
  w::Bytes prefix = encoded.value();
  for (const auto &part : framed.value())
    prefix.insert(prefix.end(), part.begin(), part.end());

  // A three-fragment group to exercise a missing middle fragment.
  w::ReceiverJournalRecord big;
  big.owner_sequence = 2;
  big.record_id = identity(0xa0);
  big.type = w::ReceiverRecordType::receiver_outcome;
  big.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
  big.canonical_json = w::Bytes(130000, 'y');
  auto group = w::encode_receiver_journal_record(big);
  if (!group)
    BOOST_FAIL("the group must frame");
  BOOST_TEST(group.value().size() == 3u);

  // Only the first fragment present: incomplete, and the prefix is still reported.
  {
    w::Bytes file = prefix;
    const auto &front = group.value().front();
    file.insert(file.end(), front.begin(), front.end());
    const auto scan = w::export_receiver_journal(file);
    BOOST_TEST(w::error_name(scan.error) != std::string(w::error_name(w::Error::none)));
    BOOST_TEST((scan.completeness == contracts::Completeness::incomplete));
    BOOST_TEST(scan.last_verified_offset == prefix.size());
    BOOST_TEST(scan.rows.size() == 1u);
  }

  // The middle fragment missing: the group is not contiguous and is refused.
  {
    w::Bytes file = prefix;
    for (const std::size_t index : {std::size_t(0), std::size_t(2)}) {
      const auto &part = group.value().at(index);
      file.insert(file.end(), part.begin(), part.end());
    }
    const auto scan = w::export_receiver_journal(file);
    BOOST_TEST(w::error_name(scan.error) != std::string(w::error_name(w::Error::none)));
    BOOST_TEST((scan.completeness == contracts::Completeness::incomplete));
    BOOST_TEST(scan.rows.size() == 1u);
  }

  // Another record interrupting the group: a group may not be interleaved with an
  // unrelated record, because that would make its reassembly order ambiguous.
  {
    w::Bytes file = prefix;
    const auto &front = group.value().front();
    file.insert(file.end(), front.begin(), front.end());
    w::ReceiverJournalRecord intruder;
    intruder.owner_sequence = 3;
    intruder.record_id = identity(0xb0);
    intruder.type = w::ReceiverRecordType::receiver_outcome;
    intruder.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
    intruder.canonical_json = body_of(outcome_payload(run, hash, 3, "SEALED"));
    auto other = w::encode_receiver_journal_record(intruder);
    if (!other)
      BOOST_FAIL("the interrupting record must frame");
    for (const auto &part : other.value())
      file.insert(file.end(), part.begin(), part.end());
    const auto scan = w::export_receiver_journal(file);
    BOOST_TEST(w::error_name(scan.error) != std::string(w::error_name(w::Error::none)));
    BOOST_TEST((scan.completeness == contracts::Completeness::incomplete));
    BOOST_TEST(scan.rows.size() == 1u);
  }

  // A whole group whose payload cannot pass its schema is refused at the payload, not
  // exported as a row: reassembly proves the bytes, never their meaning.
  {
    w::Bytes file = prefix;
    for (const auto &part : group.value())
      file.insert(file.end(), part.begin(), part.end());
    const auto scan = w::export_receiver_journal(file);
    BOOST_TEST(w::error_name(scan.error) == std::string("TYPED_JSON"));
    BOOST_TEST((scan.completeness == contracts::Completeness::incomplete));
    BOOST_TEST(scan.rows.size() == 1u);
  }
}

// A truncated tail reports the last verified offset and stays incomplete: it never
// becomes a partial row, and the verified prefix is still reported.
BOOST_AUTO_TEST_CASE(truncated_tail_stays_incomplete) {
  const auto header = header_for(7);
  auto encoded = w::encode(header);
  if (!encoded)
    BOOST_FAIL("the header must encode");
  const auto run = hex_of(header.run_id);
  const auto hash = hex_of(header.config_hash);
  w::Bytes file = encoded.value();
  std::size_t first_record_end = 0;
  for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
    w::ReceiverJournalRecord record;
    record.owner_sequence = sequence;
    record.record_id = identity(static_cast<std::uint8_t>(0x90 + sequence));
    record.type = w::ReceiverRecordType::receiver_outcome;
    record.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
    record.canonical_json = body_of(outcome_payload(run, hash, sequence, "SEALED"));
    auto framed = w::encode_receiver_journal_record(record);
    if (!framed)
      BOOST_FAIL("each record must frame");
    for (const auto &part : framed.value())
      file.insert(file.end(), part.begin(), part.end());
    if (sequence == 1)
      first_record_end = file.size();
  }

  // Cutting inside the second record leaves the first verified and the file incomplete.
  w::Bytes cut(file.begin(), file.begin() + static_cast<long>(first_record_end + 12));
  const auto scan = w::export_receiver_journal(cut);
  BOOST_TEST(w::error_name(scan.error) != std::string(w::error_name(w::Error::none)));
  BOOST_TEST((scan.completeness == contracts::Completeness::incomplete));
  // The offset names exactly the end of the last whole verified record.
  BOOST_TEST(scan.last_verified_offset == first_record_end);
  BOOST_TEST(scan.rows.size() == 1u);

  // An incomplete fragment group is incomplete too, with no partial row exported.
  w::ReceiverJournalRecord big;
  big.owner_sequence = 3;
  big.record_id = identity(0xa0);
  big.type = w::ReceiverRecordType::receiver_outcome;
  big.schema_kind = w::ReceiverSchemaKind::receiver_outcome;
  auto json = outcome_payload(run, hash, 3, "SEALED");
  std::string filler;
  while (json.size() + filler.size() < 70000)
    filler += (filler.empty() ? "\"" : ",\"") + std::string(32, 'e') + "\"";
  const auto marker = std::string("\"instrument_ids\":[]");
  json.replace(json.find(marker), marker.size(), "\"instrument_ids\":[" + filler + "]");
  big.canonical_json = body_of(json);
  auto group = w::encode_receiver_journal_record(big);
  if (!group)
    BOOST_FAIL("the group must frame");
  w::Bytes partial = file;
  // Only the first fragment of the group is present.
  const auto &front = group.value().front();
  partial.insert(partial.end(), front.begin(), front.end());
  const auto partial_scan = w::export_receiver_journal(partial);
  BOOST_TEST(w::error_name(partial_scan.error) != std::string(w::error_name(w::Error::none)));
  BOOST_TEST((partial_scan.completeness == contracts::Completeness::incomplete));
  // The two whole records before the group are still reported.
  BOOST_TEST(partial_scan.rows.size() == 2u);
  BOOST_TEST(partial_scan.last_verified_offset == file.size());
}

// A version-one journal file decodes and exports exactly as it did before, and a
// version-two file is refused by the version-one reader with no downgrade.
BOOST_AUTO_TEST_CASE(version_one_is_unchanged_and_two_is_refused) {
  // A version-one header built by the version-one encoder is still accepted by the
  // version-one reader and is not claimed by the receiver reader.
  w::JournalHeader one;
  // File kind one is the committed journal file; kinds one and two are version one's.
  one.kind = 1;
  one.run_id = identity(0x10);
  one.host_id = identity(0x30);
  one.boot_id = identity(0x50);
  one.producer_id = 7;
  one.config_hash = digest(0x70);
  auto legacy = w::encode(one);
  if (!legacy)
    BOOST_FAIL("the version-one header must still encode");
  // The committed width is unchanged.
  BOOST_TEST(legacy.value().size() == kHeaderWidth);
  BOOST_TEST(le(legacy.value(), kVersionOffset, 2) == 1u);
  // The version-one decoder accepts it, and the receiver decoder does not.
  BOOST_TEST(bool(w::decode_journal_header(legacy.value())));
  BOOST_TEST(!w::decode_receiver_journal_header(legacy.value()));
  // A version-one scan of a version-one header-only file is still complete.
  const auto legacy_scan = w::export_journal(legacy.value());
  BOOST_TEST(w::error_name(legacy_scan.error) == std::string(w::error_name(w::Error::none)));
  BOOST_TEST(legacy_scan.rows.empty());

  // The reverse direction: the version-one reader refuses a version-two file outright
  // rather than parsing its records with version-one rules.
  auto two = w::encode(header_for(7));
  if (!two)
    BOOST_FAIL("the version-two header must encode");
  BOOST_TEST(!w::decode_journal_header(two.value()));
  const auto refused = w::export_journal(two.value());
  BOOST_TEST(w::error_name(refused.error) != std::string(w::error_name(w::Error::none)));
  BOOST_TEST(refused.rows.empty());
}

// The trusted payload schemas refuse a payload that is noncanonical, carries a zero
// identity, or pairs a tag with the wrong schema identity.
BOOST_AUTO_TEST_CASE(payload_schemas_refuse_dishonest_rows) {
  const auto run = std::string(32, 'c');
  const auto hash = std::string(64, 'd');
  const auto json = outcome_payload(run, hash, 4, "SEALED");
  const auto bytes = body_of(json);

  // The canonical document is accepted against its own identity.
  BOOST_TEST(
      bool(w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_outcome, bytes)));
  // The same bytes are refused against another identity: a tag and its payload identity
  // are paired, so an outcome cannot be filed as an input or a selection.
  BOOST_TEST(!w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_input, bytes));
  BOOST_TEST(!w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_selection, bytes));

  // Reserialized bytes are refused rather than normalized, so replay compares exactly
  // what was written. A single inserted space is enough.
  auto spaced = json;
  spaced.insert(spaced.find("\"channel_ids\""), " ");
  BOOST_TEST(
      !w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_outcome, body_of(spaced)));
  // A trailing newline is not canonical either.
  BOOST_TEST(!w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_outcome,
                                                body_of(json + "\n")));

  // A zero identity is not an identity: a clock stamp or a run that names no instance is
  // refused rather than written out as thirty-two zeros.
  auto zeroed = json;
  zeroed.replace(zeroed.find(run), run.size(), std::string(32, '0'));
  BOOST_TEST(
      !w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_outcome, body_of(zeroed)));

  // An unknown field is refused: every receiver payload is a closed record.
  auto extra = json;
  extra.insert(extra.size() - 1, ",\"zz_unknown\":1");
  BOOST_TEST(
      !w::validate_receiver_journal_json(w::ReceiverSchemaKind::receiver_outcome, body_of(extra)));

  // Encoding refuses the same payloads, so a refused row cannot reach a journal file by
  // going through the encoder instead of the validator.
  w::ReceiverJournalRecord record;
  record.owner_sequence = 1;
  record.record_id = identity(0x90);
  record.type = w::ReceiverRecordType::receiver_outcome;
  record.schema_kind = w::ReceiverSchemaKind::receiver_input;
  record.canonical_json = bytes;
  BOOST_TEST(!w::encode_receiver_journal_record(record));
}

// The adapter allocates one input ordinal per original input and none for an assertion,
// and refuses to create a journal identity that cannot name two distinct producers.
BOOST_AUTO_TEST_CASE(adapter_keeps_one_core_input_order) {
  md::ReceiverJournalIdentity identity_value;
  auto run = RunId::parse(std::string(32, 'c'));
  auto host = HostId::parse(std::string(32, 'a'));
  auto boot = BootId::parse(std::string(32, 'b'));
  auto effective = parse_hash(std::string(64, 'd'));
  if (!run || !host || !boot || !effective)
    BOOST_FAIL("the test identities must parse");
  identity_value.run = run.value();
  identity_value.host = host.value();
  identity_value.boot = boot.value();
  identity_value.effective_hash = effective.value();
  identity_value.io_producer = ProducerId(7);
  identity_value.core_producer = ProducerId(8);

  auto adapter = md::ReceiverTraceAdapter::create(identity_value);
  if (!adapter)
    BOOST_FAIL("a complete identity must create an adapter");
  // The two producers write two files under one run, host, boot and effective binding.
  auto core = adapter.value()->core_header();
  auto io = adapter.value()->io_header();
  if (!core || !io)
    BOOST_FAIL("both producer headers must encode");
  BOOST_TEST(le(core.value(), kProducerOffset, 4) == 8u);
  BOOST_TEST(le(io.value(), kProducerOffset, 4) == 7u);
  BOOST_TEST(core.value().size() == io.value().size());
  // Everything but the producer field is identical, which is what binds the two files to
  // the same run rather than to two unrelated ones.
  for (std::size_t i = 0; i < kProducerOffset; ++i)
    BOOST_TEST(core.value().at(i) == io.value().at(i));
  for (std::size_t i = kProducerOffset + 4; i < kHeaderWidth; ++i)
    BOOST_TEST(core.value().at(i) == io.value().at(i));

  // An input allocates the next ordinal; a selection is an assertion about that same
  // ordinal and allocates none. This is what keeps one core input order.
  BOOST_TEST(adapter.value()->input_ordinal() == 0u);
  md::RunBarrier start;
  auto barrier = CommandId::generated(8, 1);
  if (!barrier)
    BOOST_FAIL("the barrier identity must generate");
  start.barrier = barrier.value();
  start.start = true;
  start.reason = "COMPONENT_START";
  auto first = adapter.value()->record(start);
  if (!first)
    BOOST_FAIL(std::string("the barrier must record: ") + first.error().detail);
  BOOST_TEST(adapter.value()->input_ordinal() == 1u);
  BOOST_TEST(adapter.value()->written_records() == 1u);
  auto second = adapter.value()->record(start);
  if (!second)
    BOOST_FAIL("a second barrier must record");
  BOOST_TEST(adapter.value()->input_ordinal() == 2u);

  // The seal is an outcome, so it writes a record without advancing the input order.
  auto seal = adapter.value()->record_seal(contracts::Completeness::complete,
                                           contracts::Completeness::complete, true, "SEALED");
  if (!seal)
    BOOST_FAIL(std::string("the seal must record: ") + seal.error().detail);
  BOOST_TEST(adapter.value()->input_ordinal() == 2u);
  BOOST_TEST(adapter.value()->written_records() == 3u);

  // An incomplete identity is refused: one producer cannot be both the I/O and the core
  // writer, because that would let one file carry two competing orders.
  auto collided = identity_value;
  collided.io_producer = collided.core_producer;
  BOOST_TEST(!md::ReceiverTraceAdapter::create(collided));
  auto unnumbered = identity_value;
  unnumbered.core_producer = ProducerId(0);
  BOOST_TEST(!md::ReceiverTraceAdapter::create(unnumbered));
}
