// FinancialPortV1 compatibility tests for the ledger production adapter.
//
// Purpose: compile the adapter against the CANONICAL core-owned financial_port.hpp (built
// only under the explicit ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE configuration) and drive it
// with canonical operations in the order the core issues them, applying the same acceptance
// checks the core's transaction applies before installing a prepared handle (validate,
// next->revision() == new_revision, a duplicate keeps the base revision). Expected values are
// hand-derived from ledger-risk worked example A and the canonical contract text.
//
// Scope: this proves the adapter satisfies the seam's types and documented semantics in
// isolation. It does NOT link or run the sibling CoreRuntime/OMS, so no integrated core
// behavior is claimed.
#define BOOST_TEST_MODULE AtlasLedgerFinancialPort
#include <atlas/execution/ledger_financial_port.hpp>
#include <boost/test/included/unit_test.hpp>
#include <type_traits>

namespace x = atlas::execution;
namespace c = atlas::contracts;
namespace w = atlas::wire;
using namespace atlas;

static_assert(std::is_base_of_v<x::FinancialPort, x::LedgerFinancialPort>);
static_assert(std::is_base_of_v<x::FinanceState, x::LedgerFinanceState>);
static_assert(std::is_final_v<x::LedgerFinancialPort> && std::is_final_v<x::LedgerFinanceState>);

namespace {
// Exact literal rational.
Rational r(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Typed fixture identity.
template <class T> T id(std::uint64_t n) { return T::generated(1, n).value(); }
// Shared v2 bundle loaded through the config contracts only.
const SharedContractBundle &bundle() {
  static auto loaded =
      load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    throw std::runtime_error(loaded.error().code);
  return *loaded.value();
}
// Complete-carrier content hash of a group.
ContentHash content(const w::EconomicGroup &group) {
  const auto bytes = w::encode(group).value();
  return sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()});
}
const InstrumentId CL = id<InstrumentId>(1);
const InstrumentId OPTION = id<InstrumentId>(34);
const x::LedgerPortBinding binding{bundle().root, sha256("catalog-hash"), sha256("profile-hash")};

// Minimal core-transaction emulation: one committed canonical handle, input counter and the
// installation checks of CoreTransaction::finance.
struct Core {
  x::LedgerFinancialPort port;
  x::FinanceStateHandle state;
  std::uint64_t step = 1;
  // Fresh initial handle with the fixture's two wallets.
  Core() {
    state = x::LedgerFinancialPort::initial(
                bundle().configuration.run, binding, bundle().foundation->catalog,
                bundle().configuration.account_limits,
                bundle().configuration.authoritative.futures_cash,
                bundle().configuration.authoritative.broker_cash, {}, {})
                .value();
  }
  // Canonical key for the next commit step.
  x::FinancialTxnKey key(x::FinanceOpKind kind) const {
    return {bundle().configuration.run,
            id<BootId>(7),
            id<CommandId>(step),
            step,
            kind,
            sha256("semantic:" + std::to_string(step))};
  }
  // Canonical context bound to the run hashes.
  x::FinancialContext context() const {
    return {binding.config_hash, binding.catalog_hash, binding.profile_hash, 0, 4u << 20};
  }
  // Prepare without installing.
  Result<x::PreparedFinance, x::FinancialError> prepare(std::vector<x::FinanceOperation> ops,
                                                        x::FinancialContext ctx) const {
    return port.prepare(state, key(x::FinanceOpKind::bind_parent), state->revision(), ops, ctx);
  }
  Result<x::PreparedFinance, x::FinancialError>
  prepare(std::vector<x::FinanceOperation> ops) const {
    return prepare(std::move(ops), context());
  }
  // Prepare, validate and install exactly as the core does; returns the delta.
  x::FinancialDelta commit(std::vector<x::FinanceOperation> ops) {
    auto prepared = prepare(std::move(ops));
    if (!prepared)
      BOOST_FAIL("prepare refused: " + prepared.error().code + " " + prepared.error().path);
    auto &value = prepared.value();
    BOOST_REQUIRE(port.validate(value, state));
    BOOST_REQUIRE(value.next && value.base_revision == state->revision() &&
                  value.next->revision() == value.new_revision &&
                  value.new_revision >= value.base_revision);
    const auto delta = port.describe(value);
    BOOST_REQUIRE(!delta.duplicate || value.new_revision == value.base_revision);
    state = value.next;
    ++step;
    return delta;
  }
  // Internal read-only view for assertions.
  const x::ledger::LedgerState &ledger() const {
    return x::LedgerFinancialPort::inspect(state)->ledger();
  }
};

// Canonical parent bind (target exposure, no limits).
x::BindParentMapping parent_bind(ParentId parent, Rational target) {
  return {parent,   c::Mandate::target_exposure, Side::buy, std::nullopt, BasisId(1), target, 1, {},
          1'000'000};
}
// Canonical bind + reserve pair for one futures CL child.
std::vector<x::FinanceOperation> wave_ops(ParentId parent, ChildId child, std::uint64_t n,
                                          std::int64_t qty, Rational grants_after = {}) {
  const OrderLimit limit{7000, CL};
  x::BindChildMapping bind{child,
                           parent,
                           id<WaveId>(n),
                           CL,
                           QuantityDomain::contract,
                           c::AccountScope::futures,
                           Side::buy,
                           qty,
                           limit,
                           r(1),
                           sha256("accepted:" + child.hex()),
                           1};
  x::ReserveWave reserve{
      id<ReservationId>(n),
      parent,
      id<WaveId>(n),
      {{child, CL, c::AccountScope::futures, Side::buy, qty, limit, r(1), TimeInForce::ioc}},
      r(qty),
      grants_after};
  return {bind, reserve};
}
// Original CL group with the catalog cumulative fee (USD 1 per lot).
w::EconomicGroup fill(ChildId child, std::uint64_t execution, std::int64_t qty, Rational price,
                      std::uint64_t cumulative) {
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(execution).bytes();
  g.child_id = child.bytes();
  g.group_version = 1;
  g.instrument_id = CL.bytes();
  g.target_quantity = static_cast<std::uint64_t>(qty);
  g.cumulative_target_quantity = cumulative;
  g.target_price = price;
  g.postings.value.push_back({CL.bytes(), qty, price, 2});
  g.cumulative_fees.value.push_back({1, static_cast<std::int64_t>(cumulative) * 100000000});
  return g;
}
// Canonical original-group op.
x::ApplyOriginalGroup group_op(ChildId child, const w::EconomicGroup &g) {
  return {child, g, content(g), c::AccountScope::futures};
}
// Bust/price association of a head.
w::Correction association(ChildId child, const w::EconomicGroup &prior, std::uint64_t n,
                          std::optional<w::Id> replacement = std::nullopt) {
  return {id<c::ReportId>(9000 + n).bytes(),
          child.bytes(),
          id<CommandId>(n).bytes(),
          prior.execution_id,
          prior.group_version,
          replacement,
          static_cast<std::uint16_t>(replacement ? w::CorrectionReasonCode::price_adjustment_value
                                                 : w::CorrectionReasonCode::trade_bust_value)};
}
// Find a parent contribution in a delta.
const x::ParentContribution *contribution(const x::FinancialDelta &delta, ParentId parent) {
  for (const auto &p : delta.parents)
    if (p.parent == parent)
      return &p;
  return nullptr;
}
} // namespace

// Worked example A through the canonical seam: reserve, partial fills, duplicate, terminal
// native proof, bust, reconcile at the finance generation, explicit resume.
BOOST_AUTO_TEST_CASE(canonical_futures_lifecycle) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({parent_bind(parent, r(5))});
  auto delta = core.commit(wave_ops(parent, child, 1, 5));
  BOOST_REQUIRE_EQUAL(delta.reservations.size(), 1U);
  BOOST_CHECK(delta.reservations[0].maximum_progress == r(5));
  BOOST_CHECK(!delta.reservations[0].released);
  const auto g1 = fill(child, 300, 2, r(70), 2);
  const auto g2 = fill(child, 301, 3, r(7001, 100), 5);
  delta = core.commit({group_op(child, g1)});
  BOOST_REQUIRE_EQUAL(delta.children.size(), 1U);
  BOOST_CHECK_EQUAL(delta.children[0].historical, 2);
  BOOST_CHECK(delta.children[0].cumulative_fees.coefficient == 200000000);
  BOOST_REQUIRE(contribution(delta, parent));
  BOOST_CHECK(contribution(delta, parent)->confirmed == r(2));
  delta = core.commit({group_op(child, g2)});
  BOOST_CHECK(contribution(delta, parent)->confirmed == r(5));
  // All five ordered lots posted: nothing more can fill, so the reservation resolves here.
  BOOST_REQUIRE_EQUAL(delta.reservations.size(), 1U);
  BOOST_CHECK(delta.reservations[0].released);
  BOOST_CHECK(delta.reservations[0].maximum_progress == r(0));
  // Duplicate: delta.duplicate, the SAME handle, unchanged revision and digest.
  const auto before = core.state;
  delta = core.commit({group_op(child, g2)});
  BOOST_CHECK(delta.duplicate);
  BOOST_CHECK(core.state == before);
  // Terminal native state with economics proof: consistent, no further reservation change.
  delta = core.commit({x::ApplyNativeState{child, 5, 0, true, true, c::AccountScope::futures}});
  BOOST_CHECK(delta.reservations.empty());
  // Bust: economics 3, history 5, correction fence advances the finance dispatch generation.
  const auto generation = core.state->dispatch_generation();
  delta = core.commit(
      {x::ApplyCorrection{child, association(child, g1, 400), c::AccountScope::futures}});
  BOOST_REQUIRE_EQUAL(delta.children.size(), 1U);
  BOOST_CHECK_EQUAL(delta.children[0].economic, 3);
  BOOST_CHECK_EQUAL(delta.children[0].historical, 5);
  BOOST_CHECK(delta.children[0].cumulative_fees.coefficient == 500000000); // fees retained
  BOOST_REQUIRE_EQUAL(delta.corrections.size(), 1U);
  BOOST_CHECK(delta.corrections[0].resume_required);
  BOOST_CHECK_GT(core.state->dispatch_generation(), generation);
  // Reconcile with the stale generation is refused; the current one is accepted.
  BOOST_CHECK(!core.prepare({x::ReconcileCorrection{parent, generation, true, true}}));
  core.commit({x::ReconcileCorrection{parent, core.state->dispatch_generation(), true, true}});
  // Deadline equality refused; strictly earlier resume accepted.
  BOOST_CHECK(!core.prepare({x::ExplicitResume{parent, 1'000'000}}));
  delta = core.commit({x::ExplicitResume{parent, 999'999}});
  BOOST_REQUIRE_EQUAL(delta.corrections.size(), 1U);
  BOOST_CHECK(!delta.corrections[0].resume_required);
}

// Replacement group delivered before its association: posted nothing, flagged quarantined
// (contract) but NOT an account fence (ordinary sequencing; the parent is fenced by its
// pending_group correction state), then completed atomically by the association.
BOOST_AUTO_TEST_CASE(replacement_first_is_quarantined_then_completed) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({parent_bind(parent, r(5))});
  core.commit(wave_ops(parent, child, 1, 5));
  const auto g = fill(child, 300, 5, r(70), 5);
  core.commit({group_op(child, g)});
  auto replacement = g;
  replacement.execution_id = id<ExecutionId>(301).bytes();
  replacement.target_price = r(7001, 100);
  replacement.postings.value[0].allocated_price = r(7001, 100);
  auto delta = core.commit({group_op(child, replacement)});
  BOOST_CHECK(delta.quarantined);
  BOOST_CHECK_EQUAL(delta.quarantine_code, x::kReplacementBeforeAssociation);
  BOOST_CHECK(!delta.account_fence);
  BOOST_CHECK(delta.deficits.empty());
  BOOST_CHECK(core.ledger().quarantine.empty());     // no integrity record retained
  BOOST_CHECK(core.ledger().freeze_reasons.empty()); // no freeze latched
  BOOST_CHECK(delta.children.empty());               // nothing posted
  BOOST_REQUIRE_EQUAL(delta.corrections.size(), 1U);
  BOOST_CHECK(delta.corrections[0].state == c::CorrectionState::pending_group);
  delta = core.commit({x::ApplyCorrection{
      child, association(child, g, 400, replacement.execution_id), c::AccountScope::futures}});
  BOOST_CHECK(!delta.quarantined);
  BOOST_CHECK(delta.quarantine_code.empty());
  BOOST_CHECK_EQUAL(core.ledger().wallets.at(c::AccountScope::futures).state().replacements.size(),
                    0U);
  const auto value = core.ledger().wallets.at(c::AccountScope::futures).valuation({{CL, r(70)}});
  BOOST_CHECK(value.value() == r(-50)); // 5 * 1000 * (70 - 70.01)
}

namespace {
// Broker fund instrument (native steps of 1/1000 share).
const InstrumentId FUND = id<InstrumentId>(83);
// Parent bind with an explicit lifetime cash budget in whole USD (fees included).
x::BindParentMapping budgeted_bind(ParentId parent, std::int64_t cash_usd) {
  auto bind = parent_bind(parent, r(20));
  bind.limits.cash = Money{cash_usd * 100'000'000, CurrencyId(1)};
  return bind;
}
// Canonical bind + reserve pair for one broker FUND buy of 4,000 steps at a $25.00 limit.
std::vector<x::FinanceOperation> broker_wave(ParentId parent, ChildId child, std::uint64_t n) {
  const OrderLimit limit{2500, FUND};
  const auto domain = bundle().foundation->catalog->find(FUND)->quantity.domain;
  x::BindChildMapping bind{child,
                           parent,
                           id<WaveId>(n),
                           FUND,
                           domain,
                           c::AccountScope::broker,
                           Side::buy,
                           4000,
                           limit,
                           r(1, 1000),
                           sha256("accepted:" + child.hex()),
                           1};
  x::ReserveWave reserve{id<ReservationId>(n),
                         parent,
                         id<WaveId>(n),
                         {{child, FUND, c::AccountScope::broker, Side::buy, 4000, limit, r(1, 1000),
                           TimeInForce::day}},
                         r(4),
                         {}};
  return {bind, reserve};
}
// Four-share broker buy at `price` with exact = posted settlement debit and the policy fee
// F(4,000) = USD 0.02 (cumulative).
w::EconomicGroup broker_group(ChildId child, std::uint64_t execution, Rational price) {
  const auto debit = subtract(Rational{}, multiply(r(4), price).value()).value();
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(execution).bytes();
  g.child_id = child.bytes();
  g.group_version = 1;
  g.instrument_id = FUND.bytes();
  g.target_quantity = 4000;
  g.cumulative_target_quantity = 4000;
  g.target_price = price;
  g.postings.value.push_back({FUND.bytes(), 4000, price, 166});
  g.settlements.value.push_back({1, debit, {1, to_scaled_exact(debit, 8).value()}, Rational{}});
  g.cumulative_fees.value.push_back({1, 2'000'000});
  return g;
}
// Whether a parent is listed in a delta's fenced parents.
bool fenced(const x::FinancialDelta &delta, ParentId parent) {
  return std::find(delta.fenced_parents.begin(), delta.fenced_parents.end(), parent) !=
         delta.fenced_parents.end();
}
} // namespace

// A group whose cumulative fee disagrees with the catalog policy (USD 1 per lot: 2 lots must
// carry 2.00, not 3.00) is a real integrity fault: rolled back, quarantined, account fenced.
BOOST_AUTO_TEST_CASE(wrong_cumulative_fee_is_integrity_quarantine_and_fences_account) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({parent_bind(parent, r(5))});
  core.commit(wave_ops(parent, child, 1, 5));
  auto bad = fill(child, 300, 2, r(70), 2);
  bad.cumulative_fees.value[0].amount = 300'000'000;
  const auto delta = core.commit({group_op(child, bad)});
  BOOST_CHECK(delta.quarantined);
  BOOST_CHECK_EQUAL(delta.quarantine_code, "FEE_POLICY_MISMATCH");
  BOOST_CHECK(delta.account_fence);
  BOOST_CHECK(delta.children.empty()); // nothing posted
  BOOST_REQUIRE_EQUAL(core.ledger().quarantine.size(), 1U);
  BOOST_CHECK_EQUAL(core.ledger().quarantine[0].code, "FEE_POLICY_MISMATCH");
  BOOST_CHECK(core.ledger().freeze_reasons.contains("FEE_POLICY_MISMATCH"));
  BOOST_CHECK(core.ledger().wallets.at(c::AccountScope::futures).state().executions.empty());
}

// A repeated group above the child's original order (the simulator's LATE_GROUP on a fully
// filled BUY 1: cumulative 2 = 1 + 1, target 1 <= original 1) passes the accounting history
// step, but the posted history 2 exceeds the original 1 (reservations observe_posted), so
// the ledger rolls it back as EXECUTION_HISTORY_GAP. The delta carries exactly that code
// (T10q), fences the account and posts nothing; an ordinary group carries no code.
BOOST_AUTO_TEST_CASE(overfilled_history_quarantine_carries_the_ledger_code) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({parent_bind(parent, r(1))});
  core.commit(wave_ops(parent, child, 1, 1));
  auto delta = core.commit({group_op(child, fill(child, 300, 1, r(70), 1))});
  BOOST_CHECK(!delta.quarantined);
  BOOST_CHECK(delta.quarantine_code.empty());
  delta = core.commit({group_op(child, fill(child, 301, 1, r(70), 2))});
  BOOST_CHECK(delta.quarantined);
  BOOST_CHECK_EQUAL(delta.quarantine_code, "EXECUTION_HISTORY_GAP");
  BOOST_CHECK(delta.account_fence);
  BOOST_CHECK(delta.children.empty()); // the overfill posted nothing
  BOOST_REQUIRE_EQUAL(core.ledger().quarantine.size(), 1U);
  BOOST_CHECK_EQUAL(core.ledger().quarantine[0].code, "EXECUTION_HISTORY_GAP");
  BOOST_CHECK_EQUAL(core.ledger().quarantine[0].path, "/child/posted_historical");
  BOOST_CHECK_EQUAL(core.ledger().wallets.at(c::AccountScope::futures).state().executions.size(),
                    1U);
}

// Broker parent with a $150 lifetime cash budget: the $100 original (+0.02 fee) fits; a
// replacement repricing it to $200 first waits for its association (quarantined, no
// fence); the association then posts it in full, the 200.02 breach is a named deficit,
// the account is fenced and the parent is listed in fenced_parents.
BOOST_AUTO_TEST_CASE(parent_budget_breach_fences_parent) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({budgeted_bind(parent, 150)});
  core.commit(broker_wave(parent, child, 1));
  const auto g100 = broker_group(child, 300, r(25));
  auto delta =
      core.commit({x::ApplyOriginalGroup{child, g100, content(g100), c::AccountScope::broker}});
  BOOST_CHECK(!delta.account_fence);
  BOOST_CHECK(delta.fenced_parents.empty());
  const auto g200 = broker_group(child, 301, r(50));
  delta = core.commit({x::ApplyOriginalGroup{child, g200, content(g200), c::AccountScope::broker}});
  BOOST_CHECK(delta.quarantined);
  BOOST_CHECK(!delta.account_fence);
  BOOST_CHECK(delta.deficits.empty());
  delta = core.commit({x::ApplyCorrection{child, association(child, g100, 400, g200.execution_id),
                                          c::AccountScope::broker}});
  BOOST_CHECK(!delta.quarantined);
  BOOST_REQUIRE_EQUAL(delta.deficits.size(), 1U);
  BOOST_CHECK_EQUAL(delta.deficits[0], "PARENT_EXPENDITURE_LIMIT");
  BOOST_CHECK(delta.account_fence);
  BOOST_CHECK(fenced(delta, parent));
  BOOST_CHECK_EQUAL(delta.fenced_parents.size(), 1U); // listed once
}

// A parent-scoped fault deficit fences exactly that parent with no correction involved; an
// account-scoped one fences the account but names no parent.
BOOST_AUTO_TEST_CASE(parent_scoped_deficit_fences_only_that_parent) {
  Core core;
  const auto a = id<ParentId>(1);
  const auto b = id<ParentId>(2);
  core.commit({parent_bind(a, r(5)), parent_bind(b, r(5))});
  auto delta = core.commit({x::RecordFaultDeficit{a, "EXTERNAL_OVERFILL"}});
  BOOST_CHECK(delta.account_fence);
  BOOST_REQUIRE_EQUAL(delta.fenced_parents.size(), 1U);
  BOOST_CHECK(delta.fenced_parents[0] == a);
  BOOST_CHECK(delta.corrections.empty()); // fenced by deficit, not by a correction
  delta = core.commit({x::RecordFaultDeficit{std::nullopt, "EXTERNAL_OVERFILL"}});
  BOOST_CHECK(delta.account_fence);
  BOOST_CHECK(delta.fenced_parents.empty());
}

// Seam cross-checks fail closed before anything is authorized.
BOOST_AUTO_TEST_CASE(bind_reserve_and_policy_checks_fail_closed) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  core.commit({parent_bind(parent, r(10))});
  auto ops = wave_ops(parent, child, 1, 5);
  auto refused = core.prepare({ops[0]}); // bind without its reservation
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "CHILD_MAPPING_WITHOUT_RESERVATION");
  auto mismatch = wave_ops(parent, child, 1, 5);
  std::get<x::ReserveWave>(mismatch[1]).children[0].maximum_quantity = 4;
  refused = core.prepare(mismatch);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "CHILD_MAPPING_MISMATCH");
  auto progress = wave_ops(parent, child, 1, 5);
  std::get<x::ReserveWave>(progress[1]).maximum_progress = r(4);
  refused = core.prepare(progress);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "RESERVATION_PROGRESS_MISMATCH");
  // Core-supplied unspent grants enter C+M+G <= A: 5 + 6 > 10.
  refused = core.prepare(wave_ops(parent, child, 1, 5, r(6)));
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "PARENT_PROGRESS_LIMIT");
  // Unsupported participation limits and option premiums are refused before authorization.
  auto limited = parent_bind(id<ParentId>(2), r(1));
  limited.limits.participation_cap = r(1, 10);
  refused = core.prepare({limited});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "UNSUPPORTED_FINANCIAL_POLICY");
  const OrderLimit premium{100, OPTION};
  refused = core.prepare(
      {x::BindChildMapping{child, parent, id<WaveId>(1), OPTION, QuantityDomain::contract,
                           c::AccountScope::futures, Side::buy, 1, premium, r(1), sha256("o"), 1},
       x::ReserveWave{id<ReservationId>(1),
                      parent,
                      id<WaveId>(1),
                      {{child, OPTION, c::AccountScope::futures, Side::buy, 1, premium, r(1),
                        TimeInForce::ioc}},
                      r(1),
                      {}}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "UNSUPPORTED_FINANCIAL_POLICY");
  // A group naming another child than the canonical field is an integrity refusal.
  core.commit(wave_ops(parent, child, 1, 5));
  auto other = fill(id<ChildId>(11), 300, 1, r(70), 1);
  refused =
      core.prepare({x::ApplyOriginalGroup{child, other, content(other), c::AccountScope::futures}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "CHILD_PARENT_MAPPING");
}

// validate() binds a preparation to its exact base, key and untampered digest; context and
// budget bindings refuse before staging.
BOOST_AUTO_TEST_CASE(validate_and_context_bindings) {
  Core core;
  const auto parent = id<ParentId>(1);
  core.commit({parent_bind(parent, r(10))});
  auto first = core.prepare(wave_ops(parent, id<ChildId>(10), 1, 2));
  auto second = core.prepare(wave_ops(parent, id<ChildId>(11), 2, 2));
  BOOST_REQUIRE(first && second);
  const auto base = core.state;
  core.state = second.value().next;
  BOOST_CHECK(!core.port.validate(first.value(), core.state)); // another base
  core.state = base;
  first.value().key.commit_step += 1; // tampered key
  BOOST_CHECK(!core.port.validate(first.value(), core.state));
  auto ctx = core.context();
  ctx.profile_hash = sha256("other-profile");
  auto refused = core.prepare({parent_bind(id<ParentId>(2), r(1))}, ctx);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "RUN_IDENTITY");
  ctx = core.context();
  ctx.transaction_byte_budget = 16;
  refused = core.prepare({parent_bind(id<ParentId>(2), r(1))}, ctx);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "CAPACITY_EXCEEDED");
  auto stale = core.port.prepare(
      core.state, core.key(x::FinanceOpKind::bind_parent), core.state->revision() + 1,
      std::vector<x::FinanceOperation>{parent_bind(id<ParentId>(2), r(1))}, core.context());
  BOOST_REQUIRE(!stale);
  BOOST_CHECK_EQUAL(stale.error().code, "STALE_PLAN");
}

// Zero-byte withdrawal forms and send uncertainty through the canonical vocabulary.
BOOST_AUTO_TEST_CASE(withdraw_and_transport_forms) {
  Core core;
  const auto parent = id<ParentId>(1);
  const auto a = id<ChildId>(10), b = id<ChildId>(11), d = id<ChildId>(12);
  core.commit({parent_bind(parent, r(10))});
  core.commit(wave_ops(parent, a, 1, 2));
  core.commit(wave_ops(parent, b, 2, 2));
  core.commit(wave_ops(parent, d, 3, 2));
  const auto activation = id<x::ActivationId>(1);
  // Permit revoked before any claim: no attempt, no kind.
  auto delta = core.commit({x::WithdrawNeverSent{a, activation, "revoked_unclaimed", std::nullopt,
                                                 std::nullopt, core.state->dispatch_generation()}});
  BOOST_REQUIRE_EQUAL(delta.reservations.size(), 1U);
  BOOST_CHECK(delta.reservations[0].released);
  // Transport proof form at the finance generation.
  core.commit({x::WithdrawNeverSent{b, activation, "zero_bytes", id<c::AttemptId>(1),
                                    c::TransportOutcomeKind::zero_bytes_sent,
                                    core.state->dispatch_generation()}});
  // A possibly-sent attempt can never be withdrawn afterwards.
  core.commit(
      {x::ApplyTransport{d, id<c::AttemptId>(2), c::TransportOutcomeKind::partial_possibly_sent}});
  auto refused = core.prepare({x::WithdrawNeverSent{
      d, activation, "zero_bytes", id<c::AttemptId>(3), c::TransportOutcomeKind::zero_bytes_sent,
      core.state->dispatch_generation()}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "RECONCILIATION_REQUIRED");
  // Incomplete evidence (attempt without kind, or empty text) is refused.
  BOOST_CHECK(
      !core.prepare({x::WithdrawNeverSent{d, activation, "", std::nullopt, std::nullopt, 1}}));
  BOOST_CHECK(!core.prepare(
      {x::WithdrawNeverSent{d, activation, "x", id<c::AttemptId>(3), std::nullopt, 1}}));
}

// Recovery fails closed; deficits fence the account; snapshots keep wallets separate.
BOOST_AUTO_TEST_CASE(recovery_deficit_and_snapshot) {
  Core core;
  const auto refused = core.port.recover(core.state, {});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().code, "ACCOUNT_RECOVERY_UNAVAILABLE");
  BOOST_CHECK(!refused.error().retryable);
  const auto delta = core.commit({x::RecordFaultDeficit{std::nullopt, "EXTERNAL_OVERFILL"}});
  BOOST_REQUIRE_EQUAL(delta.deficits.size(), 1U);
  BOOST_CHECK_EQUAL(delta.deficits[0], "EXTERNAL_OVERFILL");
  BOOST_CHECK(delta.account_fence);
  const auto snapshot = core.port.snapshot(core.state);
  BOOST_CHECK_EQUAL(snapshot.cash_accounts.size(), 2U);
  BOOST_CHECK_EQUAL(snapshot.revision, core.state->revision());
}

// Replay determinism: identical canonical inputs give identical digests; the digest is of
// state content, so an equal state reached by separate objects has the equal digest.
BOOST_AUTO_TEST_CASE(replay_digests_are_deterministic) {
  const auto run = [] {
    Core core;
    const auto parent = id<ParentId>(1);
    const auto child = id<ChildId>(10);
    std::vector<ContentHash> digests;
    core.commit({parent_bind(parent, r(5))});
    digests.push_back(core.state->digest());
    core.commit(wave_ops(parent, child, 1, 5));
    digests.push_back(core.state->digest());
    core.commit({group_op(child, fill(child, 300, 2, r(70), 2))});
    digests.push_back(core.state->digest());
    return digests;
  };
  const auto a = run(), b = run();
  BOOST_REQUIRE_EQUAL(a.size(), b.size());
  for (std::size_t n = 0; n < a.size(); ++n)
    BOOST_CHECK(a[n] == b[n]);
  BOOST_CHECK(!(a[0] == a[1]));
}
