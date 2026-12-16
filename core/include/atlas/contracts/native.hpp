// Version-two native publication contracts. These owned records flatten one native
// incremental binding and its auxiliary feeds into independent sequence domains.
// Validation is pure: it neither opens sockets nor promotes another binary's
// capability. LAB wire identities and primary instrument channel IDs stay intact.
#pragma once
#include <atlas/core/config.hpp>
#include <optional>

namespace atlas::contracts {
enum class FeedKind { incremental, definition, snapshot };
enum class ConsumerRole { simulator_publisher, engine_trading };
// Native ALRC recovery aggregate mode. V1 is the released legacy output, whose
// instrument cuts copy a native RptSeq into a positive-counter field and therefore
// cannot represent a never-updated instrument. V2 is the versioned correction: the
// aggregate names report baselines explicitly and admits zero as NEVER_UPDATED. The
// ALRC carrier wire version and the SBE schema are unchanged by either mode.
enum class NativeRecoveryMode : std::uint8_t {
  lab_alrc_native_cut_v1 = 1,
  lab_alrc_native_cut_v2 = 2
};
// Return the exact serialized spelling of a recovery mode.
const char *native_recovery_mode_name(NativeRecoveryMode mode) noexcept;
struct NativeBinding {
  ChannelId incremental, definition, snapshot, source;
  std::string layout_id;
  ContentHash layout_hash;
  std::vector<InstrumentId> instruments;
  EndpointBinding definition_a, definition_b, snapshot_a, snapshot_b;
  std::uint64_t definition_interval_ns{}, snapshot_interval_ns{};
  std::uint32_t max_datagram_bytes = 1420;
  // Owned recovery-mode binding. Legacy tag-one and tag-two loader branches supply
  // mode V1 and no schema hash; a tag-three binding selects the mode explicitly.
  NativeRecoveryMode recovery_mode = NativeRecoveryMode::lab_alrc_native_cut_v1;
  // Exact SHA-256 of the native recovery aggregate schema. Required exactly for mode
  // V2 and absent for mode V1, so a legacy binding cannot carry a schema hash and a
  // V2 binding cannot omit one.
  std::optional<ContentHash> recovery_schema_hash;
};
struct ResolvedChannelStream {
  ChannelId channel_id;
  ChannelEpoch channel_epoch;
  SegmentId segment_id;
  FeedKind feed_kind;
  ChannelId incremental_channel_id;
  EndpointBinding path_a, path_b;
};
struct NativeReadiness {
  bool audited = false;
  bool publisher_tested = false;
  bool engine_decoder_tested = false;
  std::vector<ChannelId> enabled_publication, enabled_engine;
};
// Reserve all delivery IDs globally, validate source/flow/endpoint ownership and
// flatten auxiliary feeds. Failure returns no partially resolved registry.
Result<std::vector<ResolvedChannelStream>, ValidationError>
resolve_channel_streams(const std::vector<ChannelBinding> &channels,
                        const std::vector<NativeBinding> &native, ContentHash layout_hash);
struct ScenarioLimits {
  std::uint64_t file_bytes = 8388608, horizon_ns = 86400000000000ULL,
                max_delay_ns = 3600000000000ULL, max_jitter_ns = 3600000000000ULL,
                max_outage_ns = 3600000000000ULL, max_stall_ns = 5000000000ULL,
                pending_feed_bytes = 16777216;
  std::uint32_t event_count = 65536, event_payload_bytes = 4096, order_refs = 65536,
                json_depth = 32, report_fault_count = 1000000, pending_kernel_events = 262144,
                resting_orders = 8192, pending_feed_packets = 8192;
};
struct V2RunConfiguration {
  std::vector<InstrumentId> instruments;
  std::vector<ProfileId> profiles;
  std::vector<ChannelId> publication_channels, engine_channels;
  std::vector<NativeBinding> native;
  std::vector<ResolvedChannelStream> channels;
  std::string correction_policy, correction_fee_policy, futures_cash_policy;
  std::uint32_t source_clock_id{};
  ContentHash effective_configuration_hash;
  // Bound scenario format N of atlas-scenario/N: 1, or 2 under a tag-three owning
  // contract only. Selects the trusted scenario schema artifact and parser definition.
  unsigned scenario_format = 1;
  ScenarioLimits limits;
  // Source audit/capability facts populated only by exact-artifact admission.
  std::size_t admitted_recovery_bytes = 1048576;
  bool native_audited = false, publisher_tested = false;
  std::optional<std::uint64_t> native_utc_origin;
};
// Validate selected definitions, recipe closure and distinct stream references.
// This is structural admission and never substitutes for consumer readiness.
Result<bool, ValidationError> validate_v2_selection(const RunManifest &run, const Catalog &catalog);
// Check a consumer's own tested capability and selection against resolved streams.
// Decoder readiness is deliberately independent of publisher readiness.
Result<bool, ValidationError>
validate_native_readiness(const std::vector<ResolvedChannelStream> &streams,
                          const NativeReadiness &capability, ConsumerRole role);
} // namespace atlas::contracts
