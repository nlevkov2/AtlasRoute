// AtlasRoute HTTP/SSE API adapter implementation (atlas_api); see atlas/api/server.hpp.
//
// Purpose: the single-threaded reactor behind ApiServer. It routes /v1 requests, authenticates
// bearer tokens (the raw token never enters a CommandSlot), enforces the non-evicting
// idempotency table and the api-behavior-v1 retry order, admits commands into fixed
// pre-admission slots over the SPSC lane, writes core outcomes back as JSON or RFC 7807
// Problems, and fans retained public events out to SSE subscribers with per-subscriber
// pending-byte bounds. All Impl state is touched only on the reactor thread.
#include <atlas/api/server.hpp>

#include <boost/asio/bind_executor.hpp>
#include <boost/asio/dispatch.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/steady_timer.hpp>
#include <boost/asio/write.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace atlas::api {
namespace {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

// Reason phrase used as the Problem title for the statuses this adapter emits.
std::string_view default_title_for_status(std::uint16_t status) {
  switch (status) {
  case 400:
    return "Bad Request";
  case 409:
    return "Conflict";
  case 410:
    return "Gone";
  case 412:
    return "Precondition Failed";
  case 422:
    return "Unprocessable Entity";
  case 429:
    return "Too Many Requests";
  case 503:
    return "Service Unavailable";
  default:
    return "Error";
  }
}

// Request target without its query string.
std::string_view strip_query(std::string_view target) {
  const auto q = target.find('?');
  return q == std::string_view::npos ? target : target.substr(0, q);
}

// Raw (not percent-decoded) value of the first `key=` query parameter, if present.
std::optional<std::string> extract_query_param(std::string_view target, std::string_view key) {
  const auto q = target.find('?');
  if (q == std::string_view::npos)
    return std::nullopt;
  std::string_view query = target.substr(q + 1);
  while (!query.empty()) {
    const auto amp = query.find('&');
    const auto part = amp == std::string_view::npos ? query : query.substr(0, amp);
    const auto eq = part.find('=');
    if (eq != std::string_view::npos && part.substr(0, eq) == key) {
      return std::string(part.substr(eq + 1));
    }
    if (amp == std::string_view::npos)
      break;
    query.remove_prefix(amp + 1);
  }
  return std::nullopt;
}

// Non-empty path segments, ignoring repeated slashes.
std::vector<std::string_view> split_path(std::string_view path) {
  std::vector<std::string_view> segs;
  std::size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/')
      ++i;
    const std::size_t start = i;
    while (i < path.size() && path[i] != '/')
      ++i;
    if (i > start)
      segs.push_back(path.substr(start, i - start));
  }
  return segs;
}

// Token from an `Authorization: Bearer <token>` header; nullopt if absent or malformed.
std::optional<std::string_view> extract_bearer_token(const http::request<http::string_body> &req) {
  auto it = req.find(http::field::authorization);
  if (it == req.end())
    return std::nullopt;
  std::string_view val(it->value().data(), it->value().size());
  constexpr std::string_view kPrefix = "Bearer ";
  if (val.size() <= kPrefix.size() || val.substr(0, kPrefix.size()) != kPrefix)
    return std::nullopt;
  return val.substr(kPrefix.size());
}

// Header value as a string, or empty when the header is absent.
std::string header_string(const http::request<http::string_body> &req, std::string_view name) {
  auto it = req.find(name);
  if (it == req.end())
    return {};
  return std::string(it->value().data(), it->value().size());
}

// Canonical JSON dump used to compare idempotent retries semantically (key order ignored);
// a body that is not JSON is compared byte for byte.
std::string normalize_json_or_raw(std::string_view body) {
  if (body.empty())
    return {};
  auto parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
  if (parsed.is_discarded())
    return std::string(body);
  return parsed.dump();
}

struct RouteMatch {
  contracts::CoreOperation operation{};
  std::string resource_id;
  bool mutating{false};
  bool safety_eligible{false};
  bool requires_if_match{false};
};

// Map a /v1 method and path to its core operation and its idempotency/If-Match rules.
std::optional<RouteMatch> match_v1_route(http::verb method, std::string_view path) {
  const auto segs = split_path(path);
  if (segs.size() < 2 || segs[0] != "v1")
    return std::nullopt;

  if (segs.size() == 2 && segs[1] == "snapshot" && method == http::verb::get) {
    return RouteMatch{contracts::CoreOperation::read_snapshot, "", false, false, false};
  }
  if (segs.size() == 2 && segs[1] == "instruments" && method == http::verb::get) {
    return RouteMatch{contracts::CoreOperation::read_projection, "instruments", false, false,
                      false};
  }
  if (segs.size() == 3 && segs[1] == "instruments" && segs[2] == "definitions" &&
      method == http::verb::post) {
    return RouteMatch{contracts::CoreOperation::create_definition, "", true, false, false};
  }
  if (segs.size() == 4 && segs[1] == "instruments" && segs[3] == "rfq" &&
      method == http::verb::post) {
    return RouteMatch{contracts::CoreOperation::request_rfq, std::string(segs[2]), true, false,
                      false};
  }
  if (segs.size() == 2 && segs[1] == "instructions" && method == http::verb::post) {
    return RouteMatch{contracts::CoreOperation::submit_parent, "", true, false, false};
  }
  if (segs.size() == 3 && segs[1] == "instructions" && method == http::verb::get) {
    return RouteMatch{contracts::CoreOperation::read_projection, std::string(segs[2]), false, false,
                      false};
  }
  if (segs.size() == 4 && segs[1] == "instructions") {
    const std::string id(segs[2]);
    if (segs[3] == "configuration" && method == http::verb::get) {
      return RouteMatch{contracts::CoreOperation::read_projection, id, false, false, false};
    }
    if (segs[3] == "configuration" && method == http::verb::patch) {
      return RouteMatch{contracts::CoreOperation::amend_paused_parent, id, true, false, true};
    }
    if (segs[3] == "orders" && method == http::verb::get) {
      return RouteMatch{contracts::CoreOperation::read_projection, id, false, false, false};
    }
    if (segs[3] == "pause" && method == http::verb::post) {
      return RouteMatch{contracts::CoreOperation::pause_parent, id, true, true, false};
    }
    if (segs[3] == "resume" && method == http::verb::post) {
      return RouteMatch{contracts::CoreOperation::resume_parent, id, true, false, false};
    }
    if (segs[3] == "cancel" && method == http::verb::post) {
      return RouteMatch{contracts::CoreOperation::cancel_parent, id, true, true, false};
    }
  }
  return std::nullopt;
}

struct StoredIdempotencyRecord {
  std::string semantic_body;
  std::optional<std::string> original_if_match;
  bool committed{false};
  std::uint16_t http_status{200};
  std::string content_type{"application/json"};
  std::string body{};
  std::optional<std::string> etag{};
};

struct RetainedEvent {
  PublicCursor cursor;
  std::string encoded_cursor;
  std::string sse_frame;
};

// One SSE frame: id, event type and single-line JSON data, terminated by a blank line.
std::string format_sse_frame(std::string_view cursor, std::string_view event_type,
                             std::string_view payload_json) {
  std::string out;
  out.reserve(cursor.size() + event_type.size() + payload_json.size() + 32);
  out.append("id: ");
  out.append(cursor);
  out.append("\nevent: ");
  out.append(event_type);
  out.append("\ndata: ");
  out.append(payload_json);
  out.append("\n\n");
  return out;
}

} // namespace

// Build the RFC 7807 Problem body declared in server.hpp.
std::string build_problem_json(std::uint16_t status, std::string_view code, std::string_view title,
                               std::string_view detail, std::string_view instance,
                               const RunId &run_id, std::string_view field,
                               std::optional<std::uint64_t> retry_after_ms) {
  nlohmann::json j;
  j["type"] = "urn:atlasroute:problem:" + std::string(code);
  j["title"] = title.empty() ? std::string(default_title_for_status(status)) : std::string(title);
  j["status"] = status;
  j["detail"] = std::string(detail);
  j["instance"] = instance.empty() ? "/" : std::string(instance);
  j["code"] = std::string(code);
  j["run_id"] = run_id.valid() ? run_id.hex() : std::string(32, '0');
  if (!field.empty()) {
    j["field"] = std::string(field);
  }
  if (retry_after_ms.has_value()) {
    j["retry_after_ms"] = std::to_string(*retry_after_ms);
  }
  return j.dump();
}

struct ApiServer::Impl : std::enable_shared_from_this<ApiServer::Impl> {
  struct HttpSession;
  struct SseSubscriber;

  struct InFlightRequest {
    std::uint64_t generation{};
    std::shared_ptr<HttpSession> session;
    std::string target;
    bool keep_alive{false};
    unsigned version{11};
    std::optional<std::string> idempotency_map_key;
  };

  ServerConfig config;
  ApiBridge &bridge;
  asio::io_context ioc{1};
  tcp::acceptor acceptor{ioc};
  asio::steady_timer poll_timer{ioc};
  std::thread reactor_thread;
  std::atomic<std::uint16_t> bound_port_val{0};
  std::atomic<bool> running{false};

  // Pre-admission slot allocator (owned exclusively by the single reactor thread).
  std::vector<std::uint32_t> free_slots;
  std::array<std::optional<InFlightRequest>, kPreAdmissionCapacity> in_flight;
  std::uint64_t next_generation{1};

  // Idempotency table (never evicts during an active run).
  std::unordered_map<std::string, StoredIdempotencyRecord> idempotency_table;
  std::size_t ordinary_keys_used{0};
  std::size_t safety_keys_used{0};

  // Retained SSE history and active subscribers.
  std::deque<RetainedEvent> retained_events;
  PublicCursor latest_cursor{};
  std::uint64_t first_retained_seq{0};
  std::vector<std::shared_ptr<SseSubscriber>> sse_subscribers;

  Impl(ServerConfig cfg, ApiBridge &br) : config(std::move(cfg)), bridge(br) {
    free_slots.reserve(kPreAdmissionCapacity);
    for (std::uint32_t i = static_cast<std::uint32_t>(kPreAdmissionCapacity); i > 0; --i) {
      free_slots.push_back(i - 1);
    }
    latest_cursor.run = config.run_id;
    latest_cursor.epoch = config.run_epoch;
  }

  struct SseSubscriber : std::enable_shared_from_this<SseSubscriber> {
    tcp::socket socket;
    std::size_t max_pending_bytes;
    std::deque<std::string> queue;
    std::size_t pending_bytes{0};
    bool writing{false};
    bool closed{false};
    bool close_after_flush{false};

    SseSubscriber(tcp::socket &&sock, std::size_t max_pending)
        : socket(std::move(sock)), max_pending_bytes(max_pending) {}

    // Queue bytes for this subscriber; exceeding the pending-byte bound disconnects it.
    void enqueue_raw(std::string data) {
      if (closed)
        return;
      if (pending_bytes + data.size() > max_pending_bytes) {
        trigger_overflow_disconnect();
        return;
      }
      pending_bytes += data.size();
      queue.push_back(std::move(data));
      if (!writing)
        do_write();
    }

    // Overflow: send a gap event then close when idle, or close at once if a write is stalled.
    void trigger_overflow_disconnect() {
      if (closed)
        return;
      if (!writing) {
        // Socket is idle: send an explicit gap notification then close.
        queue.clear();
        pending_bytes = 0;
        std::string gap = "event: gap\ndata: {\"reason\":\"SUBSCRIBER_OVERFLOW\"}\n\n";
        pending_bytes = gap.size();
        queue.push_back(std::move(gap));
        close_after_flush = true;
        do_write();
      } else {
        // Socket write is already backpressured/stalled: disconnect immediately to protect memory.
        force_close();
      }
    }

    // Close the socket and drop everything queued (idempotent).
    void force_close() {
      if (closed)
        return;
      closed = true;
      queue.clear();
      pending_bytes = 0;
      beast::error_code ec;
      socket.shutdown(tcp::socket::shutdown_both, ec);
      socket.close(ec);
    }

    // Write the queue head; the completion handler continues with the next frame.
    void do_write() {
      if (closed || queue.empty()) {
        writing = false;
        return;
      }
      writing = true;
      auto self = shared_from_this();
      asio::async_write(socket, asio::buffer(queue.front()),
                        [self](beast::error_code ec, std::size_t bytes_written) {
                          if (self->closed)
                            return;
                          if (ec) {
                            self->force_close();
                            return;
                          }
                          if (self->pending_bytes >= bytes_written)
                            self->pending_bytes -= bytes_written;
                          else
                            self->pending_bytes = 0;
                          if (!self->queue.empty())
                            self->queue.pop_front();
                          if (self->close_after_flush && self->queue.empty()) {
                            self->force_close();
                            return;
                          }
                          if (!self->queue.empty()) {
                            self->do_write();
                          } else {
                            self->writing = false;
                          }
                        });
    }
  };

  struct HttpSession : std::enable_shared_from_this<HttpSession> {
    std::shared_ptr<Impl> server;
    beast::tcp_stream stream;
    beast::flat_buffer buffer;
    std::optional<http::request_parser<http::string_body>> parser;

    HttpSession(std::shared_ptr<Impl> srv, tcp::socket &&sock)
        : server(std::move(srv)), stream(std::move(sock)) {}

    void start() { do_read(); }

    // Read the next request with the body limit and a 30 s idle timeout.
    void do_read() {
      parser.emplace();
      parser->body_limit(server->config.max_request_body_bytes);
      stream.expires_after(std::chrono::seconds(30));
      auto self = shared_from_this();
      http::async_read(stream, buffer, *parser,
                       [self](beast::error_code ec, std::size_t) { self->on_read(ec); });
    }

    // Dispatch a parsed request, answer an over-limit body, or end the session.
    void on_read(beast::error_code ec) {
      if (ec == http::error::end_of_stream) {
        beast::error_code shut_ec;
        stream.socket().shutdown(tcp::socket::shutdown_send, shut_ec);
        return;
      }
      if (ec == http::error::body_limit) {
        send_problem(400, "SYNTAX_ERROR", "Request body exceeds 64 KiB limit", "/", 11, false);
        return;
      }
      if (ec) {
        return;
      }
      server->handle_request(shared_from_this(), parser->release());
    }

    // Send a response (with CORS origin) and keep reading if the connection stays open.
    void send_response(http::response<http::string_body> res) {
      res.set(http::field::access_control_allow_origin, "*");
      auto sp = std::make_shared<http::response<http::string_body>>(std::move(res));
      sp->prepare_payload();
      const bool close = sp->need_eof();
      auto self = shared_from_this();
      http::async_write(stream, *sp, [self, sp, close](beast::error_code ec, std::size_t) {
        if (ec || close) {
          beast::error_code shut_ec;
          self->stream.socket().shutdown(tcp::socket::shutdown_send, shut_ec);
          return;
        }
        self->do_read();
      });
    }

    // Send a JSON (or given content-type) response with an optional ETag.
    void send_json(std::uint16_t status, std::string body, unsigned version, bool keep_alive,
                   std::optional<std::string> etag = std::nullopt,
                   std::string content_type = "application/json") {
      http::response<http::string_body> res{static_cast<http::status>(status), version};
      res.set(http::field::content_type, content_type);
      res.keep_alive(keep_alive);
      if (etag.has_value() && !etag->empty()) {
        res.set(http::field::etag, *etag);
      }
      res.body() = std::move(body);
      send_response(std::move(res));
    }

    // Send an RFC 7807 Problem response.
    void send_problem(std::uint16_t status, std::string_view code, std::string_view detail,
                      std::string_view instance, unsigned version, bool keep_alive,
                      std::string_view field = {},
                      std::optional<std::uint64_t> retry_after_ms = std::nullopt) {
      std::string payload =
          build_problem_json(status, code, default_title_for_status(status), detail, instance,
                             server->config.run_id, field, retry_after_ms);
      send_json(status, std::move(payload), version, keep_alive, std::nullopt,
                "application/problem+json");
    }
  };

  // Accept connections until stopped, one HttpSession per connection.
  void start_accept() {
    auto self = shared_from_this();
    acceptor.async_accept([self](beast::error_code ec, tcp::socket socket) {
      if (!ec && self->running.load(std::memory_order_acquire)) {
        std::make_shared<HttpSession>(self, std::move(socket))->start();
      }
      if (self->running.load(std::memory_order_acquire)) {
        self->start_accept();
      }
    });
  }

  // Poll the core-to-API lanes every poll_interval_us on the reactor thread.
  void schedule_poll() {
    if (!running.load(std::memory_order_acquire))
      return;
    poll_timer.expires_after(std::chrono::microseconds(config.poll_interval_us));
    auto self = shared_from_this();
    poll_timer.async_wait([self](beast::error_code ec) {
      if (ec || !self->running.load(std::memory_order_acquire))
        return;
      self->drain_core_outcomes();
      self->drain_core_events();
      self->schedule_poll();
    });
  }

  // Deliver core outcomes to their waiting sessions and commit idempotency records.
  void drain_core_outcomes() {
    OutcomeDescriptor desc{};
    while (bridge.core_to_api_outcomes.try_pop(desc)) {
      if (desc.slot >= kPreAdmissionCapacity)
        continue;
      auto &slot_req = in_flight[desc.slot];
      // A stale or duplicate outcome: the slot was already returned to free_slots when its
      // request completed (or reset at stop), so it must not be pushed a second time.
      if (!slot_req.has_value() || slot_req->generation != desc.generation)
        continue;

      const OutcomeSlot &out = bridge.outcome_slots[desc.slot];
      InFlightRequest req_meta = std::move(*slot_req);
      slot_req.reset();
      free_slots.push_back(desc.slot);

      std::string response_body = out.body;
      std::string content_type = out.content_type;
      if (!out.problem_code.empty()) {
        content_type = "application/problem+json";
        response_body = build_problem_json(out.http_status, out.problem_code,
                                           default_title_for_status(out.http_status),
                                           out.problem_detail, req_meta.target, config.run_id,
                                           out.problem_field, out.retry_after_ms);
      }

      if (req_meta.idempotency_map_key.has_value()) {
        auto it = idempotency_table.find(*req_meta.idempotency_map_key);
        if (it != idempotency_table.end()) {
          if (out.commit_idempotency || out.http_status < 500) {
            it->second.committed = true;
            it->second.http_status = out.http_status;
            it->second.content_type = content_type;
            it->second.body = response_body;
            it->second.etag = out.etag;
          }
        }
      }

      if (req_meta.session) {
        req_meta.session->send_json(out.http_status, std::move(response_body), req_meta.version,
                                    req_meta.keep_alive, out.etag, std::move(content_type));
      }
    }
  }

  // Retain new public events (bounded history) and fan them out to SSE subscribers.
  void drain_core_events() {
    EventDescriptor desc{};
    while (bridge.core_to_api_events.try_pop(desc)) {
      if (desc.slot >= kEventQueueCapacity)
        continue;
      const PublicEventSlot &ev = bridge.event_slots[desc.slot];
      const std::uint64_t seq = ev.cursor.sequence.value();
      if (seq == 0)
        continue;
      // Deduplicate already-published cursors.
      if (latest_cursor.sequence.value() != 0 && seq <= latest_cursor.sequence.value())
        continue;

      std::string encoded = contracts::encode_cursor(ev.cursor);
      std::string frame = format_sse_frame(encoded, ev.event_type, ev.payload_json);

      retained_events.push_back(RetainedEvent{ev.cursor, std::move(encoded), frame});
      if (retained_events.size() > config.retained_sse_events) {
        retained_events.pop_front();
      }
      first_retained_seq = retained_events.front().cursor.sequence.value();
      latest_cursor = ev.cursor;

      for (auto &sub : sse_subscribers) {
        if (!sub->closed) {
          sub->enqueue_raw(frame);
        }
      }
      sse_subscribers.erase(
          std::remove_if(sse_subscribers.begin(), sse_subscribers.end(),
                         [](const std::shared_ptr<SseSubscriber> &s) { return s->closed; }),
          sse_subscribers.end());
    }
  }

  // Route one request: CORS preflight, health, auth, run, SSE, or admission of a core command.
  void handle_request(std::shared_ptr<HttpSession> session, http::request<http::string_body> req) {
    const std::string target(req.target().data(), req.target().size());
    const std::string_view path = strip_query(target);
    const unsigned ver = req.version();
    const bool keep_alive = req.keep_alive();
    if (req.method() == http::verb::options) {
      http::response<http::string_body> res{http::status::no_content, ver};
      res.set(http::field::access_control_allow_methods, "GET, POST, PATCH, DELETE, OPTIONS");
      res.set(http::field::access_control_allow_headers,
              "Authorization, Content-Type, Idempotency-Key, If-Match, Last-Event-ID");
      res.keep_alive(keep_alive);
      session->send_response(std::move(res));
      return;
    }

    // Unauthenticated health probes.
    if (req.method() == http::verb::get && path == "/health/live") {
      nlohmann::json body{{"status", "LIVE"}, {"run_id", config.run_id.hex()}};
      session->send_json(200, body.dump(), ver, keep_alive);
      return;
    }
    if (req.method() == http::verb::get && path == "/health/ready") {
      if (bridge.stop_latch.requested()) {
        session->send_problem(503, "PRE_ADMISSION_OVERLOAD", "Service stop latch requested", path,
                              ver, keep_alive);
        return;
      }
      nlohmann::json body{
          {"status", "READY"},
          {"run_id", config.run_id.hex()},
          {"queue_write_available", std::to_string(bridge.api_to_core_commands.write_available())}};
      session->send_json(200, body.dump(), ver, keep_alive);
      return;
    }

    // Authenticate all /v1/* requests; bearer token never leaves this scope.
    AuthPrincipal principal{"anonymous", "default"};
    if (config.auth_validator) {
      auto token = extract_bearer_token(req);
      if (!token.has_value()) {
        session->send_problem(400, "SYNTAX_ERROR", "Missing or malformed Authorization header",
                              path, ver, keep_alive, "Authorization");
        return;
      }
      auto validated = config.auth_validator(*token);
      if (!validated.has_value()) {
        session->send_problem(400, "SYNTAX_ERROR", "Authentication failed", path, ver, keep_alive,
                              "Authorization");
        return;
      }
      principal = std::move(*validated);
    }

    if (req.method() == http::verb::get && path == "/v1/run") {
      nlohmann::json body{{"run_id", config.run_id.hex()},
                          {"run_epoch", std::to_string(config.run_epoch.value())},
                          {"scope", config.run_scope}};
      session->send_json(200, body.dump(), ver, keep_alive);
      return;
    }

    if (req.method() == http::verb::get && path == "/v1/events") {
      handle_sse_subscribe(std::move(session), req, target, path);
      return;
    }

    auto route = match_v1_route(req.method(), path);
    if (!route.has_value()) {
      session->send_problem(400, "SYNTAX_ERROR", "Unknown API route or method", path, ver,
                            keep_alive);
      return;
    }

    // Validate JSON syntax on mutating endpoints with non-empty bodies.
    if (route->mutating && !req.body().empty()) {
      auto parsed = nlohmann::json::parse(req.body().begin(), req.body().end(), nullptr, false);
      if (parsed.is_discarded()) {
        session->send_problem(400, "SYNTAX_ERROR", "Malformed JSON request body", path, ver,
                              keep_alive);
        return;
      }
    }

    std::string idempotency_key = header_string(req, "Idempotency-Key");
    std::string if_match_raw = header_string(req, "If-Match");
    std::optional<std::string> original_if_match;
    if (!if_match_raw.empty())
      original_if_match = if_match_raw;

    std::optional<std::string> map_key;
    if (route->mutating) {
      if (idempotency_key.empty()) {
        session->send_problem(400, "SYNTAX_ERROR", "Idempotency-Key header is required", path, ver,
                              keep_alive, "Idempotency-Key");
        return;
      }

      const std::string op_resource =
          std::string(http::to_string(req.method())) + " " + std::string(path);
      const std::string key = std::to_string(config.run_epoch.value()) + "|" + principal.client_id +
                              "|" + op_resource + "|" + idempotency_key;
      const std::string semantic_body = normalize_json_or_raw(req.body());

      // Strict retry order from api-behavior-v1.json:
      // 1. LOOKUP_COMMITTED_IDENTITY -> 2. RETURN_STORED_OUTCOME_IF_EQUAL -> 3. 409_IF_DIFFERENT
      auto it = idempotency_table.find(key);
      if (it != idempotency_table.end()) {
        if (it->second.semantic_body == semantic_body &&
            it->second.original_if_match == original_if_match) {
          if (it->second.committed) {
            session->send_json(it->second.http_status, it->second.body, ver, keep_alive,
                               it->second.etag, it->second.content_type);
            return;
          }
          session->send_problem(409, "IDEMPOTENCY_CONFLICT_OR_STATE_CONFLICT",
                                "Identical idempotency key is currently in progress", path, ver,
                                keep_alive, "Idempotency-Key");
          return;
        }
        session->send_problem(409, "IDEMPOTENCY_CONFLICT_OR_STATE_CONFLICT",
                              "Idempotency key reused with different request semantics", path, ver,
                              keep_alive, "Idempotency-Key");
        return;
      }

      // 4. ONLY_NEW_IDENTITY_CHECKS_CURRENT_ETAG_STATE_RISK
      if (route->requires_if_match && !original_if_match.has_value()) {
        session->send_problem(412, "CONFIGURATION_ETAG_FAILED",
                              "Strong If-Match header is required for configuration patch", path,
                              ver, keep_alive, "If-Match");
        return;
      }

      // Enforce non-evicting idempotency capacities (ordinary + reserved safety keys).
      if (ordinary_keys_used < config.idempotency_ordinary_capacity) {
        ++ordinary_keys_used;
      } else if (route->safety_eligible) {
        if (safety_keys_used < config.idempotency_reserved_safety_capacity) {
          ++safety_keys_used;
        } else {
          // EXPLICIT_SERVICE_FAULT_STOP_WITHOUT_UNRECORDED_MUTATION
          bridge.stop_latch.request();
          session->send_problem(503, "PRE_ADMISSION_OVERLOAD",
                                "Safety idempotency capacity exhausted; service fault stop issued",
                                path, ver, keep_alive);
          return;
        }
      } else {
        session->send_problem(503, "PRE_ADMISSION_OVERLOAD",
                              "Ordinary idempotency capacity exhausted", path, ver, keep_alive);
        return;
      }

      idempotency_table.emplace(key,
                                StoredIdempotencyRecord{semantic_body, original_if_match, false});
      map_key = key;
    }

    // Pre-admission SPSC queue admission.
    if (free_slots.empty()) {
      if (map_key.has_value()) {
        idempotency_table.erase(*map_key);
        if (ordinary_keys_used > 0)
          --ordinary_keys_used;
      }
      session->send_problem(503, "PRE_ADMISSION_OVERLOAD", "Pre-admission command queue is full",
                            path, ver, keep_alive, {}, 50);
      return;
    }

    const std::uint32_t slot = free_slots.back();
    free_slots.pop_back();
    const std::uint64_t gen = next_generation++;

    CommandSlot &cmd = bridge.command_slots[slot];
    cmd.operation = route->operation;
    cmd.authenticated_client_id = principal.client_id;
    cmd.authenticated_scope = principal.scope;
    cmd.run_epoch = config.run_epoch;
    cmd.operation_resource = std::string(http::to_string(req.method())) + " " + std::string(path);
    cmd.resource_id = route->resource_id;
    cmd.idempotency_key = std::move(idempotency_key);
    cmd.client_request_id = header_string(req, "X-Request-Id");
    cmd.original_if_match = std::move(original_if_match);
    cmd.body = std::move(req.body());

    if (!bridge.api_to_core_commands.try_push(CommandDescriptor{slot, gen})) {
      free_slots.push_back(slot);
      if (map_key.has_value()) {
        idempotency_table.erase(*map_key);
        if (ordinary_keys_used > 0)
          --ordinary_keys_used;
      }
      session->send_problem(503, "PRE_ADMISSION_OVERLOAD", "Pre-admission SPSC lane is full", path,
                            ver, keep_alive, {}, 50);
      return;
    }

    in_flight[slot] =
        InFlightRequest{gen, session, std::string(path), keep_alive, ver, std::move(map_key)};
  }

  // Validate the resume cursor, upgrade the socket to an SSE stream and replay later events.
  void handle_sse_subscribe(std::shared_ptr<HttpSession> session,
                            const http::request<http::string_body> &req, std::string_view target,
                            std::string_view path) {
    const unsigned ver = req.version();
    const bool keep_alive = req.keep_alive();

    std::string resume_cursor = header_string(req, "Last-Event-ID");
    if (resume_cursor.empty()) {
      if (auto q_cursor = extract_query_param(target, "cursor"); q_cursor.has_value()) {
        resume_cursor = std::move(*q_cursor);
      }
    }

    std::uint64_t resume_after_seq = 0;
    if (!resume_cursor.empty()) {
      // Syntax check before contract decode so malformed cursors return 400 and
      // expired/cross-run cursors return 410 per api-behavior-v1.json.
      if (resume_cursor.find(':') == std::string::npos) {
        session->send_problem(400, "SYNTAX_ERROR", "Malformed Last-Event-ID cursor", path, ver,
                              keep_alive, "Last-Event-ID");
        return;
      }
      if (latest_cursor.sequence.value() == 0) {
        session->send_problem(
            410, "RESNAPSHOT_REQUIRED_OR_RUN_EXPIRED",
            "No public history available for supplied cursor; resnapshot required", path, ver,
            keep_alive, "Last-Event-ID");
        return;
      }
      auto decoded = contracts::decode_cursor(resume_cursor, latest_cursor, first_retained_seq);
      if (!decoded) {
        session->send_problem(410, "RESNAPSHOT_REQUIRED_OR_RUN_EXPIRED",
                              "Cursor expired or belongs to another run; resnapshot required", path,
                              ver, keep_alive, "Last-Event-ID");
        return;
      }
      resume_after_seq = decoded.value().sequence.value();
    }

    // Upgrade the TCP socket into an SSE subscriber stream.
    session->stream.expires_never();
    auto sub = std::make_shared<SseSubscriber>(session->stream.release_socket(),
                                               config.max_sse_subscriber_pending_bytes);
    sse_subscribers.push_back(sub);

    std::string headers = "HTTP/1.1 200 OK\r\n"
                          "Content-Type: text/event-stream\r\n"
                          "Cache-Control: no-cache\r\n"
                          "Connection: keep-alive\r\n"
                          "Access-Control-Allow-Origin: *\r\n\r\n";
    sub->enqueue_raw(std::move(headers));

    // Replay retained events strictly after resume_after_seq.
    for (const auto &ev : retained_events) {
      if (ev.cursor.sequence.value() > resume_after_seq) {
        sub->enqueue_raw(ev.sse_frame);
      }
    }
  }
};

ApiServer::ApiServer(ServerConfig config, ApiBridge &bridge)
    : impl_(std::make_shared<Impl>(std::move(config), bridge)) {}

ApiServer::~ApiServer() { stop(); }

// Bind, listen and start the reactor thread (idempotent).
void ApiServer::start() {
  if (impl_->running.exchange(true, std::memory_order_acq_rel))
    return;

  const auto addr = asio::ip::make_address(impl_->config.bind_address);
  const tcp::endpoint ep{addr, impl_->config.port};

  impl_->acceptor.open(ep.protocol());
  impl_->acceptor.set_option(asio::socket_base::reuse_address(true));
  impl_->acceptor.bind(ep);
  impl_->acceptor.listen(asio::socket_base::max_listen_connections);
  impl_->bound_port_val.store(impl_->acceptor.local_endpoint().port(), std::memory_order_release);

  impl_->start_accept();
  impl_->schedule_poll();

  impl_->reactor_thread = std::thread([self = impl_]() { self->ioc.run(); });
}

// Close the acceptor and subscribers on the reactor, then join it (idempotent).
void ApiServer::stop() {
  if (!impl_ || !impl_->running.exchange(false, std::memory_order_acq_rel))
    return;

  asio::post(impl_->ioc, [self = impl_]() {
    beast::error_code ec;
    self->acceptor.close(ec);
    self->poll_timer.cancel();
    for (auto &sub : self->sse_subscribers) {
      sub->force_close();
    }
    self->sse_subscribers.clear();
    for (auto &slot : self->in_flight) {
      slot.reset();
    }
  });

  if (impl_->reactor_thread.joinable()) {
    impl_->reactor_thread.join();
  }
}

std::uint16_t ApiServer::bound_port() const noexcept {
  return impl_->bound_port_val.load(std::memory_order_acquire);
}

bool ApiServer::is_ready() const noexcept {
  return impl_->running.load(std::memory_order_acquire) && !impl_->bridge.stop_latch.requested();
}

} // namespace atlas::api
