// Assert-based self-checks for the FIFO direct matcher. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/event_kernel.hpp"
#include "marketlab/order_book.hpp"
#include "marketlab/rng.hpp"

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace marketlab;

namespace {

// ES-like LAB rules: price in quarter points scaled by 100 (tick 25), lots of 1.
const InstrumentRules kRules{25, 1, 1000, -100'000, 1'000'000};

OrderRequest buy(Price p, Qty q, Tif t = Tif::Day, std::uint32_t owner = 1) {
    return {owner, Side::Buy, p, q, t};
}
OrderRequest sell(Price p, Qty q, Tif t = Tif::Day, std::uint32_t owner = 2) {
    return {owner, Side::Sell, p, q, t};
}

void rejects() {
    OrderBook b(kRules);
    assert(b.submit(buy(100, 0)).reject == RejectReason::InvalidQuantity);
    assert(b.submit(buy(100, -1)).reject == RejectReason::InvalidQuantity);
    assert(b.submit(buy(100, 1001)).reject == RejectReason::QuantityAboveMax);
    assert(b.submit(buy(110, 1)).reject == RejectReason::InvalidPrice);
    assert(b.submit(buy(-110, 1)).reject == RejectReason::InvalidPrice);
    assert(b.submit(buy(1'000'025, 1)).reject == RejectReason::PriceOutsideBand);
    assert(b.submit(buy(-100'025, 1)).reject == RejectReason::PriceOutsideBand);
    assert(b.resting_orders() == 0);

    OrderBook lots({25, 5, 100, 0, 1000});
    assert(lots.submit(buy(100, 7)).reject == RejectReason::InvalidQuantity);
    assert(lots.submit(buy(100, 10)).accepted());

    bool threw = false;
    try { OrderBook bad({0, 1, 1, 0, 1}); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);
}

void rests_without_cross() {
    OrderBook b(kRules);
    const auto r1 = b.submit(buy(100, 3));
    const auto r2 = b.submit(sell(125, 4));
    assert(r1.accepted() && r1.rested == 3 && r1.fills.empty());
    assert(r2.accepted() && r2.rested == 4 && r1.handle != r2.handle);
    assert(b.best_bid() == 100 && b.best_ask() == 125);
    assert(b.depth_at(Side::Buy, 100) == 3 && b.depth_at(Side::Sell, 125) == 4);
}

void price_then_time_priority_across_levels() {
    OrderBook b(kRules);
    const auto a1 = b.submit(sell(125, 2));
    const auto a2 = b.submit(sell(100, 1));
    const auto a3 = b.submit(sell(125, 3));  // same price as a1, later entry
    const auto r = b.submit(buy(125, 4));
    assert(r.filled == 4 && r.rested == 0 && r.fills.size() == 3);
    assert(r.fills[0].resting == a2.handle && r.fills[0].price == 100 && r.fills[0].qty == 1);
    assert(r.fills[1].resting == a1.handle && r.fills[1].price == 125 && r.fills[1].qty == 2);
    assert(r.fills[2].resting == a3.handle && r.fills[2].qty == 1 && r.fills[2].resting_left == 2);
    assert(b.depth_at(Side::Sell, 125) == 2 && b.best_ask() == 125);
}

void aggressor_remainder_day_rests_ioc_cancels() {
    OrderBook b(kRules);
    b.submit(sell(100, 2));
    const auto day = b.submit(buy(125, 5));
    assert(day.filled == 2 && day.rested == 3 && day.cancelled == 0);
    assert(b.best_bid() == 125 && !b.best_ask());

    b.submit(sell(150, 1));
    const auto ioc = b.submit(sell(125, 10, Tif::Ioc));
    assert(ioc.filled == 3 && ioc.cancelled == 7 && ioc.rested == 0);
    assert(!b.best_bid() && b.best_ask() == 150 && b.resting_orders() == 1);

    const auto miss = b.submit(buy(125, 1, Tif::Ioc));  // does not cross
    assert(miss.accepted() && miss.filled == 0 && miss.cancelled == 1);
    assert(!b.cancel(miss.handle));  // IOC never rests
}

void sell_sweeps_bids_best_first() {
    OrderBook b(kRules);
    b.submit(buy(100, 1));
    const auto hi = b.submit(buy(150, 1));
    const auto r = b.submit(sell(100, 2));
    assert(r.fills.size() == 2 && r.fills[0].resting == hi.handle && r.fills[0].price == 150);
    assert(r.fills[1].price == 100);
}

void negative_prices_match() {
    OrderBook b(kRules);
    b.submit(sell(-3'750, 2));  // e.g. -37.50
    const auto r = b.submit(buy(-3'700, 1));
    assert(r.filled == 1 && r.fills[0].price == -3'750);
}

void cancel_behaviour() {
    OrderBook b(kRules);
    const auto a = b.submit(sell(125, 2));
    const auto c = b.submit(sell(125, 3));
    assert(b.cancel(a.handle) == 2);
    assert(!b.cancel(a.handle));
    assert(!b.cancel(999));
    const auto r = b.submit(buy(125, 1));
    assert(r.fills.size() == 1 && r.fills[0].resting == c.handle);  // c inherits nothing, just next in line
    assert(b.cancel(c.handle) == 2 && !b.best_ask());
    const auto filled = b.submit(sell(125, 1));
    b.submit(buy(125, 1));
    assert(!b.cancel(filled.handle));  // fully filled orders are gone
}

// Cancel-vs-fill race at the same timestamp: the kernel's insertion ordinal decides (spec §9.2).
void kernel_orders_cancel_fill_tie() {
    for (bool cancel_first : {true, false}) {
        EventKernel k(RunId{2});
        OrderBook b(kRules);
        const OrderHandle resting = b.submit(sell(100, 5)).handle;
        enum : std::uint16_t { kCancel, kAggress };
        if (cancel_first) { k.schedule(10, kCancel, 0); k.schedule(10, kAggress, 0); }
        else { k.schedule(10, kAggress, 0); k.schedule(10, kCancel, 0); }
        Qty filled = 0;
        std::optional<Qty> cancelled;
        k.run([&](const Event& e, EventKernel&) {
            if (e.type == kCancel) cancelled = b.cancel(resting);
            else filled = b.submit(buy(100, 5, Tif::Ioc)).filled;
        });
        if (cancel_first) assert(cancelled == 5 && filled == 0);
        else assert(!cancelled && filled == 5);
    }
}

// Independent brute-force reference: flat vector, best price then earliest entry each step.
struct Ref {
    struct O { OrderHandle h; Side s; Price p; Qty q; std::uint64_t e; };
    std::vector<O> book;
    std::uint64_t entry = 0;

    std::vector<std::pair<OrderHandle, Qty>> submit(OrderHandle h, const OrderRequest& r) {
        std::vector<std::pair<OrderHandle, Qty>> fills;
        Qty left = r.qty;
        for (;;) {
            O* bestp = nullptr;
            for (auto& o : book) {
                if (o.s == r.side) continue;
                const bool crosses = r.side == Side::Buy ? o.p <= r.price : o.p >= r.price;
                if (!crosses) continue;
                const bool better = !bestp ||
                    (r.side == Side::Buy ? o.p < bestp->p : o.p > bestp->p) ||
                    (o.p == bestp->p && o.e < bestp->e);
                if (better) bestp = &o;
            }
            if (!bestp || left == 0) break;
            const Qty q = std::min(left, bestp->q);
            bestp->q -= q;
            left -= q;
            fills.emplace_back(bestp->h, q);
            std::erase_if(book, [](const O& o) { return o.q == 0; });
        }
        if (left > 0 && r.tif == Tif::Day) book.push_back({h, r.side, r.price, left, entry++});
        return fills;
    }
};

// Random flow vs the reference, plus conservation and no-crossed-book invariants.
void randomized_against_reference() {
    for (std::uint64_t seed = 1; seed <= 20; ++seed) {
        OrderBook b(kRules);
        Ref ref;
        Rng rng(seed, 0);
        std::vector<OrderHandle> live;
        Qty submitted = 0, traded = 0, ioc_cancelled = 0, user_cancelled = 0;
        for (int i = 0; i < 2000; ++i) {
            if (!live.empty() && rng.below(10) < 3) {
                const std::size_t idx = rng.below(live.size());
                const OrderHandle h = live[idx];
                live.erase(live.begin() + static_cast<std::ptrdiff_t>(idx));
                const auto got = b.cancel(h);
                const auto it = std::find_if(ref.book.begin(), ref.book.end(),
                                             [h](const Ref::O& o) { return o.h == h; });
                assert(got.has_value() == (it != ref.book.end()));
                if (got) { assert(*got == it->q); user_cancelled += *got; ref.book.erase(it); }
                continue;
            }
            const OrderRequest r{static_cast<std::uint32_t>(rng.below(4)),
                                 rng.below(2) ? Side::Buy : Side::Sell,
                                 static_cast<Price>(rng.below(21)) * 25 - 250,
                                 static_cast<Qty>(rng.below(5)) + 1,
                                 rng.below(4) ? Tif::Day : Tif::Ioc};
            const auto res = b.submit(r);
            assert(res.accepted());
            const auto want = ref.submit(res.handle, r);
            assert(res.fills.size() == want.size());
            for (std::size_t j = 0; j < want.size(); ++j)
                assert(res.fills[j].resting == want[j].first && res.fills[j].qty == want[j].second);
            assert(res.filled + res.rested + res.cancelled == r.qty);
            submitted += r.qty;
            traded += res.filled;
            ioc_cancelled += res.cancelled;
            if (res.rested) live.push_back(res.handle);

            const auto bb = b.best_bid(), ba = b.best_ask();
            assert(!bb || !ba || *bb < *ba);
        }
        Qty resting = 0;
        for (const auto& o : ref.book) resting += o.q;
        Qty book_resting = 0;
        for (Price p = -250; p <= 250; p += 25)
            book_resting += b.depth_at(Side::Buy, p) + b.depth_at(Side::Sell, p);
        assert(book_resting == resting && b.resting_orders() == ref.book.size());
        assert(submitted == 2 * traded + resting + ioc_cancelled + user_cancelled);
    }
}

}  // namespace

int main() {
    rejects();
    rests_without_cross();
    price_then_time_priority_across_levels();
    aggressor_remainder_day_rests_ioc_cancels();
    sell_sweeps_bids_best_first();
    negative_prices_match();
    cancel_behaviour();
    kernel_orders_cancel_fill_tie();
    randomized_against_reference();
    std::puts("order_book_test: all passed");
    return 0;
}
