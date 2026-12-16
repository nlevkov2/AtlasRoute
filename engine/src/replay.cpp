// Engine-level journal replay (see replay.hpp): the shared core assembly, a read-only
// journal read and the core's public replay_journal, summarized as one JSON verdict.
// Ownership: engine host workstream. Thread/role: single thread; no sockets, no writes.
#include <atlas/engine/replay.hpp>
#include <atlas/execution/core_journal.hpp>
#include <atlas/execution/ledger_financial_port.hpp>
#include <atlas/execution/replay.hpp>
#include <fstream>

namespace atlas::engine {
namespace ex = atlas::execution;
using nlohmann::json;

namespace {
// Mismatch rows kept in the report (the count is always exact).
constexpr std::size_t kReportedMismatches = 16;

// Stable spelling of a journal reader status.
const char *status_name(ex::JournalStatus status) {
  switch (status) {
  case ex::JournalStatus::complete:
    return "COMPLETE";
  case ex::JournalStatus::incomplete:
    return "INCOMPLETE";
  case ex::JournalStatus::unsupported:
    return "UNSUPPORTED";
  }
  return "UNKNOWN";
}

// Little-endian u16 of the ATJR header at `offset`, for reporting only (the core's
// reader decides acceptance); null when the file is shorter than that.
json header_u16(std::span<const std::uint8_t> bytes, std::size_t offset) {
  if (bytes.size() < offset + 2)
    return nullptr;
  return static_cast<unsigned>(bytes[offset]) | (static_cast<unsigned>(bytes[offset + 1]) << 8);
}

// A verdict refused before the journal reached the replay (configuration or I/O).
ReplayVerdict refused(const std::string &verdict, const std::string &detail,
                      const std::filesystem::path &journal) {
  ReplayVerdict out;
  out.report = {{"schema", "atlas-engine-replay/1"},
                {"verified", false},
                {"verdict", verdict},
                {"detail", detail},
                {"journal", {{"path", journal.string()}}}};
  return out;
}
} // namespace

// Replay `bytes` through the real reducers bound exactly as the live host was bound,
// then decide the verdict (precedence as listed in replay.hpp).
ReplayVerdict verify_core_journal(std::span<const std::uint8_t> bytes, const CoreAssembly &assembly,
                                  const std::string &journal_path) {
  ReplayVerdict out;
  out.replayed = true;
  // The verified cut as the core reads it: the last recorded decision and the effect
  // count are taken over the same entries replay applies (it stops at the first input
  // without its decision).
  const auto read = ex::read_journal(bytes);
  const ex::CoreDecision *last = nullptr;
  std::size_t decisions = 0, effects = 0;
  for (const auto &entry : read.entries) {
    if (!entry.decision)
      break;
    last = &*entry.decision;
    ++decisions;
    effects += entry.decision->effects.size();
  }

  // Same binding as EngineHost::create(): policy, a copy of the initial ledger state, no
  // prior-run children, a fresh-run barrier. The finance port is stateless.
  const ex::LedgerFinancialPort finance;
  const auto report = ex::replay_journal(
      bytes, ex::RuntimeBinding{assembly.policy, assembly.initial_finance, {}, true}, finance);

  const bool binding_mismatch = report.applied == 0 && !report.mismatches.empty() &&
                                report.mismatches.front().field == "binding";
  const bool digest_match = last && report.final_digest == last->state_digest;
  std::string verdict = "VERIFIED", detail;
  if (report.journal == ex::JournalStatus::unsupported) {
    verdict = "JOURNAL_UNSUPPORTED";
    detail = read.reason;
  } else if (binding_mismatch) {
    verdict = "BINDING_MISMATCH";
    // The core's mismatch row always shows the config hashes; name every header identity
    // that actually differs (run, boot or config) from the journal header itself.
    const auto &policy = assembly.policy;
    const auto differ = [&](const char *name, const std::string &recorded,
                            const std::string &configured) {
      if (recorded != configured)
        detail += std::string(detail.empty() ? "" : "; ") + name + " journal " + recorded +
                  " configured " + configured;
    };
    differ("run", read.run.hex(), policy.run.hex());
    differ("boot", read.boot.hex(), policy.boot.hex());
    differ("config", hash_hex(read.config), hash_hex(policy.config_hash));
  } else if (!report.mismatches.empty()) {
    verdict = "DECISION_MISMATCH";
    detail = std::to_string(report.mismatches.size()) + " field(s) differ, first at admission " +
             std::to_string(report.mismatches.front().admission);
  } else if (report.journal != ex::JournalStatus::complete) {
    verdict = "JOURNAL_INCOMPLETE";
    detail = read.reason;
  } else if (decisions != read.entries.size() || report.applied != decisions) {
    // The reader calls a journal COMPLETE when its last input has a decision, but an
    // input without its decision earlier on (a deleted record, or a decision the writer
    // failed to encode) stops replay there. Verifying that prefix would hide every later
    // input, so every recorded input must carry its decision and every one must replay.
    verdict = "JOURNAL_INCOMPLETE";
    if (decisions < read.entries.size())
      detail = "input without decision at admission " +
               std::to_string(read.entries[decisions].admission) + "; ";
    detail += std::to_string(decisions) + " of " + std::to_string(read.entries.size()) +
              " inputs decided, " + std::to_string(report.applied) + " replayed";
  } else if (!last) {
    verdict = "NO_DECISIONS";
  } else if (!digest_match) {
    verdict = "DIGEST_MISMATCH";
  }
  out.verified = verdict == "VERIFIED" && report.deterministic() && digest_match;

  json mismatches = json::array();
  for (std::size_t i = 0; i < report.mismatches.size() && i < kReportedMismatches; ++i) {
    const auto &m = report.mismatches[i];
    mismatches.push_back({{"admission", m.admission},
                          {"field", m.field},
                          {"recorded", m.recorded},
                          {"replayed", m.replayed}});
  }
  const auto &policy = assembly.policy;
  json channels = json::array();
  for (const auto &channel : policy.public_channels)
    channels.push_back(channel.value());
  out.report = {
      {"schema", "atlas-engine-replay/1"},
      {"verified", out.verified},
      {"verdict", verdict},
      {"detail", detail},
      {"journal",
       {{"path", journal_path},
        {"bytes", bytes.size()},
        {"sha256", hash_hex(sha256(std::string_view(reinterpret_cast<const char *>(bytes.data()),
                                                    bytes.size())))},
        {"file_version", header_u16(bytes, 4)},
        {"file_kind", header_u16(bytes, 6)},
        {"reader_version", ex::kCoreJournalVersion},
        {"reader_kind", ex::kCoreJournalKind},
        {"status", status_name(report.journal)},
        {"reason", read.reason},
        {"entries", read.entries.size()},
        {"recorded_decisions", decisions},
        {"last_verified_sequence", report.last_verified_sequence}}},
      {"binding",
       {{"run", policy.run.hex()},
        {"host", policy.host.hex()},
        {"boot", policy.boot.hex()},
        {"config_hash", hash_hex(policy.config_hash)},
        {"catalog_hash", hash_hex(policy.catalog_hash)},
        {"routes", policy.routes.size()},
        {"public_channels", channels}}},
      {"replay",
       {{"applied", report.applied},
        {"deterministic", report.deterministic()},
        {"mismatch_count", report.mismatches.size()},
        {"mismatches", mismatches}}},
      {"final_state_digest", hash_hex(report.final_digest)},
      {"last_recorded_decision", last ? json{{"admission", last->admission},
                                             {"commit", last->commit},
                                             {"kind", ex::decision_name(last->kind)},
                                             {"code", last->code},
                                             {"finance_revision", last->finance_revision},
                                             {"state_digest", hash_hex(last->state_digest)}}
                                      : json(nullptr)},
      {"digest_match", digest_match},
      {"would_send",
       {{"activations", report.would_send.activations.size()},
        {"controls", report.would_send.controls.size()},
        {"fences", report.would_send.fences.size()}}},
      {"recorded_effects", effects}};
  return out;
}

// Read the journal read-only (one ifstream, never a writer), assemble, then verify. The
// journal is read first so an unreadable one is refused without the assembly's cost.
ReplayVerdict replay_core_journal(const EngineConfig &config, const std::filesystem::path &journal,
                                  const std::string &invoked) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(journal, ec))
    return refused("JOURNAL_UNREADABLE", "not a regular file", journal);
  std::ifstream file(journal, std::ios::binary | std::ios::in);
  if (!file)
    return refused("JOURNAL_UNREADABLE", "cannot open for reading", journal);
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(file)),
                                  std::istreambuf_iterator<char>());
  if (file.bad())
    return refused("JOURNAL_UNREADABLE", "read error", journal);
  auto assembled = assemble_core(config, invoked);
  if (!assembled)
    return refused("ASSEMBLY", assembled.error(), journal);
  return verify_core_journal(bytes, assembled.value(), journal.string());
}

} // namespace atlas::engine
