// The live process path over real sockets: event ordering, scenario, journal and exact replay.
// Exit 0 = pass. A hang means a missing reply.
#include "gateway_client.hpp"
#include "marketlab/exchange.hpp"
#include "marketlab/tcp_server.hpp"

#include <chrono>
#include <fstream>
#include <thread>

using namespace marketlab;
using namespace marketlab::test;
namespace asio = boost::asio;
using asio::ip::tcp;
using namespace std::chrono_literals;

namespace {
constexpr SimTime kMs = 1'000'000;
const std::filesystem::path kBundle = ATLAS_SOURCE_DIR "/scenarios/shared/bundle.json";
const std::filesystem::path kScript = ATLAS_SOURCE_DIR "/scenarios/marketlab/implied-halt.json";

std::filesystem::path temp(const char *name) {
  return std::filesystem::temp_directory_path() / name;
}

// Inputs and timers run in (time, ordinal) order; late inputs take the committed time.
void kernel_order() {
  asio::io_context io;
  SimTime clock = 0;
  LiveKernel k(io, {}, [&] { return clock; });
  std::vector<std::pair<int, SimTime>> ran;
  const auto note = [&](int tag) {
    return [&ran, tag](auto, SimTime now, SimTime) {
      ran.emplace_back(tag, now);
      return true;
    };
  };
  k.at(5 * kMs, InputKind::Step, 0, note(1));
  k.at(2 * kMs, InputKind::Step, 0, note(2));
  clock = 3 * kMs;
  k.admit(InputKind::Tick, 1, {}, note(3));
  clock = 10 * kMs; // overloaded: everything is due, nothing is dropped or moved
  io.run();
  assert((ran == std::vector<std::pair<int, SimTime>>{{2, 2 * kMs}, {3, 3 * kMs}, {1, 5 * kMs}}));
  assert(k.stats().timers == 2 && k.stats().late == 2 && k.stats().max_late == 8 * kMs);
  clock = 4 * kMs; // observed before the last committed event
  io.restart();
  k.admit(InputKind::Tick, 1, {}, note(4));
  clock = 11 * kMs;
  io.run();
  assert(ran.back() == std::pair(4, 5 * kMs));
}

// A long backlog of due timers must not starve a socket handler.
void sockets_are_polled_between_batches() {
  asio::io_context io;
  SimTime clock = 0;
  LiveKernel k(io, {}, [&] { return clock; });
  std::size_t ran = 0, seen = 0;
  for (std::size_t i = 0; i < 3 * LiveKernel::kBatch; ++i)
    k.at(1, InputKind::Step, 0, [&](auto, SimTime, SimTime) {
      ++ran;
      return true;
    });
  clock = 2;
  asio::post(io, [&] { seen = ran; });
  io.run();
  assert(ran == 3 * LiveKernel::kBatch && seen == LiveKernel::kBatch);
}

struct Live {
  Exchange exchange;
  InputJournal journal;
  asio::io_context io;
  std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
  SegmentServer::Clock clock = [this] {
    return static_cast<SimTime>((std::chrono::steady_clock::now() - origin).count());
  };
  LiveKernel kernel;
  std::map<std::uint32_t, std::unique_ptr<SegmentServer>> servers;
  std::thread thread;
  Packets packets; // everything published; read it after finish()

  Live(const std::filesystem::path &file, Scenario scenario)
      : exchange(shared(), kBundle, scenario.generator.seed, false, std::move(scenario)),
        journal(file, exchange.identity()), kernel(io, {}, clock, &journal) {
    for (auto &[id, e] : exchange.endpoints())
      e.feed = [this](const Packets &p) { packets.insert(packets.end(), p.begin(), p.end()); };
    for (const std::uint32_t id : {1u, 2u, 5u}) {
      auto &s = servers[id] =
          std::make_unique<SegmentServer>(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0),
                                          exchange.gateway(id), clock, 20ms);
      s->admit_through([this, id](InputKind kind, auto bytes, auto apply) {
        kernel.admit(kind, id, std::move(bytes), std::move(apply));
      });
      s->on_event([this, id] { return exchange.committed(id); });
    }
    exchange.broker().reports = [this](const Frames &f) { servers.at(5)->push(f); };
    exchange.start(kernel, clock);
    for (auto &[id, s] : servers)
      s->start();
    thread = std::thread([this] { io.run(); });
  }
  std::string finish() {
    asio::post(io, [this] {
      kernel.stop();
      for (auto &[id, s] : servers)
        s->stop();
      io.stop();
    });
    thread.join();
    journal.finish(exchange.digests());
    return exchange.digests();
  }
};

struct Socket : Client {
  asio::io_context io;
  tcp::socket socket{io};
  std::uint64_t next_beat = 1;
  Socket(Live &live, std::uint32_t endpoint_id) : Client{endpoint_id} {
    socket.connect({asio::ip::make_address("127.0.0.1"), live.servers.at(endpoint_id)->port()});
    socket.set_option(tcp::no_delay(true));
  }
  void write(const std::vector<std::uint8_t> &b) { asio::write(socket, asio::buffer(b)); }
  std::vector<std::uint8_t> recv() { // answers heartbeats and skips them
    for (;;) {
      std::vector<std::uint8_t> f(4);
      asio::read(socket, asio::buffer(f));
      f.resize(static_cast<std::size_t>(f[0] | f[1] << 8 | f[2] << 16));
      asio::read(socket, asio::buffer(f.data() + 4, f.size() - 4));
      const auto d = decode(f);
      const auto *beat = std::get_if<wire::Heartbeat>(&d.payload);
      if (!beat)
        return f;
      if (!beat->echo_id)
        write(frame(wire::Heartbeat{next_beat++, beat->heartbeat_id}));
    }
  }
  std::vector<std::uint8_t> ask(const wire::NewOrder &o) {
    write(frame(o));
    return recv();
  }
};

std::string replayed(const std::filesystem::path &file, std::optional<Scenario> scenario) {
  const auto run = InputJournal::read(file);
  const auto seed = scenario->generator.seed;
  Exchange e(shared(), kBundle, seed, false, std::move(scenario));
  assert(e.identity() == run.header);
  for (const auto &entry : run.entries)
    e.replay(entry);
  assert(e.digests() == run.footer);
  return e.digests();
}

// Halted and over-limit orders are refused over TCP, and the run replays byte for byte.
void scripted_run_over_tcp() {
  const auto file = temp("marketlab_script_test.journal");
  const Scenario script = load_scenario(kScript, *catalog());
  Live live(file, script);
  Socket cl(live, 1), es(live, 2);
  cl.write(cl.connect());
  body<wire::SessionReady>(cl.recv());
  es.write(es.connect());
  body<wire::SessionReady>(es.recv());

  assert(reason(es.ask(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 3))) ==
         code(wire::ReasonCode::risk_refused_value));
  body<wire::OrderReport>(es.ask(order(2, "LAB:ES:DEC26", Side::Buy, 700'000, 1)));
  assert(group(es.recv()).target_quantity == 1);

  body<wire::OrderReport>(cl.ask(order(3, "LAB:SP:LAB", Side::Buy, 202, 1)));
  assert(group(cl.recv()).target_quantity == 1); // implied from the scripted legs
  body<wire::OrderReport>(cl.recv());
  body<wire::PublicationFence>(cl.recv());

  std::uint64_t child = 10;
  const auto halted = [&] { // a one-lot sell far above the market never trades
    const auto first = cl.ask(order(child++, "LAB:CL:M01", Side::Sell, 9'000, 1));
    if (std::holds_alternative<wire::Reject>(decode(first).payload)) {
      assert(reason(first) == code(wire::ReasonCode::not_open_value));
      return true;
    }
    body<wire::OrderReport>(cl.recv()); // accepted, then its remainder was cancelled
    return false;
  };
  const auto wait_for = [&](bool want) {
    for (int i = 0; halted() != want; ++i) {
      assert(i < 1'000);
      std::this_thread::sleep_for(10ms);
    }
  };
  wait_for(true);
  wait_for(false);

  cl.socket.close(); // a disconnect is part of the journal too
  std::this_thread::sleep_for(50ms);
  Socket bad(live, 1);
  auto connect = std::get<wire::Connect>(decode(bad.connect(1)).payload);
  connect.credential.value = {0xDE, 0xAD, 0xBE, 0xEF, 0xDE, 0xAD, 0xBE, 0xEF};
  bad.write(bad.encode(connect, 1, 0));
  assert(reason(bad.recv()) == code(wire::ReasonCode::session_not_ready_value));
  std::this_thread::sleep_for(50ms);

  const std::string digests = live.finish();
  assert(replayed(file, script) == digests);
  std::ifstream in(file);
  const std::string text{std::istreambuf_iterator<char>(in), {}};
  assert(text.find("deadbeef") == std::string::npos); // credentials are never written
  std::filesystem::remove(file);
}

void background_run_over_tcp() {
  const auto path = temp("marketlab_background_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1","background":{"seed":"7"},
    "events":[{"time_ns":"40000000","type":"STATE","instrument":"LAB:CL:M02","state":"HALTED"}]})";
  const Scenario script = load_scenario(path, *catalog());
  const auto file = temp("marketlab_background_test.journal");
  Live live(file, script);
  Socket c(live, 1);
  c.write(c.connect());
  c.recv();
  for (std::uint64_t k = 1; k <= 100; ++k) // a burst arrives while the market moves
    c.write(c.frame(order(k, "LAB:CL:M01", k % 2 ? Side::Buy : Side::Sell, 7'000, 1)));
  std::size_t done = 0;
  while (done < 100) {
    const auto f = decode(c.recv());
    if (const auto *r = std::get_if<wire::OrderReport>(&f.payload))
      done += r->state.lifecycle == 3;
    else if (const auto *x = std::get_if<wire::Reject>(&f.payload)) {
      // How far the position runs depends on real time; only its limit may refuse an order.
      assert(x->reason == code(wire::ReasonCode::risk_refused_value));
      ++done;
    }
  }
  std::this_thread::sleep_for(200ms);
  const std::string digests = live.finish();
  assert(replayed(file, script) == digests);
  const auto run = InputJournal::read(file);
  assert(std::count_if(run.entries.begin(), run.entries.end(),
                       [](const auto &e) { return e.kind == InputKind::Step; }) > 100);
  assert(std::is_sorted(run.entries.begin(), run.entries.end(),
                        [](const auto &a, const auto &b) { return a.effective < b.effective; }));

  std::ofstream(file, std::ios::trunc) << run.header << "\n1 1 1 4 1 -\n"; // no end line
  bool threw = false;
  try {
    InputJournal::read(file);
  } catch (const std::runtime_error &) {
    threw = true;
  }
  assert(threw);
  std::filesystem::remove(file);
  std::filesystem::remove(path);
}

// Every strategy family fills through TCP from its legs, moves positions and prints publicly.
void families_over_tcp() {
  const auto path = temp("marketlab_families_scenario.json");
  {
    std::ofstream out(path);
    out << R"({"schema_version":"marketlab-scenario/1","events":[)";
    for (int month = 1; month <= 4; ++month) // M01 70.00, M02 69.00, M03 68.00, M04 67.00
      for (const char *side : {"BUY", "SELL"})
        out << (month > 1 || *side == 'S' ? "," : "")
            << R"({"time_ns":"0","type":"PLACE","tif":"DAY","quantity":"90","ref":")" << side
            << month << R"(","side":")" << side << R"(","instrument":"LAB:CL:M0)" << month
            << R"(","price":")" << 71 - month << "\"}";
    out << "]}";
  }
  // Equal bid and ask per month would trade, so widen the asks by one cent.
  std::string text;
  {
    std::ifstream in(path);
    text.assign(std::istreambuf_iterator<char>(in), {});
  }
  for (int month = 1; month <= 4; ++month) {
    const std::string from = R"("side":"SELL","instrument":"LAB:CL:M0)" + std::to_string(month) +
                             R"(","price":")" + std::to_string(71 - month);
    text.replace(text.find(from), from.size(), from + ".01");
  }
  std::ofstream(path, std::ios::trunc) << text;

  const Scenario script = load_scenario(path, *catalog());
  const auto file = temp("marketlab_families_test.journal");
  Live live(file, script);
  Socket c(live, 1);
  c.write(c.connect());
  body<wire::SessionReady>(c.recv());
  struct Case {
    const char *alias;
    Side side;
    Price limit;                         // the exact implied quote rounded outward, in cents
    std::int64_t numerator, denominator; // exact quote in points
    std::vector<int> legs;               // position change by month
  };
  const std::vector<Case> cases{
      {"LAB:SP:LAB", Side::Buy, 101, 101, 100, {1, -1}},
      {"LAB:SD:LAB", Side::Sell, 99, 99, 100, {-1, 1}},
      {"LAB:AQ:LAB", Side::Buy, -99, -99, 100, {-1, 1}},
      {"LAB:BF:LAB", Side::Buy, 2, 2, 100, {1, -2, 1}},
      {"LAB:CF:LAB", Side::Sell, -2, -2, 100, {-1, 1, 1, -1}},
      {"LAB:RATIO:LAB", Side::Sell, 7'099, 7'099, 100, {-2, 1}},
      {"LAB:EA:LAB", Side::Buy, -6'699, -6'699, 100, {3, -2, -1}}, // 70.01 - 69 - 68
      {"LAB:OIL:BASKET_2_1", Side::Sell, 20'900, 209, 1, {-2, -1}},
      {"LAB:SA:THREE", Side::Buy, 6'901, 6'901, 100, {1, 1, 1}},
      {"LAB:FS:THREE", Side::Sell, 6'900, 69, 1, {-1, -1, -1}}};
  std::map<wire::Id, std::int64_t> positions;
  std::uint64_t child = 1;
  for (const auto &k : cases) {
    const bool basket = std::string_view(k.alias) == "LAB:OIL:BASKET_2_1";
    const auto first = c.ask(order(child++, k.alias, k.side, k.limit, 1));
    if (basket) { // two-to-one basket is quoted at 209, outside its own catalog guard of 100
      assert(reason(first) == code(wire::ReasonCode::invalid_price_value));
      continue;
    }
    body<wire::OrderReport>(first);
    const auto g = group(c.recv());
    assert(g.target_quantity == 1 &&
           g.target_price == atlas::Rational::make(k.numerator, k.denominator).value());
    std::vector<int> got(k.legs.size(), 0);
    for (const auto &p : g.postings.value) {
      for (std::size_t m = 0; m < got.size(); ++m)
        if (p.instrument_id ==
            instrument(*catalog(), "LAB:CL:M0" + std::to_string(m + 1)).id.bytes())
          got[m] += static_cast<int>(p.position_change);
      positions[p.instrument_id] += p.position_change;
    }
    assert(got == k.legs);
    assert(body<wire::OrderReport>(c.recv()).state.filled == 1);
    body<wire::PublicationFence>(c.recv());
  }
  std::erase_if(positions, [](const auto &p) { return p.second == 0; });
  c.write(c.frame(wire::AccountSnapshotRequest{id(6), {}}));
  const auto snapshot = body<wire::RecoverySnapshotChunk>(c.recv());
  assert(snapshot.chunk_count == 1);
  const std::string json(snapshot.content.value.begin(), snapshot.content.value.end());
  for (const auto &[leg, steps] : positions)
    assert(json.find(R"({"domain":"CONTRACT","instrument":")" + atlas::id_hex(leg) +
                     R"(","steps":")" + std::to_string(steps) + "\"}") != std::string::npos);

  std::map<wire::Id, int> trades;
  const std::string digests = live.finish();
  for (const auto &p : live.packets) {
    const auto packet = wire::decode_market(p); // outlives the loop over its messages
    assert(packet);
    for (const auto &m : packet.frame->messages)
      if (const auto *t = std::get_if<wire::Trade>(&m.payload))
        ++trades[t->instrument_id];
  }
  for (const auto &k : cases)
    assert(trades[instrument(*catalog(), k.alias).id.bytes()] ==
           (std::string_view(k.alias) == "LAB:OIL:BASKET_2_1" ? 0 : 1));
  assert(replayed(file, script) == digests);
  std::filesystem::remove(file);
  std::filesystem::remove(path);
}

// A scenario can give an instrument another catalog policy and hide part of an order: the published
// depth shows one slice, and the client's order is shared pro-rata before it is FIFO.
void pooled_matching_over_tcp() {
  const auto path = temp("marketlab_pooled_scenario.json");
  const auto place = [](const char *ref, const char *qty, const char *extra) {
    return std::string(R"({"time_ns":"0","type":"PLACE","tif":"DAY","side":"SELL","price":"70",)") +
           R"("instrument":"LAB:CL:M01","ref":")" + ref + R"(","quantity":")" + qty + "\"" + extra +
           "}";
  };
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1",)"
                      << R"("matching":{"LAB:CL:M01":"C"},"events":[)" << place("old", "2", "")
                      << "," << place("large", "18", "") << ","
                      << place("iceberg", "30", R"(,"display":"10")") << "]}";
  const Scenario script = load_scenario(path, *catalog());
  const auto file = temp("marketlab_pooled_test.journal");
  Live live(file, script);
  Socket c(live, 1);
  c.write(c.connect());
  body<wire::SessionReady>(c.recv());
  body<wire::OrderReport>(c.ask(order(1, "LAB:CL:M01", Side::Buy, 7'000, 10)));
  std::map<Qty, int>
      fills; // 10 over 2, 18 and 10 shown: pro-rata 0, 6 and 3, then FIFO 1 to the oldest
  for (;;) {
    const auto f = c.recv();
    if (std::holds_alternative<wire::OrderReport>(decode(f).payload)) {
      assert(body<wire::OrderReport>(f).state.filled == 10);
      break;
    }
    ++fills[static_cast<Qty>(group(f).target_quantity)];
  }
  assert((fills == std::map<Qty, int>{{1, 1}, {3, 1}, {6, 1}}));
  const std::string digests = live.finish();
  const auto m01 = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  std::vector<std::uint64_t> shown;
  for (const auto &p : live.packets) {
    const auto packet = wire::decode_market(p);
    assert(packet);
    for (const auto &m : packet.frame->messages)
      if (const auto *b = std::get_if<wire::BookDelta>(&m.payload);
          b && b->instrument_id == m01 && b->domain == 1 && b->quantity)
        shown.push_back(*b->quantity);
  }
  assert((shown == std::vector<std::uint64_t>{2, 20, 30, 20})); // never the 20 lots in reserve
  assert(replayed(file, script) == digests);
  std::filesystem::remove(file);
  std::filesystem::remove(path);
}

// A fund order works across quote changes, and its fills reach the client unasked.
void broker_over_tcp() {
  const auto path = temp("marketlab_broker_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1","events":[
    {"time_ns":"0","type":"PLACE","ref":"a","instrument":"LAB:OIL_FUND","side":"SELL",
     "price":"25.01","quantity":"1500","tif":"DAY"},
    {"time_ns":"1500000000","type":"PLACE","ref":"b","instrument":"LAB:OIL_FUND","side":"SELL",
     "price":"25","quantity":"700","tif":"DAY"},
    {"time_ns":"2000000000","type":"STATE","instrument":"LAB:OIL_FUND","state":"CLOSED"}]})";
  const Scenario script = load_scenario(path, *catalog());
  const auto file = temp("marketlab_broker_test.journal");
  Live live(file, script);
  Socket c(live, 5);
  c.write(c.connect());
  body<wire::SessionReady>(c.recv());
  auto o = order(1, "LAB:OIL_FUND", Side::Buy, 2'501, 3'000);
  o.tif = 2;
  body<wire::OrderReport>(c.ask(o));
  assert(group(c.recv()).target_quantity == 1'500);
  assert(body<wire::OrderReport>(c.recv()).state.lifecycle == 2);
  const auto better = group(c.recv()); // unsolicited
  assert(better.target_quantity == 700 && better.target_price == atlas::Rational::make(25).value());
  const auto end = body<wire::OrderReport>(c.recv());
  assert(end.state.filled == 2'200 && end.state.lifecycle == 3 &&
         *end.state.terminal_reason ==
             static_cast<std::uint16_t>(wire::TerminalReasonCode::day_expired_value));
  assert(body<wire::PublicationFence>(c.recv()).fence.watermarks.value.at(0).channel_id == 1);
  const std::string digests = live.finish();
  const auto fund = instrument(*catalog(), "LAB:OIL_FUND").id.bytes();
  std::vector<std::uint64_t> trades;
  for (const auto &p : live.packets) {
    const auto packet = wire::decode_market(p);
    assert(packet);
    for (const auto &m : packet.frame->messages)
      if (const auto *t = std::get_if<wire::Trade>(&m.payload); t && t->instrument_id == fund) {
        assert(t->quantity_domain == 2); // share steps
        trades.push_back(t->quantity);
      }
  }
  assert((trades == std::vector<std::uint64_t>{1'500, 700}));
  assert(replayed(file, script) == digests);
  std::filesystem::remove(file);
  std::filesystem::remove(path);
}

void bad_scenarios() {
  const auto path = temp("marketlab_bad_scenario.json");
  const auto refused = [&](const std::string &events, const std::string &extra = "") {
    std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1",)" << extra
                        << R"("events":[)" << events << "]}";
    try {
      load_scenario(path, *catalog());
    } catch (const std::runtime_error &) {
      return true;
    }
    return false;
  };
  const auto place = [](const char *ref, const char *instrument, const char *price,
                        const char *qty) {
    return std::string(R"({"time_ns":"5","type":"PLACE","side":"BUY","tif":"DAY","ref":")") + ref +
           R"(","instrument":")" + instrument + R"(","price":")" + price + R"(","quantity":")" +
           qty + "\"}";
  };
  const std::string good = place("a", "LAB:CL:M01", "69.5", "1");
  assert(!refused(good) && !refused(good + R"(,{"time_ns":"5","type":"CANCEL","ref":"a"})"));
  assert(refused(good, R"("surprise":1,)") && refused(good + "," + good));
  assert(refused(place("a", "LAB:NOPE", "1", "1")) &&
         refused(place("a", "LAB:VERTICAL:PAIR", "1", "1")));
  assert(refused(place("a", "LAB:CL:M01", "69.505", "1")) &&
         refused(place("a", "LAB:CL:M01", "101", "1")) &&
         refused(place("a", "LAB:CL:M01", "69.5", "0")));
  assert(refused(R"({"time_ns":"4","type":"CANCEL","ref":"a"})"));
  assert(refused(good + R"(,{"time_ns":"4","type":"CANCEL","ref":"a"})")); // before the place
  assert(refused(R"({"time_ns":"1","type":"STATE","instrument":"LAB:CL:M01","state":"ODD"})"));
  assert(refused(R"({"time_ns":1,"type":"CANCEL","ref":"a"})"));
  assert(refused("", R"("background":{},)"));
  assert(!refused("", R"("matching":{"LAB:CL:M01":"K"},"native_depth":"2",)"));
  assert(refused("", R"("matching":{"LAB:CL:M01":"Z"},)") &&
         refused("", R"("matching":{"LAB:VERTICAL:PAIR":"K"},)") &&
         refused("", R"("native_depth":"3",)"));
  std::filesystem::remove(path);
}
} // namespace

int main() {
  kernel_order();
  sockets_are_polled_between_batches();
  bad_scenarios();
  scripted_run_over_tcp();
  background_run_over_tcp();
  families_over_tcp();
  pooled_matching_over_tcp();
  broker_over_tcp();
  std::puts("exchange_test: all passed");
}
