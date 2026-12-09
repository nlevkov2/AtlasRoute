// atlas-engine: command-line host for the AtlasRoute engine demo.
//
// Usage
//   atlas-engine --identity
//       Print this binary's measured identity (binary and build SHA-256) as JSON, for
//       binding the receiver companion to the executing engine.
//   atlas-engine --replay --config FILE --journal RUN/engine/core.atjr
//       Send-disabled replay of a recorded run's core journal through the real core
//       reducers and the real LedgerFinancialPort, bound by the same configuration the
//       run used (replay.hpp). Prints one JSON verdict (`atlas-engine-replay/1`). Opens
//       the journal read-only and no other run-directory file; opens no socket. Exit 0
//       only when the journal is complete, every decision replays identically and the
//       final state digest equals the last recorded decision's digest; 1 when the replay
//       ran and failed verification; 2 when it was refused before replay (usage,
//       configuration, assembly or an unreadable journal).
//   atlas-engine --config FILE --run-dir DIR [--commands FILE]
//       Assemble the engine (see host.hpp), start it and execute commands read from FILE
//       (or standard input), one per line. Every command prints exactly one JSON line on
//       standard output. Blank lines and lines starting with '#' are ignored.
//
// Commands
//   connect                                   enqueue gateway connects for every session
//   wait-ready TIMEOUT_S                      wait until every readiness gate held
//   submit INSTR BUY|SELL INSTRUMENT QTY [immediate|twap|vwap] [DURATION_S] [GUARD]
//                                             (INSTRUMENT may be a basis label)
//   cancel INSTR
//   wait-terminal INSTR TIMEOUT_S             wait until the parent is terminal
//   status                                    full projection and gates
//   sleep SECONDS                             keep the engine running
//   stop [DRAIN_S]                            bounded shutdown, artifacts written, exit
//   End of input without `stop` performs `stop 10`. A malformed line (wrong argument
//   count, unparseable number, unknown word) is refused with `ok: false` and a code
//   (ARGUMENTS, INVALID_SECONDS, INVALID_SIDE, INVALID_ALGORITHM, INVALID_DURATION,
//   UNKNOWN_COMMAND); nothing falls back to a default once an argument was given.
//
// Threads: the main thread is the core thread; a reader thread feeds command lines into a
// bounded SPSC lane so that waiting for input never stalls the engine. Exit status is 0
// when the stop sealed the run and every artifact writer succeeded, 1 otherwise, 2 for
// configuration/startup refusals.
#include <atlas/engine/host.hpp>
#include <atlas/engine/replay.hpp>
#include <fstream>
#include <iostream>
#include <sstream>

namespace atlas::engine {
ContentHash measure_engine_build();
}

namespace {
using namespace atlas;
using namespace atlas::engine;
using nlohmann::json;

// Print one JSON line and flush (a driving script reads replies line by line).
void say(const json &line) { std::cout << line.dump() << std::endl; }

// Measure this binary like the embedded receiver does (/proc/self/exe first).
std::optional<std::string> binary_hash(const char *invoked) {
  for (const char *path : {"/proc/self/exe", invoked}) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
      continue;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.bad() && !bytes.empty())
      return hash_hex(sha256(bytes));
  }
  return std::nullopt;
}

// Reader thread: lines from the stream into the lane; an empty optional marks the end.
void read_commands(std::istream &in, SpscLane<std::optional<std::string>> &lane,
                   const std::atomic<bool> &stop) {
  std::string line;
  auto push = [&](std::optional<std::string> value) {
    while (!lane.try_push(value)) {
      if (stop.load())
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  };
  while (!stop.load() && std::getline(in, line))
    push(line);
  push(std::nullopt);
}

// Run the engine for `seconds`, or until `done` holds; returns whether `done` held.
bool run_until(EngineHost &host, double seconds, const std::function<bool()> &done) {
  const auto deadline = monotonic_ns() + static_cast<std::int64_t>(seconds * 1e9);
  while (monotonic_ns() < deadline) {
    if (done && done())
      return true;
    if (!host.turn())
      std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  return done && done();
}

// Refuse one malformed command line with a stable code (the engine keeps running).
void refuse(const std::string &verb, const std::string &code) {
  say({{"command", verb}, {"ok", false}, {"code", code}});
}

// Execute one command line; returns false when the engine stopped. Every argument is
// parsed fail closed: a wrong count, an unparseable number or an unknown word refuses the
// command instead of falling back to a default.
bool execute(EngineHost &host, const std::string &line, json &summary) {
  auto words = command_words(line);
  if (words.empty() || words[0][0] == '#')
    return true;
  const auto verb = words[0];
  const std::vector<std::string> args(words.begin() + 1, words.end());
  // Optional seconds argument at position 0 with a default.
  const auto seconds_or = [&](double fallback) -> std::optional<double> {
    if (args.empty())
      return fallback;
    return parse_seconds(args[0]);
  };
  if (verb == "connect") {
    if (!args.empty())
      return refuse(verb, "ARGUMENTS"), true;
    say({{"command", verb}, {"ok", host.connect()}});
  } else if (verb == "wait-ready") {
    const auto timeout = seconds_or(30);
    if (args.size() > 1 || !timeout)
      return refuse(verb, args.size() > 1 ? "ARGUMENTS" : "INVALID_SECONDS"), true;
    const bool ok = run_until(host, *timeout, [&] { return host.trading_ready(); });
    say({{"command", verb}, {"ok", ok}, {"gates", host.gates()}});
  } else if (verb == "submit") {
    auto command = parse_submit(args);
    if (!command)
      return refuse(verb, command.error()), true;
    auto reply = host.submit(command.value());
    say({{"command", verb}, {"ok", reply.ok}, {"code", reply.code}, {"detail", reply.detail}});
  } else if (verb == "cancel") {
    if (args.size() != 1)
      return refuse(verb, "ARGUMENTS"), true;
    auto reply = host.cancel(args[0]);
    say({{"command", verb}, {"ok", reply.ok}, {"code", reply.code}});
  } else if (verb == "wait-terminal") {
    if (args.empty() || args.size() > 2)
      return refuse(verb, "ARGUMENTS"), true;
    const auto timeout = args.size() == 2 ? parse_seconds(args[1]) : std::optional<double>(30);
    if (!timeout)
      return refuse(verb, "INVALID_SECONDS"), true;
    const auto &instruction = args[0];
    const bool ok =
        run_until(host, *timeout, [&] { return host.terminal_outcome(instruction).has_value(); });
    say({{"command", verb},
         {"ok", ok},
         {"instruction", instruction},
         {"outcome", host.terminal_outcome(instruction).value_or("")}});
  } else if (verb == "status") {
    if (!args.empty())
      return refuse(verb, "ARGUMENTS"), true;
    say({{"command", verb}, {"status", host.status()}});
  } else if (verb == "sleep") {
    const auto seconds = seconds_or(1);
    if (args.size() > 1 || !seconds)
      return refuse(verb, args.size() > 1 ? "ARGUMENTS" : "INVALID_SECONDS"), true;
    run_until(host, *seconds, {});
    say({{"command", verb}, {"ok", true}});
  } else if (verb == "stop") {
    const auto drain = seconds_or(10);
    if (args.size() > 1 || !drain)
      return refuse(verb, args.size() > 1 ? "ARGUMENTS" : "INVALID_SECONDS"), true;
    summary = host.stop(static_cast<std::int64_t>(*drain * 1e9));
    say({{"command", verb}, {"summary", summary}});
    return false;
  } else {
    refuse(verb, "UNKNOWN_COMMAND");
  }
  return true;
}

// `--replay --config FILE --journal FILE` (flag pairs in any order after --replay):
// assemble, replay read-only, print the verdict; exit 0 verified, 1 failed, 2 refused.
int replay_main(const std::vector<std::string> &arguments, const char *invoked) {
  std::string config_path, journal_path;
  bool usage = arguments.size() % 2 != 0;
  for (std::size_t i = 0; !usage && i + 1 < arguments.size(); i += 2) {
    if (arguments[i] == "--config" && config_path.empty())
      config_path = arguments[i + 1];
    else if (arguments[i] == "--journal" && journal_path.empty())
      journal_path = arguments[i + 1];
    else
      usage = true;
  }
  if (usage || config_path.empty() || journal_path.empty()) {
    std::cerr << "usage: atlas-engine --replay --config FILE --journal FILE\n";
    return 2;
  }
  auto config = load_engine_config(config_path);
  if (!config) {
    say({{"schema", "atlas-engine-replay/1"},
         {"verified", false},
         {"verdict", "CONFIG"},
         {"detail", config.error().path + ": " + config.error().detail},
         {"journal", {{"path", journal_path}}}});
    return 2;
  }
  const auto verdict = replay_core_journal(config.value(), journal_path, invoked);
  say(verdict.report);
  if (verdict.verified)
    return 0;
  return verdict.replayed ? 1 : 2;
}
} // namespace

int main(int argc, char **argv) {
  std::vector<std::string> arguments(argv + 1, argv + argc);
  if (!arguments.empty() && arguments[0] == "--replay")
    return replay_main({arguments.begin() + 1, arguments.end()}, argv[0]);
  if (arguments.size() == 1 && arguments[0] == "--identity") {
    auto binary = binary_hash(argv[0]);
    if (!binary) {
      std::cerr << "CAPABILITY_UNAVAILABLE: binary identity unmeasurable\n";
      return 2;
    }
    say({{"receiver_binary_sha256", *binary},
         {"receiver_build_sha256", hash_hex(measure_engine_build())}});
    return 0;
  }
  std::string config_path, run_dir, commands_path;
  for (std::size_t i = 0; i + 1 < arguments.size(); i += 2) {
    if (arguments[i] == "--config")
      config_path = arguments[i + 1];
    else if (arguments[i] == "--run-dir")
      run_dir = arguments[i + 1];
    else if (arguments[i] == "--commands")
      commands_path = arguments[i + 1];
    else {
      std::cerr << "unknown argument " << arguments[i] << '\n';
      return 2;
    }
  }
  if (config_path.empty() || run_dir.empty()) {
    std::cerr << "usage: atlas-engine --identity | --config FILE --run-dir DIR [--commands FILE]"
                 " | --replay --config FILE --journal FILE\n";
    return 2;
  }
  auto config = load_engine_config(config_path);
  if (!config) {
    std::cerr << "CONFIG:" << config.error().path << ": " << config.error().detail << '\n';
    return 2;
  }
  EngineHost::Options options;
  options.config = config.value();
  options.run_dir = run_dir;
  // No injected planner: the host builds the configured one ("direct" or "denomination").
  options.invoked = argv[0];
  auto host = EngineHost::create(std::move(options));
  if (!host) {
    std::cerr << host.error() << '\n';
    return 2;
  }
  auto started = host.value()->start();
  if (!started) {
    std::cerr << started.error() << '\n';
    return 2;
  }
  say({{"event", "engine.started"}, {"run_dir", run_dir}});
  std::ifstream file;
  if (!commands_path.empty()) {
    file.open(commands_path);
    if (!file) {
      std::cerr << "cannot open commands " << commands_path << '\n';
      return 2;
    }
  }
  std::istream &in = commands_path.empty() ? std::cin : file;
  SpscLane<std::optional<std::string>> lane(config.value().command_lane);
  std::atomic<bool> stop{false};
  std::thread reader([&] { read_commands(in, lane, stop); });
  json summary;
  bool running = true;
  while (running) {
    auto line = lane.try_pop();
    if (!line) {
      if (!host.value()->turn())
        std::this_thread::sleep_for(std::chrono::microseconds(100));
      continue;
    }
    if (!*line) {
      running = execute(*host.value(), "stop 10", summary);
      break;
    }
    running = execute(*host.value(), **line, summary);
  }
  stop.store(true);
  // A reader blocked on a terminal is detached rather than holding the process open.
  if (commands_path.empty())
    reader.detach();
  else
    reader.join();
  const bool ok = summary.value("core_lifecycle", "") == "SEALED" &&
                  summary["core_journal"].value("ok", false) &&
                  summary["export"].value("ok", false) &&
                  summary["receiver_seal"].value("success", false);
  return ok ? 0 : 1;
}
