#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/rng.hpp"
#include "marketlab/segment_engine.hpp"

#include <deque>
#include <functional>
#include <stdexcept>
#include <vector>

namespace marketlab {

// Exact integer helpers for the price-factor model (named LAB rounding policies).
Price round_half_away(Price numerator, Price divisor); // divisor > 0
Price snap_to_tick(Price price, Price tick);           // nearest tick, ties toward +infinity

// Seeded background market (spec §9.3). Not calibrated market dynamics: anchors, shock
// probabilities and participant rates are declared LAB assumptions.
struct GeneratorConfig {
  std::uint64_t seed = 1;
  std::uint64_t stream = 1;   // the manifest's background stream
  std::uint32_t owner = 0xB0; // owner ID stamped on background orders
  // Factor shocks in reference ticks: -1 / +1 with these probabilities per 10,000 (else 0).
  std::uint32_t shock_down_bp = 1'000;
  std::uint32_t shock_up_bp = 1'000;
  Price reversion_divisor = 100; // F += round_half_away(anchor - F, divisor)
  // Participant draw per step and instrument, per 10,000; at most one action per draw.
  std::uint32_t add_bp = 1'000;
  std::uint32_t cancel_bp = 500;
  std::uint32_t marketable_bp = 200;
  std::uint32_t min_lots = 1, max_lots = 5;
  std::uint32_t min_ticks = 1, max_ticks = 5; // displacement from the factor price / touch
  std::uint32_t initial_levels = 10;
  std::uint32_t orders_per_level = 2;
  std::uint32_t add_latency_ms = 0; // between deciding on an addition and placing it
  std::size_t target_live = 40;     // background orders per instrument
  std::size_t max_resting = 8'192;  // all resting orders (background + client) across books
};

struct GeneratorInstrument {
  std::uint32_t instrument;
  std::uint32_t factor_group; // instruments in a group share the common shock (e.g. CL months)
  Price anchor;
  Price reference_tick; // shock unit for the factor
  SegmentEngine *engine;
  // Strategy instruments: factor = sum(ratio * leg factor), no own shock or anchor.
  std::vector<Leg> legs = {};
};

struct GeneratorAction {
  enum class Kind : std::uint8_t { Add, Cancel, Marketable };
  SimTime time;
  std::uint32_t instrument;
  Kind kind;
  Side side;
  Price price;
  Qty qty;
  OrderHandle handle; // book handle; 0 when the order was rejected
  Qty filled;         // marketable: quantity traded; cancel: quantity removed
};

// Run aborts instead of deleting liquidity (spec §9.3).
class GeneratorCapacityError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Single owner thread (the same one that owns the engines).
// Independent RNG streams: one per factor group (common shock), and per instrument one for its
// idiosyncratic shock and one for participant draws, so adding an instrument or changing one
// instrument's settings never reshuffles another instrument's path.
// Additions on their way count toward the population target. Their price is kept passive when they
// are placed, not when they are decided.
class BackgroundGenerator {
public:
  using ActionSink = std::function<void(const GeneratorAction &)>;

  BackgroundGenerator(GeneratorConfig config, std::vector<GeneratorInstrument> instruments,
                      ActionSink sink = {});

  void initialize(SimTime now); // opening book: levels x orders per side around each anchor
  void step(SimTime now);       // one logical step for every instrument

  Price factor(std::uint32_t instrument) const;
  std::size_t live_orders(std::uint32_t instrument) const;

private:
  struct State {
    GeneratorInstrument spec;
    Price factor;
    Rng idio;
    Rng draws;
    std::vector<OrderHandle> live; // background orders believed resting
    struct Addition {
      SimTime due;
      Side side;
      Price price;
    };
    std::deque<Addition> additions = {}; // decided, not placed yet
  };

  std::int64_t shock(Rng &rng);
  Qty draw_qty(State &s);
  Price draw_ticks(State &s);
  void prune(State &s);
  Price on_band_grid(const State &s, Price price, bool up) const;
  void add_passive(State &s, Side side, Price price, SimTime now);
  void place_passive(State &s, Side side, Price price, SimTime now); // never crossing
  void cancel_random(State &s, SimTime now);
  void marketable(State &s, SimTime now);
  void check_capacity() const;
  void emit(const GeneratorAction &a) const;
  State &state(std::uint32_t instrument);
  const State &state(std::uint32_t instrument) const;

  GeneratorConfig config_;
  std::vector<State> states_;
  std::vector<std::pair<std::uint32_t, Rng>> common_; // factor group -> stream
  ActionSink sink_;
};

} // namespace marketlab
