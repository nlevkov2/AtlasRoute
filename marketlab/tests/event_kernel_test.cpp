// Assert-based self-checks for the event kernel and RNG streams. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/event_kernel.hpp"
#include "marketlab/rng.hpp"

#include <cassert>
#include <cstdio>
#include <vector>

using namespace marketlab;

namespace {

const RunId kRun{1};

std::vector<Ordinal> order_of(const EventKernel& k) {
    std::vector<Ordinal> out;
    for (const auto& c : k.log()) out.push_back(c.event.ordinal);
    return out;
}

void rng_golden_vectors() {  // values from tests/reference/splitmix64.py
    Rng a(42, 0), b(42, 1), c(7, 3);
    assert(a.next() == 0x3165819285df2854ULL);
    assert(a.next() == 0x599ed3ca2e2516f2ULL);
    assert(a.next() == 0x211070d25df853a3ULL);
    assert(b.next() == 0x55b0f7f564ce472bULL);
    assert(b.next() == 0x50ab99cb391d0e8cULL);
    assert(b.next() == 0x0a3f57edee94dbb6ULL);
    assert(c.next() == 0x9aab962115d73811ULL);
    assert(c.next() == 0x74d9f23ebb826d09ULL);
    assert(c.next() == 0x2cf8a4f9ce7effdbULL);
    assert(Rng::mix(0x9E3779B97F4A7C15ULL) == 0xe220a8397b1dcdafULL);  // published SplitMix64 value
    Rng r(1, 1);
    for (int i = 0; i < 10'000; ++i) assert(r.below(5) < 5);
}

void time_then_insertion_order() {
    EventKernel k(kRun);
    const Ordinal a = k.schedule(20, 0, 0);
    const Ordinal b = k.schedule(10, 0, 0);
    const Ordinal c = k.schedule(10, 0, 0);  // ties with b: b was inserted first
    k.run([](const Event&, EventKernel&) {});
    assert((order_of(k) == std::vector<Ordinal>{b, c, a}));
    assert(k.now() == 20);
    for (std::size_t i = 0; i < k.log().size(); ++i) assert(k.log()[i].sequence == i);
}

void handler_schedules_children_with_parents() {
    EventKernel k(kRun);
    const Ordinal root = k.schedule(5, 1, 7, 99);
    k.run([](const Event& e, EventKernel& kk) {
        if (e.type == 1) kk.schedule(e.time + 3, 2, e.source, e.payload + 1, {e.ordinal});
    });
    assert(k.log().size() == 2);
    const Event& child = k.log()[1].event;
    assert(child.time == 8 && child.type == 2 && child.source == 7 && child.payload == 100);
    assert((child.parents == std::vector<Ordinal>{root}));
}

void cancel_and_compact() {
    EventKernel k(kRun, 3);
    const Ordinal a = k.schedule(1, 0, 0);
    const Ordinal b = k.schedule(2, 0, 0);
    k.schedule(3, 0, 0);
    assert(k.cancel(b));
    assert(!k.cancel(b));  // already cancelled
    bool threw = false;
    try { k.schedule(4, 0, 0); } catch (const KernelError&) { threw = true; }
    assert(threw);  // cancelled entry still occupies the heap until a barrier
    k.compact();
    assert(k.heap_entries() == 2 && k.pending() == 2);
    k.schedule(4, 0, 0);
    k.run([](const Event&, EventKernel&) {});
    assert(k.log().size() == 3 && k.log()[0].event.ordinal == a);
    for (const auto& c : k.log()) assert(c.event.ordinal != b);
    assert(!k.cancel(a));  // already ran
}

void past_schedule_rejected_and_late_input_clamped() {
    EventKernel k(kRun);
    k.schedule(100, 0, 0);
    k.run([](const Event&, EventKernel&) {});
    bool threw = false;
    try { k.schedule(50, 0, 0); } catch (const KernelError&) { threw = true; }
    assert(threw);
    k.admit_external(50, 9, 0);  // observed late: effective time clamps to now
    k.run([](const Event&, EventKernel&) {});
    assert(k.log().back().event.time == 100 && k.log().back().event.type == 9);
}

void run_until_stops_at_boundary() {
    EventKernel k(kRun);
    k.schedule(10, 0, 0);
    k.schedule(20, 0, 0);
    assert(k.run([](const Event&, EventKernel&) {}, 15) == 1);
    assert(k.now() == 10 && k.pending() == 1);
}

void reentrant_step_rejected() {
    EventKernel k(kRun);
    k.schedule(1, 0, 0);
    k.schedule(2, 0, 0);
    bool threw = false;
    try {
        k.step([](const Event&, EventKernel& kk) { kk.step([](const Event&, EventKernel&) {}); });
    } catch (const KernelError&) { threw = true; }
    assert(threw);
    assert(k.step([](const Event&, EventKernel&) {}));  // kernel still usable after the throw
}

// Same seed => identical committed log; different seed => different log.
std::vector<CommittedEvent> random_run(std::uint64_t seed) {
    EventKernel k(kRun);
    Rng rng(seed, 0);
    for (int i = 0; i < 50; ++i) k.schedule(static_cast<SimTime>(rng.below(100)), 0, static_cast<std::uint32_t>(i));
    k.run([&rng](const Event& e, EventKernel& kk) {
        if (kk.log().size() < 500)
            kk.schedule(e.time + static_cast<SimTime>(rng.below(10)), 1, e.source, 0, {e.ordinal});
    });
    return k.log();
}

bool same_log(const std::vector<CommittedEvent>& a, const std::vector<CommittedEvent>& b) {
    if (a.size() != b.size()) return false;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const Event &x = a[i].event, &y = b[i].event;
        if (x.time != y.time || x.ordinal != y.ordinal || x.type != y.type ||
            x.source != y.source || x.parents != y.parents)
            return false;
    }
    return true;
}

void deterministic_replay() {
    assert(same_log(random_run(42), random_run(42)));
    assert(!same_log(random_run(42), random_run(43)));
}

}  // namespace

int main() {
    rng_golden_vectors();
    time_then_insertion_order();
    handler_schedules_children_with_parents();
    cancel_and_compact();
    past_schedule_rejected_and_late_input_clamped();
    run_until_stops_at_boundary();
    reentrant_step_rejected();
    deterministic_replay();
    std::puts("event_kernel_test: all passed");
    return 0;
}
