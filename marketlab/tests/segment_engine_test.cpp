// Assert-based self-checks for the segment engine's implied matching. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/md_publisher.hpp"
#include "marketlab/rng.hpp"

#include <cassert>
#include <cstdio>
#include <map>

using namespace marketlab;
using namespace marketlab::lab;

namespace {

constexpr std::uint32_t kBg = 9;  // background owner

OrderRequest buy(Price p, Qty q, Tif t = Tif::Day) { return {kBg, Side::Buy, p, q, t}; }
OrderRequest sell(Price p, Qty q, Tif t = Tif::Day) { return {kBg, Side::Sell, p, q, t}; }

void recipe_universe() {
    SegmentEngine e(catalog(kEnergySegment));
    // CL1 = CL1-2 + CL2; CL2 = CL1 - CL1-2 or CL2-3 + CL3; CL3 = CL2 - CL2-3; spreads from their legs.
    assert(e.recipes(kCL).size() == 1 && e.recipes(kCL2).size() == 2 && e.recipes(kCL3).size() == 1);
    assert(e.recipes(kCL12).size() == 1 && e.recipes(kCL23).size() == 1);
    assert((e.exposure(kCL12) == std::vector<std::int64_t>{1, -1, 0}));
    assert((e.exposure(kCL3) == std::vector<std::int64_t>{0, 0, 1}));

    bool threw = false;
    try { SegmentEngine bad({{1, kClRules, {}}, {2, kClSpreadRules, {{1, 2}}}}); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);  // ratio 2 is outside this LAB recipe universe
    threw = false;
    try { SegmentEngine bad({{1, kClRules, {}}, {2, kClSpreadRules, {{99, 1}}}}); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);  // leg not on segment
}

void implied_in_spread_from_legs() {
    SegmentEngine e(catalog(kEnergySegment));
    MarketDataPublisher md(2, kEnergySegment, {{kCL, {}, &e.book(kCL)}, {kCL2, {}, &e.book(kCL2)},
                                               {kCL12, {}, &e.book(kCL12)}});
    const auto a = e.submit(kCL, sell(7'001, 3));
    const auto b = e.submit(kCL2, buy(7'099, 2));
    md.publish(0);
    assert(e.best_executable(kCL12, Side::Buy) == -98);  // CL1 ask - CL2 bid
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
    std::map<std::uint32_t, md::Trade> trades;
    for (const auto& bytes : md.publish(1))
        for (const auto& m : md::decode(bytes).packet.messages)
            if (const auto* t = std::get_if<md::Trade>(&m)) trades[t->instrument] = *t;
    assert(trades.size() == 3);
    assert(trades[kCL12].price == -98 && trades[kCL12].qty == 2 && trades[kCL12].aggressor == Side::Buy);
    assert(trades[kCL].price == 7'001 && trades[kCL].aggressor == Side::Buy);
    assert(trades[kCL2].price == 7'099 && trades[kCL2].aggressor == Side::Sell);
}

void direct_first_at_equal_price_then_implied_out() {
    SegmentEngine e(catalog(kEnergySegment));
    const auto direct = e.submit(kCL, sell(7'001, 1));
    e.submit(kCL12, sell(-100, 4));  // spread offer
    e.submit(kCL2, sell(7'101, 4));  // implied CL1 offer = -100 + 7101 = 7001
    assert(e.best_executable(kCL, Side::Buy) == 7'001);
    const auto r = e.submit(kCL, buy(7'001, 3));
    assert(r.filled == 3 && r.executions.size() == 2);
    assert(!r.executions[0].implied && r.resting_fills[0].fill.resting == direct.handle);
    assert(r.executions[1].implied && r.executions[1].qty == 2 && r.executions[1].price == 7'001);
    assert(e.book(kCL12).depth_at(Side::Sell, -100) == 2 && e.book(kCL2).depth_at(Side::Sell, 7'101) == 2);
}

void better_implied_beats_worse_direct_and_limit_holds() {
    SegmentEngine e(catalog(kEnergySegment));
    e.submit(kCL, sell(7'003, 5));
    e.submit(kCL12, sell(-100, 1));
    e.submit(kCL2, sell(7'101, 1));  // implied 7001, one lot
    const auto r = e.submit(kCL, buy(7'003, 3));
    assert(r.executions.size() == 2 && r.executions[0].implied && r.executions[0].price == 7'001);
    assert(r.executions[1].price == 7'003 && r.executions[1].qty == 2);

    SegmentEngine f(catalog(kEnergySegment));
    f.submit(kCL12, sell(-100, 1));
    f.submit(kCL2, sell(7'101, 1));
    const auto miss = f.submit(kCL, buy(7'000, 1));  // implied 7001 does not cross 7000
    assert(miss.filled == 0 && miss.rested == 1 && f.book(kCL).best_bid() == 7'000);
    assert(f.cancel(miss.handle) == 1 && !f.cancel(miss.handle));
}

void handles_unique_across_books() {
    SegmentEngine e(catalog(kEnergySegment));
    const auto a = e.submit(kCL, buy(7'000, 1)), b = e.submit(kCL2, buy(7'000, 1));
    assert(a.handle != b.handle);
    assert(e.cancel(b.handle) == 1 && e.book(kCL).best_bid() == 7'000);  // cancel hits the right book
}

// Randomized flow over the whole CL curve. After every order:
// - economic identity: the resting fills give the aggressor exactly filled x target exposure, and
//   its cash equals the sum of its executions;
// - executions never worsen and respect the limit; leftover quantity has no crossing route left;
// - no resting order is crossed by any direct or implied price on its own instrument.
void randomized_identities_and_no_cross() {
    const std::vector<std::uint32_t> ids{kCL, kCL2, kCL3, kCL12, kCL23};
    const std::map<std::uint32_t, Price> center{{kCL, 7'000}, {kCL2, 7'100}, {kCL3, 7'200}, {kCL12, -100}, {kCL23, -100}};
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

            // A resting sell gives the aggressor +exposure and costs it +price; a resting buy the opposite.
            std::vector<std::int64_t> got(3, 0);
            Price resting_cash = 0;
            for (const auto& [inst, rs, f] : r.resting_fills) {
                const int sign = rs == Side::Sell ? 1 : -1;
                for (std::size_t x = 0; x < 3; ++x) got[x] += sign * e.exposure(inst)[x] * f.qty;
                resting_cash += sign * f.price * f.qty;
            }
            std::vector<std::int64_t> want(3, 0);
            for (std::size_t x = 0; x < 3; ++x) want[x] = d * e.exposure(id)[x] * r.filled;
            assert(got == want);

            Qty exec_qty = 0;
            Price exec_cash = 0;  // aggressor cash paid
            Price last = 0;
            for (std::size_t k = 0; k < r.executions.size(); ++k) {
                const auto& x = r.executions[k];
                assert(side == Side::Buy ? x.price <= req.price : x.price >= req.price);
                if (k) assert(side == Side::Buy ? x.price >= last : x.price <= last);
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
            if (r.rested) live.emplace_back(id, r.handle);
            for (const auto inst : ids) {
                const auto& b = e.book(inst);
                const auto ask_any = e.best_executable(inst, Side::Buy), bid_any = e.best_executable(inst, Side::Sell);
                if (b.best_bid() && ask_any) assert(*b.best_bid() < *ask_any);
                if (b.best_ask() && bid_any) assert(*b.best_ask() > *bid_any);
            }
        }
    }
    assert(implied_execs > 100 && direct_execs > 100);
}

// A client's resting CL1 bid is filled when a background seller of CL2 routes through it:
// implied CL2 bid = CL1 bid - CL1-2 offer.
void client_order_filled_through_implied_route() {
    auto seg = make_lab_segment(kEnergySegment, kDefaultRunId);
    std::uint64_t seq = 1;
    auto frame = [&](wire::Body b, bool sequenced) {
        return wire::encode({wire::Header{kDefaultRunId, 1, sequenced ? seq++ : 0, kEnergySegment}, std::move(b)});
    };
    seg->gateway.on_frame(frame(wire::Connect{kClientAccount}, false), 0);
    wire::Id128 id{};
    id[0] = 1;
    seg->gateway.on_frame(frame(wire::NewOrder{id, kCL, Side::Buy, Tif::Day, 7'000, 2}, true), 0);
    seg->engine.submit(kCL12, sell(-100, 5));
    assert(seg->engine.best_executable(kCL2, Side::Sell) == 7'100);

    const auto bg = seg->gateway.submit_background(kCL2, sell(7'100, 3, Tif::Ioc), 0);
    assert(bg.result.filled == 2 && bg.result.executions[0].implied);
    assert(bg.reports.size() == 1);
    const auto t = std::get<wire::ExecutionReport>(wire::decode(bg.reports[0]).message.body);
    assert(t.client_order_id == id && t.instrument == kCL && t.last_price == 7'000 && t.state == wire::OrderState::Filled);
}

// Background market over the whole curve: spread factors follow their legs, passive additions stay
// passive against implied prices too, marketable flow trades through implied routes, and no
// resting order is ever crossed by a direct or implied price.
void generator_on_curve() {
    auto seg = make_lab_segment(kEnergySegment, kDefaultRunId);
    SegmentGateway* g = &seg->gateway;
    SegmentEngine* e = &seg->engine;
    std::vector<GeneratorAction> actions;
    BackgroundGenerator gen({}, {{kCL, 2, 7'000, 1, g, e, {}}, {kCL2, 2, 7'100, 1, g, e, {}},
                                 {kCL3, 2, 7'200, 1, g, e, {}},
                                 {kCL12, 2, 0, 1, g, e, {}, {{kCL, 1}, {kCL2, -1}}},
                                 {kCL23, 2, 0, 1, g, e, {}, {{kCL2, 1}, {kCL3, -1}}}},
                           [&](const GeneratorAction& a) { actions.push_back(a); });
    assert(gen.factor(kCL12) == -100 && gen.factor(kCL23) == -100);
    gen.initialize(0);
    Qty spread_trades = 0;
    for (int i = 1; i <= 20'000; ++i) {
        gen.step(i * 1'000'000);
        assert(gen.factor(kCL12) == gen.factor(kCL) - gen.factor(kCL2));
        for (const auto inst : e->instruments()) {
            const auto& b = e->book(inst);
            const auto ask_any = e->best_executable(inst, Side::Buy), bid_any = e->best_executable(inst, Side::Sell);
            if (b.best_bid() && ask_any) assert(*b.best_bid() < *ask_any);
            if (b.best_ask() && bid_any) assert(*b.best_ask() > *bid_any);
        }
        for (const auto& t : e->book(kCL12).take_changes().trades) spread_trades += t.qty;
        for (const auto inst : e->instruments()) e->book(inst).take_changes();
    }
    std::size_t marketable = 0;
    for (const auto& a : actions) {
        if (a.kind == GeneratorAction::Kind::Add) assert(a.filled == 0);
        marketable += a.kind == GeneratorAction::Kind::Marketable && a.filled > 0;
    }
    assert(marketable > 500 && spread_trades > 0);
}

}  // namespace

int main() {
    recipe_universe();
    implied_in_spread_from_legs();
    direct_first_at_equal_price_then_implied_out();
    better_implied_beats_worse_direct_and_limit_holds();
    handles_unique_across_books();
    randomized_identities_and_no_cross();
    client_order_filled_through_implied_route();
    generator_on_curve();
    std::puts("segment_engine_test: all passed");
    return 0;
}
