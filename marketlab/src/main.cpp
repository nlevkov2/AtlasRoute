// atlas-marketlab: LAB exchange process. Listens on one TCP port per market segment and runs the
// seeded background market at 1 ms logical steps.
// Usage: atlas-marketlab [--bundle scenarios/shared/bundle.json] [--host 127.0.0.1]
//                        [--equity-port 9101] [--energy-port 9102]
//                        [--md-host 127.0.0.1] [--seed 1] [--no-background]
// Order entry speaks the shared LAB v1 gateway wire (atlas::wire). Market data still uses the
// simulator's interim LMD1 format until it is ported to ALMD.
// Market data (LAB channel, UDP unicast A/B): equity A 9211 / B 9212, energy A 9221 / B 9222.
// Snapshots (TCP, one snapshot per connection): equity 9311, energy 9321.
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/md_transport.hpp"
#include "marketlab/tcp_server.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

using namespace marketlab;
namespace asio = boost::asio;

int main(int argc, char **argv) {
  std::string host = "127.0.0.1", md_host = "127.0.0.1",
              bundle_path = "scenarios/shared/bundle.json";
  unsigned short equity_port = 9101, energy_port = 9102;
  std::uint64_t seed = 1;
  bool background = true;
  for (int i = 1; i < argc; ++i) {
    const bool has_value = i + 1 < argc;
    if (!std::strcmp(argv[i], "--no-background"))
      background = false;
    else if (has_value && !std::strcmp(argv[i], "--host"))
      host = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--bundle"))
      bundle_path = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--md-host"))
      md_host = argv[++i];
    else if (has_value && !std::strcmp(argv[i], "--equity-port"))
      equity_port = static_cast<unsigned short>(std::atoi(argv[++i]));
    else if (has_value && !std::strcmp(argv[i], "--energy-port"))
      energy_port = static_cast<unsigned short>(std::atoi(argv[++i]));
    else if (has_value && !std::strcmp(argv[i], "--seed"))
      seed = std::strtoull(argv[++i], nullptr, 10);
    else {
      std::fprintf(stderr, "unknown or incomplete option %s\n", argv[i]);
      return 2;
    }
  }

  try {
    const auto origin = std::chrono::steady_clock::now();
    auto clock = [origin] {
      return static_cast<SimTime>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - origin)
                                      .count());
    };
    const auto address = asio::ip::make_address(host);

    // Segments are declared before servers so servers are destroyed first.
    const auto bundle = atlas::load_shared_bundle(bundle_path);
    if (!bundle)
      throw std::runtime_error("cannot load " + bundle_path + ": " + bundle.error().code + " " +
                               bundle.error().path);
    const auto &shared = *bundle.value();
    const auto catalog = shared.foundation->catalog;
    const auto &es = instrument(*catalog, "LAB:ES:DEC26");
    const auto &cl1 = instrument(*catalog, "LAB:CL:M01");
    const auto &cl2 = instrument(*catalog, "LAB:CL:M02");
    const auto &cl3 = instrument(*catalog, "LAB:CL:M03");
    const auto &cl12 = instrument(*catalog, "LAB:SP:LAB");
    const std::uint32_t equity_id = es.endpoint.value(), energy_id = cl1.endpoint.value();
    auto equity = std::make_unique<Segment>(gateway_config(shared, equity_id), catalog);
    auto energy = std::make_unique<Segment>(gateway_config(shared, energy_id), catalog);

    asio::io_context io;
    asio::signal_set signals(io, SIGINT, SIGTERM); // before ports open, so no signal is missed
    SegmentServer equity_server(io, {address, equity_port}, equity->gateway, clock);
    SegmentServer energy_server(io, {address, energy_port}, energy->gateway, clock);

    // Market data: one LAB channel per segment (channel ID = segment ID).
    const auto md_address = asio::ip::make_address(md_host);
    auto published = [&](std::uint32_t endpoint, SegmentEngine &engine) {
      std::vector<PublishedInstrument> out;
      for (const auto &spec : catalog->definitions().instruments) {
        if (spec.endpoint.value() != endpoint || !engine.has(local_id(spec.id)))
          continue;
        const std::string name = spec.aliases.front().substr(4, 8); // without "LAB:"
        std::array<char, 8> symbol{};
        std::copy(name.begin(), name.end(), symbol.begin());
        out.push_back({local_id(spec.id), symbol, &engine.book(local_id(spec.id))});
      }
      return out;
    };
    MarketDataPublisher equity_md(static_cast<std::uint16_t>(equity_id), equity_id,
                                  published(equity_id, equity->engine));
    MarketDataPublisher energy_md(static_cast<std::uint16_t>(energy_id), energy_id,
                                  published(energy_id, energy->engine));
    ABFeed equity_feed(io, {{md_address, 9211}}, {{md_address, 9212}}, seed,
                       static_cast<std::uint16_t>(equity_id));
    ABFeed energy_feed(io, {{md_address, 9221}}, {{md_address, 9222}}, seed,
                       static_cast<std::uint16_t>(energy_id));
    SnapshotServer equity_snapshots(io, {address, 9311},
                                    [&] { return equity_md.snapshot(clock()); });
    SnapshotServer energy_snapshots(io, {address, 9321},
                                    [&] { return energy_md.snapshot(clock()); });
    auto publish = [&] {
      const SimTime now = clock();
      equity_feed.send(equity_md.publish(now));
      energy_feed.send(energy_md.publish(now));
    };
    equity_server.on_event(publish);
    energy_server.on_event(publish);

    // Background market anchored at the catalog reference prices. The CL months share the energy
    // group's common shock and the calendar spread follows its legs' factors.
    // Each generator action is one exchange event, published as it commits.
    GeneratorConfig gen_cfg;
    gen_cfg.seed = seed;
    auto outright = [&](const atlas::InstrumentSpec &spec, std::uint32_t group,
                        SegmentEngine &engine) {
      const std::uint32_t id = local_id(spec.id);
      return GeneratorInstrument{
          id, group, reference_price(*catalog, spec), engine.book(id).rules().tick, &engine, {}};
    };
    GeneratorInstrument spread = outright(cl12, 2, energy->engine);
    spread.legs = {{local_id(cl1.id), 1}, {local_id(cl2.id), -1}};
    BackgroundGenerator generator(
        gen_cfg,
        {outright(es, 1, equity->engine), outright(cl1, 2, energy->engine),
         outright(cl2, 2, energy->engine), outright(cl3, 2, energy->engine), spread},
        [&](const GeneratorAction &) { publish(); });

    // Absolute 1 ms deadlines on the wall clock, counted from when the market opens. Late steps
    // still run at their logical time, and their lateness is recorded rather than hidden (spec
    // §9.2).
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

    equity_feed.send(equity_md.definitions(clock()));
    energy_feed.send(energy_md.definitions(clock()));
    equity_server.start();
    energy_server.start();
    equity_snapshots.start();
    energy_snapshots.start();
    if (background) {
      generator.initialize(clock());
      opened = clock();
      pace();
    }

    signals.async_wait([&](auto, int) {
      pacer.cancel();
      equity_snapshots.stop();
      energy_snapshots.stop();
      equity_server.stop();
      energy_server.stop();
    });

    std::printf(
        "atlas-marketlab listening: energy endpoint %u on %s:%u, equity endpoint %u on %s:%u; "
        "shared bundle %s; background %s (seed %llu)\n",
        energy_id, host.c_str(), energy_server.port(), equity_id, host.c_str(),
        equity_server.port(), atlas::hash_hex(shared.root).substr(0, 12).c_str(),
        background ? "on" : "off", static_cast<unsigned long long>(seed));
    std::fflush(stdout);
    io.run();
    std::printf("market data packets: equity A %llu / B %llu, energy A %llu / B %llu\n",
                static_cast<unsigned long long>(equity_feed.stats_a().sent),
                static_cast<unsigned long long>(equity_feed.stats_b().sent),
                static_cast<unsigned long long>(energy_feed.stats_a().sent),
                static_cast<unsigned long long>(energy_feed.stats_b().sent));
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
