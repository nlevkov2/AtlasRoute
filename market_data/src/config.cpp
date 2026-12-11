// Companion binding validation, default materialization and receiver admission.
//
// Purpose and responsibilities
//   Implement `admit_receiver`, the canonical binding serialization and the trusted
//   schema identities. The file follows the admission order the specification fixes:
//   trusted schema shape, source bundle load, exact artifact and hash binding,
//   selection and canonical sources, recovery mode and schema, clock and producer
//   registry union, capability evidence, then the worst-case memory budget.
//
// Role in the architecture
//   Cold startup boundary. JSON lives only in this translation unit; the public header
//   exposes owned typed values and stable code/path errors. No socket, no clock and no
//   reducer state is created here beyond the immutable reference resolver.
//
// Ownership and assumptions
//   * Every failure is atomic and names the exact JSON field path, and no path here can
//     open a socket.
//   * Defaults are materialized into the typed binding before the effective hash is
//     computed, so two documents that differ only in omitted optional members have the
//     same effective identity.
//   * The canonical serialization here is the authority for that identity. It emits
//     sorted keys, compact separators and the specified decimal-string spellings.
#include <algorithm>
#include <atlas/market_data/config.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <utility>

namespace atlas::market_data {
namespace {
using Json = nlohmann::json;

// The trusted companion and journal schema bytes this binary accepts.
const std::string &trusted_receiver_schema() {
  static const std::string value =
#include "../../core/src/receiver_schema.inc"
      ;
  return value;
}
const std::string &trusted_receiver_journal_schema() {
  static const std::string value =
#include "../../core/src/receiver_journal_schema.inc"
      ;
  return value;
}

// Raise one atomic admission failure.
struct Invalid {
  ReceiverConfigFault fault;
};
[[noreturn]] void fail(ReceiverConfigError error, std::string path, std::string detail) {
  throw Invalid{{error, std::move(path), std::move(detail)}};
}
// Assert an admission condition, failing atomically with its exact field path.
void require(bool condition, ReceiverConfigError error, std::string path, std::string detail) {
  if (!condition)
    fail(error, std::move(path), std::move(detail));
}

// Read one artifact's exact bytes, refusing an absolute, traversal or escaping path.
//
// The length and hash are verified before the bytes are parsed, so a mismatched
// artifact is never interpreted.
std::string read_reference(const std::filesystem::path &base, const ArtifactReference &reference,
                           const std::string &path) {
  require(!reference.path.empty() && reference.path.size() <= 4096 && reference.path.front() != '/',
          ReceiverConfigError::file_io, path, "artifact path must be relative");
  for (const auto &part : std::filesystem::path(reference.path))
    require(part != ".." && part != "." && !part.empty(), ReceiverConfigError::file_io, path,
            "artifact path has a traversal or dot component");
  const auto resolved = base / reference.path;
  std::error_code code;
  const auto canonical = std::filesystem::weakly_canonical(resolved, code);
  require(!code, ReceiverConfigError::file_io, path, "artifact path unavailable");
  // Resolve from the owning binding directory; a symlink escape is refused.
  const auto root = std::filesystem::weakly_canonical(base, code);
  require(!code && canonical.string().starts_with(root.string()), ReceiverConfigError::file_io,
          path, "artifact resolves outside the binding directory");
  std::ifstream input(canonical, std::ios::binary);
  require(input.good(), ReceiverConfigError::file_io, path, "artifact unreadable");
  std::ostringstream buffer;
  buffer << input.rdbuf();
  auto bytes = buffer.str();
  require(bytes.size() == reference.length, ReceiverConfigError::file_io, path,
          "artifact length differs from the bound reference");
  require(sha256(bytes) == reference.hash, ReceiverConfigError::hash_mismatch, path,
          "artifact hash differs from the bound reference");
  return bytes;
}

// Parse one closed artifact reference, requiring the named role.
ArtifactReference artifact_reference(const Json &node, const char *expected_role,
                                     const std::string &path) {
  require(node.is_object(), ReceiverConfigError::receiver_config, path, "object required");
  ArtifactReference reference;
  reference.role = node.at("role").get<std::string>();
  require(reference.role == expected_role, ReceiverConfigError::receiver_config, path + "/role",
          "only the role named for this field is accepted");
  reference.path = node.at("path").get<std::string>();
  auto length = parse_u64(node.at("length").get<std::string>());
  require(bool(length) && length.value() > 0, ReceiverConfigError::receiver_config,
          path + "/length", "positive canonical decimal length required");
  reference.length = length.value();
  auto hash = parse_hash(node.at("sha256").get<std::string>());
  require(bool(hash), ReceiverConfigError::receiver_config, path + "/sha256",
          "canonical lowercase hash required");
  reference.hash = hash.value();
  return reference;
}

// Parse one canonical hash field.
ContentHash hash_field(const Json &node, const std::string &path) {
  auto hash = parse_hash(node.get<std::string>());
  require(bool(hash), ReceiverConfigError::receiver_config, path, "canonical hash required");
  return hash.value();
}

// Parse one canonical positive decimal counter string.
std::uint64_t positive_counter(const Json &node, const std::string &path) {
  auto value = parse_u64(node.get<std::string>());
  require(bool(value) && value.value() > 0, ReceiverConfigError::receiver_config, path,
          "positive canonical decimal string required");
  return value.value();
}

// Parse one canonical nanosecond timeout. Zero cannot disable an integrity, event,
// loop or recovery deadline, and the value must stay inside the signed ns domain.
std::uint64_t timeout_ns(const Json &node, const std::string &path) {
  const auto value = positive_counter(node, path);
  require(value <= static_cast<std::uint64_t>(INT64_MAX), ReceiverConfigError::receiver_config,
          path, "nanosecond timeout exceeds the signed clock domain");
  return value;
}

// Render one canonical JSON object with keys sorted by unsigned byte order and compact
// separators. Sorting here rather than at the call sites means a reordered field list
// cannot change the effective identity.
std::string canonical_object(std::vector<std::pair<std::string, std::string>> fields) {
  std::sort(fields.begin(), fields.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  std::string out = "{";
  bool first = true;
  for (const auto &[key, value] : fields) {
    if (!first)
      out += ',';
    first = false;
    out += '"';
    out += key;
    out += "\":";
    out += value;
  }
  out += '}';
  return out;
}

// Render a canonical JSON string literal. Only the quote and backslash need escaping in
// the value domains this binding uses: hashes, canonical numbers and closed enums.
//
// The name avoids `quoted`, which argument-dependent lookup would resolve to
// `std::quoted` for a `std::string` argument and silently return a stream manipulator.
std::string json_string(std::string_view value) {
  std::string out = "\"";
  for (const char c : value) {
    if (c == '"' || c == '\\')
      out += '\\';
    out += c;
  }
  out += '"';
  return out;
}

// Render a canonical JSON array from already canonical elements.
std::string canonical_array(const std::vector<std::string> &values) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != 0)
      out += ',';
    out += values[i];
  }
  out += ']';
  return out;
}

// Render one artifact reference canonically.
std::string canonical_reference(const ArtifactReference &reference) {
  return canonical_object({{"length", json_string(std::to_string(reference.length))},
                           {"path", json_string(reference.path)},
                           {"role", json_string(reference.role)},
                           {"sha256", json_string(hash_hex(reference.hash))}});
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *receiver_config_error_name(ReceiverConfigError error) noexcept {
  switch (error) {
  case ReceiverConfigError::none:
    return "NONE";
  case ReceiverConfigError::channel_selection:
    return "CHANNEL_SELECTION";
  case ReceiverConfigError::canonical_source_scope:
    return "CANONICAL_SOURCE_SCOPE";
  case ReceiverConfigError::recovery_mode_mismatch:
    return "RECOVERY_MODE_MISMATCH";
  case ReceiverConfigError::schema_identity:
    return "SCHEMA_IDENTITY";
  case ReceiverConfigError::hash_mismatch:
    return "HASH_MISMATCH";
  case ReceiverConfigError::clock_binding:
    return "CLOCK_BINDING";
  case ReceiverConfigError::producer_collision:
    return "PRODUCER_COLLISION";
  case ReceiverConfigError::receiver_config:
    return "RECEIVER_CONFIG";
  case ReceiverConfigError::bound_exceeded:
    return "BOUND_EXCEEDED";
  case ReceiverConfigError::capability_unavailable:
    return "CAPABILITY_UNAVAILABLE";
  case ReceiverConfigError::file_io:
    return "FILE_IO";
  case ReceiverConfigError::source_admission:
    return "SOURCE_ADMISSION";
  }
  return "RECEIVER_CONFIG_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *transport_mode_name(TransportMode value) noexcept {
  switch (value) {
  case TransportMode::manifest_unicast:
    return "MANIFEST_UNICAST";
  case TransportMode::test_multicast:
    return "TEST_MULTICAST";
  }
  return "TRANSPORT_MODE_UNKNOWN";
}

// Return the exact SHA-256 of the trusted companion schema bytes.
std::string receiver_schema_sha256() {
  // The released artifact carries a trailing newline, which is part of its identity.
  return hash_hex(sha256(trusted_receiver_schema() + "\n"));
}

// Return the exact SHA-256 of the trusted receiver journal payload schema bytes.
std::string receiver_journal_schema_sha256() {
  return hash_hex(sha256(trusted_receiver_journal_schema() + "\n"));
}

// Return the canonical serialization of a materialized binding.
std::string canonical_receiver_binding(const ReceiverRunBinding &binding) {
  std::vector<std::string> channels;
  for (const auto &channel : binding.selected_incremental_channels)
    channels.push_back(std::to_string(channel.value()));
  // Canonical sources are emitted in serialized InstrumentId order, which is the map's
  // own key order.
  std::vector<std::string> sources;
  for (const auto &[key, channel] : binding.canonical_sources)
    sources.push_back(canonical_object({{"channel_id", std::to_string(channel.value())},
                                        {"instrument_id", json_string(id_hex(key))}}));
  std::vector<std::string> recoveries;
  for (const auto &recovery : binding.recoveries)
    recoveries.push_back(canonical_object(
        {{"aggregate_schema", canonical_reference(recovery.aggregate_schema)},
         {"aggregate_schema_id", json_string(recovery.aggregate_schema_id)},
         {"channel_id", std::to_string(recovery.channel.value())},
         {"mode", json_string(contracts::native_recovery_mode_name(recovery.mode))}}));
  std::vector<std::string> peers;
  for (const auto &peer : binding.peer_addresses)
    peers.push_back(json_string(peer));
  std::vector<std::string> multicast;
  for (const auto &row : binding.multicast_bindings)
    multicast.push_back(canonical_object(
        {{"channel_id", std::to_string(row.channel.value())},
         {"group_address", json_string(row.group_address)},
         {"interface_address", json_string(row.interface_address)},
         {"path", json_string(row.path == contracts::ObservationPath::a ? "A" : "B")},
         {"port", std::to_string(row.port)}}));
  std::vector<std::string> producers;
  for (const auto &producer : binding.producers)
    producers.push_back(
        canonical_object({{"prefix", json_string(std::to_string(producer.prefix))},
                          {"producer_id", std::to_string(producer.producer.value())},
                          {"role", json_string(producer.core ? "CORE" : "IO")}}));
  const auto &limits = binding.limits;
  const auto limits_json = canonical_object(
      {{"core_batch_descriptors", std::to_string(limits.core_batch_descriptors)},
       {"definition_bytes", json_string(std::to_string(limits.definition_bytes))},
       {"definition_instruments", std::to_string(limits.definition_instruments)},
       {"duplicate_cache_packets", std::to_string(limits.duplicate_cache_packets)},
       {"event_bytes", json_string(std::to_string(limits.event_bytes))},
       {"event_records", std::to_string(limits.event_records)},
       {"immutable_bytes", json_string(std::to_string(limits.immutable_bytes))},
       {"immutable_generations", std::to_string(limits.immutable_generations)},
       {"market_descriptors", std::to_string(limits.market_descriptors)},
       {"pool_bytes", json_string(std::to_string(limits.pool_bytes))},
       {"reader_leases", std::to_string(limits.reader_leases)},
       {"recovery_control_descriptors", std::to_string(limits.recovery_control_descriptors)},
       {"reorder_bytes", json_string(std::to_string(limits.reorder_bytes))},
       {"reorder_packets", std::to_string(limits.reorder_packets)},
       {"snapshot_bytes", json_string(std::to_string(limits.snapshot_bytes))},
       {"snapshot_chunks", std::to_string(limits.snapshot_chunks)},
       {"successor_bytes", json_string(std::to_string(limits.successor_bytes))},
       {"successor_packets", std::to_string(limits.successor_packets)}});
  const auto &timers = binding.timers;
  const auto timers_json = canonical_object(
      {{"ab_repair_ns", json_string(std::to_string(timers.ab_repair_ns))},
       {"drain_timeout_ns", json_string(std::to_string(timers.drain_timeout_ns))},
       {"event_timeout_ns", json_string(std::to_string(timers.event_timeout_ns))},
       {"loop_freshness_multiplier", std::to_string(timers.loop_freshness_multiplier)},
       {"recovery_attempt_ns", json_string(std::to_string(timers.recovery_attempt_ns))},
       {"recovery_attempts", std::to_string(timers.recovery_attempts)},
       {"retry_backoff_ns",
        canonical_array({json_string(std::to_string(timers.retry_backoff_ns[0])),
                         json_string(std::to_string(timers.retry_backoff_ns[1]))})}});
  const auto clock_json = canonical_object(
      {{"boot_id", json_string(binding.receiver_clock.boot.hex())},
       {"clock_epoch", json_string(std::to_string(binding.receiver_clock.epoch.value()))},
       {"clock_id", std::to_string(binding.receiver_clock.clock_id)},
       {"domain",
        json_string(binding.receiver_clock.domain == contracts::ClockDomain::local_monotonic
                        ? "LOCAL_MONOTONIC"
                        : "VIRTUAL_LOGICAL")},
       {"host_id", json_string(binding.receiver_clock.host.hex())}});
  // The effective identity deliberately excludes itself: inserting the hash into the
  // document it hashes would change it.
  return canonical_object(
      {{"canonical_sources", canonical_array(sources)},
       {"capability_evidence", canonical_reference(binding.capability_evidence)},
       {"catalog_sha256", json_string(hash_hex(binding.catalog_sha256))},
       {"clock_registry_sha256", json_string(hash_hex(binding.clock_registry_sha256))},
       {"config_epoch", json_string(std::to_string(binding.config_epoch.value()))},
       {"journal_schema", canonical_reference(binding.journal_schema)},
       {"kind", json_string("RECEIVER_RUN_BINDING")},
       {"limits", limits_json},
       {"market_configuration_sha256", json_string(hash_hex(binding.market_configuration_sha256))},
       {"multicast_bindings", canonical_array(multicast)},
       {"native_byte_layout_sha256", json_string(hash_hex(binding.native_byte_layout_sha256))},
       {"native_layout_sha256", json_string(hash_hex(binding.native_layout_sha256))},
       {"native_source_sha256", json_string(hash_hex(binding.native_source_sha256))},
       {"peer_addresses", canonical_array(peers)},
       {"producers", canonical_array(producers)},
       {"protocol_registry", canonical_reference(binding.protocol_registry)},
       {"receiver_binary_sha256", json_string(hash_hex(binding.receiver_binary_sha256))},
       {"receiver_build_sha256", json_string(hash_hex(binding.receiver_build_sha256))},
       {"receiver_clock", clock_json},
       {"recoveries", canonical_array(recoveries)},
       {"run_epoch", json_string(std::to_string(binding.run_epoch.value()))},
       {"run_id", json_string(binding.run.hex())},
       {"scenario_sha256", json_string(hash_hex(binding.scenario_sha256))},
       {"schema", canonical_reference(binding.schema)},
       {"schema_version", json_string("atlas-md-receiver/1")},
       {"selected_incremental_channels", canonical_array(channels)},
       {"shared_bundle", canonical_reference(binding.shared_bundle)},
       {"shared_bundle_root", json_string(hash_hex(binding.shared_bundle_root))},
       {"source_run_manifest", canonical_reference(binding.source_run_manifest)},
       {"startup_policy", json_string(binding.startup_policy == StartupPolicy::midstream_snapshot
                                          ? "MIDSTREAM_SNAPSHOT"
                                          : "FROM_PACKET_ONE")},
       {"timers", timers_json},
       {"transport_mode", json_string(transport_mode_name(binding.transport_mode))}});
}

namespace {

// Parse and materialize the serialized limits. Every member is optional; an omitted one
// keeps its default so two documents differing only in omissions hash identically.
ReceiverLimits parse_limits(const Json &node) {
  ReceiverLimits limits;
  if (node.is_null())
    return limits;
  require(node.is_object(), ReceiverConfigError::receiver_config, "/limits", "object required");
  const auto count = [&](const char *name, std::uint32_t &target, std::uint32_t maximum,
                         std::uint32_t minimum = 1) {
    if (!node.contains(name))
      return;
    const auto value = node.at(name).get<std::uint64_t>();
    require(value >= minimum && value <= maximum, ReceiverConfigError::receiver_config,
            std::string("/limits/") + name, "value outside its admitted bound");
    target = static_cast<std::uint32_t>(value);
  };
  const auto bytes = [&](const char *name, std::uint64_t &target, std::uint64_t maximum) {
    if (!node.contains(name))
      return;
    const auto value = positive_counter(node.at(name), std::string("/limits/") + name);
    require(value <= maximum, ReceiverConfigError::receiver_config, std::string("/limits/") + name,
            "value exceeds its admitted ceiling");
    target = value;
  };
  count("market_descriptors", limits.market_descriptors, 4096);
  count("recovery_control_descriptors", limits.recovery_control_descriptors, 256);
  count("reorder_packets", limits.reorder_packets, 256);
  count("successor_packets", limits.successor_packets, 256);
  bytes("reorder_bytes", limits.reorder_bytes, 1048576);
  bytes("successor_bytes", limits.successor_bytes, 1048576);
  count("duplicate_cache_packets", limits.duplicate_cache_packets, 4096);
  bytes("event_bytes", limits.event_bytes, 1048576);
  count("event_records", limits.event_records, 16384);
  bytes("definition_bytes", limits.definition_bytes, 1048576);
  count("definition_instruments", limits.definition_instruments, 128);
  bytes("snapshot_bytes", limits.snapshot_bytes, 33554432);
  count("snapshot_chunks", limits.snapshot_chunks, 32);
  count("core_batch_descriptors", limits.core_batch_descriptors, 64);
  bytes("pool_bytes", limits.pool_bytes, 134217728);
  bytes("immutable_bytes", limits.immutable_bytes, 134217728);
  // At least two publishable generations and one reader lease are required, so a
  // reader can hold the previous generation while the next one is published.
  count("immutable_generations", limits.immutable_generations, 64, 2);
  count("reader_leases", limits.reader_leases, 256);
  require(limits.immutable_bytes <= limits.pool_bytes, ReceiverConfigError::bound_exceeded,
          "/limits/immutable_bytes", "immutable reservation exceeds the pool ceiling");
  return limits;
}

// Parse and materialize the serialized timers.
ReceiverTimers parse_timers(const Json &node) {
  ReceiverTimers timers;
  if (node.is_null())
    return timers;
  require(node.is_object(), ReceiverConfigError::receiver_config, "/timers", "object required");
  if (node.contains("ab_repair_ns"))
    timers.ab_repair_ns = timeout_ns(node.at("ab_repair_ns"), "/timers/ab_repair_ns");
  if (node.contains("event_timeout_ns"))
    timers.event_timeout_ns = timeout_ns(node.at("event_timeout_ns"), "/timers/event_timeout_ns");
  if (node.contains("loop_freshness_multiplier")) {
    const auto value = node.at("loop_freshness_multiplier").get<std::uint64_t>();
    require(value >= 1 && value <= 10, ReceiverConfigError::receiver_config,
            "/timers/loop_freshness_multiplier", "multiplier outside 1..10");
    timers.loop_freshness_multiplier = static_cast<std::uint32_t>(value);
  }
  if (node.contains("recovery_attempt_ns"))
    timers.recovery_attempt_ns =
        timeout_ns(node.at("recovery_attempt_ns"), "/timers/recovery_attempt_ns");
  if (node.contains("retry_backoff_ns")) {
    const auto &array = node.at("retry_backoff_ns");
    require(array.is_array() && array.size() == 2, ReceiverConfigError::receiver_config,
            "/timers/retry_backoff_ns", "exactly two positive nanosecond strings required");
    timers.retry_backoff_ns[0] = timeout_ns(array.at(0), "/timers/retry_backoff_ns/0");
    timers.retry_backoff_ns[1] = timeout_ns(array.at(1), "/timers/retry_backoff_ns/1");
    // The two delays are nondecreasing: the second retry never waits less than the
    // first.
    require(timers.retry_backoff_ns[1] >= timers.retry_backoff_ns[0],
            ReceiverConfigError::receiver_config, "/timers/retry_backoff_ns",
            "retry delays must be nondecreasing");
  }
  if (node.contains("recovery_attempts"))
    require(node.at("recovery_attempts").get<std::uint64_t>() == 3,
            ReceiverConfigError::receiver_config, "/timers/recovery_attempts",
            "changing the retry cardinality is a receiver-policy version change");
  if (node.contains("drain_timeout_ns"))
    timers.drain_timeout_ns = timeout_ns(node.at("drain_timeout_ns"), "/timers/drain_timeout_ns");
  return timers;
}

// Compute the worst-case memory reservation with checked size arithmetic.
//
// The reservations are conservative distinct charges computed from the admitted limits
// and measured object sizes. Sharing immutable blocks may reduce actual use but cannot
// hide the worst case, and the global ceiling is never raised to make a test pass.
ReceiverBudget compute_budget(const ReceiverLimits &limits, std::size_t owners,
                              std::size_t instruments) {
  ReceiverBudget budget;
  // Checked multiply-accumulate: any overflow refuses admission rather than wrapping.
  const auto charge = [](std::size_t &total, std::size_t count, std::size_t unit,
                         const char *path) {
    if (unit != 0 && count > SIZE_MAX / unit)
      fail(ReceiverConfigError::bound_exceeded, path, "memory reservation overflows size_t");
    const auto amount = count * unit;
    if (amount > SIZE_MAX - total)
      fail(ReceiverConfigError::bound_exceeded, path, "memory reservation overflows size_t");
    total += amount;
    return amount;
  };
  // One ingress block per market descriptor, sized for the receive sentinel rounded up
  // to the pool's 1,536-byte slot.
  constexpr std::size_t kSlotBytes = 1536;
  // All sixteen registered streams are charged for their comparison and reorder
  // windows, because a selection change must not require a new budget.
  constexpr std::size_t kRegisteredStreams = 16;
  std::size_t total = 0;
  budget.ingress_blocks = charge(total, limits.market_descriptors, kSlotBytes, "/limits/pool");
  budget.comparison_blocks = charge(total, kRegisteredStreams * limits.duplicate_cache_packets,
                                    kSlotBytes, "/limits/pool");
  budget.reorder_blocks =
      charge(total, kRegisteredStreams * limits.reorder_packets, kSlotBytes, "/limits/pool");
  // Event staging charges the raw byte envelope plus compact normalized records for
  // every selected owner, rather than multiplying the record count by a maximum
  // specification-bearing variant.
  const auto compact_record = sizeof(BookOperation);
  budget.event_slots =
      charge(total, owners,
             static_cast<std::size_t>(limits.event_bytes) + limits.event_records * compact_record,
             "/limits/event_bytes");
  budget.successor_blocks =
      charge(total, owners, static_cast<std::size_t>(limits.successor_bytes), "/limits/successor");
  // At most one SBE candidate plus one ALRC candidate per owner.
  budget.recovery_candidates = charge(
      total, owners * 2, static_cast<std::size_t>(limits.snapshot_bytes), "/limits/snapshot");
  budget.definition_candidates = charge(
      total, owners, static_cast<std::size_t>(limits.definition_bytes), "/limits/definition");
  budget.immutable_generations =
      charge(total, 1, static_cast<std::size_t>(limits.immutable_bytes), "/limits/immutable");
  // Descriptors, indexes and trace storage must also fit the admitted global budget.
  budget.descriptors =
      charge(total, limits.market_descriptors + limits.recovery_control_descriptors, 256,
             "/limits/descriptors");
  budget.total = total;
  require(total <= limits.pool_bytes, ReceiverConfigError::bound_exceeded, "/limits/pool_bytes",
          "worst-case receiver reservation exceeds the admitted global pool ceiling");

  // Generation slots are derived from the immutable reservation and the measured size
  // of a published generation, not from a configured count alone.
  const auto generation_bytes = sizeof(MarketGeneration) + instruments * sizeof(InstrumentState) +
                                instruments * 2 * sizeof(contracts::BookViewRef);
  require(generation_bytes != 0, ReceiverConfigError::bound_exceeded, "/limits/immutable_bytes",
          "measured generation size unavailable");
  const auto affordable = static_cast<std::size_t>(limits.immutable_bytes) / generation_bytes;
  // Reject a configuration whose actual object sizes cannot provide at least two
  // publishable generations within the reservation.
  require(affordable >= 2, ReceiverConfigError::bound_exceeded, "/limits/immutable_bytes",
          "immutable reservation cannot hold two publishable generations");
  budget.publishable_generations =
      static_cast<std::uint32_t>(std::min<std::size_t>(affordable, limits.immutable_generations));
  budget.reader_leases = limits.reader_leases;
  return budget;
}

} // namespace

// Validate the companion binding and admit a receiver role; see the header contract.
Result<ReceiverAdmission, ReceiverConfigFault>
admit_receiver(const std::filesystem::path &companion, const ReceiverCapabilities &capabilities) {
  using Failure = Result<ReceiverAdmission, ReceiverConfigFault>;
  try {
    const auto base = std::filesystem::canonical(
        companion.parent_path().empty() ? std::filesystem::path(".") : companion.parent_path());
    std::ifstream input(companion, std::ios::binary);
    require(input.good(), ReceiverConfigError::file_io, "/companion", "companion unreadable");
    std::ostringstream buffer;
    buffer << input.rdbuf();
    const auto content = buffer.str();
    // The closed root is validated against the trusted compiled schema. A
    // user-supplied replacement with the same identity cannot relax a constraint, and
    // no `$ref` is ever fetched over the network.
    auto checked = validate_shared_json("receiver:ReceiverRunBinding", content);
    require(bool(checked), ReceiverConfigError::receiver_config, "/companion",
            "companion failed the trusted receiver schema");
    const auto document = Json::parse(checked.value());

    ReceiverRunBinding binding;
    binding.schema = artifact_reference(document.at("schema"), "RECEIVER_SCHEMA", "/schema");
    binding.protocol_registry = artifact_reference(
        document.at("protocol_registry"), "RECEIVER_PROTOCOL_REGISTRY", "/protocol_registry");
    binding.journal_schema = artifact_reference(document.at("journal_schema"),
                                                "RECEIVER_JOURNAL_SCHEMA", "/journal_schema");
    binding.source_run_manifest = artifact_reference(document.at("source_run_manifest"),
                                                     "SOURCE_RUN_MANIFEST", "/source_run_manifest");
    binding.shared_bundle =
        artifact_reference(document.at("shared_bundle"), "SOURCE_SHARED_BUNDLE", "/shared_bundle");
    binding.capability_evidence = artifact_reference(
        document.at("capability_evidence"), "RECEIVER_CAPABILITY_EVIDENCE", "/capability_evidence");
    // The bound schema, registry and journal artifacts must be the exact compiled bytes
    // this binary trusts.
    const auto schema_bytes = read_reference(base, binding.schema, "/schema");
    require(hash_hex(sha256(schema_bytes)) == receiver_schema_sha256(),
            ReceiverConfigError::schema_identity, "/schema",
            "receiver schema differs from the compiled baseline");
    const auto journal_bytes = read_reference(base, binding.journal_schema, "/journal_schema");
    require(hash_hex(sha256(journal_bytes)) == receiver_journal_schema_sha256(),
            ReceiverConfigError::schema_identity, "/journal_schema",
            "receiver journal schema differs from the compiled baseline");
    const auto registry_bytes =
        read_reference(base, binding.protocol_registry, "/protocol_registry");
    const auto registry = Json::parse(registry_bytes);
    require(registry.at("registry_version") == "atlas-md-receiver-protocol/1",
            ReceiverConfigError::schema_identity, "/protocol_registry",
            "unexpected receiver registry identity");
    require(registry.at("payload_schema_sha256").get<std::string>() ==
                hash_hex(sha256(journal_bytes)),
            ReceiverConfigError::schema_identity, "/protocol_registry",
            "registry binds different journal payload schema bytes");

    auto run = RunId::parse(document.at("run_id").get<std::string>());
    require(bool(run), ReceiverConfigError::receiver_config, "/run_id", "canonical ID required");
    binding.run = run.value();
    auto run_epoch = RunEpoch::make(positive_counter(document.at("run_epoch"), "/run_epoch"));
    auto config_epoch =
        ConfigEpoch::make(positive_counter(document.at("config_epoch"), "/config_epoch"));
    require(bool(run_epoch) && bool(config_epoch), ReceiverConfigError::receiver_config,
            "/run_epoch", "positive epochs required");
    binding.run_epoch = run_epoch.value();
    binding.config_epoch = config_epoch.value();
    binding.shared_bundle_root =
        hash_field(document.at("shared_bundle_root"), "/shared_bundle_root");
    binding.catalog_sha256 = hash_field(document.at("catalog_sha256"), "/catalog_sha256");
    binding.market_configuration_sha256 =
        hash_field(document.at("market_configuration_sha256"), "/market_configuration_sha256");
    binding.native_layout_sha256 =
        hash_field(document.at("native_layout_sha256"), "/native_layout_sha256");
    binding.native_byte_layout_sha256 =
        hash_field(document.at("native_byte_layout_sha256"), "/native_byte_layout_sha256");
    binding.native_source_sha256 =
        hash_field(document.at("native_source_sha256"), "/native_source_sha256");
    binding.clock_registry_sha256 =
        hash_field(document.at("clock_registry_sha256"), "/clock_registry_sha256");
    binding.scenario_sha256 = hash_field(document.at("scenario_sha256"), "/scenario_sha256");
    binding.receiver_binary_sha256 =
        hash_field(document.at("receiver_binary_sha256"), "/receiver_binary_sha256");
    binding.receiver_build_sha256 =
        hash_field(document.at("receiver_build_sha256"), "/receiver_build_sha256");

    // The existing contract-only source load runs first and performs the exact artifact
    // validation; the companion never repeats or weakens it.
    const auto bundle_bytes = read_reference(base, binding.shared_bundle, "/shared_bundle");
    (void)bundle_bytes;
    auto source = load_shared_bundle(base / binding.shared_bundle.path);
    require(bool(source), ReceiverConfigError::source_admission, "/shared_bundle",
            "source shared bundle failed its own admission");
    const auto &configuration = source.value()->configuration;
    require(configuration.v2 != nullptr, ReceiverConfigError::source_admission, "/shared_bundle",
            "a v2 or v3 source configuration is required");
    // Exact identity binding: run, epochs and the validated shared index root.
    require(configuration.run == binding.run, ReceiverConfigError::hash_mismatch, "/run_id",
            "companion run differs from the admitted source run");
    require(configuration.epoch == binding.run_epoch, ReceiverConfigError::hash_mismatch,
            "/run_epoch", "companion run epoch differs from the source");
    require(configuration.config == binding.config_epoch, ReceiverConfigError::hash_mismatch,
            "/config_epoch", "companion configuration epoch differs from the source");
    require(source.value()->root == binding.shared_bundle_root, ReceiverConfigError::hash_mismatch,
            "/shared_bundle_root", "companion root differs from the validated shared index root");
    // A tag-three source bundle may carry its run manifest (SOURCE_RUN_MANIFEST), whose hash
    // the publisher stamps into every mode-V2 recovery aggregate. It must be the exact
    // manifest this companion binds, or every aggregate would name a manifest this
    // receiver does not admit.
    for (const auto &artifact : source.value()->artifacts)
      if (artifact.role == "SOURCE_RUN_MANIFEST")
        require(artifact.hash == binding.source_run_manifest.hash &&
                    artifact.length == binding.source_run_manifest.length,
                ReceiverConfigError::hash_mismatch, "/source_run_manifest",
                "companion binds a different run manifest than the source bundle carries");
    // Each bound artifact hash must equal the artifact the source bundle admitted. The
    // market configuration hash is the shared bundle's own CONFIGURATION artifact,
    // which differs from the nested foundation reference in the inspected baseline.
    const auto admitted_hash = [&](const char *role, const std::string &path) {
      for (const auto &artifact : source.value()->artifacts)
        if (artifact.role == role)
          return artifact.hash;
      for (const auto &artifact : source.value()->foundation->artifacts)
        if (artifact.role == role)
          return artifact.hash;
      fail(ReceiverConfigError::hash_mismatch, path, "source bundle admitted no such artifact");
    };
    require(admitted_hash("CONFIGURATION", "/market_configuration_sha256") ==
                binding.market_configuration_sha256,
            ReceiverConfigError::hash_mismatch, "/market_configuration_sha256",
            "companion binds a different shared CONFIGURATION artifact");
    require(admitted_hash("CATALOG", "/catalog_sha256") == binding.catalog_sha256,
            ReceiverConfigError::hash_mismatch, "/catalog_sha256",
            "companion binds a different catalog artifact");
    require(admitted_hash("NATIVE_LAYOUT", "/native_layout_sha256") == binding.native_layout_sha256,
            ReceiverConfigError::hash_mismatch, "/native_layout_sha256",
            "companion binds a different native layout artifact");
    require(admitted_hash("NATIVE_BYTE_LAYOUT", "/native_byte_layout_sha256") ==
                binding.native_byte_layout_sha256,
            ReceiverConfigError::hash_mismatch, "/native_byte_layout_sha256",
            "companion binds a different native byte-layout descriptor");
    require(admitted_hash("CLOCK_REGISTRY", "/clock_registry_sha256") ==
                binding.clock_registry_sha256,
            ReceiverConfigError::hash_mismatch, "/clock_registry_sha256",
            "companion binds a different clock registry");
    require(admitted_hash("SCENARIO", "/scenario_sha256") == binding.scenario_sha256,
            ReceiverConfigError::hash_mismatch, "/scenario_sha256",
            "companion binds a different scenario artifact");
    require(admitted_hash("NATIVE_SCHEMA_SOURCE", "/native_source_sha256") ==
                binding.native_source_sha256,
            ReceiverConfigError::hash_mismatch, "/native_source_sha256",
            "companion binds a different retained native source");
    // The compiled layout constants and the admitted descriptor must describe the same
    // audited bytes, or the decoder would read a different layout than was audited.
    require(hash_hex(binding.native_layout_sha256) == layout_descriptor_sha256(),
            ReceiverConfigError::schema_identity, "/native_layout_sha256",
            "admitted layout differs from the compiled decoder constants");

    // Selection: a supported native incremental owner with both auxiliary streams.
    std::set<std::uint32_t> selected;
    for (const auto &value : document.at("selected_incremental_channels")) {
      const auto channel = value.get<std::uint32_t>();
      require(selected.insert(channel).second, ReceiverConfigError::channel_selection,
              "/selected_incremental_channels", "repeated channel selection");
      binding.selected_incremental_channels.push_back(ChannelId(channel));
    }
    require(std::is_sorted(binding.selected_incremental_channels.begin(),
                           binding.selected_incremental_channels.end()),
            ReceiverConfigError::channel_selection, "/selected_incremental_channels",
            "selection must be sorted and unique");
    // Every selected owner must be published by the source and must be a native owner.
    for (const auto channel : binding.selected_incremental_channels) {
      const auto owner =
          std::find_if(configuration.v2->native.begin(), configuration.v2->native.end(),
                       [&](const auto &n) { return n.incremental == channel; });
      require(owner != configuration.v2->native.end(), ReceiverConfigError::channel_selection,
              "/selected_incremental_channels", "channel is not a published native owner");
      require(std::find(configuration.v2->publication_channels.begin(),
                        configuration.v2->publication_channels.end(),
                        channel) != configuration.v2->publication_channels.end(),
              ReceiverConfigError::channel_selection, "/selected_incremental_channels",
              "channel is not published in the source selection");
      // Selecting an incremental stream implies receiving its definition and snapshot
      // streams, so both must be registered.
      for (const auto auxiliary : {owner->definition, owner->snapshot})
        require(std::any_of(configuration.v2->channels.begin(), configuration.v2->channels.end(),
                            [&](const auto &s) { return s.channel_id == auxiliary; }),
                ReceiverConfigError::channel_selection, "/selected_incremental_channels",
                "both auxiliary streams must be registered for a selected owner");
      // A build that does not support this owner cannot be admitted for it.
      require(std::find(capabilities.supported_incremental.begin(),
                        capabilities.supported_incremental.end(),
                        channel) != capabilities.supported_incremental.end(),
              ReceiverConfigError::capability_unavailable, "/selected_incremental_channels",
              "this binary reports no support for the selected owner");
    }

    // Canonical sources: exactly the union of the selected native allowlists, each
    // instrument once, on its own selected owner. No second native or LAB source for
    // that instrument may exist.
    std::map<std::array<std::uint8_t, 16>, ChannelId> expected;
    for (const auto &owner : configuration.v2->native)
      if (selected.contains(owner.incremental.value()))
        for (const auto &instrument : owner.instruments)
          require(expected.emplace(instrument.bytes(), owner.incremental).second,
                  ReceiverConfigError::canonical_source_scope, "/canonical_sources",
                  "one instrument is published by two selected owners");
    std::string previous;
    for (const auto &row : document.at("canonical_sources")) {
      const auto hex = row.at("instrument_id").get<std::string>();
      require(previous.empty() || hex > previous, ReceiverConfigError::canonical_source_scope,
              "/canonical_sources", "rows must be sorted by instrument and unique");
      previous = hex;
      auto instrument = InstrumentId::parse(hex);
      require(bool(instrument), ReceiverConfigError::receiver_config,
              "/canonical_sources/instrument_id", "canonical ID required");
      const auto channel = ChannelId(row.at("channel_id").get<std::uint32_t>());
      const auto found = expected.find(instrument.value().bytes());
      require(found != expected.end() && found->second == channel,
              ReceiverConfigError::canonical_source_scope, "/canonical_sources",
              "instrument must name its own selected owner");
      binding.canonical_sources.emplace(instrument.value().bytes(), channel);
    }
    require(binding.canonical_sources.size() == expected.size(),
            ReceiverConfigError::canonical_source_scope, "/canonical_sources",
            "canonical sources must be exactly the union of the selected allowlists");

    // Recoveries: one ordered row per selected owner, with the mode and the aggregate
    // schema the source itself binds.
    require(document.at("recoveries").size() == binding.selected_incremental_channels.size(),
            ReceiverConfigError::recovery_mode_mismatch, "/recoveries",
            "exactly one recovery row per selected owner is required");
    std::size_t index = 0;
    for (const auto &row : document.at("recoveries")) {
      ReceiverRecovery recovery;
      recovery.channel = ChannelId(row.at("channel_id").get<std::uint32_t>());
      require(recovery.channel == binding.selected_incremental_channels.at(index),
              ReceiverConfigError::recovery_mode_mismatch, "/recoveries/channel_id",
              "recovery rows must follow the selected owner order");
      ++index;
      const auto mode = row.at("mode").get<std::string>();
      if (mode == "LAB_ALRC_NATIVE_CUT_V2")
        recovery.mode = contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
      else
        require(mode == "LAB_ALRC_NATIVE_CUT_V1", ReceiverConfigError::recovery_mode_mismatch,
                "/recoveries/mode", "unknown native recovery mode");
      // The receiver cannot override the source's mode, so that comparison runs before
      // anything mode specific is parsed: a receiver-only V2 selection over a V1 source
      // binding must name the mode mismatch rather than a consequential role error.
      const auto owner =
          std::find_if(configuration.v2->native.begin(), configuration.v2->native.end(),
                       [&](const auto &n) { return n.incremental == recovery.channel; });
      require(owner != configuration.v2->native.end(), ReceiverConfigError::channel_selection,
              "/recoveries/channel_id", "unknown native owner");
      require(owner->recovery_mode == recovery.mode, ReceiverConfigError::recovery_mode_mismatch,
              "/recoveries/mode", "receiver mode differs from the admitted source binding");
      recovery.aggregate_schema_id = row.at("aggregate_schema_id").get<std::string>();
      const bool v2 = recovery.mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
      recovery.aggregate_schema = artifact_reference(
          row.at("aggregate_schema"), v2 ? "NATIVE_RECOVERY_SCHEMA" : "LEGACY_MARKET_SCHEMA",
          "/recoveries/aggregate_schema");
      const auto aggregate_bytes =
          read_reference(base, recovery.aggregate_schema, "/recoveries/aggregate_schema");
      if (v2) {
        // Mode V2 binds the exact aggregate schema bytes the source also bound.
        require(hash_hex(sha256(aggregate_bytes)) == wire::native_market_snapshot_schema_sha256(),
                ReceiverConfigError::schema_identity, "/recoveries/aggregate_schema",
                "aggregate schema differs from the compiled baseline");
        require(recovery.aggregate_schema_id ==
                    "https://atlasroute.invalid/contracts/native-market-snapshot-v2.schema.json",
                ReceiverConfigError::schema_identity, "/recoveries/aggregate_schema_id",
                "unexpected aggregate schema identity");
        require(owner->recovery_schema_hash.has_value() &&
                    *owner->recovery_schema_hash == recovery.aggregate_schema.hash,
                ReceiverConfigError::recovery_mode_mismatch, "/recoveries/aggregate_schema",
                "source binding names different aggregate schema bytes");
      } else {
        // Mode V1 binds the released shared-v2 schema fragment that defines the legacy
        // aggregate, which keeps the legacy path explicit rather than implicit.
        require(recovery.aggregate_schema_id ==
                    "https://atlasroute.invalid/contracts/shared-v2.schema.json#/$defs/"
                    "MarketSnapshot",
                ReceiverConfigError::schema_identity, "/recoveries/aggregate_schema_id",
                "legacy mode must name the released shared-v2 MarketSnapshot fragment");
        require(!owner->recovery_schema_hash.has_value(),
                ReceiverConfigError::recovery_mode_mismatch, "/recoveries/aggregate_schema",
                "a legacy binding must carry no aggregate schema hash");
      }
      binding.recoveries.push_back(std::move(recovery));
    }

    // Optional members, materialized to their defaults when omitted.
    if (document.contains("startup_policy"))
      binding.startup_policy = document.at("startup_policy") == "FROM_PACKET_ONE"
                                   ? StartupPolicy::from_packet_one
                                   : StartupPolicy::midstream_snapshot;
    if (document.contains("transport_mode"))
      binding.transport_mode = document.at("transport_mode") == "TEST_MULTICAST"
                                   ? TransportMode::test_multicast
                                   : TransportMode::manifest_unicast;
    if (document.contains("peer_addresses")) {
      std::string prior;
      for (const auto &value : document.at("peer_addresses")) {
        const auto address = value.get<std::string>();
        require(prior.empty() || address > prior, ReceiverConfigError::receiver_config,
                "/peer_addresses", "addresses must be sorted and unique");
        prior = address;
        binding.peer_addresses.push_back(address);
      }
    } else
      // The component fixture's default peer allowlist is loopback; a private-network
      // address must be declared explicitly.
      binding.peer_addresses = {"127.0.0.1"};
    if (document.contains("multicast_bindings"))
      for (const auto &row : document.at("multicast_bindings")) {
        ReceiverMulticastBinding entry;
        entry.channel = ChannelId(row.at("channel_id").get<std::uint32_t>());
        entry.path =
            row.at("path") == "A" ? contracts::ObservationPath::a : contracts::ObservationPath::b;
        entry.group_address = row.at("group_address").get<std::string>();
        entry.interface_address = row.at("interface_address").get<std::string>();
        entry.port = row.at("port").get<std::uint16_t>();
        binding.multicast_bindings.push_back(std::move(entry));
      }
    // A nonempty multicast list is required exactly for the test transport and
    // forbidden for the manifest unicast transport. Local multicast is an explicit test
    // binding; it never reinterprets a v2 unicast manifest.
    require((binding.transport_mode == TransportMode::test_multicast) ==
                !binding.multicast_bindings.empty(),
            ReceiverConfigError::receiver_config, "/multicast_bindings",
            "multicast bindings are required exactly for the test transport");
    if (binding.transport_mode == TransportMode::test_multicast) {
      // Every selected delivery path pair must be covered exactly once.
      std::set<std::pair<std::uint32_t, std::uint8_t>> covered;
      std::set<std::pair<std::string, std::uint16_t>> flows;
      for (const auto &row : binding.multicast_bindings) {
        require(covered.emplace(row.channel.value(), static_cast<std::uint8_t>(row.path)).second,
                ReceiverConfigError::receiver_config, "/multicast_bindings",
                "duplicate channel and path");
        require(flows.emplace(row.group_address, row.port).second,
                ReceiverConfigError::receiver_config, "/multicast_bindings",
                "duplicate destination tuple");
      }
      std::size_t required_flows = 0;
      for (const auto &owner : configuration.v2->native)
        if (selected.contains(owner.incremental.value()))
          // Three streams per owner, each with an A and a B path.
          required_flows += 6;
      require(covered.size() == required_flows, ReceiverConfigError::receiver_config,
              "/multicast_bindings", "every selected delivery path pair must be bound");
    }

    // The receiver's own clock tuple. A socket observation clock must be local
    // monotonic: declaring it virtual would place real latency in a virtual domain.
    const auto &clock = document.at("receiver_clock");
    auto host = HostId::parse(clock.at("host_id").get<std::string>());
    auto boot = BootId::parse(clock.at("boot_id").get<std::string>());
    require(bool(host) && bool(boot), ReceiverConfigError::clock_binding, "/receiver_clock",
            "canonical host and boot identities required");
    binding.receiver_clock.host = host.value();
    binding.receiver_clock.boot = boot.value();
    binding.receiver_clock.clock_id = clock.at("clock_id").get<std::uint32_t>();
    auto clock_epoch =
        ClockEpoch::make(positive_counter(clock.at("clock_epoch"), "/receiver_clock/clock_epoch"));
    require(bool(clock_epoch), ReceiverConfigError::clock_binding, "/receiver_clock/clock_epoch",
            "positive clock epoch required");
    binding.receiver_clock.epoch = clock_epoch.value();
    binding.receiver_clock.domain = clock.at("domain") == "VIRTUAL_LOGICAL"
                                        ? contracts::ClockDomain::virtual_logical
                                        : contracts::ClockDomain::local_monotonic;
    require(binding.transport_mode != TransportMode::manifest_unicast ||
                binding.receiver_clock.domain == contracts::ClockDomain::local_monotonic,
            ReceiverConfigError::clock_binding, "/receiver_clock/domain",
            "live reception requires a local monotonic observation clock");
    // The receiver host is the source topology's execution host, with that host's own
    // recorded boot identity. The receiver declares a distinct clock tuple rather than
    // relabelling a source clock as observed.
    require(binding.receiver_clock.host == configuration.topology.execution_host,
            ReceiverConfigError::clock_binding, "/receiver_clock/host_id",
            "receiver host must be the source execution host");
    const auto host_record =
        std::find_if(configuration.hosts.begin(), configuration.hosts.end(),
                     [&](const auto &h) { return h.host == binding.receiver_clock.host; });
    require(host_record != configuration.hosts.end() &&
                host_record->boot == binding.receiver_clock.boot,
            ReceiverConfigError::clock_binding, "/receiver_clock/boot_id",
            "receiver boot identity must be the source host record");
    // The receiver's clock tuple must not collide with an existing source registration.
    // The clock registry's own bytes were already bound by hash above, so its admitted
    // content is reused rather than re-read: the committed registry records virtual
    // clocks, and the receiver's local-monotonic tuple is a new declaration beside them.
    for (const auto &host : configuration.hosts)
      require(host.host != binding.receiver_clock.host ||
                  host.clock.value() != binding.receiver_clock.epoch.value() ||
                  binding.receiver_clock.clock_id != 1,
              ReceiverConfigError::clock_binding, "/receiver_clock/clock_id",
              "receiver clock would overwrite a registered source clock tuple");

    // Producers. Defaults are the next free committed values after the source's
    // execution, market and collector producers.
    if (document.contains("producers")) {
      bool seen_io = false;
      for (const auto &row : document.at("producers")) {
        ReceiverProducer producer;
        producer.core = row.at("role") == "CORE";
        require(producer.core != !seen_io || !seen_io, ReceiverConfigError::producer_collision,
                "/producers", "producers must be listed in IO then CORE order");
        if (!producer.core)
          seen_io = true;
        producer.producer = ProducerId(row.at("producer_id").get<std::uint32_t>());
        producer.prefix = positive_counter(row.at("prefix"), "/producers/prefix");
        binding.producers.push_back(producer);
      }
      require(binding.producers.size() == 2 && !binding.producers.front().core &&
                  binding.producers.back().core,
              ReceiverConfigError::producer_collision, "/producers",
              "exactly one IO and one CORE producer are required, in that order");
    } else
      binding.producers = {{false, ProducerId(4), 4}, {true, ProducerId(5), 5}};
    // Validate against the union of the source and effective producer registries: no
    // conflicting identity, prefix, owner or counter reuse. Source prefixes stay
    // unchanged.
    std::set<std::uint32_t> producer_ids;
    std::set<std::uint64_t> prefixes;
    for (const auto &existing : configuration.producers) {
      producer_ids.insert(existing.producer.value());
      prefixes.insert(existing.prefix);
    }
    for (const auto &producer : binding.producers) {
      require(producer_ids.insert(producer.producer.value()).second,
              ReceiverConfigError::producer_collision, "/producers/producer_id",
              "producer identity collides with the source registry");
      require(prefixes.insert(producer.prefix).second, ReceiverConfigError::producer_collision,
              "/producers/prefix", "generated-ID prefix collides with the source registry");
    }

    binding.limits = parse_limits(document.contains("limits") ? document.at("limits") : Json());
    binding.timers = parse_timers(document.contains("timers") ? document.at("timers") : Json());
    // The admitted recovery byte budget is the stricter of the companion's own limit and
    // the shared bundle's admitted ceiling; a larger representation ceiling is not
    // permission to exceed it.
    require(binding.limits.snapshot_bytes <= configuration.v2->admitted_recovery_bytes,
            ReceiverConfigError::bound_exceeded, "/limits/snapshot_bytes",
            "snapshot budget exceeds the shared bundle's admitted recovery bytes");

    // Capability evidence. A forged evidence file or a manifest state alone grants
    // nothing: the binary's own facts and the measured identity must agree.
    const auto evidence_bytes =
        read_reference(base, binding.capability_evidence, "/capability_evidence");
    const auto evidence = Json::parse(evidence_bytes);
    require(evidence.at("schema_version") == "atlas-md-receiver-capability/1" &&
                evidence.at("feature") == "cme-mdp3-engine-decoder" &&
                evidence.at("version") == "1",
            ReceiverConfigError::capability_unavailable, "/capability_evidence",
            "unexpected capability evidence identity");
    binding.evidence.tested = evidence.at("state") == "TESTED";
    binding.evidence.binary =
        hash_field(evidence.at("binary_sha256"), "/capability_evidence/binary_sha256");
    binding.evidence.build =
        hash_field(evidence.at("build_sha256"), "/capability_evidence/build_sha256");
    for (const auto &value : evidence.at("selected_incremental_channels"))
      binding.evidence.selected_incremental.push_back(ChannelId(value.get<std::uint32_t>()));
    for (const auto &value : evidence.at("acceptance_ids"))
      binding.evidence.acceptance_ids.push_back(value.get<std::string>());
    for (const auto &value : evidence.at("artifacts"))
      binding.evidence.artifacts.push_back(
          artifact_reference(value, "ACCEPTANCE_EVIDENCE", "/capability_evidence/artifacts"));
    // The evidence's hashes and subset must match the binding and the running binary.
    require(binding.evidence.binary == binding.receiver_binary_sha256 &&
                binding.evidence.build == binding.receiver_build_sha256,
            ReceiverConfigError::capability_unavailable, "/capability_evidence",
            "evidence hashes differ from the bound binary identity");
    require(binding.receiver_binary_sha256 == capabilities.binary &&
                binding.receiver_build_sha256 == capabilities.build,
            ReceiverConfigError::capability_unavailable, "/receiver_binary_sha256",
            "bound binary identity differs from the executing binary");
    for (const auto channel : binding.selected_incremental_channels)
      require(std::find(binding.evidence.selected_incremental.begin(),
                        binding.evidence.selected_incremental.end(),
                        channel) != binding.evidence.selected_incremental.end(),
              ReceiverConfigError::capability_unavailable,
              "/capability_evidence/selected_incremental_channels",
              "evidence does not cover a selected owner");

    // Build the immutable reference resolver for every selected owner. This is the last
    // cold step and it still opens nothing.
    std::vector<NativeReferenceResolver::OwnerBinding> owners;
    std::map<InstrumentId, MatchingPolicyId> effective_policies;
    std::size_t instruments = 0;
    for (const auto &owner : configuration.v2->native) {
      if (!selected.contains(owner.incremental.value()))
        continue;
      NativeReferenceResolver::OwnerBinding resolved;
      resolved.incremental = owner.incremental;
      const auto stream =
          std::find_if(configuration.v2->channels.begin(), configuration.v2->channels.end(),
                       [&](const auto &s) { return s.channel_id == owner.incremental; });
      require(stream != configuration.v2->channels.end(), ReceiverConfigError::channel_selection,
              "/selected_incremental_channels", "owner stream unresolved");
      resolved.segment = stream->segment_id;
      resolved.allowlist = owner.instruments;
      resolved.explicit_depth = 10;
      instruments += owner.instruments.size();
      owners.push_back(std::move(resolved));
    }
    auto resolver = NativeReferenceResolver::create(
        source.value()->foundation->catalog,
        CatalogRef{configuration.run, configuration.config,
                   source.value()->foundation->catalog->definitions().epoch,
                   binding.catalog_sha256},
        owners, effective_policies);
    require(bool(resolver), ReceiverConfigError::canonical_source_scope, "/canonical_sources",
            "immutable wire map could not be built");

    // Every source, reference, clock, producer and stream check has now passed, so the
    // total-memory check runs last and still before any socket.
    const auto budget = compute_budget(binding.limits, owners.size(), instruments);

    binding.effective_hash = sha256(canonical_receiver_binding(binding));

    ReceiverAdmission admission;
    admission.source = source.value();
    admission.streams = configuration.v2->channels;
    admission.resolver = resolver.value();
    admission.budget = budget;
    admission.reducer_limits.reorder_packets = binding.limits.reorder_packets;
    admission.reducer_limits.reorder_bytes = binding.limits.reorder_bytes;
    admission.reducer_limits.duplicate_cache_packets = binding.limits.duplicate_cache_packets;
    admission.reducer_limits.event_records = binding.limits.event_records;
    admission.reducer_limits.event_bytes = binding.limits.event_bytes;
    admission.reducer_limits.ab_repair_ns = binding.timers.ab_repair_ns;
    admission.reducer_limits.event_timeout_ns = binding.timers.event_timeout_ns;
    admission.reducer_limits.loop_freshness_multiplier = binding.timers.loop_freshness_multiplier;
    admission.recovery_limits.snapshot_bytes = binding.limits.snapshot_bytes;
    admission.recovery_limits.snapshot_chunks = binding.limits.snapshot_chunks;
    admission.recovery_limits.definition_bytes = binding.limits.definition_bytes;
    admission.recovery_limits.definition_instruments = binding.limits.definition_instruments;
    admission.recovery_limits.recovery_attempt_ns = binding.timers.recovery_attempt_ns;
    admission.recovery_limits.retry_backoff_ns = binding.timers.retry_backoff_ns;
    admission.recovery_limits.recovery_attempts = binding.timers.recovery_attempts;

    // Readiness outcome one: admitted and living. Sockets and the owner loop can run,
    // but books are still unsynchronized, so this is not receiver ready.
    admission.readiness.admitted = true;
    // Outcome two's cold preconditions: the binary's own tested decoder capability plus
    // TESTED evidence with at least one acceptance artifact. Everything else is a
    // runtime fact the component reports after synchronizing.
    admission.readiness.component_ready_possible = capabilities.engine_native_decoder_tested &&
                                                   binding.evidence.tested &&
                                                   !binding.evidence.artifacts.empty();
    if (!capabilities.engine_native_decoder_tested)
      admission.readiness.unready_reasons.push_back("DECODER_CAPABILITY_UNTESTED");
    if (!binding.evidence.tested)
      admission.readiness.unready_reasons.push_back("CAPABILITY_EVIDENCE_IMPLEMENTED_ONLY");
    if (binding.evidence.artifacts.empty())
      admission.readiness.unready_reasons.push_back("ACCEPTANCE_EVIDENCE_ABSENT");
    admission.readiness.unready_reasons.push_back("BOOKS_UNSYNCHRONIZED");
    // Outcome three: the component runner never reports full engine trading available.
    admission.readiness.engine_trading_ready = false;
    admission.readiness.unready_reasons.push_back("ENGINE_TRADING_UNAVAILABLE");
    for (const auto &recovery : binding.recoveries)
      if (recovery.mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v1)
        // Mode V1 cannot represent a never-updated instrument, so full-channel ALRC
        // installation is blocked for that owner until the B1 correction is bound.
        admission.readiness.unready_reasons.push_back("RECOVERY_LEGACY_MODE_V1");
    admission.binding = std::move(binding);
    return admission;
  } catch (const Invalid &invalid) {
    return Failure::failure(invalid.fault);
  } catch (const Json::exception &) {
    return Failure::failure(
        {ReceiverConfigError::receiver_config, "/companion", "malformed companion document"});
  } catch (const std::filesystem::filesystem_error &) {
    return Failure::failure(
        {ReceiverConfigError::file_io, "/companion", "companion path unavailable"});
  }
}

} // namespace atlas::market_data
