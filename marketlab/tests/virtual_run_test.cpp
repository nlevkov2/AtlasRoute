// Virtual runs: deterministic, replayable, with explicit tie orders; and the corrections,
// background latency and tie-order options they exercise. Exit 0 = pass.
#include "live_harness.hpp"
#include "marketlab/virtual_run.hpp"

#include <nlohmann/json.hpp>

using namespace marketlab;
using namespace marketlab::test;
using Json = nlohmann::json;

namespace {
constexpr SimTime kMs = 1'000'000;

Scenario script(const std::string &head, const std::string &events) {
  const auto path = temp("marketlab_virtual_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1",)" << head << R"("events":[)"
                      << events << "]}";
  auto s = load_scenario(path, *catalog());
  std::filesystem::remove(path);
  return s;
}
JournalEntry input(SimTime at, std::uint32_t endpoint, std::vector<std::uint8_t> frame) {
  return {at, at, at, InputKind::Frame, endpoint, std::move(frame)};
}
const RunId kRun = shared().configuration.run.bytes();

void long_run_is_deterministic_and_replays() {
  const Scenario s = script(R"("background":{"seed":"5","add_latency_ms":"7"},)", "");
  const auto file = temp("marketlab_virtual_test.journal");
  std::string first;
  for (int round = 0; round < 2; ++round) {
    Exchange e(shared(), kBundle, 5, false, s);
    InputJournal journal(file, e.identity());
    assert(run_virtual(e, kRun, 5'000 * kMs, {}, &journal) == 5'002); // open, steps, seal
    journal.finish(e.digests());
    assert(round == 0 || first == e.digests());
    first = e.digests();
  }
  Exchange again(shared(), kBundle, 5, false, s);
  for (const auto &entry : InputJournal::read(file).entries)
    again.replay(entry);
  assert(again.digests() == first);
  std::filesystem::remove(file);

  Exchange prompt(shared(), kBundle, 5, false, script(R"("background":{"seed":"5"},)", ""));
  run_virtual(prompt, kRun, 5'000 * kMs);
  assert(prompt.digests() != first); // the latency changes the market
}

// A cancel and the fill that races it at the same instant: both orders are legal, and each is
// exact.
void simultaneous_cancel_and_fill() {
  const std::string quote =
      R"({"time_ns":"10000000","type":"PLACE","ref":"q","instrument":"LAB:OIL_FUND","side":"SELL",
          "price":"25","quantity":"1000","tif":"DAY"})";
  for (const SimTime cancel_at : {10 * kMs, 10 * kMs + 1}) { // inputs precede the script at a tie
    Exchange e(shared(), kBundle, 1, false, script("", quote));
    Client c{5};
    auto o = order(1, "LAB:OIL_FUND", Side::Buy, 2'500, 1'000);
    o.tif = 2;
    std::vector<JournalEntry> inputs{input(1, 5, c.connect()), input(2, 5, c.frame(o)),
                                     input(cancel_at, 5, c.frame(wire::CancelOrder{id(9), id(1)}))};
    run_virtual(e, kRun, 20 * kMs, inputs);
    c.seq = 3;
    const auto status =
        body<wire::OrderReport>(
            e.gateway(5).on_frame(c.frame(wire::OrderStatus{id(4), id(1)}), 21 * kMs).at(0))
            .state;
    const bool cancelled = cancel_at == 10 * kMs;
    assert(status.filled == (cancelled ? 0u : 1'000u));
    assert(*status.terminal_reason ==
           static_cast<std::uint16_t>(cancelled ? wire::TerminalReasonCode::user_cancelled_value
                                                : wire::TerminalReasonCode::filled_value));
  }
}

Json snapshot(Gateway &g, Client &c, SimTime now) {
  wire::ChunkAssembly assembly(wire::kRecoverySnapshotChunks, wire::kRecoverySnapshotBytes);
  wire::RecoveryCut cut;
  for (const auto &f : g.on_frame(c.frame(wire::AccountSnapshotRequest{id(6), {}}), now)) {
    const auto part = body<wire::RecoverySnapshotChunk>(f);
    assert(assembly.add(part.snapshot_id, part.chunk_index, part.chunk_count, part.total_hash,
                        part.content.value));
    cut = part.cut;
  }
  const auto whole = assembly.complete();
  assert(whole);
  const auto json = wire::validate_account_snapshot(whole.value(), kRun, cut);
  assert(json);
  return Json::parse(json.value());
}

void corrections() {
  const std::string offers =
      R"({"time_ns":"0","type":"PLACE","ref":"m","instrument":"LAB:MES:DEC26","side":"SELL",
          "price":"7000","quantity":"9","tif":"DAY"},
         {"time_ns":"0","type":"PLACE","ref":"f","instrument":"LAB:OIL_FUND","side":"SELL",
          "price":"25","quantity":"1500","tif":"DAY"},
         {"time_ns":"30000000","type":"CORRECT","endpoint":"2"},
         {"time_ns":"30000000","type":"CORRECT","endpoint":"5","price":"24.9933"})";
  Exchange e(shared(), kBundle, 1, false, script("", offers));
  std::map<std::uint32_t, Frames> sent;
  e.on_reports = [&](std::uint32_t id, const Frames &f) {
    sent[id].insert(sent[id].end(), f.begin(), f.end());
  };
  Client mes{2}, fund{5};
  auto o = order(2, "LAB:OIL_FUND", Side::Buy, 2'500, 1'500);
  o.tif = 2;
  run_virtual(e, kRun, 40 * kMs,
              {input(1, 2, mes.connect()), input(2, 5, fund.connect()),
               input(3, 2, mes.frame(order(1, "LAB:MES:DEC26", Side::Buy, 700'000, 2))),
               input(4, 5, fund.frame(o))});
  const auto bust = body<wire::Correction>(sent[2].at(0));
  assert(sent[2].size() == 1 && bust.child_id == id(1) && !bust.replacement_execution &&
         bust.reason == 1);
  const auto change = body<wire::Correction>(sent[5].at(0));
  const auto replacement = group(sent[5].at(1));
  assert(change.reason == 2 && change.replacement_execution == replacement.execution_id &&
         replacement.target_price == atlas::Rational::make(249'933, 10'000).value());
  // 1.5 shares at 24.9933 is 37.48995, which settles as 37.49.
  assert(replacement.settlements.value.at(0).rounded.amount == -3'749'000'000);

  const Json a = snapshot(e.gateway(2), mes, 41 * kMs), b = snapshot(e.gateway(5), fund, 41 * kMs);
  assert(a["positions"].empty() && a["corrections"].size() == 1 && a["executions"].size() == 1);
  assert(a["balances"][0]["amount"] == "999998"); // the fee stays
  assert(b["positions"][0]["steps"] == "1500" && b["executions"].size() == 2 &&
         b["corrections"][0].contains("replacement_execution_id"));
  assert(b["balances"][0]["amount"] == "999962.5"); // 37.49 and a one-cent fee

  bool threw = false;
  try {
    e.gateway(2).correct(42 * kMs, {}); // the only execution is already busted
  } catch (const std::runtime_error &) {
    threw = true;
  }
  assert(threw);
}

void trades_are_identified() {
  Exchange e(shared(), kBundle, 5, false, script(R"("background":{"seed":"5"},)", ""));
  std::set<wire::Id> ids;
  std::int64_t last = 0;
  e.endpoints().at(1).feed = [&](const Packets &packets) {
    for (const auto &p : packets) {
      const auto d = wire::decode_market(p);
      assert(d);
      for (const auto &m : d.frame->messages)
        if (const auto *t = std::get_if<wire::Trade>(&m.payload)) {
          assert(t->trade_id && ids.insert(*t->trade_id).second);
          assert(t->event_time && t->event_time->domain == 4 && t->event_time->value_ns >= last);
          last = t->event_time->value_ns;
        }
    }
  };
  run_virtual(e, kRun, 3'000 * kMs);
  assert(ids.size() > 50 && last > 2'000 * kMs && last <= 3'000 * kMs);
}

void options() {
  const Scenario reversed = script(R"("implied_tie_order":"REVERSED",)", "");
  assert(reversed.native.reverse_ties);
  Exchange a(shared(), kBundle, 1, false, script("", "")), b(shared(), kBundle, 1, false, reversed);
  const auto m01 = local("LAB:CL:M01");
  auto shapes = [&](Exchange &e) {
    std::vector<Qty> out;
    for (const auto &r : e.endpoints().at(1).segment.engine.recipes(m01))
      out.push_back(static_cast<Qty>(r.sources.size()) * 100 +
                    static_cast<Qty>(r.sources.back().slot));
    return out;
  };
  auto x = shapes(a), y = shapes(b);
  std::reverse(y.begin(), y.end());
  assert(x == y && x.size() > 3);
}
} // namespace

int main() {
  long_run_is_deterministic_and_replays();
  simultaneous_cancel_and_fill();
  corrections();
  trades_are_identified();
  options();
  std::puts("virtual_run_test: all passed");
}
