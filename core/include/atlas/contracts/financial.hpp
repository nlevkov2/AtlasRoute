// Exact version-two affine economics, independent of matching and transport.
// Constants are numerator units: Q=(c+sum(w*P))/D. Allocation helpers return
// proposed prices only and have no ledger/book side effects. Callers must enforce
// instrument bounds and private precision before committing a proposed allocation.
#pragma once
#include <atlas/core/catalog.hpp>
#include <span>
namespace atlas::contracts {
// Evaluate the master affine identity with checked exact rational arithmetic.
Result<Rational> evaluate_affine(Rational constant, Rational divisor,
                                 std::span<const Rational> weights,
                                 std::span<const Rational> prices);
// Freeze all but the final leg, solving Q*D-c-sum(prior legs) over its weight.
Result<std::vector<Rational>> allocate_affine_last(Rational quote, Rational constant,
                                                   Rational divisor,
                                                   std::span<const Rational> weights,
                                                   std::span<const Rational> anchors);
// Shift every frozen settlement equally; settlement-relative baseline is c/D.
// Zero total weight is refused rather than selecting a different allocation mode.
Result<std::vector<Rational>> allocate_equal_shift(Rational quote, Rational constant,
                                                   Rational divisor,
                                                   std::span<const Rational> weights,
                                                   std::span<const Rational> settlements,
                                                   bool settlement_relative);
// License only the target’s own policies or a declared recipe for that target.
// An unrelated strategy must never grant an outright its private off-tick exception.
bool allocation_applies_to(const Catalog &catalog, InstrumentId target, AllocationPolicyId policy);
} // namespace atlas::contracts
