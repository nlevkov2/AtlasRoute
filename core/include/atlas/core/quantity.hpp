// Strong financial quantities, quote coefficients and contextual exact values.
// Storage similarity never permits implicit conversion: cash, contracts, shares,
// report quantity, private allocation, exposure and progress remain separate domains.
#pragma once
#include <atlas/core/identity.hpp>
#include <atlas/core/numeric.hpp>
namespace atlas {
enum class QuantityDomain { contract, share_step, spot_base_step };
// Nonnegative native step counts; private construction prevents negative public values.
template <class Tag> class NonnegativeQty {
  std::int64_t value_{};
  explicit constexpr NonnegativeQty(std::int64_t value) noexcept : value_(value) {}

public:
  // Exact zero is a valid quantity, distinct from an absent optional quantity.
  constexpr NonnegativeQty() noexcept = default;
  // Check sign at the native domain boundary; lot quantum is instrument validation.
  static Result<NonnegativeQty> make(std::int64_t value) noexcept {
    if (value < 0)
      return Result<NonnegativeQty>::failure(NumericError::domain);
    return NonnegativeQty(value);
  }
  // Read native steps explicitly, without interpreting shares as futures lots.
  constexpr std::int64_t value() const noexcept { return value_; }
  auto operator<=>(const NonnegativeQty &) const = default;
};
struct ContractQtyTag {};
using ContractQty = NonnegativeQty<ContractQtyTag>;
struct BundleCountTag {};
using BundleCount = NonnegativeQty<BundleCountTag>;
struct ShareQtyTag {};
using ShareQty = NonnegativeQty<ShareQtyTag>;
struct SpotReportQtyTag {};
using SpotReportQty = NonnegativeQty<SpotReportQtyTag>;
struct PositionQty {
  std::int64_t steps{};
  InstrumentId instrument;
  QuantityDomain domain;
};

// Signed scaled values retain their instrument/currency key and never auto-convert.
template <class Tag, class Key> struct ScaledValue {
  std::int64_t coefficient{};
  Key unit;
  auto operator<=>(const ScaledValue &) const = default;
};
struct PriceTag {};
using Price = ScaledValue<PriceTag, InstrumentId>;
struct OrderLimitTag {};
using OrderLimit = ScaledValue<OrderLimitTag, InstrumentId>;
struct DisplayedQuoteTag {};
using DisplayedQuote = ScaledValue<DisplayedQuoteTag, InstrumentId>;
struct MoneyTag {};
using Money = ScaledValue<MoneyTag, CurrencyId>;

// Same-domain addition checks the contextual key before applying checked arithmetic.
template <class Tag, class Key>
Result<ScaledValue<Tag, Key>> add_values(ScaledValue<Tag, Key> a,
                                         ScaledValue<Tag, Key> b) noexcept {
  if constexpr (requires { a.unit.valid(); }) {
    if (!a.unit.valid() || !b.unit.valid())
      return Result<ScaledValue<Tag, Key>>::failure(NumericError::domain);
  } else if (a.unit.value() == 0 || b.unit.value() == 0)
    return Result<ScaledValue<Tag, Key>>::failure(NumericError::domain);
  if (a.unit != b.unit)
    return Result<ScaledValue<Tag, Key>>::failure(NumericError::unit_mismatch);
  auto sum = checked_add(a.coefficient, b.coefficient);
  if (!sum)
    return Result<ScaledValue<Tag, Key>>::failure(sum.error());
  return ScaledValue<Tag, Key>{sum.value(), a.unit};
}
// Whole-unit rational values retain a semantic basis, not merely an underlying fraction.
template <class Tag, class Key> struct ExactValue {
  Rational amount;
  Key unit;
  auto operator<=>(const ExactValue &) const = default;
};
struct ExposureTag {};
using Exposure = ExactValue<ExposureTag, BasisId>;
struct ProgressTag {};
using Progress = ExactValue<ProgressTag, BasisId>;
struct ExactSettlementTag {};
using ExactSettlement = ExactValue<ExactSettlementTag, CurrencyId>;
struct AllocatedPrice {
  Rational quote_units;
  InstrumentId instrument;
  AllocationPolicyId allocation_policy;
};
// Matching basis/currency keys are mandatory even for equal rational storage.
template <class Tag, class Key>
Result<ExactValue<Tag, Key>> add_values(ExactValue<Tag, Key> a, ExactValue<Tag, Key> b) noexcept {
  if (a.unit.value() == 0 || b.unit.value() == 0)
    return Result<ExactValue<Tag, Key>>::failure(NumericError::domain);
  if (a.unit != b.unit)
    return Result<ExactValue<Tag, Key>>::failure(NumericError::unit_mismatch);
  auto sum = add(a.amount, b.amount);
  if (!sum)
    return Result<ExactValue<Tag, Key>>::failure(sum.error());
  return ExactValue<Tag, Key>{sum.value(), a.unit};
}
// Explicit exact conversion to the fixed 10^-8 Money representation.
inline Result<Money> to_money(ExactSettlement value) noexcept {
  if (value.unit.value() == 0)
    return Result<Money>::failure(NumericError::domain);
  auto coefficient = to_scaled_exact(value.amount, 8);
  if (!coefficient)
    return Result<Money>::failure(coefficient.error());
  return Money{coefficient.value(), value.unit};
}
struct SettlementPosting {
  ExactSettlement exact;
  Money posted;
  ExactSettlement residual;
};
// Currency posting uses an explicit step/policy and preserves exact-minus-posted residual.
inline Result<SettlementPosting> settle(ExactSettlement value, Rational step,
                                        Rounding rounding) noexcept {
  auto rounded = round_to_step(value.amount, step, rounding);
  if (!rounded)
    return Result<SettlementPosting>::failure(rounded.error());
  auto money = to_money({rounded.value(), value.unit});
  if (!money)
    return Result<SettlementPosting>::failure(money.error());
  auto residual = subtract(value.amount, rounded.value());
  if (!residual)
    return Result<SettlementPosting>::failure(residual.error());
  return SettlementPosting{value, money.value(), {residual.value(), value.unit}};
}
class DurationNs {
  std::int64_t value_{};

public:
  // Signed observations can be negative; this constructor does not imply a valid timeout.
  explicit constexpr DurationNs(std::int64_t value = 0) noexcept : value_(value) {}
  // Timeouts are a separate checked admission boundary and may be zero when disabled.
  static Result<DurationNs> timeout(std::int64_t value) noexcept {
    if (value < 0)
      return Result<DurationNs>::failure(NumericError::domain);
    return DurationNs(value);
  }
  // Return nanoseconds only at an explicit clock/configuration boundary.
  constexpr std::int64_t value() const noexcept { return value_; }
};
} // namespace atlas
