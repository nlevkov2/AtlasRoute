// Origin-aware half-open variable tick schedules in whole instrument quote units.
// Display rounding, user guard snapping and explicit order entry are distinct APIs;
// allocated private prices deliberately do not pass through this order-entry grid.
#pragma once
#include <atlas/core/numeric.hpp>
#include <optional>
#include <span>
namespace atlas {
struct TickBand {
  std::optional<Rational> lower, upper;
  Rational origin, step;
};
enum class Side { buy, sell };
// Validate contiguous ordered coverage of the supported domain and representable steps.
Result<bool> validate_ticks(std::span<const TickBand> bands, std::optional<Rational> lower,
                            std::optional<Rational> upper, unsigned price_scale) noexcept;
// Check that a price belongs to a band and its own origin-relative grid.
Result<bool> legal_tick(Rational price, std::span<const TickBand> bands) noexcept;
// Search destination grids across boundaries; direction must be floor or ceil.
Result<Rational> snap_tick(Rational price, std::span<const TickBand> bands,
                           Rounding direction) noexcept;
// Outward displayed ask uses ceiling; displayed bid uses mathematical floor.
Result<Rational> displayed_tick(Rational price, std::span<const TickBand> bands,
                                Side side) noexcept;
// Buy maximum snaps down; sell minimum snaps up, preserving the user's guard.
Result<Rational> guard_tick(Rational price, std::span<const TickBand> bands, Side side) noexcept;
// Submitted limits must already be legal; they are never silently rounded.
Result<Rational> order_entry_tick(Rational price, std::span<const TickBand> bands) noexcept;
} // namespace atlas
