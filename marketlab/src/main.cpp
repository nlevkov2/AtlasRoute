// atlas-marketlab: LAB exchange process for the energy, equity and rates endpoints and the
// fractional fund broker, with a seeded background market at 1 ms logical steps. Everything on the
// LAB wire retains version 1; selected audited native streams use the pinned SBE
// subset. Publisher capability is owned by this binary, separately from the
// unimplemented engine native decoder. Usage: atlas-marketlab [--bundle
// scenarios/shared/bundle.json]
// [--port-offset 0] [--trace FILE]
//                        [--seed N] [--no-background] [--no-gross-cap] [--scenario FILE] [--journal
//                        FILE]
//                        [--truth FILE] [--result FILE]
//        atlas-marketlab --virtual MS [--bundle FILE] [--scenario FILE] [--seed N] [--journal FILE]
//                        [--truth FILE]
//        atlas-marketlab --replay FILE [--bundle FILE] [--scenario FILE]
// --trace records each order's gateway, matcher and publication stages as an ATJR trace file.
// The background seed defaults to the manifest's. --no-gross-cap drops the provisional account
// gross exposure cap for this run, to test larger orders; the journal records it.
// --scenario runs a scripted market, which brings its own background settings and seed.
// --journal records every applied input. --replay applies such a file without sockets and fails
// unless the reports and market data are byte-identical to the live run's.
// --virtual runs the market for that many simulated milliseconds without sockets or waiting.
// SIGINT or SIGTERM seals the run: no new orders, working orders end, reports drain. --truth writes
// hidden simulator truth, never to be shown to the engine. --result writes the shared RunResult
// with every artifact's hash, after all of them are complete. Addresses, gateway ports and
// market-data A/B and recovery ports come from the run manifest;
// --port-offset is added to every port so several runs can coexist.
#include "marketlab/live_exchange.hpp"
#include "marketlab/virtual_run.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <string>

using namespace marketlab;
namespace asio = boost::asio;

namespace {
// Parse unsigned CLI values without truncation, signed wrap or trailing garbage.
std::uint64_t cli_number(const char *text, std::uint64_t maximum) {
  std::uint64_t value = 0;
  const auto end = text + std::strlen(text);
  const auto parsed = std::from_chars(text, end, value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || value > maximum)
    throw std::invalid_argument("CLI_BOUND: invalid unsigned option value");
  return value;
}

// Select explicit v1 compatibility or exact manifest-bound v2 scenario admission.
std::optional<Scenario> scenario(const std::string &path, const atlas::SharedContractBundle &shared,
                                 const std::filesystem::path &bundle_path, bool live_transport) {
  if (shared.configuration.v2) {
    auto selected = std::find_if(shared.artifacts.begin(), shared.artifacts.end(),
                                 [](const auto &a) { return a.role == "SCENARIO"; });
    if (selected == shared.artifacts.end())
      throw std::invalid_argument("MISSING_ARTIFACT: SCENARIO");
    return load_shared_scenario(path.empty() ? bundle_path.parent_path() / selected->path
                                             : std::filesystem::path(path),
                                shared, live_transport);
  }
  if (path.empty())
    return std::nullopt;
  return load_scenario(path, *shared.foundation->catalog);
}

// Replay original owner-ordered inputs only after exact run/scenario identity validation.
void replay(const std::string &journal, const std::string &bundle_path,
            const atlas::SharedContractBundle &shared, const std::string &scenario_path) {
  const auto run = InputJournal::read(journal);
  const auto header = nlohmann::json::parse(run.header);
  const auto compiled = publisher_capabilities();
  Exchange exchange(shared, bundle_path, std::stoull(header.at("seed").get<std::string>()),
                    header.at("background").get<bool>(),
                    // Replay validates retained live fault metadata, then applies
                    // recorded owner inputs without constructing transport sockets.
                    scenario(scenario_path, shared, bundle_path, true),
                    header.at("gross_cap").get<bool>(), &compiled);
  if (exchange.identity() != run.header)
    throw std::runtime_error("the journal belongs to another configuration, catalog or scenario");
  for (const auto &entry : run.entries)
    exchange.replay(entry);
  if (exchange.digests() != run.footer)
    throw std::runtime_error("replay differs from the live run: " + exchange.digests());
  std::printf("replayed %zu inputs, output identical: %s\n", run.entries.size(),
              run.footer.c_str());
}
} // namespace

// Parse startup options and validate immutable run/scenario bindings before opening sockets.
int main(int argc, char **argv) {
  std::string bundle_path = "scenarios/shared/bundle.json";
  std::string trace_path, scenario_path, journal_path, replay_path, truth_path, result_path;
  unsigned short offset = 0;
  std::optional<std::uint64_t> seed;
  SimTime virtual_time = 0;
  bool background = true, market_flags = false, gross_cap = true;
  try {
    for (int i = 1; i < argc; ++i) {
      const bool has_value = i + 1 < argc;
      if (!std::strcmp(argv[i], "--no-background")) {
        background = false;
        market_flags = true;
      } else if (!std::strcmp(argv[i], "--no-gross-cap"))
        gross_cap = false;
      else if (has_value && !std::strcmp(argv[i], "--bundle"))
        bundle_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--port-offset"))
        offset = static_cast<unsigned short>(cli_number(argv[++i], 65535));
      else if (has_value && !std::strcmp(argv[i], "--trace"))
        trace_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--scenario"))
        scenario_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--journal"))
        journal_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--virtual")) {
        virtual_time = static_cast<SimTime>(cli_number(argv[++i], 86400000)) * 1'000'000;
        if (virtual_time == 0)
          throw std::invalid_argument("CLI_BOUND: --virtual requires positive milliseconds");
      } else if (has_value && !std::strcmp(argv[i], "--truth"))
        truth_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--result"))
        result_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--replay"))
        replay_path = argv[++i];
      else if (has_value && !std::strcmp(argv[i], "--seed")) {
        seed = cli_number(argv[++i], std::numeric_limits<std::uint64_t>::max());
        market_flags = true;
      } else {
        std::fprintf(stderr, "unknown or incomplete option %s\n", argv[i]);
        return 2;
      }
    }
  } catch (const std::exception &e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 2;
  }
  if (market_flags && !scenario_path.empty()) {
    std::fprintf(stderr, "--seed and --no-background come from the scenario file\n");
    return 2;
  }
  if (virtual_time != 0 && (virtual_time < 0 || !replay_path.empty() || !trace_path.empty() ||
                            !result_path.empty() || offset != 0)) {
    std::fprintf(stderr, "--virtual takes a positive time in ms and no sockets, trace or result\n");
    return 2;
  }
  if (!replay_path.empty() &&
      (market_flags || !gross_cap || !trace_path.empty() || !journal_path.empty() ||
       !truth_path.empty() || !result_path.empty())) {
    std::fprintf(stderr, "--replay takes only --bundle and --scenario\n");
    return 2;
  }

  try {
    const auto origin = std::chrono::steady_clock::now();
    const SegmentServer::Clock clock = [origin] {
      return static_cast<SimTime>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - origin)
                                      .count());
    };
    const auto bundle = atlas::load_shared_bundle(bundle_path);
    if (!bundle)
      throw std::runtime_error("cannot load " + bundle_path + ": " + bundle.error().code + " " +
                               bundle.error().path);
    const auto &shared = *bundle.value();
    if (!replay_path.empty()) {
      replay(replay_path, bundle_path, shared, scenario_path);
      return 0;
    }

    if (shared.configuration.v2 && (market_flags || !gross_cap))
      throw std::invalid_argument("CONFIGURATION_BINDING: v2 seed/background settings come from "
                                  "the bound manifest/scenario");
    auto script = scenario(scenario_path, shared, bundle_path, virtual_time == 0);
    if (script)
      seed = script->generator.seed;
    if (!seed)
      seed = random_stream(shared, "background").seed;
    const auto compiled = publisher_capabilities();
    Exchange exchange(shared, bundle_path, *seed, background, std::move(script), gross_cap,
                      &compiled);
    std::unique_ptr<InputJournal> journal;
    if (!journal_path.empty())
      journal = std::make_unique<InputJournal>(journal_path, exchange.identity());
    std::unique_ptr<StageTrace> trace;
    if (!trace_path.empty())
      trace = std::make_unique<StageTrace>(trace_path, trace_identity(shared), clock);

    std::unique_ptr<TruthLog> truth;
    if (!truth_path.empty())
      truth = std::make_unique<TruthLog>(truth_path);

    if (virtual_time > 0) {
      if (truth)
        exchange.truth([&](const std::string &line) { truth->write(line); });
      const std::uint64_t applied =
          run_virtual(exchange, shared.configuration.run.bytes(), virtual_time, {}, journal.get());
      if (journal)
        journal->finish(exchange.digests());
      if (truth)
        truth->finish();
      std::printf("virtual run: %lld ms, %llu inputs, %s\n",
                  static_cast<long long>(virtual_time / 1'000'000),
                  static_cast<unsigned long long>(applied), exchange.digests().c_str());
      return 0;
    }

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM); // before ports open, so no signal is missed
    LiveExchange live(io, shared, exchange, clock, journal.get(), trace.get(), truth.get(),
                      {offset, false});
    for (const auto &[id, endpoint] : exchange.endpoints()) {
      const auto &channel = channel_binding(shared, id);
      std::printf("endpoint %u: orders TCP %u, market data UDP A %u / B %u, recovery TCP %u\n", id,
                  live.server(id).port(), channel.path_a.port + offset,
                  channel.path_b.port + offset, live.recovery(channel.id.value()).port());
    }
    const auto &broker = exchange.broker();
    std::printf("endpoint %u: broker orders TCP %u, fund market data on channel %u\n",
                broker.endpoint, live.server(broker.endpoint).port(), broker.channel);
    std::printf("public: WebSocket %u, REST %u, %s\n", live.public_feeds().websocket_port(),
                live.public_feeds().rest_port(),
                exchange.feeds().conflated ? "conflated" : "precise");
    live.start();
    // The first signal seals the run, a second one closes it at once.
    const std::function<void()> wait = [&] {
      signals.async_wait([&](boost::system::error_code ec, int) {
        if (ec)
          return;
        live.seal(2'000'000'000, [&] { io.stop(); }); // idle clients must not keep us alive
        wait();
      });
    };
    wait();

    std::printf("atlas-marketlab ready: configuration %s, background %s (seed %llu)%s\n",
                atlas::hash_hex(config_hash(shared)).substr(0, 12).c_str(),
                exchange.background() ? "on" : "off", static_cast<unsigned long long>(*seed),
                gross_cap ? "" : ", account gross cap DISABLED");
    std::fflush(stdout);
    io.run();
    for (const auto &[id, endpoint] : exchange.endpoints())
      std::printf("endpoint %u: %llu market data datagrams on path A\n", id,
                  static_cast<unsigned long long>(
                      live.feed(channel_binding(shared, id).id.value()).stats_a().sent));
    std::vector<RunArtifact> artifacts;
    if (journal) {
      journal->finish(exchange.digests());
      artifacts.push_back({"JOURNAL", journal_path});
    }
    if (const std::uint64_t lost = trace ? trace->finish() : 0)
      throw std::runtime_error("trace incomplete: " + std::to_string(lost) + " records lost");
    if (trace)
      artifacts.push_back({"TRACE", trace_path});
    if (truth) {
      truth->finish();
      artifacts.push_back({"TRUTH", truth_path});
    }
    if (!result_path.empty()) { // last, so its presence means every artifact is complete
      std::ofstream out(result_path, std::ios::binary);
      out << live.result(artifacts, trace != nullptr);
      if (!out.flush())
        throw std::runtime_error("cannot write run result " + result_path);
    }
    const auto &stats = live.kernel().stats();
    std::printf("timers: %llu run, %llu more than 1 ms late, max lateness %.3f ms\n",
                static_cast<unsigned long long>(stats.timers),
                static_cast<unsigned long long>(stats.late),
                static_cast<double>(stats.max_late) / 1e6);
  } catch (const std::exception &e) {
    std::fprintf(stderr, "atlas-marketlab: %s\n", e.what());
    return 1;
  }
  return 0;
}
