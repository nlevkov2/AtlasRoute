// AtlasRoute engine host: composition, readiness, command handling and shutdown.
//
// Purpose and responsibilities
//   EngineHost assembles the real engine components for one run and drives them from a
//   single core thread (the core policy and initial ledger state come from
//   assemble_core, assembly.hpp, shared with journal replay):
//     * configuration: the engine config (config.hpp), the shared contract bundle the
//       simulator publishes under, and the receiver run binding (which must name this
//       executing binary/build);
//     * market data: the embedded receiver (MarketFeed) bound to the simulator's native
//       multicast/unicast feed, its committed outputs feeding (a) the ticker plant(s) and
//       (b) the receiver->core bridge (public cuts and availability withdrawals);
//     * candidates: CandidatePublisher projects every live parent through the plant and
//       publishes trusted CandidateViews into the core (withdrawals in their own input);
//     * core: CoreRuntime with the REAL LedgerFinancialPort, a file-backed core journal,
//       the gateway port over the real order-gateway Client (one Client, one session per
//       configured segment endpoint, each sequenced independently by the gateway);
//     * planning: PlannerWorker on its own thread with bounded job/result lanes;
//     * timers: core due timers, receiver timers (inside MarketFeed::turn) and the plant's
//       lifecycle (UTC) clock;
//     * observability: JSONL export, receiver journal (ATJR v2), core journal (ATJR v6
//       kind 4), and final projections written to the run directory.
//
// Readiness (fail closed)
//   The host never forces readiness. The core is moved to READY then RUNNING only after
//   every gate holds at once: every receiver owner publishes an available (VALID/LIVE)
//   generation, every ticker plant has published, every configured gateway session is
//   READY in the core (reconciled, not frozen, no gap) and READY_NEW in the gateway, and
//   no durable writer has failed. A later loss of market data withdraws candidates (the
//   bridge and the publisher), so no new order can be authorized on stale data. The core
//   stays RUNNING then (other segments keep trading), but readiness reports the truth:
//   `reached_running` is latched while `trading_ready` is live (every gate holds now) and
//   `failed_required_owners` names the owners breaking it; `readiness.gates` lines keep
//   recording gate changes after RUNNING (bounded, see ReadinessLinePolicy).
//
// Clock scope
//   Every engine timestamp (core admission, adapter clock, receiver reactor, export t_ns)
//   is the same steady clock (clock id 3, epoch 1, LOCAL_MONOTONIC). The core computes
//   activation `not_after_ns` from its admission time and the gateway adapter compares it
//   with the same clock, as the gateway seam requires. The plant's lifecycle clock is host
//   CLOCK_REALTIME, recorded in the export as a labelled UTC reading.
//
// Threads
//   Core thread: every public method. Other threads: the receiver reactor, the engine I/O
//   reactor (gateway), the planner worker and the bounded file writers -- each internal
//   to its component and communicating through bounded lanes.
#pragma once
#include <atlas/engine/assembly.hpp>
#include <atlas/engine/candidates.hpp>
#include <atlas/engine/commands.hpp>
#include <atlas/engine/config.hpp>
#include <atlas/engine/export.hpp>
#include <atlas/engine/market_feed.hpp>
#include <atlas/engine/planner_worker.hpp>
#include <atlas/engine/writer.hpp>
#include <atlas/engine_io/host.hpp>
#include <atlas/execution/core_runtime.hpp>
#include <atlas/execution/ledger_financial_port.hpp>
#include <atlas/order_gateway/client.hpp>
#include <atlas/order_gateway/core_port.hpp>
#include <deque>
#include <integration/core_gateway_port.hpp>

namespace atlas::engine {

// One parent submission from the CLI.

// Result of one command, printed by the CLI as one JSON line.
struct CommandReply {
  bool ok = false;
  std::string code;
  nlohmann::json detail;
};

// What one gateway-originated core input names, captured before the core applies it
// (the core may erase the state needed to read it, e.g. a completed fragment group).
struct GatewayInputIdentity {
  // Report frame: its session and the child its payload names (for an execution
  // fragment, the child of the economic group this fragment completes; none otherwise).
  std::optional<SessionKey> session;
  std::optional<ChildId> claimed;
  // Transport outcome: the activation it reports on.
  std::optional<execution::ActivationId> activation;
};
// Identity of `body` against the core state it is about to be applied to.
GatewayInputIdentity gateway_input_identity(const execution::CoreState &state,
                                            const execution::CoreInputBody &body);
// The child the core accepted one gateway input as, from the decision for that input
// and the state after it: a report frame the core applied (or recognized as already
// applied) for a child it knows on that session, or a transport outcome of a known
// activation. Refused, quarantined, buffered and no-op decisions resolve to none, as do
// events the input caused for other children (for example a session freeze withdrawing
// an undelivered child).
std::optional<ChildId> core_input_child(const execution::CoreState &state,
                                        const GatewayInputIdentity &identity,
                                        const execution::CoreDecision &decision);
// Export `child` of one gateway event: the single child its inputs resolved to, else "".
std::string resolved_child_hex(std::span<const std::optional<ChildId>> children);

// One discarded material receiver event no installed recovery has covered yet (read-only
// view of the receiver's own record; see market_data/receiver.hpp).
using UnrecoveredGap = market_data::ReceiverReducer::UnrecoveredGap;
// Export form of one receiver owner's unrecovered gaps, in the receiver's discard order:
// `[{instrument: hex | null, packet, reason}]`, a null instrument naming the whole
// channel. An empty array means the receiver holds no gap. Observability only: the
// owner's availability is decided by the receiver, never by this list.
nlohmann::json unrecovered_gaps_json(std::span<const UnrecoveredGap> gaps);
// Reason code of the gap that makes `instrument`'s book unproven: its own gap, else a
// channel-wide gap; none when neither exists. The first matching gap in discard order
// wins, which is the earliest loss a covering recovery must reach.
std::optional<std::string> unrecovered_gap_reason(std::span<const UnrecoveredGap> gaps,
                                                  const InstrumentId &instrument);

// Stable export name of a receiver synchronization state: UNSYNCHRONIZED, LIVE,
// GAP_DETECTED, SNAPSHOT_PENDING, APPLYING_SUCCESSORS or FAILED (the names the receiver's
// trace adapter writes). A value outside the enumeration renders UNKNOWN rather than
// borrowing a real state's name.
const char *synchronization_state_name(contracts::SynchronizationState state) noexcept;

// Why one receiver owner is unavailable: its most recent availability withdrawal, which
// the host retains (one bounded record per owner, never a history) while the owner stays
// unavailable. It is needed because a withdrawal that discards no material event, such
// as a recovery that ends RECOVERY_EXHAUSTED after a post-RUNNING incremental loss,
// leaves `unrecovered_gaps` empty. Observability only: availability and readiness are
// decided by the receiver and the gates, never by this record.
struct OwnerWithdrawal {
  // AvailabilityChange::reason, e.g. GAP_DETECTED, RECOVERY_EXHAUSTED, AUX_FRESHNESS.
  std::string reason;
  // Engine steady-clock time (LOCAL_MONOTONIC, clock id 3 epoch 1) of the receiver
  // application that withdrew the owner: the `linkage.applied_ns` that is also the `t_ns`
  // of that application's `market.commit` line.
  std::int64_t applied_ns = 0;
  // Synchronization state the withdrawal left the owner in (AvailabilityChange).
  contracts::SynchronizationState synchronization = contracts::SynchronizationState::unsynchronized;
};
// The owner's retained withdrawal after one receiver application. An owner available
// after the application has none (a restoration clears the record: the export then
// reports `withdrawal: null`, and the earlier withdrawal stays in its `market.commit`
// line). Otherwise the last of the application's `invalidations` replaces the record,
// stamped `applied_ns`; an application that withdraws nothing keeps `retained`, so an
// owner that has never been available (startup) has none until a withdrawal names a
// reason.
std::optional<OwnerWithdrawal>
next_owner_withdrawal(std::optional<OwnerWithdrawal> retained,
                      std::span<const market_data::AvailabilityChange> invalidations,
                      std::int64_t applied_ns, bool available);
// Export form of a retained withdrawal: null for none, else
// `{reason, applied_ns, clock: "LOCAL_MONOTONIC", synchronization_state}`.
nlohmann::json owner_withdrawal_json(const std::optional<OwnerWithdrawal> &withdrawal);
// One receiver owner's `markets` row of the readiness gates, read from its published
// store generation and reducer (either may be absent, e.g. an unadmitted owner):
// `{owner, available, validity, synchronization, synchronization_state, cut,
// unrecovered_gaps, withdrawal}`. `validity`/`synchronization` keep their integer
// encoding (0 with no generation); `synchronization_state` is its stable name, NONE
// with no generation. Read-only.
nlohmann::json market_gate_row(ChannelId owner, const market_data::BookStore *store,
                               const market_data::ReceiverReducer *reducer,
                               const std::optional<OwnerWithdrawal> &withdrawal);

// Whether trading is ready now, as opposed to whether RUNNING was ever reached: the host
// has moved the core to RUNNING (`reached_running`, latched), the core is still RUNNING
// (not stopping, draining, sealed or failed) and every startup readiness gate holds
// again at this moment (`gates_hold`, the same rule that admitted RUNNING). Observability
// only: the core lifecycle, dispatch gating and per-instrument withdrawal are unchanged.
bool live_trading_ready(bool reached_running, execution::RunLifecycle lifecycle,
                        bool gates_hold) noexcept;
// Owner ids of the `markets` gate rows whose gate does not hold (`available` false), in
// row order. Every configured receiver owner is required, the same rule as startup
// readiness, so a non-empty list alone makes `trading_ready` false.
nlohmann::json failed_required_owners(const nlohmann::json &markets);
// The readiness gates snapshot (`gates()`) from its parts: adds `trading_ready`,
// `reached_running` and `failed_required_owners` (derived from `markets`).
nlohmann::json compose_gates(nlohmann::json markets, nlohmann::json tickers,
                             nlohmann::json sessions, bool writers_ok, std::string lifecycle,
                             bool reached_running, bool trading_ready);
// Change signature of one gates snapshot, deciding when a `readiness.gates` line is due.
// Before RUNNING it is the snapshot itself with each plant's publication revision reduced
// to "has published" (the rule since the first readiness export). Once `reached_running`
// it also drops every per-packet or per-report field -- owner `cut`, the withdrawal's
// `applied_ns`, plant `direct_rows`, session `applied`/`acked` -- so a line records a
// state change (availability, synchronization, gap list, withdrawal reason or state,
// session state, writers, lifecycle, readiness) and never steady market or order flow.
// A same-reason withdrawal re-record (e.g. repeated AUX_FRESHNESS while FAILED) only
// moves `applied_ns`, so it does not change the signature after RUNNING.
std::string readiness_signature(const nlohmann::json &gates);

// When a `readiness.gates` line is emitted. Before RUNNING: on every signature change, at
// the host's gate-check cadence (unchanged behaviour). After RUNNING: on a signature
// change too, but at most one line per kPostRunningSpacingNs; a change inside the window
// is deferred, not dropped (the last emitted signature is kept, so the next offer after
// the window emits the then-current state). This bounds a flapping owner (repeated
// hole/repair cycles on a lossy feed) to a few lines per second.
class ReadinessLinePolicy {
public:
  static constexpr std::int64_t kPostRunningSpacingNs = 250'000'000;
  // Whether a line carrying `signature` is due at `now_ns`; records it if so.
  bool offer(const std::string &signature, bool post_running, std::int64_t now_ns);

private:
  std::string last_signature_;
  std::optional<std::int64_t> last_emit_ns_;
};

class EngineHost {
public:
  struct Options {
    EngineConfig config;
    std::filesystem::path run_dir;
    PlannerFactory planner;
    std::string invoked; // argv[0], identity fallback when /proc is absent
  };

  // Load, admit and assemble every component; opens no socket.
  static Result<std::unique_ptr<EngineHost>, std::string> create(Options options);
  ~EngineHost();
  EngineHost(const EngineHost &) = delete;
  EngineHost &operator=(const EngineHost &) = delete;

  // Start writers, the planner worker, the receiver (binds market sockets) and the I/O
  // reactor. Gateway sessions are not connected yet (see connect()).
  Result<bool, std::string> start();
  // Enqueue the gateway connects for every configured session.
  bool connect();
  // One bounded core-thread turn; returns whether anything was applied.
  bool turn();
  // Whether trading is ready now (live_trading_ready): RUNNING was reached, the core is
  // still RUNNING and every readiness gate holds at this moment. The CLI's `wait-ready`
  // waits on this.
  bool trading_ready() const;
  // Whether the host has ever moved the core to RUNNING (latched; never cleared).
  bool reached_running() const noexcept { return running_; }
  // Current gate states (for status and the readiness export).
  nlohmann::json gates() const;

  CommandReply submit(const SubmitCommand &command);
  CommandReply cancel(const std::string &instruction);
  // Terminal state of a parent by instruction id, if it exists and is terminal.
  std::optional<std::string> terminal_outcome(const std::string &instruction) const;
  nlohmann::json status() const;
  // Bounded stop: shutdown the core (cancel/fence), drain, stop gateway and receiver,
  // seal journals, write projections and run.json. Returns the run summary.
  nlohmann::json stop(std::int64_t drain_ns);

private:
  explicit EngineHost(Options options);
  // Apply one core input stamped with the shared monotonic clock; post-commit duties.
  execution::CoreDecision apply(execution::CoreInputBody body, execution::Producer producer,
                                std::int64_t first_byte_ns = 0, std::int64_t final_byte_ns = 0);
  // Post-commit: gateway ack, jobs to the worker, export decision and public events.
  void after_commit(const execution::CoreInput &input, const execution::CoreDecision &decision);
  // Receiver application: plant ingestion, bridge cut/withdrawal into the core, export.
  void on_market(const OwnerApplication &application);
  // Republish candidates from the plants for every live parent.
  void publish_candidates();
  // Install the committed source-hold overlay into every plant when it changed.
  void publish_holds();
  // Export a `readiness.gates` line when the gate signature changes (also after RUNNING,
  // bounded by ReadinessLinePolicy); before RUNNING, move the core to READY/RUNNING once
  // every gate holds.
  void check_readiness();
  // Every startup readiness gate holds at this moment (owners, plants, sessions, writers).
  bool gates_hold() const;
  // Exact projection of positions, fees, reservations, orders and books.
  nlohmann::json projection() const;
  nlohmann::json books() const;
  // Export rows of a dispatched job's actions (see host.cpp).
  nlohmann::json dispatched_actions(const contracts::PlanningJob &job) const;
  // Export and retain one planner explanation (worker output).
  void on_planner_decision(const PlannerDecision &decision);
  // Plant-side copy and direct-row gate of every basic ticker instrument (diagnostics).
  nlohmann::json ticker_inputs() const;
  const execution::CoreState &state() const;
  // Retained withdrawal of one owner, if it has one (see withdrawals_).
  std::optional<OwnerWithdrawal> withdrawal(ChannelId owner) const;

  Options options_;
  std::shared_ptr<const SharedContractBundle> bundle_;
  std::shared_ptr<const Catalog> catalog_;
  std::shared_ptr<order_gateway::ClientSettings> settings_;
  std::unique_ptr<execution::PermitTable> permits_;
  std::unique_ptr<order_gateway::integration::CorePermitClaimer> claimer_;
  // The reactor host outlives the client attached to it.
  std::unique_ptr<engine_io::EngineIoHost> io_host_;
  std::unique_ptr<order_gateway::Client> client_;
  std::unique_ptr<order_gateway::core_port::CorePortAdapter> adapter_;
  std::unique_ptr<order_gateway::integration::CoreGatewayPort> port_;
  execution::LedgerFinancialPort finance_;
  execution::RuntimePolicyV1 policy_;
  // Planner the worker runs: "direct", "denomination" or "injected" (tests).
  std::string planner_name_;
  // Configured schedule plus the catalog's volume profiles (resolve_schedule).
  ScheduleConfig schedule_;
  std::unique_ptr<FileCoreJournal> journal_;
  std::unique_ptr<execution::CoreRuntime> core_;
  std::unique_ptr<MarketFeed> feed_;
  std::vector<std::unique_ptr<TickerService>> tickers_;
  std::unique_ptr<CandidatePublisher> publisher_;
  std::unique_ptr<PlannerWorker> worker_;
  std::unique_ptr<Exporter> export_;
  mutable std::shared_ptr<const execution::CoreState> held_root_;

  std::uint64_t input_counter_ = 0, plant_sequence_ = 0, hold_revision_ = 0;
  std::map<execution::Producer, std::uint64_t> owner_sequences_;
  std::vector<std::uint64_t> acked_;
  std::deque<execution::PlanningJobEffect> pending_jobs_;
  std::vector<contracts::CoreOutcome> outcomes_;
  std::uint64_t exported_events_ = 0;
  std::string hold_signature_;
  bool started_ = false, connected_ = false, running_ = false, stopped_ = false;
  bool candidates_dirty_ = false, plants_dirty_ = true, holds_dirty_ = true;
  std::int64_t last_gate_check_ns_ = 0;
  // Most recent planner explanations, oldest first (bounded).
  std::deque<nlohmann::json> planner_decisions_;
  // Exported `parent.references` bodies (frozen Pref per parent), bounded.
  std::deque<nlohmann::json> parent_references_;
  std::int64_t last_lifecycle_ns_ = 0, started_ns_ = 0;
  std::uint64_t gateway_events_ = 0;
  // When the next `readiness.gates` line is due (signature changes, spaced after RUNNING).
  ReadinessLinePolicy gate_lines_;
  // Retained withdrawal of every currently unavailable receiver owner that has one
  // (next_owner_withdrawal); at most one entry per configured owner.
  std::map<ChannelId, OwnerWithdrawal> withdrawals_;
};

} // namespace atlas::engine
