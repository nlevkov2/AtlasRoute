#pragma once
// A real exchange on loopback sockets, with a journal, and clients for it.
#include "gateway_client.hpp"
#include "marketlab/live_exchange.hpp"

#include <chrono>
#include <fstream>
#include <thread>

namespace marketlab::test {
namespace asio = boost::asio;
using asio::ip::tcp;

inline const std::filesystem::path kBundle = ATLAS_SOURCE_DIR "/scenarios/shared/bundle.json";
inline std::filesystem::path temp(const std::string &name) {
  return std::filesystem::temp_directory_path() / name;
}

struct Live {
  Exchange exchange;
  InputJournal journal;
  std::unique_ptr<TruthLog> truth;
  asio::io_context io;
  std::chrono::steady_clock::time_point origin = std::chrono::steady_clock::now();
  SegmentServer::Clock clock = [this] {
    return static_cast<SimTime>((std::chrono::steady_clock::now() - origin).count());
  };
  LiveExchange live;
  std::thread thread;
  Packets packets; // everything published; read it after finish()

  Live(const std::filesystem::path &file, Scenario scenario,
       const std::filesystem::path &truth_file = {})
      : exchange(shared(), kBundle, scenario.generator.seed, false, std::move(scenario)),
        journal(file, exchange.identity()),
        truth(truth_file.empty() ? nullptr : std::make_unique<TruthLog>(truth_file)),
        live(io, shared(), exchange, clock, &journal, nullptr, truth.get(), {0, true}) {
    live.tap = [this](const Packets &p) { packets.insert(packets.end(), p.begin(), p.end()); };
    live.start();
    thread = std::thread([this] { io.run(); });
  }
  std::string finish() {
    asio::post(io, [this] { live.seal(2'000'000'000, [this] { io.stop(); }); });
    thread.join();
    journal.finish(exchange.digests());
    return exchange.digests();
  }
};

struct Socket : Client {
  asio::io_context io;
  tcp::socket socket{io};
  std::uint64_t next_beat = 1;
  Socket(Live &live, std::uint32_t endpoint_id) : Client{endpoint_id} {
    socket.connect({asio::ip::make_address("127.0.0.1"), live.live.server(endpoint_id).port()});
    socket.set_option(tcp::no_delay(true));
  }
  void write(const std::vector<std::uint8_t> &b) { asio::write(socket, asio::buffer(b)); }
  std::vector<std::uint8_t> recv() { // answers heartbeats and skips them
    for (;;) {
      std::vector<std::uint8_t> f(4);
      asio::read(socket, asio::buffer(f));
      f.resize(static_cast<std::size_t>(f[0] | f[1] << 8 | f[2] << 16));
      asio::read(socket, asio::buffer(f.data() + 4, f.size() - 4));
      const auto d = decode(f);
      const auto *beat = std::get_if<wire::Heartbeat>(&d.payload);
      if (!beat)
        return f;
      if (!beat->echo_id)
        write(frame(wire::Heartbeat{next_beat++, beat->heartbeat_id}));
    }
  }
  std::vector<std::uint8_t> ask(const wire::NewOrder &o) {
    write(frame(o));
    return recv();
  }
};
} // namespace marketlab::test
