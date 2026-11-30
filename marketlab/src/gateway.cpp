#include "marketlab/gateway.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {

using namespace wire;

namespace {
constexpr std::int64_t kNs = 1'000'000'000;

bool same_order(const NewOrder& a, const NewOrder& b) {
    return a.instrument == b.instrument && a.side == b.side && a.tif == b.tif &&
           a.price == b.price && a.qty == b.qty;
}
}  // namespace

SegmentGateway::TokenBucket::TokenBucket(RateLimit limit)
    : limit_(limit), nano_tokens_(limit.burst * kNs) {
    if (limit.per_second <= 0 || limit.burst <= 0)
        throw std::invalid_argument("RateLimit: per_second and burst must be positive");
}

bool SegmentGateway::TokenBucket::take(SimTime now) {
    if (now > last_) {
        const std::int64_t cap = limit_.burst * kNs;
        // Clamp elapsed time first so the multiply cannot overflow on long idle gaps.
        const std::int64_t elapsed = std::min<std::int64_t>(now - last_, cap / limit_.per_second + 1);
        nano_tokens_ = std::min(cap, nano_tokens_ + elapsed * limit_.per_second);
        last_ = now;
    }
    if (nano_tokens_ < kNs) return false;
    nano_tokens_ -= kNs;
    return true;
}

SegmentGateway::SegmentGateway(GatewayConfig config,
                               std::unordered_map<std::uint32_t, OrderBook>& books)
    : config_(config), books_(books),
      new_order_credits_(config.new_orders), control_credits_(config.controls) {
    if (config_.heartbeat_interval <= 0 || config_.missed_heartbeats == 0 ||
        config_.report_retention == 0 || config_.max_replay_batch == 0)
        throw std::invalid_argument("GatewayConfig: limits must be positive");
}

std::vector<std::uint8_t> SegmentGateway::send(Body body, bool sequenced) {
    Header h{config_.run_id, config_.session_epoch, sequenced ? ++last_outbound_ : 0,
             config_.segment_id};
    auto frame = encode(Message{h, std::move(body)});
    if (sequenced) {
        retained_.push_back(frame);
        if (retained_.size() > config_.report_retention) retained_.pop_front();
    }
    last_send_ = now_;
    return frame;
}

std::vector<std::uint8_t> SegmentGateway::reject(std::uint64_t ref_sequence, const Id128& id,
                                                 RejectCode code, bool sequenced,
                                                 std::uint16_t detail) {
    return send(Reject{ref_sequence, id, code, detail, next_inbound_}, sequenced);
}

std::vector<std::uint8_t> SegmentGateway::report(const ClientOrder& o, ExecType type,
                                                 Price last_price, Qty last_qty) {
    Id128 exec_id{};  // run-scoped: segment ID in bytes 0-3, counter in bytes 8-15
    for (int i = 0; i < 4; ++i) exec_id[i] = static_cast<std::uint8_t>(config_.segment_id >> (8 * i));
    for (int i = 0; i < 8; ++i) exec_id[8 + i] = static_cast<std::uint8_t>(next_exec_ >> (8 * i));
    ++next_exec_;
    return send(ExecutionReport{o.request.client_order_id, exec_id, o.request.instrument, type,
                                o.state, o.request.side, last_price, last_qty, o.cum, o.leaves},
                true);
}

Frames SegmentGateway::on_frame(std::span<const std::uint8_t> frame, SimTime now) {
    now_ = now;
    Frames out;
    const DecodeResult d = decode(frame);
    if (d.error != DecodeError::None) {
        const auto code = d.error == DecodeError::UnsupportedVersion ? RejectCode::UnsupportedVersion
                                                                     : RejectCode::Malformed;
        out.push_back(reject(0, {}, code, false));
        return out;
    }
    const Header& h = d.message.header;
    if (h.run_id != config_.run_id || h.session_epoch != config_.session_epoch ||
        h.segment_id != config_.segment_id) {
        out.push_back(reject(h.sequence, {}, RejectCode::WrongSession, false));
        return out;
    }
    last_inbound_ = now;

    const Body& body = d.message.body;
    if (const auto* c = std::get_if<Connect>(&body)) {
        if (c->account != config_.account) {
            out.push_back(reject(0, {}, RejectCode::BadAccount, false));
            return out;
        }
        connected_ = true;
        out.push_back(send(SessionReady{next_inbound_, last_outbound_,
                                        static_cast<std::uint32_t>(config_.heartbeat_interval / 1'000'000)},
                           false));
        return out;
    }
    if (!connected_) {
        out.push_back(reject(h.sequence, {}, RejectCode::NotConnected, false));
        return out;
    }
    if (std::holds_alternative<Heartbeat>(body)) return out;
    if (std::holds_alternative<SessionReady>(body) || std::holds_alternative<Reject>(body) ||
        std::holds_alternative<ExecutionReport>(body)) {
        out.push_back(reject(h.sequence, {}, RejectCode::Malformed, false));  // gateway-to-client only
        return out;
    }

    if (h.sequence < next_inbound_) {
        out.push_back(reject(h.sequence, {}, RejectCode::StaleSequence, false));
        return out;
    }
    if (h.sequence > next_inbound_) {
        out.push_back(reject(h.sequence, {}, RejectCode::SequenceGap, false));
        return out;
    }
    ++next_inbound_;

    if (const auto* m = std::get_if<NewOrder>(&body)) handle_new(h.sequence, *m, out);
    else if (const auto* m = std::get_if<CancelOrder>(&body)) handle_cancel(h.sequence, *m, out);
    else if (const auto* m = std::get_if<OrderStatus>(&body)) handle_status(h.sequence, *m, out);
    else handle_replay(h.sequence, std::get<ReplayReports>(body), out);
    return out;
}

void SegmentGateway::handle_new(std::uint64_t seq, const NewOrder& m, Frames& out) {
    if (!new_order_credits_.take(now_)) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::Throttled, true));
        return;
    }
    const auto book = books_.find(m.instrument);
    if (book == books_.end()) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::WrongSegment, true));
        return;
    }
    if (const auto existing = orders_.find(m.client_order_id); existing != orders_.end()) {
        if (same_order(existing->second.request, m))
            out.push_back(report(existing->second, ExecType::Status));  // idempotent duplicate
        else
            out.push_back(reject(seq, m.client_order_id, RejectCode::DuplicateClientOrderId, true));
        return;
    }

    const MatchResult r = book->second.submit({config_.account, m.side, m.price, m.qty, m.tif});
    if (!r.accepted()) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::BookReject, true,
                             static_cast<std::uint16_t>(r.reject)));
        return;
    }

    ClientOrder& o = orders_[m.client_order_id];
    o = ClientOrder{m, r.handle, 0, m.qty, OrderState::Working};
    out.push_back(report(o, ExecType::New));
    for (const Fill& f : r.fills) {
        apply_passive_fills({f}, out);  // self-trade against our own resting order
        o.cum += f.qty;
        o.leaves -= f.qty;
        if (o.leaves == 0) o.state = OrderState::Filled;
        out.push_back(report(o, ExecType::Trade, f.price, f.qty));
    }
    if (r.cancelled > 0) {
        o.leaves = 0;
        o.state = OrderState::Expired;
        out.push_back(report(o, ExecType::Expired));
    } else if (r.rested > 0) {
        resting_.emplace(r.handle, m.client_order_id);
    }
}

void SegmentGateway::handle_cancel(std::uint64_t seq, const CancelOrder& m, Frames& out) {
    if (!control_credits_.take(now_)) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::Throttled, true));
        return;
    }
    const auto it = orders_.find(m.client_order_id);
    if (it == orders_.end()) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::UnknownOrder, true));
        return;
    }
    ClientOrder& o = it->second;
    if (o.state != OrderState::Working || !books_.at(o.request.instrument).cancel(o.handle)) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::TooLateToCancel, true));
        return;
    }
    resting_.erase(o.handle);
    o.leaves = 0;
    o.state = OrderState::Canceled;
    out.push_back(report(o, ExecType::Canceled));
}

void SegmentGateway::handle_status(std::uint64_t seq, const OrderStatus& m, Frames& out) {
    if (!control_credits_.take(now_)) {
        out.push_back(reject(seq, m.client_order_id, RejectCode::Throttled, true));
        return;
    }
    const auto it = orders_.find(m.client_order_id);
    if (it == orders_.end()) out.push_back(reject(seq, m.client_order_id, RejectCode::UnknownOrder, true));
    else out.push_back(report(it->second, ExecType::Status));
}

void SegmentGateway::handle_replay(std::uint64_t seq, const ReplayReports& m, Frames& out) {
    if (!control_credits_.take(now_)) {
        out.push_back(reject(seq, {}, RejectCode::Throttled, true));
        return;
    }
    // Retained frames cover sequences [first, last_outbound_]; replay resends original bytes.
    const std::uint64_t first = last_outbound_ - retained_.size() + 1;
    if (m.from_sequence == 0 || m.from_sequence < first) {
        out.push_back(reject(seq, {}, RejectCode::SnapshotRequired, true));
        return;
    }
    const std::uint64_t count = std::min<std::uint64_t>(m.count, config_.max_replay_batch);
    for (std::uint64_t s = m.from_sequence; s <= last_outbound_ && s < m.from_sequence + count; ++s)
        out.push_back(retained_[s - first]);
}

void SegmentGateway::apply_passive_fills(const std::vector<Fill>& fills, Frames& out) {
    for (const Fill& f : fills) {
        const auto owner = resting_.find(f.resting);
        if (owner == resting_.end()) continue;  // background liquidity
        ClientOrder& o = orders_.at(owner->second);
        o.cum += f.qty;
        o.leaves = f.resting_left;
        if (o.leaves == 0) {
            o.state = OrderState::Filled;
            resting_.erase(owner);
        }
        out.push_back(report(o, ExecType::Trade, f.price, f.qty));
    }
}

Frames SegmentGateway::on_timer(SimTime now) {
    now_ = now;
    Frames out;
    if (!connected_) return out;
    if (now - last_inbound_ >= config_.heartbeat_interval * config_.missed_heartbeats) {
        connected_ = false;  // uncertainty: client must reconnect and reconcile
        return out;
    }
    if (now - last_send_ >= config_.heartbeat_interval) out.push_back(send(Heartbeat{}, false));
    return out;
}

void SegmentGateway::on_disconnect() { connected_ = false; }

BackgroundResult SegmentGateway::submit_background(std::uint32_t instrument,
                                                   const OrderRequest& request, SimTime now) {
    now_ = now;
    const auto book = books_.find(instrument);
    if (book == books_.end()) throw std::invalid_argument("submit_background: instrument not on segment");
    BackgroundResult out{book->second.submit(request), {}};
    apply_passive_fills(out.result.fills, out.reports);
    return out;
}

}  // namespace marketlab
