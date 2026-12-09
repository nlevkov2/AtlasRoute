#include "marketlab/background_generator.hpp"

#include <algorithm>
#include <unordered_set>

namespace marketlab {

namespace {
// Substream IDs: disjoint ranges per purpose.
constexpr std::uint64_t kCommonStream = 1ULL << 32;
constexpr std::uint64_t kIdioStream = 2ULL << 32;
constexpr std::uint64_t kDrawStream = 3ULL << 32;

Price floor_div(Price a, Price b) { // b > 0
  const Price q = a / b;
  return (a % b != 0 && a < 0) ? q - 1 : q;
}
} // namespace

Price round_half_away(Price n, Price d) {
  const Price half = d / 2;
  return n >= 0 ? (n + half) / d : -((-n + half) / d);
}

Price snap_to_tick(Price price, Price tick) { return floor_div(price + tick / 2, tick) * tick; }

BackgroundGenerator::BackgroundGenerator(GeneratorConfig config,
                                         std::vector<GeneratorInstrument> instruments,
                                         ActionSink sink)
    : config_(config), sink_(std::move(sink)) {
  if (config_.min_lots == 0 || config_.min_lots > config_.max_lots || config_.min_ticks == 0 ||
      config_.min_ticks > config_.max_ticks || config_.reversion_divisor <= 0 ||
      config_.shock_down_bp + config_.shock_up_bp > 10'000 ||
      config_.add_bp + config_.cancel_bp + config_.marketable_bp > 10'000 ||
      config_.target_live == 0)
    throw std::invalid_argument("GeneratorConfig: inconsistent parameters");

  std::unordered_set<std::uint32_t> seen;
  for (auto &spec : instruments) {
    if (!spec.engine || !spec.engine->has(spec.instrument) || spec.reference_tick <= 0 ||
        !seen.insert(spec.instrument).second)
      throw std::invalid_argument("GeneratorInstrument: missing venue, bad tick or duplicate ID");
    const bool known_group = std::any_of(common_.begin(), common_.end(), [&](const auto &c) {
      return c.first == spec.factor_group;
    });
    if (!known_group)
      common_.emplace_back(spec.factor_group,
                           Rng(config_.seed, config_.stream, kCommonStream | spec.factor_group));
    states_.push_back(State{spec,
                            spec.anchor,
                            Rng(config_.seed, config_.stream, kIdioStream | spec.instrument),
                            Rng(config_.seed, config_.stream, kDrawStream | spec.instrument),
                            {}});
  }
  for (auto &s : states_)
    if (!s.spec.legs.empty()) {
      s.factor = 0;
      for (const Leg &leg : s.spec.legs) {
        const State &l = state(leg.instrument); // throws if not generated
        if (!l.spec.legs.empty())
          throw std::invalid_argument("GeneratorInstrument: leg must be an outright");
        s.factor += leg.ratio * l.factor;
      }
    }
}

BackgroundGenerator::State &BackgroundGenerator::state(std::uint32_t instrument) {
  for (auto &s : states_)
    if (s.spec.instrument == instrument)
      return s;
  throw std::invalid_argument("BackgroundGenerator: unknown instrument");
}
const BackgroundGenerator::State &BackgroundGenerator::state(std::uint32_t instrument) const {
  return const_cast<BackgroundGenerator *>(this)->state(instrument);
}

Price BackgroundGenerator::factor(std::uint32_t instrument) const {
  return state(instrument).factor;
}
std::size_t BackgroundGenerator::live_orders(std::uint32_t instrument) const {
  return state(instrument).live.size();
}

std::int64_t BackgroundGenerator::shock(Rng &rng) {
  const auto u = rng.below(10'000);
  if (u < config_.shock_down_bp)
    return -1;
  if (u < config_.shock_down_bp + config_.shock_up_bp)
    return 1;
  return 0;
}

Qty BackgroundGenerator::draw_qty(State &s) {
  const auto lots = config_.min_lots + s.draws.below(config_.max_lots - config_.min_lots + 1);
  return static_cast<Qty>(lots) * s.spec.engine->book(s.spec.instrument).rules().lot_step;
}

Price BackgroundGenerator::draw_ticks(State &s) {
  return static_cast<Price>(config_.min_ticks +
                            s.draws.below(config_.max_ticks - config_.min_ticks + 1));
}

void BackgroundGenerator::emit(const GeneratorAction &a) const {
  if (sink_)
    sink_(a);
}

void BackgroundGenerator::check_capacity() const {
  std::size_t resting = 0;
  std::unordered_set<const SegmentEngine *> counted;
  for (const auto &s : states_)
    if (counted.insert(s.spec.engine).second)
      for (const auto id : s.spec.engine->instruments())
        resting += s.spec.engine->book(id).resting_orders();
  if (resting >= config_.max_resting)
    throw GeneratorCapacityError(
        "resting order capacity reached; failing run instead of deleting liquidity");
}

// Fills and client-side matching remove background orders without telling us; drop them here.
void BackgroundGenerator::prune(State &s) {
  std::erase_if(
      s.live, [&](OrderHandle h) { return !s.spec.engine->book(s.spec.instrument).remaining(h); });
}

// A price stepped across a tick band goes on the grid of the band it lands in, rounded `up` or
// down. Instruments with one tick are left alone.
Price BackgroundGenerator::on_band_grid(const State &s, Price price, bool up) const {
  const auto &rules = s.spec.engine->book(s.spec.instrument).rules();
  if (rules.bands.empty())
    return price;
  const Price tick = rules.tick_at(price);
  return floor_div(price + (up ? tick - 1 : 0), tick) * tick;
}

void BackgroundGenerator::add_passive(State &s, Side side, Price price, SimTime now) {
  price = on_band_grid(s, price, side == Side::Sell); // away from the market: stays passive
  check_capacity();
  const Qty qty = draw_qty(s);
  const auto r =
      s.spec.engine->submit(s.spec.instrument, {config_.owner, side, price, qty, Tif::Day});
  if (r.rested > 0)
    s.live.push_back(r.handle);
  emit({now, s.spec.instrument, GeneratorAction::Kind::Add, side, price, qty, r.handle, r.filled});
}

// Passive means it must not cross: stay one tick off the best executable price on the other side,
// direct or implied.
void BackgroundGenerator::place_passive(State &s, Side side, Price price, SimTime now) {
  const Price tick = s.spec.engine->book(s.spec.instrument).rules().tick_at(s.factor);
  if (const auto touch = s.spec.engine->best_executable(s.spec.instrument, side))
    price = side == Side::Buy ? std::min(price, *touch - tick) : std::max(price, *touch + tick);
  add_passive(s, side, price, now);
}

void BackgroundGenerator::cancel_random(State &s, SimTime now) {
  if (s.live.empty())
    return;
  const std::size_t i = s.draws.below(s.live.size());
  const OrderHandle h = s.live[i];
  s.live.erase(s.live.begin() + static_cast<std::ptrdiff_t>(i));
  const Qty removed = s.spec.engine->cancel(h).value_or(0); // pruned already, so normally present
  emit({now, s.spec.instrument, GeneratorAction::Kind::Cancel, Side::Buy, 0, 0, h, removed});
}

void BackgroundGenerator::marketable(State &s, SimTime now) {
  const Side side = s.draws.below(2) ? Side::Sell : Side::Buy;
  const Qty qty = draw_qty(s);
  const Price tick = s.spec.engine->book(s.spec.instrument).rules().tick_at(s.factor);
  const Price through = (draw_ticks(s) - 1) * tick;
  const auto touch = s.spec.engine->best_executable(s.spec.instrument, side); // direct or implied
  if (!touch)
    return; // nothing to hit
  const Price price = on_band_grid(s, side == Side::Buy ? *touch + through : *touch - through,
                                   side == Side::Buy); // through the market
  const auto r =
      s.spec.engine->submit(s.spec.instrument, {config_.owner, side, price, qty, Tif::Ioc});
  emit({now, s.spec.instrument, GeneratorAction::Kind::Marketable, side, price, qty, r.handle,
        r.filled});
}

void BackgroundGenerator::initialize(SimTime now) {
  for (auto &s : states_) {
    const Price tick = s.spec.engine->book(s.spec.instrument).rules().tick_at(s.factor);
    const Price mid = snap_to_tick(s.factor, tick);
    for (std::uint32_t level = 1; level <= config_.initial_levels; ++level)
      for (std::uint32_t k = 0; k < config_.orders_per_level; ++k) {
        add_passive(s, Side::Buy, mid - static_cast<Price>(level) * tick, now);
        add_passive(s, Side::Sell, mid + static_cast<Price>(level) * tick, now);
      }
  }
}

void BackgroundGenerator::step(SimTime now) {
  for (auto &[group, rng] : common_) {
    const std::int64_t common = shock(rng);
    for (auto &s : states_) {
      if (s.spec.factor_group != group || !s.spec.legs.empty())
        continue;
      s.factor += round_half_away(s.spec.anchor - s.factor, config_.reversion_divisor) +
                  (common + shock(s.idio)) * s.spec.reference_tick;
    }
  }

  for (auto &s : states_)
    if (!s.spec.legs.empty()) {
      s.factor = 0;
      for (const Leg &leg : s.spec.legs)
        s.factor += leg.ratio * state(leg.instrument).factor;
    }

  for (auto &s : states_) {
    prune(s);
    while (!s.additions.empty() && s.additions.front().due <= now) {
      const auto a = s.additions.front();
      s.additions.pop_front();
      place_passive(s, a.side, a.price, now);
    }
    const auto u = s.draws.below(10'000);
    if (u < config_.add_bp) {
      if (s.live.size() + s.additions.size() >= config_.target_live)
        cancel_random(s, now); // cancel-then-replace
      const Side side = s.draws.below(2) ? Side::Sell : Side::Buy;
      const Price tick = s.spec.engine->book(s.spec.instrument).rules().tick_at(s.factor);
      const Price away = draw_ticks(s) * tick;
      const Price mid = snap_to_tick(s.factor, tick);
      const Price price = side == Side::Buy ? mid - away : mid + away;
      if (config_.add_latency_ms == 0)
        place_passive(s, side, price, now);
      else
        s.additions.push_back({now + config_.add_latency_ms * SimTime{1'000'000}, side, price});
    } else if (u < config_.add_bp + config_.cancel_bp) {
      cancel_random(s, now);
    } else if (u < config_.add_bp + config_.cancel_bp + config_.marketable_bp) {
      marketable(s, now);
    }
  }
}

} // namespace marketlab
