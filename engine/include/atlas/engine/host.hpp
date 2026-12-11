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
//   `reached_running` is latched while `trading_ready` is live (every gate holds now),
//   `failed_gates` names every gate breaking it (`failed_required_owners` the owners);
//   `readiness.gates` lines keep recording gate changes after RUNNING (bounded, see
//   ReadinessLinePolicy and ReadinessDriver) and once more at stop.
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
#include <functional>
#include <integration/core_gateway_port.hpp>
#include <map>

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

// Severity rank used for `worst_synchronization_state`, least to most severe: LIVE,
// APPLYING_SUCCESSORS, SNAPSHOT_PENDING, GAP_DETECTED, UNSYNCHRONIZED, FAILED. A value
// outside the enumeration ranks above FAILED (fail closed: it is never hidden).
int synchronization_severity(contracts::SynchronizationState state) noexcept;

// One receiver availability withdrawal as the host retains it. It is needed because a
// withdrawal that discards no material event, such as a recovery that ends
// RECOVERY_EXHAUSTED after a post-RUNNING incremental loss, leaves `unrecovered_gaps`
// empty. Observability only: availability and readiness are decided by the receiver and
// the gates, never by this record.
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
// Why one receiver owner is unavailable, retained by the host while it stays unavailable
// (one bounded record per owner, never a history; cleared when the owner is available
// again, the earlier withdrawals staying in their `market.commit` lines).
struct OwnerUnavailability {
  // The first withdrawal since the owner was last available: the root cause. Later
  // re-records (AUX_FRESHNESS while FAILED, an UNREPAIRED_GAP after RECOVERY_EXHAUSTED)
  // never replace it.
  OwnerWithdrawal cause;
  // The most recent withdrawal (the documented `withdrawal` field).
  OwnerWithdrawal latest;
  // The most severe synchronization state any of those withdrawals left (by
  // synchronization_severity), so FAILED stays visible even if a later withdrawal leaves
  // a milder state (the receiver keeps FAILED sticky since T9f; this is defensive).
  contracts::SynchronizationState worst = contracts::SynchronizationState::unsynchronized;
};
// The owner's record after one receiver application. An owner available after the
// application has none. Otherwise each of the application's `invalidations`, in order,
// is folded in stamped `applied_ns`: the first one since the owner was last available
// becomes `cause`, every one replaces `latest` and raises `worst`. An application that
// withdraws nothing keeps `retained`, so an owner that has never been available
// (startup) has none until a withdrawal names a reason.
std::optional<OwnerUnavailability>
next_owner_unavailability(std::optional<OwnerUnavailability> retained,
                          std::span<const market_data::AvailabilityChange> invalidations,
                          std::int64_t applied_ns, bool available);
// The host's per-owner map after one receiver application of `owner`
// (next_owner_unavailability): set while a record remains, erased when none does.
// EngineHost::on_market calls exactly this.
void update_owner_unavailability(std::map<ChannelId, OwnerUnavailability> &records, ChannelId owner,
                                 std::span<const market_data::AvailabilityChange> invalidations,
                                 std::int64_t applied_ns, bool available);
// Export form of one withdrawal: null for none, else
// `{reason, applied_ns, clock: "LOCAL_MONOTONIC", synchronization_state}`.
nlohmann::json owner_withdrawal_json(const std::optional<OwnerWithdrawal> &withdrawal);
// One receiver owner's `markets` row of the readiness gates, read from its published
// store generation and reducer (either may be absent, e.g. an unadmitted owner):
// `{owner, available, validity, synchronization, synchronization_state, cut,
// unrecovered_gaps, withdrawal, cause, worst_synchronization_state}`. `available` is
// owner_gate_holds. `validity`/`synchronization` keep their integer encoding (0 with no
// generation); `synchronization_state` is its stable name, NONE with no generation.
// `withdrawal` (latest) and `cause` (first) have the owner_withdrawal_json shape;
// `worst_synchronization_state` is a name; all three are null while no record exists.
// Read-only.
nlohmann::json market_gate_row(ChannelId owner, const market_data::BookStore *store,
                               const market_data::ReceiverReducer *reducer,
                               const std::optional<OwnerUnavailability> &unavailability);
// One receiver owner's book rows for `status` and projection.json (EngineHost::books
// concatenates them in owner order), read from its published store generation and
// reducer; none without a generation. One row per instrument that has a level or an
// unrecovered gap: `{owner, instrument, validity, synchronization_state, cut, sides,
// withdrawal, cause}` plus `unrecovered_gap` (its reason) when one names the book.
// `withdrawal` and `cause` are the owner's, exactly as on its market_gate_row (latest and
// first withdrawal since it was last available, owner_withdrawal_json shape): a withdrawn
// owner keeps its last depth diagnostically, so the rows must say it is stale; both are
// null while no record exists (the owner is available, or was never withdrawn).
// Read-only.
nlohmann::json owner_book_rows(ChannelId owner, const market_data::BookStore *store,
                               const market_data::ReceiverReducer *reducer,
                               const std::optional<OwnerUnavailability> &unavailability);

// How many receiver I/O fault rows `status` and run.json's `receiver_seal` show.
inline constexpr std::size_t kExportedIoFaults = 16;
// Export form of the receiver I/O fault evidence, as the fields of the object it is
// merged into: `io_fault_count` (exact total of every fault recorded), `io_fault_counts`
// (exact count per error name, every IoError except NONE always present, NONE only if
// nonzero, so the values sum to `io_fault_count`) and `io_faults` (the first
// kExportedIoFaults rows in recording order, `{error, detail, channel | null,
// loss_generation}`). Consumers count faults from the counts, never from the rows.
nlohmann::json io_fault_fields(const market_data::IoFaultSummary &faults);
// run.json's `receiver_seal`: `{success, reason, packets}` from the receiver's seal
// verdict and reactor seal, `releases_deferred` (core releases deferred during the run;
// MarketSeal::releases), plus the io_fault_fields of the whole run's faults (taken after
// the reactor sealed, so a DRAIN_INCOMPLETE or a leaked deferred release is included).
nlohmann::json receiver_seal_json(const MarketSeal &seal);

// The market gate of one receiver owner: its store exists and publishes an available
// generation. The one owner rule of startup readiness, live readiness and the rows.
bool owner_gate_holds(const market_data::BookStore *store) noexcept;

// The structured inputs of every readiness gate at one moment, collected by the host
// (EngineHost::gate_inputs) and evaluated by the free functions below, so the rule that
// admits RUNNING, the live `trading_ready` and `failed_gates` cannot drift apart.
struct GateInputs {
  struct Owner {
    ChannelId owner;
    bool holds = false; // owner_gate_holds
  };
  struct Session {
    std::size_t slot = 0;
    bool known = false; // the core has a row for the session
    bool core_ready = false, frozen = false, gap = false;
    bool gateway_ready_new = false; // the gateway session is READY_NEW
  };
  std::vector<Owner> owners;          // every configured receiver owner
  std::vector<bool> plants_published; // per ticker plant: publication revision > 0
  std::vector<Session> sessions;      // every configured gateway session, in slot order
  // The core's latched account fence (CoreState::account_fenced): while set, admit_parent
  // refuses every submission 503 ACCOUNT_FENCED, so trading cannot be ready.
  bool account_fenced = false;
  bool journal_ok = true, export_ok = true;
  execution::RunLifecycle lifecycle = execution::RunLifecycle::configured;
};
// Every gate failing now, in a fixed order: `owner:<id>`, `plant:<index>`,
// `session:<slot>:missing|not_ready|frozen|gap|gateway` (each failing part of a session),
// `account:fenced` (the core's latched account fence), `writer:journal` (core journal),
// `writer:events` (export), and `lifecycle` when the core is not RUNNING. Empty exactly
// when trading could be ready.
std::vector<std::string> failed_gates(const GateInputs &inputs);
// The startup rule that admits READY/RUNNING: every gate except the lifecycle (which is
// not RUNNING yet by definition) holds. ReadinessDriver::check applies exactly this.
bool startup_gates_hold(const GateInputs &inputs);
// Whether trading is ready now, as opposed to whether RUNNING was ever reached: RUNNING
// was reached (latched) and no gate fails now (failed_gates empty, so the core is still
// RUNNING -- not stopping, draining, sealed or failed -- and every startup gate holds
// again). Observability only: the core lifecycle, dispatch gating and per-instrument
// withdrawal are unchanged. EngineHost::trading_ready is exactly this.
bool live_trading_ready(bool reached_running, const GateInputs &inputs);
// Owner ids whose market gate does not hold, in owner order. Every configured receiver
// owner is required, the same rule as startup readiness.
nlohmann::json failed_required_owners(const GateInputs &inputs);
// The readiness gates snapshot (`gates()`) from its rows and the gate inputs: adds
// `writers_ok`, `lifecycle` (name), `trading_ready` (live_trading_ready), the latched
// `reached_running`, `failed_required_owners` and `failed_gates`.
nlohmann::json compose_gates(nlohmann::json markets, nlohmann::json tickers,
                             nlohmann::json sessions, const GateInputs &inputs,
                             bool reached_running);
// The `projection.json` document: the final projection, the books and the final owner
// rows (`markets`, taken from the `gates` snapshot). EngineHost::stop writes exactly this.
nlohmann::json projection_document(nlohmann::json projection, nlohmann::json books,
                                   const nlohmann::json &gates);
// Change signature of one gates snapshot, deciding when a `readiness.gates` line is due.
// Before RUNNING it is the snapshot itself with each plant's publication revision reduced
// to "has published" (the rule since the first readiness export). Once `reached_running`
// it also drops every per-packet or per-report field -- owner `cut`, the `applied_ns` of
// `withdrawal` and `cause`, plant `direct_rows`, session `applied`/`acked` -- so a line
// records a state change (availability, synchronization, gap list, withdrawal or cause
// reason/state, worst state, session state including `frozen`/`gap`, writers, lifecycle,
// readiness, failed gates) and never steady market or order flow. A same-reason
// withdrawal re-record (e.g. repeated AUX_FRESHNESS while FAILED) only moves
// `applied_ns`, so it does not change the signature after RUNNING.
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
  // Whether a line carrying `signature` is due at `now_ns`; records it if so. `flush`
  // ignores the spacing (used once at stop, so a deferred change is not lost), never the
  // equality: an unchanged state is never emitted.
  bool offer(const std::string &signature, bool post_running, std::int64_t now_ns,
             bool flush = false);

private:
  std::string last_signature_;
  std::optional<std::int64_t> last_emit_ns_;
};

// The host's readiness reporting and the RUNNING transition, driven from the core thread.
// EngineHost::turn calls poll() unconditionally and EngineHost::stop calls flush(); the
// host supplies its components through Hooks. Kept apart from EngineHost so the order
// and cadence the host actually runs are testable without a live simulator.
class ReadinessDriver {
public:
  // Gate checks happen at most once per interval (they walk every owner and session).
  static constexpr std::int64_t kCheckIntervalNs = 20'000'000;
  struct Hooks {
    std::function<nlohmann::json()> snapshot; // the gates snapshot (EngineHost::gates)
    std::function<GateInputs()> inputs;       // EngineHost::gate_inputs
    // Apply READY then RUNNING to the core: none when READY was refused (nothing is
    // exported), else whether RUNNING committed.
    std::function<std::optional<bool>()> start_running;
    std::function<void(std::int64_t now_ns, const nlohmann::json &gates)> emit_gates;
    std::function<void(bool running)> emit_running;
  };
  // One turn: a check when the interval has passed since the last one, before AND after
  // RUNNING (after RUNNING a later degradation or recovery must still reach the export).
  // Returns whether a check ran.
  bool poll(std::int64_t now_ns, const Hooks &hooks);
  // One check, in this order: export a `readiness.gates` line if one is due
  // (ReadinessLinePolicy over readiness_signature); then, only before RUNNING and only
  // when startup_gates_hold, start RUNNING and export `readiness.running`. After RUNNING
  // it only reports: the core stays RUNNING whatever the gates show.
  void check(std::int64_t now_ns, const Hooks &hooks);
  // Stop: export the current gates once if they differ from the last line, ignoring the
  // post-RUNNING spacing, so a change deferred when the run ends is not lost. Returns
  // whether a line was exported.
  bool flush(std::int64_t now_ns, const Hooks &hooks);
  // Whether RUNNING was ever reached (latched).
  bool reached_running() const noexcept { return reached_; }

private:
  ReadinessLinePolicy lines_;
  std::optional<std::int64_t> last_check_ns_;
  bool reached_ = false;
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
  // Whether trading is ready now (live_trading_ready over gate_inputs()): RUNNING was
  // reached, the core is still RUNNING and every readiness gate holds at this moment.
  // The CLI's `wait-ready` waits on this.
  bool trading_ready() const;
  // Whether the host has ever moved the core to RUNNING (latched; never cleared).
  bool reached_running() const noexcept { return readiness_.reached_running(); }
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
  // The hooks through which ReadinessDriver reads gates and moves the core to RUNNING.
  ReadinessDriver::Hooks readiness_hooks();
  // Every readiness gate's structured input at this moment (owners, plants, sessions,
  // writers, core lifecycle).
  GateInputs gate_inputs() const;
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
  // Retained unavailability record of one owner, if it has one (see unavailable_).
  std::optional<OwnerUnavailability> unavailability(ChannelId owner) const;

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
  bool started_ = false, connected_ = false, stopped_ = false;
  bool candidates_dirty_ = false, plants_dirty_ = true, holds_dirty_ = true;
  // Most recent planner explanations, oldest first (bounded).
  std::deque<nlohmann::json> planner_decisions_;
  // Exported `parent.references` bodies (frozen Pref per parent), bounded.
  std::deque<nlohmann::json> parent_references_;
  std::int64_t last_lifecycle_ns_ = 0, started_ns_ = 0;
  std::uint64_t gateway_events_ = 0;
  // Readiness export cadence/lines and the latched RUNNING transition; its hooks are
  // built once at start().
  ReadinessDriver readiness_;
  ReadinessDriver::Hooks readiness_hooks_;
  // Unavailability record of every currently unavailable receiver owner that has one
  // (update_owner_unavailability); at most one entry per configured owner.
  std::map<ChannelId, OwnerUnavailability> unavailable_;
};

} // namespace atlas::engine
