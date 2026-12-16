// Assert-based self-checks for the FX triangle on the segment gateway (spec §9.4): admission, the
// spot fee, each book implied from the other two with the link quoted as the futures-spot basis,
// link-spread improvement, inverted quoting with side reversal, rounded report quantity against
// exact settlement, residual cancellation and calendar-derived futures alternatives. Exit 0 = pass.
#include "live_harness.hpp"
#include "marketlab/virtual_run.hpp"

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr std::uint32_t kFx = 4;
constexpr Price kTick = 10'000; // 0.0001 at scale 8
constexpr Price kPoint = 1'000; // the link tick, 0.00001

Frames only(Frames f, std::size_t n) {
  assert(f.size() == n);
  return f;
}
struct OpenAccount : FuturesAccount {
  using Account::position;
  using FuturesAccount::FuturesAccount;
};
std::shared_ptr<OpenAccount> account; // of the latest fx_segment()
std::unique_ptr<Segment> fx_segment() {
  NativeOptions native;
  native.fx = true;
  account = std::make_shared<OpenAccount>(id(777), catalog(), shared().configuration.authoritative,
                                          shared().configuration.account_limits);
  return std::make_unique<Segment>(gateway_config(shared(), kFx), catalog(), account, native);
}
atlas::Rational points(std::int64_t n, std::int64_t d = 1) {
  return atlas::Rational::make(n, d).value();
}

void admission() {
  NativeOptions native;
  const auto before = engine_instruments(*catalog(), kFx, native).size();
  native.fx = true;
  // Spot and link of both pairs; the TRIANGLE definitions carry the policy and have no book.
  assert(engine_instruments(*catalog(), kFx, native).size() == before + 4);
  auto plain = segment(kFx);
  Client c{kFx};
  assert(plain->gateway.on_frame(c.connect(), 0).size() == 1);
  assert(reason(only(plain->gateway.on_frame(
                         c.frame(order(1, "LAB:EUR_USD:SPOT", Side::Buy, 7'400 * kTick, 1000)), 0),
                     1)[0]) == code(ReasonCode::unsupported_definition_value));
}

// The LAB spot fee is USD 1 per 100,000 base units, so spot orders fit the normal fee cap.
void spot_fee() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'400 * kTick, 1'000'000);
  auto g =
      group(only(s->gateway.on_frame(
                     c.frame(order(1, "LAB:EUR_USD:SPOT", Side::Buy, 7'400 * kTick, 125'000)), 0),
                 3)[1]);
  assert(g.target_quantity == 125'000 && g.cumulative_fees.value[0].amount == 125'000'000); // $1.25
  // A one-million-unit order is USD 10 of fees at most.
  g = group(only(s->gateway.on_frame(
                     c.frame(order(2, "LAB:EUR_USD:SPOT", Side::Buy, 7'400 * kTick, 875'000)), 0),
                 3)[1]);
  assert(g.cumulative_fees.value[0].amount == 875'000'000);
}

void non_inverted() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  const std::uint32_t spot = local("LAB:EUR_USD:SPOT"), future = local("LAB:EUR_USD:FUTURE"),
                      link = local("LAB:EUR_USD:LINK");
  // Spot = future - link: buying it lifts futures offers and hits link bids. 0.7400 - 0.00105 is
  // 0.73895, which a buyer rounds up to 0.7390; the link bid takes the improvement, 0.00100.
  rest(*s, "LAB:EUR_USD:FUTURE", Side::Sell, 7'400 * kTick, 2);
  rest(*s, "LAB:EUR_USD:LINK", Side::Buy, 105 * kPoint, 2);
  assert(s->engine.implied_depth(spot, Side::Buy, {0}, 3) ==
         (std::vector<std::pair<Price, Qty>>{{7'390 * kTick, 250'000}}));
  // 300,000 EUR is two whole 125,000 EUR contracts; the rest is cancelled.
  auto out = only(s->gateway.on_frame(
                      c.frame(order(1, "LAB:EUR_USD:SPOT", Side::Buy, 7'390 * kTick, 300'000)), 0),
                  3);
  auto g = group(out[1]);
  assert(g.target_quantity == 250'000 && g.target_price == points(739, 1000));
  assert(g.postings.value.size() == 1 && g.postings.value[0].position_change == 250'000 &&
         g.postings.value[0].policy_id == 157);
  assert(g.settlements.value.size() == 2 && g.settlements.value[0].currency_id == 2 &&
         g.settlements.value[0].exact == points(250'000) &&
         g.settlements.value[1].currency_id == 1 &&
         g.settlements.value[1].exact == points(-184'750) &&
         g.settlements.value[1].residual == points(0));
  assert(!s->engine.book(future).best_ask() && !s->engine.book(link).best_bid());
  assert(s->engine.book(link).last_trade() == 100 * kPoint); // improved

  // Future = spot + link: whole contracts only, and a spot remainder under 1,000 is cancelled.
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'390 * kTick, 250'500);
  rest(*s, "LAB:EUR_USD:LINK", Side::Sell, 100 * kPoint, 3);
  out = only(
      s->gateway.on_frame(c.frame(order(2, "LAB:EUR_USD:FUTURE", Side::Buy, 7'400 * kTick, 3)), 0),
      3);
  g = group(out[1]);
  assert(g.target_quantity == 2 && g.target_price == points(74, 100));
  assert(g.settlements.value.empty());
  assert(!s->engine.book(spot).best_ask());
  assert(s->engine.book(link).depth_at(Side::Sell, 100 * kPoint) == 1);

  // Link = future - spot: 0.7405 - 0.7400.
  rest(*s, "LAB:EUR_USD:FUTURE", Side::Sell, 7'405 * kTick, 1);
  rest(*s, "LAB:EUR_USD:SPOT", Side::Buy, 7'400 * kTick, 125'000);
  assert(s->engine.best_executable(link, Side::Buy) == 50 * kPoint);
  g = group(
      only(s->gateway.on_frame(c.frame(order(3, "LAB:EUR_USD:LINK", Side::Buy, 50 * kPoint, 1)), 0),
           3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(1, 2000));
}

void inverted() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  const auto buy = [&](std::uint64_t child, Side side, Price price, std::uint64_t qty) {
    return s->gateway.on_frame(c.frame(order(child, "LAB:USD_CAD:SPOT", side, price, qty)), 0);
  };
  // Buying USD/CAD buys the OTC rate: it sells CAD futures (their bids) and sells the link. 0.7400
  // USD per CAD is 50/37 CAD per USD, less a 0.00100 basis: 49,963/37,000, 1.3504 rounded up. The
  // link at that price is no exact link tick, so the buyer pays the exact rate.
  rest(*s, "LAB:USD_CAD:FUTURE", Side::Buy, 7'400 * kTick, 2);
  rest(*s, "LAB:USD_CAD:LINK", Side::Buy, 100 * kPoint, 2);
  assert(s->engine.best_executable(local("LAB:USD_CAD:SPOT"), Side::Buy) == 13'504 * kTick);
  only(buy(1, Side::Sell, 13'504 * kTick, 150'000), 2); // the bids are no source for a seller
  auto g = group(only(buy(2, Side::Buy, 13'504 * kTick, 150'000), 3)[1]);
  // Two 100,000 CAD contracts are USD 200,000 / rate, 148,110 rounded up.
  const auto rate = points(49'963, 37'000), base = points(7'400'000'000, 49'963);
  assert(g.target_quantity == 148'110 && g.target_price == rate);
  assert(g.postings.value[0].policy_id == 165);
  assert(g.settlements.value[0].currency_id == 1 && g.settlements.value[0].exact == base &&
         g.settlements.value[1].currency_id == 3 &&
         g.settlements.value[1].exact == points(-200'000));
  assert(s->engine.book(local("LAB:USD_CAD:LINK")).last_trade() == 100 * kPoint);

  // A reprice keeps the exact base amount and settles the quote amount at the new rate. A bust
  // takes the spot position back; the reported amounts never moved cash.
  const auto spot_id = instrument(*catalog(), "LAB:USD_CAD:SPOT").id.bytes();
  const auto cash = account->cash_balance();
  assert(account->position(spot_id) == 148'110);
  g = group(only(s->gateway.correct(0, points(13'505, 10'000)), 2)[1]);
  assert(g.target_price == points(13'505, 10'000) && g.settlements.value[0].exact == base &&
         g.settlements.value[1].exact == atlas::multiply(base, points(-13'505, 10'000)).value());
  assert(s->gateway.correct(0, std::nullopt).size() == 1);
  assert(account->position(spot_id) == 0 && account->cash_balance() == cash);

  // Future = 1 / (spot + link): buying it sells USD at 1.3500 and the link at 0.00100. One contract
  // is ceil(100,000 / 1.35) USD of the spot bid, priced at 1 / 1.351 = 0.740192..., 0.7402 rounded.
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'500 * kTick, 80'000);
  rest(*s, "LAB:USD_CAD:LINK", Side::Buy, 100 * kPoint, 1);
  assert(s->engine.best_executable(local("LAB:USD_CAD:FUTURE"), Side::Buy) == 7'402 * kTick);
  g = group(only(
      s->gateway.on_frame(c.frame(order(4, "LAB:USD_CAD:FUTURE", Side::Buy, 7'402 * kTick, 1)), 0),
      3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(1000, 1351));
  assert(s->engine.book(local("LAB:USD_CAD:SPOT")).depth_at(Side::Buy, 13'500 * kTick) ==
         80'000 - 74'075);

  // Link = 1 / future - spot: 50/37 - 1.35 = 1/740, 0.00136 rounded up.
  rest(*s, "LAB:USD_CAD:FUTURE", Side::Buy, 7'400 * kTick, 1);
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'500 * kTick, 80'000);
  assert(s->engine.best_executable(local("LAB:USD_CAD:LINK"), Side::Buy) == 136 * kPoint);
  g = group(only(
      s->gateway.on_frame(c.frame(order(5, "LAB:USD_CAD:LINK", Side::Buy, 136 * kPoint, 1)), 0),
      3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(1, 740));
}

// One contract from spot levels that are each too small for it.
void sweeps() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  // 125,000 EUR: 100,000 at 0.7400 and 25,000 of the next level, 0.74004 on average. Plus a 0.00100
  // link, 0.74104, which a buyer rounds up to 0.7411; the link offer takes the improvement,
  // 0.00106.
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'400 * kTick, 100'000);
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'402 * kTick, 50'000);
  rest(*s, "LAB:EUR_USD:LINK", Side::Sell, 100 * kPoint, 1);
  assert(s->engine.best_executable(local("LAB:EUR_USD:FUTURE"), Side::Buy) == 7'411 * kTick);
  auto g = group(only(
      s->gateway.on_frame(c.frame(order(1, "LAB:EUR_USD:FUTURE", Side::Buy, 7'411 * kTick, 1)), 0),
      3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(7'411, 10'000));
  assert(s->engine.book(local("LAB:EUR_USD:SPOT")).depth_at(Side::Sell, 7'402 * kTick) == 25'000);
  assert(s->engine.book(local("LAB:EUR_USD:LINK")).last_trade() == 106 * kPoint);

  // 100,000 CAD: USD 40,000 at 1.3514 is CAD 54,056, the other CAD 45,944 at 1.3500 is
  // USD 34,032.59..., taken as 34,033 units: 16,875/12,493 CAD per USD on average. Buying the CAD
  // future sells that and a 0.00100 link: 12,493,000/16,887,493, 0.7398 rounded up.
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'514 * kTick, 40'000);
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'500 * kTick, 40'000);
  rest(*s, "LAB:USD_CAD:LINK", Side::Buy, 100 * kPoint, 1);
  assert(s->engine.best_executable(local("LAB:USD_CAD:FUTURE"), Side::Buy) == 7'398 * kTick);
  g = group(only(
      s->gateway.on_frame(c.frame(order(2, "LAB:USD_CAD:FUTURE", Side::Buy, 7'398 * kTick, 1)), 0),
      3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(12'493'000, 16'887'493));
  assert(s->engine.book(local("LAB:USD_CAD:SPOT")).depth_at(Side::Buy, 13'500 * kTick) ==
         40'000 - 34'033);
}

// Futures first: a calendar-derived alternative precedes spot and link at an equal price.
void calendar_alternatives() {
  const InstrumentRules outright{kTick, 1, 1'000, kTick, 2 * 100'000'000};
  const InstrumentRules spread{kTick, 1, 1'000, -100'000'000, 100'000'000};
  const InstrumentRules spot{kTick, 1, 1'000'000, kTick, 2 * 100'000'000};
  const InstrumentRules basis{kPoint, 1, 1'000, -100'000'000, 100'000'000};
  SegmentEngine e({{1, outright, {}},
                   {2, outright, {}},
                   {3, spread, {{1, 1}, {2, -1}}},
                   {4, spot, {}},
                   {5, basis, {}}});
  using Role = Recipe::Fx::Role;
  e.add_fx_route(1, 1, 4, 5, {Role::future, false, 125'000, 100'000'000});
  assert(e.recipes(1).size() == 2 && !e.recipes(1)[0].fx && e.recipes(1)[1].fx);
  const auto sell = [&](std::uint32_t id, Price p, Qty q) {
    assert(e.submit(id, {9, Side::Sell, p, q, Tif::Day}).rested == q);
  };
  sell(2, 7'400 * kTick, 1); // the next expiry
  sell(3, 0, 1);             // the calendar, flat
  sell(4, 7'390 * kTick, 125'000);
  sell(5, 100 * kPoint, 1);
  const auto r = e.submit(1, {8, Side::Buy, 7'400 * kTick, 1, Tif::Ioc});
  assert(r.filled == 1 && r.executions.size() == 1 && r.executions[0].recipe == 0);
  assert(!e.book(2).best_ask() && e.book(4).best_ask() && e.book(5).best_ask());
  assert(e.submit(1, {8, Side::Buy, 7'400 * kTick, 1, Tif::Ioc}).executions.at(0).recipe == 1);
}

// The spot book's converted level and its trade on the LAB feed, in base units.
void feed() {
  auto s = fx_segment();
  const auto definitions = load_definitions(
      ATLAS_SOURCE_DIR "/scenarios/shared/foundation/catalog.json", catalog_hash(shared()));
  auto md = make_publisher(shared(), kFx, s->engine, definitions);
  const auto spot = instrument(*catalog(), "LAB:EUR_USD:SPOT").id.bytes();
  std::uint64_t implied = 0, traded = 0;
  const auto read = [&](const Packets &packets) {
    for (const auto &bytes : packets) {
      const auto d = wire::decode_market(bytes);
      assert(d);
      for (const auto &m : d.frame->messages)
        if (const auto *b = std::get_if<wire::BookDelta>(&m.payload)) {
          if (b->instrument_id == spot && b->domain != 1 && b->action == 6)
            implied = *b->quantity;
        } else if (const auto *t = std::get_if<wire::Trade>(&m.payload)) {
          if (t->instrument_id == spot) {
            assert(t->quantity_domain ==
                   static_cast<std::uint8_t>(wire::QuantityDomainCode::spot_base_step_value));
            traded = t->quantity;
          }
        }
    }
  };
  read(md->open());
  rest(*s, "LAB:EUR_USD:FUTURE", Side::Sell, 7'400 * kTick, 2);
  rest(*s, "LAB:EUR_USD:LINK", Side::Buy, 100 * kPoint, 2);
  read(md->publish());
  assert(implied == 250'000 && traded == 0);
  assert(
      s->engine.submit(local("LAB:EUR_USD:SPOT"), {98, Side::Buy, 7'390 * kTick, 125'000, Tif::Ioc})
          .filled == 125'000);
  read(md->publish());
  assert(implied == 125'000 && traded == 125'000);
}

void scripted_run() {
  const Scenario s =
      load_scenario(ATLAS_SOURCE_DIR "/scenarios/marketlab/fx-triangle.json", *catalog());
  assert(s.native.fx);
  std::string digests;
  for (int round = 0; round < 2; ++round) {
    Exchange e(shared(), kBundle, 1, false, s);
    run_virtual(e, shared().configuration.run.bytes(), 2'000'000);
    const auto &engine = e.endpoints().at(kFx).segment.engine;
    const auto &spot = engine.book(local("LAB:USD_CAD:SPOT"));
    assert(!engine.book(local("LAB:USD_CAD:FUTURE")).best_bid());
    assert(spot.last_trade() == 13'504 * kTick &&
           spot.depth_at(Side::Buy, 13'504 * kTick) == 150'000 - 148'110);
    assert(round == 0 || digests == e.digests());
    digests = e.digests();
  }
}
} // namespace

int main() {
  admission();
  spot_fee();
  non_inverted();
  inverted();
  sweeps();
  calendar_alternatives();
  feed();
  scripted_run();
  std::puts("fx_test: ok");
}
