// Implementation of the pure ledger-risk posting/fee policy helpers.
//
// Ownership: stateless; reads immutable catalog definitions only. Every intermediate value
// uses the shared checked Rational/i64 helpers from atlas::types, so overflow is reported,
// never saturated. The LAB fee/settlement formulas mirror the documented simulator policy
// independently: this file does not include or link any marketlab code.
#include <algorithm>
#include <atlas/execution/financial_policy.hpp>

namespace atlas::execution::ledger {
namespace {
// 10^scale for the bounded decimal scales used by currencies (<= 12).
std::int64_t power10(unsigned scale) noexcept {
  std::int64_t p = 1;
  for (unsigned i = 0; i < scale && i < 18; ++i)
    p *= 10;
  return p;
}
// Unsigned magnitude of an exact rational without negating INT64_MIN in i64.
Result<Rational> magnitude(Rational value) noexcept {
  return value < Rational{} ? subtract(Rational{}, value) : Result<Rational>(value);
}
} // namespace

// Prefer a terminating decimal (all LAB money/price values are); otherwise show n/d exactly.
std::string exact_text(Rational value) {
  for (unsigned scale = 0; scale <= 12; ++scale) {
    const auto scaled = to_scaled_exact(value, scale);
    if (scaled) {
      const auto text = format_decimal(scaled.value(), scale);
      if (text)
        return text.value();
    }
  }
  return std::to_string(value.numerator()) + "/" + std::to_string(value.denominator());
}

// Labels match the master's FUTURES/BROKER wallet scope names.
std::string_view scope_name(c::AccountScope scope) noexcept {
  return scope == c::AccountScope::futures ? "FUTURES" : "BROKER";
}

// Exact strings are produced once here so every refusal carries the same representation.
FinancialRefusal refusal(std::string code, std::string path, std::string scope, std::string row,
                         std::string unit, Rational requested, Rational limit,
                         Retryability retryability, std::uint64_t revision) {
  return {std::move(code),   std::move(path), std::move(scope),
          std::move(row),    std::move(unit), exact_text(requested),
          exact_text(limit), retryability,    revision};
}

// Policy selection is a closed table: only futures-style products in the futures wallet and
// cent-priced funds in the broker wallet have implemented cash semantics. The word "option"
// or a SettlementKind never selects a premium/FX policy implicitly (ledger-risk §4.5).
Result<PostingPolicy, FinancialRefusal>
select_posting_policy(const Catalog &catalog, const InstrumentSpec &spec, c::AccountScope scope) {
  using R = Result<PostingPolicy, FinancialRefusal>;
  const auto unsupported = [&](std::string_view policy) {
    return R::failure(refusal("UNSUPPORTED_FINANCIAL_POLICY", "/instrument/kind",
                              std::string(scope_name(scope)), std::string(policy), "policy",
                              Rational{}, Rational{}, Retryability::not_retryable, 0));
  };
  const auto &fees = catalog.definitions().fees;
  const auto fee = std::find_if(fees.begin(), fees.end(),
                                [&](const auto &f) { return f.id == spec.admission.fee_policy; });
  if (fee == fees.end() || !fee->cumulative || fee->currency != spec.currency)
    return R::failure(refusal("FEE_POLICY_MISMATCH", "/instrument/admission/fee_policy",
                              std::string(scope_name(scope)), "fee_policy", "policy", Rational{},
                              Rational{}, Retryability::not_retryable, 0));
  const auto &currencies = catalog.definitions().currencies;
  const auto currency = std::find_if(currencies.begin(), currencies.end(),
                                     [&](const auto &cur) { return cur.id == spec.currency; });
  if (currency == currencies.end())
    return R::failure(refusal("UNIT_MISMATCH", "/instrument/currency",
                              std::string(scope_name(scope)), "currency", "currency", Rational{},
                              Rational{}, Retryability::not_retryable, 0));
  switch (spec.kind) {
  case InstrumentKind::future:
  case InstrumentKind::strategy:
  case InstrumentKind::futures_uds:
    if (scope != c::AccountScope::futures)
      break;
    return PostingPolicy{kFuturesCashPolicy, scope, PostingRole::none, &*fee, &*currency};
  case InstrumentKind::fund:
    if (scope != c::AccountScope::broker)
      break;
    return PostingPolicy{kBrokerSettlementPolicy, scope, PostingRole::broker_consideration, &*fee,
                         &*currency};
  case InstrumentKind::option:
  case InstrumentKind::option_uds:
    return unsupported(kPremiumPolicyProposed);
  case InstrumentKind::fx_spot:
  case InstrumentKind::fx_link:
    return unsupported(kFxPolicyRequired);
  }
  return R::failure(refusal("SETTLEMENT_POLICY_MISMATCH", "/instrument/scope",
                            std::string(scope_name(scope)), "wallet", "policy", Rational{},
                            Rational{}, Retryability::not_retryable, 0));
}

// Only policies with production code paths and tests in this module are advertised.
std::vector<std::string_view> implemented_policies() {
  return {kFuturesCashPolicy, kFeeRetentionPolicy, kCorrectionPolicy, kBrokerSettlementPolicy,
          kRiskEnvelopePolicy};
}

// The quantity step is applied exactly once: q native steps are q*step physical units.
Result<Rational> cumulative_fee(const FeePolicy &fee, const InstrumentSpec &spec,
                                std::int64_t native_steps) noexcept {
  if (native_steps < 0)
    return Result<Rational>::failure(NumericError::domain);
  if (native_steps == 0)
    return Rational{}; // zero is a separate no-fee domain: the minimum is not charged
  const auto steps = Rational::make(native_steps);
  if (!steps)
    return Result<Rational>::failure(steps.error());
  const auto units = multiply(steps.value(), spec.quantity.step);
  if (!units)
    return Result<Rational>::failure(units.error());
  const auto raw = multiply(fee.per_unit, units.value());
  if (!raw)
    return Result<Rational>::failure(raw.error());
  const auto minor = Rational::make(1, power10(fee.posting_scale));
  if (!minor)
    return Result<Rational>::failure(minor.error());
  return round_to_step(std::max(fee.minimum, raw.value()), minor.value(), fee.rounding);
}

// Money coefficients are fixed scale 8; inexact conversion is an explicit failure.
Result<std::int64_t> cumulative_fee_money(const FeePolicy &fee, const InstrumentSpec &spec,
                                          std::int64_t native_steps) noexcept {
  const auto value = cumulative_fee(fee, spec, native_steps);
  if (!value)
    return Result<std::int64_t>::failure(value.error());
  return to_scaled_exact(value.value(), 8);
}

// F is monotone nondecreasing in q (max of a constant and a nonnegative linear term, then
// monotone rounding), so the worst remaining charge is the value at the maximal quantity.
Result<Rational> remaining_fee_bound(const FeePolicy &fee, const InstrumentSpec &spec,
                                     std::int64_t charged_steps,
                                     std::int64_t additional_steps) noexcept {
  if (charged_steps < 0 || additional_steps < 0)
    return Result<Rational>::failure(NumericError::domain);
  const auto total = checked_add(charged_steps, additional_steps);
  if (!total)
    return Result<Rational>::failure(total.error());
  const auto high = cumulative_fee(fee, spec, total.value());
  const auto low = cumulative_fee(fee, spec, charged_steps);
  if (!high || !low)
    return Result<Rational>::failure(!high ? high.error() : low.error());
  return subtract(high.value(), low.value());
}

// The affine bound adds a full minor unit for rounding; it is a planning allowance only and
// must never be charged as an actual fee (ledger-risk §4.3).
Result<Rational> affine_fee_bound(const FeePolicy &fee, const InstrumentSpec &spec,
                                  std::int64_t native_steps) noexcept {
  if (native_steps < 0)
    return Result<Rational>::failure(NumericError::domain);
  if (native_steps == 0)
    return Rational{};
  const auto steps = Rational::make(native_steps);
  const auto minor = Rational::make(1, power10(fee.posting_scale));
  if (!steps || !minor)
    return Result<Rational>::failure(NumericError::overflow);
  const auto units = multiply(steps.value(), spec.quantity.step);
  if (!units)
    return Result<Rational>::failure(units.error());
  const auto linear = multiply(fee.per_unit, units.value());
  if (!linear)
    return Result<Rational>::failure(linear.error());
  const auto with_minimum = add(fee.minimum, linear.value());
  if (!with_minimum)
    return Result<Rational>::failure(with_minimum.error());
  return add(with_minimum.value(), minor.value());
}

// LAB currency settlement rounding is nearest ties-to-even at the currency posting scale.
Result<Rational> round_minor_unit(Rational amount, unsigned posting_scale) noexcept {
  const auto minor = Rational::make(1, power10(posting_scale));
  if (!minor)
    return Result<Rational>::failure(minor.error());
  return round_to_step(amount, minor.value(), Rounding::nearest_ties_even);
}

// Cumulative rounding: the child's total uncorrected consideration rounds once, so a single
// fill's posted cents are R(T+v)-R(T). Its residual may exceed half a cent because it carries
// the difference of two cumulative rounding errors; the running sum stays within half a cent.
Result<CumulativeSettlement> broker_settlement_increment(Rational carry, Rational fill, Side side,
                                                         unsigned posting_scale) noexcept {
  using R = Result<CumulativeSettlement>;
  if (carry < Rational{} || fill < Rational{})
    return R::failure(NumericError::domain);
  const auto total = add(carry, fill);
  if (!total)
    return R::failure(total.error());
  const auto rounded_after = round_minor_unit(total.value(), posting_scale);
  const auto rounded_before = round_minor_unit(carry, posting_scale);
  if (!rounded_after || !rounded_before)
    return R::failure(NumericError::overflow);
  const auto unsigned_posted = subtract(rounded_after.value(), rounded_before.value());
  if (!unsigned_posted)
    return R::failure(unsigned_posted.error());
  // Buys pay cash (negative); sells receive it. Sign is applied to both exact and posted.
  const auto sign = Rational::make(side == Side::buy ? -1 : 1).value();
  const auto exact = multiply(sign, fill);
  const auto posted = multiply(sign, unsigned_posted.value());
  if (!exact || !posted)
    return R::failure(NumericError::overflow);
  const auto residual = subtract(exact.value(), posted.value());
  if (!residual)
    return R::failure(residual.error());
  return CumulativeSettlement{exact.value(), posted.value(), residual.value()};
}

// Entry value magnitude |n| * step * multiplier * |P| in whole currency units.
Result<Rational> exact_consideration(const InstrumentSpec &spec, std::int64_t signed_steps,
                                     Rational price) noexcept {
  const auto steps = Rational::make(signed_steps);
  if (!steps)
    return Result<Rational>::failure(steps.error());
  auto value = multiply(steps.value(), spec.quantity.step);
  if (value)
    value = multiply(value.value(), spec.multiplier);
  if (value)
    value = multiply(value.value(), price);
  if (!value)
    return Result<Rational>::failure(value.error());
  return magnitude(value.value());
}
} // namespace atlas::execution::ledger
