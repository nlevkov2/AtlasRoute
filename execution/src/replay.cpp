// Send-disabled deterministic replay of atlas-core-journal/1 (core-oms spec §12.2).
//
// Purpose: feed every recorded input, in recorded application order, through a
// CoreRuntime in RuntimeMode::replay bound to a NullGatewayPort (no permit table, no
// socket, no worker, no live API admission) and compare each replayed decision with
// the recorded one: admission/commit CoreSeq, classification, code, finance revision,
// effect list and canonical state digest. Recorded delivery receipts are ordinary
// inputs, so post-commit delivery facts are reproduced rather than re-derived.
// Ownership: engine/core. Thread/role: single thread; pure over the journal bytes.
#include <atlas/execution/replay.hpp>

namespace atlas::execution {
namespace {
// Record a field mismatch with printable values.
template <class T>
void compare(ReplayReport &report, std::uint64_t admission, const char *field, const T &recorded,
             const T &replayed, std::string (*show)(const T &)) {
  if (!(recorded == replayed))
    report.mismatches.push_back({admission, field, show(recorded), show(replayed)});
}
// Printable spellings of compared decision fields.
std::string show_u64(const std::uint64_t &v) { return std::to_string(v); }
std::string show_str(const std::string &v) { return v; }
std::string show_hash(const ContentHash &v) { return hash_hex(v); }
std::string show_kind(const DecisionKind &v) { return decision_name(v); }
std::string show_effects(const std::vector<std::uint64_t> &v) {
  std::string out;
  for (auto e : v)
    out += (out.empty() ? "" : ",") + std::to_string(e);
  return out;
}
} // namespace

// Replay to the last verified complete record; INCOMPLETE journals never report a
// complete reconstruction.
ReplayReport replay_journal(std::span<const std::uint8_t> journal, RuntimeBinding binding,
                            const FinancialPort &finance) {
  ReplayReport report;
  auto read = read_journal(journal);
  report.journal = read.status;
  report.last_verified_sequence = read.last_verified_sequence;
  if (read.status == JournalStatus::unsupported)
    return report;
  if (read.run != binding.policy.run || read.boot != binding.policy.boot ||
      read.config != binding.policy.config_hash) {
    report.mismatches.push_back(
        {0, "binding", hash_hex(read.config), hash_hex(binding.policy.config_hash)});
    return report;
  }
  CoreRuntime runtime(std::move(binding), finance, report.would_send, nullptr, nullptr,
                      RuntimeMode::replay);
  for (const auto &entry : read.entries) {
    if (!entry.decision)
      break; // trailing input without its decision is outside the verified cut
    auto replayed = runtime.apply(entry.input);
    const auto &recorded = *entry.decision;
    auto a = entry.admission;
    compare(report, a, "admission", recorded.admission, replayed.admission, show_u64);
    compare(report, a, "commit", recorded.commit, replayed.commit, show_u64);
    compare(report, a, "kind", recorded.kind, replayed.kind, show_kind);
    compare(report, a, "code", recorded.code, replayed.code, show_str);
    compare(report, a, "finance_revision", recorded.finance_revision, replayed.finance_revision,
            show_u64);
    compare(report, a, "effects", recorded.effects, replayed.effects, show_effects);
    compare(report, a, "state_digest", recorded.state_digest, replayed.state_digest, show_hash);
    ++report.applied;
  }
  report.final_digest = digest(*runtime.root());
  return report;
}
} // namespace atlas::execution
