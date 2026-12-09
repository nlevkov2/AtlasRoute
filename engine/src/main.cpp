// atlas-engine: command-line host for the AtlasRoute engine demo.
//
// Usage
//   atlas-engine --identity
//       Print this binary's measured identity (binary and build SHA-256) as JSON, for
//       binding the receiver companion to the executing engine.
//   atlas-engine --config FILE --run-dir DIR [--commands FILE]
//       Assemble the engine (see host.hpp), start it and execute commands read from FILE
//       (or standard input), one per line. Every command prints exactly one JSON line on
//       standard output. Blank lines and lines starting with '#' are ignored.
//
// Commands
//   connect                                   enqueue gateway connects for every session
//   wait-ready TIMEOUT_S                      wait until every readiness gate held
//   submit INSTR BUY|SELL INSTRUMENT QTY [immediate|twap|vwap] [DURATION_S] [GUARD]
//   cancel INSTR
//   wait-terminal INSTR TIMEOUT_S             wait until the parent is terminal
//   status                                    full projection and gates
//   sleep SECONDS                             keep the engine running
//   stop [DRAIN_S]                            bounded shutdown, artifacts written, exit
//   End of input without `stop` performs `stop 10`.
//
// Threads: the main thread is the core thread; a reader thread feeds command lines into a
// bounded SPSC lane so that waiting for input never stalls the engine. Exit status is 0
// when the stop sealed the run and every artifact writer succeeded, 1 otherwise, 2 for
// configuration/startup refusals.
#include <atlas/engine/host.hpp>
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

// Execute one command line; returns false when the engine stopped.
bool execute(EngineHost &host, const std::string &line, json &summary) {
  std::istringstream words(line);
  std::string verb;
  words >> verb;
  if (verb.empty() || verb[0] == '#')
    return true;
  if (verb == "connect") {
    say({{"command", verb}, {"ok", host.connect()}});
  } else if (verb == "wait-ready") {
    double timeout = 30;
    words >> timeout;
    const bool ok = run_until(host, timeout, [&] { return host.trading_ready(); });
    say({{"command", verb}, {"ok", ok}, {"gates", host.gates()}});
  } else if (verb == "submit") {
    SubmitCommand command;
    std::string side, algorithm = "immediate";
    double duration = 4;
    words >> command.instruction >> side >> command.instrument >> command.quantity;
    if (words >> algorithm)
      words >> duration;
    std::string guard;
    if (words >> guard)
      command.price_guard = guard;
    command.side = side == "SELL" ? Side::sell : Side::buy;
    command.algorithm = algorithm == "twap"   ? contracts::ScheduleAlgorithm::twap
                        : algorithm == "vwap" ? contracts::ScheduleAlgorithm::static_vwap
                                              : contracts::ScheduleAlgorithm::immediate;
    command.duration_ns = static_cast<std::int64_t>(duration * 1e9);
    command.deadline_ns = std::max<std::int64_t>(command.duration_ns * 2, 60'000'000'000);
    if (side != "BUY" && side != "SELL") {
      say({{"command", verb}, {"ok", false}, {"code", "INVALID_SIDE"}});
      return true;
    }
    auto reply = host.submit(command);
    say({{"command", verb}, {"ok", reply.ok}, {"code", reply.code}, {"detail", reply.detail}});
  } else if (verb == "cancel") {
    std::string instruction;
    words >> instruction;
    auto reply = host.cancel(instruction);
    say({{"command", verb}, {"ok", reply.ok}, {"code", reply.code}});
  } else if (verb == "wait-terminal") {
    std::string instruction;
    double timeout = 30;
    words >> instruction >> timeout;
    const bool ok =
        run_until(host, timeout, [&] { return host.terminal_outcome(instruction).has_value(); });
    say({{"command", verb},
         {"ok", ok},
         {"instruction", instruction},
         {"outcome", host.terminal_outcome(instruction).value_or("")}});
  } else if (verb == "status") {
    say({{"command", verb}, {"status", host.status()}});
  } else if (verb == "sleep") {
    double seconds = 1;
    words >> seconds;
    run_until(host, seconds, {});
    say({{"command", verb}, {"ok", true}});
  } else if (verb == "stop") {
    double drain = 10;
    words >> drain;
    summary = host.stop(static_cast<std::int64_t>(drain * 1e9));
    say({{"command", verb}, {"summary", summary}});
    return false;
  } else {
    say({{"command", verb}, {"ok", false}, {"code", "UNKNOWN_COMMAND"}});
  }
  return true;
}
} // namespace

int main(int argc, char **argv) {
  std::vector<std::string> arguments(argv + 1, argv + argc);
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
    std::cerr << "usage: atlas-engine --identity | --config FILE --run-dir DIR [--commands FILE]\n";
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
