// atlas-marketlab: LAB exchange process. Listens on one TCP port per market segment.
// Usage: atlas-marketlab [--host 127.0.0.1] [--equity-port 9101] [--energy-port 9102]
#include "marketlab/lab_segments.hpp"
#include "marketlab/tcp_server.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using namespace marketlab;
namespace asio = boost::asio;

int main(int argc, char** argv) {
    std::string host = "127.0.0.1";
    unsigned short equity_port = 9101, energy_port = 9102;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--host")) host = argv[i + 1];
        else if (!std::strcmp(argv[i], "--equity-port")) equity_port = static_cast<unsigned short>(std::atoi(argv[i + 1]));
        else if (!std::strcmp(argv[i], "--energy-port")) energy_port = static_cast<unsigned short>(std::atoi(argv[i + 1]));
        else {
            std::fprintf(stderr, "unknown option %s\n", argv[i]);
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
        equity_server.start();
        energy_server.start();

        signals.async_wait([&](auto, int) {
            equity_server.stop();
            energy_server.stop();
        });

        std::printf("atlas-marketlab listening: equity segment %u (ES=%u) on %s:%u, "
                    "energy segment %u (CL=%u) on %s:%u, account %u\n",
                    lab::kEquitySegment, lab::kES, host.c_str(), equity_server.port(),
                    lab::kEnergySegment, lab::kCL, host.c_str(), energy_server.port(),
                    lab::kClientAccount);
        std::fflush(stdout);
        io.run();
    } catch (const std::exception& e) {
        std::fprintf(stderr, "atlas-marketlab: %s\n", e.what());
        return 1;
    }
    return 0;
}
