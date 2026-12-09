// Engine-level journal replay: verify a recorded run's core journal through the real
// core reducers and the real LedgerFinancialPort.
//
// Purpose and responsibilities
//   `replay_core_journal` rebuilds exactly the core binding the live host used
//   (`assemble_core`, assembly.hpp: the same RuntimePolicyV1 and the same
//   LedgerFinancialPort::initial state from the same configuration) and hands the
//   journal bytes to the core's public send-disabled replay
//   (`atlas::execution::replay_journal`, NullGatewayPort, RuntimeMode::replay). It then
//   states a verdict as one JSON document (schema `atlas-engine-replay/1`):
//     * journal: path, size, SHA-256 of the bytes read, header file version/kind next to
//       the version/kind this binary reads, reader status and reason, records;
//     * binding: run/host/boot, config and catalog hashes, route and channel counts;
//     * replay: inputs applied, whether every decision matched, the mismatches;
//     * the final replayed state digest and the last recorded decision (and its digest);
//     * would-send effects (activations, controls, fences) and the recorded effect count.
//   `verified` holds only when the journal is COMPLETE, every replayed decision matched
//   its recorded classification, CoreSeq, finance revision, effects and state digest,
//   at least one decision was recorded, and the final replayed state digest equals the
//   last recorded decision's state digest. Everything else fails closed with a verdict
//   code (see ReplayVerdict below).
//
// Read-only contract
//   The journal file is opened read-only (std::ifstream) and read once. No other file
//   of the run directory is opened: neither the receiver journal, the export nor the
//   core journal is created or truncated (the live `EngineHost::create` path, which opens
//   run_dir/core.atjr and receiver.atjr for writing, is never called). The configuration,
//   shared bundle and receiver companion are only read.
//
// Journal versions
//   Only the core's public journal API is used, so a journal format/digest-layout bump
//   in execution/ changes the reader version reported here without any change in this
//   file; a journal of another version is refused (JOURNAL_UNSUPPORTED), never misread.
//
// Ownership: engine host workstream. Thread/role: single thread, no sockets, no threads.
#pragma once
#include <atlas/engine/assembly.hpp>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <span>

namespace atlas::engine {

// Outcome of one replay. Verdict codes in `report["verdict"]`:
//   VERIFIED            deterministic, complete and digest-matching (exit 0)
//   JOURNAL_UNSUPPORTED header refused (bad magic, version or kind)
//   BINDING_MISMATCH    journal run/boot/config differs from the configured binding
//   DECISION_MISMATCH   at least one replayed decision differs from the recorded one
//   JOURNAL_INCOMPLETE  truncated/corrupt tail (replayed only to the last verified record),
//                       or an input without its decision before the end of a COMPLETE file
//   NO_DECISIONS        nothing recorded to compare against
//   DIGEST_MISMATCH     final replayed digest differs from the last recorded digest
//   CONFIG / ASSEMBLY / JOURNAL_UNREADABLE  refused before any replay (`replayed` false)
struct ReplayVerdict {
  bool verified = false;
  // Whether the journal reached the core replay at all (false: refused beforehand).
  bool replayed = false;
  nlohmann::json report;
};

// Replay journal `bytes` against `assembly` (pure; the journal source is the caller's).
// `journal_path` is only echoed in the report.
ReplayVerdict verify_core_journal(std::span<const std::uint8_t> bytes, const CoreAssembly &assembly,
                                  const std::string &journal_path = {});

// Assemble the core binding for `config`, read `journal` read-only and replay it.
// `invoked` is argv[0] (identity fallback; the receiver companion must name this
// binary, exactly as for the live run).
ReplayVerdict replay_core_journal(const EngineConfig &config, const std::filesystem::path &journal,
                                  const std::string &invoked);

} // namespace atlas::engine
