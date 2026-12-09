// Engine command translation: CLI submissions into exact core parent specs.
//
// Purpose and responsibilities
//   * SubmitCommand is the CLI's parsed `submit` request.
//   * `apply_schedule` installs the configured schedule settings (TWAP bin count and named
//     static-VWAP volume profiles) into the core's runtime policy before the run starts;
//     the core alone turns a schedule into grants over time.
//   * `build_parent_spec` turns one submission into the exact core ParentSpec: target in
//     the instrument's exposure basis, schedule start/end/deadline on the engine clock,
//     maximum wave, the configured VWAP profile, an optional price guard and
//     cancel-remainder-at-end completion. It decides nothing else: admission, grants,
//     planning and reservation remain the core's and the ledger's.
//
// Ownership and threads: engine host workstream; core thread only. Pure functions with
// no state, so they are tested against the core harness without sockets.
#pragma once
#include <atlas/engine/config.hpp>
#include <atlas/execution/runtime_types.hpp>
#include <optional>
#include <string>

namespace atlas::engine {

// One parsed CLI submission.
struct SubmitCommand {
  std::string instruction; // client instruction id (1..128 chars)
  Side side = Side::buy;
  std::string instrument; // 32-hex instrument id or catalog alias/source id
  std::string quantity;   // target in the instrument's exposure basis units
  contracts::ScheduleAlgorithm algorithm = contracts::ScheduleAlgorithm::immediate;
  std::int64_t duration_ns = 4'000'000'000;  // schedule end - start
  std::int64_t deadline_ns = 60'000'000'000; // schedule deadline - start
  std::optional<std::string> price_guard;    // optional limit guard (quote units, exact)
};

// Identity and clock context of one submission (resolved by the host). `clock` is the
// engine clock's stamp template (host, boot, clock id, epoch, domain); schedule fields
// copy it with their own `value_ns`.
struct ParentInputs {
  RunId run;
  contracts::ClockStamp clock;
  contracts::ClientId client;
  InstrumentId instrument;
  BasisId basis;
  std::int64_t now_ns = 0;
};

// Install the configured TWAP bin count and VWAP volume profiles into the core policy.
void apply_schedule(execution::RuntimePolicyV1 &policy, const ScheduleConfig &schedule);

// Exact `n` or `n/d` quantity; nullopt when malformed or not positive.
std::optional<Rational> parse_exact(const std::string &text);

// The core ParentSpec for one submission, or a stable refusal code
// (INVALID_QUANTITY, NO_VOLUME_PROFILE, INVALID_PRICE_GUARD, INVALID_DURATION).
Result<contracts::ParentSpec, std::string> build_parent_spec(const SubmitCommand &command,
                                                             const ParentInputs &inputs,
                                                             const ScheduleConfig &schedule);

} // namespace atlas::engine
