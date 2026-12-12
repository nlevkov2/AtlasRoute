// AtlasRoute API adapter tests (atlas_api, core/src/api/server.cpp).
//
// Purpose: exercise the HTTP/SSE adapter end to end over real loopback sockets with a stand-in
// core thread on the other side of the SPSC bridge: health and run endpoints, bearer-token
// authentication (the raw token must never reach the core), idempotency replay/conflict,
// the 64 KiB body limit, the If-Match precondition, SSE replay after Last-Event-ID and the
// cross-run 410. The server binds 127.0.0.1 on an ephemeral port, so the test runs under
// --network=none and never collides with fixed ports.
#define BOOST_TEST_MODULE AtlasApiAdapterTests

#include <atlas/api/server.hpp>
#include <boost/asio/connect.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/read_until.hpp>
#include <boost/asio/streambuf.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/test/included/unit_test.hpp>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <string>
#include <thread>

using namespace atlas;
namespace api = atlas::api;
namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
using tcp = asio::ip::tcp;

namespace {

// Send one HTTP/1.1 request on a fresh loopback connection and return the full response.
http::response<http::string_body> send_http(std::uint16_t port, http::verb method,
                                            const std::string &target, const std::string &body = {},
                                            const std::string &auth_token = "secret-bearer-token",
                                            const std::string &idem_key = {},
                                            const std::string &if_match = {}) {
  asio::io_context ioc;
  tcp::resolver resolver{ioc};
  beast::tcp_stream stream{ioc};
  stream.connect(resolver.resolve("127.0.0.1", std::to_string(port)));

  http::request<http::string_body> req{method, target, 11};
  req.set(http::field::host, "127.0.0.1");
  req.set(http::field::connection, "close");
  if (!auth_token.empty()) {
    req.set(http::field::authorization, "Bearer " + auth_token);
  }
  if (!idem_key.empty()) {
    req.set("Idempotency-Key", idem_key);
  }
  if (!if_match.empty()) {
    req.set(http::field::if_match, if_match);
  }
  if (!body.empty()) {
    req.set(http::field::content_type, "application/json");
    req.body() = body;
    req.prepare_payload();
  }

  http::write(stream, req);
  beast::flat_buffer buffer;
  http::response<http::string_body> res;
  http::read(stream, buffer, res);

  beast::error_code ec;
  stream.socket().shutdown(tcp::socket::shutdown_both, ec);
  return res;
}

// Check that a response is an RFC 7807 Problem with the expected status, code and run id.
void assert_problem_schema(const http::response<http::string_body> &res,
                           std::uint16_t expected_status, const std::string &expected_code,
                           const RunId &expected_run) {
  BOOST_TEST(res.result_int() == expected_status);
  BOOST_TEST(res[http::field::content_type] == "application/problem+json");
  auto j = nlohmann::json::parse(res.body());
  BOOST_TEST(j.at("status").get<std::uint16_t>() == expected_status);
  BOOST_TEST(j.at("code").get<std::string>() == expected_code);
  BOOST_TEST(j.at("run_id").get<std::string>() == expected_run.hex());
  BOOST_TEST(j.contains("type"));
  BOOST_TEST(j.contains("title"));
  BOOST_TEST(j.contains("detail"));
  BOOST_TEST(j.contains("instance"));
}

} // namespace

// REST path: health, run, auth (token never forwarded), idempotent replay and conflict,
// the body limit and the If-Match precondition, against a stand-in core thread.
BOOST_AUTO_TEST_CASE(rest_idempotency_auth_and_payload_limit) {
  const RunId run_id = RunId::generated(0x5a, 1).value();
  const RunEpoch epoch = RunEpoch::make(1).value();

  api::ApiBridge bridge;
  std::atomic<bool> stop_core{false};
  std::atomic<int> core_commands_seen{0};
  // Plain fields written by the core thread before it increments core_commands_seen; the main
  // thread reads them only after observing that increment, which orders the accesses.
  std::string observed_client_id;
  std::atomic<bool> token_leaked{false};

  std::thread core_thread([&]() {
    while (!stop_core.load(std::memory_order_acquire)) {
      api::CommandDescriptor desc{};
      if (bridge.api_to_core_commands.try_pop(desc)) {
        const auto &cmd = bridge.command_slots[desc.slot];
        observed_client_id = cmd.authenticated_client_id;
        if (cmd.body.find("secret-bearer-token") != std::string::npos ||
            cmd.authenticated_client_id.find("secret-bearer-token") != std::string::npos) {
          token_leaked = true;
        }
        ++core_commands_seen; // publishes the writes above to the main thread
        auto &out = bridge.outcome_slots[desc.slot];
        out = api::OutcomeSlot{};
        out.http_status = 201;
        out.etag = "\"cfg-v1\"";
        out.body = nlohmann::json{{"parent_id", "01000000000000000100000000000000"},
                                  {"status", "ADMITTED"}}
                       .dump();
        out.commit_idempotency = true;
        while (!bridge.core_to_api_outcomes.try_push(
            api::OutcomeDescriptor{desc.slot, desc.generation})) {
          std::this_thread::yield();
        }
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
  });

  api::ServerConfig cfg;
  cfg.run_id = run_id;
  cfg.run_epoch = epoch;
  cfg.auth_validator = [](std::string_view token) -> std::optional<api::AuthPrincipal> {
    if (token == "secret-bearer-token") {
      return api::AuthPrincipal{"trader_01", "orders:write"};
    }
    return std::nullopt;
  };

  api::ApiServer server(cfg, bridge);
  server.start();
  const std::uint16_t port = server.bound_port();
  BOOST_TEST(port > 0);

  // 1. Health endpoints & /v1/run
  auto live = send_http(port, http::verb::get, "/health/live", {}, "");
  BOOST_TEST(live.result_int() == 200);
  auto ready = send_http(port, http::verb::get, "/health/ready", {}, "");
  BOOST_TEST(ready.result_int() == 200);
  auto run_res = send_http(port, http::verb::get, "/v1/run");
  BOOST_TEST(run_res.result_int() == 200);
  BOOST_TEST(nlohmann::json::parse(run_res.body()).at("run_id") == run_id.hex());

  // 2. Create parent instruction -> 201
  const std::string body_a = R"({"instrument":"ESZ6","quantity":"10"})";
  auto res1 = send_http(port, http::verb::post, "/v1/instructions", body_a, "secret-bearer-token",
                        "idem-001");
  BOOST_TEST(res1.result_int() == 201);
  BOOST_TEST(res1[http::field::etag] == "\"cfg-v1\"");
  BOOST_TEST(core_commands_seen.load() == 1);
  BOOST_TEST(observed_client_id == "trader_01");
  BOOST_TEST(!token_leaked);

  // 3. Exact retry with reordered JSON keys -> cached 201 without hitting core again
  const std::string body_a_reordered = R"({"quantity":"10","instrument":"ESZ6"})";
  auto res2 = send_http(port, http::verb::post, "/v1/instructions", body_a_reordered,
                        "secret-bearer-token", "idem-001");
  BOOST_TEST(res2.result_int() == 201);
  BOOST_TEST(res2.body() == res1.body());
  BOOST_TEST(core_commands_seen.load() == 1);

  // 4. Same idempotency key with different semantics -> 409 Problem
  const std::string body_b = R"({"instrument":"ESZ6","quantity":"20"})";
  auto res3 = send_http(port, http::verb::post, "/v1/instructions", body_b, "secret-bearer-token",
                        "idem-001");
  assert_problem_schema(res3, 409, "IDEMPOTENCY_CONFLICT_OR_STATE_CONFLICT", run_id);

  // 5. Payload > 64 KiB rejected with 400 Problem
  std::string huge_body(api::kMaxRequestBodyBytes + 128, 'a');
  auto res_huge = send_http(port, http::verb::post, "/v1/instructions", huge_body,
                            "secret-bearer-token", "idem-huge");
  assert_problem_schema(res_huge, 400, "SYNTAX_ERROR", run_id);

  // 6. PATCH /configuration without If-Match -> 412 Problem
  auto res_patch = send_http(port, http::verb::patch, "/v1/instructions/p1/configuration",
                             R"({"limit":"100"})", "secret-bearer-token", "idem-patch-1");
  assert_problem_schema(res_patch, 412, "CONFIGURATION_ETAG_FAILED", run_id);

  server.stop();
  stop_core.store(true, std::memory_order_release);
  core_thread.join();
}

// SSE path: a cross-run cursor gets 410; a valid Last-Event-ID replays strictly later events.
BOOST_AUTO_TEST_CASE(sse_replay_last_event_id_and_cross_run_410) {
  const RunId run_id = RunId::generated(0x5b, 1).value();
  const RunId other_run_id = RunId::generated(0x5c, 1).value();
  const RunEpoch epoch = RunEpoch::make(1).value();

  api::ApiBridge bridge;
  api::ServerConfig cfg;
  cfg.run_id = run_id;
  cfg.run_epoch = epoch;

  api::ApiServer server(cfg, bridge);
  server.start();
  const std::uint16_t port = server.bound_port();

  // Publish two events from the core thread into the SPSC event lane.
  std::thread core_pub([&]() {
    for (std::uint64_t seq = 1; seq <= 2; ++seq) {
      api::PublicEventSlot ev;
      ev.cursor = PublicCursor{run_id, epoch, ApiEventSeq::make(seq).value()};
      ev.event_type = "parent_update";
      ev.payload_json = nlohmann::json{{"seq", std::to_string(seq)}}.dump();
      BOOST_TEST(bridge.core_publish_event(ev));
    }
  });
  core_pub.join();

  // 1. Cross-run cursor -> 410 Problem
  const std::string wrong_cursor =
      contracts::encode_cursor(PublicCursor{other_run_id, epoch, ApiEventSeq::make(1).value()});
  {
    asio::io_context ioc;
    tcp::resolver resolver{ioc};
    beast::tcp_stream stream{ioc};
    stream.connect(resolver.resolve("127.0.0.1", std::to_string(port)));
    http::request<http::string_body> req{http::verb::get, "/v1/events", 11};
    req.set(http::field::host, "127.0.0.1");
    req.set("Last-Event-ID", wrong_cursor);
    http::write(stream, req);
    beast::flat_buffer buf;
    http::response<http::string_body> res;
    http::read(stream, buf, res);
    assert_problem_schema(res, 410, "RESNAPSHOT_REQUIRED_OR_RUN_EXPIRED", run_id);
  }

  // 2. Valid Last-Event-ID at seq 1 -> streams strictly seq 2
  const std::string cursor_1 =
      contracts::encode_cursor(PublicCursor{run_id, epoch, ApiEventSeq::make(1).value()});
  const std::string cursor_2 =
      contracts::encode_cursor(PublicCursor{run_id, epoch, ApiEventSeq::make(2).value()});
  {
    // The reactor ingests published events on its poll timer, so until it has, a valid cursor
    // is answered 410 (no history yet). Retry on 410 for up to ~5 s rather than sleeping a fixed
    // interval, and read the header block up to CRLFCRLF so a 410 never blocks the read.
    asio::io_context ioc;
    tcp::resolver resolver{ioc};
    std::string headers, chunk;
    for (int attempt = 0; attempt < 500; ++attempt) {
      tcp::socket sock{ioc};
      asio::connect(sock, resolver.resolve("127.0.0.1", std::to_string(port)));
      const std::string raw_req =
          "GET /v1/events HTTP/1.1\r\nHost: 127.0.0.1\r\nLast-Event-ID: " + cursor_1 + "\r\n\r\n";
      asio::write(sock, asio::buffer(raw_req));
      asio::streambuf sbuf;
      const auto header_end = asio::read_until(sock, sbuf, "\r\n\r\n");
      std::string all((std::istreambuf_iterator<char>(&sbuf)), std::istreambuf_iterator<char>());
      headers = all.substr(0, header_end);
      if (headers.find(" 410 ") != std::string::npos) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        continue;
      }
      // Event frames end with a blank line; read until the first complete frame is present.
      chunk = all.substr(header_end);
      while (chunk.find("\n\n") == std::string::npos) {
        char more[4096];
        chunk.append(more, sock.read_some(asio::buffer(more)));
      }
      break;
    }
    BOOST_TEST(headers.find("200 OK") != std::string::npos);
    BOOST_TEST(headers.find("text/event-stream") != std::string::npos);
    BOOST_TEST(chunk.find("id: " + cursor_2) != std::string::npos);
    BOOST_TEST(chunk.find("id: " + cursor_1) == std::string::npos);
  }

  server.stop();
}
