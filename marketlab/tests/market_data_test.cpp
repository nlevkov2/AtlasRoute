// Assert-based self-checks for LAB market data: codec, publisher, A/B UDP feed, snapshot service.
// Exit 0 = pass. A hang means a missing datagram or reply; CTest's timeout fails it.
#undef NDEBUG
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/md_publisher.hpp"
#include "marketlab/md_transport.hpp"

#include <cassert>
#include <cstdio>
#include <map>
#include <thread>

using namespace marketlab;
using namespace marketlab::md;
namespace asio = boost::asio;
using namespace std::chrono_literals;

namespace {

constexpr SimTime kMs = 1'000'000;
const InstrumentRules kRules{25, 1, 1000, -100'000, 1'000'000};
constexpr std::array<char, 8> kSym{'E', 'S', 'Z', '6'};

Packet dec(const std::vector<std::uint8_t>& bytes) {
    const auto d = md::decode(bytes);
    assert(d.error == md::DecodeError::None);
    return d.packet;
}

// Independent client-side reducer: the reference a feed handler must be able to build.
struct RefBook {
    std::uint64_t sequence = 0;  // last channel sequence applied
    std::map<std::uint32_t, std::uint64_t> rpt;
    std::map<std::tuple<std::uint32_t, Side, Price>, std::pair<Qty, std::uint32_t>> levels;
    std::uint64_t events = 0;

    void apply(const Packet& p) {
        assert(p.header.sequence == sequence + 1);  // contiguous channel sequence
        sequence = p.header.sequence;
        for (const auto& m : p.messages) {
            if (const auto* d = std::get_if<BookDelta>(&m)) {
                assert(d->rpt_seq == rpt[d->instrument] + 1);
                rpt[d->instrument] = d->rpt_seq;
                if (d->qty == 0) levels.erase({d->instrument, d->side, d->price});
                else levels[{d->instrument, d->side, d->price}] = {d->qty, d->orders};
            } else if (const auto* t = std::get_if<Trade>(&m)) {
                assert(t->rpt_seq == rpt[t->instrument] + 1);
                rpt[t->instrument] = t->rpt_seq;
            } else if (const auto* s = std::get_if<Status>(&m)) {
                assert(s->rpt_seq == rpt[s->instrument]);
            } else if (std::holds_alternative<EventEnd>(m)) {
                ++events;
            }
        }
    }
    void install(const Packets& snapshot) {
        levels.clear();
        rpt.clear();
        for (const auto& bytes : snapshot) {
            const Packet p = dec(bytes);
            assert(p.header.sequence == 0);
            for (const auto& m : p.messages) {
                if (const auto* c = std::get_if<SnapshotCut>(&m)) sequence = c->channel_sequence;
                else if (const auto* s = std::get_if<Status>(&m)) rpt[s->instrument] = s->rpt_seq;
                else if (const auto* d = std::get_if<BookDelta>(&m))
                    levels[{d->instrument, d->side, d->price}] = {d->qty, d->orders};
            }
        }
    }
    void apply_all(const Packets& ps) {
        for (const auto& b : ps) apply(dec(b));
    }
    bool matches(std::uint32_t instrument, const OrderBook& book) const {
        std::size_t n = 0;
        for (const auto& l : book.levels()) {
            const auto it = levels.find({instrument, l.side, l.price});
            if (it == levels.end() || it->second != std::pair{l.qty, l.orders}) return false;
            ++n;
        }
        std::size_t mine = 0;
        for (const auto& [k, v] : levels) mine += std::get<0>(k) == instrument;
        return n == mine;
    }
};

void codec() {
    const Packet p{{3, 77, -5}, {Definition{1001, 1, 25, 1, 100, 200, kSym}, Status{1001, 9, TradingState::Open},
                                 BookDelta{1001, 10, Side::Sell, -2'500, 7, 2}, Trade{1001, 11, Side::Buy, 700'000, 3, 1},
                                 EventEnd{5}, SnapshotCut{76}}};
    const auto bytes = md::encode(p);
    assert(bytes.size() == kPacketHeaderBytes + (4 + 48) + (4 + 13) + 2 * (4 + 33) + 2 * (4 + 8));
    assert(bytes[0] == 'L' && bytes[1] == 'M' && bytes[2] == 'D' && bytes[3] == '1');
    const Packet q = dec(bytes);
    assert(q.header.channel == 3 && q.header.sequence == 77 && q.header.sending_time == -5);
    assert(q.messages.size() == 6 && md::encode(q) == bytes);
    assert(std::get<BookDelta>(q.messages[2]).price == -2'500);

    auto bad = bytes; bad[0] = 'X';
    assert(md::decode(bad).error == md::DecodeError::BadMagic);
    bad = bytes; bad[4] = 2;
    assert(md::decode(bad).error == md::DecodeError::UnsupportedVersion);
    assert(md::decode(std::span(bytes).first(20)).error == md::DecodeError::Truncated);
    assert(md::decode(std::span(bytes).first(bytes.size() - 1)).error == md::DecodeError::BadLength);
    bad = bytes; bad[kPacketHeaderBytes + 2] = 99;
    assert(md::decode(bad).error == md::DecodeError::UnknownType);
}

void publisher_events_and_sequences() {
    OrderBook book(kRules);
    MarketDataPublisher pub(1, 1, {{1001, kSym, &book}});
    RefBook ref;
    ref.apply_all(pub.definitions(0));
    assert(ref.sequence == 1 && ref.events == 1);

    book.submit({1, Side::Sell, 125, 3, Tif::Day});
    book.submit({1, Side::Sell, 125, 2, Tif::Day});
    auto ps = pub.publish(1);  // two resting orders in one event -> one level update
    assert(ps.size() == 1);
    const Packet p = dec(ps[0]);
    assert(p.messages.size() == 2);
    const auto d = std::get<BookDelta>(p.messages[0]);
    assert(d.side == Side::Sell && d.price == 125 && d.qty == 5 && d.orders == 2 && d.rpt_seq == 1);
    assert(std::holds_alternative<EventEnd>(p.messages[1]));
    ref.apply(p);
    assert(pub.publish(2).empty());  // nothing changed: no packet, no sequence used

    book.submit({1, Side::Sell, 150, 1, Tif::Day});
    ref.apply_all(pub.publish(3));
    book.submit({2, Side::Buy, 150, 7, Tif::Ioc});  // sweeps 125 (2 orders) and 150
    ps = pub.publish(4);
    const Packet t = dec(ps[0]);
    const auto t1 = std::get<Trade>(t.messages[0]), t2 = std::get<Trade>(t.messages[1]);
    assert(t1.aggressor == Side::Buy && t1.price == 125 && t1.qty == 5 && t1.orders == 2);
    assert(t2.price == 150 && t2.qty == 1 && t2.orders == 1);
    assert(std::get<BookDelta>(t.messages[2]).qty == 0 && std::get<BookDelta>(t.messages[3]).qty == 0);
    ref.apply(t);
    assert(ref.matches(1001, book) && ref.levels.empty() && pub.last_sequence() == 4);
}

void large_event_spans_packets() {
    OrderBook book(kRules);
    MarketDataPublisher pub(1, 1, {{1001, kSym, &book}});
    for (Price p = 1; p <= 100; ++p) book.submit({1, Side::Sell, p * 25, 1, Tif::Day});
    const auto ps = pub.publish(0);  // 100 deltas x 37 bytes > 1,400
    assert(ps.size() >= 3);
    std::size_t deltas = 0;
    for (std::size_t i = 0; i < ps.size(); ++i) {
        assert(ps[i].size() <= kMaxPacketBytes);
        const Packet p = dec(ps[i]);
        assert(p.header.sequence == i + 1);
        for (const auto& m : p.messages) {
            deltas += std::holds_alternative<BookDelta>(m);
            assert(std::holds_alternative<EventEnd>(m) == (i + 1 == ps.size() && &m == &p.messages.back()));
        }
    }
    assert(deltas == 100);
}

// Live generator flow: the incremental stream and a mid-run snapshot both rebuild the exact book.
void reference_rebuild_and_snapshot_recovery() {
    auto seg = make_lab_segment(lab::kEquitySegment, lab::kDefaultRunId);
    OrderBook& book = seg->engine.book(lab::kES);
    MarketDataPublisher pub(1, lab::kEquitySegment, {{lab::kES, kSym, &book}});
    RefBook from_start, late_joiner;
    bool joined = false;
    from_start.apply_all(pub.definitions(0));
    BackgroundGenerator gen({}, {{lab::kES, 1, 700'000, 25, &seg->gateway, &seg->engine, {}}},
                            [&](const GeneratorAction& a) {  // each action is one exchange event
                                const auto ps = pub.publish(a.time);
                                from_start.apply_all(ps);
                                if (joined) late_joiner.apply_all(ps);
                            });
    gen.initialize(0);
    for (int i = 1; i <= 20'000; ++i) {
        gen.step(i * kMs);
        if (i == 7'000) {
            late_joiner.install(pub.snapshot(i * kMs));
            assert(late_joiner.sequence == pub.last_sequence() && late_joiner.matches(lab::kES, book));
            joined = true;
        }
        if (i % 1'000 == 0) assert(from_start.matches(lab::kES, book));
    }
    assert(from_start.matches(lab::kES, book) && late_joiner.matches(lab::kES, book));
    assert(late_joiner.rpt == from_start.rpt && late_joiner.sequence == from_start.sequence);
    assert(from_start.events > 1'000);

    book.submit({1, Side::Buy, 100'000, 1, Tif::Day});  // unpublished change
    bool threw = false;
    try { pub.snapshot(0); } catch (const std::logic_error&) { threw = true; }
    assert(threw);
}

// ---------- transport ----------

struct Receiver {
    asio::ip::udp::socket socket;
    explicit Receiver(asio::io_context& io) : socket(io, {asio::ip::make_address("127.0.0.1"), 0}) {}
    asio::ip::udp::endpoint endpoint() const { return socket.local_endpoint(); }
    std::vector<std::uint8_t> recv() {
        std::vector<std::uint8_t> buf(2'048);
        buf.resize(socket.receive(asio::buffer(buf)));
        return buf;
    }
    std::size_t pending() { return socket.available(); }
};

void ab_feed_over_udp() {
    asio::io_context client_io;
    Receiver ra(client_io), rb(client_io), rc(client_io), rd(client_io);

    asio::io_context io;
    ABFeed clean(io, {ra.endpoint()}, {rb.endpoint()}, 1, 1);
    ABFeed lossy(io, {rc.endpoint(), 2 * kMs, kMs, 0}, {rd.endpoint(), 0, 0, 10'000}, 1, 2);
    OrderBook book(kRules);
    MarketDataPublisher pub(1, 1, {{1001, kSym, &book}});
    Packets ps = pub.definitions(0);
    for (int i = 0; i < 20; ++i) {
        book.submit({1, Side::Sell, 125 + i * 25, 1, Tif::Day});
        for (auto& p : pub.publish(i)) ps.push_back(p);
    }
    clean.send(ps);
    lossy.send(ps);
    io.run();  // returns once every send, including delayed ones, has completed

    for (const auto& p : ps) {
        const auto a = ra.recv(), b = rb.recv();
        assert(a == b);  // identical canonical bytes on both paths (loopback keeps order)
        assert(a == p);
    }
    std::map<std::uint64_t, std::vector<std::uint8_t>> delayed;
    for (std::size_t i = 0; i < ps.size(); ++i) {
        const auto c = rc.recv();
        delayed[dec(c).header.sequence] = c;  // jitter may reorder; all must arrive
    }
    assert(delayed.size() == ps.size() && delayed.begin()->second == ps.front());
    assert(rd.pending() == 0);
    assert(clean.stats_a().sent == ps.size() && clean.stats_b().sent == ps.size());
    assert(lossy.stats_a().sent == ps.size() && lossy.stats_b().dropped == ps.size());

    bool threw = false;
    try { ABFeed bad(io, {ra.endpoint()}, {rb.endpoint(), 0, 0, 10'001}, 1, 3); } catch (const std::invalid_argument&) { threw = true; }
    assert(threw);
}

void snapshot_over_tcp() {
    OrderBook book(kRules);
    MarketDataPublisher pub(1, 1, {{1001, kSym, &book}});
    pub.definitions(0);
    book.submit({1, Side::Buy, 100, 4, Tif::Day});
    pub.publish(1);

    asio::io_context io;
    SnapshotServer server(io, {asio::ip::make_address("127.0.0.1"), 0}, [&] { return pub.snapshot(2); });
    server.start();
    std::thread t([&] { io.run_for(2s); });

    asio::io_context client_io;
    asio::ip::tcp::socket s(client_io);
    s.connect({asio::ip::make_address("127.0.0.1"), server.port()});
    std::vector<std::uint8_t> all;
    boost::system::error_code ec;
    std::array<std::uint8_t, 4096> chunk;
    while (!ec) {
        const auto n = s.read_some(asio::buffer(chunk), ec);
        all.insert(all.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(n));
    }
    assert(ec == asio::error::eof);
    // Split the stream using each packet's length field (header bytes 24-25).
    Packets ps;
    for (std::size_t pos = 0; pos < all.size();) {
        const std::size_t len = static_cast<std::size_t>(all[pos + 24]) | (static_cast<std::size_t>(all[pos + 25]) << 8);
        ps.emplace_back(all.begin() + static_cast<std::ptrdiff_t>(pos), all.begin() + static_cast<std::ptrdiff_t>(pos + len));
        pos += len;
    }
    RefBook ref;
    ref.install(ps);
    assert(ref.sequence == 2 && ref.matches(1001, book) && ref.rpt[1001] == 1);
    asio::post(io, [&] { server.stop(); });
    t.join();
}

}  // namespace

int main() {
    codec();
    publisher_events_and_sequences();
    large_event_spans_packets();
    reference_rebuild_and_snapshot_recovery();
    ab_feed_over_udp();
    snapshot_over_tcp();
    std::puts("market_data_test: all passed");
    return 0;
}
