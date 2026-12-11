// Assert-based self-checks for the segment engine's implied matching. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/background_generator.hpp"
#include "marketlab/rng.hpp"
#include "test_catalog.hpp"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace marketlab;
using namespace marketlab::lab;

namespace {

constexpr std::uint32_t kBg = 9; // background owner

OrderRequest buy(Price p, Qty q, Tif t = Tif::Day) { return {kBg, Side::Buy, p, q, t}; }
OrderRequest sell(Price p, Qty q, Tif t = Tif::Day) { return {kBg, Side::Sell, p, q, t}; }

void recipe_universe() {
  SegmentEngine e(catalog(kEnergySegment));
  // CL1 = CL1-2 + CL2; CL2 = CL1 - CL1-2 or CL2-3 + CL3; CL3 = CL2 - CL2-3; spreads from their
  // legs.
  assert(e.recipes(kCL).size() == 1 && e.recipes(kCL2).size() == 2 && e.recipes(kCL3).size() == 1);
  assert(e.recipes(kCL12).size() == 1 && e.recipes(kCL23).size() == 1);
  assert((e.exposure(kCL12) == std::vector<std::int64_t>{1, -1, 0}));
  assert((e.exposure(kCL3) == std::vector<std::int64_t>{0, 0, 1}));

  const auto refused = [](std::vector<EngineInstrument> bad) {
    try {
      SegmentEngine e(std::move(bad));
    } catch (const std::invalid_argument &) {
      return true;
    }
    return false;
  };
  assert(refused({{1, kClRules, {}}, {2, kClSpreadRules, {{99, 1}}}}));        // leg not on segment
  assert(refused({{1, kClRules, {}}, {2, kClSpreadRules, {{1, 1}, {1, 1}}}})); // repeated leg
  EngineInstrument ea{3, kClSpreadRules, {{1, 2}, {2, -1}}};
  ea.weights = {1, -1}; // quote not proportional to cash: no OUT
  assert(refused({{1, kClRules, {}}, {2, kClRules, {}}, ea}));
  ea.implied_out = false;
  assert(!refused({{1, kClRules, {}}, {2, kClRules, {}}, ea}));
  ea.weights = {-1, 1};
  assert(refused({{1, kClRules, {}}, {2, kClRules, {}}, ea}));
}

void implied_in_spread_from_legs() {
  SegmentEngine e(catalog(kEnergySegment));
  const auto a = e.submit(kCL, sell(7'001, 3));
  const auto b = e.submit(kCL2, buy(7'099, 2));
  for (const auto id : {kCL, kCL2, kCL12})
    e.book(id).take_changes();
  assert(e.best_executable(kCL12, Side::Buy) == -98); // CL1 ask - CL2 bid
  assert(e.best_executable(kCL12, Side::Sell) == std::nullopt);

  const auto r = e.submit(kCL12, buy(-98, 5, Tif::Ioc));
  assert(r.filled == 2 && r.cancelled == 3);
  assert(r.executions.size() == 1 && r.executions[0].implied && r.executions[0].price == -98);
  assert(r.resting_fills.size() == 2);
  // Sources are consumed in recipe order (declaration order: CL1, then CL2).
  assert(r.resting_fills[0].instrument == kCL && r.resting_fills[0].side == Side::Sell &&
         r.resting_fills[0].fill.resting == a.handle && r.resting_fills[0].fill.resting_left == 1);
  assert(r.resting_fills[1].instrument == kCL2 && r.resting_fills[1].side == Side::Buy &&
         r.resting_fills[1].fill.resting == b.handle);

  // One economic execution prints on all three books.
  std::map<std::uint32_t, TradePrint> trades;
  for (const auto id : {kCL, kCL2, kCL12})
    for (const auto &t : e.book(id).take_changes().trades)
      trades[id] = t;
  assert(trades.size() == 3);
  assert(trades[kCL12].price == -98 && trades[kCL12].qty == 2 &&
         trades[kCL12].aggressor == Side::Buy);
  assert(trades[kCL].price == 7'001 && trades[kCL].aggressor == Side::Buy);
  assert(trades[kCL2].price == 7'099 && trades[kCL2].aggressor == Side::Sell);
}

void direct_first_at_equal_price_then_implied_out() {
  SegmentEngine e(catalog(kEnergySegment));
  const auto direct = e.submit(kCL, sell(7'001, 1));
  e.submit(kCL12, sell(-100, 4)); // spread offer
  e.submit(kCL2, sell(7'101, 4)); // implied CL1 offer = -100 + 7101 = 7001
  assert(e.best_executable(kCL, Side::Buy) == 7'001);
  const auto r = e.submit(kCL, buy(7'001, 3));
  assert(r.filled == 3 && r.executions.size() == 2);
  assert(!r.executions[0].implied && r.resting_fills[0].fill.resting == direct.handle);
  assert(r.executions[1].implied && r.executions[1].qty == 2 && r.executions[1].price == 7'001);
  assert(e.book(kCL12).depth_at(Side::Sell, -100) == 2 &&
         e.book(kCL2).depth_at(Side::Sell, 7'101) == 2);
}

void better_implied_beats_worse_direct_and_limit_holds() {
  SegmentEngine e(catalog(kEnergySegment));
  e.submit(kCL, sell(7'003, 5));
  e.submit(kCL12, sell(-100, 1));
  e.submit(kCL2, sell(7'101, 1)); // implied 7001, one lot
  const auto r = e.submit(kCL, buy(7'003, 3));
  assert(r.executions.size() == 2 && r.executions[0].implied && r.executions[0].price == 7'001);
  assert(r.executions[1].price == 7'003 && r.executions[1].qty == 2);

  SegmentEngine f(catalog(kEnergySegment));
  f.submit(kCL12, sell(-100, 1));
  f.submit(kCL2, sell(7'101, 1));
  const auto miss = f.submit(kCL, buy(7'000, 1)); // implied 7001 does not cross 7000
  assert(miss.filled == 0 && miss.rested == 1 && f.book(kCL).best_bid() == 7'000);
  assert(f.cancel(miss.handle) == 1 && !f.cancel(miss.handle));
}

void handles_unique_across_books() {
  SegmentEngine e(catalog(kEnergySegment));
  const auto a = e.submit(kCL, buy(7'000, 1)), b = e.submit(kCL2, buy(7'000, 1));
  assert(a.handle != b.handle);
  assert(e.cancel(b.handle) == 1 && e.book(kCL).best_bid() == 7'000); // cancel hits the right book
}

constexpr std::uint32_t kA = 1; // slots 0.. of the Python reference are instruments kA..
std::vector<EngineInstrument> reference_universe() {
  const InstrumentRules rules{1, 1, 1'000, -10'000, 10'000};
  const auto F = AllocationProfile::F();
  return {{kA, rules, {}},
          {kA + 1, rules, {}},
          {kA + 2, rules, {}},
          {kA + 3, rules, {{kA, 1}, {kA + 1, -1}}, F, {}, 1, true, true, 1},
          {kA + 4, rules, {{kA, 1}, {kA + 1, -2}, {kA + 2, 1}}, F, {}, 1, true, true, 4},
          {kA + 5, rules, {{kA, 2}, {kA + 1, -1}}, F, {}, 1, true, true, 6},
          {kA + 6, rules, {{kA, 1}, {kA + 1, 1}, {kA + 2, 1}}, F, {}, 3, true, false, 8}};
}
Side side_of(int s) { return s > 0 ? Side::Buy : Side::Sell; }

// Every case of the independent exhaustive matcher: fills, exact cost, prices and what still rests.
void matches_the_python_reference() {
  std::ifstream in(ATLAS_SOURCE_DIR "/tests/reference/implied_cases.txt");
  std::size_t cases = 0;
  for (std::string line; std::getline(in, line); ++cases) {
    std::istringstream f(line);
    const auto next = [&] {
      std::int64_t v = 0;
      assert(f >> v);
      return v;
    };
    std::string policy;
    f >> policy;
    auto universe = reference_universe();
    for (auto &i : universe)
      i.unit = policy == "M" && !i.legs.empty() ? 4 : 1;
    if (policy != "F" && policy != "M")
      for (auto &i : universe) {
        // The reference gives no order TOP status, so K runs without that stage here.
        i.allocation = policy == "C" ? AllocationProfile::C() : AllocationProfile::K();
        i.allocation.top = i.allocation.direct_first = false;
      }
    SegmentEngine e(std::move(universe), static_cast<unsigned>(next()));
    for (auto n = next(); n > 0; --n) {
      const auto id = kA + static_cast<std::uint32_t>(next());
      const Side side = side_of(static_cast<int>(next()));
      const Price price = next();
      OrderBook &b = e.book(id); // directly: the case starts from books that may cross
      b.rest(b.allocate_handle(), kBg, side, price, next());
    }
    const auto target = kA + static_cast<std::uint32_t>(next());
    const Side side = side_of(static_cast<int>(next()));
    const Price limit = next();
    const auto r = e.submit(target, {7, side, limit, next(), Tif::Ioc});
    std::string arrow;
    f >> arrow;
    assert(arrow == "->" && r.filled == next());
    atlas::Rational cost;
    std::vector<std::pair<Price, Qty>> prices;
    for (const auto &x : r.executions) {
      cost =
          atlas::add(cost, atlas::multiply(x.exact, atlas::Rational::make(x.qty).value()).value())
              .value();
      if (prices.empty() || prices.back().first != x.price)
        prices.emplace_back(x.price, 0);
      prices.back().second += x.qty;
    }
    const auto numerator = next();
    assert(cost == atlas::Rational::make(numerator, next()).value());
    assert(static_cast<std::int64_t>(prices.size()) == next());
    for (const auto &[price, qty] : prices)
      assert(price == next() && qty == next());
    std::int64_t left = next();
    for (std::uint32_t id = kA; id < kA + 7; ++id)
      for (const auto &l : e.book(id).levels()) {
        assert(kA + static_cast<std::uint32_t>(next()) == id);
        assert(side_of(static_cast<int>(next())) == l.side && next() == l.price && next() == l.qty);
        --left;
      }
    assert(left == 0);
  }
  assert(cases == 2'000);
}

// Spec §8.4 shared-capacity example, in hundredths: deeper routes exist only at depth 2.
void shared_capacity_example() {
  const InstrumentRules rules{1, 1, 1'000, -50'000, 50'000};
  for (const unsigned depth : {0u, 1u, 2u}) {
    SegmentEngine e({{1, rules, {}},
                     {2, rules, {}},
                     {3, rules, {}},
                     {12, rules, {{1, 1}, {2, -1}}},
                     {23, rules, {{2, 1}, {3, -1}}}},
                    depth);
    const auto offer = [&](std::uint32_t id, Price p, Qty q) {
      OrderBook &b = e.book(id);
      b.rest(b.allocate_handle(), kBg, Side::Sell, p, q);
    };
    offer(1, 10'000, 9);
    offer(12, 150, 4);
    offer(2, 9'820, 6);
    offer(23, 110, 3);
    offer(3, 9'700, 9);
    const auto r = e.submit(1, buy(10'000, 5, Tif::Ioc));
    Price cash = 0;
    for (const auto &x : r.executions)
      cash += x.price * x.qty;
    assert(r.filled == 5 && cash == (depth == 0 ? 50'000 : depth == 1 ? 49'880 : 49'850));
    if (depth == 2)
      assert(r.executions.size() == 3 && r.executions[0].price == 9'960 &&
             r.executions[0].qty == 3 && r.executions[1].price == 9'970 &&
             r.executions[1].qty == 1);
    // A liquidity-only check of the deeper route: depth 1 cannot see it at all.
    SegmentEngine only({{1, rules, {}},
                        {2, rules, {}},
                        {3, rules, {}},
                        {12, rules, {{1, 1}, {2, -1}}},
                        {23, rules, {{2, 1}, {3, -1}}}},
                       depth);
    for (const auto &[id, p] : {std::pair{12u, 150}, {23u, 110}, {3u, 9'700}})
      only.book(id).rest(only.book(id).allocate_handle(), kBg, Side::Sell, p, 1);
    assert(only.submit(1, buy(10'000, 1, Tif::Ioc)).filled == (depth == 2 ? 1 : 0));
  }
}

void bundles_are_indivisible() {
  SegmentEngine e(reference_universe());
  e.submit(kA + 5, sell(102, 5)); // RATIO 2A - B
  e.submit(kA + 1, sell(98, 5));  // with B it offers two A at (102 + 98) / 2
  assert(e.best_executable(kA, Side::Buy) == 100 && !e.best_executable(kA, Side::Buy, 1));
  assert(e.submit(kA, buy(100, 1, Tif::Ioc)).filled == 0);
  const auto r = e.submit(kA, buy(100, 5, Tif::Ioc));
  assert(r.filled == 4 && r.cancelled == 1 && r.executions.size() == 1);
  assert(e.book(kA + 5).depth_at(Side::Sell, 102) == 3);
}

// LAB_REOPEN_V1: what moved while an instrument was halted trades when it reopens, at the implied
// price, for the resting order's benefit.
void reopening_trades_crossed_interest() {
  SegmentEngine e(reference_universe()); // A, B, C, SP = A - B, BF, RATIO, SA = average
  const auto bid = e.submit(kA, buy(100, 5)), weak = e.submit(kA, buy(97, 5));
  e.set_state(kA, TradingState::halted);
  e.submit(kA + 3, sell(1, 2)); // SP offered at 1 and B at 98: A is offered at 99
  e.submit(kA + 1, sell(98, 9));
  assert(e.book(kA).remaining(bid.handle) == 5); // nothing happens while halted
  for (const auto i : e.instruments())
    e.book(i).take_changes();
  e.set_state(kA, TradingState::open);
  assert(e.book(kA).remaining(bid.handle) == 3 && e.book(kA).remaining(weak.handle) == 5);
  const auto prints = e.book(kA).take_changes().trades;
  assert(prints.size() == 1 && prints[0].price == 99 && prints[0].qty == 2 &&
         prints[0].aggressor == Side::Buy);
  assert(e.book(kA + 3).depth_at(Side::Sell, 1) == 0 &&
         e.book(kA + 1).depth_at(Side::Sell, 98) == 7);
  e.set_state(kA, TradingState::open); // not a reopening
  assert(e.book(kA).remaining(bid.handle) == 3);

  // A strip implies no legs, so it is checked itself when one of its legs reopens.
  SegmentEngine f(reference_universe());
  f.submit(kA, sell(100, 1));
  f.set_state(kA, TradingState::halted);
  f.submit(kA + 1, sell(98, 1));
  f.submit(kA + 2, sell(97, 1));
  const auto strip = f.submit(kA + 6, buy(99, 1)); // the legs average 98.33
  assert(strip.rested == 1);
  f.set_state(kA, TradingState::open);
  assert(!f.book(kA + 6).remaining(strip.handle) && f.book(kA).resting_orders() == 0);

  // Random books: after a reopening no best-priced order can still trade against implied liquidity.
  Rng rng(17, 1);
  const Price center[] = {100, 98, 97, 2, 1, 102, 98};
  std::size_t traded = 0;
  for (int round = 0; round < 400; ++round) {
    SegmentEngine g(reference_universe());
    const auto fill = [&] {
      for (std::uint32_t k = 0; k < 7; ++k)
        for (const Side side : {Side::Buy, Side::Sell})
          if (rng.below(2))
            g.submit(kA + k, {kBg, side, center[k] + static_cast<Price>(rng.below(5)) - 2,
                              static_cast<Qty>(rng.below(5)) + 1, Tif::Day});
    };
    fill();
    const std::uint32_t halted = kA + static_cast<std::uint32_t>(rng.below(3));
    g.set_state(halted, TradingState::halted);
    fill();
    for (const auto i : g.instruments())
      g.book(i).take_changes();
    g.set_state(halted, TradingState::open);
    for (const auto i : g.instruments())
      traded += g.book(i).take_changes().trades.size();
    const auto &b = g.book(halted);
    const std::vector<std::pair<Side, std::optional<Price>>> tops{{Side::Buy, b.best_bid()},
                                                                  {Side::Sell, b.best_ask()}};
    for (const auto &[side, price] : tops)
      if (price)
        for (const auto &o : b.displayed_orders(side, *price)) {
          const auto other = g.best_executable(halted, side, o.qty);
          assert(!other || (side == Side::Buy ? *other > *price : *other < *price));
        }
  }
  assert(traded > 50);
}

void oversized_universe_is_refused() {
  std::vector<EngineInstrument> many;
  for (std::uint32_t k = 1; k <= 26; ++k)
    many.push_back({k, kClRules, {}});
  std::uint32_t id = 100;
  for (std::uint32_t a = 1; a <= 26; ++a)
    for (std::uint32_t b = a + 1; b <= 26; ++b)
      many.push_back({id++, kClRules, {{a, 1}, {b, -1}}});
  SegmentEngine fits(many, 1);
  bool threw = false;
  try {
    SegmentEngine e(many, 2);
  } catch (const EngineCapacityError &) {
    threw = true;
  }
  assert(threw);
}

// Randomized flow over the whole CL curve. After every order:
// - economic identity: the resting fills give the aggressor exactly filled x target exposure, and
//   its cash equals the sum of its executions;
// - executions never worsen and respect the limit; leftover quantity has no crossing route left;
// - no resting order is crossed by any direct or implied price on its own instrument.
void randomized_identities_and_no_cross() {
  const std::vector<std::uint32_t> ids{kCL, kCL2, kCL3, kCL12, kCL23};
  const std::map<std::uint32_t, Price> center{
      {kCL, 7'000}, {kCL2, 7'100}, {kCL3, 7'200}, {kCL12, -100}, {kCL23, -100}};
  std::size_t implied_execs = 0, direct_execs = 0;
  for (std::uint64_t seed = 1; seed <= 10; ++seed) {
    SegmentEngine e(catalog(kEnergySegment));
    Rng rng(seed, 0);
    std::vector<std::pair<std::uint32_t, OrderHandle>> live;
    for (int i = 0; i < 3'000; ++i) {
      if (!live.empty() && rng.below(10) < 2) {
        const std::size_t k = rng.below(live.size());
        e.cancel(live[k].second);
        live.erase(live.begin() + static_cast<std::ptrdiff_t>(k));
        continue;
      }
      const std::uint32_t id = ids[rng.below(ids.size())];
      const Side side = rng.below(2) ? Side::Sell : Side::Buy;
      const Price price = center.at(id) + static_cast<Price>(rng.below(11)) - 5;
      const OrderRequest req{kBg, side, price, static_cast<Qty>(rng.below(4)) + 1,
                             rng.below(3) ? Tif::Day : Tif::Ioc};
      const auto r = e.submit(id, req);
      assert(r.accepted());
      const int d = side == Side::Buy ? 1 : -1;

      // A resting sell gives the aggressor +exposure and costs it +price; a resting buy the
      // opposite.
      std::vector<std::int64_t> got(3, 0);
      Price resting_cash = 0;
      for (const auto &[inst, rs, f] : r.resting_fills) {
        const int sign = rs == Side::Sell ? 1 : -1;
        for (std::size_t x = 0; x < 3; ++x)
          got[x] += sign * e.exposure(inst)[x] * f.qty;
        resting_cash += sign * f.price * f.qty;
      }
      std::vector<std::int64_t> want(3, 0);
      for (std::size_t x = 0; x < 3; ++x)
        want[x] = d * e.exposure(id)[x] * r.filled;
      assert(got == want);

      Qty exec_qty = 0;
      Price exec_cash = 0; // aggressor cash paid
      Price last = 0;
      for (std::size_t k = 0; k < r.executions.size(); ++k) {
        const auto &x = r.executions[k];
        assert(side == Side::Buy ? x.price <= req.price : x.price >= req.price);
        if (k)
          assert(side == Side::Buy ? x.price >= last : x.price <= last);
        last = x.price;
        exec_qty += x.qty;
        exec_cash += d * x.price * x.qty;
        (x.implied ? implied_execs : direct_execs) += 1;
      }
      assert(exec_qty == r.filled && r.filled + r.rested + r.cancelled == req.qty);
      assert(exec_cash == resting_cash);

      if (r.rested || r.cancelled) {
        const auto best = e.best_executable(id, side);
        assert(!best || (side == Side::Buy ? *best > req.price : *best < req.price));
      }
      if (r.rested)
        live.emplace_back(id, r.handle);
      for (const auto inst : ids) {
        const auto &b = e.book(inst);
        const auto ask_any = e.best_executable(inst, Side::Buy),
                   bid_any = e.best_executable(inst, Side::Sell);
        if (b.best_bid() && ask_any)
          assert(*b.best_bid() < *ask_any);
        if (b.best_ask() && bid_any)
          assert(*b.best_ask() > *bid_any);
      }
    }
  }
  assert(implied_execs > 100 && direct_execs > 100);
}

// Background market over the whole curve: spread factors follow their legs, passive additions stay
// passive against implied prices too, marketable flow trades through implied routes, and no
// resting order is ever crossed by a direct or implied price.
void generator_on_curve() {
  auto seg = make_lab_segment(kEnergySegment);
  SegmentEngine *e = &seg->engine;
  std::vector<GeneratorAction> actions;
  BackgroundGenerator gen({},
                          {{kCL, 2, 7'000, 1, e},
                           {kCL2, 2, 7'100, 1, e},
                           {kCL3, 2, 7'200, 1, e},
                           {kCL12, 2, 0, 1, e, {{kCL, 1}, {kCL2, -1}}},
                           {kCL23, 2, 0, 1, e, {{kCL2, 1}, {kCL3, -1}}}},
                          [&](const GeneratorAction &a) { actions.push_back(a); });
  assert(gen.factor(kCL12) == -100 && gen.factor(kCL23) == -100);
  gen.initialize(0);
  Qty spread_trades = 0;
  for (int i = 1; i <= 20'000; ++i) {
    gen.step(i * 1'000'000);
    assert(gen.factor(kCL12) == gen.factor(kCL) - gen.factor(kCL2));
    for (const auto inst : e->instruments()) {
      const auto &b = e->book(inst);
      const auto ask_any = e->best_executable(inst, Side::Buy),
                 bid_any = e->best_executable(inst, Side::Sell);
      if (b.best_bid() && ask_any)
        assert(*b.best_bid() < *ask_any);
      if (b.best_ask() && bid_any)
        assert(*b.best_ask() > *bid_any);
    }
    for (const auto &t : e->book(kCL12).take_changes().trades)
      spread_trades += t.qty;
    for (const auto inst : e->instruments())
      e->book(inst).take_changes();
  }
  std::size_t marketable = 0;
  for (const auto &a : actions) {
    if (a.kind == GeneratorAction::Kind::Add)
      assert(a.filled == 0);
    marketable += a.kind == GeneratorAction::Kind::Marketable && a.filled > 0;
  }
  assert(marketable > 500 && spread_trades > 0);
}

// Options (spec §9.4): tick bands, RFQ-gated implication and the cabinet price.
void option_activation_ticks_and_cabinet() {
  // Prices in 0.01: ticks of 1 below 10 and of 5 from 10 up.
  const InstrumentRules banded{1, 1, 1'000, 0, 10'000, {{0, 10, 1}, {10, 10'001, 5}}};
  const InstrumentRules plain{1, 1, 1'000, 0, 10'000};
  const InstrumentRules spread{1, 1, 1'000, -10'000, 10'000};
  EngineInstrument straddle{3, banded, {{1, 1}, {2, 1}}}; // call + put
  straddle.gated = true;
  EngineInstrument vertical{4, spread, {{1, 1}, {2, -1}}};
  vertical.gated = true;
  EngineInstrument put{2, plain, {}};
  put.cabinet = 1;
  SegmentEngine e({{1, banded, {}}, put, straddle, vertical});

  // The grid changes at the band boundary, which both grids hold.
  assert(e.submit(1, buy(9, 1)).accepted() && e.submit(1, buy(10, 1)).accepted());
  assert(e.submit(1, buy(12, 1)).reject == RejectReason::InvalidPrice);
  assert(e.submit(1, buy(15, 1)).accepted());
  for (const OrderHandle h : {1ULL, 2ULL, 3ULL})
    e.cancel((1ULL << 48) | h);

  e.submit(1, sell(8, 2));
  e.submit(2, sell(3, 2));
  // Inactive: the legs imply nothing, and an RFQ on one strategy activates only that one.
  assert(!e.active(3) && e.best_executable(3, Side::Buy) == std::nullopt);
  e.set_active(4, true);
  assert(e.best_executable(3, Side::Buy) == std::nullopt);
  e.set_active(3, true);
  assert(e.best_executable(3, Side::Buy) == 15); // 8 + 3 = 11, outward on the 5 grid
  const auto r = e.submit(3, buy(15, 1, Tif::Ioc));
  assert(r.filled == 1 && r.executions[0].implied &&
         r.executions[0].exact == atlas::Rational::make(11).value());
  e.set_active(3, false);
  assert(e.best_executable(3, Side::Buy) == std::nullopt);

  // A put resting at the cabinet price is no source; the level behind it is.
  e.set_active(3, true);
  e.submit(2, sell(1, 5));
  assert(e.best_executable(3, Side::Buy) == 15); // still 8 + 3
  assert(e.best_executable(2, Side::Buy) == 1);  // but it trades directly
  e.submit(3, buy(15, 1, Tif::Ioc));
  assert(e.best_executable(3, Side::Buy) == std::nullopt);

  // Activation trades what the implied market crossed meanwhile, at the implied price.
  e.set_active(3, false);
  e.submit(1, sell(8, 1));
  e.submit(2, sell(3, 1));
  const auto resting = e.submit(3, buy(20, 1));
  assert(resting.rested == 1);
  e.set_active(3, true);
  assert(e.book(3).remaining(resting.handle) == std::nullopt && !e.book(1).best_ask());

  // Quote protection: a maker's second implied execution removes its quotes on protected books.
  {
    EngineInstrument call{1, plain, {}}, quoted{2, plain, {}}, pair{3, spread, {{1, 1}, {2, 1}}};
    call.protection_executions = quoted.protection_executions = 2;
    call.protection_position = quoted.protection_position = 100;
    SegmentEngine p({call, quoted, pair});
    const auto quote = [&](std::uint32_t id, Price price, Qty qty, unsigned maker) {
      OrderRequest r = sell(price, qty);
      r.maker = maker;
      return p.submit(id, r).handle;
    };
    quote(1, 10, 5, 1);
    const auto other = quote(2, 20, 5, 0); // nobody's protected quote
    const auto far = quote(2, 90, 5, 1);   // the same maker, away from the market
    p.submit(1, sell(10, 5));              // not a maker quote
    assert(p.submit(3, buy(30, 1, Tif::Ioc)).protected_makers.empty());
    assert(p.submit(1, buy(10, 1, Tif::Ioc)).filled == 1); // a direct trade does not count
    const auto hit = p.submit(3, buy(30, 1, Tif::Ioc));
    assert(hit.filled == 1 && hit.protected_makers == std::vector<unsigned>{1});
    assert(p.book(1).depth_at(Side::Sell, 10) == 5 && !p.book(2).remaining(far));
    assert(p.book(2).remaining(other) == 3);
  }

  // A gated route never feeds a depth-2 route.
  EngineInstrument s{3, plain, {{1, 1}, {2, 1}}};
  s.gated = true;
  EngineInstrument sp{4, spread, {{1, 1}, {2, -1}}};
  SegmentEngine deep({{1, plain, {}}, {2, plain, {}}, s, sp}, 2);
  for (const auto id : deep.instruments())
    for (const Recipe &recipe : deep.recipes(id))
      assert(recipe.depth == 1 || std::none_of(recipe.sources.begin(), recipe.sources.end(),
                                               [](const auto &x) { return x.slot == 2; }));
}

} // namespace

int main() {
  recipe_universe();
  implied_in_spread_from_legs();
  direct_first_at_equal_price_then_implied_out();
  better_implied_beats_worse_direct_and_limit_holds();
  handles_unique_across_books();
  matches_the_python_reference();
  shared_capacity_example();
  bundles_are_indivisible();
  reopening_trades_crossed_interest();
  oversized_universe_is_refused();
  randomized_identities_and_no_cross();
  generator_on_curve();
  option_activation_ticks_and_cabinet();
  std::puts("segment_engine_test: all passed");
  return 0;
}
