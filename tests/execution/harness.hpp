// Test-only doubles and fixture harness for the core runtime/OMS suites.
//
// Purpose: FakeFinance implements FinancialPort with immutable copy-on-prepare states,
// exact rational progress and per-operation failure injection; RecordingGateway
// implements GatewayPort and records every delivered activation/control/fence with a
// configurable outbox result; Harness binds a live CoreRuntime (permit table and
// in-memory journal included) and builds commands, market updates, worker results and
// gateway frames with the real wire codec.
// Ownership: tests only. These doubles stand in for the ledger/risk and gateway
// workstreams; passing suites prove core behavior against the interfaces, NOT
// integrated ledger, risk or gateway behavior.
#pragma once
#include <algorithm>
#include <atlas/execution/core_runtime.hpp>
#include <atlas/execution/replay.hpp>
#include <atlas/wire/codec.hpp>
#include <map>
#include <memory>
#include <ostream>
#include <set>

namespace atlas {
// Test printing of exact rationals (found by ADL from Boost.Test).
inline std::ostream &operator<<(std::ostream &out, const Rational &value) {
  return out << value.numerator() << '/' << value.denominator();
}
// Test printing of content hashes as lowercase hex.
inline std::ostream &operator<<(std::ostream &out, const ContentHash &value) {
  return out << hash_hex(value);
}
// Test printing of opaque identities as their hex spelling.
template <class Tag> std::ostream &operator<<(std::ostream &out, const OpaqueId<Tag> &value) {
  return out << value.hex();
}
} // namespace atlas

namespace atlas::execution::test {

// Immutable finance state of the double: mappings, executions and reservations.
struct FakeFinanceState final : FinanceState {
  struct Parent {
    Rational target, confirmed, historical;
    std::uint64_t revision{};
  };
  struct Child {
    ParentId parent;
    Rational per_native;
    std::int64_t quantity{}, historical{}, economic{};
    bool released{};
  };
  struct Execution {
    ChildId child;
    std::uint32_t version{};
    ContentHash content;
    std::int64_t quantity{};
    bool busted{};
  };
  std::uint64_t rev = 1;
  std::map<ParentId, Parent> parents;
  std::map<ChildId, Child> children;
  std::map<ExecutionId, Execution> executions;
  std::map<ReservationId, Rational> reservations;
  std::set<ChildId> possibly_sent; // ApplyTransport latches (never cleared)
  std::uint64_t generation = 1;    // finance dispatch generation (constant in the double)
  // Monotone revision of this state.
  std::uint64_t revision() const noexcept override { return rev; }
  // The double has no correction-driven dispatch generation gate.
  std::uint64_t dispatch_generation() const noexcept override { return generation; }
  // Digest over the revision and every mapped quantity.
  ContentHash digest() const noexcept override {
    std::string text = std::to_string(rev);
    for (const auto &[id, p] : parents)
      text += "|" + id.hex() + ":" + std::to_string(p.confirmed.numerator()) + "/" +
              std::to_string(p.confirmed.denominator());
    for (const auto &[id, ch] : children)
      text +=
          "|" + id.hex() + ":" + std::to_string(ch.historical) + ":" + std::to_string(ch.economic);
    return sha256(text);
  }
};

// FinancialPort double with injectable refusals (by operation kind, counted).
class FakeFinance final : public FinancialPort {
public:
  mutable std::map<FinanceOpKind, int> refuse_next; // remaining injected refusals per kind
  mutable std::size_t prepares{};
  mutable std::vector<FinanceOperation> seen;        // every op of every prepare, in order
  std::optional<Rational> reserve_cap;               // refuse reservations above this
  mutable std::optional<ParentId> fence_parent_next; // reported by the next prepare
  // Remaining injected account fences per operation kind (delta.account_fence).
  mutable std::map<FinanceOpKind, int> account_fence_next;

  // Fresh initial handle at revision 1.
  static FinanceStateHandle initial() { return std::make_shared<FakeFinanceState>(); }

  // Stage every op against a copy of the base; refuse the whole batch on any failure.
  Result<PreparedFinance, FinancialError> prepare(const FinanceStateHandle &base,
                                                  const FinancialTxnKey &key,
                                                  std::uint64_t expected_revision,
                                                  std::span<const FinanceOperation> ops,
                                                  const FinancialContext &) const override {
    using R = Result<PreparedFinance, FinancialError>;
    ++prepares;
    seen.insert(seen.end(), ops.begin(), ops.end());
    const auto &from = static_cast<const FakeFinanceState &>(*base);
    if (from.rev != expected_revision)
      return R::failure({"STALE_BASE", "", "", false});
    for (const auto &op : ops) {
      auto found = refuse_next.find(finance_op_kind(op));
      if (found != refuse_next.end() && found->second > 0) {
        --found->second;
        return R::failure({"INJECTED", finance_op_name(found->first), "", true});
      }
    }
    auto next = std::make_shared<FakeFinanceState>(from);
    FinancialDelta delta;
    std::set<ParentId> touched;
    std::set<ChildId> touched_children;
    for (const auto &op : ops) {
      std::string error;
      std::visit([&](const auto &o) { error = apply(*next, o, delta, touched, touched_children); },
                 op);
      if (!error.empty())
        return R::failure({error, "", "", false});
    }
    for (const auto &op : ops) {
      auto fence = account_fence_next.find(finance_op_kind(op));
      if (fence != account_fence_next.end() && fence->second > 0) {
        --fence->second;
        delta.account_fence = true;
      }
    }
    // A pure duplicate (or a transport latch that was already set) changes nothing:
    // return the unchanged base and revision.
    bool transport_only = std::all_of(ops.begin(), ops.end(), [](const FinanceOperation &op) {
      return std::holds_alternative<ApplyTransport>(op);
    });
    bool unchanged_latch =
        transport_only && next->possibly_sent.size() == from.possibly_sent.size();
    if ((delta.duplicate && touched.empty() && touched_children.empty()) || unchanged_latch) {
      PreparedFinance same;
      same.key = key;
      same.base_revision = same.new_revision = from.rev;
      same.next = base;
      same.digest = from.digest();
      same.delta = std::move(delta);
      return same;
    }
    if (fence_parent_next) {
      delta.fenced_parents.push_back(*fence_parent_next);
      fence_parent_next.reset();
    }
    next->rev = from.rev + 1;
    for (const auto &id : touched_children) {
      const auto &ch = next->children.at(id);
      delta.children.push_back(
          {id,
           ch.historical,
           ch.economic,
           exact(multiply(ch.per_native, exact(Rational::make(ch.economic)))),
           exact(multiply(ch.per_native, exact(Rational::make(ch.historical)))),
           {},
           true});
      touched.insert(ch.parent);
    }
    for (const auto &id : touched) {
      auto &p = next->parents.at(id);
      p.revision = next->rev;
      delta.parents.push_back({id, p.confirmed, p.historical, p.revision});
    }
    PreparedFinance prepared;
    prepared.key = key;
    prepared.base_revision = from.rev;
    prepared.new_revision = next->rev;
    prepared.digest = next->digest();
    prepared.delta = std::move(delta);
    prepared.next = std::move(next);
    return prepared;
  }
  // Check the prepared result extends exactly this base.
  c::Check validate(const PreparedFinance &prepared,
                    const FinanceStateHandle &base) const override {
    if (prepared.base_revision != base->revision())
      return c::invalid("STALE_PREPARED", "base", "prepared result does not extend base");
    return true;
  }
  // Minimal account view at the state's revision.
  c::AccountRiskSnapshot snapshot(const FinanceStateHandle &base) const override {
    c::AccountRiskSnapshot snapshot;
    snapshot.revision = base->revision();
    return snapshot;
  }
  // Gateway recovery joins are owned by the ledger workstream; the double refuses.
  Result<PreparedFinance, FinancialError>
  recover(const FinanceStateHandle &, const ValidatedFinancialRecovery &) const override {
    return Result<PreparedFinance, FinancialError>::failure(
        {"UNSUPPORTED_IN_DOUBLE", "", "", false});
  }
  // Return the staged delta of a prepared result.
  const FinancialDelta &describe(const PreparedFinance &prepared) const override {
    return prepared.delta;
  }

private:
  using S = FakeFinanceState;
  using Touched = std::set<ParentId>;
  using TouchedChildren = std::set<ChildId>;
  // Exact rational times an integer count.
  static Rational times(Rational a, std::int64_t n) {
    return exact(multiply(a, exact(Rational::make(n))));
  }
  // Each overload applies one op and returns an empty string or a refusal code.
  std::string apply(S &s, const BindParentMapping &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    if (s.parents.contains(o.parent))
      return "DUPLICATE_MAPPING";
    s.parents[o.parent] = {o.target, {}, {}, 0};
    return {};
  }
  // Replace a parent's mapped target.
  std::string apply(S &s, const AmendParentMapping &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    if (!s.parents.contains(o.parent))
      return "UNKNOWN_PARENT";
    s.parents[o.parent].target = o.target;
    return {};
  }
  // Freeze a child mapping under an existing parent.
  std::string apply(S &s, const BindChildMapping &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    if (s.children.contains(o.child) || !s.parents.contains(o.parent))
      return "CHILD_MAPPING";
    s.children[o.child] = {o.parent, o.progress_per_native, o.quantity, 0, 0, false};
    return {};
  }
  // Reserve a wave, refusing above the injected cap.
  std::string apply(S &s, const ReserveWave &o, FinancialDelta &d, Touched &,
                    TouchedChildren &) const {
    if (reserve_cap && o.maximum_progress > *reserve_cap)
      return "RISK_LIMIT";
    s.reservations[o.reservation] = o.maximum_progress;
    d.reservations.push_back({o.reservation, o.parent, o.maximum_progress, false});
    return {};
  }
  std::string apply(S &s, const ApplyOriginalGroup &o, FinancialDelta &d, Touched &,
                    TouchedChildren &tc) const {
    auto execution = ExecutionId::parse(id_hex(o.group.execution_id));
    if (!execution)
      return "EXECUTION_ID";
    if (auto seen = s.executions.find(execution.value()); seen != s.executions.end()) {
      if (seen->second.content == o.content) {
        d.duplicate = true;
        return {};
      }
      return "CONFLICTING_EXECUTION";
    }
    auto child = s.children.find(o.child);
    if (child == s.children.end())
      return "UNMAPPED_CHILD";
    auto qty = static_cast<std::int64_t>(o.group.target_quantity);
    s.executions[execution.value()] = {o.child, o.group.group_version, o.content, qty, false};
    child->second.historical += qty;
    child->second.economic += qty;
    auto &p = s.parents.at(child->second.parent);
    p.confirmed = exact(add(p.confirmed, times(child->second.per_native, qty)));
    p.historical = exact(add(p.historical, times(child->second.per_native, qty)));
    tc.insert(o.child);
    return {};
  }
  std::string apply(S &s, const ApplyCorrection &o, FinancialDelta &d, Touched &,
                    TouchedChildren &tc) const {
    auto prior = ExecutionId::parse(id_hex(o.association.prior_execution_id));
    if (!prior)
      return "EXECUTION_ID";
    auto found = s.executions.find(prior.value());
    if (found == s.executions.end())
      return "UNKNOWN_PRIOR_EXECUTION";
    if (found->second.busted) {
      d.duplicate = true;
      return {};
    }
    found->second.busted = true;
    auto &child = s.children.at(found->second.child);
    child.economic -= found->second.quantity;
    auto &p = s.parents.at(child.parent);
    p.confirmed = exact(subtract(p.confirmed, times(child.per_native, found->second.quantity)));
    d.corrections.push_back({child.parent, c::CorrectionState::reconciling, true, true});
    tc.insert(found->second.child);
    return {};
  }
  // Terminal native state releases the child's reservation share.
  std::string apply(S &s, const ApplyNativeState &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    if (auto child = s.children.find(o.child); child != s.children.end())
      child->second.released = true;
    return {};
  }
  // Never-sent withdrawal: refused for an executed child, a child whose final transport
  // outcome latched possibly-sent, or a stale dispatch generation (ledger semantics).
  std::string apply(S &s, const WithdrawNeverSent &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    auto child = s.children.find(o.child);
    if (child == s.children.end())
      return "UNMAPPED_CHILD";
    if (child->second.historical != 0)
      return "WITHDRAW_EXECUTED_CHILD";
    if (s.possibly_sent.contains(o.child))
      return "WITHDRAW_POSSIBLY_SENT";
    if (o.acknowledged_generation != s.generation)
      return "DISPATCH_FENCED";
    child->second.released = true;
    return {};
  }
  // Correction reconciliation requires both reconciliation proofs.
  std::string apply(S &, const ReconcileCorrection &o, FinancialDelta &d, Touched &,
                    TouchedChildren &) const {
    if (!o.live_children_reconciled || !o.public_holds_reconciled)
      return "RECONCILIATION_INCOMPLETE";
    d.corrections.push_back({o.parent, c::CorrectionState::reconciled, false, false});
    return {};
  }
  // Explicit resume has no financial effect in the double.
  std::string apply(S &, const ExplicitResume &, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    return {};
  }
  // Final possibly-sent transport facts latch send uncertainty; nothing is released.
  std::string apply(S &s, const ApplyTransport &o, FinancialDelta &, Touched &,
                    TouchedChildren &) const {
    if (!s.children.contains(o.child))
      return "UNMAPPED_CHILD";
    s.possibly_sent.insert(o.child);
    return {};
  }
  // Deficits are reported, never clipped.
  std::string apply(S &, const RecordFaultDeficit &o, FinancialDelta &d, Touched &,
                    TouchedChildren &) const {
    d.deficits.push_back(o.code);
    return {};
  }
};

// GatewayPort double recording every delivered effect.
class RecordingGateway final : public GatewayPort {
public:
  std::vector<ActivationEnvelopeV1> activations;
  std::vector<ControlIntent> controls;
  std::vector<FenceRequestV1> fences;
  OutboxResult activate_result = OutboxResult::accepted_to_lane;
  // Record an activation and return the configured lane result.
  OutboxResult try_activate(const ActivationEnvelopeV1 &a) override {
    if (activate_result == OutboxResult::accepted_to_lane)
      activations.push_back(a);
    return activate_result;
  }
  // Record a control on reserved capacity.
  OutboxResult try_control(const ControlIntent &c) override {
    controls.push_back(c);
    return OutboxResult::accepted_to_lane;
  }
  // Record a fence request on reserved capacity.
  OutboxResult request_fence(const FenceRequestV1 &f) override {
    fences.push_back(f);
    return OutboxResult::accepted_to_lane;
  }
};

// Unwrap a Result in fixtures (throws on failure so the test reports it).
template <class R> auto must(R &&result) {
  if (!result)
    throw std::runtime_error("fixture construction failed");
  return std::move(result.value());
}
// Exact rational literal for fixtures.
inline Rational q(std::int64_t numerator, std::int64_t denominator = 1) {
  return must(Rational::make(numerator, denominator));
}
// Make a typed id from a small prefix/counter pair.
template <class T> T make_id(std::uint64_t prefix, std::uint64_t counter) {
  return must(T::generated(prefix, counter));
}

// One live runtime with a single routed futures instrument on one session.
struct Harness {
  RuntimePolicyV1 policy;
  FakeFinance finance;
  RecordingGateway gateway;
  std::unique_ptr<PermitTable> permits = std::make_unique<PermitTable>();
  std::unique_ptr<MemoryJournal> journal;
  std::unique_ptr<CoreRuntime> runtime;
  FinanceStateHandle initial = FakeFinance::initial();
  std::int64_t now = 1'000'000'000'000;
  std::uint64_t input_seq = 0, report_seq = 0;
  mutable std::uint64_t key_seq = 0; // fixture identity counter, advanced by const builders
  InstrumentId instrument = make_id<InstrumentId>(0x11, 1);
  InstrumentId instrument2 = make_id<InstrumentId>(0x11, 2); // second routed instrument
  ClientId client = make_id<ClientId>(0x22, 1);
  BasisId basis{1};
  SessionKey session;
  c::ClockStamp clock;

  // Build the policy, finance, journal and live runtime.
  explicit Harness(bool with_journal = true) {
    policy.run = make_id<RunId>(0x33, 1);
    policy.epoch = must(RunEpoch::make(1));
    policy.boot = make_id<BootId>(0x44, 1);
    policy.host = make_id<HostId>(0x55, 1);
    policy.config_hash = sha256("config");
    policy.catalog_hash = sha256("catalog");
    policy.profile_hash = sha256("profile");
    policy.id_prefix = 0x7A;
    session.run = policy.run;
    session.endpoint = EndpointId{1};
    session.segment = SegmentId{1};
    session.session = SessionId{1};
    session.epoch = must(SessionEpoch::make(1));
    policy.routes.push_back(
        {instrument, session, QuantityDomain::contract, c::AccountScope::futures, 1, 1, 1});
    policy.routes.push_back(
        {instrument2, session, QuantityDomain::contract, c::AccountScope::futures, 1, 1, 1});
    policy.volume_profiles["static4"] = {1, 2, 2, 1};
    clock.host = policy.host;
    clock.boot = policy.boot;
    clock.epoch = must(ClockEpoch::make(1));
    if (with_journal)
      journal =
          std::make_unique<MemoryJournal>(policy.run, policy.host, policy.boot, policy.config_hash);
    runtime = std::make_unique<CoreRuntime>(binding(), finance, gateway, permits.get(),
                                            journal.get(), RuntimeMode::live);
  }
  // The binding used for live and replay construction.
  RuntimeBinding binding() const { return {policy, initial, {}, true}; }
  // Clock stamp at a core time.
  c::ClockStamp at(std::int64_t ns) const {
    auto s = clock;
    s.value_ns = ns;
    return s;
  }
  // Apply one external input at the current time.
  CoreDecision apply(CoreInputBody body, Producer producer = Producer::api) {
    CoreInput input;
    input.id = make_id<CommandId>(0xE0 + static_cast<std::uint64_t>(producer), ++input_seq);
    input.producer = producer;
    input.owner_sequence = input_seq;
    input.admitted_ns = input.first_byte_ns = input.final_byte_ns = now;
    input.body = std::move(body);
    return runtime->apply(input);
  }
  // Committed root; every observed root is retained so references taken by a test stay
  // valid after later inputs replace the runtime's root.
  const CoreState &state() const {
    held.push_back(runtime->root());
    return *held.back();
  }
  mutable std::vector<std::shared_ptr<const CoreState>> held;
  // READY, RUNNING and session readiness.
  void start() {
    apply(AdminInput{AdminKind::ready, {}, 0, ""}, Producer::admin);
    apply(AdminInput{AdminKind::start_running, {}, 0, ""}, Producer::admin);
    apply(SessionFactV1{session, must(ConnectionIncarnation::make(1)), SessionFactKind::ready, 0},
          Producer::io_safety);
  }
  // A parent spec buying `target` contracts-progress with the given schedule.
  c::ParentSpec spec(std::int64_t target,
                     c::ScheduleAlgorithm algorithm = c::ScheduleAlgorithm::immediate,
                     std::string instruction = "") {
    c::ParentSpec s;
    s.run = policy.run;
    s.client = client;
    s.client_instruction_id =
        instruction.empty() ? "ins-" + std::to_string(++key_seq) : instruction;
    s.mandate = c::Mandate::target_exposure;
    s.direction = Side::buy;
    s.exposure_basis = basis;
    s.target = {must(Rational::make(target)), basis};
    s.allowed_instruments = {instrument};
    s.schedule.algorithm = algorithm;
    s.schedule.start = at(now);
    s.schedule.end = at(now + 4'000'000'000);
    s.schedule.deadline = at(now + 60'000'000'000);
    s.schedule.maximum_wave = {must(Rational::make(100)), basis};
    if (algorithm == c::ScheduleAlgorithm::static_vwap)
      s.schedule.volume_profile = "static4";
    s.limits.residual_tolerance = {Rational{}, basis};
    s.completion = c::CompletionPolicy::cancel_remainder_at_end;
    return s;
  }
  // Build an API command input.
  c::CoreCommand command(c::CoreOperation operation, std::optional<ParentId> resource,
                         std::variant<c::ParentSpec, c::ParentAmendment, c::DefinitionRequest,
                                      c::RFQRequest, std::monostate>
                             body,
                         std::string key = "", std::optional<std::string> if_match = std::nullopt) {
    c::CoreCommand cmd;
    cmd.operation = operation;
    cmd.authenticated_client = client;
    cmd.run_epoch = policy.epoch;
    cmd.idempotency_key = key.empty() ? "key-" + std::to_string(++key_seq) : key;
    cmd.semantic_digest =
        sha256(std::to_string(static_cast<int>(operation)) + (resource ? resource->hex() : "") +
               cmd.idempotency_key.substr(0, 0));
    if (const auto *s = std::get_if<c::ParentSpec>(&body))
      cmd.semantic_digest =
          sha256(s->client_instruction_id + std::to_string(s->target.amount.numerator()));
    cmd.original_if_match = if_match;
    cmd.resource = resource;
    cmd.body = std::move(body);
    return cmd;
  }
  // Submit a parent and return its id (throws if not created).
  ParentId submit(const c::ParentSpec &s) {
    auto decision =
        apply(ApiCommandInput{command(c::CoreOperation::submit_parent, std::nullopt, s)});
    auto found = state().instructions.find({s.client, s.client_instruction_id});
    if (found == state().instructions.end())
      throw std::runtime_error("parent not created: " + decision.code);
    return found->second;
  }
  // Parent control command helper.
  CoreDecision control(c::CoreOperation operation, const ParentId &parent, std::string key = "") {
    return apply(ApiCommandInput{command(operation, parent, std::monostate{}, key)});
  }
  // Candidate view for the routed instrument: 1 contract quantum = 1 progress unit.
  c::CandidateView candidate(std::int64_t bundles = 10, std::int64_t price = 100) const {
    c::CandidateView v;
    v.target = instrument;
    v.side = Side::buy;
    v.limit = {price, instrument};
    v.target_quantum = must(ContractQty::make(1));
    v.maximum_bundles = must(BundleCount::make(bundles));
    v.delivered_progress = {must(Rational::make(1)), basis};
    c::ResourceConsumption use;
    use.key = {instrument, 1, Side::buy, {price, instrument}, 1};
    use.lots_per_bundle = must(ContractQty::make(1));
    v.consumption = {use};
    v.conflict = make_id<ConflictId>(0x66, 1);
    v.actionability = c::Actionability::native_verified;
    return v;
  }
  // Candidate on the second instrument. By default it consumes the SAME primitive
  // resource key as candidate() (a shared source level) under its own conflict id.
  c::CandidateView candidate2(std::int64_t bundles = 10, std::int64_t price = 100) const {
    auto v = candidate(bundles, price);
    v.target = instrument2;
    v.limit = {price, instrument2};
    v.conflict = make_id<ConflictId>(0x66, 2);
    return v;
  }
  // Publish candidate views (and optional committed public cuts).
  CoreDecision market(std::vector<c::CandidateView> views, std::vector<c::ChannelCut> cuts = {}) {
    return apply(MarketUpdate{std::move(views), std::move(cuts), {}, {}}, Producer::market);
  }
  // Latest job handed to the worker lane.
  std::optional<PlanningJobEffect> take_job() {
    auto jobs = runtime->take_jobs();
    if (jobs.empty())
      return std::nullopt;
    return jobs.back();
  }
  // Worker result selecting `bundles` of the first snapshotted action.
  PlanningResultEnvelopeV1
  result(const PlanningJobEffect &job, std::int64_t bundles,
         c::SearchStatus status = c::SearchStatus::optimal_in_stated_universe) {
    PlanningResultEnvelopeV1 env;
    env.job = job.job.id;
    env.context_digest = job.context_digest;
    env.lease_generation = job.context.lease_generation;
    env.result.job = job.job.id;
    env.result.parent = job.job.parent;
    env.result.parent_version = job.job.parent_version;
    env.result.config_hash = policy.config_hash;
    if (bundles > 0)
      env.result.selected.push_back({0, must(BundleCount::make(bundles))});
    env.result.status = status;
    return env;
  }
  // Apply a worker result.
  CoreDecision plan(const PlanningJobEffect &job, std::int64_t bundles) {
    return apply(result(job, bundles), Producer::worker);
  }
  // Wire bytes of one gateway frame on the harness session.
  wire::Bytes frame(std::uint64_t seq, wire::GatewayPayload payload) const {
    wire::GatewayFrame f;
    f.run_id = policy.run.bytes();
    f.session_epoch = session.epoch.value();
    f.wire_sequence = seq;
    f.endpoint_id = session.endpoint.value();
    f.payload = std::move(payload);
    return must(wire::encode(f));
  }
  // Gateway input for raw frame bytes at a report sequence.
  GatewayInputV1 gateway_input(std::uint64_t seq, wire::Bytes bytes) const {
    auto hash = sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
    return {session,     must(ConnectionIncarnation::make(1)), seq, std::move(bytes), hash,
            std::nullopt};
  }
  // Deliver a payload as the next report in sequence.
  CoreDecision report(wire::GatewayPayload payload) {
    auto seq = ++report_seq;
    return apply(gateway_input(seq, frame(seq, std::move(payload))), Producer::io_private);
  }
  // Native order state report.
  wire::OrderReport order_report(const ChildId &child, std::uint64_t original, std::uint64_t filled,
                                 std::uint8_t lifecycle, std::uint8_t cancel = 1) const {
    wire::OrderReport r;
    r.report_id = make_id<c::ReportId>(0x77, ++key_seq).bytes();
    r.child_id = child.bytes();
    r.state.original = original;
    r.state.filled = filled;
    r.state.leaves = lifecycle == 3 ? 0 : original - filled;
    r.state.lifecycle = lifecycle;
    if (lifecycle == 3)
      r.state.terminal_reason = 1; // terminal reports carry their native reason
    r.state.cancel_state = cancel;
    r.state.cumulative_fee = {1, 0};
    return r;
  }
  // Economic group of one execution, as a single-fragment execution payload.
  wire::ExecutionFragment fill(const ChildId &child, std::uint64_t execution,
                               std::uint64_t quantity, std::uint64_t cumulative,
                               std::uint64_t leaves,
                               std::optional<wire::Fence> fence = std::nullopt) const {
    wire::EconomicGroup g;
    g.execution_id = make_id<ExecutionId>(0x88, execution).bytes();
    g.child_id = child.bytes();
    g.group_version = 1;
    g.instrument_id = instrument.bytes();
    g.target_quantity = quantity;
    g.target_price = must(Rational::make(100));
    g.cumulative_target_quantity = cumulative;
    g.target_leaves = leaves;
    g.postings.value.push_back(
        {instrument.bytes(), static_cast<std::int64_t>(quantity), must(Rational::make(100)), 1});
    g.cumulative_fees.value.push_back({1, 0});
    g.public_fence = fence;
    auto bytes = must(wire::encode(g));
    wire::ExecutionFragment f;
    f.report_id = make_id<c::ReportId>(0x99, execution).bytes();
    f.child_id = child.bytes();
    f.execution_id = g.execution_id;
    f.group_version = 1;
    f.fragment_index = 0;
    f.fragment_count = 1;
    f.group_hash = sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()}).bytes;
    f.fragment.value = bytes;
    return f;
  }
  // Activate a parent's first wave: grant -> job -> result -> authorized child.
  ChildId authorize(const ParentId &parent, std::int64_t bundles) {
    auto job = take_job();
    if (!job)
      throw std::runtime_error("no job dispatched");
    auto decision = plan(*job, bundles);
    if (decision.code != "AUTHORIZED")
      throw std::runtime_error("not authorized: " + decision.code);
    return state().parents.at(parent)->children.back();
  }
  const ParentRow &parent(const ParentId &id) const { return *state().parents.at(id); }
  const ChildRow &child(const ChildId &id) const { return *state().children.at(id); }
};
} // namespace atlas::execution::test
