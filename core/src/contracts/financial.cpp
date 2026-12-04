// Checked affine evaluation and allocation proposals for atlas-contracts/2.
// No floating point, implicit offset convention, tick rounding or fallback is used.
// Errors propagate before any external state is touched. Settlement-relative
// evaluation subtracts frozen prices and retains the numerator constant baseline.
#include <algorithm>
#include <atlas/contracts/financial.hpp>
namespace atlas::contracts {
namespace {
struct Invalid {
  NumericError error;
};
// Unwrap local checked arithmetic while preserving its original failure reason.
template <class T> T exact(Result<T> result) {
  if (!result)
    throw Invalid{result.error()};
  return result.value();
}
// Enforce dimensions and a positive divisor before evaluating or allocating.
void dimensions(Rational divisor, std::span<const Rational> weights,
                std::span<const Rational> prices) {
  if (weights.empty() || weights.size() != prices.size() || divisor <= Rational{})
    throw Invalid{NumericError::domain};
}
} // namespace
// Evaluate c inside the division, including non-unit divisors and negative weights.
Result<Rational> evaluate_affine(Rational constant, Rational divisor,
                                 std::span<const Rational> weights,
                                 std::span<const Rational> prices) {
  try {
    dimensions(divisor, weights, prices);
    auto numerator = constant;
    for (std::size_t i = 0; i < weights.size(); ++i)
      numerator = exact(add(numerator, exact(multiply(weights[i], prices[i]))));
    return exact(divide(numerator, divisor));
  } catch (const Invalid &e) {
    return Result<Rational>::failure(e.error);
  }
}
// Solve the last leg after freezing the preceding anchors, without rounding.
Result<std::vector<Rational>> allocate_affine_last(Rational quote, Rational constant,
                                                   Rational divisor,
                                                   std::span<const Rational> weights,
                                                   std::span<const Rational> anchors) {
  try {
    dimensions(divisor, weights, anchors);
    auto rest = exact(subtract(exact(multiply(quote, divisor)), constant));
    std::vector<Rational> out(anchors.begin(), anchors.end());
    for (std::size_t i = 0; i + 1 < weights.size(); ++i)
      rest = exact(subtract(rest, exact(multiply(weights[i], anchors[i]))));
    out.back() = exact(divide(rest, weights.back()));
    return out;
  } catch (const Invalid &e) {
    return Result<std::vector<Rational>>::failure(e.error);
  }
}
// Use the affine baseline at the frozen settlements to determine one common shift.
Result<std::vector<Rational>> allocate_equal_shift(Rational quote, Rational constant,
                                                   Rational divisor,
                                                   std::span<const Rational> weights,
                                                   std::span<const Rational> settlements,
                                                   bool settlement_relative) {
  try {
    dimensions(divisor, weights, settlements);
    auto baseline = settlement_relative
                        ? exact(divide(constant, divisor))
                        : exact(evaluate_affine(constant, divisor, weights, settlements));
    Rational total;
    for (auto w : weights)
      total = exact(add(total, w));
    const auto shift =
        exact(divide(exact(multiply(exact(subtract(quote, baseline)), divisor)), total));
    std::vector<Rational> out;
    for (auto p : settlements)
      out.push_back(exact(add(p, shift)));
    return out;
  } catch (const Invalid &e) {
    return Result<std::vector<Rational>>::failure(e.error);
  }
}
// Resolve policy ownership from the immutable graph before applying its permissions.
bool allocation_applies_to(const Catalog &catalog, InstrumentId target, AllocationPolicyId policy) {
  const auto *spec = catalog.find(target);
  if (!spec)
    return false;
  if (spec->direct_allocation == policy || spec->implied_allocation == policy)
    return true;
  return std::any_of(catalog.definitions().recipes.begin(), catalog.definitions().recipes.end(),
                     [&](const auto &recipe) {
                       return recipe.target == target && recipe.allocation_policy == policy;
                     });
}
} // namespace atlas::contracts
