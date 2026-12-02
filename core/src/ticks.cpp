// Tick-grid validation and boundary-safe rounding. Every destination band is checked
// independently; a candidate rounded out of its source band cannot escape validation.
#include <atlas/core/ticks.hpp>
namespace atlas {
// Contiguous half-open coverage rejects both holes and overlaps without sentinel prices.
Result<bool> validate_ticks(std::span<const TickBand> bands, std::optional<Rational> lower,
                            std::optional<Rational> upper, unsigned scale) noexcept {
  if (bands.empty() || scale > 12 || (lower && upper && *lower >= *upper))
    return Result<bool>::failure(NumericError::domain);
  if (bands.front().lower != lower || bands.back().upper != upper)
    return Result<bool>::failure(NumericError::domain);
  for (std::size_t i = 0; i < bands.size(); ++i) {
    const auto &band = bands[i];
    if (band.step <= Rational{} || (band.lower && band.upper && *band.lower >= *band.upper))
      return Result<bool>::failure(NumericError::domain);
    auto step = to_scaled_exact(band.step, scale);
    if (!step)
      return Result<bool>::failure(step.error());
    auto origin = to_scaled_exact(band.origin, scale);
    if (!origin)
      return Result<bool>::failure(origin.error());
    if (i > 0 && (!band.lower || !bands[i - 1].upper || band.lower != bands[i - 1].upper))
      return Result<bool>::failure(NumericError::domain);
  }
  return true;
}
// A valid tick must be legal in the band containing the price itself.
Result<bool> legal_tick(Rational price, std::span<const TickBand> bands) noexcept {
  for (const auto &band : bands)
    if ((!band.lower || price >= *band.lower) && (!band.upper || price < *band.upper)) {
      auto delta = subtract(price, band.origin);
      if (!delta)
        return Result<bool>::failure(delta.error());
      auto index = divide(delta.value(), band.step);
      if (!index)
        return Result<bool>::failure(index.error());
      return index.value().denominator() == 1;
    }
  return false;
}
// Finite band search terminates even when different origins skip a boundary price.
Result<Rational> snap_tick(Rational price, std::span<const TickBand> bands,
                           Rounding direction) noexcept {
  if (direction == Rounding::nearest_ties_even)
    return Result<Rational>::failure(NumericError::domain);
  std::optional<Rational> best;
  for (const auto &band : bands) {
    Rational start = price;
    if (direction == Rounding::ceil) {
      if (band.upper && price >= *band.upper)
        continue;
      if (band.lower && start < *band.lower)
        start = *band.lower;
    } else {
      if (band.lower && price < *band.lower)
        continue;
      if (band.upper && start >= *band.upper)
        start = *band.upper;
    }
    auto delta = subtract(start, band.origin);
    if (!delta)
      return Result<Rational>::failure(delta.error());
    auto step = round_to_step(delta.value(), band.step, direction);
    if (!step)
      return Result<Rational>::failure(step.error());
    auto candidate = add(step.value(), band.origin);
    if (!candidate)
      return Result<Rational>::failure(candidate.error());
    if (direction == Rounding::floor && band.upper && candidate.value() >= *band.upper)
      candidate = subtract(candidate.value(), band.step);
    if (!candidate)
      return Result<Rational>::failure(candidate.error());
    const auto value = candidate.value();
    if ((band.lower && value < *band.lower) || (band.upper && value >= *band.upper))
      continue;
    if ((direction == Rounding::floor && value > price) ||
        (direction == Rounding::ceil && value < price))
      continue;
    if (!best || (direction == Rounding::ceil ? value < *best : value > *best))
      best = value;
  }
  if (!best)
    return Result<Rational>::failure(NumericError::domain);
  return *best;
}
// The side is the aggressor side: an ask is a buy opportunity and rounds upward.
Result<Rational> displayed_tick(Rational price, std::span<const TickBand> bands,
                                Side side) noexcept {
  return snap_tick(price, bands, side == Side::buy ? Rounding::ceil : Rounding::floor);
}
// Inward guard snapping cannot make a buy more expensive or a sell cheaper.
Result<Rational> guard_tick(Rational price, std::span<const TickBand> bands, Side side) noexcept {
  return snap_tick(price, bands, side == Side::buy ? Rounding::floor : Rounding::ceil);
}
// No default tick repair is allowed for an explicit order limit.
Result<Rational> order_entry_tick(Rational price, std::span<const TickBand> bands) noexcept {
  auto legal = legal_tick(price, bands);
  if (!legal)
    return Result<Rational>::failure(legal.error());
  if (!legal.value())
    return Result<Rational>::failure(NumericError::inexact);
  return price;
}
} // namespace atlas
