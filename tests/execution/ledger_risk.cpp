// Ledger/risk acceptance tests (docs/specs/ledger-risk.md §17), independent of marketlab.
//
// Purpose: exercise the core-owned LedgerState through LedgerEngine exactly as the core
// will — prepare on an immutable base, validate, adopt the next handle — and check exact
// postings, fees, cumulative broker cents, corrections, receipt-ahead holds, send
// uncertainty, all-or-none reservation, independent-fill envelopes, deficits, quarantine,
// transaction fault atomicity and the pure liquidity/coverage helpers.
//
// Expected values are literal hand-derived numbers from the specification's worked examples
// (A, B, C, D, E, G, H, K, L, §8.2), not values read back from production output. The Python
// oracle (tests/reference/test_ledger_risk.py) recomputes them independently with Fraction.
// Test doubles: frames/groups are authored here as the gateway would deliver them; no real
// gateway, OMS, planner or ticker plant is involved, so no integrated behavior is claimed.
#define BOOST_TEST_MODULE AtlasLedgerRisk
#include <algorithm>
#include <atlas/execution/ledger.hpp>
#include <atlas/execution/liquidity.hpp>
#include <boost/test/included/unit_test.hpp>

namespace e = atlas::execution::ledger;
namespace c = atlas::contracts;
namespace w = atlas::wire;
using namespace atlas;

namespace {
// Exact literal rational.
Rational r(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Typed fixture identity (same generator as the catalog's instrument IDs).
template <class T> T id(std::uint64_t n) { return T::generated(1, n).value(); }
// Hash the complete unchanged LAB group carrier.
w::Hash hash(const w::EconomicGroup &group) {
  const auto bytes = w::encode(group);
  BOOST_REQUIRE(bytes);
  return sha256({reinterpret_cast<const char *>(bytes.value().data()), bytes.value().size()}).bytes;
}
// Load the reviewed v2 economics through the shared config contracts only.
const SharedContractBundle &bundle() {
  static auto loaded =
      load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    throw std::runtime_error(loaded.error().code + ":" + loaded.error().path);
  return *loaded.value();
}
// USD amount in whole units -> Money coefficient (scale 8).
std::int64_t usd(Rational amount) { return to_scaled_exact(amount, 8).value(); }
const InstrumentId CL = id<InstrumentId>(1);
const InstrumentId FUND = id<InstrumentId>(83);
const InstrumentId BF = id<InstrumentId>(51);
const InstrumentId OPTION = id<InstrumentId>(34);
const InstrumentId FX_SPOT = id<InstrumentId>(76);

// Harness: holds the current committed handle and applies transitions as the core would.
struct Ledger {
  e::LedgerHandle state;
  std::uint64_t input = 1;
  // Build the initial two-wallet state with optional seeded holdings and cash overrides.
  explicit Ledger(std::map<InstrumentId, std::int64_t> futures = {},
                  std::map<InstrumentId, std::int64_t> broker = {},
                  std::optional<Rational> broker_cash = std::nullopt) {
    auto cash = bundle().configuration.authoritative.broker_cash;
    if (broker_cash)
      cash.coefficient = usd(*broker_cash);
    auto made = e::LedgerEngine::initial(
        bundle().configuration.run, bundle().root, bundle().foundation->catalog,
        bundle().configuration.account_limits, bundle().configuration.authoritative.futures_cash,
        cash, std::move(futures), std::move(broker));
    BOOST_REQUIRE(made);
    state = made.value();
  }
  // Transaction key for the next ordered core input.
  e::LedgerTxnKey key() {
    return {bundle().configuration.run,
            id<BootId>(7),
            input,
            input,
            "test",
            sha256("input" + std::to_string(input))};
  }
  // Context bound to the run configuration.
  e::LedgerContext context() const { return e::ledger_context(bundle().root); }
  // Prepare without adopting; used for refusal/atomicity checks.
  Result<e::PreparedLedger, e::LedgerError> prepare(std::vector<e::LedgerOperation> ops,
                                                    e::LedgerContext ctx) {
    return e::LedgerEngine::prepare(state, key(), state->revision, std::move(ops), ctx);
  }
  Result<e::PreparedLedger, e::LedgerError> prepare(std::vector<e::LedgerOperation> ops) {
    return prepare(std::move(ops), context());
  }
  // Prepare, validate and adopt (the core's root swap); returns the staged delta.
  e::LedgerDelta commit(std::vector<e::LedgerOperation> ops) {
    auto prepared = prepare(std::move(ops));
    if (!prepared)
      BOOST_FAIL("prepare refused: " + prepared.error().primary.code + " " +
                 prepared.error().primary.path);
    BOOST_REQUIRE(e::LedgerEngine::validate(prepared.value(), state));
    auto delta = e::LedgerEngine::describe(prepared.value());
    state = prepared.value().next();
    ++input;
    return delta;
  }
  // Read the committed snapshot.
  e::FinanceSnapshot snap() const { return e::LedgerEngine::snapshot(state); }
  // Wallet projection by scope.
  e::WalletProjection wallet(c::AccountScope scope) const {
    for (const auto &w : snap().wallets)
      if (w.scope == scope)
        return w;
    BOOST_FAIL("wallet missing");
    return {};
  }
  // Signed position of an instrument in a wallet (0 when flat).
  std::int64_t position(c::AccountScope scope, InstrumentId instrument) const {
    const auto s = snap();
    const auto it = s.positions.find({scope, instrument});
    return it == s.positions.end() ? 0 : it->second;
  }
  // Committed child commitment.
  const e::CommitmentRecord &child(ChildId child) const { return state->children.at(child); }
  // Parent projection.
  e::ParentFinancialProjection parent(ParentId parent) const {
    for (const auto &p : snap().parents)
      if (p.parent == parent)
        return p;
    BOOST_FAIL("parent missing");
    return {};
  }
};

// Engine-owned mandate fixture.
e::BindParentMapping mandate(ParentId parent, Rational admitted,
                             c::Mandate kind = c::Mandate::target_exposure,
                             std::optional<InstrumentId> instrument = std::nullopt) {
  e::ParentMandate p;
  p.id = parent;
  p.basis = BasisId(1);
  p.mandate = kind;
  p.instrument = instrument;
  p.admitted = admitted;
  p.deadline_ns = 1'000'000;
  return {p};
}
// Concrete child intent at an order-entry limit coefficient.
e::ChildIntent intent(ChildId child, c::AccountScope scope, InstrumentId instrument, Side side,
                      std::int64_t quantity, std::int64_t limit_coefficient,
                      Rational progress = r(1)) {
  return {child,
          scope,
          instrument,
          side,
          scope == c::AccountScope::broker ? TimeInForce::day : TimeInForce::ioc,
          OrderLimit{limit_coefficient, instrument},
          quantity,
          progress,
          sha256("accepted:" + child.hex())};
}
// One-wave reservation operation.
e::ReserveWave wave(std::uint64_t n, ParentId parent, std::vector<e::ChildIntent> children,
                    Rational grants_after = {}) {
  return {id<ReservationId>(n), parent, id<WaveId>(n), std::move(children), grants_after};
}
// Outright futures original group with the catalog cumulative fee (USD 1 per lot).
w::EconomicGroup futures_fill(ChildId child, std::uint64_t execution, std::int64_t qty,
                              Rational price, std::uint64_t cumulative,
                              InstrumentId instrument = CL, std::uint32_t policy = 2) {
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(execution).bytes();
  g.child_id = child.bytes();
  g.group_version = 1;
  g.instrument_id = instrument.bytes();
  g.target_quantity = static_cast<std::uint64_t>(qty < 0 ? -qty : qty);
  g.cumulative_target_quantity = cumulative;
  g.target_price = price;
  g.postings.value.push_back({instrument.bytes(), qty, price, policy});
  g.cumulative_fees.value.push_back({1, static_cast<std::int64_t>(cumulative) * 100000000});
  return g;
}
// Broker original group with explicit settlement row and cumulative fee.
w::EconomicGroup broker_fill(ChildId child, std::uint64_t execution, std::int64_t steps,
                             Rational price, std::uint64_t cumulative, Rational exact,
                             Rational posted, std::int64_t cumulative_fee_coefficient) {
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(execution).bytes();
  g.child_id = child.bytes();
  g.group_version = 1;
  g.instrument_id = FUND.bytes();
  g.target_quantity = static_cast<std::uint64_t>(steps < 0 ? -steps : steps);
  g.cumulative_target_quantity = cumulative;
  g.target_price = price;
  g.postings.value.push_back({FUND.bytes(), steps, price, 166});
  g.settlements.value.push_back({1, exact, {1, usd(posted)}, subtract(exact, posted).value()});
  g.cumulative_fees.value.push_back({1, cumulative_fee_coefficient});
  return g;
}
// Replacement of a group at a new price and execution identity (fees repeated, no new fee).
w::EconomicGroup repriced(const w::EconomicGroup &old, std::uint64_t execution, Rational price,
                          std::optional<std::pair<Rational, Rational>> settlement = {}) {
  auto next = old;
  next.execution_id = id<ExecutionId>(execution).bytes();
  next.target_price = price;
  for (auto &p : next.postings.value)
    p.allocated_price = price;
  if (settlement) {
    next.settlements.value[0].exact = settlement->first;
    next.settlements.value[0].rounded.amount = usd(settlement->second);
    next.settlements.value[0].residual = subtract(settlement->first, settlement->second).value();
  }
  return next;
}
// Correction association (bust when no replacement) with its own semantic identity.
w::Correction association(ChildId child, const w::EconomicGroup &prior, std::uint64_t n,
                          std::optional<w::EconomicGroup> replacement = std::nullopt) {
  return {id<c::ReportId>(9000 + n).bytes(),
          child.bytes(),
          id<CommandId>(n).bytes(),
          prior.execution_id,
          prior.group_version,
          replacement ? std::optional(replacement->execution_id) : std::nullopt,
          static_cast<std::uint16_t>(replacement ? w::CorrectionReasonCode::price_adjustment_value
                                                 : w::CorrectionReasonCode::trade_bust_value)};
}
// Native order state frame as the gateway would deliver it.
e::ApplyPrivateFrame report(c::AccountScope scope, ChildId child, std::uint64_t original,
                            std::uint64_t filled, bool terminal, std::uint64_t sequence,
                            bool history_complete = true,
                            w::TerminalReasonCode reason = w::TerminalReasonCode::filled_value) {
  w::OrderState state{original,
                      filled,
                      terminal ? 0 : original - filled,
                      static_cast<std::uint8_t>(terminal ? w::GatewayLifecycleCode::terminal_value
                                                         : w::GatewayLifecycleCode::working_value),
                      terminal ? std::optional(static_cast<std::uint16_t>(reason)) : std::nullopt,
                      static_cast<std::uint8_t>(w::CancellationCode::none_value),
                      {1, 0}};
  w::OrderReport payload{id<c::ReportId>(5000 + sequence).bytes(),
                         child.bytes(),
                         std::nullopt,
                         std::nullopt,
                         state,
                         std::nullopt};
  const auto endpoint = scope == c::AccountScope::futures ? 1U : 5U;
  const auto bytes = w::encode(
      w::GatewayFrame{bundle().configuration.run.bytes(), 1, sequence, endpoint, payload});
  BOOST_REQUIRE(bytes);
  return {scope, bytes.value(), history_complete};
}
// Typed original group operation.
e::ApplyOriginalGroup original(c::AccountScope scope, const w::EconomicGroup &g) {
  return {scope, g, hash(g)};
}
// Outcome of the single operation in a delta.
e::OperationOutcome outcome(const e::LedgerDelta &delta, std::size_t index = 0) {
  return delta.operations.at(index).outcome;
}
} // namespace

// LR-05/LR-02/LR-08, worked example A: fees-only futures, partial fills, duplicate, bust.
BOOST_AUTO_TEST_CASE(example_a_futures_partial_fills_duplicate_and_retained_fee_bust) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  // Authorization holds max fee 5 and margin 25,000; cash itself is untouched.
  auto fut = l.wallet(c::AccountScope::futures);
  BOOST_CHECK(fut.recorded_cash == r(1'000'000));
  BOOST_CHECK(fut.held_unpaid_fees == r(5));
  BOOST_CHECK(fut.margin_upper == r(25'000));
  BOOST_CHECK(fut.available == r(974'995));
  const auto g1 = futures_fill(child, 300, 2, r(70), 2);
  const auto g2 = futures_fill(child, 301, 3, r(7001, 100), 5);
  l.commit({original(c::AccountScope::futures, g1)});
  const auto rev = l.state->revision;
  auto delta = l.commit({original(c::AccountScope::futures, g2)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::applied);
  BOOST_CHECK_EQUAL(delta.new_revision, rev + 1);
  fut = l.wallet(c::AccountScope::futures);
  BOOST_CHECK(fut.recorded_cash == r(999'995)); // fees only, no principal debit
  BOOST_CHECK(fut.charged_fees == r(5));
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 5);
  // Signed entry value 2*70*1000 + 3*70.01*1000 = 350,030 is valuation, not cash.
  const auto value = l.state->wallets.at(c::AccountScope::futures).valuation({{CL, r(0)}});
  BOOST_REQUIRE(value);
  BOOST_CHECK(value.value() == r(-350'030));
  // A duplicate second group changes nothing: no revision, no fee, no position.
  const auto before = l.state->revision;
  delta = l.commit({original(c::AccountScope::futures, g2)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::duplicate_noop);
  BOOST_CHECK_EQUAL(l.state->revision, before);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).recorded_cash == r(999'995));
  BOOST_CHECK_EQUAL(l.state->counters.economic_duplicates, 1U);
  // Terminal native history resolves the venue remainder.
  l.commit({report(c::AccountScope::futures, child, 5, 5, true, 1)});
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 0);
  // Bust the two-contract group: history stays 5, effective 3, fees retained, no refund.
  delta = l.commit({e::ApplyCorrection{c::AccountScope::futures, association(child, g1, 400),
                                       std::nullopt, std::nullopt}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::applied);
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 3);
  fut = l.wallet(c::AccountScope::futures);
  BOOST_CHECK(fut.recorded_cash == r(999'995));
  BOOST_CHECK(fut.charged_fees == r(5));
  BOOST_CHECK(fut.held_margin == r(15'000));
  const auto p = l.parent(parent);
  BOOST_CHECK(p.confirmed == r(3));
  BOOST_CHECK(p.historical == r(5));
  BOOST_CHECK(p.residual == r(2));
  BOOST_CHECK(p.resume_required); // reconciliation required; no automatic replacement order
  BOOST_CHECK_EQUAL(l.child(child).posted_historical, 5);
  BOOST_CHECK_EQUAL(l.child(child).venue_remaining, 0);
  BOOST_CHECK_EQUAL(delta.fenced_parents.size(), 1U);
  BOOST_CHECK_GT(delta.new_generation, delta.base_generation);
  // A new wave is refused while the correction requires reconciliation.
  auto refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(11), c::AccountScope::futures, CL, Side::buy, 1, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "RECONCILIATION_REQUIRED");
}

// LR-08, worked example B: price-only correction changes entry economics, never futures cash.
BOOST_AUTO_TEST_CASE(example_b_futures_price_correction_has_no_cash_effect) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7001)})});
  const auto g = futures_fill(child, 300, 5, r(70), 5);
  l.commit({original(c::AccountScope::futures, g),
            report(c::AccountScope::futures, child, 5, 5, true, 1)});
  const auto replacement = repriced(g, 301, r(7001, 100));
  l.commit({e::ApplyCorrection{c::AccountScope::futures, association(child, g, 400, replacement),
                               replacement, hash(replacement)}});
  const auto fut = l.wallet(c::AccountScope::futures);
  BOOST_CHECK(fut.recorded_cash == r(999'995));
  BOOST_CHECK(fut.charged_fees == r(5));
  BOOST_CHECK(fut.held_margin == r(25'000));
  // Valuation at mark 70 changes by 5*1000*(70-70.01) = -50.
  const auto value = l.state->wallets.at(c::AccountScope::futures).valuation({{CL, r(70)}});
  BOOST_REQUIRE(value);
  BOOST_CHECK(value.value() == r(-50));
  // Replaying the original or the association after correction never rolls back the head.
  const auto rev = l.state->revision;
  auto delta = l.commit({original(c::AccountScope::futures, g)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::duplicate_noop);
  delta = l.commit(
      {e::ApplyCorrection{c::AccountScope::futures, association(child, g, 400, replacement),
                          std::nullopt, std::nullopt}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::duplicate_noop);
  BOOST_CHECK_EQUAL(l.state->revision, rev);
  const auto again = l.state->wallets.at(c::AccountScope::futures).valuation({{CL, r(70)}});
  BOOST_CHECK(again.value() == r(-50));
}

// LR-07, worked example C: broker hold 251.06, actual fill, price correction, then bust.
BOOST_AUTO_TEST_CASE(example_c_broker_cash_fee_correction_and_bust) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  const auto B0 = r(1'000'000);
  l.commit({mandate(parent, r(10)), wave(1, parent,
                                         {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                 10'000, 2510, r(1, 1000))})});
  auto broker = l.wallet(c::AccountScope::broker);
  BOOST_CHECK(broker.held_debit == r(251));
  BOOST_CHECK(broker.held_unpaid_fees == r(5, 100));
  BOOST_CHECK(broker.rounding_allowance == r(1, 100));
  BOOST_CHECK(broker.available == subtract(B0, r(25106, 100)).value());
  // The looser planner bound (affine fee 0.07 + same cent) is 251.08 and is never charged.
  const auto *spec = bundle().foundation->catalog->find(FUND);
  const auto &fees = bundle().foundation->catalog->definitions().fees;
  const auto fee2 =
      std::find_if(fees.begin(), fees.end(), [](auto &f) { return f.id.value() == 2; });
  BOOST_CHECK(e::affine_fee_bound(*fee2, *spec, 10'000).value() == r(7, 100));
  // Futures wallet is unaffected by broker activity.
  BOOST_CHECK(l.wallet(c::AccountScope::futures).available == r(1'000'000));
  const auto g = broker_fill(child, 300, 10'000, r(25), 10'000, r(-250), r(-250), 5'000'000);
  l.commit({original(c::AccountScope::broker, g),
            report(c::AccountScope::broker, child, 10'000, 10'000, true, 1)});
  broker = l.wallet(c::AccountScope::broker);
  BOOST_CHECK(broker.recorded_cash == subtract(B0, r(25005, 100)).value());
  BOOST_CHECK(broker.held_debit == r(0));
  const auto replacement =
      repriced(g, 301, r(2501, 100), std::pair{r(-25010, 100), r(-25010, 100)});
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g, 400, replacement),
                               replacement, hash(replacement)}});
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash ==
              subtract(B0, r(25015, 100)).value());
  // Bust the active replacement head: restores -250.10 once; the fee stays charged.
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, replacement, 401),
                               std::nullopt, std::nullopt}});
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == subtract(B0, r(5, 100)).value());
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::broker, FUND), 0);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).recorded_cash == r(1'000'000));
}

// LR-06/LR-07, worked example D: cumulative cent rounding and cumulative minimum fee.
BOOST_AUTO_TEST_CASE(example_d_broker_cumulative_cents_and_fees) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(1)), wave(1, parent,
                                        {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                1000, 2500, r(1, 1000))})});
  const auto B0 = r(1'000'000);
  // Fill 1: exact -0.025 posts -0.02 (ties-even), residual -0.005; fee 0.01 (minimum).
  const auto g1 = broker_fill(child, 300, 1, r(25), 1, r(-25, 1000), r(-2, 100), 1'000'000);
  // Fill 2: cumulative exact 0.05 posts -0.03 more, residual +0.005; fee cumulative 0.01.
  const auto g2 = broker_fill(child, 301, 1, r(25), 2, r(-25, 1000), r(-3, 100), 1'000'000);
  l.commit({original(c::AccountScope::broker, g1)});
  l.commit({original(c::AccountScope::broker, g2)});
  const auto broker = l.wallet(c::AccountScope::broker);
  BOOST_CHECK(broker.recorded_cash == subtract(B0, r(6, 100)).value()); // -0.05 - 0.01 fee
  BOOST_CHECK(broker.charged_fees == r(1, 100));
  BOOST_CHECK(broker.active_residual == r(0));
  // Independently rounding the second fill (-0.02) would total -0.04: quarantined.
  Ledger bad;
  bad.commit({mandate(parent, r(1)), wave(1, parent,
                                          {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                  1000, 2500, r(1, 1000))})});
  bad.commit({original(c::AccountScope::broker, g1)});
  const auto wrong = broker_fill(child, 301, 1, r(25), 2, r(-25, 1000), r(-2, 100), 1'000'000);
  const auto delta = bad.commit({original(c::AccountScope::broker, wrong)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "SETTLEMENT_POLICY_MISMATCH");
  BOOST_CHECK(bad.wallet(c::AccountScope::broker).recorded_cash ==
              subtract(B0, r(3, 100)).value()); // prior economics preserved exactly
  BOOST_CHECK(!bad.snap().admission_open);
}

// LR-06: fee increments 0.01, 0.01, 0.00 at 2, 3, 5 shares; per-fill fees would be wrong.
BOOST_AUTO_TEST_CASE(example_d_fee_thresholds_and_policy_mismatch) {
  const auto *spec = bundle().foundation->catalog->find(FUND);
  const auto &fees = bundle().foundation->catalog->definitions().fees;
  const auto fee2 =
      std::find_if(fees.begin(), fees.end(), [](auto &f) { return f.id.value() == 2; });
  BOOST_CHECK(e::cumulative_fee(*fee2, *spec, 0).value() == r(0));
  BOOST_CHECK(e::cumulative_fee(*fee2, *spec, 2000).value() == r(1, 100));
  BOOST_CHECK(e::cumulative_fee(*fee2, *spec, 3000).value() == r(2, 100)); // 0.015 -> 0.02
  BOOST_CHECK(e::cumulative_fee(*fee2, *spec, 5000).value() == r(2, 100)); // 0.025 -> 0.02
  BOOST_CHECK(e::remaining_fee_bound(*fee2, *spec, 3000, 2000).value() == r(0));
  // A futures group whose cumulative fee disagrees with F(q) is quarantined, not charged.
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  auto g = futures_fill(child, 300, 2, r(70), 2);
  g.cumulative_fees.value[0].amount = 300000000; // claims USD 3 for two lots
  const auto delta = l.commit({original(c::AccountScope::futures, g)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "FEE_POLICY_MISMATCH");
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 0);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).recorded_cash == r(1'000'000));
}

// LR-16, worked example E: BF posts its leaf vector once, fee per target lot, margin 40,000.
BOOST_AUTO_TEST_CASE(example_e_strategy_leaf_vector_fee_and_margin) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  const auto *spec = bundle().foundation->catalog->find(BF);
  BOOST_REQUIRE(spec && spec->flattened_exposure.size() == 3);
  l.commit({mandate(parent, r(2), c::Mandate::execute_listed_strategy, BF),
            wave(1, parent, {intent(child, c::AccountScope::futures, BF, Side::buy, 2, 0)})});
  // Reservation-time envelope already uses leaf lots: 2+4+2 lots * 5,000.
  BOOST_CHECK(l.wallet(c::AccountScope::futures).margin_upper == r(40'000));
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(300).bytes();
  g.child_id = child.bytes();
  g.group_version = 1;
  g.instrument_id = BF.bytes();
  g.target_quantity = 2;
  g.cumulative_target_quantity = 2;
  const Rational prices[] = {r(70), r(71), r(72)};
  Rational quote;
  for (std::size_t n = 0; n < 3; ++n) {
    const auto &leg = spec->flattened_exposure[n];
    g.postings.value.push_back({leg.instrument.bytes(), 2 * leg.signed_contract_ratio, prices[n],
                                spec->direct_allocation.value()});
    quote = add(quote, multiply(r(leg.signed_contract_ratio), prices[n]).value()).value();
  }
  g.target_price = quote; // signed price sum 70 - 142 + 72 = 0
  g.cumulative_fees.value.push_back({1, 200000000});
  const auto delta = l.commit({original(c::AccountScope::futures, g)});
  BOOST_REQUIRE_MESSAGE(outcome(delta) == e::OperationOutcome::applied, delta.operations[0].code);
  std::int64_t gross_lots = 0;
  for (const auto &[key, steps] : l.snap().positions) {
    BOOST_CHECK(key.second != BF); // no extra synthetic strategy holding
    gross_lots += steps < 0 ? -steps : steps;
  }
  BOOST_CHECK_EQUAL(gross_lots, 8);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).charged_fees == r(2)); // not 8, not 0
  BOOST_CHECK(l.wallet(c::AccountScope::futures).held_margin == r(40'000));
  BOOST_CHECK(l.parent(parent).confirmed == r(2)); // 2 strategy lots, not 4 or 8
}

// LR-13, worked example G (rows): +10 and -10 independent children against limits +/-6.
BOOST_AUTO_TEST_CASE(example_g_linear_support_bounds_never_net_children) {
  e::LinearRiskRow row{"factor", "base", "lots", {{CL, r(1)}}, r(6), r(6)};
  std::vector<e::CommitmentVector> children(2);
  children[0].maximum_change = {{CL, 10}};
  children[1].maximum_change = {{CL, -10}};
  const auto bounds = e::support_bounds(row, {}, children);
  BOOST_REQUIRE(bounds);
  BOOST_CHECK(bounds.value().first == r(10));
  BOOST_CHECK(bounds.value().second == r(-10));
  // Exhaustive enumeration of every legal fill step pair matches the support bounds exactly.
  Rational hi = r(-1000), lo = r(1000);
  for (int a = 0; a <= 10; ++a)
    for (int b = 0; b <= 10; ++b) {
      const auto v = r(a - b);
      hi = std::max(hi, v);
      lo = std::min(lo, v);
    }
  BOOST_CHECK(hi == bounds.value().first);
  BOOST_CHECK(lo == bounds.value().second);
  e::RiskInput in;
  in.catalog = bundle().foundation->catalog.get();
  in.limits = bundle().configuration.account_limits;
  in.commitments = children;
  for (auto &child : in.commitments) {
    child.scope = c::AccountScope::futures;
    child.currency = CurrencyId(1);
  }
  in.rows = {row};
  const auto envelope = e::evaluate(in);
  BOOST_REQUIRE(envelope);
  // Both signs of the named row breach (the input carries no wallet cash, so a separate
  // INSUFFICIENT_WALLET_CASH row is also correctly reported).
  const auto stress =
      std::count_if(envelope.value().violations.begin(), envelope.value().violations.end(),
                    [](const auto &v) { return v.code == "STRESS_LIMIT"; });
  BOOST_CHECK_EQUAL(stress, 2);
}

// LR-13, worked example G (margin): +5 held, two independent sell-6 children => U = 7.
BOOST_AUTO_TEST_CASE(example_g_margin_interval_through_zero) {
  Ledger l({{CL, 5}});
  const auto parent = id<ParentId>(1);
  l.commit({mandate(parent, r(12)),
            wave(1, parent,
                 {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::sell, 6, 7000),
                  intent(id<ChildId>(11), c::AccountScope::futures, CL, Side::sell, 6, 7000)})});
  const auto fut = l.wallet(c::AccountScope::futures);
  BOOST_CHECK(fut.held_margin == r(25'000));
  BOOST_CHECK(fut.margin_upper == r(35'000)); // [-7, 5] -> 7 lots, not 5 or 1
  // Exhaustive check of every fill state of both children.
  std::int64_t worst = 0;
  for (int a = 0; a <= 6; ++a)
    for (int b = 0; b <= 6; ++b)
      worst = std::max<std::int64_t>(worst, std::abs(5 - a - b));
  BOOST_CHECK_EQUAL(worst, 7);
}

// LR-11/§8.2: receipt-ahead terminal keeps the missing filled allowance; group releases it.
BOOST_AUTO_TEST_CASE(receipt_ahead_terminal_retains_unposted_allowance) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 10, 7000)})});
  l.commit({original(c::AccountScope::futures, futures_fill(child, 300, 2, r(70), 2))});
  l.commit({report(c::AccountScope::futures, child, 10, 6, true, 1)});
  const auto &k = l.child(child);
  BOOST_CHECK_EQUAL(k.venue_remaining, 0);
  BOOST_CHECK_EQUAL(k.unposted_allowance, 4);
  BOOST_CHECK_EQUAL(k.definitively_unfilled, 4);
  const auto p = l.parent(parent);
  BOOST_CHECK(p.unposted_progress == r(4));
  BOOST_CHECK(p.venue_fillable_progress == r(0));
  // The missing 4 still holds fee and margin capacity: 2 posted lots + 4 unposted.
  BOOST_CHECK(l.wallet(c::AccountScope::futures).held_unpaid_fees == r(4));
  BOOST_CHECK(l.wallet(c::AccountScope::futures).margin_upper == r(30'000));
  l.commit({original(c::AccountScope::futures, futures_fill(child, 301, 4, r(70), 6))});
  BOOST_CHECK_EQUAL(l.child(child).unposted_allowance, 0);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 0);
  BOOST_CHECK(l.parent(parent).confirmed == r(6));
}

// LR-04: a terminal report after a history gap releases nothing beyond actual postings.
BOOST_AUTO_TEST_CASE(untrusted_terminal_history_keeps_conservative_allowance) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 10, 7000)})});
  l.commit({original(c::AccountScope::futures, futures_fill(child, 300, 2, r(70), 2))});
  l.commit({report(c::AccountScope::futures, child, 10, 6, true, 1, false)});
  BOOST_CHECK_EQUAL(l.child(child).unposted_allowance, 8);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 8);
  // A later trusted complete-history terminal report may release the proven unfilled 4.
  l.commit({report(c::AccountScope::futures, child, 10, 6, true, 2, true)});
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 4);
}

// LR-12: send uncertainty never releases; proven never-started release is idempotent.
BOOST_AUTO_TEST_CASE(send_uncertainty_and_never_sent_release) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto a = id<ChildId>(10), b = id<ChildId>(11);
  l.commit({mandate(parent, r(10)),
            wave(1, parent,
                 {intent(a, c::AccountScope::futures, CL, Side::buy, 5, 7000),
                  intent(b, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  const auto gen = l.state->dispatch_generation;
  l.commit(
      {e::ApplyTransport{a, id<c::AttemptId>(1), c::TransportOutcomeKind::partial_possibly_sent}});
  BOOST_CHECK(l.child(a).certainty == c::ExecutionCertainty::unknown);
  // A later zero-byte outcome for a retry cannot erase the possibly-started attempt.
  auto refused = l.prepare({e::WithdrawNeverSent{
      a, id<c::AttemptId>(2), c::TransportOutcomeKind::zero_bytes_sent, gen, {}}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "RECONCILIATION_REQUIRED");
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(a)), 5);
  // Stale fence generation evidence is refused.
  refused = l.prepare({e::WithdrawNeverSent{
      b, id<c::AttemptId>(3), c::TransportOutcomeKind::zero_bytes_sent, gen + 9, {}}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "DISPATCH_FENCED");
  // Proven never-started child releases its whole commitment once.
  l.commit({e::WithdrawNeverSent{
      b, id<c::AttemptId>(3), c::TransportOutcomeKind::zero_bytes_sent, gen, {}}});
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(b)), 0);
  BOOST_CHECK_EQUAL(l.state->counters.never_sent_releases, 1U);
  const auto rev = l.state->revision;
  l.commit({e::WithdrawNeverSent{
      b, id<c::AttemptId>(3), c::TransportOutcomeKind::zero_bytes_sent, gen, {}}});
  BOOST_CHECK_EQUAL(l.state->revision, rev);
  BOOST_CHECK_EQUAL(l.state->counters.never_sent_releases, 1U);
  // Only a fee/margin for the 5 possibly-sent lots remains held.
  BOOST_CHECK(l.wallet(c::AccountScope::futures).held_unpaid_fees == r(5));
}

// LR-11/H: C+M+G conservation; a fill moves M into C atomically; over-target is refused.
BOOST_AUTO_TEST_CASE(example_h_parent_conservation_and_atomic_progress) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10))});
  auto refused = l.prepare(
      {wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)}, r(6))});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "PARENT_PROGRESS_LIMIT");
  l.commit(
      {wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)}, r(1))});
  auto p = l.parent(parent);
  BOOST_CHECK(p.confirmed == r(0));
  BOOST_CHECK(p.venue_fillable_progress == r(5));
  l.commit({original(c::AccountScope::futures, futures_fill(child, 300, 1, r(70), 1))});
  p = l.parent(parent);
  BOOST_CHECK(p.confirmed == r(1));
  BOOST_CHECK(add(p.venue_fillable_progress, p.unposted_progress).value() == r(4));
  // A cancel request or timeout is not an input that changes commitments: only reports do.
  l.commit({report(c::AccountScope::futures, child, 5, 1, false, 1)});
  BOOST_CHECK(l.parent(parent).venue_fillable_progress == r(4));
}

// LR-11: wave reservation is all-or-none; any invalid child installs nothing.
BOOST_AUTO_TEST_CASE(wave_reservation_is_all_or_none) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  l.commit({mandate(parent, r(20))});
  const auto before = l.state;
  auto refused = l.prepare({wave(
      1, parent,
      {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::buy, 5, 7000),
       intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy, 0, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "INVALID_QUANTITY");
  BOOST_CHECK(l.state == before);
  BOOST_CHECK(l.state->children.empty());
  // A futures plus broker wave commits both wallets together.
  l.commit({wave(1, parent,
                 {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::buy, 5, 7000),
                  intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy, 10'000, 2500,
                         r(1, 1000))})});
  BOOST_CHECK_EQUAL(l.state->children.size(), 2U);
  BOOST_CHECK_EQUAL(l.state->reservations.size(), 1U);
  // Off-tick limit and unsupported products are refused before authorization.
  refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(12), c::AccountScope::futures, CL, Side::buy, 1, 700001)})});
  BOOST_REQUIRE(!refused);
  refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(12), c::AccountScope::futures, OPTION, Side::buy, 1, 100)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "UNSUPPORTED_FINANCIAL_POLICY");
  BOOST_CHECK_EQUAL(refused.error().primary.row, "LAB_PREMIUM_UPFRONT_V1");
  refused = l.prepare({wave(
      2, parent,
      {intent(id<ChildId>(12), c::AccountScope::futures, FX_SPOT, Side::buy, 1000, 110000000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "UNSUPPORTED_FINANCIAL_POLICY");
  // A fund in the futures wallet is a wallet/policy mismatch.
  refused = l.prepare({wave(2, parent,
                            {intent(id<ChildId>(12), c::AccountScope::futures, FUND, Side::buy,
                                    1000, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "SETTLEMENT_POLICY_MISMATCH");
}

// LR-07/K: a covered sale needs its own fee cash; aggregate independent sells need inventory.
BOOST_AUTO_TEST_CASE(example_k_fee_cash_and_covered_sales) {
  const auto parent = id<ParentId>(1);
  {
    Ledger l({}, {{FUND, 1000}}, r(0));
    l.commit({mandate(parent, r(1))});
    auto refused = l.prepare({wave(1, parent,
                                   {intent(id<ChildId>(10), c::AccountScope::broker, FUND,
                                           Side::sell, 1000, 2500, r(1, 1000))})});
    BOOST_REQUIRE(!refused);
    BOOST_CHECK_EQUAL(refused.error().primary.code, "INSUFFICIENT_WALLET_CASH");
  }
  Ledger l({}, {{FUND, 1000}}, r(1000));
  l.commit({mandate(parent, r(2))});
  auto refused = l.prepare({wave(
      1, parent,
      {intent(id<ChildId>(10), c::AccountScope::broker, FUND, Side::sell, 600, 2500, r(1, 1000)),
       intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::sell, 600, 2500, r(1, 1000)),
       intent(id<ChildId>(12), c::AccountScope::broker, FUND, Side::buy, 500, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  bool uncovered = false;
  for (const auto &row : refused.error().rows)
    uncovered = uncovered || row.code == "UNCOVERED_SELL";
  BOOST_CHECK(uncovered);
}

// LR-09: a valid authoritative correction revealing negative cash posts and fences admission.
BOOST_AUTO_TEST_CASE(deficit_from_authoritative_correction_is_posted_not_clipped) {
  Ledger l({}, {}, r(260));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10)), wave(1, parent,
                                         {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                 10'000, 2510, r(1, 1000))})});
  const auto g = broker_fill(child, 300, 10'000, r(25), 10'000, r(-250), r(-250), 5'000'000);
  l.commit({original(c::AccountScope::broker, g),
            report(c::AccountScope::broker, child, 10'000, 10'000, true, 1)});
  const auto replacement = repriced(g, 301, r(2610, 100), std::pair{r(-261), r(-261)});
  const auto delta =
      l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g, 400, replacement),
                                   replacement, hash(replacement)}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::applied);
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(-105, 100));
  BOOST_REQUIRE(!l.snap().deficits.empty());
  BOOST_CHECK_EQUAL(l.snap().deficits.front().row.code, "INSUFFICIENT_WALLET_CASH");
  BOOST_CHECK(!l.snap().admission_open);
}

// LR-02/LR-03: identity conflicts, history gaps and cross-wallet reuse quarantine and freeze.
BOOST_AUTO_TEST_CASE(identity_conflicts_and_gaps_quarantine_without_economics) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto fut = id<ChildId>(10), brk = id<ChildId>(11);
  l.commit({mandate(parent, r(20)),
            wave(1, parent,
                 {intent(fut, c::AccountScope::futures, CL, Side::buy, 5, 7000),
                  intent(brk, c::AccountScope::broker, FUND, Side::buy, 1000, 2500, r(1, 1000))})});
  const auto g = futures_fill(fut, 300, 2, r(70), 2);
  l.commit({original(c::AccountScope::futures, g)});
  // Same execution ID with different content.
  auto conflicting = futures_fill(fut, 300, 2, r(7001, 100), 2);
  auto delta = l.commit({original(c::AccountScope::futures, conflicting)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "EXECUTION_IDENTITY_CONFLICT");
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 2);
  // The same execution ID reused for a broker child is a run-wide owner conflict.
  const auto reuse = broker_fill(brk, 300, 1, r(25), 1, r(-25, 1000), r(-2, 100), 1'000'000);
  delta = l.commit({original(c::AccountScope::broker, reuse)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "EXECUTION_IDENTITY_CONFLICT");
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::broker, FUND), 0);
  // A cumulative gap is not inferred: quarantined for replay/status.
  delta = l.commit({original(c::AccountScope::futures, futures_fill(fut, 302, 1, r(70), 4))});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "EXECUTION_HISTORY_GAP");
  // Nonempty settlements on pure futures are refused by the fees-only policy.
  auto principal = futures_fill(fut, 303, 1, r(70), 3);
  principal.settlements.value.push_back({1, r(-70000), {1, usd(r(-70000))}, r(0)});
  delta = l.commit({original(c::AccountScope::futures, principal)});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "SETTLEMENT_POLICY_MISMATCH");
  BOOST_CHECK(l.wallet(c::AccountScope::futures).recorded_cash == r(999'998));
  BOOST_CHECK_GE(l.state->counters.identity_conflicts, 2U);
  // Admission is frozen; reservations, commitments and holds are retained.
  BOOST_CHECK(!l.snap().admission_open);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(fut)), 3);
  auto refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(12), c::AccountScope::futures, CL, Side::buy, 1, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "RECONCILIATION_REQUIRED");
}

// LR-03: fragments assemble only when complete; duplicates are no-ops; no partial effects.
BOOST_AUTO_TEST_CASE(fragment_assembly_posts_only_complete_groups) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  const auto g = futures_fill(child, 300, 5, r(70), 5);
  const auto body = w::encode(g).value();
  const auto split = body.size() / 2;
  std::vector<w::Bytes> parts{w::Bytes(body.begin(), body.begin() + static_cast<long>(split)),
                              w::Bytes(body.begin() + static_cast<long>(split), body.end())};
  const auto frame = [&](std::uint16_t index, std::uint64_t seq) {
    w::ExecutionFragment f{id<c::ReportId>(7000 + seq).bytes(),
                           child.bytes(),
                           g.execution_id,
                           1,
                           index,
                           2,
                           hash(g),
                           {parts[index]}};
    return e::ApplyPrivateFrame{
        c::AccountScope::futures,
        w::encode(w::GatewayFrame{bundle().configuration.run.bytes(), 1, seq, 1, f}).value(), true};
  };
  l.commit({frame(1, 1)});
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 0);
  BOOST_CHECK(!l.snap().admission_open); // pending fragments fence admission
  l.commit({frame(1, 2)});               // duplicate identical fragment: no-op
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 0);
  l.commit({frame(0, 3)});
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 5);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).charged_fees == r(5));
}

// LR-10: every failure before adoption leaves the old complete root; validation binds base.
BOOST_AUTO_TEST_CASE(transaction_faults_leave_the_prior_root_intact) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  const auto base = l.state;
  const auto snapshot_before = l.snap();
  const auto g = futures_fill(child, 300, 5, r(70), 5);
  for (std::size_t n = 0; n < 2; ++n) {
    auto ctx = l.context();
    ctx.inject_failure_after = n;
    auto failed = l.prepare({original(c::AccountScope::futures, g),
                             report(c::AccountScope::futures, child, 5, 5, true, 1)},
                            ctx);
    BOOST_REQUIRE(!failed);
    BOOST_CHECK_EQUAL(failed.error().primary.code, "INJECTED_FAULT");
    BOOST_CHECK(l.state == base);
    BOOST_CHECK(l.snap().revision == snapshot_before.revision);
    BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 0);
  }
  // Byte budget is preflighted before staging.
  auto ctx = l.context();
  ctx.byte_budget = 16;
  auto failed = l.prepare({original(c::AccountScope::futures, g)}, ctx);
  BOOST_REQUIRE(!failed);
  BOOST_CHECK_EQUAL(failed.error().primary.code, "CAPACITY_EXCEEDED");
  // Stale expected revision is refused.
  auto stale = e::LedgerEngine::prepare(l.state, l.key(), l.state->revision - 1,
                                        {original(c::AccountScope::futures, g)}, l.context());
  BOOST_REQUIRE(!stale);
  BOOST_CHECK_EQUAL(stale.error().primary.code, "STALE_PLAN");
  // A preparation validated against a different (newer) base is rejected.
  auto first = l.prepare({original(c::AccountScope::futures, g)});
  BOOST_REQUIRE(first);
  auto second = l.prepare({report(c::AccountScope::futures, child, 5, 0, false, 1)});
  BOOST_REQUIRE(second);
  l.state = second.value().next();
  BOOST_CHECK(!e::LedgerEngine::validate(first.value(), l.state));
  // Combined fact + native state in one transition: readers see both or neither.
  l.state = base;
  l.commit({original(c::AccountScope::futures, g),
            report(c::AccountScope::futures, child, 5, 5, true, 1)});
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 5);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 0);
  BOOST_CHECK(base->children.at(child).posted_historical == 0); // base never mutated
}

// LR-24: future-receipt slots are reserved before authorization; overflow refuses admission.
BOOST_AUTO_TEST_CASE(future_receipt_budget_bounds_admission) {
  Ledger l;
  auto modified = std::make_shared<e::LedgerState>(*l.state);
  modified->receipt_capacity = 20;
  l.state = modified;
  const auto parent = id<ParentId>(1);
  l.commit({mandate(parent, r(100))});
  // A 0.001-share DAY order may report one group per step: 1,000 + 8 slots > 20.
  auto refused = l.prepare({wave(1, parent,
                                 {intent(id<ChildId>(10), c::AccountScope::broker, FUND, Side::buy,
                                         1000, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "ACCOUNTING_RETENTION_EXHAUSTED");
  l.commit({wave(1, parent,
                 {intent(id<ChildId>(11), c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  BOOST_CHECK_EQUAL(l.snap().receipt_slots_reserved, 13U);
  refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(12), c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "ACCOUNTING_RETENTION_EXHAUSTED");
  // Terminal complete history returns the unused slots once.
  l.commit({report(c::AccountScope::futures, id<ChildId>(11), 5, 0, true, 1, true,
                   w::TerminalReasonCode::ioc_remainder_cancelled_value)});
  BOOST_CHECK_EQUAL(l.snap().receipt_slots_reserved, 0U);
}

// LR-11: account gross and margin caps are evaluated over the whole commitment set.
BOOST_AUTO_TEST_CASE(margin_cap_counts_all_independent_children) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  l.commit({mandate(parent, r(100))});
  // With the fixture's USD 1,000,000 gross cap, 15 CL lots at the 70 reference (1,050,000)
  // breach gross before margin; frozen-reference gross is checked at the worst magnitude.
  auto gross = l.prepare({wave(
      1, parent, {intent(id<ChildId>(9), c::AccountScope::futures, CL, Side::buy, 15, 7000)})});
  BOOST_REQUIRE(!gross);
  BOOST_CHECK_EQUAL(gross.error().primary.code, "GROSS_LIMIT");
  // Raise only the gross cap in a staged copy to isolate the USD 250,000 margin cap.
  auto modified = std::make_shared<e::LedgerState>(*l.state);
  modified->limits.gross_cap.coefficient = usd(r(100'000'000));
  l.state = modified;
  // 50 CL lots = 250,000 margin, exactly the cap; one more lot breaches it.
  l.commit({wave(1, parent,
                 {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::buy, 50, 7000)})});
  BOOST_CHECK(l.wallet(c::AccountScope::futures).margin_upper == r(250'000));
  auto refused = l.prepare({wave(2, parent,
                                 {intent(id<ChildId>(11), c::AccountScope::futures,
                                         id<InstrumentId>(2), Side::sell, 1, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "MARGIN_LIMIT");
}

// CLOSE_INSTRUMENT: reductions cannot exceed held inventory or cross through zero.
BOOST_AUTO_TEST_CASE(close_instrument_rights_are_exclusive) {
  Ledger l({{CL, 3}});
  const auto parent = id<ParentId>(1);
  l.commit({mandate(parent, r(3), c::Mandate::close_instrument, CL)});
  auto refused = l.prepare({wave(
      1, parent, {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::sell, 4, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "CLOSE_INVENTORY_COMMITTED");
  refused = l.prepare({wave(
      1, parent, {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::buy, 1, 7000)})});
  BOOST_REQUIRE(!refused);
  l.commit({wave(1, parent,
                 {intent(id<ChildId>(10), c::AccountScope::futures, CL, Side::sell, 3, 7000)})});
}

// Instrumentation: planner snapshot keeps wallets separate and exposes revision.
BOOST_AUTO_TEST_CASE(account_snapshot_never_sums_wallets) {
  Ledger l({}, {}, r(500));
  const auto snapshot = e::LedgerEngine::account_snapshot(l.state);
  BOOST_CHECK_EQUAL(snapshot.cash_accounts.size(), 2U);
  BOOST_CHECK_EQUAL(snapshot.native_account.broker_cash.coefficient, usd(r(500)));
  BOOST_CHECK_EQUAL(snapshot.native_account.futures_cash.coefficient, usd(r(1'000'000)));
  BOOST_CHECK_EQUAL(snapshot.revision, l.state->revision);
  const auto policies = l.snap().policies;
  BOOST_CHECK(std::find(policies.begin(), policies.end(), e::kPremiumPolicyProposed) ==
              policies.end());
}

// LR-14, worked example F: shared A-B capacity 4 refuses 3 deep + 2 shallow.
BOOST_AUTO_TEST_CASE(example_f_shared_primitive_capacity) {
  const c::PrimitiveResourceKey ab{id<InstrumentId>(2), 1, Side::sell,
                                   Price{9970, id<InstrumentId>(2)}, 1};
  const c::PrimitiveResourceKey deep{id<InstrumentId>(3), 1, Side::sell,
                                     Price{9960, id<InstrumentId>(3)}, 1};
  std::vector<e::ActionConsumption> actions{
      {1, {{ab, ContractQty::make(1).value()}}},                                        // shallow
      {2, {{ab, ContractQty::make(1).value()}, {deep, ContractQty::make(1).value()}}}}; // deep
  const auto version = [](c::PrimitiveResourceKey key, std::int64_t qty) {
    c::ResourceVersion v;
    v.key = key;
    v.view.validity = c::Validity::valid;
    v.view.coverage.status = c::Coverage::complete;
    v.available = ContractQty::make(qty).value();
    return v;
  };
  const std::vector<c::ResourceVersion> available{version(ab, 4), version(deep, 3)};
  auto ok = e::check_capacity(actions, {{2, 3}, {1, 1}}, {}, available);
  BOOST_REQUIRE(ok);
  BOOST_CHECK(ok.value().admissible);
  auto bad = e::check_capacity(actions, {{2, 3}, {1, 2}}, {}, available);
  BOOST_REQUIRE(bad);
  BOOST_CHECK(!bad.value().admissible);
  BOOST_REQUIRE_EQUAL(bad.value().limiting.size(), 1U);
  BOOST_CHECK_EQUAL(bad.value().limiting[0].requested, 5);
  // A retained hold reduces usable capacity; unknown depth is not capacity.
  e::LiquidityHold hold;
  hold.key = ab;
  hold.steps = 2;
  hold.component = id<c::ConflictId>(1);
  auto held = e::check_capacity(actions, {{1, 3}}, {hold}, available);
  BOOST_CHECK(!held.value().admissible);
  auto unknown = e::check_capacity(actions, {{2, 1}}, {}, {version(ab, 4)});
  BOOST_CHECK(!unknown.value().admissible);
  BOOST_CHECK_EQUAL(unknown.value().unavailable.size(), 1U);
  // Components lock all-or-none in stable order.
  std::set<c::ConflictId> locked;
  BOOST_CHECK(e::try_lock_components(locked, {id<c::ConflictId>(2), id<c::ConflictId>(1)}));
  BOOST_CHECK(!e::try_lock_components(locked, {id<c::ConflictId>(3), id<c::ConflictId>(1)}));
  BOOST_CHECK_EQUAL(locked.size(), 2U);
}

namespace {
// Committed/required channel cut literal.
c::ChannelCut cut(std::uint32_t channel, std::uint64_t epoch, std::uint64_t packet,
                  std::uint32_t message, std::uint64_t event) {
  return c::ChannelCut{ChannelId(channel), ChannelEpoch::make(epoch).value(),
                       PacketSeq::make(packet).value(), message, event};
}
// A five-step hold on one primitive key.
e::LiquidityHold five_step_hold() {
  e::LiquidityHold hold;
  hold.steps = 5;
  hold.component = id<c::ConflictId>(1);
  return hold;
}
} // namespace

// LR-15, worked example L: coverage needs the exact message ordinal on every channel/epoch.
BOOST_AUTO_TEST_CASE(example_l_public_depletion_coverage) {
  auto hold = five_step_hold();
  BOOST_REQUIRE(e::observe_hold_fill(hold, 3, std::vector{cut(1, 1, 12, 1, 121)}));
  e::observe_hold_terminal(hold, true);
  // Message 0 of packet 12 does not cover message 1 of the same packet.
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 12, 0, 120)}, true) ==
              e::HoldPhase::consumed_uncovered);
  // An epoch reset without a bridge does not satisfy the epoch-1 fence.
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 2, 50, 0, 500)}, true) ==
              e::HoldPhase::consumed_uncovered);
  // Unavailable generation is not coverage even with a covering cut.
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 12, 1, 121)}, false) ==
              e::HoldPhase::consumed_uncovered);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 3); // live remainder released by terminal proof
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 12, 1, 121)}, true) == e::HoldPhase::retired);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 0);
  // Missing channel evidence and empty requirement vectors are not satisfied.
  BOOST_CHECK(!e::coverage_satisfied({cut(1, 1, 12, 1, 121), cut(2, 1, 5, 0, 50)},
                                     {cut(1, 1, 12, 1, 121)}, true));
  BOOST_CHECK(!e::coverage_satisfied({}, {cut(1, 1, 12, 1, 121)}, true));
}

// Finding 3: covered cuts alone never retire a hold whose order may still fill.
BOOST_AUTO_TEST_CASE(liquidity_hold_live_remainder_needs_terminal_complete_history) {
  auto hold = five_step_hold();
  // Partial fill 2 of 5, covered publication: consumed released, live 3 stays reserved.
  BOOST_REQUIRE(e::observe_hold_fill(hold, 2, std::vector{cut(1, 1, 10, 0, 100)}));
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 10, 0, 100)}, true) ==
              e::HoldPhase::consumed_uncovered);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 3);
  // A further fill re-protects the new depletion until its own watermark is covered.
  BOOST_REQUIRE(e::observe_hold_fill(hold, 4, std::vector{cut(1, 1, 11, 2, 112)}));
  BOOST_CHECK_EQUAL(e::held_steps(hold), 5);
  e::advance_hold(hold, {cut(1, 1, 10, 0, 100)}, true);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 5); // union not covered: fill 2 still uncovered
  e::advance_hold(hold, {cut(1, 1, 11, 2, 112)}, true);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 1); // all depletion covered; live 1 remains
  BOOST_CHECK(hold.phase != e::HoldPhase::retired);
  // Duplicate/backwards consumption and over-consumption are refused.
  BOOST_CHECK(e::observe_hold_fill(hold, 4, std::vector{cut(1, 1, 11, 2, 112)}));
  BOOST_CHECK(!e::observe_hold_fill(hold, 3, std::nullopt));
  BOOST_CHECK(!e::observe_hold_fill(hold, 6, std::nullopt));
  // Terminal complete history releases the live remainder and retires the covered hold.
  e::observe_hold_terminal(hold, true);
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 11, 2, 112)}, true) == e::HoldPhase::retired);
  // Retired holds never resurrect, and late fills are contradictions.
  BOOST_CHECK(!e::observe_hold_fill(hold, 5, std::vector{cut(1, 1, 12, 0, 120)}));
}

// Finding 3: an out-of-order terminal report (ahead of fills) without completeness proof
// keeps the whole hold; the later fill consumes protected capacity, not released capacity.
BOOST_AUTO_TEST_CASE(liquidity_hold_out_of_order_terminal_keeps_reservation) {
  auto hold = five_step_hold();
  e::observe_hold_terminal(hold, false);
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 99, 0, 990)}, true) == e::HoldPhase::live);
  BOOST_CHECK_EQUAL(e::held_steps(hold), 5);
  BOOST_REQUIRE(e::observe_hold_fill(hold, 5, std::vector{cut(1, 1, 20, 0, 200)}));
  BOOST_CHECK_EQUAL(e::held_steps(hold), 5);
  e::advance_hold(hold, {cut(1, 1, 20, 0, 200)}, true);
  BOOST_CHECK(hold.phase == e::HoldPhase::consumed_uncovered); // no completeness proof yet
  BOOST_CHECK_EQUAL(e::held_steps(hold), 0); // fully consumed and covered; live remainder 0
  // A fill after asserted complete history is contradictory evidence.
  auto other = five_step_hold();
  e::observe_hold_terminal(other, true);
  BOOST_CHECK(!e::observe_hold_fill(other, 1, std::vector{cut(1, 1, 1, 0, 10)}));
  // Completeness proven later upgrades and retires once coverage holds.
  e::observe_hold_terminal(hold, true);
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 20, 0, 200)}, true) == e::HoldPhase::retired);
}

// Finding 3: incomplete watermark unions and epoch changes never prove coverage.
BOOST_AUTO_TEST_CASE(liquidity_hold_incomplete_union_and_epochs) {
  // Two channels in the union: covering only one is insufficient.
  auto hold = five_step_hold();
  BOOST_REQUIRE(
      e::observe_hold_fill(hold, 2, std::vector{cut(1, 1, 10, 0, 100), cut(2, 1, 7, 0, 70)}));
  e::observe_hold_terminal(hold, true);
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 50, 0, 500)}, true) ==
              e::HoldPhase::consumed_uncovered);
  BOOST_CHECK(e::advance_hold(hold, {cut(1, 1, 50, 0, 500), cut(2, 1, 7, 0, 70)}, true) ==
              e::HoldPhase::retired);
  // A fill with no watermark makes the union permanently incomplete.
  auto blind = five_step_hold();
  BOOST_REQUIRE(e::observe_hold_fill(blind, 1, std::vector{cut(1, 1, 10, 0, 100)}));
  BOOST_REQUIRE(e::observe_hold_fill(blind, 2, std::nullopt));
  e::observe_hold_terminal(blind, true);
  BOOST_CHECK(e::advance_hold(blind, {cut(1, 1, 999, 9, 9999)}, true) ==
              e::HoldPhase::consumed_uncovered);
  BOOST_CHECK_EQUAL(e::held_steps(blind), 2);
  // Watermarks from two epochs of one channel are kept separately; a new-epoch cut never
  // covers the old-epoch requirement.
  auto reset = five_step_hold();
  BOOST_REQUIRE(e::observe_hold_fill(reset, 1, std::vector{cut(1, 1, 30, 0, 300)}));
  BOOST_REQUIRE(e::observe_hold_fill(reset, 2, std::vector{cut(1, 2, 3, 0, 30)}));
  BOOST_CHECK_EQUAL(reset.required.size(), 2U);
  e::observe_hold_terminal(reset, true);
  BOOST_CHECK(e::advance_hold(reset, {cut(1, 2, 100, 0, 1000)}, true) ==
              e::HoldPhase::consumed_uncovered);
  BOOST_CHECK(e::advance_hold(reset, {cut(1, 2, 100, 0, 1000), cut(1, 1, 30, 0, 300)}, true) ==
              e::HoldPhase::retired);
  // Same channel/epoch watermarks keep only the covering maximum.
  auto merged = five_step_hold();
  BOOST_REQUIRE(e::observe_hold_fill(merged, 1, std::vector{cut(1, 1, 30, 1, 301)}));
  BOOST_REQUIRE(e::observe_hold_fill(merged, 2, std::vector{cut(1, 1, 29, 0, 290)}));
  BOOST_REQUIRE_EQUAL(merged.required.size(), 1U);
  BOOST_CHECK(merged.required[0] == cut(1, 1, 30, 1, 301));
}

// Finding 3: the no-match release requires complete terminal history with zero consumption.
BOOST_AUTO_TEST_CASE(liquidity_hold_no_match_proof) {
  auto untouched = five_step_hold();
  BOOST_CHECK(e::advance_hold(untouched, {}, true) == e::HoldPhase::live); // no evidence
  e::observe_hold_terminal(untouched, false);
  BOOST_CHECK(e::advance_hold(untouched, {}, true) == e::HoldPhase::live); // gap possible
  BOOST_CHECK_EQUAL(e::held_steps(untouched), 5);
  e::observe_hold_terminal(untouched, true);
  BOOST_CHECK(e::advance_hold(untouched, {}, false) == e::HoldPhase::retired); // no fence needed
  BOOST_CHECK_EQUAL(e::held_steps(untouched), 0);
}

// LR-13: exhaustive small universes — interval margin equals the true worst portfolio margin
// for single-leaf children and bounds it for correlated strategy children.
BOOST_AUTO_TEST_CASE(exhaustive_interval_margin_matches_enumeration) {
  const auto *catalog = bundle().foundation->catalog.get();
  const InstrumentId A = id<InstrumentId>(1), B = id<InstrumentId>(2);
  for (int pa = -3; pa <= 3; ++pa)
    for (int x = -3; x <= 3; ++x)
      for (int y = -3; y <= 3; ++y) {
        e::RiskInput in;
        in.catalog = catalog;
        in.limits = bundle().configuration.account_limits;
        if (pa)
          in.positions[{c::AccountScope::futures, A}] = pa;
        e::CommitmentVector cx, cy;
        cx.scope = cy.scope = c::AccountScope::futures;
        cx.currency = cy.currency = CurrencyId(1);
        cx.maximum_change = {{A, x}};
        cy.maximum_change = {{A, y}, {B, -y}}; // correlated two-leg child
        in.commitments = {cx, cy};
        const auto envelope = e::evaluate(in);
        BOOST_REQUIRE(envelope);
        Rational margin;
        for (const auto &w : envelope.value().wallets)
          if (w.scope == c::AccountScope::futures)
            margin = w.margin_upper;
        Rational worst;
        const int sx = x < 0 ? -1 : 1, sy = y < 0 ? -1 : 1;
        for (int i = 0; i <= std::abs(x); ++i)
          for (int j = 0; j <= std::abs(y); ++j) {
            const auto a = pa + sx * i + sy * j, b = -sy * j;
            worst = std::max(worst, r(5000 * (std::abs(a) + std::abs(b))));
          }
        BOOST_CHECK(margin >= worst);
        if (y == 0)
          BOOST_CHECK(margin == worst);
      }
}

// LR-08: after a bust, reconcile requires the current ledger generation; resume is explicit,
// strictly before the deadline, and clears the correction fence only once.
BOOST_AUTO_TEST_CASE(correction_reconcile_and_explicit_resume) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  const auto g = futures_fill(child, 300, 5, r(70), 5);
  l.commit({original(c::AccountScope::futures, g),
            report(c::AccountScope::futures, child, 5, 5, true, 1)});
  l.commit({e::ApplyCorrection{c::AccountScope::futures, association(child, g, 400), std::nullopt,
                               std::nullopt}});
  BOOST_CHECK(l.parent(parent).resume_required);
  // Resume before reconciliation is refused; stale generation reconcile is refused.
  BOOST_CHECK(!l.prepare({e::ExplicitResume{parent, 10}}));
  auto stale =
      l.prepare({e::ReconcileCorrection{parent, l.state->dispatch_generation - 1, true, true}});
  BOOST_REQUIRE(!stale);
  BOOST_CHECK_EQUAL(stale.error().primary.code, "RECONCILIATION_REQUIRED");
  // Live children or public holds not reconciled: existing policy refuses.
  BOOST_CHECK(
      !l.prepare({e::ReconcileCorrection{parent, l.state->dispatch_generation, true, false}}));
  l.commit({e::ReconcileCorrection{parent, l.state->dispatch_generation, true, true}});
  BOOST_CHECK(l.parent(parent).correction_state == c::CorrectionState::reconciled);
  // Deadline equality is refused (core-oms tightening); strictly earlier resumes.
  auto late = l.prepare({e::ExplicitResume{parent, 1'000'000}});
  BOOST_REQUIRE(!late);
  BOOST_CHECK_EQUAL(late.error().primary.code, "DEADLINE_REACHED");
  l.commit({e::ExplicitResume{parent, 999'999}});
  BOOST_CHECK(!l.parent(parent).resume_required);
  // The residual 5 can now be admitted again under ordinary risk checks.
  l.commit({wave(2, parent,
                 {intent(id<ChildId>(11), c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  BOOST_CHECK_EQUAL(l.state->children.size(), 2U);
}

namespace {
// Broker parent with an explicit lifetime cash budget (USD) and generous progress target.
e::BindParentMapping budgeted(ParentId parent, Rational cash_cap) {
  auto bind = mandate(parent, r(20));
  bind.parent.lifetime_cash_cap = Money{usd(cash_cap), CurrencyId(1)};
  return bind;
}
// Four-share (4,000-step) fund buy at `price`, fee F(4,000) = USD 0.02 (cumulative).
w::EconomicGroup four_shares(ChildId child, std::uint64_t execution, Rational price) {
  const auto value = multiply(r(4), price).value();
  const auto debit = subtract(Rational{}, value).value();
  return broker_fill(child, execution, 4000, price, 4000, debit, debit, 2'000'000);
}
// Reprice the four-share head, with its exact = posted settlement at the new price.
w::EconomicGroup reprice4(const w::EconomicGroup &head, std::uint64_t execution, Rational price) {
  const auto debit = subtract(Rational{}, multiply(r(4), price).value()).value();
  return repriced(head, execution, price, std::pair{debit, debit});
}
// Commit a price correction of `head` to `next` as one association + replacement.
void correct(Ledger &l, ChildId child, const w::EconomicGroup &head, const w::EconomicGroup &next,
             std::uint64_t n) {
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, head, n, next), next,
                               hash(next)}});
}
// Reconcile and explicitly resume a correction-paused parent.
void reconcile_resume(Ledger &l, ParentId parent) {
  l.commit({e::ReconcileCorrection{parent, l.state->dispatch_generation, true, true}});
  l.commit({e::ExplicitResume{parent, 10}});
}
// Lifetime USD cash debits of a parent as projected by the snapshot.
Rational lifetime_debits(const Ledger &l, ParentId parent) {
  return l.parent(parent).lifetime_cash_debits[CurrencyId(1)];
}
} // namespace

// Finding 2: $100 -> $200 -> $110 consumes $200 of lifetime cash; the $90 downward correction,
// a duplicate and a bust never replenish, and a new reservation cannot reuse refunded cash.
BOOST_AUTO_TEST_CASE(lifetime_cash_budget_is_never_replenished_by_corrections) {
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({budgeted(parent, r(300)), wave(1, parent,
                                           {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                   4000, 2500, r(1, 1000))})});
  const auto g100 = four_shares(child, 300, r(25));
  l.commit({original(c::AccountScope::broker, g100),
            report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
  BOOST_CHECK(lifetime_debits(l, parent) == r(100));
  BOOST_CHECK(l.parent(parent).lifetime_fees[CurrencyId(1)] == r(2, 100));
  // Upward correction adds only the incremental $100 (not a second full $200 copy).
  const auto g200 = reprice4(g100, 301, r(50));
  correct(l, child, g100, g200, 400);
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(79998, 100));
  // Downward correction refunds cash to the wallet but not to the lifetime budget.
  const auto g110 = reprice4(g200, 302, r(2750, 100));
  correct(l, child, g200, g110, 401);
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(88998, 100));
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  // Duplicate association: no change at all.
  const auto rev = l.state->revision;
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g200, 401, g110),
                               std::nullopt, std::nullopt}});
  BOOST_CHECK_EQUAL(l.state->revision, rev);
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  reconcile_resume(l, parent);
  // Remaining lifetime capacity is 300 - 200.02 = 99.98. A $100 child needs
  // 100 + 0.02 fee + 0.01 allowance = 100.03 > 99.98 (the buggy max(original, current)
  // accounting would have seen only 110.02 spent and admitted it).
  auto refused = l.prepare({wave(2, parent,
                                 {intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy,
                                         4000, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "PARENT_EXPENDITURE_LIMIT");
  BOOST_CHECK(refused.error().primary.requested_or_worst == "300.05");
  // 3 shares: 75 + F(3,000) 0.02 (0.015 ties-to-even) + 0.01 = 75.03 -> 275.05 <= 300.
  BOOST_REQUIRE(l.prepare({wave(2, parent,
                                {intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy,
                                        3000, 2500, r(1, 1000))})}));
  // Bust of the $110 head restores wallet cash (fee retained) but not lifetime capacity.
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g110, 402), std::nullopt,
                               std::nullopt}});
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(99998, 100));
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  reconcile_resume(l, parent);
  refused = l.prepare({wave(2, parent,
                            {intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy, 4000,
                                    2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "PARENT_EXPENDITURE_LIMIT");
}

// Finding 2: a pure decrease consumes the original debit; an authoritative increase past the
// budget posts completely and is named as a parent deficit (never clipped).
BOOST_AUTO_TEST_CASE(lifetime_cash_budget_decrease_and_breach_deficit) {
  {
    Ledger l({}, {}, r(1000));
    const auto parent = id<ParentId>(1);
    const auto child = id<ChildId>(10);
    l.commit({budgeted(parent, r(500)), wave(1, parent,
                                             {intent(child, c::AccountScope::broker, FUND,
                                                     Side::buy, 4000, 2500, r(1, 1000))})});
    const auto g100 = four_shares(child, 300, r(25));
    l.commit({original(c::AccountScope::broker, g100),
              report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
    correct(l, child, g100, reprice4(g100, 301, r(20)), 400);
    BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(91998, 100));
    BOOST_CHECK(lifetime_debits(l, parent) == r(100));
  }
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({budgeted(parent, r(150)), wave(1, parent,
                                           {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                   4000, 2500, r(1, 1000))})});
  const auto g100 = four_shares(child, 300, r(25));
  l.commit({original(c::AccountScope::broker, g100),
            report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
  const auto delta = l.commit({e::ApplyCorrection{
      c::AccountScope::broker, association(child, g100, 400, reprice4(g100, 301, r(50))),
      reprice4(g100, 301, r(50)), hash(reprice4(g100, 301, r(50)))}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::applied);
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(79998, 100));
  bool named = false;
  for (const auto &row : l.snap().deficits)
    named = named ||
            (row.row.code == "PARENT_EXPENDITURE_LIMIT" && row.row.requested_or_worst == "200.02");
  BOOST_CHECK(named);
  BOOST_CHECK(!l.snap().admission_open);
  // Amendment cannot lower the budget below consumed expenditure (200.02).
  auto amend =
      l.prepare({e::AmendParent{parent, r(20), std::nullopt, Money{usd(r(200)), CurrencyId(1)},
                                std::nullopt, std::nullopt, 2}});
  BOOST_REQUIRE(!amend);
  BOOST_CHECK_EQUAL(amend.error().primary.code, "PARENT_EXPENDITURE_LIMIT");
}

// Cumulative positive incremental debits: $100 -> $200 -> $110 -> $180 consumes
// 100 + 100 + 0 + 70 = $270. The former high-water rule saw only $200, so a two-share child
// that fits under 200 must now be refused; a duplicate replay of the last correction is a
// no-op and an amendment cannot set the budget between the old and new consumed totals.
BOOST_AUTO_TEST_CASE(lifetime_cash_upward_after_downward_consumes_increment_again) {
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({budgeted(parent, r(300)), wave(1, parent,
                                           {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                   4000, 2500, r(1, 1000))})});
  const auto g100 = four_shares(child, 300, r(25));
  l.commit({original(c::AccountScope::broker, g100),
            report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
  const auto g200 = reprice4(g100, 301, r(50));
  correct(l, child, g100, g200, 400);
  const auto g110 = reprice4(g200, 302, r(2750, 100));
  correct(l, child, g200, g110, 401);
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  // Upward from the CURRENT $110 head consumes its full $70 increment.
  const auto g180 = reprice4(g110, 303, r(45));
  correct(l, child, g110, g180, 402);
  BOOST_CHECK(lifetime_debits(l, parent) == r(270));
  // Wallet: 1000 - 180 debit - 0.02 retained fee.
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(81998, 100));
  // Duplicate replay of the $180 correction changes nothing.
  const auto rev = l.state->revision;
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g110, 402, g180),
                               std::nullopt, std::nullopt}});
  BOOST_CHECK_EQUAL(l.state->revision, rev);
  BOOST_CHECK(lifetime_debits(l, parent) == r(270));
  reconcile_resume(l, parent);
  // Remaining capacity 300 - 270.02 = 29.98. Two shares need 50 + F(2,000) 0.01 + 0.01
  // allowance = 50.02 -> 320.04 > 300 (the high-water rule would see 250.04 and admit it).
  auto refused = l.prepare({wave(2, parent,
                                 {intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy,
                                         2000, 2500, r(1, 1000))})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "PARENT_EXPENDITURE_LIMIT");
  BOOST_CHECK(refused.error().primary.requested_or_worst == "320.04");
  // One share: 25 + 0.01 + 0.01 = 25.02 -> 295.04 <= 300 is still admitted.
  BOOST_REQUIRE(l.prepare({wave(2, parent,
                                {intent(id<ChildId>(11), c::AccountScope::broker, FUND, Side::buy,
                                        1000, 2500, r(1, 1000))})}));
  // Amendment to 260 (above the old 200.02, below the consumed 270.02) is refused.
  auto amend =
      l.prepare({e::AmendParent{parent, r(20), std::nullopt, Money{usd(r(260)), CurrencyId(1)},
                                std::nullopt, std::nullopt, 2}});
  BOOST_REQUIRE(!amend);
  BOOST_CHECK_EQUAL(amend.error().primary.code, "PARENT_EXPENDITURE_LIMIT");
}

// A bust after $100 -> $200 keeps the $200 already consumed (head debit drops to zero and
// nothing is restored); replaying the bust is a no-op.
BOOST_AUTO_TEST_CASE(lifetime_cash_bust_after_upward_correction_keeps_consumed) {
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({budgeted(parent, r(300)), wave(1, parent,
                                           {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                   4000, 2500, r(1, 1000))})});
  const auto g100 = four_shares(child, 300, r(25));
  l.commit({original(c::AccountScope::broker, g100),
            report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
  const auto g200 = reprice4(g100, 301, r(50));
  correct(l, child, g100, g200, 400);
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g200, 401), std::nullopt,
                               std::nullopt}});
  // Wallet cash is restored except the retained fee; lifetime consumption is not.
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(99998, 100));
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  const auto rev = l.state->revision;
  l.commit({e::ApplyCorrection{c::AccountScope::broker, association(child, g200, 401), std::nullopt,
                               std::nullopt}});
  BOOST_CHECK_EQUAL(l.state->revision, rev);
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
}

// Two lineages of one parent are accounted independently and summed: child A
// $100 -> $200 -> $110 -> $180 consumes 270, child B $100 -> $80 consumes 100, total 370.
BOOST_AUTO_TEST_CASE(lifetime_cash_sums_per_lineage_for_multi_child_parent) {
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto a = id<ChildId>(10);
  const auto b = id<ChildId>(11);
  l.commit({budgeted(parent, r(500)),
            wave(1, parent,
                 {intent(a, c::AccountScope::broker, FUND, Side::buy, 4000, 2500, r(1, 1000)),
                  intent(b, c::AccountScope::broker, FUND, Side::buy, 4000, 2500, r(1, 1000))})});
  const auto a100 = four_shares(a, 300, r(25));
  const auto b100 = four_shares(b, 500, r(25));
  l.commit({original(c::AccountScope::broker, a100),
            report(c::AccountScope::broker, a, 4000, 4000, true, 1)});
  l.commit({original(c::AccountScope::broker, b100),
            report(c::AccountScope::broker, b, 4000, 4000, true, 1)});
  BOOST_CHECK(lifetime_debits(l, parent) == r(200));
  const auto a200 = reprice4(a100, 301, r(50));
  correct(l, a, a100, a200, 400);
  const auto b80 = reprice4(b100, 501, r(20));
  correct(l, b, b100, b80, 500);
  const auto a110 = reprice4(a200, 302, r(2750, 100));
  correct(l, a, a200, a110, 401);
  BOOST_CHECK(lifetime_debits(l, parent) == r(300));
  correct(l, a, a110, reprice4(a110, 303, r(45)), 402);
  BOOST_CHECK(lifetime_debits(l, parent) == r(370));
  // Fees are separate: F(4,000) = 0.02 per child.
  BOOST_CHECK(l.parent(parent).lifetime_fees[CurrencyId(1)] == r(4, 100));
  // Wallet: 1000 - 180 - 80 - 0.04.
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(73996, 100));
}

// An authoritative upward correction after a downward one pushes the parent over budget: it
// posts in full and records a named deficit at the cumulative 270.02 (the high-water rule
// would have reported 200.02 <= 250 and no breach at all).
BOOST_AUTO_TEST_CASE(lifetime_cash_reupward_correction_breach_records_deficit) {
  Ledger l({}, {}, r(1000));
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({budgeted(parent, r(250)), wave(1, parent,
                                           {intent(child, c::AccountScope::broker, FUND, Side::buy,
                                                   4000, 2500, r(1, 1000))})});
  const auto g100 = four_shares(child, 300, r(25));
  l.commit({original(c::AccountScope::broker, g100),
            report(c::AccountScope::broker, child, 4000, 4000, true, 1)});
  const auto g200 = reprice4(g100, 301, r(50));
  correct(l, child, g100, g200, 400);
  const auto g110 = reprice4(g200, 302, r(2750, 100));
  correct(l, child, g200, g110, 401);
  const auto has_deficit = [&] {
    for (const auto &row : l.snap().deficits)
      if (row.row.code == "PARENT_EXPENDITURE_LIMIT")
        return true;
    return false;
  };
  BOOST_CHECK(!has_deficit());
  const auto g180 = reprice4(g110, 303, r(45));
  const auto delta = l.commit({e::ApplyCorrection{
      c::AccountScope::broker, association(child, g110, 402, g180), g180, hash(g180)}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::applied);
  BOOST_CHECK(l.wallet(c::AccountScope::broker).recorded_cash == r(81998, 100));
  BOOST_CHECK(lifetime_debits(l, parent) == r(270));
  bool named = false;
  for (const auto &row : l.snap().deficits)
    named = named ||
            (row.row.code == "PARENT_EXPENDITURE_LIMIT" && row.row.requested_or_worst == "270.02");
  BOOST_CHECK(named);
  BOOST_CHECK(!l.snap().admission_open);
}

// Finding 4: identical malformed facts coalesce; distinct ones past capacity are counted,
// latch FAULT_RETENTION_EXHAUSTED and keep admission closed; valid facts keep posting.
BOOST_AUTO_TEST_CASE(fault_retention_is_bounded_and_fails_closed) {
  Ledger l;
  auto modified = std::make_shared<e::LedgerState>(*l.state);
  modified->retention.capacity = 4;
  l.state = modified;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(5)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  auto bad = futures_fill(child, 300, 2, r(70), 2);
  bad.cumulative_fees.value[0].amount = 300000000; // wrong fee: quarantined
  for (int n = 0; n < 50; ++n)
    l.commit({original(c::AccountScope::futures, bad)});
  BOOST_REQUIRE_EQUAL(l.snap().quarantine.size(), 1U);
  BOOST_CHECK_EQUAL(l.snap().quarantine[0].occurrences, 50U);
  BOOST_CHECK(!l.snap().retention.exhausted);
  // Distinct malformed facts (different execution identities): 1 retained + 3 more fill the
  // table of 4; the next 2 overflow but are still counted.
  for (std::uint64_t n = 0; n < 5; ++n) {
    auto other = futures_fill(child, 310 + n, 2, r(70), 2);
    other.cumulative_fees.value[0].amount = 300000000;
    l.commit({original(c::AccountScope::futures, other)});
  }
  const auto s = l.snap();
  BOOST_CHECK_EQUAL(s.quarantine.size(), 4U);
  BOOST_CHECK_EQUAL(s.retention.quarantine_overflow, 2U);
  BOOST_CHECK(s.retention.exhausted);
  BOOST_CHECK_EQUAL(s.counters.quarantines, 55U);
  BOOST_CHECK(std::find(s.freeze_reasons.begin(), s.freeze_reasons.end(),
                        "FAULT_RETENTION_EXHAUSTED") != s.freeze_reasons.end());
  BOOST_CHECK(!s.admission_open);
  // Continued authoritative reports while frozen still post exactly.
  l.commit({original(c::AccountScope::futures, futures_fill(child, 400, 2, r(70), 2))});
  l.commit({report(c::AccountScope::futures, child, 5, 2, false, 1)});
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 2);
  BOOST_CHECK(l.wallet(c::AccountScope::futures).charged_fees == r(2));
  l.commit({original(c::AccountScope::futures, futures_fill(child, 401, 3, r(70), 5)),
            report(c::AccountScope::futures, child, 5, 5, true, 2)});
  BOOST_CHECK_EQUAL(l.position(c::AccountScope::futures, CL), 5);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 0);
  // Admission never reopens silently.
  BOOST_CHECK(!l.snap().admission_open);
  auto refused = l.prepare({wave(
      2, parent, {intent(id<ChildId>(11), c::AccountScope::futures, CL, Side::buy, 1, 7000)})});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "RECONCILIATION_REQUIRED");
}

// Finding 4: repeated sticky deficits coalesce; distinct rows past capacity overflow-count.
BOOST_AUTO_TEST_CASE(sticky_deficit_retention_is_bounded) {
  Ledger l;
  auto modified = std::make_shared<e::LedgerState>(*l.state);
  modified->retention.capacity = 3;
  l.state = modified;
  const auto row = [](std::string code) {
    return e::refusal(std::move(code), "/fault", "ACCOUNT", "", "", Rational{}, Rational{},
                      e::Retryability::after_reconciliation, 0);
  };
  for (int n = 0; n < 40; ++n)
    l.commit({e::RecordFaultDeficit{row("GATEWAY_OVERFILL")}});
  BOOST_REQUIRE_EQUAL(l.snap().deficits.size(), 1U);
  BOOST_CHECK_EQUAL(l.snap().deficits[0].occurrences, 40U);
  for (int n = 0; n < 6; ++n)
    l.commit({e::RecordFaultDeficit{row("FAULT_" + std::to_string(n))}});
  const auto s = l.snap();
  BOOST_CHECK_EQUAL(s.deficits.size(), 3U);
  BOOST_CHECK_EQUAL(s.retention.deficit_overflow, 4U);
  BOOST_CHECK(s.retention.exhausted);
  BOOST_CHECK_EQUAL(s.counters.deficits_recorded, 46U);
  BOOST_CHECK(!s.admission_open);
  // The delta (journal payload) stays bounded with the table.
  const auto delta = l.commit({e::RecordFaultDeficit{row("FAULT_99")}});
  BOOST_CHECK_EQUAL(delta.deficits.size(), 3U);
}

// Canonical ApplyNativeState semantics: proof mismatch quarantines; non-terminal counts
// never shrink the venue bound; terminal complete history releases exactly.
BOOST_AUTO_TEST_CASE(native_state_counts_require_explicit_proof) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 10, 7000)})});
  l.commit({original(c::AccountScope::futures, futures_fill(child, 300, 2, r(70), 2))});
  // Non-terminal: max still fillable 1 is not proof; 10 - 4 venue + 2 unposted remain.
  l.commit({e::ApplyNativeState{child, 4, 1, false, false}});
  BOOST_CHECK_EQUAL(l.child(child).venue_remaining, 6);
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 8);
  // "Economics complete" while 2 native steps lack groups: integrity quarantine, no release.
  auto delta = l.commit({e::ApplyNativeState{child, 4, 0, true, true}});
  BOOST_CHECK(outcome(delta) == e::OperationOutcome::quarantined);
  BOOST_CHECK_EQUAL(delta.operations[0].code, "NATIVE_ECONOMICS_MISMATCH");
  BOOST_CHECK_EQUAL(e::remaining_maximum(l.child(child)), 8);
  // Terminal without proof keeps the conservative allowance (8 not posted/not proven).
  Ledger m;
  m.commit({mandate(parent, r(10)),
            wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 10, 7000)})});
  m.commit({original(c::AccountScope::futures, futures_fill(child, 300, 2, r(70), 2))});
  m.commit({e::ApplyNativeState{child, 2, 0, true, false}});
  BOOST_CHECK_EQUAL(e::remaining_maximum(m.child(child)), 8);
  m.commit({e::ApplyNativeState{child, 2, 0, true, true}});
  BOOST_CHECK_EQUAL(e::remaining_maximum(m.child(child)), 0);
  BOOST_CHECK_EQUAL(m.child(child).definitively_unfilled, 8);
}

// AmendParent: target floor C+M, version monotonicity, budgets never below consumption, and
// a fail-closed refusal of target changes once a wallet partition has bound the parent.
BOOST_AUTO_TEST_CASE(amend_parent_respects_consumed_progress) {
  Ledger l;
  const auto parent = id<ParentId>(1);
  const auto child = id<ChildId>(10);
  l.commit({mandate(parent, r(10))});
  // Before any child is bound, the target may change (version must increase).
  BOOST_CHECK(!l.prepare(
      {e::AmendParent{parent, r(8), std::nullopt, std::nullopt, std::nullopt, std::nullopt, 1}}));
  l.commit(
      {e::AmendParent{parent, r(8), std::nullopt, std::nullopt, std::nullopt, std::nullopt, 2}});
  BOOST_CHECK(l.parent(parent).admitted == r(8));
  l.commit({wave(1, parent, {intent(child, c::AccountScope::futures, CL, Side::buy, 5, 7000)})});
  l.commit({original(c::AccountScope::futures, futures_fill(child, 300, 2, r(70), 2))});
  // C = 2, M = 3: a target of 4 is refused by the C+M floor.
  auto refused = l.prepare(
      {e::AmendParent{parent, r(4), std::nullopt, std::nullopt, std::nullopt, std::nullopt, 3}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "PARENT_PROGRESS_LIMIT");
  // A legal target change after binding is still refused (existing reducer immutability).
  refused = l.prepare(
      {e::AmendParent{parent, r(6), std::nullopt, std::nullopt, std::nullopt, std::nullopt, 3}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "UNSUPPORTED_FINANCIAL_POLICY");
  // Fee budget below the USD 2 already charged is refused; a limits-only amend is accepted.
  refused = l.prepare({e::AmendParent{parent, r(8), Money{usd(r(1)), CurrencyId(1)}, std::nullopt,
                                      std::nullopt, std::nullopt, 3}});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(refused.error().primary.code, "FEE_LIMIT");
  l.commit({e::AmendParent{parent, r(8), Money{usd(r(2)), CurrencyId(1)}, std::nullopt,
                           std::nullopt, std::nullopt, 3}});
  BOOST_CHECK(l.state->parents.at(parent).lifetime_fee_cap->coefficient == usd(r(2)));
}
