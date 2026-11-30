// atlas-marketlab: LAB exchange process. Listens on one TCP port per market segment and runs the
// seeded background market at 1 ms logical steps.
// Usage: atlas-marketlab [--host 127.0.0.1] [--equity-port 9101] [--energy-port 9102]
//                        [--seed 1] [--no-background]
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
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
    std::string host = "127.0.0.1";
    unsigned short equity_port = 9101, energy_port = 9102;
    std::uint64_t seed = 1;
    bool background = true;
    for (int i = 1; i < argc; ++i) {
        const bool has_value = i + 1 < argc;
        if (!std::strcmp(argv[i], "--no-background")) background = false;
        else if (has_value && !std::strcmp(argv[i], "--host")) host = argv[++i];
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

        // Background market: ES 7,000.00 (equity factor group), CL 70.00 (energy group).
        GeneratorConfig gen_cfg;
        gen_cfg.seed = seed;
        BackgroundGenerator generator(
            gen_cfg,
            {{lab::kES, 1, 700'000, 25, &equity->gateway, &equity->books.at(lab::kES),
              [&](const Frames& f) { equity_server.deliver(f); }},
             {lab::kCL, 2, 7'000, 1, &energy->gateway, &energy->books.at(lab::kCL),
              [&](const Frames& f) { energy_server.deliver(f); }}});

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

        equity_server.start();
        energy_server.start();
        if (background) {
            generator.initialize(clock());
            pace();
        }

        signals.async_wait([&](auto, int) {
            pacer.cancel();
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
