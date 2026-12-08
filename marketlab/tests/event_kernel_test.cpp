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

std::vector<Ordinal> order_of(const EventKernel &k) {
  std::vector<Ordinal> out;
  for (const auto &c : k.log())
    out.push_back(c.event.ordinal);
  return out;
}

void rng_golden_vectors() { // values from tests/reference/pcg32.py
  const auto expect = [](Rng rng, std::initializer_list<std::uint32_t> values) {
    for (const std::uint32_t v : values)
      assert(rng.next() == v);
  };
  // The published PCG32 demo: seed 42, sequence 54.
  expect(Rng(42, 54), {0xa15c02b7, 0x7b47f409, 0xba1d3330, 0x83d2f293, 0xbfa4784b, 0xcbed606e});
  expect(Rng(101, 1), {0x96146ba2, 0xaa7fcbc5, 0xd40de4f7}); // the manifest's background stream
  expect(Rng(101, 1, 5), {0x55e0b544, 0xcc4cbe89, 0x5a5359ab});
  expect(Rng(106, 6, 1), {0xb0e11530, 0x1e7a5d8d, 0x50905b31});
  Rng wide(42, 54);
  assert(wide.below(1ULL << 63) == (0xa15c02b77b47f409ULL & ((1ULL << 63) - 1)));
  Rng r(1, 1);
  for (int i = 0; i < 10'000; ++i)
    assert(r.below(5) < 5);
}

void time_then_insertion_order() {
  EventKernel k(kRun);
  const Ordinal a = k.schedule(20, 0, 0);
  const Ordinal b = k.schedule(10, 0, 0);
  const Ordinal c = k.schedule(10, 0, 0); // ties with b: b was inserted first
  k.run([](const Event &, EventKernel &) {});
  assert((order_of(k) == std::vector<Ordinal>{b, c, a}));
  assert(k.now() == 20);
  for (std::size_t i = 0; i < k.log().size(); ++i)
    assert(k.log()[i].sequence == i);
}

void handler_schedules_children_with_parents() {
  EventKernel k(kRun);
  const Ordinal root = k.schedule(5, 1, 7, 99);
  k.run([](const Event &e, EventKernel &kk) {
    if (e.type == 1)
      kk.schedule(e.time + 3, 2, e.source, e.payload + 1, {e.ordinal});
  });
  assert(k.log().size() == 2);
  const Event &child = k.log()[1].event;
  assert(child.time == 8 && child.type == 2 && child.source == 7 && child.payload == 100);
  assert((child.parents == std::vector<Ordinal>{root}));
}

void cancel_and_compact() {
  EventKernel k(kRun, 3);
  const Ordinal a = k.schedule(1, 0, 0);
  const Ordinal b = k.schedule(2, 0, 0);
  k.schedule(3, 0, 0);
  assert(k.cancel(b));
  assert(!k.cancel(b)); // already cancelled
  bool threw = false;
  try {
    k.schedule(4, 0, 0);
  } catch (const KernelError &) {
    threw = true;
  }
  assert(threw); // cancelled entry still occupies the heap until a barrier
  k.compact();
  assert(k.heap_entries() == 2 && k.pending() == 2);
  k.schedule(4, 0, 0);
  k.run([](const Event &, EventKernel &) {});
  assert(k.log().size() == 3 && k.log()[0].event.ordinal == a);
  for (const auto &c : k.log())
    assert(c.event.ordinal != b);
  assert(!k.cancel(a)); // already ran
}

void past_schedule_rejected_and_late_input_clamped() {
  EventKernel k(kRun);
  k.schedule(100, 0, 0);
  k.run([](const Event &, EventKernel &) {});
  bool threw = false;
  try {
    k.schedule(50, 0, 0);
  } catch (const KernelError &) {
    threw = true;
  }
  assert(threw);
  k.admit_external(50, 9, 0); // observed late: effective time clamps to now
  k.run([](const Event &, EventKernel &) {});
  assert(k.log().back().event.time == 100 && k.log().back().event.type == 9);
}

void run_until_stops_at_boundary() {
  EventKernel k(kRun);
  k.schedule(10, 0, 0);
  k.schedule(20, 0, 0);
  assert(k.run([](const Event &, EventKernel &) {}, 15) == 1);
  assert(k.now() == 10 && k.pending() == 1);
}

void reentrant_step_rejected() {
  EventKernel k(kRun);
  k.schedule(1, 0, 0);
  k.schedule(2, 0, 0);
  bool threw = false;
  try {
    k.step([](const Event &, EventKernel &kk) { kk.step([](const Event &, EventKernel &) {}); });
  } catch (const KernelError &) {
    threw = true;
  }
  assert(threw);
  assert(k.step([](const Event &, EventKernel &) {})); // kernel still usable after the throw
}

// Same seed => identical committed log; different seed => different log.
std::vector<CommittedEvent> random_run(std::uint64_t seed) {
  EventKernel k(kRun);
  Rng rng(seed, 0);
  for (int i = 0; i < 50; ++i)
    k.schedule(static_cast<SimTime>(rng.below(100)), 0, static_cast<std::uint32_t>(i));
  k.run([&rng](const Event &e, EventKernel &kk) {
    if (kk.log().size() < 500)
      kk.schedule(e.time + static_cast<SimTime>(rng.below(10)), 1, e.source, 0, {e.ordinal});
  });
  return k.log();
}

bool same_log(const std::vector<CommittedEvent> &a, const std::vector<CommittedEvent> &b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i) {
    const Event &x = a[i].event, &y = b[i].event;
    if (x.time != y.time || x.ordinal != y.ordinal || x.type != y.type || x.source != y.source ||
        x.parents != y.parents)
      return false;
  }
  return true;
}

void deterministic_replay() {
  assert(same_log(random_run(42), random_run(42)));
  assert(!same_log(random_run(42), random_run(43)));
}

} // namespace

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
