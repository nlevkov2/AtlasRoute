#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/order_book.hpp"
#include "marketlab/protocol.hpp"

#include <deque>
#include <map>
#include <span>
#include <unordered_map>
#include <vector>

namespace marketlab {

struct RateLimit {
    std::int64_t per_second;
    std::int64_t burst;
};

// Defaults are the LAB session policy from spec §9.6.
struct GatewayConfig {
    wire::Id128 run_id{};
    std::uint64_t session_epoch = 1;
    std::uint32_t segment_id = 0;
    std::uint32_t account = 0;
    SimTime heartbeat_interval = 1'000'000'000;  // 1 s
    std::uint32_t missed_heartbeats = 3;
    RateLimit new_orders{1'000, 200};
    RateLimit controls{100, 20};  // cancel/status/replay lane; new orders cannot drain it
    std::size_t report_retention = 65'536;
    std::uint32_t max_replay_batch = 1'024;
};

using Frames = std::vector<std::vector<std::uint8_t>>;

struct BackgroundResult {
    MatchResult result;  // the background order's own outcome
    Frames reports;      // fill reports for client orders it hit
};

// One market-segment order-entry endpoint (spec §9.6), transport independent: feed it complete
// frames and clock ticks, send back the frames it returns. Single owner thread.
// Sequencing: Connect/SessionReady/Heartbeat are unsequenced (sequence 0). Inbound NewOrder,
// CancelOrder, OrderStatus and ReplayReports must arrive in directional sequence; a gap stops
// admission until the missing sequence arrives. Every report answering a consumed command, and
// every fill report, is sequenced and retained for replay.
// shortcut: one client session per segment and no forwarding hold or ingress/OME timestamps yet;
// add those with the TCP transport and the gateway-to-OME timing step.
class SegmentGateway {
public:
    // `books` is the segment's matching engine (instrument -> book); it must outlive the gateway.
    SegmentGateway(GatewayConfig config, std::unordered_map<std::uint32_t, OrderBook>& books);

    Frames on_frame(std::span<const std::uint8_t> frame, SimTime now);
    Frames on_timer(SimTime now);  // heartbeats and missed-heartbeat disconnect
    void on_disconnect();          // accepted orders stay on the book and stay matchable

    // A background participant's order on this segment. The reports are retained for replay, so
    // send them only while connected.
    BackgroundResult submit_background(std::uint32_t instrument, const OrderRequest& request, SimTime now);

    bool connected() const { return connected_; }
    std::uint64_t next_inbound_sequence() const { return next_inbound_; }
    std::uint64_t last_outbound_sequence() const { return last_outbound_; }

private:
    class TokenBucket {
    public:
        explicit TokenBucket(RateLimit limit);
        bool take(SimTime now);

    private:
        RateLimit limit_;
        std::int64_t nano_tokens_;  // tokens * 1e9, so refill stays in integers
        SimTime last_ = 0;
    };

    struct ClientOrder {
        wire::NewOrder request;
        OrderHandle handle;
        Qty cum = 0;
        Qty leaves = 0;
        wire::OrderState state = wire::OrderState::Working;
    };

    std::vector<std::uint8_t> send(wire::Body body, bool sequenced);
    std::vector<std::uint8_t> reject(std::uint64_t ref_sequence, const wire::Id128& client_order_id,
                                     wire::RejectCode code, bool sequenced, std::uint16_t detail = 0);
    std::vector<std::uint8_t> report(const ClientOrder& order, wire::ExecType type,
                                     Price last_price = 0, Qty last_qty = 0);

    void handle_new(std::uint64_t seq, const wire::NewOrder& m, Frames& out);
    void handle_cancel(std::uint64_t seq, const wire::CancelOrder& m, Frames& out);
    void handle_status(std::uint64_t seq, const wire::OrderStatus& m, Frames& out);
    void handle_replay(std::uint64_t seq, const wire::ReplayReports& m, Frames& out);
    void apply_passive_fills(const std::vector<Fill>& fills, Frames& out);

    GatewayConfig config_;
    std::unordered_map<std::uint32_t, OrderBook>& books_;
    TokenBucket new_order_credits_;
    TokenBucket control_credits_;
    bool connected_ = false;
    SimTime now_ = 0;
    SimTime last_inbound_ = 0;
    SimTime last_send_ = 0;
    std::uint64_t next_inbound_ = 1;
    std::uint64_t last_outbound_ = 0;
    std::uint64_t next_exec_ = 1;
    std::deque<std::vector<std::uint8_t>> retained_;  // sequenced frames, oldest first
    std::map<wire::Id128, ClientOrder> orders_;
    std::unordered_map<OrderHandle, wire::Id128> resting_;  // book handle -> client order ID
};

}  // namespace marketlab
