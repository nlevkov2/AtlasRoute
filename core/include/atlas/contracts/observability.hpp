// Trace, capture, clock, health and immutable archive contracts. Associations are
// many-to-many half-open byte ranges; they preserve retransmissions, original GENEVE
// bytes and explicit incompleteness. Synthetic fixtures are never captured evidence.
#pragma once
#include <atlas/contracts/execution.hpp>
namespace atlas::contracts {
enum class RunLifecycle : std::uint8_t {
  configured = 1,
  synchronizing = 2,
  ready = 3,
  running = 4,
  stopping = 5,
  draining = 6,
  sealed = 7,
  failed = 8
};
enum class TraceEdgeKind : std::uint8_t {
  causes = 1,
  uses_view = 2,
  authorizes = 3,
  delivers = 4,
  posts = 5,
  observes = 6,
  correction = 7,
  publication = 8
};
struct TraceNode {
  RunId run;
  HostId host;
  BootId boot;
  ProducerId producer;
  OwnerSeq sequence;
  TraceId id;
  std::optional<CoreSeq> core_sequence;
  std::uint16_t stage{};
  ClockStamp stamp;
  std::vector<EntityRef> entities;
  std::string outcome, reason;
  std::optional<ChannelCut> cut;
  std::optional<std::int64_t> value;
};
struct TraceEdge {
  TraceId source, destination;
  TraceEdgeKind kind{};
  CorrelationQuality quality{};
  std::string reason;
};
struct ConnectionKey {
  HostId host;
  BootId boot;
  std::string protocol, source_endpoint, destination_endpoint;
  ConnectionIncarnation incarnation;
  auto operator<=>(const ConnectionKey &) const = default;
};
struct StreamSpan {
  ConnectionKey connection;
  std::string direction;
  std::uint64_t begin{}, end{};
};
struct PacketRef {
  CaptureId capture;
  std::string interface, object_id;
  std::uint64_t ordinal{}, record_offset{}, data_offset{};
  std::uint32_t captured_length{}, original_length{}, outer_protocol_offset{},
      inner_protocol_offset{}, payload_offset{};
  std::string flow, direction, geneve_source, geneve_destination;
  std::vector<std::uint8_t> geneve_options;
  ClockStamp timestamp;
  std::string timestamp_method;
};
struct PacketRange {
  CaptureId capture;
  std::uint64_t packet_ordinal{}, begin{}, end{};
};
struct ByteAssociation {
  CommandId message;
  StreamSpan message_span;
  std::uint64_t message_begin{}, message_end{};
  PacketRange packet;
  CorrelationQuality quality{};
  std::string provenance, reason;
  bool retransmission{}, overlap{}, encrypted{};
};
struct Correlation {
  CommandId group;
  std::vector<EntityRef> private_events, public_events;
  CorrelationQuality quality{};
  std::string reason;
  std::vector<std::string> observable_fields;
};
struct RestObservation {
  ClockStamp poll_start, poll_end;
  std::optional<ClockStamp> source_as_of;
  std::optional<ChannelCut> source_cut;
  std::string freshness_reason;
};
struct Measurement {
  Environment environment{};
  MeasurementKind kind{};
  MeasurementSource source{};
  std::string timestamp_method, quality, reason;
  std::optional<DurationNs> value;
  std::optional<std::uint64_t> uncertainty_ns;
  std::optional<DurationNs> requested_hold;
  std::optional<ClockStamp> intended_release, actual_release;
  std::optional<DurationNs> scheduler_overshoot;
};
struct HealthRecord {
  RunId run;
  BootId boot;
  ProducerId producer;
  OwnerSeq sequence;
  ClockStamp observed;
  std::string component, scope, state, reason;
  std::uint64_t queue_high_water{}, pool_high_water{}, loss{}, sealed_watermark{}, spool_bytes{};
  std::string upload_state;
  std::optional<std::uint64_t> captured_length, original_length, drops;
  std::string counter_unavailable_reason, clock_quality;
};
struct ArchiveSegment {
  std::string role, path, object_id;
  ContentHash hash;
  std::uint64_t length{}, first_watermark{}, last_watermark{};
  bool sealed{}, uploaded{};
  std::string privacy, retention_policy;
};
struct RunResult {
  RunId run;
  ContentHash configuration_root;
  RunLifecycle lifecycle{};
  QualificationMode qualification{};
  Completeness packets{}, traces{};
  std::vector<ArchiveSegment> artifacts;
  std::vector<ChildId> unresolved_children;
  std::vector<ChannelCut> final_public_cuts;
  std::vector<std::string> quality_reasons;
  bool success{};
};
// Validate a sealed multi-parent DAG; unresolved references require explicit incomplete
// quality rather than silently dropping edges. No temporal ordering is inferred.
Check validate_trace(const std::vector<TraceNode> &nodes, const std::vector<TraceEdge> &edges,
                     Completeness completeness);
// Validate exact message-to-packet half-open ranges against original captured bytes.
Check validate(const ByteAssociation &association, const PacketRef &packet);
// Refuse proximity-only exact joins and inconsistent unmatched/ambiguous cardinality.
// Exact field provenance still belongs to the declared observable source profile.
Check validate(const Correlation &correlation);
// Check result claims respect qualification mode, sealed artifacts and unresolved tails.
Check validate(const RunResult &result);
} // namespace atlas::contracts
