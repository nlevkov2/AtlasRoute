// ATJR version-two receiver journal framing, reassembly, validation and export.
//
// Purpose and responsibilities
//   Implement the version-two header and record envelope, the direct and fragmented
//   logical encodings, the trusted payload validation, and the `receiver_events`
//   sidecar export.
//
// Role in the architecture
//   A sibling of the version-one codec, not a change to it. Every byte the version-one
//   encoder produces and every dataset it exports is untouched, which is what lets the
//   existing golden fixtures keep decoding and exporting identically.
//
// Ownership and assumptions
//   * Every size check precedes its allocation: the declared total length, the payload
//     length, the JSON length and the fragment count are all compared against their
//     bounds before any buffer is grown.
//   * The CRC32C parameters are the version-one function's, so the two versions cannot
//     disagree about a record's integrity.
//   * Reassembly refuses a changed group identity, a changed count, a changed whole
//     hash, a changed logical type, an out-of-order index, a duplicate index and an
//     interleaved group. None of those can produce a partial exported row.
#include <algorithm>
#include <atlas/wire/receiver_journal.hpp>
#include <map>
#include <set>
#include <utility>

namespace atlas::wire {
namespace {

// Append one fixed-width integer in explicit little-endian order.
template <class T> void put(Bytes &out, T value) {
  const auto unsigned_value = static_cast<std::uint64_t>(value);
  for (std::size_t i = 0; i < sizeof(T); ++i)
    out.push_back(static_cast<std::uint8_t>(unsigned_value >> (8 * i)));
}

// Read one fixed-width unsigned integer in explicit little-endian order.
std::uint64_t get(std::span<const std::uint8_t> bytes, std::size_t offset, std::size_t width) {
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i)
    value |= static_cast<std::uint64_t>(bytes[offset + i]) << (8 * i);
  return value;
}

// Return whether an identity or hash is a registered nonzero value.
template <std::size_t N> bool nonzero(const std::array<std::uint8_t, N> &value) {
  return std::any_of(value.begin(), value.end(), [](auto byte) { return byte != 0; });
}

// Frame one physical version-two record around an already built payload.
//
// The layout is version one's, with `record_version` two: total length, version, type,
// owner sequence, record identity, payload length, payload, then the CRC32C over every
// preceding byte of the record.
Result<Bytes, Error> frame(std::uint16_t type, std::uint64_t owner_sequence, const Id &record_id,
                           const Bytes &payload) {
  if (owner_sequence == 0 || !nonzero(record_id))
    return Result<Bytes, Error>::failure(Error::domain);
  const auto total = kReceiverRecordOverhead + payload.size();
  if (total > kReceiverRecordCeiling)
    return Result<Bytes, Error>::failure(Error::length);
  Bytes out;
  out.reserve(total);
  put(out, static_cast<std::uint32_t>(total));
  put(out, kReceiverRecordVersion);
  put(out, type);
  put(out, owner_sequence);
  out.insert(out.end(), record_id.begin(), record_id.end());
  put(out, static_cast<std::uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  // The CRC covers every preceding byte of this record, exactly as version one does.
  put(out, crc32c(out));
  return out;
}

// Build the logical body of a receiver record: the schema identity, the JSON length and
// the canonical JSON bytes.
Bytes logical_body(ReceiverSchemaKind schema_kind, const Bytes &json) {
  Bytes body;
  body.reserve(6 + json.size());
  put(body, static_cast<std::uint16_t>(schema_kind));
  put(body, static_cast<std::uint32_t>(json.size()));
  body.insert(body.end(), json.begin(), json.end());
  return body;
}

} // namespace

// Return the one schema identity a record tag may carry.
std::optional<ReceiverSchemaKind> receiver_schema_for(ReceiverRecordType type) noexcept {
  switch (type) {
  case ReceiverRecordType::receiver_input:
    return ReceiverSchemaKind::receiver_input;
  case ReceiverRecordType::receiver_selection:
    return ReceiverSchemaKind::receiver_selection;
  case ReceiverRecordType::receiver_outcome:
    return ReceiverSchemaKind::receiver_outcome;
  }
  return std::nullopt;
}

// Return the stable registry spelling of a record tag.
const char *receiver_record_name(ReceiverRecordType type) noexcept {
  switch (type) {
  case ReceiverRecordType::receiver_input:
    return "ReceiverInput";
  case ReceiverRecordType::receiver_selection:
    return "ReceiverSelection";
  case ReceiverRecordType::receiver_outcome:
    return "ReceiverOutcome";
  }
  return "ReceiverUnknown";
}

// Encode the exact 92-byte version-two header.
Result<Bytes, Error> encode(const ReceiverJournalHeader &header) {
  if (header.producer_id == 0 || !nonzero(header.run_id) || !nonzero(header.host_id) ||
      !nonzero(header.boot_id) || !nonzero(header.config_hash))
    return Result<Bytes, Error>::failure(Error::domain);
  Bytes out;
  out.reserve(kReceiverHeaderBytes);
  const std::array<std::uint8_t, 4> magic{'A', 'T', 'J', 'R'};
  out.insert(out.end(), magic.begin(), magic.end());
  put(out, kReceiverFileVersion);
  put(out, kReceiverFileKind);
  out.insert(out.end(), header.run_id.begin(), header.run_id.end());
  out.insert(out.end(), header.host_id.begin(), header.host_id.end());
  out.insert(out.end(), header.boot_id.begin(), header.boot_id.end());
  put(out, header.producer_id);
  out.insert(out.end(), header.config_hash.begin(), header.config_hash.end());
  if (out.size() != kReceiverHeaderBytes)
    return Result<Bytes, Error>::failure(Error::length);
  return out;
}

// Decode and validate a version-two header.
Decoded<ReceiverJournalHeader> decode_receiver_journal_header(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kReceiverHeaderBytes)
    return {Error::need_more, 0, {}};
  const std::array<std::uint8_t, 4> magic{'A', 'T', 'J', 'R'};
  if (!std::equal(magic.begin(), magic.end(), bytes.begin()))
    return {Error::type, 0, {}};
  // The header version selects the record decoder, so a version-one file is refused
  // here rather than parsed with version-two expectations.
  if (get(bytes, 4, 2) != kReceiverFileVersion)
    return {Error::version, 0, {}};
  if (get(bytes, 6, 2) != kReceiverFileKind)
    return {Error::type, 0, {}};
  ReceiverJournalHeader header;
  std::copy_n(bytes.begin() + 8, header.run_id.size(), header.run_id.begin());
  std::copy_n(bytes.begin() + 24, header.host_id.size(), header.host_id.begin());
  std::copy_n(bytes.begin() + 40, header.boot_id.size(), header.boot_id.begin());
  header.producer_id = static_cast<std::uint32_t>(get(bytes, 56, 4));
  std::copy_n(bytes.begin() + 60, header.config_hash.size(), header.config_hash.begin());
  if (header.producer_id == 0 || !nonzero(header.run_id) || !nonzero(header.host_id) ||
      !nonzero(header.boot_id) || !nonzero(header.config_hash))
    return {Error::domain, 0, {}};
  return {Error::none, kReceiverHeaderBytes, header};
}

// Encode one logical record as its physical records, in write order.
Result<std::vector<Bytes>, Error>
encode_receiver_journal_record(const ReceiverJournalRecord &record) {
  using Failure = Result<std::vector<Bytes>, Error>;
  // The schema identity is fixed by the record tag; an unpaired combination is refused
  // rather than written.
  const auto expected = receiver_schema_for(record.type);
  if (!expected || *expected != record.schema_kind)
    return Failure::failure(Error::type);
  if (record.canonical_json.empty())
    return Failure::failure(Error::domain);
  const auto body = logical_body(record.schema_kind, record.canonical_json);
  if (body.size() > kReceiverLogicalBodyCeiling)
    return Failure::failure(Error::length);

  std::vector<Bytes> out;
  if (body.size() <= kReceiverDirectBodyCeiling) {
    // The direct form is the only canonical encoding for a body this size.
    auto framed = frame(static_cast<std::uint16_t>(record.type), record.owner_sequence,
                        record.record_id, body);
    if (!framed)
      return Failure::failure(framed.error());
    out.push_back(framed.value());
    return out;
  }
  // The whole-body hash covers the schema identity and the length prefix as well as the
  // JSON, so a fragment set cannot be reassembled into a different logical record.
  const auto whole = sha256({reinterpret_cast<const char *>(body.data()), body.size()}).bytes;
  const auto count = (body.size() + kReceiverFragmentWidth - 1) / kReceiverFragmentWidth;
  if (count == 0 || count > 1024)
    return Failure::failure(Error::capacity);
  for (std::size_t index = 0; index < count; ++index) {
    const auto begin = index * kReceiverFragmentWidth;
    const auto width = std::min(kReceiverFragmentWidth, body.size() - begin);
    Bytes payload;
    payload.reserve(58 + 4 + width);
    payload.insert(payload.end(), record.record_id.begin(), record.record_id.end());
    put(payload, kReceiverFragmentGroupVersion);
    put(payload, static_cast<std::uint16_t>(index));
    put(payload, static_cast<std::uint16_t>(count));
    put(payload, static_cast<std::uint16_t>(record.type));
    payload.insert(payload.end(), whole.begin(), whole.end());
    put(payload, static_cast<std::uint32_t>(width));
    payload.insert(payload.end(), body.begin() + static_cast<long>(begin),
                   body.begin() + static_cast<long>(begin + width));
    // The outer record identity equals the group identity and the owner sequence is
    // constant through the group, so a reader can bind the fragments without a second
    // ordering field.
    auto framed = frame(kReceiverFragmentType, record.owner_sequence, record.record_id, payload);
    if (!framed)
      return Failure::failure(framed.error());
    out.push_back(framed.value());
  }
  return out;
}

// Decode one physical version-two record's framing.
Decoded<ReceiverPhysicalRecord>
decode_receiver_physical_record(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < kReceiverRecordOverhead)
    return {Error::need_more, 0, {}};
  const auto total = get(bytes, 0, 4);
  // Bound the declared length before anything is read or allocated from it.
  if (total < kReceiverRecordOverhead || total > kReceiverRecordCeiling)
    return {Error::length, 0, {}};
  if (bytes.size() < total)
    return {Error::need_more, 0, {}};
  if (get(bytes, 4, 2) != kReceiverRecordVersion)
    return {Error::version, 0, {}};
  ReceiverPhysicalRecord record;
  record.type = static_cast<std::uint16_t>(get(bytes, 6, 2));
  record.owner_sequence = get(bytes, 8, 8);
  if (record.owner_sequence == 0)
    return {Error::domain, 0, {}};
  std::copy_n(bytes.begin() + 16, record.record_id.size(), record.record_id.begin());
  if (!nonzero(record.record_id))
    return {Error::domain, 0, {}};
  const auto payload_length = get(bytes, 32, 4);
  if (payload_length != total - kReceiverRecordOverhead)
    return {Error::length, 0, {}};
  const auto crc = static_cast<std::uint32_t>(get(bytes, total - 4, 4));
  if (crc != crc32c(bytes.first(total - 4)))
    return {Error::crc, 0, {}};
  record.payload.assign(bytes.begin() + 36, bytes.begin() + static_cast<long>(36 + payload_length));
  return {Error::none, static_cast<std::size_t>(total), std::move(record)};
}

// Validate one receiver journal payload against its trusted closed schema.
Result<bool, Error> validate_receiver_journal_json(ReceiverSchemaKind schema_kind,
                                                   std::span<const std::uint8_t> bytes) {
  const char *name = nullptr;
  switch (schema_kind) {
  case ReceiverSchemaKind::receiver_input:
    name = "mdjournal:ReceiverInput";
    break;
  case ReceiverSchemaKind::receiver_selection:
    name = "mdjournal:ReceiverSelection";
    break;
  case ReceiverSchemaKind::receiver_outcome:
    name = "mdjournal:ReceiverOutcome";
    break;
  }
  if (!name)
    return Result<bool, Error>::failure(Error::type);
  const std::string_view source(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  // The trusted payload registry lives beside the other compiled schema registries, so
  // this validator has exactly one source of trust and no local copy to drift from.
  auto checked = validate_shared_json(name, source);
  // Canonical bytes only: a reserialized or noncanonical document is refused rather
  // than normalized, so replay compares exactly what was written.
  if (!checked || checked.value() != source)
    return Result<bool, Error>::failure(Error::json);
  return true;
}

namespace {

// One accumulating fragment group.
struct FragmentGroup {
  Id record_id{};
  std::uint64_t owner_sequence = 0;
  std::uint16_t count = 0, logical_type = 0, next_index = 0;
  Hash whole{};
  Bytes body;
};

// Render one canonical `receiver_events` row.
//
// Numeric time and finance semantics stay strings exactly as the payload wrote them,
// because the row embeds the validated payload object verbatim.
std::string receiver_event_row(const ReceiverJournalHeader &header, std::uint32_t producer,
                               std::uint64_t owner_sequence, const Id &record_id,
                               std::uint16_t record_type, std::uint16_t schema_kind,
                               const Bytes &payload) {
  std::string out = "{";
  out += "\"owner_sequence\":\"" + std::to_string(owner_sequence) + "\"";
  out += ",\"payload\":";
  out.append(reinterpret_cast<const char *>(payload.data()), payload.size());
  out += ",\"producer_id\":" + std::to_string(producer);
  out += ",\"receiver_effective_hash\":\"" + hash_hex(ContentHash{header.config_hash}) + "\"";
  out += ",\"record_id\":\"" + id_hex(record_id) + "\"";
  out += ",\"record_type\":" + std::to_string(record_type);
  out += ",\"run_id\":\"" + id_hex(header.run_id) + "\"";
  out += ",\"schema_kind\":" + std::to_string(schema_kind);
  out += '}';
  return out;
}

} // namespace

// Scan a complete version-two receiver journal file and export its logical rows.
JournalScan export_receiver_journal(std::span<const std::uint8_t> bytes) {
  JournalScan scan;
  auto header = decode_receiver_journal_header(bytes);
  if (!header) {
    scan.error = header.error;
    scan.completeness = contracts::Completeness::incomplete;
    return scan;
  }
  scan.last_verified_offset = header.consumed;
  std::size_t cursor = header.consumed;
  std::optional<FragmentGroup> group;
  std::uint64_t previous_owner = 0;
  while (cursor < bytes.size()) {
    auto physical = decode_receiver_physical_record(bytes.subspan(cursor));
    if (!physical) {
      scan.error = physical.error;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    // Logical owner sequences strictly increase per producer file, except that the
    // physical fragments of one contiguous group repeat theirs.
    const bool continuing_group = group && group->owner_sequence == physical.frame->owner_sequence;
    if (!continuing_group && physical.frame->owner_sequence <= previous_owner) {
      scan.error = Error::domain;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }

    if (physical.frame->type == kReceiverFragmentType) {
      const auto &payload = physical.frame->payload;
      // 16 identity + 4 group version + 2 index + 2 count + 2 logical type + 32 hash +
      // 4 fragment length is the unchanged version-one field layout.
      if (payload.size() < 62) {
        scan.error = Error::length;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      Id group_id{};
      std::copy_n(payload.begin(), group_id.size(), group_id.begin());
      const auto group_version = static_cast<std::uint32_t>(get(payload, 16, 4));
      const auto index = static_cast<std::uint16_t>(get(payload, 20, 2));
      const auto count = static_cast<std::uint16_t>(get(payload, 22, 2));
      const auto logical_type = static_cast<std::uint16_t>(get(payload, 24, 2));
      Hash whole{};
      std::copy_n(payload.begin() + 26, whole.size(), whole.begin());
      const auto width = static_cast<std::uint32_t>(get(payload, 58, 4));
      if (group_version != kReceiverFragmentGroupVersion || count == 0 || count > 1024 ||
          index >= count || width == 0 || width > kReceiverFragmentWidth ||
          payload.size() != 62 + width || group_id != physical.frame->record_id) {
        scan.error = Error::domain;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      // Only the three receiver tags may be a logical type in a version-two file; the
      // version-one logical type of one is not admitted here.
      if (!receiver_schema_for(static_cast<ReceiverRecordType>(logical_type))) {
        scan.error = Error::type;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      if (!group) {
        if (index != 0) {
          // A group must start at index zero: a suffix is never usable.
          scan.error = Error::domain;
          scan.completeness = contracts::Completeness::incomplete;
          return scan;
        }
        FragmentGroup fresh;
        fresh.record_id = group_id;
        fresh.owner_sequence = physical.frame->owner_sequence;
        fresh.count = count;
        fresh.logical_type = logical_type;
        fresh.whole = whole;
        group = std::move(fresh);
      }
      // Changed metadata, an out-of-order index, a duplicate index or an interleaved
      // group all fail the logical record rather than producing a partial row.
      if (group->record_id != group_id || group->count != count ||
          group->logical_type != logical_type || group->whole != whole ||
          group->next_index != index || group->owner_sequence != physical.frame->owner_sequence) {
        scan.error = Error::integrity;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      group->body.insert(group->body.end(), payload.begin() + 62, payload.end());
      ++group->next_index;
      cursor += physical.consumed;
      // The verified offset deliberately does not advance inside a group. It names the
      // last offset from which a reader can resume on whole logical rows, and a group
      // that is still accumulating has produced none, so advancing here would point a
      // resuming reader into the middle of a record it cannot use.
      if (group->next_index != group->count)
        continue;
      // The group is complete: verify the whole-body hash before anything is parsed.
      if (sha256({reinterpret_cast<const char *>(group->body.data()), group->body.size()}).bytes !=
          group->whole) {
        scan.error = Error::integrity;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      // A body that would have fitted the direct form must not arrive fragmented, so
      // there is exactly one canonical encoding per record.
      if (group->body.size() <= kReceiverDirectBodyCeiling) {
        scan.error = Error::integrity;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      const auto assembled = std::move(*group);
      previous_owner = assembled.owner_sequence;
      group.reset();
      if (assembled.body.size() < 6) {
        scan.error = Error::length;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      const auto schema_kind = static_cast<std::uint16_t>(get(assembled.body, 0, 2));
      const auto json_length = static_cast<std::uint32_t>(get(assembled.body, 2, 4));
      if (assembled.body.size() != 6 + json_length) {
        scan.error = Error::length;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      const auto paired =
          receiver_schema_for(static_cast<ReceiverRecordType>(assembled.logical_type));
      if (!paired || static_cast<std::uint16_t>(*paired) != schema_kind) {
        scan.error = Error::type;
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      const Bytes json(assembled.body.begin() + 6, assembled.body.end());
      auto validated = validate_receiver_journal_json(*paired, json);
      if (!validated) {
        scan.error = validated.error();
        scan.completeness = contracts::Completeness::incomplete;
        return scan;
      }
      scan.rows.push_back(
          {"receiver_events",
           receiver_event_row(*header.frame, header.frame->producer_id, assembled.owner_sequence,
                              assembled.record_id, assembled.logical_type, schema_kind, json)});
      continue;
    }

    // A fragment group may not be interrupted by another record.
    if (group) {
      scan.error = Error::integrity;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    const auto type = static_cast<ReceiverRecordType>(physical.frame->type);
    const auto paired = receiver_schema_for(type);
    if (!paired) {
      // Only the three receiver tags, and the explicitly versioned reuse of the
      // version-one tags, are valid in a file-kind-three file. Everything else is
      // refused here and remains valid only in its original version-one file.
      scan.error = Error::type;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    const auto &payload = physical.frame->payload;
    if (payload.size() < 6) {
      scan.error = Error::length;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    const auto schema_kind = static_cast<std::uint16_t>(get(payload, 0, 2));
    const auto json_length = static_cast<std::uint32_t>(get(payload, 2, 4));
    // The body must consume the payload exactly; trailing bytes are a refusal.
    if (payload.size() != 6 + json_length || static_cast<std::uint16_t>(*paired) != schema_kind) {
      scan.error = payload.size() != 6 + json_length ? Error::length : Error::type;
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    const Bytes json(payload.begin() + 6, payload.end());
    auto validated = validate_receiver_journal_json(*paired, json);
    if (!validated) {
      scan.error = validated.error();
      scan.completeness = contracts::Completeness::incomplete;
      return scan;
    }
    scan.rows.push_back(
        {"receiver_events",
         receiver_event_row(*header.frame, header.frame->producer_id,
                            physical.frame->owner_sequence, physical.frame->record_id,
                            physical.frame->type, schema_kind, json)});
    previous_owner = physical.frame->owner_sequence;
    cursor += physical.consumed;
    scan.last_verified_offset = cursor;
  }
  if (group) {
    // An incomplete fragment group is a truncated tail, never a row.
    scan.error = Error::need_more;
    scan.completeness = contracts::Completeness::incomplete;
    return scan;
  }
  // A clean end of file is structurally complete; captured qualification still needs a
  // seal, which this scan does not assert.
  scan.error = Error::none;
  scan.completeness = contracts::Completeness::complete;
  return scan;
}

} // namespace atlas::wire
