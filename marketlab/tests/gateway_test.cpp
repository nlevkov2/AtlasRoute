// Assert-based self-checks for the LAB wire codec and the segment gateway. Exit 0 = pass.
#undef NDEBUG
#include "marketlab/gateway.hpp"
#include "marketlab/protocol.hpp"

#include <cassert>
#include <cstdio>

using namespace marketlab;
using namespace marketlab::wire;

namespace {

constexpr SimTime kSec = 1'000'000'000;
const Id128 kRun{0xA7};
constexpr std::uint32_t kSegment = 3, kAccount = 77, kES = 10, kCL = 20;
const InstrumentRules kRules{25, 1, 1000, -100'000, 1'000'000};

Id128 cid(std::uint8_t n) { Id128 id{}; id[0] = n; return id; }

Message decoded(const std::vector<std::uint8_t>& f) {
    const auto d = decode(f);
    assert(d.error == DecodeError::None);
    return d.message;
}
template <class T> T body(const std::vector<std::uint8_t>& f) { return std::get<T>(decoded(f).body); }
std::uint64_t seq_of(const std::vector<std::uint8_t>& f) { return decoded(f).header.sequence; }

// ---------- codec ----------

void codec_header_layout() {
    const auto f = encode({Header{kRun, 5, 9, kSegment}, Heartbeat{}});
    assert(f.size() == kHeaderBytes);
    assert(f[0] == 44 && f[1] == 0 && f[2] == 0 && f[3] == 0);  // u32 length, little-endian
    assert(f[4] == 1 && f[5] == 0);                              // version 1
    assert(f[6] == 7 && f[7] == 0);                              // Heartbeat = type 7
    assert(f[8] == 0xA7);                                        // run ID starts at byte 8
    assert(f[24] == 5 && f[32] == 9 && f[40] == kSegment);       // epoch, sequence, segment
    assert(peek_length(f) == 44u && !peek_length(std::span(f).first(3)));
}

void codec_round_trips() {
    const Header h{kRun, 2, 42, kSegment};
    const Body bodies[] = {
        Connect{kAccount},
        SessionReady{5, 6, 1000},
        NewOrder{cid(1), kES, Side::Sell, Tif::Ioc, -3'750, 12},
        CancelOrder{cid(2)},
        OrderStatus{cid(3)},
        ReplayReports{100, 50},
        Heartbeat{},
        Reject{7, cid(4), RejectCode::SnapshotRequired, 3, 8},
        ExecutionReport{cid(5), cid(6), kCL, ExecType::Trade, OrderState::Filled, Side::Buy,
                        7'100, 2, 5, 0},
    };
    for (const Body& b : bodies) {
        const auto f = encode({h, b});
        const Message m = decoded(f);
        assert(m.header.run_id == kRun && m.header.session_epoch == 2 && m.header.sequence == 42 &&
               m.header.segment_id == kSegment);
        assert(m.body.index() == b.index());
        assert(encode(m) == f);  // byte-exact re-encode
    }
    const auto n = body<NewOrder>(encode({h, NewOrder{cid(1), kES, Side::Sell, Tif::Ioc, -3'750, 12}}));
    assert(n.price == -3'750 && n.qty == 12 && n.side == Side::Sell && n.tif == Tif::Ioc);
}

void codec_rejects_bad_frames() {
    auto f = encode({Header{kRun, 1, 1, kSegment}, NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 1}});
    assert(decode(std::span(f).first(43)).error == DecodeError::Truncated);
    assert(decode(std::span(f).first(50)).error == DecodeError::BadLength);

    auto v = f; v[4] = 2;  // version 2, body otherwise fine
    assert(decode(v).error == DecodeError::UnsupportedVersion);
    auto t = f; t[6] = 99;
    assert(decode(t).error == DecodeError::UnknownType);
    auto big = f; big[2] = 2;  // declares 128 KiB
    assert(decode(big).error == DecodeError::TooLarge);
    auto e = f; e[44 + 20] = 5;  // side byte
    assert(decode(e).error == DecodeError::BadEnum);

    auto hb = encode({Header{kRun, 1, 0, kSegment}, Heartbeat{}});
    hb.push_back(0); hb[0] = 45;  // heartbeat with a 1-byte body
    assert(decode(hb).error == DecodeError::BadBodyLength);
}

// ---------- gateway ----------

struct Client {
    std::uint64_t seq = 1;
    std::vector<std::uint8_t> frame(Body b, bool sequenced = true) {
        return encode({Header{kRun, 1, sequenced ? seq++ : 0, kSegment}, std::move(b)});
    }
};

struct Fixture {
    std::unordered_map<std::uint32_t, OrderBook> books;
    GatewayConfig cfg;
    Fixture() {
        books.emplace(kES, OrderBook(kRules));
        cfg.run_id = kRun;
        cfg.segment_id = kSegment;
        cfg.account = kAccount;
    }
};

void connect(SegmentGateway& gw, Client& c, SimTime now = 0) {
    const auto out = gw.on_frame(c.frame(Connect{kAccount}, false), now);
    assert(out.size() == 1 && seq_of(out[0]) == 0);
    assert(body<SessionReady>(out[0]).heartbeat_ms == 1000);
    assert(gw.connected());
}

void session_admission() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    auto out = gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 1}), 0);
    assert(body<Reject>(out[0]).code == RejectCode::NotConnected && !gw.connected());

    assert(body<Reject>(gw.on_frame(Client{}.frame(Connect{99}, false), 0)[0]).code == RejectCode::BadAccount);
    auto wrong = encode({Header{Id128{1}, 1, 0, kSegment}, Connect{kAccount}});
    assert(body<Reject>(gw.on_frame(wrong, 0)[0]).code == RejectCode::WrongSession);
    auto v2 = Client{}.frame(Connect{kAccount}, false); v2[4] = 2;
    assert(body<Reject>(gw.on_frame(v2, 0)[0]).code == RejectCode::UnsupportedVersion);
    assert(!gw.connected() && gw.last_outbound_sequence() == 0);  // session rejects are unsequenced

    Client ok;
    connect(gw, ok);
}

void new_order_rest_then_passive_fill() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    auto out = gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 5}), 0);
    assert(out.size() == 1 && seq_of(out[0]) == 1);
    const auto n = body<ExecutionReport>(out[0]);
    assert(n.exec_type == ExecType::New && n.state == OrderState::Working && n.leaves_qty == 5);
    assert(fx.books.at(kES).best_bid() == 100);

    out = gw.submit_background(kES, {1, Side::Sell, 100, 2, Tif::Ioc}, 0).reports;  // background aggressor
    assert(out.size() == 1);
    const auto t = body<ExecutionReport>(out[0]);
    assert(t.exec_type == ExecType::Trade && t.last_qty == 2 && t.last_price == 100 &&
           t.cum_qty == 2 && t.leaves_qty == 3 && t.state == OrderState::Working);

    out = gw.submit_background(kES, {1, Side::Sell, 100, 9, Tif::Day}, 0).reports;
    assert(body<ExecutionReport>(out[0]).state == OrderState::Filled);
    assert(gw.submit_background(kES, {1, Side::Buy, 100, 1, Tif::Ioc}, 0).reports.empty());  // not ours
}

void aggressor_fills_and_ioc_expiry() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    gw.submit_background(kES, {1, Side::Sell, 100, 2, Tif::Day}, 0);
    gw.submit_background(kES, {1, Side::Sell, 125, 1, Tif::Day}, 0);
    auto out = gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Ioc, 125, 5}), 0);
    assert(out.size() == 4);  // New, Trade, Trade, Expired
    assert(body<ExecutionReport>(out[1]).last_price == 100 && body<ExecutionReport>(out[1]).cum_qty == 2);
    assert(body<ExecutionReport>(out[2]).last_price == 125 && body<ExecutionReport>(out[2]).leaves_qty == 2);
    const auto x = body<ExecutionReport>(out[3]);
    assert(x.exec_type == ExecType::Expired && x.state == OrderState::Expired && x.leaves_qty == 0 && x.cum_qty == 3);
    for (std::size_t i = 0; i < out.size(); ++i) assert(seq_of(out[i]) == i + 1);
    assert(body<ExecutionReport>(out[1]).exec_id != body<ExecutionReport>(out[2]).exec_id);
}

void self_trade_reports_both_sides() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Sell, Tif::Day, 100, 1}), 0);
    auto out = gw.on_frame(c.frame(NewOrder{cid(2), kES, Side::Buy, Tif::Day, 100, 1}), 0);
    assert(out.size() == 3);  // New(2), passive Trade(1), aggressor Trade(2)
    assert(body<ExecutionReport>(out[1]).client_order_id == cid(1));
    assert(body<ExecutionReport>(out[2]).client_order_id == cid(2));
}

void duplicates_and_rejects() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    const NewOrder o{cid(1), kES, Side::Buy, Tif::Day, 100, 5};
    gw.on_frame(c.frame(o), 0);
    auto out = gw.on_frame(c.frame(o), 0);  // same semantics: status, no second order
    assert(body<ExecutionReport>(out[0]).exec_type == ExecType::Status);
    assert(fx.books.at(kES).resting_orders() == 1);
    NewOrder conflict = o; conflict.qty = 6;
    assert(body<Reject>(gw.on_frame(c.frame(conflict), 0)[0]).code == RejectCode::DuplicateClientOrderId);
    assert(body<Reject>(gw.on_frame(c.frame(NewOrder{cid(2), kCL, Side::Buy, Tif::Day, 100, 1}), 0)[0]).code ==
           RejectCode::WrongSegment);
    const auto br = body<Reject>(gw.on_frame(c.frame(NewOrder{cid(3), kES, Side::Buy, Tif::Day, 110, 1}), 0)[0]);
    assert(br.code == RejectCode::BookReject && br.detail == static_cast<std::uint16_t>(RejectReason::InvalidPrice));
    assert(body<Reject>(gw.on_frame(c.frame(ExecutionReport{}), 0)[0]).code == RejectCode::Malformed);
}

void sequence_gap_and_stale() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    const auto first = c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 1});  // seq 1, held back
    const auto second = c.frame(NewOrder{cid(2), kES, Side::Buy, Tif::Day, 100, 1});  // seq 2
    const auto gap = body<Reject>(gw.on_frame(second, 0)[0]);
    assert(gap.code == RejectCode::SequenceGap && gap.expected_sequence == 1);
    assert(fx.books.at(kES).resting_orders() == 0);  // nothing admitted past the gap
    gw.on_frame(first, 0);
    gw.on_frame(second, 0);
    assert(fx.books.at(kES).resting_orders() == 2 && gw.next_inbound_sequence() == 3);
    assert(body<Reject>(gw.on_frame(first, 0)[0]).code == RejectCode::StaleSequence);
}

void cancel_and_status() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 5}), 0);
    gw.submit_background(kES, {1, Side::Sell, 100, 2, Tif::Ioc}, 0);
    const auto st = body<ExecutionReport>(gw.on_frame(c.frame(OrderStatus{cid(1)}), 0)[0]);
    assert(st.exec_type == ExecType::Status && st.cum_qty == 2 && st.leaves_qty == 3);
    const auto cx = body<ExecutionReport>(gw.on_frame(c.frame(CancelOrder{cid(1)}), 0)[0]);
    assert(cx.exec_type == ExecType::Canceled && cx.leaves_qty == 0 && cx.cum_qty == 2);
    assert(!fx.books.at(kES).best_bid());
    assert(body<Reject>(gw.on_frame(c.frame(CancelOrder{cid(1)}), 0)[0]).code == RejectCode::TooLateToCancel);
    assert(body<Reject>(gw.on_frame(c.frame(CancelOrder{cid(9)}), 0)[0]).code == RejectCode::UnknownOrder);
    assert(body<Reject>(gw.on_frame(c.frame(OrderStatus{cid(9)}), 0)[0]).code == RejectCode::UnknownOrder);
}

void throttling_lanes_are_separate() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    std::uint8_t id = 0;
    for (int i = 0; i < 200; ++i)
        assert(body<ExecutionReport>(gw.on_frame(c.frame(NewOrder{cid(++id), kES, Side::Buy, Tif::Ioc, 100, 1}), 0)[0])
                   .exec_type == ExecType::New);
    assert(body<Reject>(gw.on_frame(c.frame(NewOrder{cid(++id), kES, Side::Buy, Tif::Ioc, 100, 1}), 0)[0]).code ==
           RejectCode::Throttled);
    // Control lane still has its own burst while new orders are exhausted.
    assert(body<Reject>(gw.on_frame(c.frame(OrderStatus{cid(250)}), 0)[0]).code == RejectCode::UnknownOrder);
    // 1,000/s refill: 1 ms later exactly one more credit.
    const SimTime ms = kSec / 1000;
    assert(body<ExecutionReport>(gw.on_frame(c.frame(NewOrder{cid(++id), kES, Side::Buy, Tif::Ioc, 100, 1}), ms)[0])
               .exec_type == ExecType::New);
    assert(body<Reject>(gw.on_frame(c.frame(NewOrder{cid(++id), kES, Side::Buy, Tif::Ioc, 100, 1}), ms)[0]).code ==
           RejectCode::Throttled);
}

void replay_and_snapshot_required() {
    Fixture fx;
    fx.cfg.report_retention = 4;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    std::vector<std::vector<std::uint8_t>> sent;
    for (std::uint8_t i = 1; i <= 3; ++i)
        for (auto& f : gw.on_frame(c.frame(NewOrder{cid(i), kES, Side::Buy, Tif::Day, 100, 1}), 0)) sent.push_back(f);
    auto out = gw.on_frame(c.frame(ReplayReports{2, 10}), 0);
    assert(out.size() == 2 && out[0] == sent[1] && out[1] == sent[2]);  // original bytes, original sequences
    for (std::uint8_t i = 4; i <= 6; ++i) gw.on_frame(c.frame(NewOrder{cid(i), kES, Side::Buy, Tif::Day, 100, 1}), 0);
    assert(gw.last_outbound_sequence() == 6);  // retained: 3..6
    assert(body<Reject>(gw.on_frame(c.frame(ReplayReports{2, 10}), 0)[0]).code == RejectCode::SnapshotRequired);
    out = gw.on_frame(c.frame(ReplayReports{4, 2}), 0);
    assert(out.size() == 2 && seq_of(out[0]) == 4 && seq_of(out[1]) == 5);
    assert(gw.on_frame(c.frame(ReplayReports{99, 2}), 0).empty());
}

void heartbeats_disconnect_and_reconnect() {
    Fixture fx;
    SegmentGateway gw(fx.cfg, fx.books);
    Client c;
    connect(gw, c);
    gw.on_frame(c.frame(NewOrder{cid(1), kES, Side::Buy, Tif::Day, 100, 5}), 0);
    assert(gw.on_timer(kSec / 2).empty());
    auto hb = gw.on_timer(kSec);
    assert(hb.size() == 1 && std::holds_alternative<Heartbeat>(decoded(hb[0]).body) && seq_of(hb[0]) == 0);
    gw.on_frame(c.frame(Heartbeat{}, false), 2 * kSec);  // client heartbeat keeps session alive
    gw.on_timer(4 * kSec);
    assert(gw.connected());
    gw.on_timer(5 * kSec);  // 3 intervals since last inbound
    assert(!gw.connected());

    // Order survives disconnect and stays matchable; its fill is retained for replay.
    const auto missed = gw.submit_background(kES, {1, Side::Sell, 100, 5, Tif::Ioc}, 5 * kSec).reports;
    assert(missed.size() == 1);
    auto ready = gw.on_frame(c.frame(Connect{kAccount}, false), 6 * kSec);
    const auto r = body<SessionReady>(ready[0]);
    assert(r.next_inbound_sequence == c.seq && r.last_outbound_sequence == 2);
    auto replay = gw.on_frame(c.frame(ReplayReports{2, 1}), 6 * kSec);
    assert(replay.size() == 1 && replay[0] == missed[0]);
}

}  // namespace

int main() {
    codec_header_layout();
    codec_round_trips();
    codec_rejects_bad_frames();
    session_admission();
    new_order_rest_then_passive_fill();
    aggressor_fills_and_ioc_expiry();
    self_trade_reports_both_sides();
    duplicates_and_rejects();
    sequence_gap_and_stale();
    cancel_and_status();
    throttling_lanes_are_separate();
    replay_and_snapshot_required();
    heartbeats_disconnect_and_reconnect();
    std::puts("gateway_test: all passed");
    return 0;
}
