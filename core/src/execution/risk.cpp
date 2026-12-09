// Implementation of the pure account-wide risk envelope (see risk.hpp for the model).
//
// Ownership: stateless. Every sum is a checked Rational/i64 operation; a single overflow
// aborts evaluation with OVERFLOW rather than producing an optimistic partial envelope.
// Bounds round against admission by construction: all values are exact, nothing is rounded
// down before comparison.
#include <algorithm>
#include <atlas/execution/risk.hpp>

namespace atlas::execution::ledger {
namespace {
struct Overflow {
  NumericError error;
};
// Unwrap checked arithmetic, converting failure to an exception caught at evaluate().
template <class T> T must(Result<T> value) {
  if (!value)
    throw Overflow{value.error()};
  return value.value();
}
// Exact rational from an i64 step count.
Rational q(std::int64_t value) { return must(Rational::make(value)); }
// Money coefficients are scale 8; convert to whole currency units exactly.
Rational money(std::int64_t coefficient) { return must(from_scaled(coefficient, 8)); }
// |x| without negating INT64_MIN in i64.
std::int64_t absolute(std::int64_t value) {
  return value < 0 ? must(checked_mul(value, -1)) : value;
}
Rational absolute(Rational value) {
  return value < Rational{} ? must(subtract(Rational{}, value)) : value;
}
// Find the immutable reference anchor value used for frozen gross valuation.
std::optional<Rational> reference_value(const Catalog &catalog, const InstrumentSpec &spec) {
  const auto &anchors = catalog.definitions().anchors;
  const auto anchor = std::find_if(anchors.begin(), anchors.end(),
                                   [&](const auto &a) { return a.id == spec.admission.reference; });
  if (anchor == anchors.end())
    return std::nullopt;
  return anchor->value;
}
// Linear row value for one position/commitment vector over native instrument steps.
Rational row_value(const LinearRiskRow &row, const std::vector<LeafChange> &vector) {
  Rational value;
  for (const auto &leaf : vector)
    if (const auto it = row.coefficients.find(leaf.instrument); it != row.coefficients.end())
      value = must(add(value, must(multiply(it->second, q(leaf.steps)))));
  return value;
}
} // namespace

// Linear support bound over independent fill fractions: each commitment contributes its
// positive part to the upper bound and its negative part to the lower bound. Commitments are
// never netted against each other (a +10 and a -10 child give [-10, +10], not 0).
Result<std::pair<Rational, Rational>> support_bounds(const LinearRiskRow &row,
                                                     const std::map<PositionKey, std::int64_t> &p,
                                                     const std::vector<CommitmentVector> &r) {
  try {
    Rational current;
    for (const auto &[key, steps] : p)
      if (const auto it = row.coefficients.find(key.second); it != row.coefficients.end())
        current = must(add(current, must(multiply(it->second, q(steps)))));
    Rational upper = current, lower = current;
    for (const auto &commitment : r) {
      const auto value = row_value(row, commitment.maximum_change);
      if (value > Rational{})
        upper = must(add(upper, value));
      else
        lower = must(add(lower, value));
    }
    return std::pair{upper, lower};
  } catch (const Overflow &e) {
    return Result<std::pair<Rational, Rational>>::failure(e.error);
  }
}

// Evaluate every row and wallet limit; violations are collected rather than short-circuited
// so a refusal lists all limiting rows deterministically (map/key order).
Result<RiskEnvelope, FinancialRefusal> evaluate(const RiskInput &in) {
  using R = Result<RiskEnvelope, FinancialRefusal>;
  const auto fail = [&](std::string code, std::string path) {
    return R::failure(refusal(std::move(code), std::move(path), "ACCOUNT", "", "", Rational{},
                              Rational{}, Retryability::not_retryable, in.revision));
  };
  if (!in.catalog)
    return fail("UNSUPPORTED_FINANCIAL_POLICY", "/risk/catalog");
  try {
    RiskEnvelope out;
    // 1. Independent leaf intervals per (wallet, instrument): positions are never netted
    //    across wallets, and ES/MES/NES remain separate instruments.
    std::map<PositionKey, std::array<std::int64_t, 3>> leaves; // current, lo, hi
    for (const auto &[key, steps] : in.positions)
      leaves[key] = {steps, steps, steps};
    for (const auto &commitment : in.commitments)
      for (const auto &leaf : commitment.maximum_change) {
        auto &slot = leaves
                         .try_emplace({commitment.scope, leaf.instrument},
                                      std::array<std::int64_t, 3>{0, 0, 0})
                         .first->second;
        if (leaf.steps < 0)
          slot[1] = must(checked_add(slot[1], leaf.steps));
        else
          slot[2] = must(checked_add(slot[2], leaf.steps));
      }
    std::map<std::pair<c::AccountScope, CurrencyId>, WalletEnvelope> wallets;
    for (const auto &w : in.wallets) {
      auto &slot = wallets[{w.scope, w.currency}];
      slot.scope = w.scope;
      slot.currency = w.currency;
      slot.recorded_cash = w.recorded_cash;
      slot.charged_fees = w.charged_fees;
    }
    for (const auto &[key, values] : leaves) {
      const auto *spec = in.catalog->find(key.second);
      if (!spec)
        return fail("UNKNOWN_REFERENCE", "/risk/instrument");
      const auto worst = std::max(absolute(values[1]), absolute(values[2]));
      out.leaves.push_back({key.first, key.second, values[0], values[1], values[2], worst});
      auto &wallet = wallets[{key.first, spec->currency}];
      wallet.scope = key.first;
      wallet.currency = spec->currency;
      // Margin is a nonnegative per-lot capacity requirement on the futures wallet only; a
      // negative price never reduces it. Held margin uses the actual position alone.
      if (key.first == c::AccountScope::futures) {
        const auto per_step = money(spec->admission.margin.coefficient);
        wallet.margin_upper = must(add(wallet.margin_upper, must(multiply(per_step, q(worst)))));
        wallet.held_margin =
            must(add(wallet.held_margin, must(multiply(per_step, q(absolute(values[0]))))));
      }
      const auto reference = reference_value(*in.catalog, *spec);
      if (!reference)
        return fail("UNKNOWN_REFERENCE", "/risk/reference");
      // Frozen-reference gross uses a nonnegative magnitude even for negative-price fixtures.
      const auto per_step_gross = absolute(
          must(multiply(must(multiply(*reference, spec->multiplier)), spec->quantity.step)));
      wallet.gross_upper = must(add(wallet.gross_upper, must(multiply(per_step_gross, q(worst)))));
      // Absolute per-instrument native cap uses the same worst-case magnitude U.
      if (worst > spec->admission.gross_cap)
        out.violations.push_back(
            refusal("INVENTORY_LIMIT", "/risk/instrument/gross_cap",
                    std::string(scope_name(key.first)), spec->source_identifier, "native_steps",
                    q(worst), q(spec->admission.gross_cap), Retryability::retryable, in.revision));
      // Existing instrument stress rows are |lots| * coefficient <= limit (as in correction
      // accounting's rebuild), checked at the worst independent magnitude.
      for (const auto &row : spec->admission.stress_rows) {
        const auto value = absolute(must(multiply(q(worst), row.coefficient)));
        if (value > row.limit)
          out.violations.push_back(refusal(
              "STRESS_LIMIT", "/risk/instrument/stress_rows", std::string(scope_name(key.first)),
              spec->source_identifier + "#factor" + std::to_string(row.factor.value()), "row",
              value, row.limit, Retryability::retryable, in.revision));
      }
    }
    // 2. Cash/fee commitments by their own wallet/currency key.
    std::map<PositionKey, std::int64_t> covered_claims;
    for (const auto &commitment : in.commitments) {
      if (commitment.maximum_debit < Rational{} || commitment.maximum_unpaid_fee < Rational{} ||
          commitment.rounding_allowance < Rational{})
        return fail("UNIT_MISMATCH", "/risk/commitment/negative_bound");
      auto &wallet = wallets[{commitment.scope, commitment.currency}];
      wallet.scope = commitment.scope;
      wallet.currency = commitment.currency;
      wallet.debit = must(add(wallet.debit, commitment.maximum_debit));
      wallet.unpaid_fees = must(add(wallet.unpaid_fees, commitment.maximum_unpaid_fee));
      wallet.allowance = must(add(wallet.allowance, commitment.rounding_allowance));
      if (commitment.covered_sale_instrument) {
        auto &claim = covered_claims[{commitment.scope, *commitment.covered_sale_instrument}];
        claim = must(checked_add(claim, commitment.covered_sale_steps));
      }
    }
    // 3. Covered sales: all independently fillable sellers together must fit actual held
    //    inventory. Pending buys never supply shares (they are not in `positions`).
    for (const auto &[key, claim] : covered_claims) {
      const auto held_it = in.positions.find(key);
      const std::int64_t held =
          held_it == in.positions.end() ? 0 : std::max<std::int64_t>(0, held_it->second);
      if (claim > held) {
        const auto *spec = in.catalog->find(key.second);
        out.violations.push_back(
            refusal("UNCOVERED_SELL", "/risk/inventory", std::string(scope_name(key.first)),
                    spec ? spec->source_identifier : std::string{}, "native_steps", q(claim),
                    q(held), Retryability::retryable, in.revision));
      }
    }
    // 4. Wallet capacity and legacy per-wallet caps in that wallet's own currency.
    for (auto &[key, wallet] : wallets) {
      const auto committed =
          must(add(must(add(wallet.debit, wallet.unpaid_fees)), wallet.allowance));
      const auto requirement =
          wallet.scope == c::AccountScope::futures && wallet.currency == in.limits.margin_cap.unit
              ? wallet.margin_upper
              : Rational{};
      wallet.available =
          must(subtract(must(subtract(wallet.recorded_cash, committed)), requirement));
      const auto scope = std::string(scope_name(wallet.scope));
      if (wallet.available < Rational{})
        out.violations.push_back(refusal("INSUFFICIENT_WALLET_CASH", "/risk/wallet/cash", scope,
                                         "cash", "currency:" + std::to_string(key.second.value()),
                                         must(add(committed, requirement)), wallet.recorded_cash,
                                         Retryability::retryable, in.revision));
      if (wallet.scope == c::AccountScope::futures &&
          wallet.currency == in.limits.margin_cap.unit &&
          wallet.margin_upper > money(in.limits.margin_cap.coefficient))
        out.violations.push_back(
            refusal("MARGIN_LIMIT", "/risk/wallet/margin", scope, "margin_cap",
                    "currency:" + std::to_string(key.second.value()), wallet.margin_upper,
                    money(in.limits.margin_cap.coefficient), Retryability::retryable, in.revision));
      if (wallet.currency == in.limits.fee_cap.unit) {
        const auto fees = must(add(wallet.charged_fees, wallet.unpaid_fees));
        if (fees > money(in.limits.fee_cap.coefficient))
          out.violations.push_back(refusal("FEE_LIMIT", "/risk/wallet/fees", scope, "fee_cap",
                                           "currency:" + std::to_string(key.second.value()), fees,
                                           money(in.limits.fee_cap.coefficient),
                                           Retryability::retryable, in.revision));
      }
      if (wallet.currency == in.limits.gross_cap.unit &&
          wallet.gross_upper > money(in.limits.gross_cap.coefficient))
        out.violations.push_back(refusal("GROSS_LIMIT", "/risk/wallet/gross", scope, "gross_cap",
                                         "currency:" + std::to_string(key.second.value()),
                                         wallet.gross_upper, money(in.limits.gross_cap.coefficient),
                                         Retryability::retryable, in.revision));
      out.wallets.push_back(wallet);
    }
    // 5. Named linear scenario rows, both signs, over every commitment.
    for (const auto &row : in.rows) {
      if (row.positive_limit < Rational{} || row.negative_limit < Rational{})
        return fail("UNIT_MISMATCH", "/risk/rows/limit");
      const auto bounds = support_bounds(row, in.positions, in.commitments);
      if (!bounds)
        throw Overflow{bounds.error()};
      Rational current;
      for (const auto &[key, steps] : in.positions)
        if (const auto it = row.coefficients.find(key.second); it != row.coefficients.end())
          current = must(add(current, must(multiply(it->second, q(steps)))));
      out.rows.push_back({row.row_id, row.scenario, row.unit, current, bounds.value().first,
                          bounds.value().second, row.positive_limit, row.negative_limit});
      if (bounds.value().first > row.positive_limit)
        out.violations.push_back(refusal("STRESS_LIMIT", "/risk/rows/upper", "ACCOUNT",
                                         row.row_id + "@" + row.scenario, row.unit,
                                         bounds.value().first, row.positive_limit,
                                         Retryability::retryable, in.revision));
      if (must(subtract(Rational{}, bounds.value().second)) > row.negative_limit)
        out.violations.push_back(
            refusal("STRESS_LIMIT", "/risk/rows/lower", "ACCOUNT", row.row_id + "@" + row.scenario,
                    row.unit, bounds.value().second, must(subtract(Rational{}, row.negative_limit)),
                    Retryability::retryable, in.revision));
    }
    return out;
  } catch (const Overflow &e) {
    return fail(numeric_error_name(e.error), "/risk");
  }
}

// Factor rows reference dated instruments; a factor without a dated instrument cannot be
// evaluated against native positions and is refused rather than silently ignored.
Result<std::vector<LinearRiskRow>, FinancialRefusal>
linear_rows(const Catalog &catalog, const std::vector<c::ScenarioRiskRow> &rows) {
  using R = Result<std::vector<LinearRiskRow>, FinancialRefusal>;
  std::vector<LinearRiskRow> out;
  for (const auto &row : rows) {
    LinearRiskRow converted{row.row_id, row.scenario_id,    row.output_unit,
                            {},         row.positive_limit, row.negative_limit};
    for (const auto &entry : row.coefficients) {
      const auto &factors = catalog.definitions().factors;
      const auto factor = std::find_if(factors.begin(), factors.end(),
                                       [&](const auto &f) { return f.id == entry.key; });
      if (factor == factors.end() || !catalog.find(factor->dated_instrument))
        return R::failure(refusal("UNIT_MISMATCH", "/risk/rows/factor", "ACCOUNT", row.row_id,
                                  row.output_unit, Rational{}, Rational{},
                                  Retryability::not_retryable, 0));
      auto &slot = converted.coefficients[factor->dated_instrument];
      const auto sum = add(slot, entry.amount);
      if (!sum)
        return R::failure(refusal("OVERFLOW", "/risk/rows", "ACCOUNT", row.row_id, row.output_unit,
                                  Rational{}, Rational{}, Retryability::not_retryable, 0));
      slot = sum.value();
    }
    out.push_back(std::move(converted));
  }
  return out;
}
} // namespace atlas::execution::ledger
