// Exact integer/rational financial arithmetic and strict decimal conversion.
// All failures are explicit and noexcept. The sole compiler extension is signed/
// unsigned __int128 for checked intermediates; no floating-point fallback exists.
#pragma once
#include <atlas/core/result.hpp>
#include <compare>
#include <cstdint>
#include <string>
#include <string_view>
namespace atlas {
class Rational {
  std::int64_t numerator_{};
  std::int64_t denominator_{1};
  constexpr Rational(std::int64_t n, std::int64_t d) noexcept : numerator_(n), denominator_(d) {}

public:
  // Canonical exact zero; every other value is constructed through checked reduction.
  constexpr Rational() noexcept = default;
  // Reduce an i64 numerator and positive denominator; zero denominators are explicit errors.
  static Result<Rational> make(std::int64_t numerator, std::int64_t denominator = 1) noexcept;
  // Read the signed numerator of the unique reduced representation.
  constexpr std::int64_t numerator() const noexcept { return numerator_; }
  // Read the strictly positive denominator; exact zero is always 0/1.
  constexpr std::int64_t denominator() const noexcept { return denominator_; }
  // Compare exact values using widened cross-products, without subtraction overflow.
  std::strong_ordering operator<=>(const Rational &other) const noexcept;
  bool operator==(const Rational &other) const noexcept = default;
};
// Checked integer primitives used when applying ratios to native quantities.
Result<std::int64_t> checked_add(std::int64_t a, std::int64_t b) noexcept;
Result<std::int64_t> checked_mul(std::int64_t a, std::int64_t b) noexcept;
// Add reduced rationals and detect overflow in both products and the widened sum.
Result<Rational> add(Rational a, Rational b) noexcept;
// Subtract exactly, including INT64_MIN operands without negating them in i64.
Result<Rational> subtract(Rational a, Rational b) noexcept;
// Multiply after cross-cancellation and narrow only after reduction.
Result<Rational> multiply(Rational a, Rational b) noexcept;
// Divide exactly with sign normalization and explicit zero-divisor rejection.
Result<Rational> divide(Rational a, Rational b) noexcept;
// Mathematical floor and ceiling require a positive divisor, including negative numerators.
Result<std::int64_t> floor_div(std::int64_t numerator, std::int64_t divisor) noexcept;
Result<std::int64_t> ceil_div(std::int64_t numerator, std::int64_t divisor) noexcept;
// Round to nearest integer with symmetric ties to even and a positive divisor.
Result<std::int64_t> round_nearest_ties_even(std::int64_t numerator, std::int64_t divisor) noexcept;
enum class Rounding { floor, ceil, nearest_ties_even };
// Round a rational to an integer using an explicit policy.
Result<std::int64_t> round_integer(Rational value, Rounding policy) noexcept;
// Round relative to zero on a positive rational grid; origin-aware ticks are separate.
Result<Rational> round_to_step(Rational value, Rational step, Rounding policy) noexcept;
// Convert scaled coefficients exactly; reducing scale rejects an inexact remainder.
Result<std::int64_t> rescale_exact(std::int64_t coefficient, unsigned from_scale,
                                   unsigned to_scale) noexcept;
// Parse strict fixed-point decimal text; scale <=12, or <=8 for Money by its caller.
Result<std::int64_t> parse_decimal(std::string_view text, unsigned scale,
                                   bool nonnegative = false) noexcept;
// Parse full-range unsigned counters without signs, leading zeros, whitespace or exponents.
Result<std::uint64_t> parse_u64(std::string_view text) noexcept;
// Emit normalized decimal text, removing redundant fractional zeros and negative zero.
Result<std::string> format_decimal(std::int64_t coefficient, unsigned scale);
// Convert a scaled coefficient to whole-unit rational price/currency units.
Result<Rational> from_scaled(std::int64_t coefficient, unsigned scale) noexcept;
// Convert whole units into an integer coefficient without rounding.
Result<std::int64_t> to_scaled_exact(Rational value, unsigned scale) noexcept;
} // namespace atlas
