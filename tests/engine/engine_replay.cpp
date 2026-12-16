// Engine journal replay tests (engine-replay).
//
// Purpose
//   Prove `atlas-engine --replay` (engine/include/atlas/engine/replay.hpp) against a core
//   journal written by a REAL EngineHost run in this process, not a hand-built journal:
//     * fixture: the committed v2 publisher companion is copied into a private temporary
//       directory and bound to this test binary exactly as scenarios/engine-demo/
//       run_demo.py binds it to atlas-engine (measured binary/build identity, rewritten
//       capability evidence length/hash, FROM_PACKET_ONE); the engine config is the
//       committed demo template. The host is created, started (receiver loopback unicast
//       sockets bound, gateway reactor running, no simulator), given CLI submissions and a
//       cancel that the core refuses (RUN_NOT_RUNNING / unknown parent: no simulator, so
//       never RUNNING), turned for a while and stopped, which seals core.atjr;
//     * replay of that journal is VERIFIED: COMPLETE, deterministic, every recorded
//       decision applied (independently: twice the decision count equals the live
//       writer's record count), final digest equal to the last recorded digest, no
//       would-send effect;
//     * read-only contract: every file of the run directory and of the bound companion
//       keeps its SHA-256, size and modification time, and no file appears or vanishes;
//     * fail closed: a truncated journal file, a flipped record byte and a missing file
//       fail; an unsupported header version, a journal replayed under another boot's
//       configuration (BINDING_MISMATCH) and a header-only journal (NO_DECISIONS) fail;
//     * CLI: the built atlas-engine (with its own bound companion copy) exits 0 with a
//       VERIFIED JSON line on the real journal, 1 on a truncated copy, 2 on a missing file.
//   The real-run acceptance (12 demo scenarios against atlas-marketlab) is exercised by
//   the replay command over each run's journal, outside this unit test.
#define BOOST_TEST_MODULE AtlasEngineReplay
#include <atlas/engine/host.hpp>
#include <atlas/engine/replay.hpp>
#include <atlas/execution/core_journal.hpp>
#include <boost/test/included/unit_test.hpp>
#include <cstdio>
#include <fstream>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace atlas::engine {
ContentHash measure_engine_build();
}

using namespace atlas;
using namespace atlas::engine;
using nlohmann::json;
namespace fs = std::filesystem;

namespace {
const fs::path kSource = ATLAS_SOURCE_DIR;

// Whole file as bytes.
std::string slurp(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  BOOST_REQUIRE_MESSAGE(in.good(), "cannot read " + path.string());
  return {(std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()};
}

// Write bytes, replacing the file.
void spit(const fs::path &path, std::string_view bytes) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
  BOOST_REQUIRE(out.good());
}

// JSON exactly as run_demo.py's compact(): sorted keys, no whitespace, UTF-8, newline.
std::string compact(const json &value) { return value.dump() + "\n"; }

// Copy the publisher companion into `dir` and bind it to (binary, build), as
// run_demo.py's bind_companion does for atlas-engine.
fs::path bind_companion(const fs::path &dir, const std::string &binary, const std::string &build) {
  fs::create_directories(dir.parent_path());
  fs::copy(kSource / "scenarios/catalog-contract-v2/publisher", dir, fs::copy_options::recursive);
  auto evidence = json::parse(slurp(dir / "receiver-capability-evidence.json"));
  evidence["binary_sha256"] = binary;
  evidence["build_sha256"] = build;
  const auto evidence_bytes = compact(evidence);
  spit(dir / "receiver-capability-evidence.json", evidence_bytes);
  auto binding = json::parse(slurp(dir / "receiver-binding.json"));
  binding["receiver_binary_sha256"] = binary;
  binding["receiver_build_sha256"] = build;
  binding["capability_evidence"]["length"] = std::to_string(evidence_bytes.size());
  binding["capability_evidence"]["sha256"] = hash_hex(sha256(evidence_bytes));
  binding["startup_policy"] = "FROM_PACKET_ONE";
  spit(dir / "receiver-binding.json", compact(binding));
  return dir;
}

// Engine config from the committed demo template over a bound companion.
fs::path write_config(const fs::path &path, const fs::path &companion,
                      const std::string &boot_id = {}) {
  auto text = slurp(kSource / "scenarios/engine-demo/engine.template.json");
  auto replace = [&](const std::string &from, const std::string &to) {
    const auto at = text.find(from);
    BOOST_REQUIRE(at != std::string::npos);
    text.replace(at, from.size(), to);
  };
  replace("@SHARED_BUNDLE@", (companion / "bundle.json").string());
  replace("@RECEIVER_BINDING@", (companion / "receiver-binding.json").string());
  if (!boot_id.empty())
    replace("0e000000000000000200000000000000", boot_id);
  spit(path, text);
  return path;
}

// Load a config file, failing the test on refusal.
EngineConfig load(const fs::path &path) {
  auto config = load_engine_config(path);
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(config), "config refused");
  return config.value();
}

// Fingerprint of every regular file under `root`: SHA-256, size and mtime by path.
std::map<std::string, std::string> fingerprint(const fs::path &root) {
  std::map<std::string, std::string> out;
  for (const auto &entry : fs::recursive_directory_iterator(root)) {
    if (!entry.is_regular_file())
      continue;
    const auto bytes = slurp(entry.path());
    out[fs::relative(entry.path(), root).string()] =
        hash_hex(sha256(bytes)) + ":" + std::to_string(bytes.size()) + ":" +
        // libc++ (macOS) represents file_clock ticks as __int128, for which std::to_string
        // has no overload; narrowing to long long keeps the fingerprint portable.
        std::to_string(
            static_cast<long long>(fs::last_write_time(entry.path()).time_since_epoch().count()));
  }
  return out;
}

// Run a shell command; returns (exit status, standard output).
std::pair<int, std::string> shell(const std::string &command) {
  std::string out;
  FILE *pipe = popen(command.c_str(), "r");
  BOOST_REQUIRE(pipe != nullptr);
  char buffer[4096];
  while (auto n = std::fread(buffer, 1, sizeof buffer, pipe))
    out.append(buffer, n);
  const int status = pclose(pipe);
  return {WIFEXITED(status) ? WEXITSTATUS(status) : -1, out};
}

// One real EngineHost run, shared by the cases (created once per test process).
struct RecordedRun {
  fs::path root, companion, config_path, run_dir, journal;
  json summary;
  std::uint64_t journal_records = 0;

  RecordedRun() {
    root = fs::temp_directory_path() / ("atlas-engine-replay-" + std::to_string(::getpid()));
    fs::remove_all(root);
    fs::create_directories(root);
    const auto binary = measure_binary("");
    BOOST_REQUIRE(binary.has_value());
    companion =
        bind_companion(root / "publisher", hash_hex(*binary), hash_hex(measure_engine_build()));
    config_path = write_config(root / "engine.json", companion);
    run_dir = root / "run/engine";
    journal = run_dir / "core.atjr";

    EngineHost::Options options;
    options.config = load(config_path);
    options.run_dir = run_dir;
    auto host = EngineHost::create(std::move(options));
    BOOST_REQUIRE_MESSAGE(static_cast<bool>(host), (host ? std::string() : host.error()));
    auto started = host.value()->start();
    BOOST_REQUIRE_MESSAGE(static_cast<bool>(started), (started ? std::string() : started.error()));
    // Without a simulator the core never reaches RUNNING: these are journaled refusals.
    for (const auto &words :
         {std::vector<std::string>{"r1", "BUY", "LAB:CL:M01", "1"},
          std::vector<std::string>{"r2", "SELL", "LAB:ES:DEC26", "2", "twap", "8"}}) {
      auto command = parse_submit(words);
      BOOST_REQUIRE(static_cast<bool>(command));
      BOOST_TEST(!host.value()->submit(command.value()).ok);
    }
    BOOST_TEST(!host.value()->cancel("r1").ok);
    const auto until = monotonic_ns() + 300'000'000;
    while (monotonic_ns() < until)
      if (!host.value()->turn())
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    summary = host.value()->stop(500'000'000);
    journal_records = summary["core_journal"].value("records", std::uint64_t{0});
  }
  ~RecordedRun() {
    std::error_code ec;
    fs::remove_all(root, ec);
  }
};

RecordedRun &recorded() {
  static RecordedRun run;
  return run;
}

// Bytes of the recorded journal.
std::vector<std::uint8_t> journal_bytes() {
  const auto text = slurp(recorded().journal);
  return {text.begin(), text.end()};
}

// Assembly for the recorded run's configuration.
const CoreAssembly &assembly() {
  static auto assembled = assemble_core(load(recorded().config_path), "");
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(assembled),
                        (assembled ? std::string() : assembled.error()));
  return assembled.value();
}
} // namespace

BOOST_AUTO_TEST_CASE(real_run_journal_replays_verified_and_read_only) {
  auto &run = recorded();
  BOOST_TEST(run.summary["core_journal"].value("ok", false));
  BOOST_REQUIRE(fs::exists(run.journal));
  const auto before = fingerprint(run.root);

  const auto verdict = replay_core_journal(load(run.config_path), run.journal, "");
  const auto &r = verdict.report;
  BOOST_TEST_INFO(r.dump());
  BOOST_TEST(verdict.replayed);
  BOOST_TEST(verdict.verified);
  BOOST_TEST(r["verdict"] == "VERIFIED");
  BOOST_TEST(r["journal"]["status"] == "COMPLETE");
  BOOST_TEST(r["journal"]["file_version"] == execution::kCoreJournalVersion);
  BOOST_TEST(r["journal"]["file_kind"] == execution::kCoreJournalKind);
  BOOST_TEST(r["replay"]["deterministic"] == true);
  BOOST_TEST(r["replay"]["mismatch_count"] == 0u);
  // Two submissions, a cancel and the stop's shutdown at least; every one applied, and
  // the live writer framed exactly one input and one decision record per decision.
  const auto applied = r["replay"]["applied"].get<std::uint64_t>();
  BOOST_TEST(applied >= 4u);
  BOOST_TEST(r["journal"]["recorded_decisions"] == applied);
  BOOST_TEST(2 * applied == run.journal_records);
  BOOST_TEST(r["digest_match"] == true);
  BOOST_TEST(r["final_state_digest"] == r["last_recorded_decision"]["state_digest"]);
  // Nothing was authorized, so replay would send nothing.
  BOOST_TEST(r["would_send"]["activations"] == 0u);
  BOOST_TEST(r["journal"]["sha256"] == hash_hex(sha256(slurp(run.journal))));
  BOOST_TEST(r["binding"]["boot"] == "0e000000000000000200000000000000");

  // Read-only: no file of the run (journals, export, projections) or companion changed,
  // appeared or vanished.
  BOOST_TEST((fingerprint(run.root) == before));
}

BOOST_AUTO_TEST_CASE(truncated_or_corrupted_journal_fails_closed) {
  auto &run = recorded();
  const auto bytes = journal_bytes();
  BOOST_REQUIRE(bytes.size() > execution::kCoreJournalHeaderBytes + 16);
  const auto scratch = run.root / "scratch";
  fs::create_directories(scratch);

  // Truncated file: replays only to the last verified record and is never verified.
  const auto cut = scratch / "truncated.atjr";
  spit(cut, std::string(bytes.begin(), bytes.end() - 5));
  auto truncated = replay_core_journal(load(run.config_path), cut, "");
  BOOST_TEST_INFO(truncated.report.dump());
  BOOST_TEST(truncated.replayed);
  BOOST_TEST(!truncated.verified);
  BOOST_TEST(truncated.report["verdict"] == "JOURNAL_INCOMPLETE");
  BOOST_TEST(truncated.report["journal"]["status"] == "INCOMPLETE");
  // The cut removes the tail of the last (decision) record: its input is outside the
  // verified cut, so exactly one decision fewer is applied.
  BOOST_TEST(truncated.report["replay"]["applied"] == run.journal_records / 2 - 1);

  // One flipped byte inside the last record fails its CRC.
  auto flipped = bytes;
  flipped[flipped.size() - 8] ^= 0x40;
  auto corrupt = verify_core_journal(flipped, assembly());
  BOOST_TEST(!corrupt.verified);
  BOOST_TEST(corrupt.report["verdict"] == "JOURNAL_INCOMPLETE");

  // A decision record deleted from the middle: CRCs stay valid and admissions still
  // increase, so the reader calls the journal COMPLETE (its last input is decided), yet
  // replay stops at the undecided input. Verifying that prefix would hide every later
  // input, so it must fail closed.
  {
    std::vector<std::size_t> offsets;
    for (std::size_t at = execution::kCoreJournalHeaderBytes; at + 4 <= bytes.size();) {
      offsets.push_back(at);
      const std::size_t total = std::size_t{bytes[at]} | std::size_t{bytes[at + 1]} << 8 |
                                std::size_t{bytes[at + 2]} << 16 | std::size_t{bytes[at + 3]} << 24;
      BOOST_REQUIRE(total > 0);
      at += total;
    }
    BOOST_REQUIRE(offsets.size() == run.journal_records);
    BOOST_REQUIRE(offsets.size() >= 6);
    // Record 2k+1 is the decision of the (k+1)-th input; pick one in the middle.
    const std::size_t victim = 2 * (offsets.size() / 4) + 1;
    BOOST_REQUIRE(victim + 1 < offsets.size());
    const auto tag = std::uint16_t(bytes[offsets[victim] + 6] | bytes[offsets[victim] + 7] << 8);
    BOOST_REQUIRE(tag == 15); // core decision record
    const auto cut_from = static_cast<std::ptrdiff_t>(offsets[victim]);
    const auto cut_to = static_cast<std::ptrdiff_t>(offsets[victim + 1]);
    std::vector<std::uint8_t> gapped(bytes.begin(), bytes.begin() + cut_from);
    gapped.insert(gapped.end(), bytes.begin() + cut_to, bytes.end());
    auto gap = verify_core_journal(gapped, assembly());
    BOOST_TEST_INFO(gap.report.dump());
    BOOST_TEST(!gap.verified);
    BOOST_TEST(gap.report["verdict"] == "JOURNAL_INCOMPLETE");
    BOOST_TEST(gap.report["journal"]["status"] == "COMPLETE");
    BOOST_TEST(gap.report["replay"]["applied"] == victim / 2);
  }

  // Another header version is refused, nothing applied.
  auto version = bytes;
  version[4] = static_cast<std::uint8_t>(version[4] + 1);
  auto unsupported = verify_core_journal(version, assembly());
  BOOST_TEST(!unsupported.verified);
  BOOST_TEST(unsupported.report["verdict"] == "JOURNAL_UNSUPPORTED");
  BOOST_TEST(unsupported.report["replay"]["applied"] == 0u);

  // Header only: nothing recorded to compare against.
  std::vector<std::uint8_t> header(bytes.begin(),
                                   bytes.begin() + execution::kCoreJournalHeaderBytes);
  auto empty = verify_core_journal(header, assembly());
  BOOST_TEST(!empty.verified);
  BOOST_TEST(empty.report["verdict"] == "NO_DECISIONS");

  // Missing file: refused before replay.
  auto missing = replay_core_journal(load(run.config_path), scratch / "absent.atjr", "");
  BOOST_TEST(!missing.replayed);
  BOOST_TEST(!missing.verified);
  BOOST_TEST(missing.report["verdict"] == "JOURNAL_UNREADABLE");
}

BOOST_AUTO_TEST_CASE(journal_under_another_binding_is_refused) {
  auto &run = recorded();
  // The same companion, another boot: the journal header names the recorded boot.
  const auto other =
      write_config(run.root / "other-boot.json", run.companion, "0e000000000000000200000000000099");
  auto verdict = replay_core_journal(load(other), run.journal, "");
  BOOST_TEST_INFO(verdict.report.dump());
  BOOST_TEST(verdict.replayed);
  BOOST_TEST(!verdict.verified);
  BOOST_TEST(verdict.report["verdict"] == "BINDING_MISMATCH");
  // Only the boot differs, and the detail names it (not the equal config hashes).
  BOOST_TEST(verdict.report["detail"] == "boot journal 0e000000000000000200000000000000 "
                                         "configured 0e000000000000000200000000000099");
  BOOST_TEST(verdict.report["replay"]["applied"] == 0u);
}

BOOST_AUTO_TEST_CASE(cli_replay_exit_status) {
  auto &run = recorded();
  const std::string engine = ATLAS_ENGINE_BINARY;
  // atlas-engine's own companion copy: the receiver binding must name the replaying binary.
  const auto [identity_status, identity_text] = shell("'" + engine + "' --identity");
  BOOST_REQUIRE(identity_status == 0);
  const auto identity = json::parse(identity_text);
  const auto companion = bind_companion(run.root / "cli/publisher",
                                        identity["receiver_binary_sha256"].get<std::string>(),
                                        identity["receiver_build_sha256"].get<std::string>());
  const auto config = write_config(run.root / "cli/engine.json", companion);
  const auto replay = [&](const fs::path &journal) {
    return shell("'" + engine + "' --replay --config '" + config.string() + "' --journal '" +
                 journal.string() + "'");
  };

  const auto [ok_status, ok_text] = replay(run.journal);
  BOOST_TEST_INFO(ok_text);
  BOOST_TEST(ok_status == 0);
  const auto report = json::parse(ok_text);
  BOOST_TEST(report["verdict"] == "VERIFIED");
  BOOST_TEST(report["digest_match"] == true);

  const auto bytes = slurp(run.journal);
  const auto cut = run.root / "cli/truncated.atjr";
  spit(cut, bytes.substr(0, bytes.size() - 3));
  BOOST_TEST(replay(cut).first == 1);
  BOOST_TEST(replay(run.root / "cli/absent.atjr").first == 2);
  BOOST_TEST(
      shell("'" + engine + "' --replay --config '" + config.string() + "' 2>/dev/null").first == 2);
}
