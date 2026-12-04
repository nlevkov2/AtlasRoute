// Engine correction acceptance tests independent of marketlab linkage. Literal
// five-contract and broker fixtures distinguish historical activity, current
// economic progress, actual settlement cash, fixed-mark valuation and margin.
// Delivery permutations/recovery verify no half reversal, duplicate fee or head rollback.
#define BOOST_TEST_MODULE AtlasCorrectionAccounting
#include <atlas/execution/correction_accounting.hpp>
#include <boost/test/included/unit_test.hpp>

namespace e = atlas::execution;
namespace c = atlas::contracts;
namespace w = atlas::wire;
using namespace atlas;
namespace {
// Exact independent literals avoid decimal/binary rounding in expected values.
Rational r(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Generate explicitly typed fixture identities without conflating domain keys.
template <class T> T id(std::uint64_t n) { return T::generated(1, n).value(); }
// Hash the actual unchanged LAB group carrier supplied to the engine boundary.
w::Hash hash(const w::EconomicGroup &group) {
  auto bytes = w::encode(group);
  if (!bytes)
    throw std::runtime_error("fixture group");
  return sha256({reinterpret_cast<const char *>(bytes.value().data()), bytes.value().size()}).bytes;
}
// Load the reviewed v2 economics using only shared config contracts, never simulator code.
const SharedContractBundle &bundle() {
  static auto loaded =
      load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    throw std::runtime_error(loaded.error().code + ":" + loaded.error().path);
  return *loaded.value();
}
struct Fixture {
  ParentId parent = id<ParentId>(100);
  ChildId child = id<ChildId>(200);
  InstrumentId instrument = id<InstrumentId>(1);
  e::CorrectionAccounting owner;
  // Bind the engine's own frozen mandate and terminal IOC native facts.
  explicit Fixture(c::ParentLifecycle lifecycle = c::ParentLifecycle::active,
                   c::AccountScope scope = c::AccountScope::futures, Rational target = r(5))
      : owner(bundle().configuration.run, bundle().root, scope,
              scope == c::AccountScope::futures ? bundle().configuration.authoritative.futures_cash
                                                : bundle().configuration.authoritative.broker_cash,
              {}, bundle().foundation->catalog, bundle().configuration.account_limits) {
    if (scope == c::AccountScope::broker)
      instrument = id<InstrumentId>(83);
    e::ParentAccounting p;
    p.id = parent;
    p.basis = BasisId(1);
    p.admitted = target;
    p.lifecycle = lifecycle;
    if (lifecycle == c::ParentLifecycle::terminal)
      p.outcome = c::TerminalOutcome::filled;
    if (!owner.bind_parent(p))
      throw std::runtime_error("parent fixture");
    e::FrozenChildMapping mapping;
    mapping.child = child;
    mapping.parent = parent;
    mapping.instrument = instrument;
    mapping.domain =
        scope == c::AccountScope::futures ? QuantityDomain::contract : QuantityDomain::share_step;
    mapping.accepted_semantics = sha256("independent frozen child command fixture");
    mapping.progress_per_native = scope == c::AccountScope::futures ? r(1) : r(1, 1000);
    const auto quantity = scope == c::AccountScope::futures ? 5U : 10000U;
    mapping.native_state = {quantity,
                            quantity,
                            0,
                            static_cast<std::uint8_t>(w::GatewayLifecycleCode::terminal_value),
                            static_cast<std::uint16_t>(w::TerminalReasonCode::filled_value),
                            static_cast<std::uint8_t>(w::CancellationCode::none_value),
                            {1, scope == c::AccountScope::futures ? 500000000 : 5000000}};
    if (!owner.bind_child(mapping))
      throw std::runtime_error("child fixture");
  }
  // Author a complete five-contract fill with no futures settlement or automatic P&L transfer.
  w::EconomicGroup fill() const {
    w::EconomicGroup group;
    group.execution_id = id<ExecutionId>(300).bytes();
    group.child_id = child.bytes();
    group.group_version = 1;
    group.instrument_id = instrument.bytes();
    group.target_quantity = 5;
    group.cumulative_target_quantity = 5;
    group.target_price = r(70);
    group.postings.value.push_back({instrument.bytes(), 5, r(70), 2});
    group.cumulative_fees.value.push_back({1, 500000000});
    return group;
  }
  // Change allocated entry prices without changing positions or historical native counters.
  w::EconomicGroup repriced(const w::EconomicGroup &old, std::uint64_t execution = 301,
                            Rational price = r(7001, 100)) const {
    auto next = old;
    next.execution_id = id<ExecutionId>(execution).bytes();
    next.target_price = next.postings.value[0].allocated_price = price;
    return next;
  }
  // Use a semantic correction identity independent of transport report identity/sequence.
  w::Correction association(const w::EconomicGroup &old,
                            std::optional<w::EconomicGroup> replacement = {},
                            std::uint64_t n = 400) const {
    return {id<c::ReportId>(900 + n).bytes(),
            child.bytes(),
            id<CommandId>(n).bytes(),
            old.execution_id,
            old.group_version,
            replacement ? std::optional(replacement->execution_id) : std::nullopt,
            static_cast<std::uint16_t>(replacement ? w::CorrectionReasonCode::price_adjustment_value
                                                   : w::CorrectionReasonCode::trade_bust_value)};
  }
};
} // namespace

// COR-01/12: bust reverses effective positions/progress while retaining fee cash and terminal
// history.
BOOST_AUTO_TEST_CASE(complete_futures_bust_has_no_principal_refund) {
  Fixture f(c::ParentLifecycle::terminal);
  const auto group = f.fill();
  const auto c0 = f.owner.state().cash.coefficient;
  BOOST_REQUIRE(f.owner.original(group, hash(group)));
  BOOST_CHECK_EQUAL(f.owner.state().cash.coefficient, c0 - 500000000);
  BOOST_CHECK_EQUAL(f.owner.state().held_margin.coefficient, 2500000000000LL);
  BOOST_CHECK_EQUAL(f.owner.state().reference_gross.coefficient, 35000000000000LL);
  BOOST_REQUIRE(f.owner.correction(f.association(group)));
  const auto &state = f.owner.state();
  const auto &parent = state.parents.at(f.parent);
  const auto &child = state.children.at(f.child);
  BOOST_CHECK(state.positions.empty());
  BOOST_CHECK(parent.confirmed == r(0));
  BOOST_CHECK(parent.historical == r(5));
  BOOST_CHECK(parent.residual == r(5));
  BOOST_CHECK_EQUAL(child.historical_quantity, 5);
  BOOST_CHECK_EQUAL(child.economic_quantity, 0);
  BOOST_CHECK_EQUAL(child.native_state.filled, 5);
  BOOST_CHECK_EQUAL(child.native_state.leaves, 0);
  BOOST_CHECK(parent.lifecycle == c::ParentLifecycle::terminal);
  BOOST_CHECK(parent.outcome == c::TerminalOutcome::failed_with_residual);
  BOOST_CHECK_EQUAL(state.cash.coefficient, c0 - 500000000);
  BOOST_CHECK_EQUAL(state.held_margin.coefficient, 0);
  BOOST_CHECK_EQUAL(state.reference_gross.coefficient, 0);
  BOOST_CHECK(!f.owner.resume(f.parent, 0));
}

// COR-02/04: both delivery orders preserve old economics until the complete correction is
// available.
BOOST_AUTO_TEST_CASE(price_change_quarantines_counterpart_and_changes_valuation_only) {
  for (bool association_first : {false, true}) {
    Fixture f;
    const auto group = f.fill();
    const auto next = f.repriced(group);
    const auto association = f.association(group, next);
    BOOST_REQUIRE(f.owner.original(group, hash(group)));
    const auto old = f.owner.checkpoint();
    const auto token = f.owner.token();
    if (association_first)
      BOOST_REQUIRE(f.owner.correction(association));
    else
      BOOST_REQUIRE(f.owner.replacement(next, hash(next)));
    BOOST_CHECK_EQUAL(f.owner.state().revision, old.revision);
    BOOST_CHECK(f.owner.state().cash == old.cash);
    BOOST_CHECK(f.owner.state().parents.at(f.parent).confirmed == r(5));
    BOOST_CHECK(!f.owner.can_dispatch(f.parent, token));
    if (association_first)
      BOOST_REQUIRE(f.owner.replacement(next, hash(next)));
    else
      BOOST_REQUIRE(f.owner.correction(association));
    const auto &state = f.owner.state();
    BOOST_CHECK_EQUAL(state.revision, old.revision + 1);
    BOOST_CHECK(state.cash == old.cash);
    BOOST_CHECK(state.fees == old.fees);
    BOOST_CHECK(state.positions == old.positions);
    BOOST_CHECK(state.held_margin == old.held_margin);
    BOOST_CHECK(state.reference_gross == old.reference_gross);
    const auto valuation = f.owner.valuation({{f.instrument, r(70)}});
    BOOST_REQUIRE(valuation);
    BOOST_CHECK(valuation.value() == r(-50));
    BOOST_CHECK(!f.owner.valuation({}));
    BOOST_CHECK(!f.owner.resume(f.parent, 0));
    BOOST_REQUIRE(f.owner.reconcile(f.parent, state.work_generation, true, true));
    BOOST_CHECK(f.owner.state().parents.at(f.parent).lifecycle == c::ParentLifecycle::paused);
    // A filled target has no residual, so a price correction never creates another order.
    BOOST_CHECK(!f.owner.resume(f.parent, 0));
  }
}

// COR-03/06: duplicates before/after recovery and after a later correction never roll back the
// head.
BOOST_AUTO_TEST_CASE(dedup_and_checkpoint_preserve_lineage_heads) {
  Fixture f;
  auto original = f.fill();
  auto next = f.repriced(original);
  auto first = f.association(original, next);
  BOOST_REQUIRE(f.owner.original(original, hash(original)));
  BOOST_REQUIRE(f.owner.correction(first));
  BOOST_REQUIRE(f.owner.replacement(next, hash(next)));
  auto last = f.repriced(next, 302, r(3501, 50));
  auto second = f.association(next, last, 401);
  BOOST_REQUIRE(f.owner.replacement(last, hash(last)));
  BOOST_REQUIRE(f.owner.correction(second));
  const auto checkpoint = f.owner.checkpoint();
  auto duplicate = first;
  duplicate.report_id = id<c::ReportId>(99999).bytes();
  BOOST_REQUIRE(f.owner.correction(duplicate));
  BOOST_REQUIRE(f.owner.replacement(next, hash(next)));
  BOOST_CHECK_EQUAL(f.owner.state().revision, checkpoint.revision);
  BOOST_CHECK(f.owner.state().cash == checkpoint.cash);
  Fixture recovered;
  BOOST_REQUIRE(recovered.owner.restore(checkpoint));
  BOOST_REQUIRE(recovered.owner.correction(duplicate));
  BOOST_REQUIRE(recovered.owner.replacement(next, hash(next)));
  BOOST_CHECK_EQUAL(recovered.owner.state().revision, checkpoint.revision);
  auto corrupted = checkpoint;
  corrupted.children.clear();
  BOOST_CHECK(!recovered.owner.restore(corrupted));
  Fixture stale;
  BOOST_REQUIRE(stale.owner.restore(checkpoint));
  BOOST_CHECK(!stale.owner.correction(stale.association(next, {}, 999)));
  BOOST_CHECK_EQUAL(stale.owner.state().revision, checkpoint.revision);
  BOOST_CHECK(stale.owner.state().recovery_required);
}

// COR-05: cancellation is monotone and dispatch remains fenced until explicit reconciled resume.
BOOST_AUTO_TEST_CASE(correction_does_not_reactivate_cancel_requested_parent) {
  Fixture f(c::ParentLifecycle::cancel_requested);
  const auto group = f.fill();
  BOOST_REQUIRE(f.owner.original(group, hash(group)));
  BOOST_REQUIRE(f.owner.correction(f.association(group)));
  const auto generation = f.owner.state().work_generation;
  BOOST_REQUIRE(f.owner.reconcile(f.parent, generation, true, true));
  BOOST_CHECK(f.owner.state().parents.at(f.parent).lifecycle ==
              c::ParentLifecycle::cancel_requested);
  BOOST_CHECK(!f.owner.resume(f.parent, 0));
  BOOST_CHECK(!f.owner.can_dispatch(f.parent, f.owner.token()));
}

// COR-07: broker purchase settlements are reversed/replaced exactly, independently from futures
// cash.
BOOST_AUTO_TEST_CASE(broker_purchase_cash_is_an_actual_settlement) {
  Fixture f(c::ParentLifecycle::active, c::AccountScope::broker, r(10));
  auto group = f.fill();
  group.target_quantity = group.cumulative_target_quantity = 10000;
  group.target_price = r(25);
  group.postings.value[0] = {f.instrument.bytes(), 10000, r(25), 166};
  group.cumulative_fees.value[0].amount = 5000000;
  group.settlements.value.push_back({1, r(-250), {1, -25000000000LL}, r(0)});
  const auto c0 = f.owner.state().cash.coefficient;
  BOOST_REQUIRE(f.owner.original(group, hash(group)));
  auto next = f.repriced(group, 301, r(2501, 100));
  next.settlements.value[0] = {1, r(-2501, 10), {1, -25010000000LL}, r(0)};
  BOOST_REQUIRE(f.owner.replacement(next, hash(next)));
  BOOST_REQUIRE(f.owner.correction(f.association(group, next)));
  BOOST_CHECK_EQUAL(f.owner.state().cash.coefficient, c0 - 25015000000LL);
  BOOST_CHECK_EQUAL(f.owner.state().fees.coefficient, 5000000);
  BOOST_CHECK_EQUAL(f.owner.state().positions.at(f.instrument), 10000);
  BOOST_REQUIRE(f.owner.correction(f.association(next, {}, 401)));
  BOOST_CHECK_EQUAL(f.owner.state().cash.coefficient, c0 - 5000000);
  BOOST_CHECK(f.owner.state().positions.empty());
}

// COR-04/06: actual LAB fragments cannot expose provisional replacement economics.
BOOST_AUTO_TEST_CASE(private_wire_fragment_quarantine_and_recovery) {
  Fixture f;
  const auto group = f.fill();
  BOOST_REQUIRE(f.owner.original(group, hash(group)));
  const auto next = f.repriced(group);
  const auto body = w::encode(next).value();
  const auto split = body.size() / 2;
  std::uint64_t sequence = 1;
  const auto frame = [&](std::uint16_t index) {
    w::Bytes part(index == 0 ? body.begin() : body.begin() + static_cast<std::ptrdiff_t>(split),
                  index == 0 ? body.begin() + static_cast<std::ptrdiff_t>(split) : body.end());
    w::ExecutionFragment fragment{id<c::ReportId>(700 + index).bytes(),
                                  f.child.bytes(),
                                  next.execution_id,
                                  1,
                                  index,
                                  2,
                                  hash(next),
                                  {part}};
    return w::encode(
               w::GatewayFrame{bundle().configuration.run.bytes(), 1, sequence++, 1, fragment})
        .value();
  };
  const auto revision = f.owner.state().revision;
  BOOST_REQUIRE(f.owner.consume(frame(0)));
  BOOST_CHECK_EQUAL(f.owner.state().revision, revision);
  Fixture recovered;
  BOOST_REQUIRE(recovered.owner.restore(f.owner.checkpoint()));
  BOOST_REQUIRE(recovered.owner.consume(frame(1)));
  BOOST_CHECK_EQUAL(recovered.owner.state().revision, revision);
  const auto association = f.association(group, next);
  const auto encoded =
      w::encode(w::GatewayFrame{bundle().configuration.run.bytes(), 1, sequence++, 1, association})
          .value();
  BOOST_REQUIRE(recovered.owner.consume(encoded));
  BOOST_CHECK_EQUAL(recovered.owner.state().revision, revision + 1);
  BOOST_CHECK(recovered.owner.state().parents.at(f.parent).confirmed == r(5));
  const auto checkpoint = recovered.owner.checkpoint();
  BOOST_REQUIRE(recovered.owner.consume(frame(0)));
  BOOST_REQUIRE(recovered.owner.consume(frame(1)));
  BOOST_CHECK_EQUAL(recovered.owner.state().revision, checkpoint.revision);
}

// COR-05: an authoritative hedge bust is applied despite the resulting actual risk deficit.
BOOST_AUTO_TEST_CASE(
    hedge_bust_preserves_unknown_reservations_and_revokes_only_uncommitted_grants) {
  auto limits = bundle().configuration.account_limits;
  limits.margin_cap.coefficient = 1000000000000LL;
  e::CorrectionAccounting owner(bundle().configuration.run, bundle().root, c::AccountScope::futures,
                                bundle().configuration.authoritative.futures_cash, {},
                                bundle().foundation->catalog, limits);
  const auto p1 = id<ParentId>(100), p2 = id<ParentId>(101);
  const auto c1 = id<ChildId>(200), c2 = id<ChildId>(201), unknown = id<ChildId>(202);
  e::ParentAccounting parent;
  parent.id = p1;
  parent.basis = BasisId(1);
  parent.admitted = r(10);
  parent.maximum_still_fillable = r(3);
  parent.public_holds = r(2);
  BOOST_REQUIRE(owner.bind_parent(parent));
  parent = {};
  parent.id = p2;
  parent.basis = BasisId(1);
  parent.admitted = r(5);
  BOOST_REQUIRE(owner.bind_parent(parent));
  for (const auto &[child, parent_id] :
       {std::pair{c1, p1}, std::pair{c2, p2}, std::pair{unknown, p1}}) {
    e::FrozenChildMapping mapping;
    mapping.child = child;
    mapping.parent = parent_id;
    mapping.instrument = id<InstrumentId>(1);
    if (child == c2)
      mapping.side = Side::sell;
    mapping.domain = QuantityDomain::contract;
    mapping.accepted_semantics = sha256("independent frozen child command fixture");
    mapping.progress_per_native = r(1);
    if (child == unknown) {
      mapping.native_state = {
          3,     0,
          3,     static_cast<std::uint8_t>(w::GatewayLifecycleCode::accepted_value),
          {},    static_cast<std::uint8_t>(w::CancellationCode::none_value),
          {1, 0}};
      mapping.certainty = c::ExecutionCertainty::unknown;
    } else
      mapping.native_state = {5,
                              5,
                              0,
                              static_cast<std::uint8_t>(w::GatewayLifecycleCode::terminal_value),
                              static_cast<std::uint16_t>(w::TerminalReasonCode::filled_value),
                              static_cast<std::uint8_t>(w::CancellationCode::none_value),
                              {1, 500000000}};
    BOOST_REQUIRE(owner.bind_child(mapping));
  }
  c::Grant grant;
  grant.id = id<GrantId>(500);
  grant.parent = p1;
  grant.state = c::GrantState::available;
  grant.amount = {r(2), BasisId(1)};
  grant.consumed = {r(0), BasisId(1)};
  grant.returned = {r(0), BasisId(1)};
  BOOST_REQUIRE(owner.bind_grant(grant));
  Fixture literals;
  auto long_fill = literals.fill();
  auto short_fill = long_fill;
  short_fill.execution_id = id<ExecutionId>(301).bytes();
  short_fill.child_id = c2.bytes();
  short_fill.postings.value[0].position_change = -5;
  BOOST_REQUIRE(owner.original(long_fill, hash(long_fill)));
  BOOST_REQUIRE(owner.original(short_fill, hash(short_fill)));
  BOOST_CHECK(!owner.state().risk_deficit);
  const auto before = owner.token();
  const auto bust = literals.association(long_fill);
  BOOST_REQUIRE(owner.correction(bust));
  BOOST_CHECK(owner.state().risk_deficit);
  BOOST_CHECK_EQUAL(owner.state().positions.at(id<InstrumentId>(1)), -5);
  BOOST_CHECK_EQUAL(owner.state().held_margin.coefficient, 2500000000000LL);
  BOOST_CHECK(owner.state().parents.at(p1).maximum_still_fillable == r(3));
  BOOST_CHECK(owner.state().parents.at(p1).public_holds == r(2));
  BOOST_CHECK_EQUAL(owner.state().children.at(unknown).native_state.leaves, 3);
  BOOST_CHECK(owner.state().children.at(unknown).certainty == c::ExecutionCertainty::unknown);
  BOOST_CHECK(owner.state().grants.at(grant.id).returned.amount == r(2));
  BOOST_REQUIRE(owner.correction(bust));
  BOOST_CHECK(owner.state().grants.at(grant.id).returned.amount == r(2));
  BOOST_CHECK(!owner.can_dispatch(p1, before));
  BOOST_CHECK(!owner.reconcile(p1, owner.state().work_generation, true, true));
  auto remove_short = literals.association(short_fill, {}, 401);
  remove_short.child_id = c2.bytes();
  BOOST_REQUIRE(owner.correction(remove_short));
  BOOST_CHECK(!owner.state().risk_deficit);
  BOOST_REQUIRE(owner.reconcile(p1, owner.state().work_generation, true, true));
  BOOST_CHECK(!owner.can_dispatch(p1, owner.token()));
  BOOST_REQUIRE(owner.resume(p1, 0));
  BOOST_CHECK(owner.can_dispatch(p1, owner.token()));
  BOOST_CHECK(!owner.can_dispatch(p1, before));
  BOOST_CHECK_EQUAL(owner.state().children.size(), 3);
}

// COR-03/04: bad hashes/conflicting identity and bounded retention fail without another ledger
// effect.
BOOST_AUTO_TEST_CASE(conflicting_correction_and_retention_exhaustion_require_recovery) {
  Fixture f;
  const auto group = f.fill();
  BOOST_REQUIRE(f.owner.original(group, hash(group)));
  auto correction = f.association(group);
  BOOST_REQUIRE(f.owner.correction(correction));
  const auto revision = f.owner.state().revision;
  correction.reason = static_cast<std::uint16_t>(w::CorrectionReasonCode::price_adjustment_value);
  BOOST_CHECK(!f.owner.correction(correction));
  BOOST_CHECK_EQUAL(f.owner.state().revision, revision);
  auto checkpoint = f.owner.checkpoint();
  checkpoint.futures_cash_policy = "PRINCIPAL_PURCHASE";
  BOOST_CHECK(!f.owner.restore(checkpoint));
  Fixture complete;
  BOOST_REQUIRE(complete.owner.original(group, hash(group)));
  auto missing = complete.owner.checkpoint();
  missing.executions.clear();
  missing.positions.clear();
  missing.fees.coefficient = 0;
  missing.cash = missing.initial_cash;
  BOOST_CHECK(!complete.owner.restore(missing));
  e::CorrectionAccounting bounded(
      bundle().configuration.run, bundle().root, c::AccountScope::futures,
      bundle().configuration.authoritative.futures_cash, {}, bundle().foundation->catalog,
      bundle().configuration.account_limits, 1);
  e::ParentAccounting parent;
  parent.id = complete.parent;
  parent.basis = BasisId(1);
  parent.admitted = r(5);
  BOOST_REQUIRE(bounded.bind_parent(parent));
  auto mapping = complete.owner.state().children.at(complete.child);
  mapping.historical_quantity = mapping.economic_quantity = 0;
  BOOST_REQUIRE(bounded.bind_child(mapping));
  BOOST_REQUIRE(bounded.original(group, hash(group)));
  const auto before = bounded.state().revision;
  BOOST_CHECK(!bounded.correction(complete.association(group)));
  BOOST_CHECK_EQUAL(bounded.state().revision, before);
  BOOST_CHECK_EQUAL(bounded.state().positions.at(complete.instrument), 5);
  BOOST_CHECK(bounded.state().recovery_required);
}

// VAL-02/COR-04: another target’s joint-calendar policy cannot authorize an
// off-tick outright fill, even when its body hash, owner and quantities are valid.
BOOST_AUTO_TEST_CASE(foreign_allocation_policy_cannot_grant_off_tick_permission) {
  Fixture f;
  auto group = f.fill();
  group.target_price = group.postings.value[0].allocated_price = r(700001, 10000);
  group.postings.value[0].policy_id = 20031;
  const auto before = f.owner.state().cash;
  const auto revision = f.owner.state().revision;
  const auto accepted = f.owner.original(group, hash(group));
  BOOST_CHECK(!accepted);
  BOOST_REQUIRE(!accepted);
  BOOST_CHECK_EQUAL(accepted.error().code, "ALLOCATION_POLICY_BINDING");
  BOOST_CHECK(f.owner.state().positions.empty());
  BOOST_CHECK(f.owner.state().cash == before);
  BOOST_CHECK_EQUAL(f.owner.state().revision, revision);
  BOOST_CHECK(f.owner.state().recovery_required);
}
