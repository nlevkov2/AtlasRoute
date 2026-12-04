// Cold-start immutable bundle/run configuration loading and exact-byte identities.
// JSON parsing stays private to config.cpp; filesystem paths are a cold startup boundary.
// This public interface
// exposes owned typed values and stable code/path errors, never parser-owned references.
// Material v2 selection and accounting metadata is owned separately from v1 values.
#pragma once
#include <atlas/core/catalog.hpp>
#include <filesystem>
namespace atlas {
namespace contracts {
struct V2RunConfiguration;
}
enum class Environment { synthetic_market, historical_observation, replay_driven_simulation };
enum class ClockMode { virtual_time, socket_monotonic };
enum class QualificationMode { captured_qualification, correctness_only, overhead_control };
enum class Protocol {
  lab_gateway_v1,
  lab_md_v1,
  documented_subset,
  udp_unicast,
  tcp,
  http,
  sse,
  websocket,
  https,
  geneve
};
struct AdmittedBounds {
  std::uint32_t instruments = 128, mbp_levels = 10, searched_levels = 5, recipes = 256,
                local_depth = 2;
  std::uint32_t primitive_sources = 32, resources = 64, strategy_legs = 26, candidates = 8192,
                parents = 64, children = 256;
  std::uint32_t native_choices = 12, proxies = 1, wave_atoms = 256, search_nodes = 10000,
                schedule_bins = 60;
  std::uint64_t frame_bytes = 65536, config_bytes = 8388608, event_bytes = 1048576,
                records_per_event = 16384;
  std::uint64_t successor_packets = 256, pool_bytes = 134217728;
};
struct EndpointBinding {
  EndpointId id;
  SegmentId segment;
  std::string address;
  std::uint16_t port{};
  Protocol protocol;
  SessionId session;
  SessionEpoch session_epoch;
  ConnectionIncarnation connection;
};
struct ChannelBinding {
  ChannelId id;
  SegmentId segment;
  ChannelEpoch epoch;
  EndpointBinding path_a, path_b, recovery;
  std::string format;
};
struct TransportLimits {
  std::uint32_t gateway_queue{}, report_retention{}, replay_batch{}, heartbeat_misses{},
      new_credit_rate{}, new_credit_burst{}, control_credit_rate{}, control_credit_burst{};
  std::uint32_t api_body_bytes{}, api_connections{}, api_command_queue{}, api_retained_events{},
      api_subscriber_bytes{}, idempotency_entries{}, safety_keys{};
  std::uint32_t planning_jobs{}, trace_queue{}, event_queue{}, retry_limit{}, catchup_limit{};
  DurationNs heartbeat, report_timeout, proxy_stale, retry, capture_health;
  std::string staleness_policy, retry_policy, catchup_policy;
};
struct PrngStream {
  std::string name, algorithm, version;
  std::uint64_t seed{}, stream{};
};
struct InitialPosition {
  InstrumentId instrument;
  QuantityDomain domain;
  std::int64_t steps{};
};
struct AccountSnapshot {
  Money futures_cash, broker_cash;
  std::vector<InitialPosition> positions;
};
struct AccountLimits {
  Money margin_cap, fee_cap;
  Money gross_cap; // Cash-valued account gross exposure, with an explicit currency key.
  std::vector<RiskRow> stress;
};
struct ProducerPrefix {
  ProducerId producer;
  std::uint64_t prefix{};
  std::string owner;
};
struct HostIdentity {
  std::string role;
  HostId host;
  BootId boot;
  ClockEpoch clock;
  std::string clock_domain;
};
struct CaptureConfiguration {
  std::string scope, storage_reference;
  std::uint32_t retention_days{};
  std::uint64_t spool_bytes{};
  std::vector<ProducerId> expected_health;
  std::string failure_policy;
};
struct SoftwareIdentity {
  std::string contract_version, config_version, revision, dirty_tree, toolchain;
  ContentHash software, build, lock;
};
struct ArtifactReference {
  std::string role, path;
  std::uint64_t length{};
  ContentHash hash;
};
// Complete immutable metadata for eventual trading runs. Actual operational schema
// bindings are supplied in 1B; absence is an error rather than an empty hash/default.
struct TopologyConfiguration {
  HostId execution_host, market_host, collector_host;
  std::string consumer_vpc_reference, producer_vpc_reference, mirroring_mode, mirror_transport,
      api_access;
  bool archive_private{};
};
struct RunManifest {
  std::shared_ptr<const contracts::V2RunConfiguration> v2;
  SoftwareIdentity software;
  RunId run;
  RunEpoch epoch;
  ConfigEpoch config;
  Environment environment;
  ClockMode clock_mode;
  QualificationMode qualification;
  std::vector<ArtifactReference> artifacts;
  AdmittedBounds bounds;
  std::vector<EndpointBinding> segments;
  EndpointBinding broker;
  std::vector<ChannelBinding> channels;
  EndpointBinding websocket, rest, external_api;
  TransportLimits transport;
  std::vector<PrngStream> streams;
  std::string tie_order;
  AccountSnapshot authoritative, client;
  AccountLimits account_limits;
  std::vector<std::string> parent_restrictions;
  std::vector<ProducerPrefix> producers;
  std::vector<HostIdentity> hosts;
  TopologyConfiguration topology;
  CaptureConfiguration capture;
  std::vector<std::string> secret_references;
};
struct FoundationBundle {
  std::shared_ptr<const Catalog> catalog;
  RunManifest configuration;
  std::vector<ArtifactReference> artifacts;
  ContentHash root;
  std::string canonical_index;
};
// Dependency-complete operational artifact binding layered on immutable Task 1A data.
struct SharedContractBundle {
  std::shared_ptr<const FoundationBundle> foundation;
  RunManifest configuration;
  std::vector<ArtifactReference> artifacts;
  ContentHash root;
};
// Validate a named closed operational JSON schema and return canonical typed JSON.
Result<std::string, ValidationError> validate_shared_json(std::string_view kind,
                                                          std::string_view bytes);
// Verify shared schemas, wire registry, native declarations and nested financial bundle.
// A successful CONTRACT_ONLY load never starts or authorizes trading services.
Result<std::shared_ptr<const SharedContractBundle>, ValidationError>
load_shared_bundle(const std::filesystem::path &path);
// Validate an entire self-contained CONTRACT_ONLY bundle atomically, including hashes.
Result<std::shared_ptr<const FoundationBundle>, ValidationError>
load_foundation_bundle(const std::filesystem::path &path);
// Validate the full trading-run manifest shape/references. No service is started and
// a contract-only capability cannot be promoted to trading readiness.
enum class RunConsumer { contract_only, simulator_publisher, engine_trading };
Result<RunManifest, ValidationError>
load_run_manifest(const std::filesystem::path &path,
                  RunConsumer consumer = RunConsumer::engine_trading);
// Binary-owned tested capabilities, supplied by code rather than manifest JSON.
// A service must list its actual supported selection; these facts never promote
// source/layout metadata or another binary's engine decoder declaration.
struct CompiledRunCapabilities {
  bool simulator_publisher_tested = false, native_publisher_tested = false;
  bool engine_trading_tested = false, engine_native_decoder_tested = false;
  bool live_scenario_faults_tested = false;
  std::vector<InstrumentId> instruments;
  std::vector<ProfileId> profiles;
};
// Admit a role only against both exact artifacts and its own binary-owned support.
Result<RunManifest, ValidationError> load_run_manifest(const std::filesystem::path &path,
                                                       RunConsumer consumer,
                                                       const CompiledRunCapabilities &capabilities);
// Emit a non-sending canonical typed development projection of the validated economics.
std::string describe_bundle(const FoundationBundle &bundle);
// SHA-256 over exact bytes; source config formatting intentionally changes identity.
ContentHash sha256(std::string_view bytes) noexcept;
// Canonical lowercase 64-digit content identity, distinct from 128-bit IDs.
std::string hash_hex(ContentHash hash);
// Parse a mandatory nonempty SHA-256 reference; all-zero placeholders are invalid.
Result<ContentHash> parse_hash(std::string_view text) noexcept;
// Normalize JSON semantic request fields and original headers for identity tests only.
// This pure helper does not implement commands, HTTP admission or an idempotency store.
Result<std::string, ValidationError> canonical_semantic_json(std::string_view json);
} // namespace atlas
