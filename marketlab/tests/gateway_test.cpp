// Assert-based self-checks for the segment gateway on the shared LAB v1 wire. Exit 0 = pass.
#include "gateway_client.hpp"

#include <atlas/wire/export.hpp>
#include <nlohmann/json.hpp>

#include <fstream>
#include <iterator>

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr SimTime kSec = 1'000'000'000;
constexpr std::uint32_t kEnergy = 1, kEquity = 2;

Frames only(Frames f, std::size_t n) {
  assert(f.size() == n);
  return f;
}
void login(SegmentGateway &gw, const Client &c, SimTime now = 0) {
  const auto out = only(gw.on_frame(c.connect(), now), 1);
  assert(decode(out[0]).wire_sequence == 0 &&
         body<wire::SessionReady>(out[0]).next_command_seq == 1);
  assert(gw.connected());
}

void catalog_adapter() {
  const auto energy = engine_instruments(*catalog(), kEnergy),
             equity = engine_instruments(*catalog(), kEquity);
  assert(energy.size() == 38 && equity.size() == 3); // 26 CL months, 12 strategies; ES, MES, NES
  SegmentEngine e(energy);
  assert(e.book(local("LAB:CL:M01")).rules().tick == 1 &&
         SegmentEngine(equity).book(local("LAB:ES:DEC26")).rules().tick == 25);
  assert((e.exposure(local("LAB:SP:LAB"))[0] == 1 && e.exposure(local("LAB:SP:LAB"))[1] == -1));
  assert(reference_price(*catalog(), instrument(*catalog(), "LAB:CL:M01")) == 7'000);
}

void handshake() {
  auto s = segment(kEquity);
  Client c{kEquity};
  auto refused = [&](const std::vector<std::uint8_t> &f, ReasonCode r) {
    const auto out = only(s->gateway.on_frame(f, 0), 1);
    assert(reason(out[0]) == code(r) && decode(out[0]).wire_sequence == 0);
    assert(s->gateway.must_close() && !s->gateway.connected());
    s->gateway.on_disconnect();
  };
  refused(c.encode(wire::Heartbeat{1, {}}, 1, 1), ReasonCode::session_not_ready_value);
  refused(Client{kEnergy}.connect(), ReasonCode::wrong_segment_value);
  refused(c.connect(1), ReasonCode::session_not_ready_value); // nothing to resume
  wire::Connect bad{
      id(900), id(901), 0, 0, config_hash(shared()).bytes, config_hash(shared()).bytes, {}};
  refused(c.encode(bad, 0, 0), ReasonCode::config_mismatch_value);
  bad.catalog_hash = catalog_hash(shared()).bytes;
  bad.credential.value = {1, 2, 3};
  refused(c.encode(bad, 0, 0), ReasonCode::session_not_ready_value);

  login(s->gateway, c);
  auto garbage = c.frame(wire::Heartbeat{1, {}});
  garbage[4] = 9; // unsupported version
  assert(s->gateway.on_frame(garbage, 0).empty() && s->gateway.must_close());
}

void outright_fill_reports_and_fees() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  rest(*s, "LAB:MES:DEC26", Side::Sell, 700'000, 2);
  rest(*s, "LAB:MES:DEC26", Side::Sell, 700'025, 1);
  const auto out =
      only(s->gateway.on_frame(c.frame(order(1, "LAB:MES:DEC26", Side::Buy, 700'025, 5)), 0), 4);
  for (std::size_t i = 0; i < out.size(); ++i)
    assert(decode(out[i]).wire_sequence == i + 1);
  const auto accepted = body<wire::OrderReport>(out[0]);
  assert(accepted.child_id == id(1) && accepted.state.lifecycle == 1 && accepted.state.leaves == 5);
  const auto g1 = group(out[1]), g2 = group(out[2]);
  assert(g1.target_quantity == 2 && g1.target_price == atlas::Rational::make(7000).value() &&
         g1.target_leaves == 3);
  assert(g2.target_quantity == 1 && g2.cumulative_target_quantity == 3 &&
         g2.execution_id != g1.execution_id);
  assert(g1.postings.value.size() == 1 && g1.postings.value[0].position_change == 2);
  assert(g2.cumulative_fees.value[0].amount == 300'000'000); // $1 per lot, 1e-8 units
  const auto done = body<wire::OrderReport>(out[3]).state;
  assert(done.lifecycle == 3 && done.filled == 3 && done.leaves == 0 &&
         done.cumulative_fee.amount == 300'000'000);
  assert(*done.terminal_reason ==
         static_cast<std::uint16_t>(wire::TerminalReasonCode::ioc_remainder_cancelled_value));

  rest(*s, "LAB:MES:DEC26", Side::Buy, 699'975, 1);
  const auto sold =
      only(s->gateway.on_frame(c.frame(order(2, "LAB:MES:DEC26", Side::Sell, 699'975, 1)), 0), 3);
  assert(group(sold[1]).postings.value[0].position_change == -1);
  assert(*body<wire::OrderReport>(sold[2]).state.terminal_reason ==
         static_cast<std::uint16_t>(wire::TerminalReasonCode::filled_value));
}

// Spread fills post both legs; leg prices always reproduce the traded spread price.
void spread_postings() {
  auto check = [](const wire::EconomicGroup &g, std::int64_t qty) {
    assert(g.postings.value.size() == 2 && g.views.value.size() == 1);
    assert(g.postings.value[0].position_change == qty &&
           g.postings.value[1].position_change == -qty);
    assert(atlas::subtract(g.postings.value[0].allocated_price, g.postings.value[1].allocated_price)
               .value() == g.target_price);
  };
  auto s = segment(kEnergy);
  Client c{kEnergy};
  login(s->gateway, c);
  rest(*s, "LAB:CL:M01", Side::Sell, 7'001, 3);
  rest(*s, "LAB:CL:M02", Side::Buy, 6'799, 3);
  auto out = only(s->gateway.on_frame(c.frame(order(1, "LAB:SP:LAB", Side::Buy, 202, 2)), 0), 3);
  const auto implied = group(out[1]);
  check(implied, 2);
  assert(implied.postings.value[0].allocated_price ==
         atlas::from_scaled(7'001, 2).value()); // source economics
  assert(implied.postings.value[0].policy_id == 97);

  auto d = segment(kEnergy);
  Client c2{kEnergy};
  login(d->gateway, c2);
  rest(*d, "LAB:SP:LAB", Side::Buy, 195, 1);
  out = only(d->gateway.on_frame(c2.frame(order(1, "LAB:SP:LAB", Side::Sell, 195, 1)), 0), 3);
  const auto direct = group(out[1]);
  check(direct, -1);
  assert(direct.postings.value[0].allocated_price ==
         atlas::Rational::make(70).value()); // frozen reference anchor
  assert(direct.postings.value[0].policy_id == 96);
}

// Direct strategy trades follow each catalog allocation policy and keep the quote identity; implied
// ones post what the sources really cost, over several levels where a bundle needs them.
void strategy_allocations() {
  const auto account = [] { // strips are larger than the manifest's gross and margin caps
    auto limits = shared().configuration.account_limits;
    limits.gross_cap.coefficient = limits.margin_cap.coefficient = 90'000'000'000'000'000;
    auto start = shared().configuration.authoritative;
    start.futures_cash.coefficient = 90'000'000'000'000'000;
    return std::make_shared<FuturesAccount>(id(1), catalog(), start, limits);
  };
  const auto points = [](std::int64_t n, std::int64_t d = 1) {
    return atlas::Rational::make(n, d).value();
  };
  const auto trade = [&](Segment &s, Client &c, std::uint64_t child, const char *alias, Side side,
                         Price price) {
    const auto out = s.gateway.on_frame(c.frame(order(child, alias, side, price, 1)), 0);
    assert(out.size() == 3);
    return group(out[1]);
  };
  auto s = segment(kEnergy, gateway_config(shared(), kEnergy), account());
  Client c{kEnergy};
  login(s->gateway, c);
  const auto direct = [&](std::uint64_t child, const char *alias, Price price) {
    rest(*s, alias, Side::Sell, price, 1);
    const auto g = trade(*s, c, child, alias, Side::Buy, price);
    std::vector<atlas::Rational> prices;
    for (const auto &p : g.postings.value)
      prices.push_back(p.allocated_price);
    return prices;
  };
  using Prices = std::vector<atlas::Rational>;
  // Catalog references and settlements are all 70 for CL months.
  assert((direct(1, "LAB:SA:THREE", 7'101) == Prices(3, points(7'101, 100))));
  assert((direct(2, "LAB:FS:THREE", 7'101) == Prices(3, points(7'101, 100))));
  assert((direct(3, "LAB:BF:LAB", 5) == Prices{points(70), points(70), points(1'401, 20)}));
  assert((direct(4, "LAB:CF:LAB", 5) ==
          Prices{points(70), points(70), points(70), points(1'401, 20)}));
  assert((direct(5, "LAB:RATIO:LAB", 7'010) == Prices{points(70), points(699, 10)}));
  assert((direct(6, "LAB:EA:LAB", -6'990) == Prices{points(70), points(70), points(699, 10)}));
  assert(direct(7, "LAB:UDS:FUTURES_DIRECT", 7'000) == Prices(3, points(70))); // direct only

  // A butterfly's two middle lots come from two bid levels: two postings, exact quote.
  rest(*s, "LAB:CL:M01", Side::Sell, 7'001, 1);
  rest(*s, "LAB:CL:M02", Side::Buy, 6'900, 1);
  rest(*s, "LAB:CL:M02", Side::Buy, 6'899, 1);
  rest(*s, "LAB:CL:M03", Side::Sell, 6'801, 1);
  const auto bf = trade(*s, c, 8, "LAB:BF:LAB", Side::Buy, 3);
  assert(bf.postings.value.size() == 4 && bf.target_price == points(3, 100));
  assert(bf.postings.value[1].position_change == -1 && bf.postings.value[2].position_change == -1 &&
         bf.postings.value[1].allocated_price == points(69) &&
         bf.postings.value[2].allocated_price == points(6'899, 100));

  // The strip average 70.00666... shows as 70.01, posts 70, 70.01 and 70.01, and views one price.
  rest(*s, "LAB:CL:M01", Side::Sell, 7'000, 1);
  rest(*s, "LAB:CL:M02", Side::Sell, 7'001, 1);
  rest(*s, "LAB:CL:M03", Side::Sell, 7'001, 1);
  assert(s->engine.best_executable(local("LAB:SA:THREE"), Side::Buy) == 7'001);
  assert(!s->engine.best_executable(local("LAB:UDS:FUTURES_DIRECT"), Side::Buy));
  const auto sa = trade(*s, c, 9, "LAB:SA:THREE", Side::Buy, 7'001);
  assert(sa.target_price == points(21'002, 300) && sa.postings.value.size() == 3 &&
         sa.postings.value[0].allocated_price == points(70) && sa.views.value.size() == 4);
  for (std::size_t k = 1; k < 4; ++k)
    assert(sa.views.value[k].policy_id == 999 && sa.views.value[k].price == sa.target_price);

  // The 26-leg strip: one lot of every month, one report.
  for (const auto &leg : instrument(*catalog(), "LAB:SA:TWENTY_SIX").legs)
    assert(s->engine.submit(local_id(leg.instrument), {99, Side::Sell, 7'000, 1, Tif::Day}).rested);
  const auto long_strip = trade(*s, c, 10, "LAB:SA:TWENTY_SIX", Side::Buy, 7'000);
  assert(long_strip.postings.value.size() == 26 && long_strip.target_price == points(70));
}

// Rates strategies quote at scale 2 over SR3 legs at scale 4 (tick 0.0025).
void rates_strategies() {
  constexpr std::uint32_t kRates = 3;
  const auto points = [](std::int64_t n, std::int64_t d = 1) {
    return atlas::Rational::make(n, d).value();
  };
  using Posting = std::tuple<std::string, std::int64_t, atlas::Rational>;
  const auto postings = [](const wire::EconomicGroup &g) {
    std::vector<Posting> out;
    for (const auto &p : g.postings.value) {
      std::string name;
      for (const auto &i : catalog()->definitions().instruments)
        if (i.id.bytes() == p.instrument_id)
          name = i.aliases.front();
      out.emplace_back(name.substr(8), p.position_change, p.allocated_price);
    }
    return out;
  };
  const auto trade = [&](const std::vector<std::tuple<const char *, Side, Price, Qty>> &resting,
                         const char *alias, Side side, Price price, Qty qty, unsigned depth = 1) {
    auto limits = shared().configuration.account_limits;
    limits.gross_cap.coefficient = 90'000'000'000'000'000;
    Segment s(gateway_config(shared(), kRates), catalog(),
              std::make_shared<FuturesAccount>(id(1), catalog(),
                                               shared().configuration.authoritative, limits),
              {depth});
    Client c{kRates};
    login(s.gateway, c);
    for (const auto &[name, on, at, lots] : resting)
      rest(s, name, on, at, lots);
    for (const auto i : s.engine.instruments())
      s.engine.book(i).take_changes();
    const auto out = s.gateway.on_frame(
        c.frame(order(1, alias, side, price, static_cast<std::uint64_t>(qty))), 0);
    std::vector<std::pair<Price, Qty>> prints;
    for (const auto &t : s.engine.book(local(alias)).take_changes().trades)
      prints.emplace_back(t.price, t.qty);
    return std::pair{out.size() == 3 ? std::optional(group(out[1])) : std::nullopt, prints};
  };
  using Postings = std::vector<Posting>;
  using Prints = std::vector<std::pair<Price, Qty>>;
  constexpr Side B = Side::Buy, S = Side::Sell;
  assert(engine_instruments(*catalog(), kRates).size() == 10);

  // SP from its legs: 70.0025 - 69.9950 = 0.0075 shows as 0.01 and the spread buyer keeps the rest.
  const auto [sp, sp_prints] = trade({{"LAB:SR3:M1", S, 700'025, 2}, {"LAB:SR3:M2", B, 699'950, 2}},
                                     "LAB:MIXED_SP:LAB", B, 1, 2);
  assert(sp && sp->target_price == points(75, 10'000) && (sp_prints == Prints{{1, 2}}));
  assert((postings(*sp) ==
          Postings{{"M1", 2, points(700'025, 10'000)}, {"M2", -2, points(69'995, 1'000)}}));

  // OUT of a spread: 70 - 0.01 bids 69.99 for M2, on tick.
  const auto [out, out_prints] = trade(
      {{"LAB:SR3:M1", B, 700'000, 1}, {"LAB:MIXED_SP:LAB", S, 1, 1}}, "LAB:SR3:M2", S, 699'900, 1);
  assert(out && out->target_price == points(6'999, 100) && (out_prints == Prints{{699'900, 1}}));

  // BF middle leg (CME's split example at this tick): (70.0025 + 70 - 0.01) / 2 = 69.99625 is half
  // a tick above 69.9950, so one lot of each pair fills at 69.9950 and one at 69.9975.
  const auto [bf, bf_prints] = trade(
      {{"LAB:SR3:M1", B, 700'025, 2}, {"LAB:SR3:M3", B, 700'000, 2}, {"LAB:MIXED_BF:LAB", S, 1, 2}},
      "LAB:SR3:M2", S, 699'950, 4);
  assert(bf && bf->target_price == points(6'999'625, 100'000));
  assert((postings(*bf) ==
          Postings{{"M2", -2, points(69'995, 1'000)}, {"M2", -2, points(699'975, 10'000)}}));
  assert((bf_prints == Prints{{699'950, 2}, {699'975, 2}}));
  // The other butterfly keeps the exact price privately and prints the rounded one.
  const auto [exact, exact_prints] = trade({{"LAB:SR3:M1", B, 700'025, 1},
                                            {"LAB:SR3:M3", B, 700'000, 1},
                                            {"LAB:MIXED_CALENDARS:LAB", S, 1, 1}},
                                           "LAB:SR3:M2", S, 699'950, 2);
  assert(exact && (postings(*exact) == Postings{{"M2", -2, points(6'999'625, 100'000)}}) &&
         (exact_prints == Prints{{699'950, 2}}));

  // AI averages its legs inward; the same legs never imply AB or PK, and no average implies a leg.
  const std::vector<std::tuple<const char *, Side, Price, Qty>> legs{{"LAB:SR3:M1", S, 700'000, 1},
                                                                     {"LAB:SR3:M2", S, 700'025, 1},
                                                                     {"LAB:SR3:M3", S, 700'050, 1},
                                                                     {"LAB:SR3:M4", S, 700'075, 1}};
  const auto [ai, ai_prints] = trade(legs, "LAB:AI:FOUR", B, 7'001, 1);
  assert(ai && ai->postings.value.size() == 4 && ai->target_price == points(7'000'375, 100'000) &&
         (ai_prints == Prints{{7'001, 1}}));
  assert(!trade(legs, "LAB:AB:DIRECT", B, 7'100, 1).first);
  assert(!trade(legs, "LAB:PK:LEGACY", B, 7'100, 1).first);
  auto strip = legs;
  strip[0] = {"LAB:AI:FOUR", S, 6'900, 1};
  assert(!trade(strip, "LAB:SR3:M1", B, 800'000, 1).first);

  // Direct trades: legs anchored at 70, the last one solved; PK moves every leg from settlement by
  // a quarter of its own move from 2.
  const auto direct = [&](const char *alias, Price price) {
    return postings(*trade({{alias, S, price, 1}}, alias, B, price, 1).first);
  };
  const auto at = points(70);
  assert(
      (direct("LAB:MIXED_SP:LAB", 1) == Postings{{"M1", 1, at}, {"M2", -1, points(6'999, 100)}}));
  assert((direct("LAB:MIXED_BF:LAB", 1) ==
          Postings{{"M1", 1, at}, {"M2", -2, at}, {"M3", 1, points(7'001, 100)}}));
  assert((direct("LAB:AB:DIRECT", 7'001) ==
          Postings{{"M1", 1, at}, {"M2", 1, at}, {"M3", 1, at}, {"M4", 1, points(7'004, 100)}}));
  const auto moved = points(700'025, 10'000);
  assert((direct("LAB:PK:LEGACY", 201) ==
          Postings{{"M1", 1, moved}, {"M2", 1, moved}, {"M3", 1, moved}, {"M4", 1, moved}}));

  // Depth 2 across scales: BF with M1 bought as SP + M2, would buy and
  // sell M2, so it is excluded. AI with M1 bought as SP + M2 is legal and keeps the quote identity.
  const auto [deep, deep_prints] = trade({{"LAB:MIXED_SP:LAB", S, 1, 1},
                                          {"LAB:SR3:M2", S, 700'000, 2},
                                          {"LAB:SR3:M3", S, 700'000, 1},
                                          {"LAB:SR3:M4", S, 700'000, 1}},
                                         "LAB:AI:FOUR", B, 7'001, 1, 2);
  assert(deep && deep->target_price == points(28'001, 400));
  assert((postings(*deep) ==
          Postings{{"M1", 1, points(7'001, 100)}, {"M2", 1, at}, {"M3", 1, at}, {"M4", 1, at}}));
}

// At depth 2 a leg taken through another route still gets one exact price and the quote holds.
void depth_two_postings() {
  const auto account = make_account(shared());
  Segment deep(gateway_config(shared(), kEnergy), catalog(), account, {2});
  std::size_t recipes = 0;
  for (const auto i : deep.engine.instruments())
    recipes += deep.engine.recipes(i).size();
  std::printf("depth-2 energy universe: %zu recipes\n", recipes);
  Client c{kEnergy};
  login(deep.gateway, c);
  // SA:THREE with M01 bought as SP + M02, so two M02 lots are consumed at different prices.
  rest(deep, "LAB:SP:LAB", Side::Sell, 100, 1);
  rest(deep, "LAB:CL:M02", Side::Sell, 6'900, 1);
  rest(deep, "LAB:CL:M02", Side::Sell, 6'902, 1);
  rest(deep, "LAB:CL:M03", Side::Sell, 6'800, 1);
  const auto out =
      only(deep.gateway.on_frame(c.frame(order(1, "LAB:SA:THREE", Side::Buy, 6'901, 1)), 0), 3);
  const auto g = group(out[1]);
  assert(g.postings.value.size() == 3);
  atlas::Rational sum;
  for (const auto &p : g.postings.value) {
    assert(p.position_change == 1);
    sum = atlas::add(sum, p.allocated_price).value();
  }
  assert(sum == atlas::Rational::make(20'702, 100).value()); // 1 + 69 + 69.02 + 68
  assert(atlas::divide(sum, atlas::Rational::make(3).value()).value() == g.target_price);
}

void order_rejections_and_idempotency() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  auto rejected = [&](wire::NewOrder o, ReasonCode r) {
    const auto out = only(s->gateway.on_frame(c.frame(o), 0), 1);
    assert(reason(out[0]) == code(r) && body<wire::Reject>(out[0]).child_id == o.child_id);
  };
  const auto good = order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1);
  auto o = good;
  o.instrument_id = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  rejected(o, ReasonCode::wrong_segment_value);
  o = good;
  o.instrument_id = id(77);
  o.instrument_id[8] = 0xFF;
  o.instrument_id[9] = 0xFF;
  rejected(o, ReasonCode::unsupported_definition_value);
  o = good;
  o.definition_version = 9;
  rejected(o, ReasonCode::unsupported_definition_value);
  o = good;
  o.tif = 2; // DAY
  rejected(o, ReasonCode::unsupported_tif_value);
  o = good;
  o.limit_price = 700'001;
  rejected(o, ReasonCode::invalid_price_value);
  o = good;
  o.limit_price = 800'025; // past the buy guard
  rejected(o, ReasonCode::invalid_price_value);
  o = good;
  o.quantity = 1'001;
  rejected(o, ReasonCode::invalid_quantity_value);

  only(s->gateway.on_frame(c.frame(good), 0), 2); // accepted, then IOC remainder cancelled
  auto again = good;
  again.request_id = id(555); // same order, new request
  const auto status = body<wire::OrderReport>(only(s->gateway.on_frame(c.frame(again), 0), 1)[0]);
  assert(status.state.lifecycle == 3 && status.originating_request == id(555));
  again.quantity = 2;
  rejected(again, ReasonCode::integrity_fault_value);

  assert(reason(only(s->gateway.on_frame(c.frame(wire::CancelOrder{id(3), id(1)}), 0), 1)[0]) ==
         code(ReasonCode::cancel_rejected_value));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::CancelOrder{id(3), id(88)}), 0), 1)[0]) ==
         code(ReasonCode::unknown_child_value));
  assert(body<wire::OrderReport>(
             only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), {}}), 0), 1)[0])
             .child_id == id(1));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(88)}), 0), 1)[0]) ==
         code(ReasonCode::unknown_child_value));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::RFQ{id(5), good.instrument_id}), 0),
                     1)[0]) == code(ReasonCode::unsupported_definition_value));
}

// Limits come from the manifest: $250,000 margin, $1,000,000 gross reference value.
void financial_admission() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  std::uint64_t child = 1;
  const auto send = [&](const char *alias, Side side, std::uint64_t qty) {
    return s->gateway.on_frame(c.frame(order(child++, alias, side, 700'000, qty)), 0);
  };
  rest(*s, "LAB:ES:DEC26", Side::Sell, 700'000, 10);
  // One ES is $350,000 of reference value: two fit, three do not.
  assert(reason(only(send("LAB:ES:DEC26", Side::Buy, 3), 1)[0]) ==
         code(ReasonCode::risk_refused_value));
  only(send("LAB:ES:DEC26", Side::Buy, 2), 3);
  assert(reason(only(send("LAB:ES:DEC26", Side::Buy, 1), 1)[0]) ==
         code(ReasonCode::risk_refused_value));
  // MES does not offset ES, and reducing a position is always possible.
  assert(reason(only(send("LAB:MES:DEC26", Side::Sell, 9), 1)[0]) ==
         code(ReasonCode::risk_refused_value));
  rest(*s, "LAB:ES:DEC26", Side::Buy, 700'000 - 25, 1);
  s->engine.submit(local("LAB:ES:DEC26"), {99, Side::Buy, 700'000, 20, Tif::Day});
  only(send("LAB:ES:DEC26", Side::Sell, 2), 3);
  only(send("LAB:MES:DEC26", Side::Sell, 9), 2);

  // Margin binds before gross value where gross allows it; both calendar legs are charged.
  const auto &limits = shared().configuration.account_limits;
  auto wide = limits;
  wide.gross_cap.coefficient = 100'000'000LL * 100'000'000;
  const auto &cl = instrument(*catalog(), "LAB:CL:M01"), &sp = instrument(*catalog(), "LAB:SP:LAB");
  const auto &start = shared().configuration.authoritative;
  const auto refusal = [](const FuturesAccount &a, const atlas::InstrumentSpec &i,
                          std::int64_t lots, std::int64_t fee = 0) {
    const char *why = a.financial_refusal(i, lots, fee);
    return std::string(why ? why : "");
  };
  const FuturesAccount margin(id(1), catalog(), start, wide);
  assert(refusal(margin, cl, 50).empty() && refusal(margin, cl, -51) == "account margin limit");
  assert(refusal(margin, sp, 25).empty() && refusal(margin, sp, 26) == "account margin limit");
  assert(refusal(margin, cl, 1, limits.fee_cap.coefficient + 1) == "account fee limit");
  auto poor = start;
  poor.futures_cash.coefficient = 5'000LL * 100'000'000;
  const FuturesAccount cash(id(1), catalog(), poor, wide);
  assert(refusal(cash, cl, 1).empty() && refusal(cash, cl, 1, 1) == "insufficient account cash");

  // Stress limits are USD: coefficient in USD per contract of net factor exposure, both signs.
  auto stressed = wide;
  stressed.margin_cap.coefficient = wide.gross_cap.coefficient;
  auto rich = start;
  rich.futures_cash.coefficient = wide.gross_cap.coefficient;
  const auto &m02 = instrument(*catalog(), "LAB:CL:M02");
  stressed.stress = {{limits.stress.at(0).factor, atlas::Rational::make(1'000).value(),
                      atlas::Rational::make(20'000).value()}}; // factor 1 is CL M01
  const FuturesAccount stress(id(1), catalog(), rich, stressed);
  assert(refusal(stress, cl, 20).empty() && refusal(stress, cl, 21) == "account stress limit");
  assert(refusal(stress, sp, -21) == "account stress limit" && refusal(stress, m02, 900).empty());
  auto tight = cl;
  tight.admission.stress_rows.at(0).coefficient = atlas::Rational::make(500'000).value();
  stressed.stress.clear();
  const FuturesAccount own(id(1), catalog(), rich, stressed);
  assert(refusal(own, tight, 2).empty() && refusal(own, tight, 3) == "instrument stress limit");

  // The gross cap can be left out for a run; margin still binds.
  const auto uncapped = make_account(shared(), false);
  const auto &es = instrument(*catalog(), "LAB:ES:DEC26");
  assert(refusal(*make_account(shared()), es, 3) == "account gross exposure limit");
  assert(refusal(*uncapped, es, 25).empty() &&
         refusal(*uncapped, es, 26) == "account margin limit");

  // A seeded position above the limits can be reduced but not increased.
  auto seeded = start;
  seeded.positions = {{cl.id, atlas::QuantityDomain::contract, 60}};
  const FuturesAccount held(id(1), catalog(), seeded, wide);
  assert(refusal(held, cl, -5).empty() && refusal(held, cl, 1) == "account margin limit");
  assert(refusal(held, cl, -121) == "account margin limit"); // through flat into a larger short
}

void trading_states() {
  auto s = segment(kEnergy);
  Client c{kEnergy};
  login(s->gateway, c);
  rest(*s, "LAB:CL:M01", Side::Sell, 7'001, 3);
  rest(*s, "LAB:CL:M02", Side::Buy, 6'799, 3);
  const auto m1 = local("LAB:CL:M01"), sp = local("LAB:SP:LAB");
  assert(s->engine.best_executable(sp, Side::Buy) == 202);
  s->engine.set_state(m1, TradingState::halted);
  assert(reason(only(s->gateway.on_frame(c.frame(order(1, "LAB:CL:M01", Side::Buy, 7'001, 1)), 0),
                     1)[0]) == code(ReasonCode::not_open_value));
  assert(!s->engine.best_executable(sp, Side::Buy)); // a halted leg is no implied source
  assert(s->engine.implied_depth(sp, Side::Buy, {0}, 2).empty());
  only(s->gateway.on_frame(c.frame(order(2, "LAB:SP:LAB", Side::Buy, 202, 1)), 0), 2); // no fill
  assert(s->engine.submit(m1, {99, Side::Sell, 7'002, 1, Tif::Day}).reject ==
         RejectReason::NotOpen);
  s->engine.set_state(m1, TradingState::open);
  only(s->gateway.on_frame(c.frame(order(3, "LAB:SP:LAB", Side::Buy, 202, 1)), 0), 3);
}

void sequencing() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  const auto first = c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1));
  const auto second = c.frame(order(2, "LAB:ES:DEC26", Side::Buy, 700'000, 1));
  assert(reason(only(s->gateway.on_frame(second, 0), 1)[0]) ==
         code(ReasonCode::sequence_gap_value));
  assert(s->gateway.next_inbound_sequence() == 1); // nothing admitted past the gap
  only(s->gateway.on_frame(first, 0), 2);
  only(s->gateway.on_frame(second, 0), 2);
  assert(s->gateway.on_frame(first, 0).empty() &&
         !s->gateway.must_close()); // exact duplicate delivery
  const auto conflicting = c.encode(wire::Heartbeat{1, {}}, 1, 1);
  assert(reason(only(s->gateway.on_frame(conflicting, 0), 1)[0]) ==
         code(ReasonCode::integrity_fault_value));
  assert(s->gateway.must_close());
}

void credits() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  std::uint64_t child = 1;
  auto next = [&](SimTime t) {
    return s->gateway.on_frame(c.frame(order(child++, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), t);
  };
  for (int i = 0; i < 200; ++i)
    only(next(0), 2);
  assert(reason(only(next(0), 1)[0]) == code(ReasonCode::capacity_exceeded_value));
  // Control lane is separate; 1 ms refills exactly one order credit.
  body<wire::OrderReport>(
      only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(1)}), 0), 1)[0]);
  only(next(kSec / 1000), 2);
  assert(reason(only(next(kSec / 1000), 1)[0]) == code(ReasonCode::capacity_exceeded_value));
}

void replay_resume_and_retention() {
  auto config = gateway_config(shared(), kEquity);
  config.limits.retained_reports = 4;
  auto s = segment(kEquity, config);
  Client c{kEquity};
  login(s->gateway, c);
  const auto sent =
      only(s->gateway.on_frame(c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), 0), 2);
  s->gateway.on_disconnect();
  const auto ready = body<wire::SessionReady>(only(s->gateway.on_frame(c.connect(1), kSec), 1)[0]);
  assert(ready.next_command_seq == c.seq && ready.latest_report_seq == 2);
  const auto batch = body<wire::ReplayBatch>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), 1, 2, 10}), kSec), 1)[0]);
  assert(batch.complete && batch.records.value.size() == 2 &&
         batch.records.value[1].wire_sequence == 2);
  assert(std::equal(sent[1].begin() + 44, sent[1].end(),
                    batch.records.value[1].body.value.begin())); // original bytes
  const auto part = body<wire::ReplayBatch>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), 1, 2, 1}), kSec), 1)[0]);
  assert(!part.complete && part.records.value.size() == 1);
  for (std::uint64_t k = 2; k <= 3; ++k)
    only(s->gateway.on_frame(c.frame(order(k, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), kSec), 2);
  const auto gone = body<wire::RecoveryRequired>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(8), 1, 9, 10}), kSec), 1)[0]);
  assert(gone.reason == code(ReasonCode::snapshot_required_value));

  s->gateway.on_disconnect(); // a second, different session cannot replace the first
  assert(reason(only(s->gateway.on_frame(c.connect(0), kSec), 1)[0]) ==
         code(ReasonCode::session_not_ready_value));
}

void heartbeats() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  assert(s->gateway.on_timer(kSec / 2).empty());
  const auto hb = only(s->gateway.on_timer(kSec), 1);
  assert(decode(hb[0]).wire_sequence == 1 && !body<wire::Heartbeat>(hb[0]).echo_id); // sequenced
  const auto echo = only(s->gateway.on_frame(c.frame(wire::Heartbeat{42, {}}), 2 * kSec), 1);
  assert(body<wire::Heartbeat>(echo[0]).echo_id == 42u);
  assert(s->gateway.on_frame(c.frame(wire::Heartbeat{43, 1}), 2 * kSec)
             .empty()); // echoes are not echoed
  s->gateway.on_timer(4 * kSec);
  assert(s->gateway.connected());
  s->gateway.on_timer(5 * kSec); // three missed intervals
  assert(!s->gateway.connected());
}

// Reassemble and validate an account snapshot exactly as an engine would.
nlohmann::json account_snapshot(const Frames &frames) {
  wire::ChunkAssembly assembly(wire::kRecoverySnapshotChunks, wire::kRecoverySnapshotBytes);
  wire::RecoveryCut cut;
  for (const auto &f : frames) {
    const auto c = body<wire::RecoverySnapshotChunk>(f);
    assert(
        assembly.add(c.snapshot_id, c.chunk_index, c.chunk_count, c.total_hash, c.content.value));
    cut = c.cut;
  }
  const auto whole = assembly.complete();
  assert(whole);
  const auto json =
      wire::validate_account_snapshot(whole.value(), shared().configuration.run.bytes(), cut);
  assert(json);
  return nlohmann::json::parse(json.value());
}

void publication_fences() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  const wire::ChannelCut cut{kEquity, 1, 7, 2, 3};
  only(s->gateway.on_frame(c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), 0), 2);
  assert(s->gateway.fence(cut).empty()); // no trade, nothing public to wait for

  rest(*s, "LAB:ES:DEC26", Side::Sell, 700'000, 1);
  const auto filled =
      only(s->gateway.on_frame(c.frame(order(2, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), 0), 3);
  assert(!body<wire::OrderReport>(filled[2]).publication_fence); // not public yet
  const auto sent = only(s->gateway.fence(cut), 1);
  const auto f = body<wire::PublicationFence>(sent[0]);
  assert(f.child_id == id(2) && f.terminal_report_seq == decode(filled[2]).wire_sequence);
  assert(f.fence.watermarks.value.size() == 1 && f.fence.watermarks.value[0].packet_sequence == 7);
  assert(s->gateway.fence(cut).empty()); // once only

  const auto status = body<wire::OrderReport>(
      only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(2)}), 0), 1)[0]);
  assert(status.publication_fence->fence_id == f.fence.fence_id);
  const std::uint64_t seq = decode(sent[0]).wire_sequence; // fences are replayable reports
  const auto batch = body<wire::ReplayBatch>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), seq, seq, 1}), 0), 1)[0]);
  assert(batch.records.value[0].type == 14);
}

void account_snapshots_cover_both_endpoints() {
  const auto account = make_account(shared());
  auto energy = segment(kEnergy, gateway_config(shared(), kEnergy), account);
  auto equity = segment(kEquity, gateway_config(shared(), kEquity), account);
  Client cl{kEnergy}, es{kEquity};
  login(energy->gateway, cl);
  login(equity->gateway, es);
  const auto snapshot = [](Segment &s, Client &c) {
    return account_snapshot(
        s.gateway.on_frame(c.frame(wire::AccountSnapshotRequest{id(6), {}}), 0));
  };
  auto j = snapshot(*equity, es);
  assert(j["children"].empty() && j["positions"].empty() &&
         j["balances"][0]["amount"] == "1000000");
  assert(j["cut"]["account_revision"] == "1");

  rest(*energy, "LAB:SP:LAB", Side::Sell, 200, 2);
  rest(*equity, "LAB:ES:DEC26", Side::Sell, 700'000, 1);
  energy->gateway.on_frame(cl.frame(order(2, "LAB:SP:LAB", Side::Buy, 200, 2)), 0);
  energy->gateway.fence({kEnergy, 1, 5, 0, 2});
  const auto fill =
      equity->gateway.on_frame(es.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 2)), 0);
  j = snapshot(*equity, es);
  assert(j["children"].size() == 2 && j["executions"].size() == 2);
  const auto &first = j["children"][0]["state"], &second = j["children"][1]["state"];
  assert(first["endpoint_id"] == 2 && first["filled_quantity"] == "1" &&
         first["terminal_reason"] == "IOC_REMAINDER_CANCELLED");
  assert(second["endpoint_id"] == 1 && second.contains("publication_fence"));
  assert(j["positions"].size() == 3 && j["cumulative_fees"][0]["amount"] == "3"); // ES and two legs
  assert(j["balances"][0]["amount"] == "999997" && j["cut"]["account_revision"] == "3");
  assert(j["cut"]["included_report_seq"] == std::to_string(decode(fill.back()).wire_sequence));

  rest(*equity, "LAB:ES:DEC26", Side::Buy, 699'975, 1);
  equity->gateway.on_frame(es.frame(order(3, "LAB:ES:DEC26", Side::Sell, 699'975, 1)), 0);
  assert(snapshot(*equity, es)["positions"].size() == 2); // a flat position disappears

  // Child IDs are run-wide: the other endpoint can neither reuse nor read one.
  assert(reason(equity->gateway.on_frame(es.frame(order(2, "LAB:ES:DEC26", Side::Buy, 700'000, 1)),
                                         0)[0]) == code(ReasonCode::integrity_fault_value));
  assert(reason(equity->gateway.on_frame(es.frame(wire::OrderStatus{id(4), id(2)}), 0)[0]) ==
         code(ReasonCode::unknown_child_value));
  assert(reason(equity->gateway.on_frame(es.frame(wire::AccountSnapshotRequest{id(6), 999}),
                                         0)[0]) == code(ReasonCode::invalid_request_value));
}

void large_account_snapshots() {
  auto config = gateway_config(shared(), kEquity);
  assert(config.recovery_bytes == wire::kRecoverySnapshotBytes); // v1 serves up to 32 MiB
  config.recovery_bytes = 2 * 1'048'576;                          // keep the refusal case short
  auto s = segment(kEquity, config);
  Client c{kEquity};
  login(s->gateway, c);
  SimTime now = 0;
  const auto fill_to = [&](std::uint64_t last) {
    static std::uint64_t child = 1;
    for (; child <= last; ++child)
      only(s->gateway.on_frame(c.frame(order(child, "LAB:ES:DEC26", Side::Buy, 700'000, 1)),
                               now += kSec / 1000),
           2);
  };
  const auto request = [&] {
    return s->gateway.on_frame(c.frame(wire::AccountSnapshotRequest{id(6), {}}), now += kSec / 10);
  };
  fill_to(200);
  const auto chunks = request();
  assert(chunks.size() > 1 && account_snapshot(chunks)["children"].size() == 200);
  const std::uint64_t last = decode(chunks.back()).wire_sequence; // chunks are never replayed
  assert(reason(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), last, last, 1}), now)[0]) ==
         code(ReasonCode::invalid_request_value));
  fill_to(2'000); // past the former 1 MiB cap
  const auto more = request();
  assert(more.size() > 17 && account_snapshot(more)["children"].size() == 2'000);
  fill_to(6'000);
  assert(body<wire::RecoveryRequired>(only(request(), 1)[0]).reason ==
         code(ReasonCode::capacity_exceeded_value)); // refused whole, never truncated
}

void stage_trace() {
  const auto file = std::filesystem::temp_directory_path() / "marketlab_stage_trace_test.atjr";
  {
    SimTime t = 0;
    StageTrace trace(file, trace_identity(shared()), [&] { return t += 10; });
    auto s = segment(kEquity);
    s->gateway.trace(&trace);
    Client c{kEquity};
    login(s->gateway, c);
    rest(*s, "LAB:ES:DEC26", Side::Sell, 700'000, 1);
    const auto run = [&](const wire::NewOrder &o) {
      s->gateway.on_frame(c.frame(o), 0);
      s->gateway.submission()();
      const wire::ChannelCut cut{kEquity, 1, 7, 2, 3};
      s->gateway.published(wire::StageCode::m0_value, cut);
      s->gateway.published(wire::StageCode::m1_value, cut);
      s->gateway.fence(cut);
    };
    run(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1));
    run(order(2, "LAB:ES:DEC26", Side::Buy, 700'001, 1)); // off tick
    s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(1)}), 0);
    assert(!s->gateway.submission()); // only orders are traced
    assert(trace.finish() == 0);
  }
  std::ifstream in(file, std::ios::binary);
  const wire::Bytes bytes{std::istreambuf_iterator<char>(in), {}};
  std::filesystem::remove(file);
  const auto scan = wire::export_journal(bytes); // the shared exporter reads every record
  assert(scan.completeness == atlas::contracts::Completeness::complete &&
         scan.last_verified_offset == bytes.size());

  std::map<wire::Id, std::map<std::uint16_t, wire::TraceNode>> stages; // child, stage
  std::map<wire::Id, wire::Id> cause;
  for (std::size_t at = wire::decode_journal_header(bytes).consumed; at < bytes.size();) {
    const auto r = wire::decode_journal_record(std::span(bytes).subspan(at));
    assert(r);
    at += r.consumed;
    if (const auto *n = std::get_if<wire::TraceNode>(&r.frame->payload))
      stages[n->trace_id][n->stage] = *n;
    else
      assert(cause
                 .emplace(std::get<wire::TraceEdge>(r.frame->payload).destination,
                          std::get<wire::TraceEdge>(r.frame->payload).source)
                 .second);
  }
  auto &filled = stages[id(1)], &refused = stages[id(2)];
  const auto at = [&](wire::StageCode s) -> const wire::TraceNode & {
    return filled.at(static_cast<std::uint16_t>(s));
  };
  using S = wire::StageCode;
  assert(filled.size() == 8 && cause.size() == 9); // seven edges, and two for the refused order
  const auto ns = [&](S s) { return at(s).stamp.value_ns; };
  assert(ns(S::g1_value) - ns(S::g0_value) + ns(S::o0_value) - ns(S::g1_value) ==
         ns(S::o0_value) - ns(S::g0_value));
  for (const auto &[to, from] : {std::pair{S::g1_value, S::g0_value},
                                 {S::o0_value, S::g1_value},
                                 {S::o1_value, S::o0_value},
                                 {S::a0_value, S::o1_value},
                                 {S::a1_value, S::a0_value},
                                 {S::m0_value, S::o1_value},
                                 {S::m1_value, S::m0_value}})
    assert(cause.at(at(to).node_id) == at(from).node_id && ns(to) > ns(from));
  assert(at(S::m1_value).cut->packet_sequence == 7 && at(S::a0_value).outcome == 1);
  assert(refused.size() == 3 && !refused.contains(static_cast<std::uint16_t>(S::o0_value)));
  const auto &reply = refused.at(static_cast<std::uint16_t>(S::a0_value));
  assert(reply.outcome == 2 && !reply.reason.value.empty());
}
} // namespace

int main() {
  catalog_adapter();
  handshake();
  outright_fill_reports_and_fees();
  spread_postings();
  order_rejections_and_idempotency();
  strategy_allocations();
  rates_strategies();
  depth_two_postings();
  financial_admission();
  trading_states();
  sequencing();
  credits();
  replay_resume_and_retention();
  heartbeats();
  publication_fences();
  account_snapshots_cover_both_endpoints();
  large_account_snapshots();
  stage_trace();
  std::puts("gateway_test: all passed");
}
