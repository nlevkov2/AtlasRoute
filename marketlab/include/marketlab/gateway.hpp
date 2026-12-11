// LAB gateway sessions, immutable command identity and financial execution admission.
// V2 futures stage matches and all economic groups before consuming live books or
// posting an account. Historical wire fill counters remain unchanged on corrections.
#pragma once
#include "marketlab/account.hpp"
#include "marketlab/event_kernel.hpp"
#include "marketlab/option_activation.hpp"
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
  // Largest account snapshot served; v2 runs use the admitted recovery bytes.
  std::size_t recovery_bytes = atlas::wire::kRecoverySnapshotBytes;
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
// RFQ starts option activation on a segment that trades options, and CreateUDS resolves a
// recognized option shape to its listed definition there; elsewhere both are rejected.
class Gateway {
public:
  // Pin session identities, retained account ownership and bounded command credits.
  Gateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
          std::shared_ptr<Account> account, std::string_view capabilities);
  // Release session-owned retention after transport shutdown.
  virtual ~Gateway() = default;
  // Pin session identities, retained account ownership and bounded command credits.
  Gateway(const Gateway &) = delete;
  // Prevent copying an owner whose transports, accounts or iterators have stable identity.
  Gateway &operator=(const Gateway &) = delete;

  // `observed`: when the frame arrived, if it then waited for its turn; only the g0 stage uses it.
  Frames on_frame(std::span<const std::uint8_t> frame, SimTime now,
                  std::optional<SimTime> observed = {});
  // Apply heartbeat deadlines and session liveness without inventing exchange fills.
  Frames on_timer(SimTime now); // heartbeats and missed-heartbeat disconnect
  // Mark transport uncertainty while retaining accepted commands and economic history.
  void on_disconnect();

  // Call once all trades so far are published: `cut` ends their market-data event. Returns one
  // PublicationFence per order that traded and has become terminal. The client may clear
  // consumed-liquidity holds only after committing public data through the cut, never on the fence
  // alone.
  Frames fence(const atlas::wire::ChannelCut &cut);
  // Fence all selected publication formats at their own complete-event cuts.
  Frames fence(const std::vector<atlas::wire::ChannelCut> &cuts);

  // Optional stage recording; `trace` must outlive the gateway.
  void trace(StageTrace *trace) { trace_ = trace; }
  // Call the result when the last frame's replies are handed to the socket (a1). May be empty.
  std::function<void()> submission() const;
  // Around publishing the last frame's trades: produced (m0), then handed to the sockets (m1).
  void published(atlas::wire::StageCode stage, const atlas::wire::ChannelCut &cut);

  // Correct the endpoint's latest client execution (spec §13.3): bust it, or with `price` replace
  // it at that quote, in whole units. Reverses its postings and settlements once; fees and the
  // historical wire fill counter stays. V2 reverses economic quantity separately;
  // legacy accounts retain their pinned reducer. Throws when no correction is possible.
  Frames correct(SimTime now, std::optional<atlas::Rational> price);
  // Fault FENCE_DROP: the next `count` children that would be fenced never are, so no
  // PublicationFence is sent, retained for replay or shown in a status reply.
  void drop_fences(std::uint32_t count) { drop_fences_ = count; }
  // Fault LATE_GROUP: repeat the endpoint's latest client execution under a new execution ID,
  // after its child's terminal report, raising the cumulative quantity. Posted like a real fill
  // and never fenced. Throws when there is no execution to repeat.
  Frames late_group(SimTime now);

  // Read logical owner time without consulting or changing wall-clock ordering.
  SimTime now() const { return now_; }
  // Read the admitted command-retention capacity used by transport framing.
  std::size_t command_capacity() const { return config_.limits.command_capacity; }
  // End of the run: refuse orders not seen before. Status, replay and snapshots keep working.
  void stop_admission() { stopped_ = true; }

  // Read session liveness without changing accepted child uncertainty.
  bool connected() const { return connected_; }
  // Report a session integrity failure requiring transport closure.
  bool must_close() const { return must_close_; } // after sending what on_frame returned
  // Read the next exact client sequence required by the session reducer.
  std::uint64_t next_inbound_sequence() const { return next_inbound_; }
  // Read the last retained report sequence for reconnect/replay cuts.
  std::uint64_t last_outbound_sequence() const { return last_outbound_; }
  // Hash chain over every frame produced, to compare a replay with its live run.
  const atlas::wire::Hash &output_digest() const { return digest_; }

protected:
  class TokenBucket {
  public:
    // Pin command rate and burst capacity in integer nanosecond token units.
    TokenBucket(std::int64_t per_second, std::int64_t burst);
    // Spend an admitted integer token credit at monotonic owner time.
    bool take(SimTime now);

  private:
    std::int64_t per_second_, burst_;
    std::int64_t nano_tokens_; // tokens * 1e9, so refill stays in integers
    SimTime last_ = 0;
  };

  // Encode and sequence one frame; report types are retained for replay.
  std::vector<std::uint8_t> send(atlas::wire::GatewayPayload payload);
  // Encode a bounded typed command rejection without matching or posting economics.
  std::vector<std::uint8_t> reject(atlas::wire::ReasonCode reason, std::string detail,
                                   std::uint64_t command_seq,
                                   std::optional<atlas::wire::Id> request = {},
                                   std::optional<atlas::wire::Id> child = {});
  // Refuse startup identity/configuration mismatch before session readiness.
  std::vector<std::uint8_t> refuse_handshake(atlas::wire::ReasonCode reason, std::string detail,
                                             std::uint64_t epoch);
  // Serialize retained native lifecycle/history separately from corrected economics.
  std::vector<std::uint8_t> order_report(const ClientOrder &order,
                                         std::optional<std::uint64_t> command_seq,
                                         std::optional<atlas::wire::Id> request);
  // Post an execution to the account and report it.
  atlas::wire::EconomicGroup cash_view(atlas::wire::EconomicGroup g) const;
  std::vector<std::uint8_t> post(const atlas::wire::EconomicGroup &group, std::int64_t fee_change);
  // The catalog instrument of a new order, or null after refusing it for a reason that holds on
  // every endpoint: unknown, elsewhere, stale or with a time in force it does not permit.
  const atlas::InstrumentSpec *order_instrument(std::uint64_t seq, const atlas::wire::NewOrder &m,
                                                Frames &out);
  // Whether this child ID is already known; if so, answers the duplicate or conflicting order.
  bool known_child(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out);
  // Retain one admitted child and its canonical semantic identity before reporting acceptance.
  ClientOrder &accept(std::uint64_t seq, const atlas::wire::NewOrder &m,
                      const atlas::InstrumentSpec &spec);
  // The order just became terminal in the report sent last: fence its trades, if any.
  void terminal(const ClientOrder &order);
  // Find this endpoint’s retained child without borrowing a different endpoint’s ownership.
  const ClientOrder *find_order(const atlas::wire::Id &child) const; // this endpoint's only
  // Allocate a nonreused producer-scoped identity or refuse exhausted counter space.
  atlas::wire::Id next_id();
  // Compute the catalog fee at historical cumulative quantity with exact rounding.
  std::int64_t cumulative_fee(const atlas::InstrumentSpec &spec, std::uint64_t quantity) const;
  // Record this causal gateway stage with the current owner identity and rejection context.
  void stage(atlas::wire::StageCode stage, std::string rejected = {}); // of the traced order
  // Validate exact run/config/session ownership before admitting client commands.
  void handle_connect(const atlas::wire::GatewayFrame &f, Frames &out);
  // Validate and reduce this typed gateway command within its session/account boundary.
  virtual void handle(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out) = 0;
  // Validate and reduce this typed gateway command within its session/account boundary.
  virtual void handle(std::uint64_t seq, const atlas::wire::CancelOrder &m, Frames &out) = 0;
  // RFQ and CreateUDS: refused unless the endpoint trades options.
  virtual void handle(std::uint64_t seq, const atlas::wire::RFQ &m, Frames &out);
  virtual void handle(std::uint64_t seq, const atlas::wire::CreateUDS &m, Frames &out);
  // Validate and reduce this typed gateway command within its session/account boundary.
  void handle(std::uint64_t seq, const atlas::wire::OrderStatus &m, Frames &out);
  // Validate and reduce this typed gateway command within its session/account boundary.
  void handle(std::uint64_t seq, const atlas::wire::ReplayReports &m, Frames &out);
  // Validate and reduce this typed gateway command within its session/account boundary.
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
  std::uint32_t drop_fences_ = 0;                        // FENCE_DROP fault budget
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
  // Bind the gateway to its single matching owner and authoritative futures account.
  SegmentGateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                 SegmentEngine &engine, std::shared_ptr<FuturesAccount> account);

  // Validate synthetic scripted/background matches with the same allocation rules as clients.
  void validate_match(std::uint32_t instrument, const OrderRequest &request,
                      const EngineResult &result) const;
  // Simulator truth: every client order with what the engine did, hidden sources included.
  std::function<void(const ClientOrder &, const EngineResult &, SimTime)> on_match;
  // The segment's option activation; set by its owner. Unset: RFQs are refused.
  OptionActivation *activation = nullptr;

private:
  using Gateway::handle;
  // Validate and reduce this typed gateway command within its session/account boundary.
  void handle(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out) override;
  // Validate and reduce this typed gateway command within its session/account boundary.
  void handle(std::uint64_t seq, const atlas::wire::CancelOrder &m, Frames &out) override;
  void handle(std::uint64_t seq, const atlas::wire::RFQ &m, Frames &out) override;
  void handle(std::uint64_t seq, const atlas::wire::CreateUDS &m, Frames &out) override;
  // Build and post one validated private economic group with its historical fee delta.
  std::vector<std::uint8_t> execution(const ClientOrder &order, const atlas::InstrumentSpec &spec,
                                      const Execution &e, std::int64_t fee_change);
  // Build one owned economic proposal without allocating IDs or posting the account.
  atlas::wire::EconomicGroup execution_group(const ClientOrder &order,
                                             const atlas::InstrumentSpec &spec,
                                             const Execution &execution,
                                             atlas::wire::Id execution_id) const;
  // Append the base and quote settlement amounts of one FX spot fill.
  void fx_settlements(atlas::wire::EconomicGroup &g, const atlas::InstrumentSpec &spec,
                      const Execution &e, bool sell, const atlas::Rational &price) const;
  // Validate supported prices, private precision, exposure and exact quote conservation.
  void validate_execution_group(const atlas::wire::EconomicGroup &group,
                                const atlas::InstrumentSpec &spec) const;
  // Leg prices of a direct strategy trade, in leg order, by the strategy's allocation policy.
  std::vector<atlas::Rational> direct_leg_prices(const atlas::InstrumentSpec &spec,
                                                 const atlas::Rational &price) const;
  // Last trade, else midpoint, else the frozen reference.
  atlas::Rational anchor_price(const atlas::InstrumentSpec &leg) const;

  SegmentEngine &engine_;
  std::shared_ptr<FuturesAccount> futures_;
  std::map<std::uint32_t, atlas::wire::Id> uds_; // created definitions: instrument, definition ID
};

} // namespace marketlab
