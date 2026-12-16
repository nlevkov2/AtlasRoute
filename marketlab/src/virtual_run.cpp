// Deterministic socket-free execution of admitted exchange inputs and scripts.
// Equal-time events keep array/admission order, background steps are scheduled
// after scripts, and the manifest heap limit applies before any omitted work.
// Sealing follows all events through the requested logical horizon.
#include "marketlab/virtual_run.hpp"

namespace marketlab {

// Apply socket-free inputs and array-ordered scripts through the admitted heap horizon.
std::uint64_t run_virtual(Exchange &exchange, RunId run, SimTime duration,
                          const std::vector<JournalEntry> &inputs, InputJournal *journal) {
  constexpr SimTime kStep = 1'000'000; // 1 ms
  EventKernel kernel(run, exchange.kernel_capacity(), false);
  const auto add = [&](SimTime at, InputKind kind, std::uint32_t source, std::uint64_t input = 0) {
    if (at <= duration)
      kernel.schedule(at, static_cast<std::uint16_t>(kind), source, input);
  };
  add(0, InputKind::Open, 0);
  for (std::size_t k = 0; k < inputs.size(); ++k)
    add(inputs[k].requested, inputs[k].kind, inputs[k].source, k + 1);
  for (std::uint32_t k = 0; k < exchange.script().size(); ++k)
    add(exchange.script()[k].time, InputKind::Scenario, k);
  if (exchange.background())
    add(kStep, InputKind::Step, 0);
  const auto apply = [&](const Event &e, EventKernel &k) {
    JournalEntry entry{e.time, e.time, e.time, static_cast<InputKind>(e.type), e.source, {}};
    if (e.payload != 0)
      entry.bytes = inputs[e.payload - 1].bytes;
    exchange.replay(entry);
    if (journal)
      journal->append(entry);
    if (entry.kind == InputKind::Step && e.time + kStep <= duration)
      k.schedule(e.time + kStep, e.type, e.source, 0, {e.ordinal});
  };
  std::uint64_t applied = kernel.run(apply, duration);
  kernel.schedule(duration, static_cast<std::uint16_t>(InputKind::Seal), 0);
  applied += kernel.run(apply);
  return applied;
}

} // namespace marketlab
