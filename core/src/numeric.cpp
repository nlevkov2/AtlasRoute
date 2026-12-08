// Checked financial arithmetic implementation. Wide intermediates are reduced before
// narrowing, including INT64_MIN magnitudes. Decimal input is accumulated under an
// explicit bound before each multiplication/addition, never parsed via floating point.
#include <atlas/core/numeric.hpp>
#include <limits>
#include <numeric>
namespace atlas {
namespace {
using Wide = __int128;
using UWide = unsigned __int128;
constexpr auto min64 = std::numeric_limits<std::int64_t>::min();
constexpr auto max64 = std::numeric_limits<std::int64_t>::max();
// Unsigned magnitude avoids negating the most-negative signed integer.
UWide magnitude(Wide value) noexcept { return value < 0 ? UWide(-(value + 1)) + 1 : UWide(value); }
// Euclidean reduction works over unsigned 128-bit magnitudes, including signed minima.
UWide gcd(UWide a, UWide b) noexcept {
  while (b != 0) {
    auto r = a % b;
    a = b;
    b = r;
  }
  return a;
}
// Narrow only within the signed i64 representational envelope.
Result<std::int64_t> narrow(Wide value) noexcept {
  if (value < min64 || value > max64)
    return Result<std::int64_t>::failure(NumericError::overflow);
  return static_cast<std::int64_t>(value);
}
// Normalize a wide numerator/denominator before calling Rational's public reduced factory.
Result<Rational> reduced(Wide n, Wide d) noexcept {
  if (d == 0)
    return Result<Rational>::failure(NumericError::divide_by_zero);
  if (n == 0)
    return Rational{};
  const bool negative = (n < 0) != (d < 0);
  auto un = magnitude(n), ud = magnitude(d);
  const auto common = gcd(un, ud);
  un /= common;
  ud /= common;
  const auto limit = UWide(max64) + (negative ? 1U : 0U);
  if (un > limit || ud > UWide(max64))
    return Result<Rational>::failure(NumericError::overflow);
  const auto sn = negative ? (un == UWide(max64) + 1 ? min64 : -static_cast<std::int64_t>(un))
                           : static_cast<std::int64_t>(un);
  return Rational::make(sn, static_cast<std::int64_t>(ud));
}
// All public decimal scales are <=12, so this multiplication cannot overflow i64.
std::int64_t power10(unsigned scale) noexcept {
  std::int64_t p = 1;
  for (unsigned i = 0; i < scale; ++i)
    p *= 10;
  return p;
}
} // namespace
// Stable names deliberately avoid compiler/exception text in public errors.
const char *numeric_error_name(NumericError error) noexcept {
  switch (error) {
  case NumericError::parse:
    return "PARSE";
  case NumericError::precision:
    return "PRECISION";
  case NumericError::domain:
    return "DOMAIN";
  case NumericError::unit_mismatch:
    return "UNIT_MISMATCH";
  case NumericError::divide_by_zero:
    return "DIVIDE_BY_ZERO";
  case NumericError::overflow:
    return "OVERFLOW";
  case NumericError::inexact:
    return "INEXACT";
  case NumericError::capacity:
    return "CAPACITY";
  }
  return "UNKNOWN_NUMERIC_ERROR";
}
// The input denominator is already positive; unsigned gcd handles INT64_MIN safely.
Result<Rational> Rational::make(std::int64_t n, std::int64_t d) noexcept {
  if (d == 0)
    return Result<Rational>::failure(NumericError::divide_by_zero);
  if (d < 0)
    return Result<Rational>::failure(NumericError::domain);
  if (n == 0)
    return Rational{};
  auto common = static_cast<std::int64_t>(gcd(magnitude(n), UWide(d)));
  return Rational(n / common, d / common);
}
// Each cross-product fits signed 128 bits for reduced i64 rationals.
std::strong_ordering Rational::operator<=>(const Rational &b) const noexcept {
  const Wide left = Wide(numerator_) * b.denominator_, right = Wide(b.numerator_) * denominator_;
  return left < right   ? std::strong_ordering::less
         : left > right ? std::strong_ordering::greater
                        : std::strong_ordering::equal;
}
// Widen before adding rather than checking an already-overflowed signed value.
Result<std::int64_t> checked_add(std::int64_t a, std::int64_t b) noexcept {
  return narrow(Wide(a) + b);
}
// Widen before multiplying native lots and signed definition ratios.
Result<std::int64_t> checked_mul(std::int64_t a, std::int64_t b) noexcept {
  return narrow(Wide(a) * b);
}
// Reduce shared denominator first and explicitly check the potentially signed-wide sum.
Result<Rational> add(Rational a, Rational b) noexcept {
  const auto common = std::gcd(a.denominator(), b.denominator());
  const Wide left = Wide(a.numerator()) * (b.denominator() / common),
             right = Wide(b.numerator()) * (a.denominator() / common);
  Wide sum{};
  if (__builtin_add_overflow(left, right, &sum))
    return Result<Rational>::failure(NumericError::overflow);
  return reduced(sum, Wide(a.denominator() / common) * b.denominator());
}
// A widened subtraction accommodates the negative of INT64_MIN.
Result<Rational> subtract(Rational a, Rational b) noexcept {
  const auto common = std::gcd(a.denominator(), b.denominator());
  Wide difference{};
  if (__builtin_sub_overflow(Wide(a.numerator()) * (b.denominator() / common),
                             Wide(b.numerator()) * (a.denominator() / common), &difference))
    return Result<Rational>::failure(NumericError::overflow);
  return reduced(difference, Wide(a.denominator() / common) * b.denominator());
}
// Cancellation before multiplication keeps intermediate bounds explicit and small.
Result<Rational> multiply(Rational a, Rational b) noexcept {
  const auto g1 = static_cast<std::int64_t>(gcd(magnitude(a.numerator()), UWide(b.denominator())));
  const auto g2 = static_cast<std::int64_t>(gcd(magnitude(b.numerator()), UWide(a.denominator())));
  return reduced(Wide(a.numerator() / g1) * (b.numerator() / g2),
                 Wide(a.denominator() / g2) * (b.denominator() / g1));
}
// Cross-products fit i128; reduce handles a negative divisor without i64 negation.
Result<Rational> divide(Rational a, Rational b) noexcept {
  if (b.numerator() == 0)
    return Result<Rational>::failure(NumericError::divide_by_zero);
  return reduced(Wide(a.numerator()) * b.denominator(), Wide(a.denominator()) * b.numerator());
}
// C++ truncates toward zero, so a negative remainder needs an extra downward unit.
Result<std::int64_t> floor_div(std::int64_t n, std::int64_t d) noexcept {
  if (d == 0)
    return Result<std::int64_t>::failure(NumericError::divide_by_zero);
  if (d < 0)
    return Result<std::int64_t>::failure(NumericError::domain);
  return n / d - (n % d < 0 ? 1 : 0);
}
// For positive divisors only a positive remainder needs an upward unit.
Result<std::int64_t> ceil_div(std::int64_t n, std::int64_t d) noexcept {
  if (d == 0)
    return Result<std::int64_t>::failure(NumericError::divide_by_zero);
  if (d < 0)
    return Result<std::int64_t>::failure(NumericError::domain);
  return n / d + (n % d > 0 ? 1 : 0);
}
// Compare doubled remainder in wide arithmetic; odd truncated ties move away from zero.
Result<std::int64_t> round_nearest_ties_even(std::int64_t n, std::int64_t d) noexcept {
  if (d == 0)
    return Result<std::int64_t>::failure(NumericError::divide_by_zero);
  if (d < 0)
    return Result<std::int64_t>::failure(NumericError::domain);
  const auto quotient = n / d;
  const auto twice = 2 * magnitude(n % d);
  if (twice > UWide(d) || (twice == UWide(d) && quotient % 2 != 0))
    return checked_add(quotient, n < 0 ? -1 : 1);
  return quotient;
}
// Policy dispatch is closed; callers cannot silently request a generic default rounding.
Result<std::int64_t> round_integer(Rational r, Rounding policy) noexcept {
  switch (policy) {
  case Rounding::floor:
    return floor_div(r.numerator(), r.denominator());
  case Rounding::ceil:
    return ceil_div(r.numerator(), r.denominator());
  case Rounding::nearest_ties_even:
    return round_nearest_ties_even(r.numerator(), r.denominator());
  }
  return Result<std::int64_t>::failure(NumericError::domain);
}
// A representationally unsupported quotient is rejected explicitly, never approximated.
Result<Rational> round_to_step(Rational value, Rational step, Rounding policy) noexcept {
  if (step <= Rational{})
    return Result<Rational>::failure(NumericError::domain);
  auto ratio = divide(value, step);
  if (!ratio)
    return Result<Rational>::failure(ratio.error());
  auto rounded = round_integer(ratio.value(), policy);
  if (!rounded)
    return Result<Rational>::failure(rounded.error());
  return multiply(Rational::make(rounded.value()).value(), step);
}
// Positive rescaling uses checked multiplication; downscaling requires exact divisibility.
Result<std::int64_t> rescale_exact(std::int64_t c, unsigned from, unsigned to) noexcept {
  if (from > 12 || to > 12)
    return Result<std::int64_t>::failure(NumericError::precision);
  if (to >= from)
    return checked_mul(c, power10(to - from));
  const auto divisor = power10(from - to);
  if (c % divisor != 0)
    return Result<std::int64_t>::failure(NumericError::inexact);
  return c / divisor;
}
// Strict grammar rejects extra trailing precision, even when discarded digits would be zero.
Result<std::int64_t> parse_decimal(std::string_view text, unsigned scale,
                                   bool nonnegative) noexcept {
  if (scale > 12)
    return Result<std::int64_t>::failure(NumericError::precision);
  if (text.empty())
    return Result<std::int64_t>::failure(NumericError::parse);
  const bool negative = text.front() == '-';
  if (negative) {
    if (nonnegative)
      return Result<std::int64_t>::failure(NumericError::domain);
    text.remove_prefix(1);
  }
  if (text.empty())
    return Result<std::int64_t>::failure(NumericError::parse);
  const auto dot = text.find('.');
  const auto whole = dot == text.npos ? text.size() : dot;
  if (whole == 0 || (whole > 1 && text[0] == '0') || (dot != text.npos && dot + 1 == text.size()))
    return Result<std::int64_t>::failure(NumericError::parse);
  unsigned fractional = 0;
  std::uint64_t value = 0;
  const auto limit = std::uint64_t(max64) + (negative ? 1U : 0U);
  for (std::size_t i = 0; i < text.size(); ++i) {
    const auto c = text[i];
    if (i == dot)
      continue;
    if (c < '0' || c > '9')
      return Result<std::int64_t>::failure(NumericError::parse);
    if (dot != text.npos && i > dot) {
      ++fractional;
      if (fractional > scale)
        return Result<std::int64_t>::failure(NumericError::precision);
    }
    auto digit = static_cast<std::uint64_t>(c - '0');
    if (value > (limit - digit) / 10U)
      return Result<std::int64_t>::failure(NumericError::overflow);
    value = value * 10U + digit;
  }
  if (negative && value == 0)
    return Result<std::int64_t>::failure(NumericError::parse);
  for (unsigned i = fractional; i < scale; ++i) {
    if (value > limit / 10U)
      return Result<std::int64_t>::failure(NumericError::overflow);
    value *= 10U;
  }
  if (negative && value == std::uint64_t(max64) + 1U)
    return min64;
  return negative ? -static_cast<std::int64_t>(value) : static_cast<std::int64_t>(value);
}
// Counter parsing supports UINT64_MAX, which is larger than any signed financial coefficient.
Result<std::uint64_t> parse_u64(std::string_view text) noexcept {
  if (text.empty() || (text.size() > 1 && text[0] == '0'))
    return Result<std::uint64_t>::failure(NumericError::parse);
  std::uint64_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9')
      return Result<std::uint64_t>::failure(NumericError::parse);
    auto digit = static_cast<std::uint64_t>(c - '0');
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U)
      return Result<std::uint64_t>::failure(NumericError::overflow);
    value = value * 10U + digit;
  }
  return value;
}
// Formatting works on unsigned magnitude, preserving the full signed coefficient range.
Result<std::string> format_decimal(std::int64_t c, unsigned scale) {
  if (scale > 12)
    return Result<std::string>::failure(NumericError::precision);
  if (c == 0)
    return std::string("0");
  auto text = std::to_string(static_cast<std::uint64_t>(magnitude(c)));
  if (scale != 0) {
    if (text.size() <= scale)
      text.insert(0, scale + 1 - text.size(), '0');
    text.insert(text.size() - scale, 1, '.');
    while (text.back() == '0')
      text.pop_back();
    if (text.back() == '.')
      text.pop_back();
  }
  if (c < 0)
    text.insert(text.begin(), '-');
  return text;
}
// Rational whole units deliberately differ from wire-scaled integer coefficients.
Result<Rational> from_scaled(std::int64_t c, unsigned scale) noexcept {
  if (scale > 12)
    return Result<Rational>::failure(NumericError::precision);
  return Rational::make(c, power10(scale));
}
// Multiply in wide space so an exact final i64 is not rejected for an intermediate numerator.
Result<std::int64_t> to_scaled_exact(Rational r, unsigned scale) noexcept {
  if (scale > 12)
    return Result<std::int64_t>::failure(NumericError::precision);
  const Wide product = Wide(r.numerator()) * power10(scale);
  if (product % r.denominator() != 0)
    return Result<std::int64_t>::failure(NumericError::inexact);
  return narrow(product / r.denominator());
}
} // namespace atlas
