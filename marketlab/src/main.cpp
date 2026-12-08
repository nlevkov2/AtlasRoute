// atlas-marketlab: LAB exchange process. Listens on one TCP port per market segment and runs the
// seeded background market at 1 ms logical steps.
// Usage: atlas-marketlab [--host 127.0.0.1] [--equity-port 9101] [--energy-port 9102]
//                        [--md-host 127.0.0.1] [--seed 1] [--no-background]
// Market data (LAB channel, UDP unicast A/B): equity A 9211 / B 9212, energy A 9221 / B 9222.
// Snapshots (TCP, one snapshot per connection): equity 9311, energy 9321.
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/md_transport.hpp"
#include "marketlab/tcp_server.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>

using namespace marketlab;
namespace asio = boost::asio;

int main(int argc, char** argv) {
    std::string host = "127.0.0.1", md_host = "127.0.0.1";
    unsigned short equity_port = 9101, energy_port = 9102;
    std::uint64_t seed = 1;
    bool background = true;
    for (int i = 1; i < argc; ++i) {
        const bool has_value = i + 1 < argc;
        if (!std::strcmp(argv[i], "--no-background")) background = false;
        else if (has_value && !std::strcmp(argv[i], "--host")) host = argv[++i];
        else if (has_value && !std::strcmp(argv[i], "--md-host")) md_host = argv[++i];
        else if (has_value && !std::strcmp(argv[i], "--equity-port")) equity_port = static_cast<unsigned short>(std::atoi(argv[++i]));
        else if (has_value && !std::strcmp(argv[i], "--energy-port")) energy_port = static_cast<unsigned short>(std::atoi(argv[++i]));
        else if (has_value && !std::strcmp(argv[i], "--seed")) seed = std::strtoull(argv[++i], nullptr, 10);
        else {
            std::fprintf(stderr, "unknown or incomplete option %s\n", argv[i]);
            return 2;
        }
    }

    try {
        const auto origin = std::chrono::steady_clock::now();
        auto clock = [origin] {
            return static_cast<SimTime>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - origin).count());
        };
        const auto address = asio::ip::make_address(host);

        // Segments are declared before servers so servers are destroyed first.
        auto equity = make_lab_segment(lab::kEquitySegment, lab::kDefaultRunId);
        auto energy = make_lab_segment(lab::kEnergySegment, lab::kDefaultRunId);

        asio::io_context io;
        asio::signal_set signals(io, SIGINT, SIGTERM);  // before ports open, so no signal is missed
        SegmentServer equity_server(io, {address, equity_port}, equity->gateway, clock);
        SegmentServer energy_server(io, {address, energy_port}, energy->gateway, clock);

        // Market data: one LAB channel per segment (channel ID = segment ID).
        const auto md_address = asio::ip::make_address(md_host);
        OrderBook& es = equity->engine.book(lab::kES);
        auto cl = [&](std::uint32_t id) { return &energy->engine.book(id); };
        MarketDataPublisher equity_md(lab::kEquitySegment, lab::kEquitySegment, {{lab::kES, {'E', 'S'}, &es}});
        MarketDataPublisher energy_md(lab::kEnergySegment, lab::kEnergySegment,
                                      {{lab::kCL, {'C', 'L', '1'}, cl(lab::kCL)},
                                       {lab::kCL2, {'C', 'L', '2'}, cl(lab::kCL2)},
                                       {lab::kCL3, {'C', 'L', '3'}, cl(lab::kCL3)},
                                       {lab::kCL12, {'C', 'L', '1', '-', '2'}, cl(lab::kCL12)},
                                       {lab::kCL23, {'C', 'L', '2', '-', '3'}, cl(lab::kCL23)}});
        ABFeed equity_feed(io, {{md_address, 9211}}, {{md_address, 9212}}, seed, lab::kEquitySegment);
        ABFeed energy_feed(io, {{md_address, 9221}}, {{md_address, 9222}}, seed, lab::kEnergySegment);
        SnapshotServer equity_snapshots(io, {address, 9311}, [&] { return equity_md.snapshot(clock()); });
        SnapshotServer energy_snapshots(io, {address, 9321}, [&] { return energy_md.snapshot(clock()); });
        auto publish = [&] {
            const SimTime now = clock();
            equity_feed.send(equity_md.publish(now));
            energy_feed.send(energy_md.publish(now));
        };
        equity_server.on_event(publish);
        energy_server.on_event(publish);

        // Background market: ES 7,000.00 (equity factor group); CL months 70/71/72 share the energy
        // group's common shock, and the calendar spreads follow their legs' factors.
        // Each generator action is one exchange event, published as it commits.
        GeneratorConfig gen_cfg;
        gen_cfg.seed = seed;
        auto to_equity = [&](const Frames& f) { equity_server.deliver(f); };
        auto to_energy = [&](const Frames& f) { energy_server.deliver(f); };
        SegmentGateway* eg = &energy->gateway;
        SegmentEngine* ee = &energy->engine;
        BackgroundGenerator generator(
            gen_cfg,
            {{lab::kES, 1, 700'000, 25, &equity->gateway, &equity->engine, to_equity},
             {lab::kCL, 2, 7'000, 1, eg, ee, to_energy},
             {lab::kCL2, 2, 7'100, 1, eg, ee, to_energy},
             {lab::kCL3, 2, 7'200, 1, eg, ee, to_energy},
             {lab::kCL12, 2, 0, 1, eg, ee, to_energy, {{lab::kCL, 1}, {lab::kCL2, -1}}},
             {lab::kCL23, 2, 0, 1, eg, ee, to_energy, {{lab::kCL2, 1}, {lab::kCL3, -1}}}},
            [&](const GeneratorAction&) { publish(); });

        // Absolute 1 ms deadlines on the wall clock. Late steps still run at their logical time,
        // and their lateness is recorded rather than hidden (spec §9.2).
        constexpr SimTime kStep = 1'000'000;
        asio::steady_timer pacer(io);
        std::uint64_t steps = 0, late_steps = 0;
        SimTime max_late = 0;
        std::function<void()> pace = [&] {
            pacer.expires_at(origin + std::chrono::nanoseconds((steps + 1) * kStep));
            pacer.async_wait([&](boost::system::error_code ec) {
                if (ec) return;
                const SimTime now = clock();
                while (static_cast<SimTime>(steps + 1) * kStep <= now) {
                    const SimTime due = static_cast<SimTime>(++steps) * kStep;
                    generator.step(due);
                    if (now - due > kStep) ++late_steps;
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
            pace();
        }

        signals.async_wait([&](auto, int) {
            pacer.cancel();
            equity_snapshots.stop();
            energy_snapshots.stop();
            equity_server.stop();
            energy_server.stop();
        });

        std::printf("atlas-marketlab listening: equity segment %u (ES=%u) on %s:%u, "
                    "energy segment %u (CL=%u) on %s:%u, account %u; background %s (seed %llu)\n",
                    lab::kEquitySegment, lab::kES, host.c_str(), equity_server.port(),
                    lab::kEnergySegment, lab::kCL, host.c_str(), energy_server.port(),
                    lab::kClientAccount, background ? "on" : "off",
                    static_cast<unsigned long long>(seed));
        std::fflush(stdout);
        io.run();
        std::printf("market data packets: equity A %llu / B %llu, energy A %llu / B %llu\n",
                    static_cast<unsigned long long>(equity_feed.stats_a().sent),
                    static_cast<unsigned long long>(equity_feed.stats_b().sent),
                    static_cast<unsigned long long>(energy_feed.stats_a().sent),
                    static_cast<unsigned long long>(energy_feed.stats_b().sent));
        if (background)
            std::printf("background: %llu steps, %llu more than 1 ms late, max lateness %.3f ms\n",
                        static_cast<unsigned long long>(steps), static_cast<unsigned long long>(late_steps),
                        static_cast<double>(max_late) / 1e6);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "atlas-marketlab: %s\n", e.what());
        return 1;
    }
    return 0;
}
