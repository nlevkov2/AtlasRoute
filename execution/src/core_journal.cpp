// Proposed atlas-core-journal/1 (ATJR file version 3, file kind 4) codec, in-memory
// writer and verifying reader (core-oms spec §12.1).
//
// Purpose: serialize every admitted CoreInput and its CoreDecision in core application
// order so replay can rebuild state through the identical reducers. The physical
// envelope deliberately reuses the version-one/receiver conventions (checked 40-byte
// record overhead, 65,536-byte physical ceiling, CRC32C over every preceding byte,
// 60,000-byte fragments of one contiguous group under tag 10 with a whole-body SHA-256)
// so only the file version, kind, tags and schema identities are new. These numbers are
// proposed reservations, not released registry facts.
// Ownership: engine/core (registry reservation pending shared/API-data owners).
// Thread/role: pure encode/decode; MemoryJournal is owned by one writer.
// Failure: the reader returns only whole verified logical records; a truncated, corrupt
// or interrupted group stops at the last verified record with INCOMPLETE.
#include "archive_types.hpp"
#include <algorithm>
#include <atlas/execution/core_journal.hpp>

namespace atlas::execution {
namespace {
constexpr std::size_t kOverhead = 40, kCeiling = 65536, kDirect = kCeiling - kOverhead;
constexpr std::size_t kFragmentWidth = 60000, kFragmentHeader = 62;
constexpr std::uint16_t kFragmentTag = 10;
constexpr std::uint32_t kFragmentGroupVersion = 1;
// Proposed registered CORE producer identity for the header.
constexpr std::uint32_t kCoreProducer = 2;

// Append an unsigned little-endian integer.
void put(wire::Bytes &out, std::uint64_t value, unsigned width) {
  for (unsigned i = 0; i < width; ++i)
    out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}
// Read an unsigned little-endian integer at an offset already bounds-checked by caller.
std::uint64_t get(std::span<const std::uint8_t> bytes, std::size_t at, unsigned width) {
  std::uint64_t value = 0;
  for (unsigned i = 0; i < width; ++i)
    value |= std::uint64_t{bytes[at + i]} << (8 * i);
  return value;
}
// True when any byte is nonzero.
template <class A> bool nonzero(const A &bytes) {
  return std::any_of(bytes.begin(), bytes.end(), [](std::uint8_t b) { return b != 0; });
}
// Frame one physical record: len | version | tag | seq | id | payload len | payload | crc.
wire::Bytes frame(std::uint16_t tag, std::uint64_t sequence, const wire::Id &id,
                  std::span<const std::uint8_t> payload) {
  wire::Bytes out;
  out.reserve(kOverhead + payload.size());
  put(out, kOverhead + payload.size(), 4);
  put(out, kCoreJournalVersion, 2);
  put(out, tag, 2);
  put(out, sequence, 8);
  out.insert(out.end(), id.begin(), id.end());
  put(out, payload.size(), 4);
  out.insert(out.end(), payload.begin(), payload.end());
  put(out, wire::crc32c(out), 4);
  return out;
}
// Schema identity a logical tag must carry.
std::optional<std::uint16_t> schema_for(std::uint16_t tag) {
  if (tag == kTagCoreInput)
    return kSchemaCoreInput;
  if (tag == kTagCoreDecision)
    return kSchemaCoreDecision;
  return std::nullopt; // tag 16 CoreCheckpoint is reserved and not yet written/read
}
// Sha256 of a byte run.
ContentHash hash_of(std::span<const std::uint8_t> bytes) {
  return sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
}
} // namespace

// Encode one input through the canonical closed archive.
Result<wire::Bytes, std::string> encode_input(const CoreInput &input) {
  if (!input.id.valid())
    return Result<wire::Bytes, std::string>::failure("INPUT_ID");
  return archive::encode(input);
}
// Decode one input; trailing bytes, unknown variants or invalid values refuse.
Result<CoreInput, std::string> decode_input(std::span<const std::uint8_t> bytes) {
  auto decoded = archive::decode<CoreInput>(bytes);
  if (!decoded || !decoded->id.valid())
    return Result<CoreInput, std::string>::failure("INPUT_DECODE");
  return std::move(*decoded);
}
// Encode one decision record.
Result<wire::Bytes, std::string> encode_decision(const CoreDecision &decision) {
  return archive::encode(decision);
}
// Decode one decision record.
Result<CoreDecision, std::string> decode_decision(std::span<const std::uint8_t> bytes) {
  auto decoded = archive::decode<CoreDecision>(bytes);
  if (!decoded)
    return Result<CoreDecision, std::string>::failure("DECISION_DECODE");
  return std::move(*decoded);
}

// Write the 92-byte header: magic, version 3, kind 4, run/host/boot, producer, config.
MemoryJournal::MemoryJournal(const RunId &run, const HostId &host, const BootId &boot,
                             ContentHash config) {
  const char magic[4] = {'A', 'T', 'J', 'R'};
  bytes_.insert(bytes_.end(), magic, magic + 4);
  put(bytes_, kCoreJournalVersion, 2);
  put(bytes_, kCoreJournalKind, 2);
  auto r = run.bytes(), h = host.bytes(), b = boot.bytes();
  bytes_.insert(bytes_.end(), r.begin(), r.end());
  bytes_.insert(bytes_.end(), h.begin(), h.end());
  bytes_.insert(bytes_.end(), b.begin(), b.end());
  put(bytes_, kCoreProducer, 4);
  bytes_.insert(bytes_.end(), config.bytes.begin(), config.bytes.end());
}

// Record an admitted input at its admission sequence.
bool MemoryJournal::input(std::uint64_t admission, const CoreInput &input) {
  auto payload = encode_input(input);
  if (!payload)
    return false;
  return append(kTagCoreInput, kSchemaCoreInput, admission, payload.value());
}
// Record a decision at its admission sequence (paired with its input record).
bool MemoryJournal::decision(const CoreDecision &decision) {
  auto payload = encode_decision(decision);
  if (!payload)
    return false;
  return append(kTagCoreDecision, kSchemaCoreDecision, decision.admission, payload.value());
}

// Append the direct record when the logical body fits, else one contiguous group.
bool MemoryJournal::append(std::uint16_t tag, std::uint16_t schema, std::uint64_t sequence,
                           const wire::Bytes &payload) {
  if (sequence == 0)
    return false;
  wire::Bytes body;
  put(body, schema, 2);
  put(body, payload.size(), 4);
  body.insert(body.end(), payload.begin(), payload.end());
  if (body.size() > kMaxJournalRecordBytes)
    return false;
  // Record identity: tag-distinguished nonzero id derived from the sequence, so the
  // input and decision records of one admission never share an identity.
  wire::Id id{};
  for (unsigned i = 0; i < 8; ++i)
    id[i] = static_cast<std::uint8_t>(sequence >> (8 * i));
  id[8] = static_cast<std::uint8_t>(tag);
  id[15] = 0xC0;
  if (body.size() <= kDirect) {
    auto record = frame(tag, sequence, id, body);
    bytes_.insert(bytes_.end(), record.begin(), record.end());
    return true;
  }
  auto whole = hash_of(body);
  auto count = (body.size() + kFragmentWidth - 1) / kFragmentWidth;
  if (count > 1024)
    return false;
  for (std::size_t index = 0; index < count; ++index) {
    auto begin = index * kFragmentWidth;
    auto width = std::min(kFragmentWidth, body.size() - begin);
    wire::Bytes fragment;
    fragment.insert(fragment.end(), id.begin(), id.end());
    put(fragment, kFragmentGroupVersion, 4);
    put(fragment, index, 2);
    put(fragment, count, 2);
    put(fragment, tag, 2);
    fragment.insert(fragment.end(), whole.bytes.begin(), whole.bytes.end());
    put(fragment, width, 4);
    fragment.insert(fragment.end(), body.begin() + static_cast<long>(begin),
                    body.begin() + static_cast<long>(begin + width));
    auto record = frame(kFragmentTag, sequence, id, fragment);
    bytes_.insert(bytes_.end(), record.begin(), record.end());
  }
  return true;
}

// Verify the header and every record; return only whole verified logical records.
JournalRead read_journal(std::span<const std::uint8_t> bytes) {
  JournalRead read;
  read.status = JournalStatus::incomplete;
  if (bytes.size() < kCoreJournalHeaderBytes) {
    read.reason = "HEADER_TRUNCATED";
    return read;
  }
  if (!std::equal(bytes.begin(), bytes.begin() + 4, "ATJR")) {
    read.status = JournalStatus::unsupported;
    read.reason = "MAGIC";
    return read;
  }
  // Header version selects the decoder; ATJR v1/v2 files are refused, never reread.
  if (get(bytes, 4, 2) != kCoreJournalVersion || get(bytes, 6, 2) != kCoreJournalKind) {
    read.status = JournalStatus::unsupported;
    read.reason = "UNSUPPORTED_VERSION";
    return read;
  }
  wire::Id run{}, host{}, boot{};
  std::copy_n(bytes.begin() + 8, 16, run.begin());
  std::copy_n(bytes.begin() + 24, 16, host.begin());
  std::copy_n(bytes.begin() + 40, 16, boot.begin());
  std::copy_n(bytes.begin() + 60, 32, read.config.bytes.begin());
  auto parsed_run = RunId::parse(id_hex(run));
  auto parsed_host = HostId::parse(id_hex(host));
  auto parsed_boot = BootId::parse(id_hex(boot));
  if (!parsed_run || !parsed_host || !parsed_boot || get(bytes, 56, 4) == 0 ||
      !nonzero(read.config.bytes)) {
    read.status = JournalStatus::unsupported;
    read.reason = "HEADER_IDENTITY";
    return read;
  }
  read.run = parsed_run.value();
  read.host = parsed_host.value();
  read.boot = parsed_boot.value();
  std::size_t cursor = kCoreJournalHeaderBytes;
  read.last_verified_offset = cursor;
  struct Group {
    wire::Id id{};
    std::uint64_t sequence{};
    std::uint16_t count{}, next{}, tag{};
    ContentHash whole;
    wire::Bytes body;
  };
  std::optional<Group> group;
  std::uint64_t previous = 0;
  std::uint16_t previous_tag = 0;
  // Refuse at the first defect; everything before it stays verified.
  auto stop = [&](const char *reason) {
    read.reason = reason;
    return read;
  };
  while (cursor < bytes.size()) {
    auto rest = bytes.subspan(cursor);
    if (rest.size() < kOverhead)
      return stop("RECORD_TRUNCATED");
    auto total = get(rest, 0, 4);
    if (total < kOverhead || total > kCeiling)
      return stop("RECORD_LENGTH");
    if (rest.size() < total)
      return stop("RECORD_TRUNCATED");
    if (get(rest, 4, 2) != kCoreJournalVersion)
      return stop("RECORD_VERSION");
    if (static_cast<std::uint32_t>(get(rest, total - 4, 4)) != wire::crc32c(rest.first(total - 4)))
      return stop("RECORD_CRC");
    auto tag = static_cast<std::uint16_t>(get(rest, 6, 2));
    auto sequence = get(rest, 8, 8);
    wire::Id id{};
    std::copy_n(rest.begin() + 16, 16, id.begin());
    auto length = get(rest, 32, 4);
    if (length != total - kOverhead || sequence == 0 || !nonzero(id))
      return stop("RECORD_DOMAIN");
    auto payload = rest.subspan(36, length);
    cursor += total;
    std::uint16_t logical_tag = tag;
    wire::Bytes body;
    if (tag == kFragmentTag) {
      if (payload.size() < kFragmentHeader)
        return stop("FRAGMENT_LENGTH");
      wire::Id gid{};
      std::copy_n(payload.begin(), 16, gid.begin());
      auto version = get(payload, 16, 4);
      auto index = static_cast<std::uint16_t>(get(payload, 20, 2));
      auto count = static_cast<std::uint16_t>(get(payload, 22, 2));
      auto ltag = static_cast<std::uint16_t>(get(payload, 24, 2));
      ContentHash whole;
      std::copy_n(payload.begin() + 26, 32, whole.bytes.begin());
      auto width = get(payload, 58, 4);
      if (version != kFragmentGroupVersion || count == 0 || count > 1024 || index >= count ||
          width == 0 || width > kFragmentWidth || payload.size() != kFragmentHeader + width ||
          gid != id || !schema_for(ltag))
        return stop("FRAGMENT_DOMAIN");
      if (!group) {
        if (index != 0)
          return stop("FRAGMENT_SUFFIX");
        group = Group{gid, sequence, count, 0, ltag, whole, {}};
      }
      if (group->id != gid || group->count != count || group->tag != ltag ||
          group->whole != whole || group->next != index || group->sequence != sequence)
        return stop("FRAGMENT_INTEGRITY");
      group->body.insert(group->body.end(), payload.begin() + kFragmentHeader, payload.end());
      if (++group->next != group->count)
        continue; // the verified offset never points inside a group
      if (hash_of(group->body) != group->whole || group->body.size() <= kDirect)
        return stop("FRAGMENT_INTEGRITY");
      logical_tag = group->tag;
      body = std::move(group->body);
      group.reset();
    } else {
      if (group)
        return stop("GROUP_INTERRUPTED");
      body.assign(payload.begin(), payload.end());
    }
    auto schema = schema_for(logical_tag);
    if (!schema)
      return stop("UNKNOWN_TAG");
    if (body.size() < 6 || get(body, 0, 2) != *schema || get(body, 2, 4) != body.size() - 6)
      return stop("BODY_SCHEMA");
    std::span<const std::uint8_t> content(body.data() + 6, body.size() - 6);
    // Sequences strictly increase across inputs; a decision repeats its input's.
    if (logical_tag == kTagCoreInput) {
      if (sequence <= previous)
        return stop("SEQUENCE_ORDER");
      auto input = decode_input(content);
      if (!input)
        return stop("INPUT_DECODE");
      read.entries.push_back({sequence, std::move(input.value()), std::nullopt});
    } else {
      if (previous_tag != kTagCoreInput || sequence != previous || read.entries.empty())
        return stop("DECISION_UNPAIRED");
      auto decision = decode_decision(content);
      if (!decision || decision.value().admission != sequence ||
          decision.value().input != read.entries.back().input.id)
        return stop("DECISION_DECODE");
      read.entries.back().decision = std::move(decision.value());
    }
    previous = sequence;
    previous_tag = logical_tag;
    read.last_verified_offset = cursor;
    read.last_verified_sequence = sequence;
  }
  if (group)
    return stop("GROUP_TRUNCATED");
  // A trailing input without its decision is an incomplete cut, never complete.
  if (!read.entries.empty() && !read.entries.back().decision)
    return stop("DECISION_MISSING");
  read.status = JournalStatus::complete;
  return read;
}
} // namespace atlas::execution
