// Engine command translation: CLI submissions into exact core parent specs.
//
// Purpose and responsibilities
//   * `command_words`, `parse_seconds` and `parse_submit` parse CLI lines fail closed:
//     an unknown algorithm word, a malformed or non-positive duration, a malformed number
//     of seconds and any trailing token are refusals, never defaults;
//   * SubmitCommand is the CLI's parsed `submit` request.
//   * `resolve_schedule` adds the bound catalog's VOLUME_PROFILES (for example
//     LAB:STATIC_VWAP, bins 0.1/0.2/0.4/0.3) to the configured profiles as exact integer
//     prior-bin weights (1:2:4:3) and settles which profile a `vwap` submission names;
//   * `apply_schedule` installs the resolved schedule settings (TWAP bin count and named
//     static-VWAP volume profiles) into the core's runtime policy before the run starts;
//     the core alone turns a schedule into grants over time.
//   * `resolve_target` resolves the submission's target text: a named instrument (32-hex
//     id, source identifier or alias) parents in that instrument's own exposure basis; an
//     exposure-basis label (for example LAB:SP500:NANO, basis 201) parents in that basis
//     with the allowed denominations of the catalog's one substitution profile over it
//     (LAB:SP500_DENOMINATIONS: ES, MES, NES), so the planner chooses the mix;
//   * `build_parent_spec` turns one submission into the exact core ParentSpec: target in
//     the resolved exposure basis, schedule start/end/deadline on the engine clock,
//     maximum wave, the configured VWAP profile, an optional price guard and
//     cancel-remainder-at-end completion. It decides nothing else: admission, grants,
//     planning and reservation remain the core's and the ledger's.
//
// Ownership and threads: engine host workstream; core thread only. Pure functions with
// no state, so they are tested against the core harness without sockets.
#pragma once
#include <atlas/core/catalog.hpp>
#include <atlas/engine/config.hpp>
#include <atlas/execution/runtime_types.hpp>
#include <optional>
#include <string>

namespace atlas::engine {

// One parsed CLI submission.
struct SubmitCommand {
  std::string instruction; // client instruction id (1..128 chars)
  Side side = Side::buy;
  std::string instrument; // 32-hex instrument id, alias/source id, or a basis label
  std::string quantity;   // target in the resolved exposure basis units
  contracts::ScheduleAlgorithm algorithm = contracts::ScheduleAlgorithm::immediate;
  std::int64_t duration_ns = 4'000'000'000;  // schedule end - start
  std::int64_t deadline_ns = 60'000'000'000; // schedule deadline - start
  std::optional<std::string> price_guard;    // optional limit guard (quote units, exact)
};

// Identity and clock context of one submission (resolved by the host). `clock` is the
// engine clock's stamp template (host, boot, clock id, epoch, domain); schedule fields
// copy it with their own `value_ns`. `instrument` is the named target (zero for a basis
// target); `allowed` is the allowed set (empty = just `instrument`).
struct ParentInputs {
  RunId run;
  contracts::ClockStamp clock;
  contracts::ClientId client;
  InstrumentId instrument;
  BasisId basis;
  std::int64_t now_ns = 0;
  std::vector<InstrumentId> allowed;
};

// A resolved submission target: a named instrument in its own basis, or an exposure
// basis with its allowed denominations (sorted, from the catalog substitution profile).
struct ResolvedTarget {
  std::optional<InstrumentId> instrument;
  BasisId basis;
  std::vector<InstrumentId> allowed;
  std::string profile; // substitution profile id of a basis target
};

// Resolve target text against the catalog. Refusals: UNKNOWN_INSTRUMENT (neither an
// instrument nor a basis label), NO_SUBSTITUTION_PROFILE / AMBIGUOUS_SUBSTITUTION (a basis
// label without exactly one substitution profile over that basis).
Result<ResolvedTarget, std::string> resolve_target(const CatalogData &catalog,
                                                   const std::string &text);

// Exact integer weights of a catalog volume profile: the bins scaled by the least common
// multiple of their denominators, then divided by the weights' greatest common divisor
// (0.1/0.2/0.4/0.3 -> 1/2/4/3). Refused when a bin is not positive, the profile has no or
// more than 60 bins, or a weight exceeds 10^9.
Result<std::vector<std::uint64_t>, std::string> profile_weights(const VolumeProfile &profile);

// The schedule the run uses: the configured settings plus every catalog volume profile
// under its catalog id (a configured profile of the same name is refused). `vwap_profile`
// must name an available profile; when it is empty and the catalog defines exactly one
// profile, that profile is used, so `vwap` submissions follow the bound catalog.
Result<ScheduleConfig, std::string> resolve_schedule(const ScheduleConfig &configured,
                                                     const CatalogData &catalog);

// Whitespace-separated words of one command line.
std::vector<std::string> command_words(const std::string &line);

// A finite number of seconds in [0, 86400]; nullopt when malformed or out of range.
std::optional<double> parse_seconds(const std::string &text);

// `submit` arguments after the verb: INSTR BUY|SELL INSTRUMENT QTY [ALGORITHM
// [DURATION_S [GUARD]]], ALGORITHM one of immediate|twap|vwap (default immediate),
// DURATION_S a positive number of seconds (default 4; deadline max(2 x duration, 60 s)),
// GUARD validated by build_parent_spec. Refusals: ARGUMENTS (fewer than 4 or more than 7
// words), INVALID_SIDE, INVALID_ALGORITHM, INVALID_DURATION.
Result<SubmitCommand, std::string> parse_submit(const std::vector<std::string> &arguments);

// Install the resolved TWAP bin count and VWAP volume profiles into the core policy.
void apply_schedule(execution::RuntimePolicyV1 &policy, const ScheduleConfig &schedule);

// Exact `n` or `n/d` quantity; nullopt when malformed or not positive.
std::optional<Rational> parse_exact(const std::string &text);

// The core ParentSpec for one submission, or a stable refusal code
// (INVALID_QUANTITY, NO_VOLUME_PROFILE, INVALID_PRICE_GUARD, INVALID_DURATION). A price
// guard needs a named instrument (it is quoted in that instrument's price units).
Result<contracts::ParentSpec, std::string> build_parent_spec(const SubmitCommand &command,
                                                             const ParentInputs &inputs,
                                                             const ScheduleConfig &schedule);

} // namespace atlas::engine
