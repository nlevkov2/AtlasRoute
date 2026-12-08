// Receiver-specific closed configuration, admission and readiness outcomes.
//
// Purpose and responsibilities
//   Own the companion `ReceiverRunBinding`: its typed projection, its exact-artifact
//   admission against an already validated source shared bundle, the materialization
//   of every default, the canonical effective hash, the worst-case memory budget, and
//   the three separately named readiness outcomes.
//
// Role in the architecture
//   Cold startup boundary of the receiver component. It runs entirely before any
//   socket exists: every source, reference, clock, producer, stream and total-memory
//   check completes first, and a failure opens nothing. It admits a receiver role
//   only; it cannot promote a full engine, copy simulator publisher capabilities, or
//   edit a source run artifact.
//
// Ownership and assumptions
//   * The companion binds the exact source run-manifest hash and shared-bundle root.
//     Existing manifests need no companion file and are unchanged for their existing
//     users; existing loaders reject this companion as an unknown root.
//   * Capability facts are owned by the binary, not by JSON. A manifest or an evidence
//     file can never grant a feature the compiled binary does not report, and
//     `IMPLEMENTED` evidence supports unready component development only.
//   * The effective identity is `SHA256(canonical(materialized binding))`. It is an
//     output property rather than a self-hash field inside the document, so inserting
//     it would change it.
//   * Three readiness outcomes are reported separately and are never conflated:
//     admitted/living, receiver component ready, and engine trading ready. The
//     component runner always reports full engine trading unavailable.
#pragma once
#include <atlas/contracts/native.hpp>
#include <atlas/core/config.hpp>
#include <atlas/market_data/book_store.hpp>
#include <atlas/market_data/receiver.hpp>
#include <atlas/market_data/recovery.hpp>
#include <atlas/market_data/reference_resolver.hpp>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable receiver-configuration fault codes, exported in evidence and journals. The
// names are the specification's §9.6 vocabulary.
enum class ReceiverConfigError : std::uint16_t {
  none = 0,
  // A selected channel is not a supported native incremental owner, or its auxiliary
  // streams are not both registered.
  channel_selection = 1,
  // The canonical per-instrument source table is not exactly the union of the selected
  // native allowlists, each instrument once, on its own selected owner.
  canonical_source_scope = 2,
  // The companion's recovery mode disagrees with the source binding, or a mode-V2
  // selection sits on a tag-two source manifest.
  recovery_mode_mismatch = 3,
  // A schema artifact has the expected identity but different bytes.
  schema_identity = 4,
  // A bound hash differs from the artifact actually admitted by the source bundle.
  hash_mismatch = 5,
  // The receiver clock tuple conflicts with the source registry, or a socket clock is
  // declared virtual.
  clock_binding = 6,
  // A producer identity, prefix or owner collides with the source registry.
  producer_collision = 7,
  // An unknown field, a zero timeout, a noncanonical number or an overflow.
  receiver_config = 8,
  // The computed worst-case memory exceeds the admitted global budget.
  bound_exceeded = 9,
  // Required binary-owned capability or acceptance evidence is unavailable.
  capability_unavailable = 10,
  // An artifact could not be read, or its length or hash did not match.
  file_io = 11,
  // The referenced source run manifest or shared bundle did not validate.
  source_admission = 12
};
// Return the stable spelling used in journals, evidence and tests.
const char *receiver_config_error_name(ReceiverConfigError error) noexcept;

// One admission failure with the exact JSON field path that refused.
struct ReceiverConfigFault {
  ReceiverConfigError error = ReceiverConfigError::none;
  std::string path, detail;
};

// How the receiver may anchor native event counting. Mirrors the serialized enum.
using StartupPolicy = ReceiverReducer::StartupPolicy;

// Which transport the selected delivery flows use.
enum class TransportMode : std::uint8_t {
  // The admitted v2 manifest's UDP unicast destinations. Production simulator evidence
  // requires this mode.
  manifest_unicast = 1,
  // An explicit local multicast test binding with its own sender and flow map. It does
  // not reinterpret a unicast manifest and claims no live multicast support.
  test_multicast = 2
};
// Return the stable spelling used in journals, evidence and tests.
const char *transport_mode_name(TransportMode value) noexcept;

// Serialized limits of specification §9.5, after every default is materialized.
struct ReceiverLimits {
  std::uint32_t market_descriptors = 4096, recovery_control_descriptors = 256;
  std::uint32_t reorder_packets = 256, successor_packets = 256;
  std::uint64_t reorder_bytes = 1048576, successor_bytes = 1048576;
  std::uint32_t duplicate_cache_packets = 512;
  std::uint64_t event_bytes = 1048576;
  std::uint32_t event_records = 16384;
  std::uint64_t definition_bytes = 1048576;
  std::uint32_t definition_instruments = 128;
  std::uint64_t snapshot_bytes = 1048576;
  std::uint32_t snapshot_chunks = 32;
  std::uint32_t core_batch_descriptors = 64;
  std::uint64_t pool_bytes = 134217728, immutable_bytes = 8388608;
  std::uint32_t immutable_generations = 8, reader_leases = 32;
};

// Serialized timers of specification §9.5, after every default is materialized.
struct ReceiverTimers {
  std::uint64_t ab_repair_ns = 2000000;
  std::uint64_t event_timeout_ns = 100000000;
  std::uint32_t loop_freshness_multiplier = 3;
  std::uint64_t recovery_attempt_ns = 2000000000;
  std::array<std::uint64_t, 2> retry_backoff_ns{100000000, 200000000};
  // Changing the retry cardinality is a receiver-policy version change.
  std::uint32_t recovery_attempts = 3;
  std::uint64_t drain_timeout_ns = 5000000000;
};

// One selected owner's recovery binding.
struct ReceiverRecovery {
  ChannelId channel;
  contracts::NativeRecoveryMode mode = contracts::NativeRecoveryMode::lab_alrc_native_cut_v1;
  // The aggregate schema identity and the exact bytes bound under its own role.
  std::string aggregate_schema_id;
  ArtifactReference aggregate_schema;
};

// One explicit local multicast test flow.
struct ReceiverMulticastBinding {
  ChannelId channel;
  contracts::ObservationPath path{};
  std::string group_address, interface_address;
  std::uint16_t port = 0;
};

// The receiver's own local clock tuple. It is a distinct declaration, never a relabel
// of a source clock: the committed publisher registry records virtual clocks and those
// facts must remain virtual.
struct ReceiverClock {
  HostId host;
  BootId boot;
  std::uint32_t clock_id = 0;
  ClockEpoch epoch;
  contracts::ClockDomain domain = contracts::ClockDomain::local_monotonic;
};

// One registered receiver producer identity and its generated-ID prefix.
struct ReceiverProducer {
  // IO owns physical observations; CORE owns the sole input-admission order.
  bool core = false;
  ProducerId producer;
  std::uint64_t prefix = 0;
};

// Binary-owned capability evidence, as the companion references it.
struct ReceiverCapabilityEvidence {
  // IMPLEMENTED supports explicitly unready component development; only TESTED can
  // support live component readiness.
  bool tested = false;
  ContentHash binary, build;
  std::vector<ChannelId> selected_incremental;
  std::vector<std::string> acceptance_ids;
  std::vector<ArtifactReference> artifacts;
};

// The companion binding after validation and default materialization.
struct ReceiverRunBinding {
  // Exact artifact references the companion binds.
  ArtifactReference schema, protocol_registry, journal_schema, source_run_manifest, shared_bundle,
      capability_evidence;
  RunId run;
  RunEpoch run_epoch;
  ConfigEpoch config_epoch;
  ContentHash shared_bundle_root;
  ContentHash catalog_sha256, market_configuration_sha256, native_layout_sha256,
      native_byte_layout_sha256, native_source_sha256, clock_registry_sha256, scenario_sha256;
  std::vector<ChannelId> selected_incremental_channels;
  // Exactly one canonical state and volume source per instrument. In a dual-format run
  // the native and LAB representations of one trade may not both add benchmark volume.
  std::map<std::array<std::uint8_t, 16>, ChannelId> canonical_sources;
  std::vector<ReceiverRecovery> recoveries;
  StartupPolicy startup_policy = StartupPolicy::midstream_snapshot;
  TransportMode transport_mode = TransportMode::manifest_unicast;
  std::vector<std::string> peer_addresses;
  std::vector<ReceiverMulticastBinding> multicast_bindings;
  ReceiverClock receiver_clock;
  std::vector<ReceiverProducer> producers;
  ContentHash receiver_binary_sha256, receiver_build_sha256;
  ReceiverCapabilityEvidence evidence;
  ReceiverLimits limits;
  ReceiverTimers timers;
  // `SHA256(canonical(materialized binding))`, computed after defaults are inserted.
  // It is an output property, not a field of the document.
  ContentHash effective_hash;
};

// Binary-owned capability facts. These come from compiled code, never from JSON.
//
// A service must report its actual implemented and tested selection. These facts never
// promote source or layout metadata, and they never stand in for another binary's
// declaration.
struct ReceiverCapabilities {
  // The receiver's own decoder/reducer feature, as this build actually tested it.
  bool engine_native_decoder_tested = false;
  // Native incremental owners this build supports at all.
  std::vector<ChannelId> supported_incremental;
  // Measured identity of the running binary and its build inputs.
  ContentHash binary, build;
};

// The exact worst-case memory reservation, computed with checked size arithmetic from
// measured object sizes rather than from a maximum-variant estimate.
struct ReceiverBudget {
  std::size_t ingress_blocks = 0, comparison_blocks = 0, reorder_blocks = 0;
  std::size_t event_slots = 0, successor_blocks = 0, recovery_candidates = 0;
  std::size_t definition_candidates = 0, immutable_generations = 0, descriptors = 0;
  std::size_t total = 0;
  // Generation pool slots and outstanding leases derived from the immutable
  // reservation and measured sizes, with at least two publishable generations.
  std::uint32_t publishable_generations = 0, reader_leases = 0;
};

// The three separately named readiness outcomes.
struct ReceiverReadiness {
  // 1: configuration, hashes, source, layout and transport validated; sockets and the
  // owner loop can run. Books may still be unsynchronized. This is not receiver ready.
  bool admitted = false;
  // 2: the receiver component's own tested capability, verified definitions, an exact
  // baseline, LIVE and VALID views and no unresolved fault. Computed at runtime; cold
  // admission can only report whether its preconditions hold.
  bool component_ready_possible = false;
  // 3: the core's conjunction of receiver availability with sessions, OMS, risk,
  // ledger, publication fences, correction recovery and explicit resume. The component
  // runner always reports this unavailable.
  bool engine_trading_ready = false;
  // Stable codes naming every reason a higher outcome is not yet available.
  std::vector<std::string> unready_reasons;
};

// A complete admission result. Holding one means every cold check passed.
struct ReceiverAdmission {
  std::shared_ptr<const SharedContractBundle> source;
  ReceiverRunBinding binding;
  std::vector<contracts::ResolvedChannelStream> streams;
  std::shared_ptr<const NativeReferenceResolver> resolver;
  ReceiverBudget budget;
  ReceiverReadiness readiness;
  // Per-owner reducer and recovery limits, materialized from the serialized binding.
  ReceiverReducer::Limits reducer_limits;
  RecoveryCoordinator::Limits recovery_limits;
};

// Validate the companion binding and admit a receiver role.
//
// Order matters and is enforced: the existing contract-only source load and exact
// artifact validation run first, then the audited source and layout checks, the
// publication selection, the receiver-owned capability checks, the selected native
// allowlists, the effective policies, the recovery mode and schema availability, the
// clock identities, the producer registry union, and finally every memory and endpoint
// limit. No socket is opened on any path, including a failing one.
//
// This returns receiver-role admission only. It never calls the engine-trading manifest
// loader with an invented tested flag, copies simulator publisher capabilities, or
// mutates a manifest string to bypass a gate.
Result<ReceiverAdmission, ReceiverConfigFault>
admit_receiver(const std::filesystem::path &companion, const ReceiverCapabilities &capabilities);

// Return the canonical serialization of a materialized binding.
//
// Canonical form is compact UTF-8 with object keys sorted by unsigned byte order, no
// BOM, no trailing newline, no insignificant whitespace, integers in minimal decimal
// spelling and large numbers as the specified decimal strings. Hashing these exact
// bytes yields the receiver's effective identity.
std::string canonical_receiver_binding(const ReceiverRunBinding &binding);

// Return the exact SHA-256 of the trusted companion schema bytes this binary accepts.
std::string receiver_schema_sha256();
// Return the exact SHA-256 of the trusted receiver journal payload schema bytes.
std::string receiver_journal_schema_sha256();

} // namespace atlas::market_data
