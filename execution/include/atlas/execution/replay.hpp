// Send-disabled deterministic replay of an atlas-core-journal/1 (core-oms spec §12.2).
//
// Purpose: rebuild a CoreRuntime in RuntimeMode::replay with a NullGatewayPort, feed
// the recorded inputs (commands, private bytes, transport outcomes, fence ACKs,
// timers, worker results, market updates, delivery receipts) in recorded application
// order through the identical reducers and finance prepare/commit, and compare every
// decision classification, CoreSeq, finance revision, effect list and canonical state
// digest. Live API admission and worker execution are disabled. No sending socket is
// opened. A truncated/corrupt journal replays to its last verified cut and reports
// INCOMPLETE; it never claims complete reconstruction.
// Ownership: core owner. Thread/role: single thread.
#pragma once
#include <atlas/execution/core_runtime.hpp>

namespace atlas::execution {

struct ReplayMismatch {
  std::uint64_t admission{};
  std::string field, recorded, replayed;
};
struct ReplayReport {
  JournalStatus journal{};
  std::size_t applied{};
  std::vector<ReplayMismatch> mismatches;
  ContentHash final_digest;
  NullGatewayPort would_send;
  std::uint64_t last_verified_sequence{};
  // True only for a complete journal whose every decision matched.
  bool deterministic() const noexcept {
    return journal == JournalStatus::complete && mismatches.empty();
  }
};
// Replay a journal against the same binding and finance implementation.
ReplayReport replay_journal(std::span<const std::uint8_t> journal, RuntimeBinding binding,
                            const FinancialPort &finance);
} // namespace atlas::execution
