#pragma once

#include <atlas/contracts/api.hpp>
#include <atlas/contracts/execution.hpp>
#include <atlas/queues/spsc.hpp>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace atlas::api {

inline constexpr std::size_t kMaxRequestBodyBytes = 64u * 1024u;
inline constexpr std::size_t kPreAdmissionCapacity = 1024u;
inline constexpr std::size_t kIdempotencyOrdinaryCapacity = 98976u;
inline constexpr std::size_t kIdempotencyReservedSafetyCapacity = 1024u;
inline constexpr std::size_t kIdempotencyTotalCapacity =
    kIdempotencyOrdinaryCapacity + kIdempotencyReservedSafetyCapacity;
inline constexpr std::size_t kRetainedSseEvents = 10000u;
inline constexpr std::size_t kEventQueueCapacity = 1024u;
inline constexpr std::size_t kMaxSseSubscriberPendingBytes = 1024u * 1024u;

// Bounded trivial descriptors transferred across Boost.Lockfree SPSC lanes.
struct CommandDescriptor {
  std::uint32_t slot{};
  std::uint64_t generation{};
};
struct OutcomeDescriptor {
  std::uint32_t slot{};
  std::uint64_t generation{};
};
struct EventDescriptor {
  std::uint32_t slot{};
  std::uint64_t sequence{};
};

static_assert(std::is_trivially_copyable_v<CommandDescriptor> && sizeof(CommandDescriptor) <= 64);
static_assert(std::is_trivially_copyable_v<OutcomeDescriptor> && sizeof(OutcomeDescriptor) <= 64);
static_assert(std::is_trivially_copyable_v<EventDescriptor> && sizeof(EventDescriptor) <= 64);

struct AuthPrincipal {
  std::string client_id;
  std::string scope;
};

using AuthValidator = std::function<std::optional<AuthPrincipal>(std::string_view bearer_token)>;

// Owned request payload held in the fixed pre-admission pool. Raw auth tokens never enter here.
struct CommandSlot {
  contracts::CoreOperation operation{};
  std::string authenticated_client_id;
  std::string authenticated_scope;
  RunEpoch run_epoch;
  std::string operation_resource;
  std::string resource_id;
  std::string idempotency_key;
  std::string client_request_id;
  std::optional<std::string> original_if_match;
  std::string body;
};

// Owned core response written into the same slot before pushing OutcomeDescriptor back to API.
struct OutcomeSlot {
  std::uint16_t http_status{200};
  std::string content_type{"application/json"};
  std::string body;
  std::optional<std::string> etag;
  std::string problem_code;
  std::string problem_detail;
  std::string problem_field;
  std::optional<std::uint64_t> retry_after_ms;
  bool commit_idempotency{false};
};

// Owned public event written by core and copied into API's retained SSE history.
struct PublicEventSlot {
  PublicCursor cursor;
  std::string event_type{"update"};
  std::string payload_json;
};

// Lock-free SPSC bridge between the single API reactor thread and the single Core thread.
struct ApiBridge {
  queues::SpscQueue<CommandDescriptor, kPreAdmissionCapacity> api_to_core_commands;
  queues::SpscQueue<OutcomeDescriptor, kPreAdmissionCapacity> core_to_api_outcomes;
  queues::SpscQueue<EventDescriptor, kEventQueueCapacity> core_to_api_events;
  queues::StopLatch stop_latch;

  std::array<CommandSlot, kPreAdmissionCapacity> command_slots{};
  std::array<OutcomeSlot, kPreAdmissionCapacity> outcome_slots{};
  std::array<PublicEventSlot, kEventQueueCapacity> event_slots{};

  // Core-side helper: publish a public event onto the SPSC event lane.
  bool core_publish_event(const PublicEventSlot &event) {
    const std::uint32_t slot = static_cast<std::uint32_t>(core_event_write_cursor_ % kEventQueueCapacity);
    event_slots[slot] = event;
    if (!core_to_api_events.try_push(EventDescriptor{slot, event.cursor.sequence.value()})) {
      return false;
    }
    ++core_event_write_cursor_;
    return true;
  }

private:
  std::uint64_t core_event_write_cursor_{0};
};

struct ServerConfig {
  std::string bind_address{"127.0.0.1"};
  std::uint16_t port{0};
  RunId run_id;
  RunEpoch run_epoch;
  std::string run_scope{"SIMULATION_ONLY"};
  std::size_t max_request_body_bytes{kMaxRequestBodyBytes};
  std::size_t idempotency_ordinary_capacity{kIdempotencyOrdinaryCapacity};
  std::size_t idempotency_reserved_safety_capacity{kIdempotencyReservedSafetyCapacity};
  std::size_t retained_sse_events{kRetainedSseEvents};
  std::size_t max_sse_subscriber_pending_bytes{kMaxSseSubscriberPendingBytes};
  std::uint32_t poll_interval_us{250};
  AuthValidator auth_validator;
};

// Build an RFC 7807 Problem JSON payload conforming to contracts/shared-v1.schema.json#/$defs/Problem.
std::string build_problem_json(std::uint16_t status, std::string_view code,
                               std::string_view title, std::string_view detail,
                               std::string_view instance, const RunId &run_id,
                               std::string_view field = {},
                               std::optional<std::uint64_t> retry_after_ms = std::nullopt);

class ApiServer {
public:
  ApiServer(ServerConfig config, ApiBridge &bridge);
  ~ApiServer();

  ApiServer(const ApiServer &) = delete;
  ApiServer &operator=(const ApiServer &) = delete;

  // Bind socket and start the dedicated single-threaded Boost.Asio reactor.
  void start();
  // Stop accepting, close active sessions, and join the reactor thread.
  void stop();

  std::uint16_t bound_port() const noexcept;
  bool is_ready() const noexcept;

private:
  struct Impl;
  std::shared_ptr<Impl> impl_;;
};

} // namespace atlas::api
