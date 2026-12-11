// Probe executable for the independent Python ledger/risk oracle (tests/reference).
//
// Purpose: evaluate oracle-authored cases with the PRODUCTION envelope and LedgerEngine and
// print exact results as JSON. The oracle computes its own expectations (exhaustive fill
// enumeration and Fraction arithmetic) and only compares; it never calls production code,
// and this probe never computes an expected value. Ownership: test tooling only; it links
// atlas::execution, never marketlab.
//
// Usage: ledger-risk-probe CASES.json  -> JSON object {"support":[...],"scenarios":{...}}
#include <atlas/execution/ledger.hpp>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>

namespace e = atlas::execution::ledger;
namespace c = atlas::contracts;
namespace w = atlas::wire;
using namespace atlas;
using json = nlohmann::json;

namespace {
// Exact literal rational.
Rational r(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Exact rational as an "n/d" string the oracle parses with Fraction.
std::string text(Rational value) {
  return std::to_string(value.numerator()) + "/" + std::to_string(value.denominator());
}
// Typed fixture identity.
template <class T> T id(std::uint64_t n) { return T::generated(1, n).value(); }
// Load the shared v2 bundle through the config contracts only.
const SharedContractBundle &bundle() {
  static auto loaded =
      load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    throw std::runtime_error(loaded.error().code);
  return *loaded.value();
}
// Hash a complete group carrier.
w::Hash hash(const w::EconomicGroup &group) {
  const auto bytes = w::encode(group).value();
  return sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()}).bytes;
}
// USD whole units -> Money coefficient.
std::int64_t usd(Rational amount) { return to_scaled_exact(amount, 8).value(); }

// Evaluate one oracle "support" case with the production envelope.
json support_case(const json &input) {
  e::RiskInput in;
  in.catalog = bundle().foundation->catalog.get();
  in.limits = bundle().configuration.account_limits;
  for (const auto &p : input.at("positions"))
    in.positions[{c::AccountScope::futures, id<InstrumentId>(p[0].get<std::uint64_t>())}] =
        p[1].get<std::int64_t>();
  for (const auto &child : input.at("children")) {
    e::CommitmentVector v;
    v.scope = c::AccountScope::futures;
    v.currency = CurrencyId(1);
    for (const auto &leaf : child)
      v.maximum_change.push_back(
          {id<InstrumentId>(leaf[0].get<std::uint64_t>()), leaf[1].get<std::int64_t>()});
    in.commitments.push_back(v);
  }
  for (const auto &row : input.at("rows")) {
    e::LinearRiskRow linear{row.at("id"),
                            "case",
                            "unit",
                            {},
                            r(row.at("pos")[0], row.at("pos")[1]),
                            r(row.at("neg")[0], row.at("neg")[1])};
    for (const auto &coef : row.at("coef"))
      linear.coefficients[id<InstrumentId>(coef[0].get<std::uint64_t>())] =
          r(coef[1].get<std::int64_t>(), coef[2].get<std::int64_t>());
    in.rows.push_back(linear);
  }
  const auto envelope = e::evaluate(in);
  json out;
  if (!envelope) {
    out["error"] = envelope.error().code;
    return out;
  }
  for (const auto &row : envelope.value().rows)
    out["rows"].push_back(
        {{"id", row.row_id}, {"upper", text(row.upper)}, {"lower", text(row.lower)}});
  for (const auto &wallet : envelope.value().wallets)
    if (wallet.scope == c::AccountScope::futures)
      out["margin_upper"] = text(wallet.margin_upper);
  out["violations"] = json::array();
  for (const auto &v : envelope.value().violations)
    out["violations"].push_back(v.code);
  return out;
}

// Minimal core harness: prepare, validate and adopt.
struct Harness {
  e::LedgerHandle state;
  std::uint64_t input = 1;
  // Initial two-wallet state with default LAB cash.
  Harness() {
    state = e::LedgerEngine::initial(bundle().configuration.run, bundle().root,
                                     bundle().foundation->catalog,
                                     bundle().configuration.account_limits,
                                     bundle().configuration.authoritative.futures_cash,
                                     bundle().configuration.authoritative.broker_cash, {}, {})
                .value();
  }
  // Apply operations as one committed core transition, aborting on refusal.
  void commit(std::vector<e::LedgerOperation> ops) {
    auto prepared = e::LedgerEngine::prepare(
        state, {bundle().configuration.run, id<BootId>(7), input, input, "probe", sha256("p")},
        state->revision, std::move(ops), e::ledger_context(bundle().root));
    if (!prepared)
      throw std::runtime_error(prepared.error().primary.code);
    state = prepared.value().next();
    ++input;
  }
  // Wallet projection as exact strings.
  json wallet(c::AccountScope scope) const {
    for (const auto &wp : e::LedgerEngine::snapshot(state).wallets)
      if (wp.scope == scope)
        return {
            {"cash", text(wp.recorded_cash)},           {"fees", text(wp.charged_fees)},
            {"held_debit", text(wp.held_debit)},        {"held_fees", text(wp.held_unpaid_fees)},
            {"allowance", text(wp.rounding_allowance)}, {"margin_upper", text(wp.margin_upper)},
            {"available", text(wp.available)},          {"residual", text(wp.active_residual)}};
    return {};
  }
};
// Mandate and single-child reservation for a scenario.
std::vector<e::LedgerOperation> open(c::AccountScope scope, InstrumentId instrument, Side side,
                                     std::int64_t quantity, std::int64_t limit, Rational ppn,
                                     Rational admitted) {
  e::ParentMandate p;
  p.id = id<ParentId>(1);
  p.basis = BasisId(1);
  p.mandate = c::Mandate::target_exposure;
  p.admitted = admitted;
  e::ChildIntent child{id<ChildId>(10),
                       scope,
                       instrument,
                       side,
                       scope == c::AccountScope::broker ? TimeInForce::day : TimeInForce::ioc,
                       OrderLimit{limit, instrument},
                       quantity,
                       ppn,
                       sha256("probe child")};
  return {e::BindParentMapping{p},
          e::ReserveWave{id<ReservationId>(1), p.id, id<WaveId>(1), {child}, Rational{}}};
}
// Group authored as the gateway would carry it (settlement row optional).
w::EconomicGroup group(InstrumentId instrument, std::uint64_t execution, std::int64_t qty,
                       Rational price, std::uint64_t cumulative, std::int64_t fee,
                       std::uint32_t policy, std::optional<std::pair<Rational, Rational>> settle) {
  w::EconomicGroup g;
  g.execution_id = id<ExecutionId>(execution).bytes();
  g.child_id = id<ChildId>(10).bytes();
  g.group_version = 1;
  g.instrument_id = instrument.bytes();
  g.target_quantity = static_cast<std::uint64_t>(qty);
  g.cumulative_target_quantity = cumulative;
  g.target_price = price;
  g.postings.value.push_back({instrument.bytes(), qty, price, policy});
  if (settle)
    g.settlements.value.push_back({1,
                                   settle->first,
                                   {1, usd(settle->second)},
                                   subtract(settle->first, settle->second).value()});
  g.cumulative_fees.value.push_back({1, fee});
  return g;
}

// Run oracle-specified broker fill sequences: each fill names steps and price; the probe
// posts the oracle-supplied settlement/fee rows and reports what production accepted.
json broker_sequence(const json &input) {
  Harness h;
  const auto fund = id<InstrumentId>(83);
  h.commit(open(c::AccountScope::broker, fund, Side::buy, input.at("order_steps"),
                input.at("limit_coefficient"), r(1, 1000), r(1'000'000)));
  json out;
  out["after_reserve"] = h.wallet(c::AccountScope::broker);
  std::uint64_t cumulative = 0, execution = 300;
  for (const auto &fill : input.at("fills")) {
    cumulative += fill.at("steps").get<std::uint64_t>();
    const auto g =
        group(fund, execution++, fill.at("steps"), r(fill.at("price")[0], fill.at("price")[1]),
              cumulative, fill.at("fee_coefficient"), 166,
              std::pair{r(fill.at("exact")[0], fill.at("exact")[1]),
                        r(fill.at("posted")[0], fill.at("posted")[1])});
    auto prepared = e::LedgerEngine::prepare(
        h.state,
        {bundle().configuration.run, id<BootId>(7), h.input, h.input, "probe", sha256("p")},
        h.state->revision, {e::ApplyOriginalGroup{c::AccountScope::broker, g, hash(g)}},
        e::ledger_context(bundle().root));
    if (!prepared)
      throw std::runtime_error(prepared.error().primary.code);
    out["outcomes"].push_back(
        static_cast<int>(e::LedgerEngine::describe(prepared.value()).operations[0].outcome));
    h.state = prepared.value().next();
    ++h.input;
  }
  out["final"] = h.wallet(c::AccountScope::broker);
  return out;
}

// Worked example A through LedgerEngine: reserve, two fills, duplicate, bust.
json futures_example_a() {
  Harness h;
  const auto cl = id<InstrumentId>(1);
  h.commit(open(c::AccountScope::futures, cl, Side::buy, 5, 7000, r(1), r(5)));
  json out;
  out["after_reserve"] = h.wallet(c::AccountScope::futures);
  const auto g1 = group(cl, 300, 2, r(70), 2, 200000000, 2, std::nullopt);
  const auto g2 = group(cl, 301, 3, r(7001, 100), 5, 500000000, 2, std::nullopt);
  h.commit({e::ApplyOriginalGroup{c::AccountScope::futures, g1, hash(g1)}});
  h.commit({e::ApplyOriginalGroup{c::AccountScope::futures, g2, hash(g2)}});
  h.commit({e::ApplyOriginalGroup{c::AccountScope::futures, g2, hash(g2)}}); // duplicate
  out["after_fills"] = h.wallet(c::AccountScope::futures);
  w::Correction bust{id<c::ReportId>(9).bytes(),
                     id<ChildId>(10).bytes(),
                     id<CommandId>(400).bytes(),
                     g1.execution_id,
                     1,
                     std::nullopt,
                     static_cast<std::uint16_t>(w::CorrectionReasonCode::trade_bust_value)};
  h.commit({e::ApplyCorrection{c::AccountScope::futures, bust, std::nullopt, std::nullopt}});
  out["after_bust"] = h.wallet(c::AccountScope::futures);
  const auto snap = e::LedgerEngine::snapshot(h.state);
  out["position"] = snap.positions.at({c::AccountScope::futures, cl});
  out["confirmed"] = text(snap.parents.at(0).confirmed);
  out["historical"] = text(snap.parents.at(0).historical);
  return out;
}
// Correction chain on one four-share broker buy: the oracle supplies the price of each head
// (first = original), whether the final head is busted, and (optional "duplicates") whether
// every correction is replayed once more as a duplicate association. The probe reports
// production's wallet cash and the parent's lifetime cash debits after every step, plus the
// raw financial-revision movement caused by each duplicate replay. Expectations (cumulative
// positive incremental debits) are computed only by the oracle.
json correction_chain(const json &input) {
  Harness h;
  const auto fund = id<InstrumentId>(83);
  h.commit(open(c::AccountScope::broker, fund, Side::buy, 4000, input.at("limit_coefficient"),
                r(1, 1000), r(20)));
  const auto price = [](const json &v) { return r(v[0], v[1]); };
  const auto debit = [](Rational p) {
    return subtract(Rational{}, multiply(r(4), p).value()).value();
  };
  json out;
  const auto step = [&](json &row) {
    const auto snap = e::LedgerEngine::snapshot(h.state);
    row["cash"] = h.wallet(c::AccountScope::broker)["cash"];
    row["lifetime_debits"] = text(snap.parents.at(0).lifetime_cash_debits.at(CurrencyId(1)));
    out["steps"].push_back(row);
  };
  const auto &prices = input.at("prices");
  auto head = group(fund, 300, 4000, price(prices[0]), 4000, 2'000'000, 166,
                    std::pair{debit(price(prices[0])), debit(price(prices[0]))});
  h.commit({e::ApplyOriginalGroup{c::AccountScope::broker, head, hash(head)}});
  json first;
  step(first);
  for (std::size_t n = 1; n < prices.size(); ++n) {
    auto next = head;
    next.execution_id = id<ExecutionId>(300 + n).bytes();
    next.target_price = price(prices[n]);
    next.postings.value[0].allocated_price = price(prices[n]);
    next.settlements.value[0].exact = debit(price(prices[n]));
    next.settlements.value[0].rounded.amount = to_scaled_exact(debit(price(prices[n])), 8).value();
    next.settlements.value[0].residual = Rational{};
    const w::Correction fix{
        id<c::ReportId>(9000 + n).bytes(),
        id<ChildId>(10).bytes(),
        id<CommandId>(400 + n).bytes(),
        head.execution_id,
        head.group_version,
        next.execution_id,
        static_cast<std::uint16_t>(w::CorrectionReasonCode::price_adjustment_value)};
    h.commit({e::ApplyCorrection{c::AccountScope::broker, fix, next, hash(next)}});
    head = next;
    json row;
    if (input.value("duplicates", false)) {
      // Replay the identical association (no replacement carrier); report raw movement only.
      const auto revision = h.state->revision;
      h.commit({e::ApplyCorrection{c::AccountScope::broker, fix, std::nullopt, std::nullopt}});
      row["duplicate_revision_delta"] = h.state->revision - revision;
    }
    step(row);
  }
  if (input.at("bust").get<bool>()) {
    const w::Correction bust{id<c::ReportId>(8999).bytes(),
                             id<ChildId>(10).bytes(),
                             id<CommandId>(399).bytes(),
                             head.execution_id,
                             head.group_version,
                             std::nullopt,
                             static_cast<std::uint16_t>(w::CorrectionReasonCode::trade_bust_value)};
    h.commit({e::ApplyCorrection{c::AccountScope::broker, bust, std::nullopt, std::nullopt}});
    json row;
    step(row);
  }
  return out;
}
} // namespace

// Read the oracle case file and print all results.
int main(int argc, char **argv) {
  if (argc != 2) {
    std::cerr << "usage: ledger-risk-probe CASES.json\n";
    return 2;
  }
  try {
    std::ifstream file(argv[1]);
    const auto cases = json::parse(file);
    json out;
    for (const auto &item : cases.at("support"))
      out["support"].push_back(support_case(item));
    for (const auto &item : cases.at("broker"))
      out["broker"].push_back(broker_sequence(item));
    out["example_a"] = futures_example_a();
    for (const auto &item : cases.at("chains"))
      out["chains"].push_back(correction_chain(item));
    std::cout << out.dump() << "\n";
    return 0;
  } catch (const std::exception &error) {
    std::cerr << "probe failure: " << error.what() << "\n";
    return 1;
  }
}
