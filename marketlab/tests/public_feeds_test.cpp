// WebSocket stream and REST snapshot, read by real clients. Exit 0 = pass.
#include "live_harness.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include <condition_variable>
#include <deque>
#include <mutex>
#include <sstream>

using namespace marketlab;
using namespace marketlab::test;
using namespace std::chrono_literals;
using Json = nlohmann::json;
namespace beast = boost::beast;
namespace http = beast::http;

namespace {
Scenario script(const std::string &head, const std::string &events) {
  const auto path = temp("marketlab_feeds_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1",)" << head << R"("events":[)"
                      << events << "]}";
  auto s = load_scenario(path, *catalog());
  std::filesystem::remove(path);
  return s;
}

struct Http {
  asio::io_context io;
  tcp::socket socket{io};
  beast::flat_buffer buffer;
  explicit Http(Live &live) {
    socket.connect({asio::ip::make_address("127.0.0.1"), live.live.public_feeds().rest_port()});
  }
  http::response<http::string_body> ask(const char *target, http::verb verb = http::verb::get) {
    http::request<http::empty_body> q{verb, target, 11};
    q.set(http::field::host, "lab");
    http::write(socket, q);
    http::response<http::string_body> r;
    http::read(socket, buffer, r);
    return r;
  }
  Json get(const char *target) {
    const auto r = ask(target);
    assert(r.result() == http::status::ok && r[http::field::content_type] == "application/json");
    return Json::parse(r.body());
  }
};

// A WebSocket client. Unless `idle`, a thread only stores what arrives, so that parsing never makes
// the client slow enough to be dropped.
struct Ws {
  asio::io_context io;
  beast::websocket::stream<tcp::socket> ws{io};
  std::mutex mutex;
  std::condition_variable arrived;
  std::deque<std::string> messages;
  bool ended = false;
  std::thread reader;

  static std::vector<std::string> lines(const std::string &text) {
    std::vector<std::string> out;
    std::istringstream in(text);
    for (std::string l; std::getline(in, l);)
      out.push_back(l);
    return out;
  }
  explicit Ws(Live &live, bool idle = false) {
    ws.next_layer().open(tcp::v4());
    if (idle) // before connecting, which fixes the window
      ws.next_layer().set_option(asio::socket_base::receive_buffer_size(16'384));
    ws.next_layer().connect(
        {asio::ip::make_address("127.0.0.1"), live.live.public_feeds().websocket_port()});
    ws.handshake("lab", "/");
    if (!idle)
      reader = std::thread([this] {
        boost::system::error_code ec;
        while (!ec) {
          beast::flat_buffer b;
          ws.read(b, ec);
          const std::lock_guard lock(mutex);
          if (ec)
            ended = true;
          else
            for (const auto &line : lines(beast::buffers_to_string(b.data())))
              messages.push_back(line);
          arrived.notify_one();
        }
      });
  }
  ~Ws() { // after the exchange closed the connection
    if (reader.joinable())
      reader.join();
  }
  std::string next() {
    std::unique_lock lock(mutex);
    arrived.wait(lock, [this] { return ended || !messages.empty(); });
    assert(!messages.empty()); // dropped by the exchange
    std::string m = std::move(messages.front());
    messages.pop_front();
    return m;
  }
  Json read() { return Json::parse(next()); }
};

using Book = std::map<std::tuple<std::string, std::string, std::string>, std::string>;
Json named(const Json &snapshot, const char *name) {
  for (const auto &i : snapshot["instruments"])
    if (i["instrument"] == name)
      return i;
  assert(false && "instrument missing from the snapshot");
  return {};
}

// Snapshot plus later events must equal a later snapshot, and the published packets.
void precise_stream_continues_a_snapshot() {
  const auto file = temp("marketlab_feeds_test.journal");
  Live live(file, script(R"("background":{"seed":"9"},)", ""));
  Ws ws(live);
  Http rest(live);
  std::this_thread::sleep_for(300ms);
  std::map<int, std::uint64_t> at;
  Book book;
  const auto load = [&](const Json &s, Book &into, std::map<int, std::uint64_t> &cuts) {
    for (const auto &c : s["channels"])
      cuts[c["channel"]] = std::stoull(c["event_ordinal"].get<std::string>());
    for (const auto &i : s["instruments"])
      for (const auto &[key, domain, side] :
           {std::tuple{"bids", "EXPLICIT", "BUY"}, std::tuple{"asks", "EXPLICIT", "SELL"},
            std::tuple{"implied_bids", "IMPLIED", "BUY"},
            std::tuple{"implied_asks", "IMPLIED", "SELL"}})
        for (const auto &l : i[key])
          into[{i["instrument"].get<std::string>() + domain, side, l["price"]}] = l["quantity"];
  };
  load(rest.get("/v1/market/snapshot"), book, at);
  assert(at.size() == 3 && book.size() > 50);
  std::this_thread::sleep_for(500ms);
  Book later;
  std::map<int, std::uint64_t> target;
  load(rest.get("/v1/market/snapshot"), later, target);
  assert(target[1] > at[1] + 20);
  std::size_t trades = 0;
  while (at != target) {
    const Json m = ws.read();
    if (m["type"] == "fund")
      continue;
    const std::uint64_t ordinal = std::stoull(m["event_ordinal"].get<std::string>());
    std::uint64_t &mine = at[m["channel"]];
    if (ordinal <= mine || ordinal > target[m["channel"]])
      continue;
    assert(ordinal == mine + 1);
    mine = ordinal;
    trades += m["trades"].size();
    for (const auto &l : m["levels"]) {
      const std::string name = l["instrument"].get<std::string>() + l["domain"].get<std::string>();
      if (l["quantity"] == "0")
        assert(book.erase({name, l["side"], l["price"]}) == 1);
      else
        book[{name, l["side"], l["price"]}] = l["quantity"];
    }
  }
  assert(book == later && trades > 0);

  const Json health = rest.get("/health/ready");
  assert(health["component"] == "marketlab" && health["queue_high_water"] != "0" &&
         (health["state"] == "READY" || health["state"] == "DEGRADED"));
  assert(rest.ask("/nothing").result() == http::status::not_found);
  assert(rest.ask("/v1/fund", http::verb::post).result() == http::status::method_not_allowed);
  live.finish();
  std::filesystem::remove(file);
}

// A client that stops reading is dropped; the exchange and other clients carry on.
void slow_client_is_dropped() {
  std::string events;
  constexpr int kPairs = 4'000; // 2 MiB of messages over four seconds
  for (int k = 0; k < kPairs; ++k) {
    const std::string ref = "o" + std::to_string(k);
    const std::string at = std::to_string(1'000'000'000 + k * 1'000'000LL);
    events +=
        std::string(k ? "," : "") + R"({"time_ns":")" + at + R"(","type":"PLACE","ref":")" + ref +
        R"(","instrument":"LAB:CL:M01","side":"BUY","price":"60","quantity":"1","tif":"DAY"},)" +
        R"({"time_ns":")" + at + R"(","type":"CANCEL","ref":")" + ref + "\"}";
  }
  const auto file = temp("marketlab_feeds_test.journal");
  Live live(file, script("", events));
  Ws slow(live, true), reader(live);
  int seen = 0;
  while (seen < 2 * kPairs)
    seen += reader.next().find(R"("type":"market")") !=
            std::string::npos; // 8,000 events, all delivered
  int got = 0;
  boost::system::error_code ec;
  while (!ec) {
    beast::flat_buffer b;
    slow.ws.read(b, ec);
    got += static_cast<int>(Ws::lines(beast::buffers_to_string(b.data())).size());
  }
  assert(got < 2 * kPairs);
  Http(live).get("/v1/market/snapshot");
  live.finish();
  std::filesystem::remove(file);
}

void conflated_profile_hides_events() {
  const auto file = temp("marketlab_feeds_test.journal");
  Live live(file, script(R"("background":{"seed":"9"},"public_feeds":{"profile":"CONFLATED",
                            "interval_ns":"50000000","delay_ns":"20000000"},)",
                         ""));
  Ws ws(live);
  const auto begin = std::chrono::steady_clock::now();
  int merged = 0;
  bool traded = false;
  while (merged < 8) {
    const Json m = ws.read();
    if (m["type"] == "fund")
      continue;
    ++merged;
    assert(m["type"] == "conflated" && !m.contains("event_ordinal") && !m.contains("channel"));
    for (const auto &i : m["instruments"])
      traded = traded || i.contains("trades");
  }
  assert(traded && std::chrono::steady_clock::now() - begin >= 300ms);
  Http rest(live);
  const Json s = rest.get("/v1/market/snapshot");
  assert(!s.contains("channels") && s["as_of_ns"] != "0" &&
         !named(s, "LAB:CL:M01")["bids"].empty());
  live.finish();
  std::filesystem::remove(file);
}

void fund_record_goes_stale() {
  const auto file = temp("marketlab_feeds_test.journal");
  Live live(file, script("", R"({"time_ns":"1500000000","type":"FAULT","fault":"STALE_HOLDINGS",
                                 "stale":"TRUE"},
                                {"time_ns":"4500000000","type":"FAULT","fault":"STALE_HOLDINGS",
                                 "stale":"FALSE"})"));
  Http rest(live);
  const Json first = rest.get("/v1/fund");
  assert(first["instrument"] == "LAB:OIL_FUND" && first["nav_per_share"] == "25" &&
         first["holdings"][0]["instrument"] == "LAB:CL:M01" &&
         first["holdings"][0]["contracts"] == "200");
  std::this_thread::sleep_for(2'200ms);
  const Json frozen = rest.get("/v1/fund")["as_of_ns"];
  assert(frozen != first["as_of_ns"]);
  std::this_thread::sleep_for(1'200ms);
  assert(rest.get("/v1/fund")["as_of_ns"] == frozen);
  std::this_thread::sleep_for(2'600ms);
  assert(rest.get("/v1/fund")["as_of_ns"] != frozen);
  live.finish();
  std::filesystem::remove(file);
}
} // namespace

int main() {
  precise_stream_continues_a_snapshot();
  slow_client_is_dropped();
  conflated_profile_hides_events();
  fund_record_goes_stale();
  std::puts("public_feeds_test: all passed");
}
