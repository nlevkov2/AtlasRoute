// Injected faults and run sealing over real sockets; every run must still replay byte for byte.
// Exit 0 = pass. A hang means a missing reply.
#include "live_harness.hpp"

#include <nlohmann/json.hpp>

#include <set>

using namespace marketlab;
using namespace marketlab::test;
using namespace std::chrono_literals;
using Json = nlohmann::json;

namespace {
const std::string kQuotes =
    R"({"time_ns":"0","type":"PLACE","ref":"es","instrument":"LAB:ES:DEC26","side":"SELL",
        "price":"7000","quantity":"50","tif":"DAY"},
       {"time_ns":"0","type":"PLACE","ref":"mes","instrument":"LAB:MES:DEC26","side":"SELL",
        "price":"7000","quantity":"50","tif":"DAY"})";

Scenario script(const std::string &events) {
  const auto path = temp("marketlab_faults_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1","events":[)" << kQuotes
                      << events << "]}";
  auto s = load_scenario(path, *catalog());
  std::filesystem::remove(path);
  return s;
}
std::string fault(const char *time, const std::string &rest) {
  return std::string(R"(,{"type":"FAULT","time_ns":")") + time + "\"," + rest + "}";
}

struct Run {
  Scenario scenario;
  std::filesystem::path file = temp("marketlab_faults_test.journal");
  Live live;
  explicit Run(const std::string &events, const std::filesystem::path &truth = {})
      : scenario(script(events)), live(file, scenario, truth) {}
  ~Run() {
    const std::string digests = live.finish();
    const auto run = InputJournal::read(file);
    Exchange again(shared(), kBundle, scenario.generator.seed, false, scenario);
    for (const auto &e : run.entries)
      again.replay(e);
    // Timers and frames may still follow the seal while reports drain.
    assert(std::count_if(run.entries.begin(), run.entries.end(),
                         [](const auto &e) { return e.kind == InputKind::Seal; }) == 1);
    assert(again.digests() == digests && run.footer == digests);
    std::filesystem::remove(file);
  }
};

void login(Socket &c, std::uint64_t epoch = 0) {
  c.write(c.connect(epoch));
  body<wire::SessionReady>(c.recv());
}
bool closed(Socket &c) {
  std::array<std::uint8_t, 4'096> sink;
  boost::system::error_code ec;
  while (!ec)
    c.socket.read_some(asio::buffer(sink), ec);
  return true;
}
// Reconnect until the endpoint accepts and the old session's loss was applied.
std::unique_ptr<Socket> resume(Live &live, std::uint32_t endpoint, std::uint64_t next) {
  for (int i = 0; i < 500; ++i) {
    auto c = std::make_unique<Socket>(live, endpoint);
    c->seq = next;
    boost::system::error_code ec;
    std::array<std::uint8_t, 4> head;
    asio::write(c->socket, asio::buffer(c->connect(1)), ec);
    if (!ec)
      asio::read(c->socket, asio::buffer(head), ec);
    if (!ec) {
      std::vector<std::uint8_t> f(head.begin(), head.end());
      f.resize(static_cast<std::size_t>(f[0] | f[1] << 8 | f[2] << 16));
      asio::read(c->socket, asio::buffer(f.data() + 4, f.size() - 4));
      body<wire::SessionReady>(f);
      return c;
    }
    std::this_thread::sleep_for(10ms);
  }
  assert(false && "the endpoint never accepted the session again");
  return nullptr;
}

void one_segment_fails_while_the_other_trades() {
  Run r(fault("500000000", R"("fault":"OUTAGE","endpoint":"2","duration_ns":"700000000")"));
  Socket es(r.live, 2), cl(r.live, 1);
  login(es);
  login(cl);
  body<wire::OrderReport>(es.ask(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)));
  const auto begin = std::chrono::steady_clock::now();
  closed(es);
  body<wire::OrderReport>(cl.ask(order(2, "LAB:CL:M01", Side::Buy, 100, 1))); // still works
  const auto back = resume(r.live, 2, es.seq);
  assert(std::chrono::steady_clock::now() - begin >= 600ms);
  back->write(back->frame(wire::OrderStatus{id(4), id(1)})); // the order survived
  wire::GatewayPayload p;
  do
    p = decode(back->recv()).payload;
  while (!std::holds_alternative<wire::OrderReport>(p));
  assert(std::get<wire::OrderReport>(p).state.filled == 1);
}

void lost_and_cut_reports_are_replayed() {
  Run r(fault("300000000", R"("fault":"REPORT_DROP","endpoint":"2","count":"1")") +
        fault("1500000000", R"("fault":"PARTIAL_WRITE","endpoint":"2")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(700ms);
  es.write(es.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)));
  // The reply (acceptance, fill, terminal) is lost; the fence after it shows the gap.
  const auto f = es.recv();
  const auto fence = body<wire::PublicationFence>(f);
  assert(fence.child_id == id(1));
  const std::uint64_t last = decode(f).wire_sequence - 1;
  es.write(es.frame(wire::ReplayReports{id(7), last - 2, last, 10}));
  const auto batch = body<wire::ReplayBatch>(es.recv());
  assert(batch.records.value.size() == 3 && batch.records.value[1].type == 10); // the execution

  std::this_thread::sleep_for(1'200ms);
  const auto o = order(2, "LAB:MES:DEC26", Side::Buy, 700'000, 1);
  boost::system::error_code ec; // a heartbeat may have been the write that was cut
  asio::write(es.socket, asio::buffer(es.frame(o)), ec);
  closed(es);
  const auto back = resume(r.live, 2, es.seq);
  (void)back;
}

void delayed_reports_and_forwarding_hold() {
  Run r(fault("300000000", R"("fault":"REPORT_DELAY","endpoint":"2","delay_ns":"200000000")") +
        fault("1500000000", R"("fault":"REPORT_DELAY","endpoint":"2","delay_ns":"0")") +
        fault("1500000000", R"("fault":"FORWARDING_HOLD","endpoint":"2","delay_ns":"150000000")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(600ms);
  const auto timed = [&](std::uint64_t child) {
    const auto begin = std::chrono::steady_clock::now();
    body<wire::OrderReport>(es.ask(order(child, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
    const auto took = std::chrono::steady_clock::now() - begin;
    es.recv();
    es.recv();
    es.recv(); // fill, terminal, fence
    return took;
  };
  assert(timed(1) >= 195ms);
  std::this_thread::sleep_for(1'200ms);
  assert(timed(2) >= 145ms);
}

// A hold delays every frame equally: the second does not wait for the first to finish.
void hold_is_a_pipeline() {
  Run r(fault("200000000", R"("fault":"FORWARDING_HOLD","endpoint":"2","delay_ns":"300000000")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(400ms);
  const auto begin = std::chrono::steady_clock::now();
  for (std::uint64_t child = 1; child <= 4; ++child) {
    es.write(es.frame(order(child, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
    std::this_thread::sleep_for(50ms);
  }
  es.socket.shutdown(tcp::socket::shutdown_send); // frames already sent still apply first
  int filled = 0;
  while (filled < 4)
    filled += std::holds_alternative<wire::ExecutionFragment>(decode(es.recv()).payload);
  const auto took = std::chrono::steady_clock::now() - begin;
  assert(took >= 440ms && took < 900ms); // one hold, not four
}

void duplicated_reports_are_recognizable() {
  Run r(fault("200000000", R"("fault":"REPORT_DUPLICATE","endpoint":"2","count":"1")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(400ms);
  es.write(es.frame(order(1, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
  Frames got;
  for (int k = 0; k < 7; ++k) // acceptance, fill and terminal twice, then one fence
    got.push_back(es.recv());
  for (std::size_t k = 0; k < 3; ++k)
    assert(got[k] == got[k + 3]); // same sequence, same bytes, same execution
  assert(body<wire::PublicationFence>(got[6]).child_id == id(1));
}

// FENCE_DROP: the next child is never fenced, live, in replay or in a status reply; the one
// after it is fenced as usual.
void dropped_fences_stay_missing() {
  Run r(fault("200000000", R"("fault":"FENCE_DROP","endpoint":"2","count":"1")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(400ms);
  body<wire::OrderReport>(es.ask(order(1, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
  group(es.recv());
  const auto terminal = es.recv();
  assert(body<wire::OrderReport>(terminal).state.filled == 1);
  const std::uint64_t first = decode(terminal).wire_sequence - 2;
  body<wire::OrderReport>(es.ask(order(2, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
  es.recv();
  es.recv();
  const auto fence = es.recv();
  assert(body<wire::PublicationFence>(fence).child_id == id(2)); // the next one is not dropped
  es.write(es.frame(wire::OrderStatus{id(5), id(1)}));
  assert(!body<wire::OrderReport>(es.recv()).publication_fence);
  es.write(es.frame(wire::ReplayReports{id(6), first, decode(fence).wire_sequence, 10}));
  const auto batch = body<wire::ReplayBatch>(es.recv());
  assert(batch.complete && batch.records.value.size() >= 7);
  int fences = 0;
  for (const auto &record : batch.records.value)
    fences += record.type == 14;
  assert(fences == 1); // child 2's only
}

// LATE_GROUP: after the terminal report, one more execution for the same child, cumulative
// raised by its quantity, under a new execution ID and without a fence.
void late_group_follows_the_terminal_report() {
  Run r(fault("1000000000", R"("fault":"LATE_GROUP","endpoint":"2")"));
  Socket es(r.live, 2);
  login(es);
  std::this_thread::sleep_for(300ms);
  body<wire::OrderReport>(es.ask(order(1, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
  const auto first = group(es.recv());
  assert(body<wire::OrderReport>(es.recv()).state.filled == 1); // terminal: IOC
  body<wire::PublicationFence>(es.recv());
  const auto late = group(es.recv());
  assert(late.child_id == id(1) && late.execution_id != first.execution_id);
  assert(late.cumulative_target_quantity == first.cumulative_target_quantity + 1 &&
         late.target_leaves == 0 && late.postings.value.size() == first.postings.value.size() &&
         late.postings.value[0].position_change == first.postings.value[0].position_change);
  assert(late.cumulative_fees.value[0].amount >= first.cumulative_fees.value[0].amount);
}

void held_frames_keep_their_order() {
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
  k.hold(1, 50);
  k.admit(InputKind::Frame, 1, {1}, note(1));
  k.admit(InputKind::Frame, 2, {1}, note(2)); // another endpoint is not held
  clock = 10;
  k.hold(1, 0); // a shorter hold must not let a later frame overtake
  k.admit(InputKind::Frame, 1, {1}, note(3));
  k.admit(InputKind::Disconnect, 1, {}, note(4));
  clock = 100;
  io.run();
  assert((ran == std::vector<std::pair<int, SimTime>>{{2, 0}, {1, 50}, {3, 50}, {4, 50}}));
}

void feed_loss_and_truth() {
  const auto truth = temp("marketlab_faults_truth.jsonl");
  {
    Run r(fault("100000000", R"("fault":"FEED","channel":"2","path":"A","loss_bp":"10000",
                              "delay_ns":"0","jitter_ns":"0")") +
              fault("700000000", R"("fault":"FEED","channel":"2","path":"BOTH","loss_bp":"10000",
                              "delay_ns":"5","jitter_ns":"0")") +
              fault("800000000", R"("fault":"STALL","duration_ns":"50000000")"),
          truth);
    Socket es(r.live, 2);
    login(es);
    std::this_thread::sleep_for(300ms);
    for (const std::uint64_t child : {1u, 2u}) {
      body<wire::OrderReport>(es.ask(order(child, "LAB:MES:DEC26", Side::Buy, 700'000, 1)));
      es.recv();
      es.recv();
      es.recv();
      std::this_thread::sleep_for(900ms);
    }
  }
  std::ifstream in(truth);
  std::map<std::string, int> types;
  std::map<std::string, std::set<std::string>> lost;
  std::set<std::string> sources;
  for (std::string line; std::getline(in, line);) {
    const Json j = Json::parse(line);
    ++types[j["type"]];
    if (j["type"] == "packet" && j["channel"] == 2 && j["dropped"] == true)
      lost[j["packet_sequence"]].insert(j["path"].get<std::string>());
    if (j["type"] == "match")
      for (const auto &s : j["sources"])
        sources.insert(s["order"].get<std::string>());
  }
  assert(types["match"] == 2 && types["fault"] == 3 && sources.size() == 1);
  std::size_t one = 0, both = 0;
  for (const auto &[sequence, paths] : lost)
    ++(paths.size() == 2 ? both : one);
  assert(one >= 1 && both >= 1);
  const auto mode = std::filesystem::status(truth).permissions();
  assert((mode & (std::filesystem::perms::group_all | std::filesystem::perms::others_all)) ==
         std::filesystem::perms::none);
  std::filesystem::remove(truth);
}

void sealing() {
  const auto file = temp("marketlab_seal_test.journal"), truth = temp("marketlab_seal_test.truth");
  const Scenario s = script("");
  Live live(file, s, truth);
  Socket fund(live, 5), es(live, 2);
  login(fund);
  login(es);
  auto o = order(1, "LAB:OIL_FUND", Side::Buy, 2'000, 1'000);
  o.tif = 2;
  body<wire::OrderReport>(fund.ask(o));
  assert(body<wire::OrderReport>(fund.recv()).state.lifecycle == 2);
  std::thread end([&] { live.finish(); });
  const auto last = body<wire::OrderReport>(fund.recv());
  assert(*last.state.terminal_reason ==
         static_cast<std::uint16_t>(wire::TerminalReasonCode::session_reset_value));
  closed(fund);
  closed(es);
  end.join();
  live.truth->finish();
  const Json r = Json::parse(live.live.result({{"JOURNAL", file}, {"TRUTH", truth}}, false));
  assert(r["lifecycle"] == "SEALED" && r["success"] == true && r["unresolved_children"].empty() &&
         r["final_public_cuts"].size() == 3);
  assert(r["artifacts"].size() == 2 && r["artifacts"][1]["privacy"] == "RESTRICTED_TRUTH" &&
         r["artifacts"][0]["length"] == std::to_string(std::filesystem::file_size(file)));

  // After the seal event an unseen order is refused, a known one still answers.
  Exchange e(shared(), kBundle, 1, false, s);
  e.open(0);
  Client c{2};
  auto &gateway = e.gateway(2);
  gateway.on_frame(c.connect(), 1);
  const auto known = order(1, "LAB:MES:DEC26", Side::Buy, 700'000, 1);
  gateway.on_frame(c.frame(known), 2);
  e.seal(3);
  assert(reason(gateway.on_frame(c.frame(order(2, "LAB:MES:DEC26", Side::Buy, 700'000, 1)), 4)
                    .at(0)) == code(wire::ReasonCode::session_not_ready_value));
  assert(body<wire::OrderReport>(gateway.on_frame(c.frame(known), 5).at(0)).child_id == id(1));
  std::filesystem::remove(file);
  std::filesystem::remove(truth);
}

void bad_faults() {
  const auto refused = [](const std::string &f) {
    try {
      script(fault("1", f));
    } catch (const std::runtime_error &) {
      return true;
    }
    return false;
  };
  assert(!refused(R"("fault":"DISCONNECT","endpoint":"5")"));
  assert(!refused(R"("fault":"FENCE_DROP","endpoint":"2","count":"3")") &&
         !refused(R"("fault":"LATE_GROUP","endpoint":"2")"));
  assert(refused(R"("fault":"FENCE_DROP","endpoint":"2")") &&
         refused(R"("fault":"LATE_GROUP","endpoint":"2","count":"1")"));
  assert(refused(R"("fault":"EXPLODE")") && refused(R"("fault":"DISCONNECT")") &&
         refused(R"("fault":"DISCONNECT","endpoint":"4")") &&
         refused(R"("fault":"DISCONNECT","endpoint":"2","count":"1")") &&
         refused(R"("fault":"STALL","duration_ns":"6000000000")") &&
         refused(R"("fault":"STALE_HOLDINGS","stale":"MAYBE")") &&
         refused(R"("fault":"FEED","channel":"1","path":"C","loss_bp":"1","delay_ns":"0",
                   "jitter_ns":"0")"));
}
} // namespace

int main() {
  bad_faults();
  held_frames_keep_their_order();
  one_segment_fails_while_the_other_trades();
  lost_and_cut_reports_are_replayed();
  delayed_reports_and_forwarding_hold();
  hold_is_a_pipeline();
  duplicated_reports_are_recognizable();
  dropped_fences_stay_missing();
  late_group_follows_the_terminal_report();
  feed_loss_and_truth();
  sealing();
  std::puts("faults_test: all passed");
}
