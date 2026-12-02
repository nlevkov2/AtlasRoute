// Real-socket end-to-end checks for SegmentServer on loopback, shared LAB v1 wire. Exit 0 = pass.
// A hang means a missing reply; CTest's timeout fails it.
#include "gateway_client.hpp"
#include "marketlab/tcp_server.hpp"

#include <chrono>
#include <thread>

using namespace marketlab;
using namespace marketlab::test;
namespace asio = boost::asio;
using asio::ip::tcp;
using namespace std::chrono_literals;

namespace {
struct Lab {
  std::unique_ptr<Segment> energy, equity;
  asio::io_context io;
  std::unique_ptr<SegmentServer> energy_server, equity_server;
  std::thread thread;

  explicit Lab(std::uint64_t heartbeat_ns = 1'000'000'000, std::chrono::milliseconds tick = 100ms) {
    auto make = [&](std::uint32_t endpoint) {
      auto config = gateway_config(shared(), endpoint);
      config.limits.heartbeat_interval_ns = heartbeat_ns;
      return segment(endpoint, config);
    };
    energy = make(1);
    equity = make(2);
    rest(*equity, "LAB:ES:DEC26", Side::Sell, 700'000, 5);
    rest(*energy, "LAB:CL:M01", Side::Buy, -500, 5); // negative oil price
    const auto origin = std::chrono::steady_clock::now();
    auto clock = [origin] {
      return static_cast<SimTime>((std::chrono::steady_clock::now() - origin).count());
    };
    const tcp::endpoint any(asio::ip::make_address("127.0.0.1"), 0);
    energy_server = std::make_unique<SegmentServer>(io, any, energy->gateway, clock, tick);
    equity_server = std::make_unique<SegmentServer>(io, any, equity->gateway, clock, tick);
    energy_server->start();
    equity_server->start();
    thread = std::thread([this] { io.run(); });
  }
  ~Lab() {
    asio::post(io, [this] {
      energy_server->stop();
      equity_server->stop();
    });
    thread.join();
  }
};

struct Socket : Client {
  asio::io_context io;
  tcp::socket socket{io};
  Socket(unsigned short port, std::uint32_t endpoint_id) : Client{endpoint_id} {
    socket.connect({asio::ip::make_address("127.0.0.1"), port});
    socket.set_option(tcp::no_delay(true));
  }
  void write(const std::vector<std::uint8_t> &b) { asio::write(socket, asio::buffer(b)); }
  std::vector<std::uint8_t> recv() {
    std::vector<std::uint8_t> f(4);
    asio::read(socket, asio::buffer(f));
    f.resize(static_cast<std::size_t>(f[0] | f[1] << 8 | f[2] << 16));
    asio::read(socket, asio::buffer(f.data() + 4, f.size() - 4));
    return f;
  }
  void login(std::uint64_t epoch = 0) {
    write(connect(epoch));
    body<wire::SessionReady>(recv());
  }
  bool closed_by_peer() {
    std::array<std::uint8_t, 256> sink;
    boost::system::error_code ec;
    while (!ec)
      socket.read_some(asio::buffer(sink), ec);
    return ec == asio::error::eof || ec == asio::error::connection_reset;
  }
};

void orders_on_both_segments_and_reassembly() {
  Lab lab;
  Socket es(lab.equity_server->port(), 2), cl(lab.energy_server->port(), 1);
  es.login();
  cl.login();
  const auto f = es.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 2));
  es.write({f.begin(), f.begin() + 3}); // split inside the length prefix and the body
  std::this_thread::sleep_for(20ms);
  es.write({f.begin() + 3, f.begin() + 50});
  std::this_thread::sleep_for(20ms);
  es.write({f.begin() + 50, f.end()});
  assert(body<wire::OrderReport>(es.recv()).child_id == id(1));
  assert(group(es.recv()).target_quantity == 2);
  assert(body<wire::OrderReport>(es.recv()).state.lifecycle == 3);

  auto two = cl.frame(order(2, "LAB:CL:M01", Side::Sell, -500, 1));
  const auto status = cl.frame(wire::OrderStatus{id(9), id(77)});
  two.insert(two.end(), status.begin(), status.end());
  cl.write(two); // two frames in one write
  cl.recv();
  assert(group(cl.recv()).target_price == atlas::Rational::make(-5).value());
  cl.recv();
  assert(reason(cl.recv()) == code(wire::ReasonCode::unknown_child_value));
}

void bad_peers_are_closed() {
  Lab lab;
  Socket short_frame(lab.equity_server->port(), 2);
  short_frame.write({10, 0, 0, 0, 1, 0});
  assert(short_frame.closed_by_peer());
  Socket wrong(lab.equity_server->port(), 1); // connects to equity claiming the energy endpoint
  wrong.write(wrong.connect());
  assert(reason(wrong.recv()) ==
         code(wire::ReasonCode::wrong_segment_value)); // reason arrives first
  assert(wrong.closed_by_peer());
}

void one_client_then_resume_and_replay() {
  Lab lab;
  std::vector<std::uint8_t> report;
  std::uint64_t next;
  {
    Socket a(lab.equity_server->port(), 2);
    a.login();
    a.write(a.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)));
    report = a.recv();
    a.recv();
    a.recv();
    Socket b(lab.equity_server->port(), 2);
    assert(b.closed_by_peer());
    next = a.seq;
  }
  std::this_thread::sleep_for(50ms);
  Socket c(lab.equity_server->port(), 2);
  c.seq = next;
  c.login(1);
  c.write(c.frame(wire::ReplayReports{id(7), 1, 3, 10}));
  const auto batch = body<wire::ReplayBatch>(c.recv());
  assert(batch.records.value.size() == 3);
  assert(std::equal(report.begin() + 44, report.end(), batch.records.value[0].body.value.begin()));
}

void silent_client_is_disconnected() {
  Lab lab(200'000'000, 20ms);
  Socket c(lab.equity_server->port(), 2);
  c.login();
  const auto start = std::chrono::steady_clock::now();
  body<wire::Heartbeat>(c.recv());
  assert(c.closed_by_peer());
  const auto after = std::chrono::steady_clock::now() - start;
  assert(after >= 500ms && after < 2s);
}
} // namespace

int main() {
  orders_on_both_segments_and_reassembly();
  bad_peers_are_closed();
  one_client_then_resume_and_replay();
  silent_client_is_disconnected();
  std::puts("tcp_server_test: all passed");
}
