// Assert-based self-checks for the FX triangle on the segment gateway (spec §9.4): admission,
// one-hop conversion between a pair's future, spot and link, inverted quoting with side reversal,
// rounded report quantity against exact settlement, residual cancellation. Exit 0 = pass.
#include "live_harness.hpp"
#include "marketlab/virtual_run.hpp"

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr std::uint32_t kFx = 4;
constexpr Price kTick = 10'000; // 0.0001 at scale 8

Frames only(Frames f, std::size_t n) {
  assert(f.size() == n);
  return f;
}
struct OpenAccount : FuturesAccount {
  using FuturesAccount::FuturesAccount;
  using Account::position;
};
std::shared_ptr<OpenAccount> account; // of the latest fx_segment()
std::unique_ptr<Segment> fx_segment() {
  NativeOptions native;
  native.fx = true;
  // The catalog fee is one USD per spot base unit, so one contract's worth of spot is over the
  // configured fee cap.
  auto limits = shared().configuration.account_limits;
  limits.fee_cap.coefficient *= 100;
  account = std::make_shared<OpenAccount>(id(777), catalog(), shared().configuration.authoritative,
                                          limits);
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

void non_inverted() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  const std::uint32_t spot = local("LAB:EUR_USD:SPOT"), future = local("LAB:EUR_USD:FUTURE");
  rest(*s, "LAB:EUR_USD:FUTURE", Side::Sell, 7'400 * kTick, 2);
  // Both conversions of the same two contracts are displayed; neither is a source of the other.
  assert(s->engine.implied_depth(spot, Side::Buy, {0, 1}, 3) ==
         (std::vector<std::pair<Price, Qty>>{{7'400 * kTick, 250'000}}));
  assert(s->engine.best_executable(local("LAB:EUR_USD:LINK"), Side::Buy) == 7'400 * kTick);

  // 300,000 EUR is two whole 125,000 EUR contracts; the rest is cancelled, not taken again
  // through the link.
  auto out = only(s->gateway.on_frame(
                      c.frame(order(1, "LAB:EUR_USD:SPOT", Side::Buy, 7'400 * kTick, 300'000)), 0),
                  3);
  const auto g = group(out[1]);
  assert(g.target_quantity == 250'000 && g.target_price == points(37, 50));
  assert(g.postings.value.size() == 1 && g.postings.value[0].position_change == 250'000 &&
         g.postings.value[0].policy_id == 157);
  assert(g.settlements.value.size() == 2 && g.settlements.value[0].currency_id == 2 &&
         g.settlements.value[0].exact == points(250'000) &&
         g.settlements.value[1].currency_id == 1 &&
         g.settlements.value[1].exact == points(-185'000) &&
         g.settlements.value[1].residual == points(0));
  assert(!s->engine.book(future).best_ask());

  // Future from spot: whole contracts only, and a spot remainder under 1,000 is cancelled.
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'400 * kTick, 250'500);
  out = only(s->gateway.on_frame(
                 c.frame(order(2, "LAB:EUR_USD:FUTURE", Side::Buy, 7'400 * kTick, 3)), 0),
             3);
  assert(group(out[1]).target_quantity == 2 && group(out[1]).settlements.value.empty());
  assert(!s->engine.book(spot).best_ask());
}

void inverted() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  const auto buy = [&](std::uint64_t child, Side side, std::uint64_t qty) {
    return s->gateway.on_frame(
        c.frame(order(child, "LAB:USD_CAD:SPOT", side, 13'514 * kTick, qty)), 0);
  };
  // Buying USD/CAD sells CAD futures: it needs futures bids, and 0.7400 USD/CAD is 1/0.74 CAD/USD,
  // 1.3514 rounded away from the buyer.
  rest(*s, "LAB:USD_CAD:FUTURE", Side::Buy, 7'400 * kTick, 2);
  assert(s->engine.best_executable(local("LAB:USD_CAD:SPOT"), Side::Buy) == 13'514 * kTick);
  only(buy(1, Side::Sell, 150'000), 2); // the bids are no source for a seller
  auto g = group(only(buy(2, Side::Buy, 150'000), 3)[1]);
  // Two 100,000 CAD contracts are USD 148,000.
  assert(g.target_quantity == 148'000 && g.target_price == points(50, 37));
  assert(g.postings.value[0].policy_id == 165);
  assert(g.settlements.value[0].currency_id == 1 &&
         g.settlements.value[0].exact == points(148'000) &&
         g.settlements.value[1].currency_id == 3 &&
         g.settlements.value[1].exact == points(-200'000));

  // From the link, quoted like spot: one contract is 100,000 / 1.3514 = 73,997.336... USD. The
  // report rounds up to a whole unit, the settlement keeps the exact amount and its cent residual.
  rest(*s, "LAB:USD_CAD:LINK", Side::Sell, 13'514 * kTick, 1);
  g = group(only(buy(3, Side::Buy, 100'000), 3)[1]);
  const auto exact = points(500'000'000, 6757);
  assert(g.target_quantity == 73'998 && g.settlements.value[0].exact == exact);
  assert(g.settlements.value[0].rounded.amount == 7'399'734'000'000);
  assert(g.settlements.value[0].residual ==
         atlas::subtract(exact, points(7'399'734, 100)).value());
  assert(g.settlements.value[1].exact == points(-100'000) &&
         g.settlements.value[1].residual == points(0));

  // A reprice keeps the exact base amount and settles the quote amount at the new rate. A bust
  // takes the spot position back; the reported amounts never moved cash.
  const auto spot_id = instrument(*catalog(), "LAB:USD_CAD:SPOT").id.bytes();
  const auto cash = account->cash_balance();
  assert(account->position(spot_id) == 148'000 + 73'998);
  g = group(only(s->gateway.correct(0, points(13'515, 10'000)), 2)[1]);
  assert(g.target_price == points(13'515, 10'000) && g.settlements.value[0].exact == exact &&
         g.settlements.value[1].exact ==
             atlas::multiply(exact, points(-13'515, 10'000)).value());
  assert(account->position(spot_id) == 148'000 + 73'998);
  assert(s->gateway.correct(0, std::nullopt).size() == 1);
  assert(account->position(spot_id) == 148'000 && account->cash_balance() == cash);

  // Future from spot: one contract takes ceil(100,000 / 1.3514) USD of a spot bid and prices at
  // 1 / 1.3514 = 0.73997..., rounded down for the seller.
  rest(*s, "LAB:USD_CAD:SPOT", Side::Sell, 13'514 * kTick, 80'000);
  assert(s->engine.best_executable(local("LAB:USD_CAD:FUTURE"), Side::Sell) == 7'399 * kTick);
  g = group(only(s->gateway.on_frame(
                     c.frame(order(4, "LAB:USD_CAD:FUTURE", Side::Sell, 7'399 * kTick, 1)), 0),
                 3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(5000, 6757));
  assert(s->engine.book(local("LAB:USD_CAD:SPOT")).depth_at(Side::Sell, 13'514 * kTick) ==
         80'000 - 73'998);
}

// One contract from spot levels that are each too small for it.
void sweeps() {
  auto s = fx_segment();
  Client c{kFx};
  assert(s->gateway.on_frame(c.connect(), 0).size() == 1);
  // 125,000 EUR: 100,000 at 0.7400 and 25,000 of the next level, 0.74004 on average.
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'400 * kTick, 100'000);
  rest(*s, "LAB:EUR_USD:SPOT", Side::Sell, 7'402 * kTick, 50'000);
  assert(s->engine.best_executable(local("LAB:EUR_USD:FUTURE"), Side::Buy) == 7'401 * kTick);
  auto g = group(only(s->gateway.on_frame(
                          c.frame(order(1, "LAB:EUR_USD:FUTURE", Side::Buy, 7'401 * kTick, 1)), 0),
                      3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(18'501, 25'000));
  assert(s->engine.book(local("LAB:EUR_USD:SPOT")).depth_at(Side::Sell, 7'402 * kTick) == 25'000);

  // 100,000 CAD: USD 40,000 at 1.3514 is CAD 54,056, the other CAD 45,944 at 1.3500 is
  // USD 34,032.59..., taken as 34,033 units. The future prices at the exact USD over 100,000.
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'514 * kTick, 40'000);
  rest(*s, "LAB:USD_CAD:SPOT", Side::Buy, 13'500 * kTick, 40'000);
  assert(s->engine.best_executable(local("LAB:USD_CAD:FUTURE"), Side::Buy) == 7'404 * kTick);
  g = group(only(s->gateway.on_frame(
                     c.frame(order(2, "LAB:USD_CAD:FUTURE", Side::Buy, 7'404 * kTick, 1)), 0),
                 3)[1]);
  assert(g.target_quantity == 1 && g.target_price == points(12'493, 16'875));
  assert(s->engine.book(local("LAB:USD_CAD:SPOT")).depth_at(Side::Buy, 13'500 * kTick) ==
         40'000 - 34'033);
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
  read(md->publish());
  assert(implied == 250'000 && traded == 0);
  assert(s->engine.submit(local("LAB:EUR_USD:SPOT"), {98, Side::Buy, 7'400 * kTick, 125'000,
                                                      Tif::Ioc})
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
    assert(spot.last_trade() == 13'514 * kTick &&
           spot.depth_at(Side::Buy, 13'514 * kTick) == 150'000 - 148'000);
    assert(round == 0 || digests == e.digests());
    digests = e.digests();
  }
}
} // namespace

int main() {
  admission();
  non_inverted();
  inverted();
  sweeps();
  feed();
  scripted_run();
  std::puts("fx_test: ok");
}
