// Owned shared scenario representation for atlas-scenario/1 and /2. Future scenario inputs
// are configuration/restricted truth and never authorize engine trading decisions.
// Events preserve file index for deterministic equal-time ordering. Pure validation
// checks reference lifetime and compiled envelopes without opening runtime services.
#pragma once
#include <atlas/contracts/native.hpp>
#include <variant>

namespace atlas::contracts {
struct ScenarioPlace {
  std::string ref;
  InstrumentId instrument;
  Side side;
  Rational price;
  std::int64_t quantity{}, display{};
  bool day = false;
  std::uint16_t lmm{};
};
struct ScenarioCancel {
  std::string ref;
};
struct ScenarioState {
  InstrumentId instrument;
  TradingState state;
};
struct ScenarioCorrect {
  EndpointId endpoint;
  std::optional<Rational> price;
};
struct FeedFault {
  ChannelId channel;
  FeedKind feed;
  enum class Path { a, b, both } path;
  std::uint32_t loss_bp{};
  std::uint64_t delay_ns{}, jitter_ns{};
};
struct EndpointFault {
  enum class Kind {
    disconnect,
    outage,
    report_delay,
    report_duplicate,
    report_drop,
    partial_write,
    forwarding_hold,
    // atlas-scenario/2 only. FENCE_DROP: the next `value` children of the endpoint that
    // trade and end are never fenced; `value` replaces any remaining budget, so 0 cancels
    // drops not yet spent. LATE_GROUP: the endpoint's latest client execution is repeated
    // after its terminal report (value unused, 0).
    fence_drop,
    late_group
  } kind;
  EndpointId endpoint;
  std::uint64_t value{};
};
struct StaleHoldingsFault {
  bool stale = false;
};
struct StallFault {
  std::uint64_t duration_ns{};
};
using ScenarioAction = std::variant<ScenarioPlace, ScenarioCancel, ScenarioState, ScenarioCorrect,
                                    FeedFault, EndpointFault, StaleHoldingsFault, StallFault>;
struct ScenarioEvent {
  std::uint64_t time_ns{};
  ScenarioAction action;
};
struct ScenarioBackground {
  std::string stream_name;
  std::vector<std::pair<InstrumentId, std::uint32_t>> instruments;
  std::uint32_t shock_down_bp = 1000, shock_up_bp = 1000, add_bp = 1000, cancel_bp = 500,
                marketable_bp = 200;
  std::int64_t min_lots = 1, max_lots = 5, min_ticks = 1, max_ticks = 5;
  std::uint32_t initial_levels = 10, orders_per_level = 2;
  std::uint64_t add_latency_ms = 0;
};
struct ScenarioPublicFeeds {
  bool conflated = false;
  std::uint64_t interval_ns = 100000000, delay_ns = 0, jitter_ns = 0;
};
struct Scenario {
  ContentHash exact_bytes_hash;
  std::vector<ScenarioEvent> events;
  unsigned native_depth = 1;
  bool reversed_ties = false;
  std::map<InstrumentId, MatchingPolicyId> matching;
  std::optional<ScenarioBackground> background;
  std::optional<ScenarioPublicFeeds> public_feeds;
  ContentHash effective_configuration_hash;
};
struct ScenarioSupport {
  bool live_transport = false;
  std::vector<InstrumentId> instruments;
  std::vector<EndpointId> endpoints;
  std::vector<ResolvedChannelStream> streams;
  bool metadata_only = false; // topology validation grants no executable transport capability
};
// Load exact manifest-bound bytes with pre-read size, trusted shape, units/reference,
// capability and aggregate checks. The returned immutable object owns all values.
Result<std::shared_ptr<const Scenario>, ValidationError>
load_scenario_artifact(const std::filesystem::path &path, const Catalog &catalog,
                       const RunManifest &manifest, const ScenarioSupport &compiled_support);
// Validate owned event references, monotonic cancellation prerequisites, horizon,
// per-event control bounds and the selected transport capability. No event executes.
Result<bool, ValidationError> validate_scenario_events(const Scenario &scenario,
                                                       const ScenarioSupport &support);
} // namespace atlas::contracts
