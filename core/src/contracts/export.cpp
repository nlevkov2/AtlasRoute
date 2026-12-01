// Cold binary-to-JSONL fixture exporter. Uses production framing/CRC validation,
// preserves exact numeric strings and explicit incomplete tails, and never invents
// packet evidence or unavailable clock measurements from application sequences.
#include <atlas/wire/export.hpp>
#include <nlohmann/json.hpp>
namespace atlas::wire {
namespace {
using Json = nlohmann::json;
// Keep large counters and financial coefficients exact in all exported datasets.
template <class T>
  requires std::is_integral_v<T>
Json project(T v) {
  if constexpr (std::is_same_v<T, bool>)
    return v;
  else if constexpr (sizeof(T) >= 8)
    return std::to_string(v);
  else
    return v;
}
// Serialize canonical identity bytes without UUID reinterpretation.
template <std::size_t N> Json project(const std::array<std::uint8_t, N> &v) {
  constexpr char hex[] = "0123456789abcdef";
  std::string out;
  out.reserve(2 * N);
  for (auto b : v) {
    out.push_back(hex[b >> 4]);
    out.push_back(hex[b & 15]);
  }
  return out;
}
// Exact rationals stay reduced numerator/denominator strings in whole units.
Json project(const Rational &v) {
  return Json{{"n", std::to_string(v.numerator())}, {"d", std::to_string(v.denominator())}};
}
// An absent observation is null, never a fabricated zero measurement.
template <class T> Json project(const std::optional<T> &v);
template <class T, std::size_t N> Json project(const List<T, N> &v);
// Text preserves normalized UTF-8; codec validation already rejects embedded NUL.
template <std::size_t N> Json project(const Text<N> &v) { return v.value; }
// Canonical typed JSON journal bytes export as typed data, never an opaque string.
template <std::size_t N> Json project(const Blob<N> &v) {
  return Json::parse(v.value.begin(), v.value.end());
}
#include "wire_json.inc"
// Explicit missing values support honest measurement datasets.
template <class T> Json project(const std::optional<T> &v) {
  return v ? project(*v) : Json(nullptr);
}
// Lists retain original semantic order, including allocated posting/view rows.
template <class T, std::size_t N> Json project(const List<T, N> &v) {
  Json out = Json::array();
  for (const auto &x : v.value)
    out.push_back(project(x));
  return out;
}
// Convert binary enum codes to the domain JSON names; the byte registry remains
// normative while analytics rows use readable values under the shared JSON schema.
void enum_name(Json &value, std::initializer_list<const char *> names) {
  if (!value.is_number_unsigned() && !value.is_number_integer())
    return;
  const auto code = value.get<std::size_t>();
  if (code > 0 && code <= names.size())
    value = *(names.begin() + static_cast<std::ptrdiff_t>(code - 1));
}
// Omit absent optional fields, retaining explicit nulls only for unavailable health
// counters. Preserve exact large integers/rationals already projected as strings.
void normalize_projection(Json &v) {
  if (v.is_array()) {
    for (auto &child : v)
      normalize_projection(child);
    return;
  }
  if (!v.is_object())
    return;
  for (auto it = v.begin(); it != v.end();) {
    if (it.value().is_null() && it.key() != "captured_length" && it.key() != "original_length" &&
        it.key() != "capture_drops")
      it = v.erase(it);
    else {
      normalize_projection(it.value());
      ++it;
    }
  }
  if (v.contains("clock_id") && v.contains("clock_epoch") && v.contains("domain"))
    enum_name(v["domain"],
              {"LOCAL_MONOTONIC", "UTC_REALTIME", "EXCHANGE_REPORTED", "VIRTUAL_LOGICAL"});
  if (v.contains("kind") && v.contains("id"))
    enum_name(v["kind"], {"EVENT", "VIEW", "COMMAND", "PARENT", "CHILD", "GRANT", "JOB",
                          "RESERVATION", "EXECUTION", "PACKET", "SPAN"});
  if (v.contains("source") && v.contains("destination")) {
    enum_name(v["kind"], {"CAUSES", "USES_VIEW", "AUTHORIZES", "DELIVERS", "POSTS", "OBSERVES",
                          "CORRECTION", "PUBLICATION"});
    enum_name(v["quality"], {"EXACT", "AGGREGATED", "INFERRED", "AMBIGUOUS", "UNMATCHED"});
  }
  if (v.contains("node_id") && v.contains("stage"))
    enum_name(v["outcome"], {"OK", "REJECTED", "UNSENT", "PARTIAL_POSSIBLY_SENT", "UNKNOWN",
                             "INVALIDATED", "SUPERSEDED", "FAILED", "WAITING"});
  if (v.contains("health_sequence")) {
    enum_name(v["state"], {"READY", "DEGRADED", "FAILED", "STOPPING"});
    enum_name(v["upload_state"], {"IDLE", "PENDING", "COMPLETE", "FAILED"});
    enum_name(v["clock_quality"], {"EXACT_LOCAL", "MAPPED", "UNAVAILABLE", "INVALID"});
    v["observed"] = std::move(v["stamp"]);
    v.erase("stamp");
    v["counter_unavailable_reason"] = std::move(v["unavailable_reason"]);
    v.erase("unavailable_reason");
    v["last_sealed_watermark"] = std::move(v["sealed_watermark"]);
    v.erase("sealed_watermark");
  }
  if (v.contains("mapping_version")) {
    v["version"] = std::move(v["mapping_version"]);
    v.erase("mapping_version");
  }
}
} // namespace
JournalScan export_journal(std::span<const std::uint8_t> bytes) {
  JournalScan out;
  auto head = decode_journal_header(bytes);
  if (!head) {
    out.error = head.error;
    return out;
  }
  out.last_verified_offset = head.consumed;
  std::uint64_t prior = 0, pending_owner = 0;
  std::optional<ChunkAssembly> pending;
  while (out.last_verified_offset < bytes.size()) {
    auto record = decode_journal_record(bytes.subspan(out.last_verified_offset));
    if (!record) {
      out.error = record.error;
      return out;
    }
    bool fragment_consumed = false;
    if (const auto *fragment = std::get_if<JournalFragment>(&record.frame->payload)) {
      // One producer writes each logical group contiguously. All its physical
      // fragments retain the original owner sequence and logical record identity.
      if (record.frame->record_id != fragment->group_id || record.frame->owner_sequence <= prior ||
          (pending && pending_owner != record.frame->owner_sequence)) {
        out.error = Error::integrity;
        return out;
      }
      if (!pending) {
        pending.emplace(1024, 33554432);
        pending_owner = record.frame->owner_sequence;
      }
      std::array<std::uint8_t, 6> metadata{};
      for (unsigned i = 0; i < 4; ++i)
        metadata[i] = static_cast<std::uint8_t>(fragment->group_version >> (8 * i));
      metadata[4] = static_cast<std::uint8_t>(fragment->logical_type);
      metadata[5] = static_cast<std::uint8_t>(fragment->logical_type >> 8);
      auto added = pending->add(fragment->group_id, fragment->index, fragment->count,
                                fragment->whole_hash, fragment->fragment.value, metadata);
      if (!added) {
        out.error = added.error();
        return out;
      }
      out.last_verified_offset += record.consumed;
      fragment_consumed = true;
      auto aggregate = pending->complete();
      if (!aggregate) {
        if (aggregate.error() == Error::need_more)
          continue;
        out.error = aggregate.error();
        return out;
      }
      auto logical = decode_journal_input(aggregate.value());
      if (!logical) {
        out.error = logical.error;
        return out;
      }
      record.frame->payload = std::move(*logical.frame);
      pending.reset();
    } else if (pending) {
      out.error = Error::integrity;
      return out;
    }
    if (record.frame->owner_sequence <= prior) {
      out.error = Error::integrity;
      return out;
    }
    prior = record.frame->owner_sequence;
    Json row;
    std::string dataset = "events";
    std::visit(
        [&](const auto &p) {
          row = project(p);
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, TraceEdge>)
            dataset = "links";
          if constexpr (std::is_same_v<T, Health> || std::is_same_v<T, ClockMapping>)
            dataset = "health_clocks";
        },
        record.frame->payload);
    normalize_projection(row);
    if (row.contains("entities"))
      for (auto &entity : row["entities"])
        entity["run_id"] = project(head.frame->run_id);
    row["run_id"] = project(head.frame->run_id);
    row["host_id"] = project(head.frame->host_id);
    row["boot_id"] = project(head.frame->boot_id);
    row["file_producer_id"] = head.frame->producer_id;
    row["record_id"] = project(record.frame->record_id);
    row["record_owner_sequence"] = std::to_string(prior);
    row["record_type"] = record.frame->payload.index() + 1;
    row["config_hash"] = project(head.frame->config_hash);
    row["event_id"] = project(record.frame->record_id);
    if (dataset == "links") {
      row["link_id"] = project(record.frame->record_id);
      row["source_id"] = row.at("source");
      row["destination_id"] = row.at("destination");
    }
    out.rows.push_back({dataset, row.dump()});
    if (!fragment_consumed)
      out.last_verified_offset += record.consumed;
  }
  if (pending) {
    out.error = Error::need_more;
    return out;
  }
  out.error = Error::none;
  out.completeness = contracts::Completeness::complete;
  return out;
}
} // namespace atlas::wire
