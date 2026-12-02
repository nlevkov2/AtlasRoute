// atlas-marketlab: LAB exchange process for the energy and equity endpoints, with a seeded
// background market at 1 ms logical steps. Everything on the wire uses the shared LAB v1 formats.
// Usage: atlas-marketlab [--bundle scenarios/shared/bundle.json] [--port-offset 0] [--seed 1]
//                        [--no-background] [--trace FILE]
// --trace records each order's gateway, matcher and publication stages as an ATJR trace file.
// Addresses, gateway ports and market-data A/B and recovery ports come from the run manifest;
// --port-offset is added to every port so several runs can coexist.
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/md_transport.hpp"
#include "marketlab/stage_trace.hpp"
#include "marketlab/tcp_server.hpp"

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

// One segment with its gateway, market-data channel and recovery service.
// Members are declared in dependency order, so servers are destroyed before what they reference.
struct Endpoint {
  Endpoint(asio::io_context &io, const atlas::SharedContractBundle &shared, std::uint32_t id,
           const std::map<std::string, std::string> &definitions, unsigned short offset,
           std::shared_ptr<FuturesAccount> account, std::uint64_t seed,
           const SegmentServer::Clock &clock)
      : segment(gateway_config(shared, id), shared.foundation->catalog, std::move(account)),
        publisher(make_publisher(shared, id, segment.engine, definitions)) {
    const auto port = [offset](const atlas::EndpointBinding &b) {
      return static_cast<unsigned short>(b.port + offset);
    };
    const auto &gateways = shared.configuration.segments;
    const auto gateway = std::find_if(gateways.begin(), gateways.end(),
                                      [&](const auto &b) { return b.id.value() == id; });
    if (gateway == gateways.end())
      throw std::runtime_error("run manifest has no gateway for the endpoint");
    const auto &channel = channel_binding(shared, id);
    server = std::make_unique<SegmentServer>(
        io, asio::ip::tcp::endpoint(address(*gateway), port(*gateway)), segment.gateway, clock);
    feed = std::make_unique<ABFeed>(io, FeedPath{{address(channel.path_a), port(channel.path_a)}},
                                    FeedPath{{address(channel.path_b), port(channel.path_b)}}, seed,
                                    static_cast<std::uint16_t>(channel.id.value()));
    recovery = std::make_unique<RecoveryServer>(
        io, asio::ip::tcp::endpoint(address(channel.recovery), port(channel.recovery)),
        [this](std::span<const std::uint8_t> request) { return publisher->recover(request); });
    std::printf("endpoint %u: orders TCP %u, market data UDP A %u / B %u, recovery TCP %u\n", id,
                server->port(), port(channel.path_a), port(channel.path_b), recovery->port());
  }
  void publish() { feed->send(publisher->publish()); }

  Segment segment;
  std::unique_ptr<MarketDataPublisher> publisher;
  std::unique_ptr<ABFeed> feed;
  std::unique_ptr<SegmentServer> server;
  std::unique_ptr<RecoveryServer> recovery;
};
} // namespace

int main(int argc, char **argv) {
  std::string bundle_path = "scenarios/shared/bundle.json", trace_path;
  unsigned short offset = 0;
  std::uint64_t seed = 1;
  bool background = true;
  for (int i = 1; i < argc; ++i) {
    const bool has_value = i + 1 < argc;
    if (!std::strcmp(argv[i], "--no-background"))
      background = false;
    else if (has_value && !std::strcmp(argv[i], "--bundle"))
      bundle_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--port-offset"))
      offset = static_cast<unsigned short>(std::atoi(argv[++i]));
    else if (has_value && !std::strcmp(argv[i], "--trace"))
      trace_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--seed"))
      seed = std::strtoull(argv[++i], nullptr, 10);
    else {
      std::fprintf(stderr, "unknown or incomplete option %s\n", argv[i]);
      return 2;
    }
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
    const auto &catalog = *shared.foundation->catalog;
    const auto definitions = load_definitions(std::filesystem::path(bundle_path).parent_path() /
                                                  "foundation" / "catalog.json",
                                              catalog_hash(shared));
    const auto &es = instrument(catalog, "LAB:ES:DEC26");
    const auto &cl1 = instrument(catalog, "LAB:CL:M01");
    const auto &cl2 = instrument(catalog, "LAB:CL:M02");
    const auto &cl3 = instrument(catalog, "LAB:CL:M03");
    const auto &cl12 = instrument(catalog, "LAB:SP:LAB");

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM); // before ports open, so no signal is missed
    const auto account = make_account(shared);
    std::unique_ptr<StageTrace> trace; // outlives the gateways
    if (!trace_path.empty())
      trace = std::make_unique<StageTrace>(trace_path, trace_identity(shared), clock);
    Endpoint energy(io, shared, cl1.endpoint.value(), definitions, offset, account, seed, clock);
    Endpoint equity(io, shared, es.endpoint.value(), definitions, offset, account, seed, clock);
    const auto publish = [&] {
      energy.publish();
      equity.publish();
    };

    // Background market anchored at the catalog reference prices. The CL months share the energy
    // group's common shock and the calendar spread follows its legs' factors.
    // Each generator action is one exchange event, published as it commits.
    const auto participant = [&](const atlas::InstrumentSpec &spec, std::uint32_t group,
                                 SegmentEngine &engine) {
      const std::uint32_t id = local_id(spec.id);
      return GeneratorInstrument{
          id, group, reference_price(catalog, spec), engine.book(id).rules().tick, &engine, {}};
    };
    SegmentEngine &cl = energy.segment.engine;
    GeneratorInstrument spread = participant(cl12, 2, cl);
    spread.legs = {{local_id(cl1.id), 1}, {local_id(cl2.id), -1}};
    GeneratorConfig gen_cfg;
    gen_cfg.seed = seed;
    BackgroundGenerator generator(gen_cfg,
                                  {participant(es, 1, equity.segment.engine),
                                   participant(cl1, 2, cl), participant(cl2, 2, cl),
                                   participant(cl3, 2, cl), spread},
                                  [&](const GeneratorAction &) { publish(); });

    // Absolute 1 ms deadlines on the wall clock, counted from when the market opens. Late steps
    // still run at their logical time, and their lateness is recorded, not hidden (spec §9.2).
    constexpr SimTime kStep = 1'000'000;
    asio::steady_timer pacer(io);
    std::uint64_t steps = 0, late_steps = 0;
    SimTime max_late = 0, opened = 0;
    std::function<void()> pace = [&] {
      pacer.expires_at(origin +
                       std::chrono::nanoseconds(opened + static_cast<SimTime>(steps + 1) * kStep));
      pacer.async_wait([&](boost::system::error_code ec) {
        if (ec)
          return;
        const SimTime now = clock();
        while (opened + static_cast<SimTime>(steps + 1) * kStep <= now) {
          const SimTime due = opened + static_cast<SimTime>(++steps) * kStep;
          generator.step(due);
          if (now - due > kStep)
            ++late_steps;
          max_late = std::max(max_late, now - due);
        }
        pace();
      });
    };

    for (Endpoint *e : {&energy, &equity}) {
      e->feed->send(e->publisher->open());
      e->segment.gateway.trace(trace.get());
      e->server->on_event([e] { // publish first, so the fence names an existing event
        auto &gateway = e->segment.gateway;
        const auto packets = e->publisher->publish();
        gateway.published(atlas::wire::StageCode::m0_value, e->publisher->cut());
        e->feed->send(packets);
        gateway.published(atlas::wire::StageCode::m1_value, e->publisher->cut());
        return gateway.fence(e->publisher->cut());
      });
      e->server->start();
      e->recovery->start();
    }
    if (background) {
      generator.initialize(clock());
      opened = clock();
      pace();
    }
    signals.async_wait([&](auto, int) {
      pacer.cancel();
      for (Endpoint *e : {&energy, &equity}) {
        e->recovery->stop();
        e->server->stop();
      }
      io.stop(); // idle recovery clients must not keep the process alive
    });

    std::printf("atlas-marketlab ready: configuration %s, background %s (seed %llu)\n",
                atlas::hash_hex(config_hash(shared)).substr(0, 12).c_str(),
                background ? "on" : "off", static_cast<unsigned long long>(seed));
    std::fflush(stdout);
    io.run();
    std::printf("market data datagrams per path: energy %llu, equity %llu\n",
                static_cast<unsigned long long>(energy.feed->stats_a().sent),
                static_cast<unsigned long long>(equity.feed->stats_a().sent));
    if (const std::uint64_t lost = trace ? trace->finish() : 0)
      throw std::runtime_error("trace incomplete: " + std::to_string(lost) + " records lost");
    if (background)
      std::printf("background: %llu steps, %llu more than 1 ms late, max lateness %.3f ms\n",
                  static_cast<unsigned long long>(steps),
                  static_cast<unsigned long long>(late_steps), static_cast<double>(max_late) / 1e6);
  } catch (const std::exception &e) {
    std::fprintf(stderr, "atlas-marketlab: %s\n", e.what());
    return 1;
  }
  return 0;
}
