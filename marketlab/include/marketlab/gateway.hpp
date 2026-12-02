#pragma once
#include "marketlab/account.hpp"
#include "marketlab/event_kernel.hpp"
#include "marketlab/segment_engine.hpp"
#include "marketlab/stage_trace.hpp"

#include <atlas/wire/codec.hpp>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace marketlab {

// Settings for one endpoint. Limits default to the LAB session policy (spec §9.6).
struct GatewayConfig {
  atlas::wire::Id run_id{};
  std::uint32_t endpoint = 0;
  std::uint64_t producer_prefix = 2; // "market" producer in the run manifest
  atlas::wire::Hash config_hash{}, catalog_hash{};
  atlas::wire::Bytes credential; // expected Connect credential; never logged or echoed
  atlas::wire::SessionLimits limits{1'000'000'000, 3,      1'000, 200,   100, 20,
                                    4'096,         65'536, 1'024, 65'536};
};

using Frames = std::vector<std::vector<std::uint8_t>>;

// The session half of one order-entry endpoint on the shared LAB v1 wire (spec §9.6,
// docs/specs/01b-shared-contracts.md §7). Transport independent: feed it complete frames and clock
// ticks, send back what it returns, and close the transport when must_close() is set. Single owner.
//
// Connect, SessionReady and handshake rejection use wire sequence 0. Afterwards every frame,
// heartbeats included, consumes its direction's sequence. A repeated sequence with identical bytes
// is a duplicate delivery and is ignored; different bytes are an integrity fault. A gap is rejected
// and nothing past it is admitted. One session per endpoint and run: reconnects must resume it.
//
// Orders and cancels are the subclass's: SegmentGateway for futures, BrokerGateway for the fund.
// shortcut: no UDS or RFQ yet; they are rejected explicitly.
class Gateway {
public:
  Gateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
          std::shared_ptr<Account> account, std::string_view capabilities);
  virtual ~Gateway() = default;
  Gateway(const Gateway &) = delete;
  Gateway &operator=(const Gateway &) = delete;

  // `observed`: when the frame arrived, if it then waited for its turn; only the g0 stage uses it.
  Frames on_frame(std::span<const std::uint8_t> frame, SimTime now,
                  std::optional<SimTime> observed = {});
  Frames on_timer(SimTime now); // heartbeats and missed-heartbeat disconnect
  void on_disconnect();

  // Call once all trades so far are published: `cut` ends their market-data event. Returns one
  // PublicationFence per order that traded and has become terminal. The client may clear
  // consumed-liquidity holds only after committing public data through the cut, never on the fence
  // alone.
  Frames fence(const atlas::wire::ChannelCut &cut);

  // Optional stage recording; `trace` must outlive the gateway.
  void trace(StageTrace *trace) { trace_ = trace; }
  // Call the result when the last frame's replies are handed to the socket (a1). May be empty.
  std::function<void()> submission() const;
  // Around publishing the last frame's trades: produced (m0), then handed to the sockets (m1).
  void published(atlas::wire::StageCode stage, const atlas::wire::ChannelCut &cut);

  // Correct the endpoint's latest client execution (spec §13.3): bust it, or with `price` replace
  // it at that quote, in whole units. Reverses its postings and settlements once; fees and the
  // order's progress stay (LAB policy). Throws std::runtime_error when there is nothing to correct.
  Frames correct(SimTime now, std::optional<atlas::Rational> price);

  SimTime now() const { return now_; }
  std::size_t command_capacity() const { return config_.limits.command_capacity; }
  // End of the run: refuse orders not seen before. Status, replay and snapshots keep working.
  void stop_admission() { stopped_ = true; }

  bool connected() const { return connected_; }
  bool must_close() const { return must_close_; } // after sending what on_frame returned
  std::uint64_t next_inbound_sequence() const { return next_inbound_; }
  std::uint64_t last_outbound_sequence() const { return last_outbound_; }
  // Hash chain over every frame produced, to compare a replay with its live run.
  const atlas::wire::Hash &output_digest() const { return digest_; }

protected:
  class TokenBucket {
  public:
    TokenBucket(std::int64_t per_second, std::int64_t burst);
    bool take(SimTime now);

  private:
    std::int64_t per_second_, burst_;
    std::int64_t nano_tokens_; // tokens * 1e9, so refill stays in integers
    SimTime last_ = 0;
  };

  // Encode and sequence one frame; report types are retained for replay.
  std::vector<std::uint8_t> send(atlas::wire::GatewayPayload payload);
  std::vector<std::uint8_t> reject(atlas::wire::ReasonCode reason, std::string detail,
                                   std::uint64_t command_seq,
                                   std::optional<atlas::wire::Id> request = {},
                                   std::optional<atlas::wire::Id> child = {});
  std::vector<std::uint8_t> refuse_handshake(atlas::wire::ReasonCode reason, std::string detail,
                                             std::uint64_t epoch);
  std::vector<std::uint8_t> order_report(const ClientOrder &order,
                                         std::optional<std::uint64_t> command_seq,
                                         std::optional<atlas::wire::Id> request);
  // Post an execution to the account and report it.
  std::vector<std::uint8_t> post(const atlas::wire::EconomicGroup &group, std::int64_t fee_change);
  // The catalog instrument of a new order, or null after refusing it for a reason that holds on
  // every endpoint: unknown, elsewhere, stale or with a time in force it does not permit.
  const atlas::InstrumentSpec *order_instrument(std::uint64_t seq, const atlas::wire::NewOrder &m,
                                                Frames &out);
  // Whether this child ID is already known; if so, answers the duplicate or conflicting order.
  bool known_child(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out);
  ClientOrder &accept(std::uint64_t seq, const atlas::wire::NewOrder &m,
                      const atlas::InstrumentSpec &spec);
  // The order just became terminal in the report sent last: fence its trades, if any.
  void terminal(const ClientOrder &order);
  const ClientOrder *find_order(const atlas::wire::Id &child) const; // this endpoint's only
  atlas::wire::Id next_id();
  std::int64_t cumulative_fee(const atlas::InstrumentSpec &spec, std::uint64_t quantity) const;
  void stage(atlas::wire::StageCode stage, std::string rejected = {}); // of the traced order
  void handle_connect(const atlas::wire::GatewayFrame &f, Frames &out);
  virtual void handle(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out) = 0;
  virtual void handle(std::uint64_t seq, const atlas::wire::CancelOrder &m, Frames &out) = 0;
  void handle(std::uint64_t seq, const atlas::wire::OrderStatus &m, Frames &out);
  void handle(std::uint64_t seq, const atlas::wire::ReplayReports &m, Frames &out);
  void handle(std::uint64_t seq, const atlas::wire::AccountSnapshotRequest &m, Frames &out);

  GatewayConfig config_;
  std::shared_ptr<const atlas::Catalog> catalog_;
  std::shared_ptr<Account> account_;
  std::string capabilities_;
  TokenBucket new_order_credits_, control_credits_;
  atlas::wire::Hash digest_{};
  bool connected_ = false, must_close_ = false, stopped_ = false;
  SimTime now_ = 0, last_inbound_ = 0, last_send_ = 0;
  std::optional<atlas::wire::Id> session_id_, client_id_;
  std::uint64_t next_inbound_ = 1, last_outbound_ = 0, last_report_ = 0;
  std::uint64_t next_id_ = 1, next_heartbeat_ = 1;
  std::deque<atlas::wire::Hash> inbound_hashes_; // newest applied inbound frames, for duplicates
  std::deque<atlas::wire::OriginalReport> retained_;
  std::uint64_t evicted_through_ = 0; // highest report sequence no longer retained
  struct Unfenced {
    atlas::wire::Id child;
    std::uint64_t terminal_report;
    std::optional<atlas::wire::Id> node; // latest public trace stage
  };
  std::vector<Unfenced> unfenced_;
  std::optional<atlas::wire::EconomicGroup> last_group_; // latest uncorrected client execution
  StageTrace *trace_ = nullptr;
  // The order or cancel in the frame being handled, and its latest trace stage.
  struct Traced {
    atlas::wire::Id child, request, node;
  };
  std::optional<Traced> traced_;
};

// One futures market segment. The catalog permits only IOC orders on the instruments matched here,
// so every accepted order is terminal when its command completes and client orders never rest.
class SegmentGateway : public Gateway {
public:
  SegmentGateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                 SegmentEngine &engine, std::shared_ptr<FuturesAccount> account);

  // Simulator truth: every client order with what the engine did, hidden sources included.
  std::function<void(const ClientOrder &, const EngineResult &, SimTime)> on_match;

private:
  using Gateway::handle;
  void handle(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out) override;
  void handle(std::uint64_t seq, const atlas::wire::CancelOrder &m, Frames &out) override;
  std::vector<std::uint8_t> execution(const ClientOrder &order, const atlas::InstrumentSpec &spec,
                                      const Execution &e, std::int64_t fee_change);
  // Leg prices of a direct strategy trade, in leg order, by the strategy's allocation policy.
  std::vector<atlas::Rational> direct_leg_prices(const atlas::InstrumentSpec &spec,
                                                 const atlas::Rational &price) const;
  // Last trade, else midpoint, else the frozen reference.
  atlas::Rational anchor_price(const atlas::InstrumentSpec &leg) const;

  SegmentEngine &engine_;
  std::shared_ptr<FuturesAccount> futures_;
};

} // namespace marketlab
