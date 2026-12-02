// atlas-marketlab: LAB exchange process for the energy and equity endpoints and the fractional
// fund broker, with a seeded background market at 1 ms logical steps. Everything on the wire uses
// the shared LAB v1 formats. Usage: atlas-marketlab [--bundle scenarios/shared/bundle.json]
// [--port-offset 0] [--trace FILE]
//                        [--seed N] [--no-background] [--no-gross-cap] [--scenario FILE] [--journal
//                        FILE]
//        atlas-marketlab --replay FILE [--bundle FILE] [--scenario FILE]
// --trace records each order's gateway, matcher and publication stages as an ATJR trace file.
// The background seed defaults to the manifest's. --no-gross-cap drops the provisional account
// gross exposure cap for this run, to test larger orders; the journal records it.
// --scenario runs a scripted market, which brings its own background settings and seed.
// --journal records every applied input. --replay applies such a file without sockets and fails
// unless the reports and market data are byte-identical to the live run's.
// Addresses, gateway ports and market-data A/B and recovery ports come from the run manifest;
// --port-offset is added to every port so several runs can coexist.
#include "marketlab/exchange.hpp"
#include "marketlab/md_transport.hpp"
#include "marketlab/stage_trace.hpp"
#include "marketlab/tcp_server.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

using namespace marketlab;
namespace asio = boost::asio;

namespace {
asio::ip::address address(const atlas::EndpointBinding &b) {
  return asio::ip::make_address(b.address);
}

std::unique_ptr<SegmentServer> gateway_server(asio::io_context &io, LiveKernel &kernel,
                                              Exchange &exchange, const atlas::EndpointBinding &at,
                                              unsigned short offset,
                                              const SegmentServer::Clock &clock) {
  const std::uint32_t id = at.id.value();
  auto server = std::make_unique<SegmentServer>(
      io, asio::ip::tcp::endpoint(address(at), static_cast<unsigned short>(at.port + offset)),
      exchange.gateway(id), clock);
  server->admit_through([&kernel, id](InputKind kind, auto bytes, auto apply) {
    kernel.admit(kind, id, std::move(bytes), std::move(apply));
  });
  server->on_event([&exchange, id] { return exchange.committed(id); });
  return server;
}

// The sockets of one endpoint: gateway, market-data feed and recovery service.
struct Network {
  Network(asio::io_context &io, LiveKernel &kernel, const atlas::SharedContractBundle &shared,
          Exchange &exchange, std::uint32_t id, unsigned short offset,
          const SegmentServer::Clock &clock) {
    auto &endpoint = exchange.endpoints().at(id);
    const auto port = [offset](const atlas::EndpointBinding &b) {
      return static_cast<unsigned short>(b.port + offset);
    };
    const auto &gateways = shared.configuration.segments;
    const auto gateway = std::find_if(gateways.begin(), gateways.end(),
                                      [&](const auto &b) { return b.id.value() == id; });
    if (gateway == gateways.end())
      throw std::runtime_error("run manifest has no gateway for the endpoint");
    const auto &channel = channel_binding(shared, id);
    server = gateway_server(io, kernel, exchange, *gateway, offset, clock);
    const auto rng = [&](const char *name) {
      const auto &stream = random_stream(shared, name);
      return Rng(stream.seed, stream.stream, channel.id.value());
    };
    feed = std::make_unique<ABFeed>(io, FeedPath{{address(channel.path_a), port(channel.path_a)}},
                                    FeedPath{{address(channel.path_b), port(channel.path_b)}},
                                    rng("a-faults"), rng("b-faults"));
    endpoint.feed = [this](const Packets &packets) { feed->send(packets); };
    recovery = std::make_unique<RecoveryServer>(
        io, asio::ip::tcp::endpoint(address(channel.recovery), port(channel.recovery)),
        [&endpoint](std::span<const std::uint8_t> request) {
          return endpoint.publisher->recover(request);
        });
    std::printf("endpoint %u: orders TCP %u, market data UDP A %u / B %u, recovery TCP %u\n", id,
                server->port(), port(channel.path_a), port(channel.path_b), recovery->port());
  }

  std::unique_ptr<ABFeed> feed;
  std::unique_ptr<SegmentServer> server;
  std::unique_ptr<RecoveryServer> recovery;
};

std::optional<Scenario> scenario(const std::string &path, const atlas::Catalog &catalog) {
  if (path.empty())
    return std::nullopt;
  return load_scenario(path, catalog);
}

void replay(const std::string &journal, const std::string &bundle_path,
            const atlas::SharedContractBundle &shared, const std::string &scenario_path) {
  const auto run = InputJournal::read(journal);
  const auto header = nlohmann::json::parse(run.header);
  Exchange exchange(shared, bundle_path, std::stoull(header.at("seed").get<std::string>()),
                    header.at("background").get<bool>(),
                    scenario(scenario_path, *shared.foundation->catalog),
                    header.at("gross_cap").get<bool>());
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

int main(int argc, char **argv) {
  std::string bundle_path = "scenarios/shared/bundle.json";
  std::string trace_path, scenario_path, journal_path, replay_path;
  unsigned short offset = 0;
  std::optional<std::uint64_t> seed;
  bool background = true, market_flags = false, gross_cap = true;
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
      offset = static_cast<unsigned short>(std::atoi(argv[++i]));
    else if (has_value && !std::strcmp(argv[i], "--trace"))
      trace_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--scenario"))
      scenario_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--journal"))
      journal_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--replay"))
      replay_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--seed")) {
      seed = std::strtoull(argv[++i], nullptr, 10);
      market_flags = true;
    } else {
      std::fprintf(stderr, "unknown or incomplete option %s\n", argv[i]);
      return 2;
    }
  }
  if (market_flags && !scenario_path.empty()) {
    std::fprintf(stderr, "--seed and --no-background come from the scenario file\n");
    return 2;
  }
  if (!replay_path.empty() &&
      (market_flags || !gross_cap || !trace_path.empty() || !journal_path.empty())) {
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

    auto script = scenario(scenario_path, *shared.foundation->catalog);
    if (script)
      seed = script->generator.seed;
    if (!seed)
      seed = random_stream(shared, "background").seed;
    Exchange exchange(shared, bundle_path, *seed, background, std::move(script), gross_cap);
    std::unique_ptr<InputJournal> journal;
    if (!journal_path.empty())
      journal = std::make_unique<InputJournal>(journal_path, exchange.identity());
    std::unique_ptr<StageTrace> trace;
    if (!trace_path.empty())
      trace = std::make_unique<StageTrace>(trace_path, trace_identity(shared), clock);

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM); // before ports open, so no signal is missed
    LiveKernel kernel(io, shared.configuration.run.bytes(), clock, journal.get());
    std::vector<std::unique_ptr<Network>> networks;
    for (auto &[id, endpoint] : exchange.endpoints()) {
      endpoint.segment.gateway.trace(trace.get());
      networks.push_back(
          std::make_unique<Network>(io, kernel, shared, exchange, id, offset, clock));
    }

    auto &broker = exchange.broker();
    broker.gateway.trace(trace.get());
    const auto broker_server =
        gateway_server(io, kernel, exchange, shared.configuration.broker, offset, clock);
    broker.reports = [&](const Frames &frames) { broker_server->push(frames); };
    std::printf("endpoint %u: broker orders TCP %u, fund market data on channel %u\n",
                broker.endpoint, broker_server->port(), broker.channel);

    exchange.start(kernel, clock);
    broker_server->start();
    for (auto &n : networks) {
      n->server->start();
      n->recovery->start();
    }
    signals.async_wait([&](auto, int) {
      kernel.stop();
      broker_server->stop();
      for (auto &n : networks) {
        n->recovery->stop();
        n->server->stop();
      }
      io.stop(); // idle recovery clients must not keep the process alive
    });

    std::printf("atlas-marketlab ready: configuration %s, background %s (seed %llu)%s\n",
                atlas::hash_hex(config_hash(shared)).substr(0, 12).c_str(),
                exchange.background() ? "on" : "off", static_cast<unsigned long long>(*seed),
                gross_cap ? "" : ", account gross cap DISABLED");
    std::fflush(stdout);
    io.run();
    for (std::size_t k = 0; auto &[id, endpoint] : exchange.endpoints())
      std::printf("endpoint %u: %llu market data datagrams per path\n", id,
                  static_cast<unsigned long long>(networks[k++]->feed->stats_a().sent));
    if (journal)
      journal->finish(exchange.digests());
    if (const std::uint64_t lost = trace ? trace->finish() : 0)
      throw std::runtime_error("trace incomplete: " + std::to_string(lost) + " records lost");
    const auto &stats = kernel.stats();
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
