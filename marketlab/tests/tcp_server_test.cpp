// Real-socket end-to-end checks for SegmentServer on loopback. Exit 0 = pass.
// A hang means a missing reply; CTest's timeout fails it.
#undef NDEBUG
#include "marketlab/lab_segments.hpp"
#include "marketlab/tcp_server.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>

using namespace marketlab;
using namespace marketlab::wire;
namespace asio = boost::asio;
using asio::ip::tcp;
using namespace std::chrono_literals;

namespace {

Id128 cid(std::uint8_t n) { Id128 id{}; id[0] = n; return id; }

// The exchange: two segments and their servers on one io thread, like atlas-marketlab.
struct Lab {
    std::unique_ptr<Segment> equity, energy;
    asio::io_context io;
    std::unique_ptr<SegmentServer> equity_server, energy_server;
    std::thread thread;

    explicit Lab(GatewayConfig base = {}, std::chrono::milliseconds tick = 100ms) {
        equity = make_lab_segment(lab::kEquitySegment, lab::kDefaultRunId, base);
        energy = make_lab_segment(lab::kEnergySegment, lab::kDefaultRunId, base);
        const auto origin = std::chrono::steady_clock::now();
        auto clock = [origin] {
            return static_cast<SimTime>((std::chrono::steady_clock::now() - origin).count());
        };
        const tcp::endpoint any(asio::ip::make_address("127.0.0.1"), 0);
        equity_server = std::make_unique<SegmentServer>(io, any, equity->gateway, clock, tick);
        energy_server = std::make_unique<SegmentServer>(io, any, energy->gateway, clock, tick);
        equity_server->start();
        energy_server->start();
        thread = std::thread([this] { io.run(); });
    }
    ~Lab() {
        asio::post(io, [this] { equity_server->stop(); energy_server->stop(); });
        thread.join();
    }
    template <class F> void on_io(F f) { asio::post(io, std::move(f)); }
};

struct Client {
    asio::io_context io;
    tcp::socket socket{io};
    std::uint32_t segment;
    std::uint64_t seq = 1;

    Client(unsigned short port, std::uint32_t segment_id) : segment(segment_id) {
        socket.connect({asio::ip::make_address("127.0.0.1"), port});
        socket.set_option(tcp::no_delay(true));
    }
    std::vector<std::uint8_t> frame(Body b, bool sequenced = true) {
        return encode({Header{lab::kDefaultRunId, 1, sequenced ? seq++ : 0, segment}, std::move(b)});
    }
    void write(const std::vector<std::uint8_t>& bytes) { asio::write(socket, asio::buffer(bytes)); }
    void send(Body b, bool sequenced = true) { write(frame(std::move(b), sequenced)); }

    Message recv() {
        std::vector<std::uint8_t> f(4);
        asio::read(socket, asio::buffer(f));
        f.resize(*peek_length(f));
        asio::read(socket, asio::buffer(f.data() + 4, f.size() - 4));
        const auto d = decode(f);
        assert(d.error == DecodeError::None);
        return d.message;
    }
    template <class T> T recv_as() { return std::get<T>(recv().body); }

    bool closed_by_peer() {
        std::uint8_t b;
        boost::system::error_code ec;
        socket.read_some(asio::buffer(&b, 1), ec);
        return ec == asio::error::eof || ec == asio::error::connection_reset;
    }

    void login() {
        send(Connect{lab::kClientAccount}, false);
        assert(recv().header.sequence == 0);
    }
};

void orders_on_both_segments() {
    Lab lab;
    Client es(lab.equity_server->port(), lab::kEquitySegment);
    Client cl(lab.energy_server->port(), lab::kEnergySegment);
    es.login();
    cl.login();

    es.send(NewOrder{cid(1), lab::kES, Side::Buy, Tif::Day, 700'000, 2});  // 7,000.00
    auto n = es.recv_as<ExecutionReport>();
    assert(n.exec_type == ExecType::New && n.leaves_qty == 2);

    es.send(NewOrder{cid(2), lab::kCL, Side::Buy, Tif::Day, 7'000, 1});
    assert(es.recv_as<Reject>().code == RejectCode::WrongSegment);  // CL lives on energy

    cl.send(NewOrder{cid(3), lab::kCL, Side::Sell, Tif::Day, -500, 3});  // negative oil price
    assert(cl.recv_as<ExecutionReport>().exec_type == ExecType::New);

    // Background aggressor on the io thread; its fill reaches the client through deliver().
    lab.on_io([&] {
        lab.equity_server->deliver(lab.equity->gateway.submit_background(
            lab::kES, {99, Side::Sell, 700'000, 1, Tif::Ioc}, 0).reports);
    });
    const auto t = es.recv_as<ExecutionReport>();
    assert(t.exec_type == ExecType::Trade && t.client_order_id == cid(1) && t.last_qty == 1 && t.leaves_qty == 1);
}

void stream_reassembly() {
    Lab lab;
    Client c(lab.equity_server->port(), lab::kEquitySegment);
    c.login();
    const auto f = c.frame(NewOrder{cid(1), lab::kES, Side::Buy, Tif::Day, 700'000, 1});
    c.write({f.begin(), f.begin() + 3});  // not even a full length prefix
    std::this_thread::sleep_for(20ms);
    c.write({f.begin() + 3, f.begin() + 30});
    std::this_thread::sleep_for(20ms);
    c.write({f.begin() + 30, f.end()});
    assert(c.recv_as<ExecutionReport>().client_order_id == cid(1));

    auto two = c.frame(OrderStatus{cid(1)});
    const auto second = c.frame(OrderStatus{cid(9)});
    two.insert(two.end(), second.begin(), second.end());
    c.write(two);  // two frames in one write
    assert(c.recv_as<ExecutionReport>().exec_type == ExecType::Status);
    assert(c.recv_as<Reject>().code == RejectCode::UnknownOrder);
}

void bad_length_closes_connection() {
    Lab lab;
    Client c(lab.equity_server->port(), lab::kEquitySegment);
    c.write({10, 0, 0, 0, 1, 0});  // declares a 10-byte frame: below the header size
    assert(c.closed_by_peer());
}

void one_session_per_segment_then_reconnect_and_replay() {
    Lab lab;
    std::vector<std::uint8_t> first_report;
    std::uint64_t next_seq;
    {
        Client a(lab.equity_server->port(), lab::kEquitySegment);
        a.login();
        a.send(NewOrder{cid(1), lab::kES, Side::Buy, Tif::Day, 700'000, 1});
        first_report = encode(a.recv());

        Client b(lab.equity_server->port(), lab::kEquitySegment);
        assert(b.closed_by_peer());  // second client refused while a is connected
        next_seq = a.seq;
    }  // a disconnects

    std::this_thread::sleep_for(50ms);
    Client c(lab.equity_server->port(), lab::kEquitySegment);
    c.seq = next_seq;
    c.send(Connect{lab::kClientAccount}, false);
    const auto ready = c.recv_as<SessionReady>();
    assert(ready.next_inbound_sequence == next_seq && ready.last_outbound_sequence == 1);
    c.send(ReplayReports{1, 10});
    assert(encode(c.recv()) == first_report);  // byte-identical original report
}

void heartbeat_then_timeout_closes() {
    GatewayConfig fast;
    fast.heartbeat_interval = 200'000'000;  // 200 ms
    Lab lab(fast, 20ms);
    Client c(lab.equity_server->port(), lab::kEquitySegment);
    c.login();
    const auto start = std::chrono::steady_clock::now();
    assert(std::holds_alternative<Heartbeat>(c.recv().body));
    const auto waited = std::chrono::steady_clock::now() - start;
    assert(waited >= 150ms && waited < 1s);

    // Client stays silent: server sends more heartbeats, then closes after 3 missed intervals.
    std::array<std::uint8_t, 256> sink;
    boost::system::error_code ec;
    while (!ec) c.socket.read_some(asio::buffer(sink), ec);
    const auto closed_after = std::chrono::steady_clock::now() - start;
    assert(ec == asio::error::eof || ec == asio::error::connection_reset);
    assert(closed_after >= 500ms && closed_after < 2s);
}

}  // namespace

int main() {
    orders_on_both_segments();
    stream_reassembly();
    bad_length_closes_connection();
    one_session_per_segment_then_reconnect_and_replay();
    heartbeat_then_timeout_closes();
    std::puts("tcp_server_test: all passed");
    return 0;
}
