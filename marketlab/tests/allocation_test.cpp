// Assert-based self-checks for allocation stages, TOP tracking and profile use in books/engine.
// Exit 0 = pass.
#undef NDEBUG
#include "marketlab/allocation.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/rng.hpp"

#include <cassert>
#include <cstdio>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

using namespace marketlab;

namespace {

AllocationProfile profile_named(const std::string& name) {
    if (name == "F") return AllocationProfile::F();
    if (name == "C") return AllocationProfile::C();
    if (name == "A") return AllocationProfile::A();
    if (name == "O5") return AllocationProfile::O(5);
    if (name == "K") return AllocationProfile::K();
    throw std::invalid_argument("unknown profile " + name);
}

std::vector<AllocQty> totals(const std::vector<AllocOrder>& orders, const std::vector<Allocation>& allocs) {
    std::vector<AllocQty> out(orders.size(), 0);
    for (const auto& a : allocs) out[a.handle - 1] += a.qty;  // handles are index + 1
    return out;
}

// Golden cases from the independent Python reference (tests/reference/allocation.py).
void matches_python_oracle() {
    std::ifstream in(ATLAS_SOURCE_DIR "/tests/reference/allocation_cases.txt");
    assert(in);
    std::string line;
    int cases = 0;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string name, arrow;
        AllocQty lot, q;
        std::size_t n;
        ss >> name >> lot >> q >> n;
        std::vector<AllocOrder> orders(n);
        for (std::size_t i = 0; i < n; ++i) orders[i] = {i + 1, 0, false, 0};
        for (auto& o : orders) ss >> o.qty;
        long long top;
        ss >> top;
        for (auto& o : orders) ss >> o.top_used;
        if (top >= 0) orders[static_cast<std::size_t>(top)].top = true;
        ss >> arrow;
        assert(arrow == "->");
        std::vector<AllocQty> want(n);
        for (auto& w : want) ss >> w;
        const auto got = totals(orders, allocate(orders, q, profile_named(name), lot));
        if (got != want) {
            std::fprintf(stderr, "mismatch: %s\n", line.c_str());
            assert(false);
        }
        ++cases;
    }
    assert(cases >= 400);
}

void stage_breakdown() {
    const std::vector<AllocOrder> level{{1, 10, false}, {2, 20, false}, {3, 30, false}, {4, 40, false}};
    const auto a = allocate(level, 25, AllocationProfile::C(), 1);
    assert(a.size() == 5);
    for (int i = 0; i < 4; ++i) assert(a[static_cast<std::size_t>(i)].stage == AllocStage::ProRata);
    assert(a[4].handle == 1 && a[4].qty == 1 && a[4].stage == AllocStage::Fifo);

    const auto k = allocate(std::vector<AllocOrder>{{1, 10, false}, {2, 1, false}, {3, 1, false}, {4, 50, false}},
                            10, AllocationProfile::K(), 1);
    assert(k[0].stage == AllocStage::FifoShare && k[0].handle == 1 && k[0].qty == 4);
    assert(k.back().stage == AllocStage::Leveling && k.back().handle == 1);  // larger zero-allocation order first

    bool threw = false;
    try { allocate(level, 5, AllocationProfile::C(), 0); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);
    threw = false;
    try { allocate(std::vector<AllocOrder>{{1, 3, false}}, 5, AllocationProfile::C(), 2); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);  // order not a whole number of lots
}

void randomized_properties() {
    Rng rng(7, 0);
    const AllocationProfile profiles[] = {AllocationProfile::F(), AllocationProfile::C(), AllocationProfile::A(),
                                          AllocationProfile::O(4), AllocationProfile::K()};
    for (int c = 0; c < 20'000; ++c) {
        const AllocQty lot = static_cast<AllocQty>(1 + rng.below(3));
        std::vector<AllocOrder> orders(1 + rng.below(12));
        AllocQty total = 0;
        for (std::size_t i = 0; i < orders.size(); ++i) {
            orders[i] = {i + 1, lot * static_cast<AllocQty>(rng.below(80)), false, 0};
            total += orders[i].qty;
        }
        if (rng.below(2)) {
            auto& t = orders[rng.below(orders.size())];
            t.top = true;
            t.top_used = lot * static_cast<AllocQty>(rng.below(50));
        }
        const AllocQty q = static_cast<AllocQty>(rng.below(static_cast<std::uint64_t>(total) + 30));
        const auto& p = profiles[rng.below(5)];
        const auto allocs = allocate(orders, q, p, lot);
        const auto got = totals(orders, allocs);
        AllocQty sum = 0;
        for (std::size_t i = 0; i < orders.size(); ++i) {
            assert(got[i] >= 0 && got[i] <= orders[i].qty && got[i] % lot == 0);
            sum += got[i];
        }
        assert(sum == std::min(q / lot * lot, total));
        for (const auto& a : allocs) assert(a.qty > 0);
        AllocQty top_stage = 0;
        for (const auto& a : allocs) if (a.stage == AllocStage::Top) top_stage += a.qty;
        for (const auto& o : orders) if (o.top) assert(top_stage + o.top_used <= std::max<AllocQty>(o.top_used, 40 * lot));
    }
}

const InstrumentRules kRules{25, 1, 1'000, -100'000, 1'000'000};
OrderRequest buy(Price p, Qty q) { return {1, Side::Buy, p, q, Tif::Day}; }
OrderRequest sell(Price p, Qty q, Tif t = Tif::Ioc) { return {2, Side::Sell, p, q, t}; }

void top_tracking() {
    OrderBook b(kRules, 0, AllocationProfile::A());
    const auto first = b.submit(buy(100, 5));
    assert(b.top_order(Side::Buy) == first.handle);  // opened the side
    b.submit(buy(100, 5));
    assert(b.top_order(Side::Buy) == first.handle);  // joining does not better the market
    b.submit(buy(75, 5));
    assert(b.top_order(Side::Buy) == first.handle);  // worse price
    const auto better = b.submit(buy(125, 5));
    assert(b.top_order(Side::Buy) == better.handle);
    b.cancel(better.handle);
    assert(!b.top_order(Side::Buy));  // TOP is not handed back
    const auto ask = b.submit(sell(200, 1, Tif::Day));
    assert(b.top_order(Side::Sell) == ask.handle && b.top_order(Side::Buy) == std::nullopt);
    b.submit(buy(200, 1));  // fills the TOP ask
    assert(!b.top_order(Side::Sell));
}

void top_cumulative_cap_in_book() {
    OrderBook b(kRules, 0, AllocationProfile::A());
    const auto top = b.submit(buy(100, 50));
    const auto other = b.submit(buy(100, 50));
    auto r = b.submit(sell(100, 30));
    assert(r.fills.size() == 1 && r.fills[0].resting == top.handle && r.fills[0].qty == 30);
    r = b.submit(sell(100, 30));  // TOP has 10 left of its 40 cap; remaining 20 pro-rata over 20 vs 50
    std::map<OrderHandle, Qty> got;
    for (const auto& f : r.fills) got[f.resting] += f.qty;
    // TOP 10; pro-rata 20 over {top 10, other 50}: floor(20*10/60)=3, floor(20*50/60)=16; FIFO residual 1 -> top
    assert(got[top.handle] == 14 && got[other.handle] == 16);
}

void pro_rata_book_and_prints() {
    OrderBook b(kRules, 0, AllocationProfile::C());
    std::vector<OrderHandle> h;
    for (Qty q : {10, 20, 30, 40}) h.push_back(b.submit(buy(100, q)).handle);
    b.take_changes();
    const auto r = b.submit(sell(100, 25));
    std::map<OrderHandle, Qty> got;
    for (const auto& f : r.fills) got[f.resting] += f.qty;
    assert(got[h[0]] == 3 && got[h[1]] == 5 && got[h[2]] == 7 && got[h[3]] == 10);
    assert(r.fills.size() == 4);  // one fill per order even when two stages reached it
    const auto c = b.take_changes();
    assert(c.trades.size() == 1 && c.trades[0].qty == 25 && c.trades[0].orders == 4);
    assert(b.depth_at(Side::Buy, 100) == 75);
}

// Implied source on a pro-rata book: the source level is allocated by that book's profile.
void implied_source_uses_its_profile() {
    auto cat = lab::catalog(lab::kEnergySegment);
    for (auto& i : cat) if (i.id == lab::kCL2) i.allocation = AllocationProfile::C();
    SegmentEngine e(std::move(cat));
    const auto small = e.submit(lab::kCL2, buy(7'099, 10));
    const auto large = e.submit(lab::kCL2, buy(7'099, 30));
    e.submit(lab::kCL, sell(7'001, 8, Tif::Day));
    const auto r = e.submit(lab::kCL12, {3, Side::Buy, -98, 8, Tif::Ioc});
    assert(r.filled == 8 && r.executions.size() == 1 && r.executions[0].implied);
    std::map<OrderHandle, Qty> got;
    for (const auto& f : r.resting_fills) if (f.instrument == lab::kCL2) got[f.fill.resting] += f.fill.qty;
    assert(got[small.handle] == 2 && got[large.handle] == 6);  // pro-rata 10:30, not FIFO 8:0
}

}  // namespace

int main() {
    matches_python_oracle();
    stage_breakdown();
    randomized_properties();
    top_tracking();
    top_cumulative_cap_in_book();
    pro_rata_book_and_prints();
    implied_source_uses_its_profile();
    std::puts("allocation_test: all passed");
    return 0;
}
