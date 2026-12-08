#pragma once
#include "marketlab/exchange.hpp"

namespace marketlab {

// A whole run in virtual time (spec §9.2): no sockets, no waiting. The market opens at time 0 and
// is sealed at `duration`. `inputs` are client frames, disconnects and ticks at their `requested`
// times; inputs, script and steps at one time run in the order given here: inputs, script, then
// steps. `journal` may be null. Returns the number of applied inputs.
std::uint64_t run_virtual(Exchange &exchange, RunId run, SimTime duration,
                          const std::vector<JournalEntry> &inputs = {},
                          InputJournal *journal = nullptr);

} // namespace marketlab
