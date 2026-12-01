// Shared operational vocabulary, ownership descriptors and clock/causal identities.
// Imports Task 1A units without changing their values or implicit conversion rules.
// Explicit enum numbers are the v1 domain registry; wire mappings of pre-existing
// Task 1A enums are separate. No record grants permission to mutate core state.
#pragma once
#include <atlas/core/config.hpp>
#include <optional>
#include <variant>
#include <vector>
namespace atlas::contracts {
#define ATLAS_CONTRACT_ID(name)                                                                    \
  struct name##Tag {};                                                                             \
  using name = OpaqueId<name##Tag>
ATLAS_CONTRACT_ID(EventId);
ATLAS_CONTRACT_ID(ObservationId);
ATLAS_CONTRACT_ID(SnapshotId);
ATLAS_CONTRACT_ID(FenceId);
ATLAS_CONTRACT_ID(ReportId);
ATLAS_CONTRACT_ID(AccountId);
ATLAS_CONTRACT_ID(ClientId);
ATLAS_CONTRACT_ID(MappingId);
ATLAS_CONTRACT_ID(CaptureId);
ATLAS_CONTRACT_ID(AttemptId);
ATLAS_CONTRACT_ID(ConflictId);
#undef ATLAS_CONTRACT_ID
enum class Coverage : std::uint8_t { complete = 1, partial = 2, unavailable = 3 };
enum class SearchStatus : std::uint8_t {
  optimal_in_stated_universe = 1,
  infeasible_in_stated_universe = 2,
  feasible_budget_limit = 3,
  no_feasible_found_within_budget = 4,
  stale_input = 5,
  invalid_input = 6
};
enum class OpportunityKind : std::uint8_t {
  direct = 1,
  disseminated_implied = 2,
  local_derived = 3
};
enum class Actionability : std::uint8_t {
  native_verified = 1,
  lab_native = 2,
  analytical_only = 3
};
enum class BookDomain : std::uint8_t {
  explicit_book = 1,
  disseminated_implied = 2,
  local_derived = 3
};
enum class Validity : std::uint8_t { valid = 1, stale = 2, invalid = 3 };
enum class SynchronizationState : std::uint8_t {
  unsynchronized = 1,
  live = 2,
  gap_detected = 3,
  snapshot_pending = 4,
  applying_successors = 5,
  failed = 6
};
enum class ClockDomain : std::uint8_t {
  local_monotonic = 1,
  utc_realtime = 2,
  exchange_reported = 3,
  virtual_logical = 4
};
enum class MeasurementKind : std::uint8_t {
  observed_local = 1,
  observed_cross_clock = 2,
  exchange_reported = 3,
  inferred = 4,
  virtual_simulated = 5
};
enum class MeasurementSource : std::uint8_t {
  engine = 1,
  marketlab = 2,
  collector = 3,
  provider = 4
};
enum class Completeness : std::uint8_t { complete = 1, incomplete = 2, unknown = 3 };
enum class CorrelationQuality : std::uint8_t {
  exact = 1,
  aggregated = 2,
  inferred = 3,
  ambiguous = 4,
  unmatched = 5
};
struct ClockStamp {
  HostId host;
  BootId boot;
  std::uint32_t clock_id{};
  ClockEpoch epoch;
  ClockDomain domain{};
  std::int64_t value_ns{};
  std::optional<MappingId> mapping;
};
struct ClockMapping {
  MappingId id;
  ClockStamp monotonic, realtime;
  std::int64_t valid_from{}, valid_until{};
  std::uint64_t offset_error_ns{}, drift_error_ns{}, version{};
  std::string timescale, leap_smear;
};
struct Interval {
  std::optional<DurationNs> value;
  std::optional<std::uint64_t> uncertainty_ns;
  MeasurementKind kind{};
  std::string quality, reason;
};
// Exact local differences require equal host/boot/clock/epoch/domain. Incompatible
// clocks produce an absent interval; mapping is an explicit separate operation.
Interval local_interval(const ClockStamp &start, const ClockStamp &end);
// Map two local monotonic observations to a common documented realtime timescale.
// Negative apparent cross-clock differences remain signed with summed uncertainty.
Interval mapped_interval(const ClockStamp &start, const ClockStamp &end,
                         const ClockMapping &start_mapping, const ClockMapping &end_mapping);
struct ChannelCut {
  ChannelId channel;
  ChannelEpoch epoch;
  PacketSeq packet;
  std::uint32_t message_ordinal{};
  std::uint64_t event_ordinal{};
  auto operator<=>(const ChannelCut &) const = default;
};
struct PublicationFence {
  FenceId id;
  std::vector<ChannelCut> watermarks;
};
// Compare exact event-end watermarks within one channel epoch. A later message in
// the same packet is significant; epochs never order numerically across a reset.
bool covers(const ChannelCut &committed, const ChannelCut &required) noexcept;
struct EntityRef {
  std::string kind;
  RunId run;
  CommandId id;
};
struct CausalRef {
  TraceId node;
  std::string role;
};
struct WorkBudget {
  std::uint64_t nodes{}, tuple_pops{}, pushes{}, bytes{};
};
struct CoverageRecord {
  Coverage status{};
  ContentHash universe;
  std::string scope;
  std::uint32_t searched_levels{}, composition_depth{};
  std::uint64_t examined{}, remaining{};
  std::vector<std::string> truncation_reasons;
};
// Native quantities retain the imported contract/share/spot domains even when a
// resource row uses the generic protocol term "quantity steps".
using NativeQuantity = std::variant<ContractQty, ShareQty, SpotReportQty>;
// Read native step counts only at explicit validation/serialization boundaries.
inline std::int64_t native_steps(const NativeQuantity &quantity) noexcept {
  return std::visit([](const auto &value) { return value.value(); }, quantity);
}
struct PoolHandle {
  std::uint32_t pool{}, slot{};
  std::uint64_t generation{}, owner{}, bytes{};
  auto operator<=>(const PoolHandle &) const = default;
};
// Only owned payloads or generation-checked handles cross a boundary. In particular
// neither spans nor pointers to mutable books appear in this envelope.
template <class Payload> struct OwnedEnvelope {
  RunId run;
  ConfigEpoch config;
  ContentHash config_hash;
  ProducerId producer;
  BootId boot;
  OwnerSeq owner_sequence;
  CommandId id;
  std::uint16_t payload_version{1};
  std::vector<CausalRef> causes;
  std::variant<Payload, PoolHandle> payload;
};
struct DispatchToken {
  RunId run;
  BootId boot;
  std::uint64_t parent_version{};
  ReservationId reservation;
  std::uint64_t dispatch_fence_generation{};
};
// Return a stable structured error for a malformed operational record.
using Check = Result<bool, ValidationError>;
Check invalid(std::string code, std::string path, std::string detail);
} // namespace atlas::contracts
