// Pure validation of owned scenario actions. Validation preserves array order and
// refuses forward/reused references before runtime scheduling. Transport faults
// require actual selected delivery support; virtual matching cannot silently omit
// them. Prices and immutable catalog economics require the later admission loader.
#include <algorithm>
#include <atlas/contracts/scenario.hpp>
#include <map>
#include <set>
#include <type_traits>

namespace atlas::contracts {
namespace {
struct Invalid {
  ValidationError error;
};
// Refuse an entire immutable scenario with the original zero-based event path.
void require(bool condition, const char *code, const std::string &path) {
  if (!condition)
    throw Invalid{{code, path, "invalid shared scenario"}};
}
// Resolve selected references without inventing a simulator endpoint or instrument.
template <class T> bool selected(const std::vector<T> &values, const T &value) {
  return std::find(values.begin(), values.end(), value) != values.end();
}
} // namespace
// Validate deterministic references and bounded fault semantics before publication.
Result<bool, ValidationError> validate_scenario_events(const Scenario &scenario,
                                                       const ScenarioSupport &support) {
  try {
    require(scenario.events.size() <= 65536 && scenario.native_depth <= 2, "BOUND_EXCEEDED",
            "/events");
    std::map<std::string, std::uint64_t> placed;
    std::set<std::string> cancelled;
    for (std::size_t i = 0; i < scenario.events.size(); ++i) {
      const auto &event = scenario.events[i];
      const auto path = "/events/" + std::to_string(i);
      require(event.time_ns <= 86400000000000ULL, "BOUND_EXCEEDED", path + "/time_ns");
      std::visit(
          [&](const auto &action) {
            using T = std::decay_t<decltype(action)>;
            if constexpr (std::is_same_v<T, ScenarioPlace>) {
              require(!action.ref.empty() && action.ref.size() <= 64 &&
                          std::all_of(action.ref.begin(), action.ref.end(),
                                      [](unsigned char c) {
                                        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                                               (c >= '0' && c <= '9') || c == '_' || c == ':' ||
                                               c == '-';
                                      }),
                      "SCENARIO_REFERENCE", path + "/ref");
              require(placed.emplace(action.ref, event.time_ns).second, "SCENARIO_REFERENCE",
                      path + "/ref");
              require(selected(support.instruments, action.instrument), "UNKNOWN_REFERENCE",
                      path + "/instrument");
              require(action.quantity > 0 && action.display >= 0 &&
                          action.display <= action.quantity && action.lmm <= 1000,
                      "QUANTITY_DOMAIN", path + "/quantity");
            } else if constexpr (std::is_same_v<T, ScenarioCancel>) {
              const auto prior = placed.find(action.ref);
              require(prior != placed.end() && prior->second <= event.time_ns &&
                          cancelled.insert(action.ref).second,
                      "SCENARIO_REFERENCE", path + "/ref");
            } else if constexpr (std::is_same_v<T, ScenarioState>) {
              require(selected(support.instruments, action.instrument), "UNKNOWN_REFERENCE",
                      path + "/instrument");
              require(action.state != TradingState::unknown, "SCENARIO_STATE", path + "/state");
            } else if constexpr (std::is_same_v<T, ScenarioCorrect>) {
              require(selected(support.endpoints, action.endpoint), "UNKNOWN_REFERENCE",
                      path + "/endpoint");
            } else {
              require(support.live_transport || support.metadata_only, "UNSUPPORTED_CAPABILITY",
                      path + "/fault");
              if constexpr (std::is_same_v<T, FeedFault>) {
                const auto stream =
                    std::find_if(support.streams.begin(), support.streams.end(),
                                 [&](const auto &s) { return s.channel_id == action.channel; });
                require(stream != support.streams.end() && stream->feed_kind == action.feed,
                        "CHANNEL_SELECTION", path + "/channel");
                require(action.loss_bp <= 10000 && action.delay_ns <= 3600000000000ULL &&
                            action.jitter_ns <= 3600000000000ULL,
                        "BOUND_EXCEEDED", path + "/fault");
              } else if constexpr (std::is_same_v<T, EndpointFault>) {
                require(selected(support.endpoints, action.endpoint), "UNKNOWN_REFERENCE",
                        path + "/endpoint");
                // Count faults (FENCE_DROP counts fences) share the report-count bound.
                const bool count = action.kind == EndpointFault::Kind::report_drop ||
                                   action.kind == EndpointFault::Kind::report_duplicate ||
                                   action.kind == EndpointFault::Kind::fence_drop;
                require(action.value <= (count ? 1000000ULL : 3600000000000ULL), "BOUND_EXCEEDED",
                        path + "/fault");
              } else if constexpr (std::is_same_v<T, StallFault>) {
                require(action.duration_ns <= 5000000000ULL, "BOUND_EXCEEDED",
                        path + "/duration_ns");
              }
            }
          },
          event.action);
    }
    return true;
  } catch (const Invalid &e) {
    return Result<bool, ValidationError>::failure(e.error);
  }
}
} // namespace atlas::contracts
