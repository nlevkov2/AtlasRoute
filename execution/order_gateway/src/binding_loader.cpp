// Companion binding loader implementation; see binding_loader.hpp for the contract.
//
// Ownership and assumptions
//   * Cold configuration path only; nothing here touches sockets or runtime state.
//   * nlohmann/json is private to this translation unit. Duplicate keys are detected in
//     the parser callback (the DOM would silently keep the last value), and every object
//     is checked closed against an explicit field list after parsing.
//   * Errors are collected, never thrown past this file; the first structural error in
//     an object does not hide errors in its siblings.
#include <atlas/core/numeric.hpp>
#include <atlas/order_gateway/binding_loader.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace atlas::order_gateway {
namespace {

using Json = nlohmann::json;
using Errors = std::vector<AdmissionError>;

// Collects errors with JSON-pointer paths.
struct Reader {
  Errors errors;

  // Record one error.
  void fail(std::string path, std::string detail) {
    errors.push_back({Reason::config_mismatch, std::move(path), std::move(detail)});
  }

  // Require `node` to be an object with exactly `fields` (closed, all present).
  bool closed(const Json &node, const std::string &path,
              std::initializer_list<const char *> fields) {
    if (!node.is_object()) {
      fail(path, "expected an object");
      return false;
    }
    bool ok = true;
    for (const auto *field : fields)
      if (!node.contains(field)) {
        fail(path + "/" + field, "required field missing");
        ok = false;
      }
    for (const auto &[key, value] : node.items())
      if (std::find_if(fields.begin(), fields.end(), [&](const char *f) { return key == f; }) ==
          fields.end()) {
        fail(path + "/" + key, "unknown field");
        ok = false;
      }
    return ok;
  }

  // A canonical decimal string within u64.
  std::uint64_t u64(const Json &node, const std::string &path) {
    if (!node.is_string()) {
      fail(path, "expected a canonical decimal string");
      return 0;
    }
    const auto text = node.get<std::string>();
    const bool digits = !text.empty() && std::all_of(text.begin(), text.end(),
                                                     [](char c) { return c >= '0' && c <= '9'; });
    if (!digits || (text.size() > 1 && text[0] == '0')) {
      fail(path, "not a canonical decimal (no sign, no leading zero)");
      return 0;
    }
    auto parsed = parse_u64(text);
    if (!parsed) {
      fail(path, "decimal outside the u64 domain");
      return 0;
    }
    return parsed.value();
  }

  // A signed nanosecond duration written as a canonical decimal string (positive).
  std::int64_t nanos(const Json &node, const std::string &path) {
    const auto value = u64(node, path);
    if (value > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
      fail(path, "duration exceeds the signed nanosecond domain");
      return 0;
    }
    return static_cast<std::int64_t>(value);
  }

  // A small bounded JSON integer.
  std::uint32_t small(const Json &node, const std::string &path, std::uint32_t max) {
    if (!node.is_number_unsigned() || node.get<std::uint64_t>() > max) {
      fail(path, "expected an integer in 0.." + std::to_string(max));
      return 0;
    }
    return static_cast<std::uint32_t>(node.get<std::uint64_t>());
  }

  // Exactly `length` lowercase hex characters.
  std::optional<std::string> hex(const Json &node, const std::string &path, std::size_t length) {
    if (!node.is_string()) {
      fail(path, "expected a lowercase hex string");
      return std::nullopt;
    }
    const auto text = node.get<std::string>();
    const bool ok = text.size() == length && std::all_of(text.begin(), text.end(), [](char c) {
                      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                    });
    if (!ok) {
      fail(path, "expected exactly " + std::to_string(length) + " lowercase hex characters");
      return std::nullopt;
    }
    return text;
  }

  // A 16-byte identity.
  wire::Id id(const Json &node, const std::string &path) {
    auto text = hex(node, path, 32);
    if (!text)
      return {};
    auto bytes = parse_id_bytes(*text);
    if (!bytes) {
      fail(path, "invalid identity");
      return {};
    }
    return bytes.value();
  }

  // A 32-byte hash.
  ContentHash hash(const Json &node, const std::string &path) {
    auto text = hex(node, path, 64);
    if (!text)
      return {};
    auto parsed = parse_hash(*text);
    if (!parsed) {
      fail(path, "invalid hash");
      return {};
    }
    return parsed.value();
  }

  // A bounded non-empty string.
  std::string text(const Json &node, const std::string &path, std::size_t max) {
    if (!node.is_string() || node.get<std::string>().empty() ||
        node.get<std::string>().size() > max) {
      fail(path, "expected a string of 1.." + std::to_string(max) + " bytes");
      return {};
    }
    return node.get<std::string>();
  }
};

// Parse with duplicate-key detection: one key set per open object.
std::optional<Json> parse_strict(std::string_view bytes, Errors &errors) {
  std::vector<std::set<std::string>> keys;
  std::optional<std::string> duplicate;
  const Json::parser_callback_t callback = [&](int, Json::parse_event_t event, Json &parsed) {
    switch (event) {
    case Json::parse_event_t::object_start:
      keys.emplace_back();
      break;
    case Json::parse_event_t::object_end:
      if (!keys.empty())
        keys.pop_back();
      break;
    case Json::parse_event_t::key:
      if (!keys.empty() && !keys.back().insert(parsed.get<std::string>()).second && !duplicate)
        duplicate = parsed.get<std::string>();
      break;
    default:
      break;
    }
    return true;
  };
  try {
    auto document = Json::parse(bytes.begin(), bytes.end(), callback);
    if (duplicate) {
      errors.push_back({Reason::config_mismatch, "/", "duplicate key \"" + *duplicate + "\""});
      return std::nullopt;
    }
    return document;
  } catch (const Json::exception &error) {
    errors.push_back(
        {Reason::config_mismatch, "/", std::string("malformed JSON: ") + error.what()});
    return std::nullopt;
  }
}

} // namespace

// Parse one binding document.
Result<LoadedBinding, std::vector<AdmissionError>> parse_binding(std::string_view bytes) {
  using Out = Result<LoadedBinding, std::vector<AdmissionError>>;
  Reader r;
  auto document = parse_strict(bytes, r.errors);
  if (!document)
    return Out::failure(std::move(r.errors));
  const auto &j = *document;
  LoadedBinding out;
  out.file_hash = sha256(bytes);
  if (!r.closed(j, "",
                {"schema", "run_id", "config_hash", "catalog_hash", "client_id", "account_id",
                 "host_id", "boot_id", "id_prefix", "producer_id", "rx_pool_id", "segments",
                 "deadlines", "credits", "memory_limit_bytes", "remaining_pool_budget_bytes"}))
    return Out::failure(std::move(r.errors));
  auto &b = out.input;
  if (!j.at("schema").is_string() || j.at("schema").get<std::string>() != kBindingSchema)
    r.fail("/schema", "expected \"" + std::string(kBindingSchema) + "\"");
  if (auto run = RunId::parse(r.hex(j.at("run_id"), "/run_id", 32).value_or("")))
    out.run = run.value();
  else
    r.fail("/run_id", "invalid run identity");
  out.config_hash = r.hash(j.at("config_hash"), "/config_hash");
  out.catalog_hash = r.hash(j.at("catalog_hash"), "/catalog_hash");
  b.client_id = r.id(j.at("client_id"), "/client_id");
  out.account_id = r.id(j.at("account_id"), "/account_id");
  b.host_id = r.id(j.at("host_id"), "/host_id");
  b.boot_id = r.id(j.at("boot_id"), "/boot_id");
  b.id_prefix = r.u64(j.at("id_prefix"), "/id_prefix");
  out.producer_id = r.small(j.at("producer_id"), "/producer_id", UINT32_MAX);
  out.rx_pool_id = r.small(j.at("rx_pool_id"), "/rx_pool_id", UINT32_MAX);
  b.memory_limit_bytes = r.u64(j.at("memory_limit_bytes"), "/memory_limit_bytes");
  b.remaining_pool_budget_bytes =
      r.u64(j.at("remaining_pool_budget_bytes"), "/remaining_pool_budget_bytes");

  const auto &segments = j.at("segments");
  if (!segments.is_array() || segments.empty() || segments.size() > kMaxSessions)
    r.fail("/segments", "expected 1.." + std::to_string(kMaxSessions) + " segment bindings");
  else
    for (std::size_t k = 0; k < segments.size(); ++k) {
      const auto path = "/segments/" + std::to_string(k);
      const auto &s = segments[k];
      if (!r.closed(s, path,
                    {"endpoint", "segment", "session_id", "expected_account", "expected_epoch",
                     "capability_descriptor", "capability_hash", "credential_reference"}))
        continue;
      SegmentBindingInput seg;
      seg.endpoint = r.small(s.at("endpoint"), path + "/endpoint", 255);
      seg.segment = r.small(s.at("segment"), path + "/segment", 255);
      seg.session_id = r.id(s.at("session_id"), path + "/session_id");
      seg.expected_account = r.id(s.at("expected_account"), path + "/expected_account");
      seg.expected_epoch = r.u64(s.at("expected_epoch"), path + "/expected_epoch");
      seg.capability_descriptor =
          r.text(s.at("capability_descriptor"), path + "/capability_descriptor", 4096);
      seg.expected_capability_hash =
          r.hash(s.at("capability_hash"), path + "/capability_hash").bytes;
      seg.credential_reference =
          r.text(s.at("credential_reference"), path + "/credential_reference", 256);
      b.segments.push_back(std::move(seg));
    }

  const auto &d = j.at("deadlines");
  if (r.closed(d, "/deadlines",
               {"connect_ns", "handshake_ns", "incomplete_frame_ns", "frame_write_ns",
                "max_queue_residence_ns", "control_queue_ns", "heartbeat_interval_ns",
                "heartbeat_missed_intervals", "first_report_ns", "terminal_report_ns",
                "recovery_episode_ns", "read_stall_ns", "fence_ns", "shutdown_drain_ns",
                "reconnect_attempts", "backoff_first_ns", "backoff_second_ns"})) {
    auto &x = b.deadlines;
    const auto ns = [&](const char *field) {
      return r.nanos(d.at(field), std::string("/deadlines/") + field);
    };
    x.connect_ns = ns("connect_ns");
    x.handshake_ns = ns("handshake_ns");
    x.incomplete_frame_ns = ns("incomplete_frame_ns");
    x.frame_write_ns = ns("frame_write_ns");
    x.max_queue_residence_ns = ns("max_queue_residence_ns");
    x.control_queue_ns = ns("control_queue_ns");
    x.heartbeat_interval_ns = ns("heartbeat_interval_ns");
    x.heartbeat_missed_intervals =
        r.small(d.at("heartbeat_missed_intervals"), "/deadlines/heartbeat_missed_intervals", 1000);
    x.first_report_ns = ns("first_report_ns");
    x.terminal_report_ns = ns("terminal_report_ns");
    x.recovery_episode_ns = ns("recovery_episode_ns");
    x.read_stall_ns = ns("read_stall_ns");
    x.fence_ns = ns("fence_ns");
    x.shutdown_drain_ns = ns("shutdown_drain_ns");
    x.reconnect_attempts =
        r.small(d.at("reconnect_attempts"), "/deadlines/reconnect_attempts", 1000);
    x.backoff_first_ns = ns("backoff_first_ns");
    x.backoff_second_ns = ns("backoff_second_ns");
  }

  const auto &c = j.at("credits");
  if (r.closed(c, "/credits",
               {"new_rate", "new_burst", "control_rate", "control_burst", "urgent_reserve"})) {
    auto &x = b.credits;
    x.new_rate = r.small(c.at("new_rate"), "/credits/new_rate", 1'000'000);
    x.new_burst = r.small(c.at("new_burst"), "/credits/new_burst", 1'000'000);
    x.control_rate = r.small(c.at("control_rate"), "/credits/control_rate", 1'000'000);
    x.control_burst = r.small(c.at("control_burst"), "/credits/control_burst", 1'000'000);
    x.urgent_reserve = r.small(c.at("urgent_reserve"), "/credits/urgent_reserve", 1'000'000);
  }
  if (!r.errors.empty())
    return Out::failure(std::move(r.errors));
  return out;
}

// Read a bounded file and parse it.
Result<LoadedBinding, std::vector<AdmissionError>> load_binding(const std::filesystem::path &path) {
  using Out = Result<LoadedBinding, std::vector<AdmissionError>>;
  std::error_code ec;
  const auto size = std::filesystem::file_size(path, ec);
  if (ec || size > (1u << 20))
    return Out::failure(
        Errors{{Reason::config_mismatch, path.string(), ec ? "unreadable" : "larger than 1 MiB"}});
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  if (!in && !in.eof())
    return Out::failure(Errors{{Reason::config_mismatch, path.string(), "read failed"}});
  return parse_binding(buffer.str());
}

// Identity cross-check, then ordinary admission.
Result<ClientSettings, std::vector<AdmissionError>>
admit_loaded(const SharedContractBundle &bundle, const LoadedBinding &binding,
             const CredentialResolver &credentials) {
  using Out = Result<ClientSettings, std::vector<AdmissionError>>;
  Errors errors;
  if (binding.run != bundle.configuration.run)
    errors.push_back({Reason::identity_mismatch, "/run_id", "binding names another run"});
  const auto config = artifact_hash(bundle.artifacts, "CONFIGURATION");
  if (!config || *config != binding.config_hash)
    errors.push_back(
        {Reason::config_mismatch, "/config_hash", "binding names another CONFIGURATION artifact"});
  std::optional<ContentHash> catalog;
  if (bundle.foundation)
    catalog = artifact_hash(bundle.foundation->artifacts, "CATALOG");
  if (!catalog || *catalog != binding.catalog_hash)
    errors.push_back(
        {Reason::config_mismatch, "/catalog_hash", "binding names another CATALOG artifact"});
  if (binding.rx_pool_id != kRxPoolRegistryId)
    errors.push_back({Reason::config_mismatch, "/rx_pool_id",
                      "pool registry identity differs from this build's RX pool"});
  auto admitted = admit(bundle, binding.input, credentials);
  if (!admitted)
    errors.insert(errors.end(), admitted.error().begin(), admitted.error().end());
  if (!errors.empty())
    return Out::failure(std::move(errors));
  return admitted;
}

} // namespace atlas::order_gateway
