// Deterministic LAB implied matching with indivisible bundles and staged ownership.
// V2 calendar constructions preserve joint source economics; SP OUT tick rounding
// improves the source spread price rather than inventing off-grid outright prints.
#include "marketlab/segment_engine.hpp"

#include <algorithm>
#include <map>
#include <numeric>
#include <set>
#include <stdexcept>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace marketlab {

namespace {
using atlas::Rational;

// Propagate checked financial arithmetic before installing a prospective transaction.
template <class T> T exact(atlas::Result<T> r) {
  if (!r)
    throw std::overflow_error("implied price arithmetic out of range");
  return r.value();
}
// Require exactly representable resource coefficients before compiling a recipe.
Rational ratio(std::int64_t n, std::int64_t d = 1) { return exact(Rational::make(n, d)); }
// Select the passive book side corresponding to an aggressor direction.
Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }
// Map aggressor side to the signed resource/exposure convention.
int direction(Side s) { return s == Side::Buy ? 1 : -1; }
// Better for the aggressor: lower when buying, higher when selling.
bool better(Price a, Price b, Side aggressor) { return aggressor == Side::Buy ? a < b : a > b; }
// Compare price limits with the correct aggressor-side inequality.
bool crosses(Price p, Price limit, Side aggressor) {
  return aggressor == Side::Buy ? p <= limit : p >= limit;
}

struct PendingPrint {
  std::size_t slot;
  TradePrint print;
};
// Retain one conserved source/target public trade contribution per matched execution.
void add_print(std::vector<PendingPrint> &prints, std::size_t slot, Side aggressor, Price price,
               Qty qty, std::uint32_t orders) {
  // One print per book and price within the event, like OrderBook::submit.
  for (auto &p : prints)
    if (p.slot == slot && p.print.aggressor == aggressor && p.print.price == price) {
      p.print.qty += qty;
      p.print.orders += orders;
      return;
    }
  prints.push_back({slot, TradePrint{aggressor, price, qty, orders}});
}

// Round an implied quote conservatively using mathematical floor/ceil for signed prices. With
// tick bands the exact quote's own band decides the grid; a buy may land on the band's upper
// bound, which the next band's grid also holds.
Price round_outward(std::int64_t sum, std::int64_t denominator, const InstrumentRules &rules,
                    Side aggressor) {
  Price tick = rules.tick;
  for (const TickBand &b : rules.bands) {
    tick = b.step;
    if (sum < exact(atlas::checked_mul(b.upper, denominator)))
      break;
  }
  const std::int64_t step = exact(atlas::checked_mul(denominator, tick));
  return exact(aggressor == Side::Buy ? atlas::ceil_div(sum, step) : atlas::floor_div(sum, step)) *
         tick;
}

// Routes that consume the same books in the same proportions are the same route.
using Shape = std::vector<std::tuple<std::size_t, int, Qty>>;
// Normalize recipe resource/quantity identity for deterministic duplicate exclusion.
Shape shape(const Recipe &r) {
  Shape out;
  for (const auto &s : r.sources)
    out.emplace_back(s.slot, s.sign, s.quantity);
  return out;
}
} // namespace

SegmentEngine::SegmentEngine(std::vector<EngineInstrument> instruments, unsigned depth,
                             bool reverse_ties)
    : reverse_ties_(reverse_ties) {
  if (instruments.size() >= (1u << 16) - 1 || depth > 2)
    throw std::invalid_argument("SegmentEngine: too many instruments or unsupported depth");
  std::unordered_set<std::uint32_t> ids;
  std::vector<std::size_t> outrights;
  for (std::size_t k = 0; k < instruments.size(); ++k) {
    if (!ids.insert(instruments[k].id).second)
      throw std::invalid_argument("SegmentEngine: duplicate instrument ID");
    if (instruments[k].legs.empty())
      outrights.push_back(k);
  }
  slots_.reserve(instruments.size());
  for (std::size_t k = 0; k < instruments.size(); ++k) {
    auto &i = instruments[k];
    std::vector<std::int64_t> v(outrights.size(), 0);
    if (i.legs.empty())
      v[static_cast<std::size_t>(std::find(outrights.begin(), outrights.end(), k) -
                                 outrights.begin())] = 1;
    if (i.weights.empty())
      for (const Leg &leg : i.legs)
        i.weights.push_back(leg.ratio);
    if (i.weights.size() != i.legs.size() || i.divisor <= 0 || i.unit <= 0)
      throw std::invalid_argument("SegmentEngine: quote weights do not match the legs");
    for (std::size_t n = 0; n < i.legs.size(); ++n) {
      const auto it = std::find_if(outrights.begin(), outrights.end(), [&](std::size_t o) {
        return instruments[o].id == i.legs[n].instrument;
      });
      const auto x = static_cast<std::size_t>(it - outrights.begin());
      // A weight against its leg's direction would make a better leg price a worse strategy quote.
      if (it == outrights.end() || i.legs[n].ratio == 0 || v[x] != 0 ||
          (i.weights[n] > 0) != (i.legs[n].ratio > 0) || i.weights[n] == 0)
        throw std::invalid_argument("SegmentEngine: leg must be a distinct outright on this "
                                    "segment with a ratio and a weight of the same sign");
      v[x] = i.legs[n].ratio;
    }
    slots_.push_back(
        Slot{i, std::move(v), OrderBook(i.rules, k + 1, i.allocation), {}, TradingState::open});
  }
  if (depth >= 1)
    compile_depth_one();
  if (depth == 2)
    compile_depth_two();
  std::size_t total = 0;
  for (std::size_t t = 0; t < slots_.size(); ++t) {
    check_and_order(t, outrights);
    if (reverse_ties)
      std::reverse(slots_[t].recipes.begin(), slots_[t].recipes.end());
    total += slots_[t].recipes.size();
  }
  if (total > kMaxRecipes)
    throw EngineCapacityError("SIMULATOR_CAPACITY_EXCEEDED: " + std::to_string(total) +
                              " native recipes");
}

// Compile the complete admitted first-depth recipe universe without search truncation.
void SegmentEngine::compile_depth_one() {
  for (std::size_t s = 0; s < slots_.size(); ++s) {
    const EngineInstrument &spec = slots_[s].spec;
    if (spec.legs.empty())
      continue;
    std::vector<Recipe::Source> legs;
    std::int64_t common = 1;
    for (const Leg &leg : spec.legs)
      common = std::lcm(common, std::abs(static_cast<std::int64_t>(leg.ratio)));
    for (std::size_t n = 0; n < spec.legs.size(); ++n) {
      const std::int64_t r = spec.legs[n].ratio;
      legs.push_back({slot_of(spec.legs[n].instrument), r > 0 ? 1 : -1, std::abs(r),
                      spec.weights[n] * (common / std::abs(r)) *
                          slots_[slot_of(spec.legs[n].instrument)].spec.unit});
    }
    if (spec.implied_in) { // quote = sum(weight * average leg price) / divisor
      Recipe in;
      in.sources = legs;
      in.gate = spec.gated ? s : Recipe::kNoGate;
      in.denominator = spec.divisor * common * spec.unit;
      slots_[s].recipes.push_back(std::move(in));
    }
    if (!spec.implied_out)
      continue;
    // Cash per strategy lot = value * quote, when every weight is the same share of its ratio.
    const std::int64_t value = spec.divisor * spec.legs[0].ratio / spec.weights[0];
    for (std::size_t n = 0; n < spec.legs.size(); ++n)
      if (value * spec.weights[n] != static_cast<std::int64_t>(spec.divisor) * spec.legs[n].ratio)
        throw std::invalid_argument(
            "SegmentEngine: implied OUT needs a quote proportional to cash");
    for (std::size_t n = 0; n < legs.size(); ++n) {
      Recipe out;
      const int side = legs[n].sign;
      out.gate = spec.gated ? s : Recipe::kNoGate;
      out.quantum = legs[n].quantity;
      out.denominator = legs[n].quantity * slots_[legs[n].slot].spec.unit;
      out.sources.push_back({s, side, 1, side * value * spec.unit});
      for (std::size_t m = 0; m < legs.size(); ++m)
        if (m != n)
          out.sources.push_back(
              {legs[m].slot, -side * legs[m].sign, legs[m].quantity,
               static_cast<std::int64_t>(-side) * legs[m].sign * slots_[legs[m].slot].spec.unit});
      slots_[legs[n].slot].recipes.push_back(std::move(out));
    }
  }
}

// Replace any non-empty choice of a depth-1 recipe's sources by those sources' own depth-1 recipes.
void SegmentEngine::compile_depth_two() {
  std::vector<std::vector<Recipe>> base;
  for (const auto &s : slots_)
    base.push_back(s.recipes);
  std::size_t examined = 0, kept = 0;
  for (std::size_t t = 0; t < slots_.size(); ++t) {
    std::vector<Shape> known;
    for (const auto &r : base[t]) {
      auto sorted = r;
      std::sort(sorted.sources.begin(), sorted.sources.end(),
                [](const auto &a, const auto &b) { return a.slot < b.slot; });
      known.push_back(shape(sorted));
    }
    std::set<Shape> seen(known.begin(), known.end());
    for (const auto &r : base[t]) {
      if (r.gate != Recipe::kNoGate)
        continue;                                           // no recursive implied option inputs
      std::vector<std::size_t> choice(r.sources.size(), 0); // 0 = direct, else 1 + recipe index
      for (;;) {
        std::size_t digit = 0;
        while (digit < choice.size() && ++choice[digit] > base[r.sources[digit].slot].size())
          choice[digit++] = 0;
        if (digit == choice.size())
          break;
        if (++examined > 1'000'000)
          throw EngineCapacityError("SIMULATOR_CAPACITY_EXCEEDED: depth-2 recipe combinations");

        std::int64_t scale = 1; // bundles of `r`, so every replaced source is a whole sub-bundle
        for (std::size_t j = 0; j < choice.size(); ++j)
          if (choice[j] != 0) {
            const Qty q = base[r.sources[j].slot][choice[j] - 1].quantum;
            scale = std::lcm(scale, q / std::gcd(q, r.sources[j].quantity));
          }
        struct Use {
          int sign;
          Qty quantity;
          Rational weight; // sum over lots of the lot price's coefficient in the target quote
        };
        std::map<std::size_t, Use> uses;
        std::vector<std::vector<std::pair<std::size_t, Rational>>> priced(choice.size());
        bool legal = true;
        const auto use = [&](std::size_t slot, int sign, Qty quantity, Rational weight) {
          const auto [it, added] = uses.try_emplace(slot, Use{sign, 0, {}});
          if (slot == t || it->second.sign != sign) {
            legal = false;
            return;
          }
          it->second.quantity += quantity;
          it->second.weight = exact(atlas::add(it->second.weight, weight));
        };
        for (std::size_t j = 0; j < choice.size() && legal; ++j) {
          const auto &src = r.sources[j];
          // Weight of source j's average price in the target quote.
          const Rational weight =
              ratio(exact(atlas::checked_mul(src.coefficient, src.quantity)), r.denominator);
          if (choice[j] == 0) {
            use(src.slot, src.sign, scale * src.quantity, weight);
            priced[j].emplace_back(src.slot, ratio(1));
            continue;
          }
          const Recipe &sub = base[src.slot][choice[j] - 1];
          if (sub.gate != Recipe::kNoGate) {
            legal = false;
            break;
          }
          const Qty bundles = scale * src.quantity / sub.quantum;
          for (const auto &leaf : sub.sources) {
            const Rational share =
                ratio(exact(atlas::checked_mul(leaf.coefficient, leaf.quantity)), sub.denominator);
            use(leaf.slot, src.sign * leaf.sign, bundles * leaf.quantity,
                exact(atlas::multiply(weight, share)));
            priced[j].emplace_back(leaf.slot, share);
          }
        }
        if (!legal)
          continue;

        Recipe out;
        out.depth = 2;
        out.quantum = scale * r.quantum;
        std::vector<Rational> per_lot;
        for (const auto &[slot, u] : uses) {
          per_lot.push_back(exact(atlas::divide(u.weight, ratio(u.quantity))));
          out.denominator = std::lcm(out.denominator, per_lot.back().denominator());
        }
        std::map<std::size_t, std::size_t> index;
        for (const auto &[slot, u] : uses) {
          const Rational c = per_lot[out.sources.size()];
          index[slot] = out.sources.size();
          out.sources.push_back(
              {slot, u.sign, u.quantity,
               exact(atlas::checked_mul(c.numerator(), out.denominator / c.denominator()))});
        }
        if (!slots_[t].spec.legs.empty())
          for (std::size_t j = 0; j < choice.size(); ++j) {
            Recipe::Part part{
                r.sources[j].slot, r.sources[j].sign, scale * r.sources[j].quantity, {}};
            for (const auto &[slot, share] : priced[j])
              part.price.push_back({index.at(slot), share});
            out.parts.push_back(std::move(part));
          }
        if (seen.insert(shape(out)).second) {
          slots_[t].recipes.push_back(std::move(out));
          if (++kept > kMaxRecipes)
            throw EngineCapacityError("SIMULATOR_CAPACITY_EXCEEDED: native recipes");
        }
      }
    }
  }
}

// Prove every recipe's exposure identity and put the recipes in comparator order.
void SegmentEngine::check_and_order(std::size_t target, const std::vector<std::size_t> &outrights) {
  auto &recipes = slots_[target].recipes;
  using Key = std::tuple<bool, std::uint32_t, std::size_t, std::ptrdiff_t, std::size_t, std::size_t,
                         unsigned, Shape>;
  std::vector<std::pair<Key, Recipe>> keyed;
  for (auto &r : recipes) {
    std::sort(r.sources.begin(), r.sources.end(),
              [](const auto &a, const auto &b) { return a.slot < b.slot; });
    std::vector<std::int64_t> sum(outrights.size(), 0);
    bool strategy = false;
    std::uint32_t rank = 0;
    std::size_t first = outrights.size(), last = 0, lowest = slots_.size();
    for (const auto &s : r.sources) {
      const Slot &source = slots_[s.slot];
      for (std::size_t x = 0; x < sum.size(); ++x)
        if (source.exposure[x] != 0) {
          sum[x] += s.sign * s.quantity * source.exposure[x];
          first = std::min(first, x);
          last = std::max(last, x);
        }
      if (!source.spec.legs.empty()) {
        rank = strategy ? std::min(rank, source.spec.rank) : source.spec.rank;
        strategy = true;
        lowest = std::min(lowest, s.slot);
      }
    }
    for (std::size_t x = 0; x < sum.size(); ++x)
      if (sum[x] != r.quantum * slots_[target].exposure[x])
        throw std::logic_error("SegmentEngine: recipe breaks the exposure identity");
    Key key{strategy, rank,   first,   -static_cast<std::ptrdiff_t>(r.sources.size()),
            last,     lowest, r.depth, shape(r)};
    keyed.emplace_back(std::move(key), std::move(r));
  }
  std::sort(keyed.begin(), keyed.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  recipes.clear();
  for (auto &k : keyed)
    recipes.push_back(std::move(k.second));
}

// Resolve one selected book owner or reject an unsupported instrument.
std::size_t SegmentEngine::slot_of(std::uint32_t instrument) const {
  for (std::size_t k = 0; k < slots_.size(); ++k)
    if (slots_[k].spec.id == instrument)
      return k;
  throw std::invalid_argument("SegmentEngine: instrument not on segment");
}

// Test selected book ownership without silently constructing an unsupported market.
bool SegmentEngine::has(std::uint32_t instrument) const {
  return std::any_of(slots_.begin(), slots_.end(),
                     [&](const Slot &s) { return s.spec.id == instrument; });
}
// Resolve a selected book whose stable address is retained by publishers.
OrderBook &SegmentEngine::book(std::uint32_t instrument) {
  return slots_[slot_of(instrument)].book;
}
// Resolve a selected book whose stable address is retained by publishers.
const OrderBook &SegmentEngine::book(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].book;
}
// Read the immutable ordered resource recipes compiled for this target.
const std::vector<Recipe> &SegmentEngine::recipes(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].recipes;
}
// Read the immutable flattened leaf exposure used to prove source conservation.
const std::vector<std::int64_t> &SegmentEngine::exposure(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].exposure;
}
// Read the current normalized trading permission for this selected instrument.
TradingState SegmentEngine::state(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].state;
}
// Apply a normalized state transition and perform the declared reopen uncrossing.
void SegmentEngine::set_state(std::uint32_t instrument, TradingState state) {
  const std::size_t t = slot_of(instrument);
  const TradingState before = std::exchange(slots_[t].state, state);
  if (state != TradingState::open || before == TradingState::open)
    return;
  uncross(t);
  for (std::size_t s = 0; s < slots_.size(); ++s)
    for (const Leg &leg : slots_[s].spec.legs)
      if (leg.instrument == instrument)
        uncross(s);
}
bool SegmentEngine::gated(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].spec.gated;
}
bool SegmentEngine::active(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].active;
}
void SegmentEngine::set_active(std::uint32_t instrument, bool active) {
  const std::size_t t = slot_of(instrument);
  if (!slots_[t].spec.gated)
    throw std::invalid_argument("SegmentEngine: instrument has no activation");
  if (std::exchange(slots_[t].active, active) || !active)
    return;
  uncross(t);
  for (const Leg &leg : slots_[t].spec.legs)
    uncross(slot_of(leg.instrument));
}
// Return the selected instrument IDs in deterministic owner order.
std::vector<std::uint32_t> SegmentEngine::instruments() const {
  std::vector<std::uint32_t> out;
  for (const auto &s : slots_)
    out.push_back(s.spec.id);
  return out;
}

// Evaluate exact selected source prices with legal conservative target rounding.
template <class Take>
bool SegmentEngine::price_bundle(const Slot &target, const Recipe &recipe, Side aggressor,
                                 Take &&take, Bundle &out) const {
  if (recipe.gate != Recipe::kNoGate && !slots_[recipe.gate].active)
    return false;
  out.quantum = recipe.quantum;
  out.fx_link.reset();
  if (recipe.fx)
    return fx_bundle(target, recipe, aggressor, take, out);
  out.slices.resize(recipe.sources.size());
  out.repeat = std::numeric_limits<Qty>::max();
  std::int64_t sum = 0;
  for (std::size_t j = 0; j < recipe.sources.size(); ++j) {
    const auto &s = recipe.sources[j];
    if (slots_[s.slot].state != TradingState::open)
      return false;
    const Side resting = direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy;
    auto &slices = out.slices[j];
    slices.clear();
    const Qty best = take(s.slot, resting, s.quantity, slices);
    if (best == 0)
      return false;
    out.repeat = std::min(out.repeat, slices.size() == 1 ? best / s.quantity : 1);
    for (const auto &[price, qty] : slices)
      sum = exact(atlas::checked_add(
          sum, exact(atlas::checked_mul(exact(atlas::checked_mul(s.coefficient, price)), qty))));
  }
  out.price = round_outward(sum, recipe.denominator, target.book.rules(), aggressor);
  out.exact = ratio(sum, recipe.denominator);
  return true;
}

// FX triangle: one whole contract of the contract source, and the third book's matching amount.
template <class Take>
bool SegmentEngine::fx_bundle(const Slot &target, const Recipe &recipe, Side aggressor, Take &&take,
                              Bundle &out) const {
  using Role = Recipe::Fx::Role;
  const Recipe::Fx &fx = *recipe.fx;
  Side resting[2];
  for (std::size_t j = 0; j < 2; ++j) {
    const auto &s = recipe.sources[j];
    if (slots_[s.slot].state != TradingState::open)
      return false;
    resting[j] = direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy;
  }
  out.slices.assign(2, {});
  const Qty contracts = take(recipe.sources[0].slot, resting[0], 1, out.slices[0]);
  if (contracts == 0)
    return false;
  const Price first = out.slices[0].front().first; // the future, or the link of a future target
  const Rational one2 = ratio(exact(atlas::checked_mul(fx.one, fx.one)));
  // The OTC rate of a future price, and back.
  const auto otc = [&](const Rational &future) {
    return fx.inverted ? exact(atlas::divide(one2, future)) : future;
  };
  const auto link_slot = recipe.sources[fx.target == Role::spot ? 1 : 0].slot;
  const Price link_tick = slots_[link_slot].book.rules().tick;
  // The link price that makes the triangle exact at `rounded`, if it is a whole link tick.
  const auto improved = [&](const Rational &link) -> std::optional<Price> {
    if (link.denominator() != 1 || link.numerator() % link_tick != 0)
      return std::nullopt;
    return link.numerator();
  };
  try {
    if (fx.target == Role::spot) {
      const Qty links = take(recipe.sources[1].slot, resting[1], 1, out.slices[1]);
      if (links == 0)
        return false;
      const Rational future = otc(ratio(first));
      const Rational rate = exact(atlas::subtract(future, ratio(out.slices[1].front().first)));
      if (!(Rational{} < rate))
        return false;
      out.exact = rate;
      out.price =
          round_outward(rate.numerator(), rate.denominator(), target.book.rules(), aggressor);
      if (out.exact != ratio(out.price))
        if (const auto link = improved(exact(atlas::subtract(future, ratio(out.price))))) {
          out.fx_link = link;
          out.exact = ratio(out.price);
        }
      out.repeat = std::min(contracts, links);
      out.quantum = fx_units(fx, 1, out.exact);
      return out.quantum > 0;
    }
    // The spot leg of one contract: whole contracts at the best level, else one contract swept
    // over several levels, the last one in part.
    const std::size_t spot = recipe.sources[1].slot;
    Slices &slices = out.slices[1];
    const Qty best = take(spot, resting[1], 1, slices);
    if (best == 0)
      return false;
    const Price p = slices.front().first;
    Rational rate = ratio(p); // the exact OTC rate the contract's spot leg trades at
    out.repeat = std::min(contracts, fx_contracts(fx, best, rate));
    if (out.repeat > 0) {
      slices.front().second = fx_units(fx, 1, rate);
    } else {
      out.repeat = 1;
      const std::int64_t whole = exact(atlas::checked_mul(fx.size, fx.one)); // quote notional
      const auto worth = [&](std::size_t levels) {
        std::int64_t sum = 0;
        for (std::size_t n = 0; n < levels; ++n)
          sum = exact(atlas::checked_add(
              sum, exact(atlas::checked_mul(slices[n].first, slices[n].second))));
        return sum;
      };
      for (Qty need = fx.inverted ? best : fx.size;;) {
        slices.clear();
        if (take(spot, resting[1], need, slices) == 0)
          return false;
        if (!fx.inverted || worth(slices.size()) >= whole)
          break;
        need += exact(atlas::ceil_div(whole - worth(slices.size()), slices.back().first));
      }
      if (!fx.inverted) { // a base-sized contract: the average rate
        rate = ratio(worth(slices.size()), fx.size);
      } else { // a quote-sized contract: full levels, then what the rest buys at the last level
        const Price last = slices.back().first;
        const std::int64_t before = worth(slices.size() - 1);
        slices.back().second = exact(atlas::ceil_div(whole - before, last));
        Rational units = ratio(whole - before, last);
        for (std::size_t n = 0; n + 1 < slices.size(); ++n)
          units = exact(atlas::add(units, ratio(slices[n].second)));
        rate = exact(atlas::divide(ratio(whole), units));
      }
    }
    if (fx.target == Role::link) {
      out.exact = exact(atlas::subtract(otc(ratio(first)), rate));
      out.price = round_outward(out.exact.numerator(), out.exact.denominator(), target.book.rules(),
                                aggressor);
      return true;
    }
    const Rational future = exact(atlas::add(rate, ratio(first))); // spot + link
    if (!(Rational{} < future))
      return false;
    out.exact = otc(future);
    out.price = round_outward(out.exact.numerator(), out.exact.denominator(), target.book.rules(),
                              aggressor);
    if (out.exact != ratio(out.price) && out.price > 0)
      if (const auto link = improved(exact(atlas::subtract(otc(ratio(out.price)), rate)))) {
        out.fx_link = link;
        out.exact = ratio(out.price);
      }
    return true;
  } catch (const std::overflow_error &) {
    // shortcut: this rate has no 64-bit exact form; the route waits for other prices.
    return false;
  }
}

// Prove a complete legal source bundle exists before any source depletion.
bool SegmentEngine::book_bundle(const Slot &target, const Recipe &recipe, Side aggressor,
                                Bundle &out) const {
  return price_bundle(
      target, recipe, aggressor,
      [&](std::size_t slot, Side resting, Qty need, Slices &slices) {
        return slots_[slot].book.sweep(resting, need, slices, 0, true, slots_[slot].spec.cabinet);
      },
      out);
}

// Option price/time ranking (spec §9.4): an implied aggregate is as old as its latest
// constituent, so it ranks ahead of a direct order that arrived after all of them.
std::uint64_t SegmentEngine::older(const Recipe &recipe, const Bundle &bundle,
                                   Side aggressor) const {
  std::uint64_t latest = 0;
  for (std::size_t j = 0; j < recipe.sources.size(); ++j) {
    const auto &s = recipe.sources[j];
    const Side resting = direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy;
    for (const auto &[price, qty] : bundle.slices[j])
      latest = std::max(latest, slots_[s.slot].book.stamp_through(resting, price, qty));
  }
  return latest;
}

// Inspect the best available recipe price without consuming source resources.
std::optional<SegmentEngine::Quote> SegmentEngine::best_quote(std::size_t target, Side aggressor,
                                                              Qty qty, bool direct) const {
  const Slot &t = slots_[target];
  if (t.state != TradingState::open)
    return std::nullopt;
  std::optional<Quote> best;
  if (const auto own = aggressor == Side::Buy ? t.book.best_ask() : t.book.best_bid();
      own && direct)
    best = Quote{*own, false, 0};
  Bundle b;
  for (std::size_t r = 0; r < t.recipes.size(); ++r)
    if ((t.recipes[r].fx || t.recipes[r].quantum <= qty) &&
        book_bundle(t, t.recipes[r], aggressor, b) && b.quantum <= qty &&
        (!best || better(b.price, best->price, aggressor) ||
         (t.spec.gated && !best->implied && b.price == best->price &&
          older(t.recipes[r], b, aggressor) <
              t.book.stamp_through(opposite(aggressor), b.price, 1))))
      best = Quote{b.price, true, r}; // direct, then earlier, wins other ties
  return best;
}

// Find a complete source-capacity-valid bundle within the admitted search universe.
std::optional<Price> SegmentEngine::best_executable(std::uint32_t instrument, Side aggressor,
                                                    Qty qty) const {
  const auto q = best_quote(slot_of(instrument), aggressor, qty);
  if (!q)
    return std::nullopt;
  return q->price;
}

std::vector<std::pair<Price, Qty>>
SegmentEngine::implied_depth(std::uint32_t instrument, Side aggressor,
                             const std::vector<std::size_t> &recipes, std::size_t levels) const {
  const Slot &t = slots_[slot_of(instrument)];
  if (t.state != TradingState::open)
    return {};
  std::map<std::pair<std::size_t, Side>, Qty> consumed; // lots, best first
  const auto take = [&](std::size_t slot, Side resting, Qty need, Slices &slices) {
    const auto c = consumed.find({slot, resting});
    return slots_[slot].book.sweep(resting, need, slices, c == consumed.end() ? 0 : c->second,
                                   false, slots_[slot].spec.cabinet);
  };
  std::vector<std::pair<Price, Qty>> out;
  Bundle bundle, best;
  for (;;) {
    std::optional<std::size_t> route;
    for (const std::size_t r : recipes)
      if (price_bundle(t, t.recipes.at(r), aggressor, take, bundle) &&
          (!route || better(bundle.price, best.price, aggressor))) {
        route = r;
        std::swap(best, bundle);
      }
    if (!route || ((out.empty() || out.back().first != best.price) && out.size() == levels))
      return out;
    const Recipe &recipe = t.recipes[*route];
    if (out.empty() || out.back().first != best.price)
      out.emplace_back(best.price, 0);
    if (recipe.fx) { // whole contracts, the spot leg in base units
      const bool spot_target = recipe.fx->target == Recipe::Fx::Role::spot;
      for (std::size_t j = 0; j < 2; ++j) {
        const auto &s = recipe.sources[j];
        Qty used = best.repeat;
        if (j == 1 && !spot_target) {
          used = 0;
          if (best.slices[1].size() > 1) // one contract over several spot levels
            for (const auto &slice : best.slices[1])
              used += slice.second;
          else
            used = fx_units(*recipe.fx, best.repeat, ratio(best.slices[1].front().first));
        }
        consumed[{s.slot, direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy}] += used;
      }
      out.back().second +=
          spot_target ? fx_units(*recipe.fx, best.repeat, best.exact) : best.repeat;
      continue;
    }
    for (const auto &s : recipe.sources)
      consumed[{s.slot, direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy}] +=
          s.quantity * best.repeat;
    out.back().second += recipe.quantum * best.repeat;
  }
}

struct SegmentEngine::Transaction {
  EngineResult result;
  std::vector<PendingPrint> prints;
  struct Hit { // one implied execution of a protected maker quote
    unsigned maker;
    std::size_t slot;
    Qty signed_qty; // the maker's position change
  };
  std::vector<Hit> hits;
};

void SegmentEngine::protect(Transaction &tx) {
  std::vector<unsigned> removed;
  for (const auto &hit : tx.hits) {
    Protection &p = protection_[hit.maker];
    ++p.executions;
    p.net += hit.signed_qty;
  }
  for (const auto &hit : tx.hits) {
    const auto p = protection_.find(hit.maker);
    const EngineInstrument &spec = slots_[hit.slot].spec;
    if (p == protection_.end() || (p->second.executions < spec.protection_executions &&
                                   std::abs(p->second.net) < spec.protection_position))
      continue;
    for (Slot &slot : slots_)
      if (slot.spec.protection_executions != 0)
        for (const OrderHandle handle : slot.book.maker_orders(hit.maker))
          slot.book.cancel(handle);
    protection_.erase(p);
    tx.result.protected_makers.push_back(hit.maker);
  }
}

// Apply direct price-level allocation and append conserved native execution facts.
Qty SegmentEngine::execute_direct(std::size_t target, Side aggressor,
                                  const std::vector<Fill> &fills, Transaction &tx) {
  Qty filled = 0;
  for (const Fill &f : fills) {
    filled += f.qty;
    tx.result.executions.push_back(Execution{f.price, f.qty, false, 0, ratio(f.price), {}});
    tx.result.resting_fills.push_back({slots_[target].spec.id, opposite(aggressor), f});
    add_print(tx.prints, target, aggressor, f.price, f.qty, 1);
  }
  return filled;
}

// Deplete one previously proven complete bundle and retain exact source economics.
Qty SegmentEngine::execute(std::size_t target, std::size_t index, Side aggressor, Qty lots,
                           Transaction &tx, bool once) {
  if (slots_[target].recipes[index].fx)
    return execute_fx(target, index, aggressor, lots, tx);
  const Slot &t = slots_[target];
  const Recipe &recipe = t.recipes[index];
  const int d = direction(aggressor);
  const bool strategy = !t.spec.legs.empty();
  Bundle bundle;
  Qty done = 0;
  while (lots - done >= recipe.quantum) {
    if (!book_bundle(t, recipe, aggressor, bundle))
      throw std::logic_error("implied bundle: source capacity changed mid-transaction");
    const Qty bundles = std::min(bundle.repeat, (lots - done) / recipe.quantum);
    Execution e{bundle.price, bundles * recipe.quantum, true, index, bundle.exact, {}};
    e.allocation_policy = recipe.allocation_policy;
    std::optional<std::pair<std::size_t, Price>> improvement;
    if (!strategy && bundle.exact != ratio(bundle.price)) {
      for (std::size_t j = 0; j < recipe.sources.size(); ++j) {
        const auto &source = recipe.sources[j];
        if (!slots_[source.slot].spec.round_out_improvement)
          continue;
        const auto delta = exact(atlas::multiply(
            exact(atlas::subtract(ratio(bundle.price), bundle.exact)), ratio(recipe.denominator)));
        const auto change = exact(atlas::divide(
            delta, ratio(exact(atlas::checked_mul(source.coefficient, source.quantity)))));
        if (change.denominator() != 1)
          throw std::runtime_error("ALLOCATION_PRECISION: SP source improvement");
        improvement = std::pair{j, change.numerator()};
        e.exact = ratio(e.price);
        break;
      }
    }
    std::vector<Rational> average(recipe.sources.size());
    std::uint32_t source_orders = 0;
    for (std::size_t j = 0; j < recipe.sources.size(); ++j) {
      const auto &s = recipe.sources[j];
      const Side resting = d * s.sign > 0 ? Side::Sell : Side::Buy;
      std::int64_t cost = 0;
      for (const auto &[price, per_bundle] : bundle.slices[j]) {
        const Qty want = per_bundle * bundles;
        Qty taken = 0;
        const Price economic_price = improvement && improvement->first == j
                                         ? exact(atlas::checked_add(price, improvement->second))
                                         : price;
        if (economic_price % slots_[s.slot].book.rules().tick != 0)
          throw std::runtime_error("ALLOCATION_PRECISION: source improvement off tick");
        for (Fill f : slots_[s.slot].book.consume(resting, price, want)) {
          f.price = economic_price;
          taken += f.qty;
          ++source_orders;
          if (f.maker != 0 && slots_[s.slot].spec.protection_executions != 0)
            tx.hits.push_back({f.maker, s.slot, resting == Side::Buy ? f.qty : -f.qty});
          tx.result.resting_fills.push_back({slots_[s.slot].spec.id, resting, f});
          add_print(tx.prints, s.slot, opposite(resting), f.price, f.qty, 1);
        }
        if (taken != want)
          throw std::logic_error("implied bundle: source level not fully allocated");
        cost =
            exact(atlas::checked_add(cost, exact(atlas::checked_mul(economic_price, per_bundle))));
        if (strategy && recipe.parts.empty())
          e.legs.push_back({slots_[s.slot].spec.id, d * s.sign * want, ratio(economic_price)});
      }
      average[j] = ratio(cost, s.quantity);
    }
    for (const auto &part : recipe.parts) {
      Rational price = part.constant;
      for (const auto &term : part.price)
        price = exact(
            atlas::add(price, exact(atlas::multiply(term.coefficient, average[term.source]))));
      e.legs.push_back({slots_[part.slot].spec.id, d * part.sign * part.quantity * bundles, price});
    }
    done += e.qty;
    const Price tick = t.book.rules().tick;
    const Rational off = exact(atlas::multiply(exact(atlas::subtract(bundle.exact, ratio(e.price))),
                                               ratio(-d * e.qty, tick)));
    if (!strategy && off.numerator() != 0 && off.denominator() == 1 &&
        std::any_of(recipe.sources.begin(), recipe.sources.end(),
                    [&](const auto &s) { return slots_[s.slot].spec.split; })) {
      // `off` lots fill one tick better than the rounded price, the rest at it.
      for (const auto &[price, lots_at] :
           {std::pair{e.price, e.qty - off.numerator()}, {e.price - d * tick, off.numerator()}}) {
        e.legs.push_back({t.spec.id, d * lots_at, ratio(price)});
        add_print(tx.prints, target, aggressor, price, lots_at, source_orders);
      }
    } else {
      add_print(tx.prints, target, aggressor, e.price, e.qty, source_orders);
    }
    tx.result.executions.push_back(std::move(e));
    if (once)
      break;
  }
  return done;
}

// A base-sized contract is `size` base units. A quote-sized one (inverted pair) buys size / rate.
Qty SegmentEngine::fx_units(const Recipe::Fx &fx, Qty contracts, const Rational &rate) {
  const Qty notional = exact(atlas::checked_mul(contracts, fx.size));
  if (!fx.inverted)
    return notional;
  const __int128 n = static_cast<__int128>(notional) * fx.one * rate.denominator();
  const __int128 units = (n + rate.numerator() - 1) / rate.numerator();
  if (units > std::numeric_limits<Qty>::max())
    throw std::overflow_error("FX units out of range");
  return static_cast<Qty>(units);
}

Qty SegmentEngine::fx_contracts(const Recipe::Fx &fx, Qty units, const Rational &rate) {
  if (!fx.inverted)
    return units / fx.size;
  // ceil(k * x) <= units exactly when k * x <= units
  const __int128 per = static_cast<__int128>(fx.size) * fx.one * rate.denominator();
  return static_cast<Qty>(static_cast<__int128>(units) * rate.numerator() / per);
}

// Trade whole contracts of the triangle route at the prices book_bundle found.
Qty SegmentEngine::execute_fx(std::size_t target, std::size_t index, Side aggressor, Qty lots,
                              Transaction &tx) {
  const Slot &t = slots_[target];
  const Recipe &recipe = t.recipes[index];
  const Recipe::Fx &fx = *recipe.fx;
  const bool spot_target = fx.target == Recipe::Fx::Role::spot;
  Bundle bundle;
  if (!book_bundle(t, recipe, aggressor, bundle))
    throw std::logic_error("FX route: sources changed mid-transaction");
  // Contracts round down, base units round up (spec §9.4).
  const Qty contracts =
      std::min(bundle.repeat, spot_target ? fx_contracts(fx, lots, bundle.exact) : lots);
  if (contracts == 0)
    return 0;
  std::uint32_t orders = 0;
  for (std::size_t j = 0; j < 2; ++j) {
    const auto &s = recipe.sources[j];
    const bool link = j == (spot_target ? 1u : 0u) && fx.target != Recipe::Fx::Role::link;
    auto slices = bundle.slices[j];
    if (j == 1 && !spot_target && slices.size() == 1)
      slices.front().second = fx_units(fx, contracts, ratio(slices.front().first));
    else if (j == 0 || spot_target)
      slices.front().second = contracts; // contracts at the best level
    const Side resting = direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy;
    for (const auto &[price, want] : slices) {
      Qty taken = 0;
      for (Fill f : slots_[s.slot].book.consume(resting, price, want)) {
        if (link && bundle.fx_link)
          f.price = *bundle.fx_link;
        taken += f.qty;
        ++orders;
        tx.result.resting_fills.push_back({slots_[s.slot].spec.id, resting, f});
        add_print(tx.prints, s.slot, opposite(resting), f.price, f.qty, 1);
      }
      if (taken != want)
        throw std::logic_error("FX route: source level not fully allocated");
    }
  }
  const Qty filled = spot_target ? fx_units(fx, contracts, bundle.exact) : contracts;
  Execution e{bundle.price, filled, true, index, bundle.exact, {}};
  e.allocation_policy = recipe.allocation_policy;
  e.fx_contracts = contracts;
  add_print(tx.prints, target, aggressor, e.price, e.qty, orders);
  tx.result.executions.push_back(std::move(e));
  return filled;
}

void SegmentEngine::cancel_residuals(Transaction &tx) {
  for (const RestingFill &f : tx.result.resting_fills) {
    Slot &slot = slots_[slot_of(f.instrument)];
    if (slot.book.renew(f.fill.resting, arrivals_ + 1)) // a refreshed slice is new liquidity
      ++arrivals_;
    if (f.fill.resting_left > 0 && f.fill.resting_left < slot.spec.residual_cancel &&
        slot.book.cancel(f.fill.resting))
      tx.result.residual_cancels.push_back(f.fill.resting);
  }
}

// Allocate a same-price direct/implied pool without double-consuming shared origins.
Qty SegmentEngine::execute_pool(std::size_t target, Side aggressor, Price price, Qty left,
                                Transaction &tx) {
  Slot &t = slots_[target];
  const Side resting = opposite(aggressor);
  std::vector<AllocOrder> pool = t.book.displayed_orders(resting, price);

  std::map<std::pair<std::size_t, Side>, Qty> reserved;
  const auto take = [&](std::size_t slot, Side side, Qty need, Slices &slices) {
    const auto r = reserved.find({slot, side});
    return slots_[slot].book.sweep(side, need, slices, r == reserved.end() ? 0 : r->second, true,
                                   slots_[slot].spec.cabinet);
  };
  std::vector<std::size_t> routes;
  Bundle bundle;
  for (std::size_t r = 0; r < t.recipes.size(); ++r) {
    const Recipe &recipe = t.recipes[r];
    if (recipe.quantum > left)
      continue;
    Qty size = 0; // the whole capacity at this price, which is what pro-rata shares
    while (price_bundle(t, recipe, aggressor, take, bundle) && bundle.price == price) {
      size += bundle.repeat * recipe.quantum;
      for (const auto &s : recipe.sources)
        reserved[{s.slot, direction(aggressor) * s.sign > 0 ? Side::Sell : Side::Buy}] +=
            s.quantity * bundle.repeat;
    }
    if (size > 0) {
      pool.push_back({~static_cast<AllocHandle>(routes.size()), size, false, 0, 0, recipe.quantum});
      routes.push_back(r);
    }
  }

  std::vector<Allocation> orders;
  std::vector<Qty> implied(routes.size(), 0);
  for (const Allocation &a : allocate(pool, left, t.book.allocation(), t.book.rules().lot_step)) {
    const auto route = static_cast<std::size_t>(~a.handle);
    if (route < routes.size())
      implied[route] += a.qty;
    else
      orders.push_back(a);
  }
  Qty filled = 0;
  if (!orders.empty())
    filled += execute_direct(target, aggressor, t.book.apply(resting, price, orders), tx);
  for (std::size_t k = 0; k < routes.size(); ++k)
    filled += execute(target, routes[k], aggressor, implied[k], tx);
  if (filled == 0)
    throw std::logic_error("pooled level: no progress");
  return filled;
}

// Resolve crossed resting interest through the declared reopen policy.
void SegmentEngine::uncross(std::size_t target) {
  Slot &t = slots_[target];
  if (t.state != TradingState::open)
    return;
  Transaction tx;
  for (const Side side : {Side::Buy, Side::Sell})
    for (bool traded = true; traded;) {
      traded = false;
      const auto price = side == Side::Buy ? t.book.best_bid() : t.book.best_ask();
      if (!price)
        break;
      for (const AllocOrder &o : t.book.displayed_orders(side, *price)) {
        const auto q = best_quote(target, side, o.qty, false);
        if (!q || !crosses(q->price, *price, side))
          continue; // a smaller order may be unable to take an indivisible bundle
        const Qty filled = execute(target, q->recipe, side, o.qty, tx, true);
        const Allocation own{o.handle, filled, AllocStage::Fifo};
        t.book.apply(side, *price, {&own, 1});
        traded = true;
        break;
      }
    }
  protect(tx);
  cancel_residuals(tx);
  for (const auto &p : tx.prints)
    slots_[p.slot].book.print_trade(p.print);
}

// Apply one validated aggressor with complete source conservation and IOC semantics.
EngineResult SegmentEngine::submit(std::uint32_t instrument, const OrderRequest &r) {
  if (before_commit) {
    auto staged = stage_submit(instrument, r);
    before_commit(instrument, r, staged.second);
    install(std::move(*staged.first));
    return std::move(staged.second);
  }
  const std::size_t t = slot_of(instrument);
  const auto &policy = slots_[t].spec;
  if (r.maker && policy.enforce_makers &&
      (r.maker > policy.allocation.lmm_bp.size() ||
       std::find(policy.lmm_ids.begin(), policy.lmm_ids.end(), r.maker) == policy.lmm_ids.end()))
    throw std::runtime_error("MATCHING_POLICY: unknown or inapplicable LMM identity");
  Slot &target = slots_[t];
  Transaction tx;
  EngineResult &result = tx.result;
  result.reject =
      target.state == TradingState::open ? target.book.validate(r) : RejectReason::NotOpen;
  if (!result.accepted())
    return std::move(tx.result);
  result.handle = target.book.allocate_handle();

  Qty left = r.qty;
  while (left > 0) {
    const auto q = best_quote(t, r.side, left);
    if (!q || !crosses(q->price, r.price, r.side))
      break;
    if (!target.book.allocation().direct_first)
      left -= execute_pool(t, r.side, q->price, left, tx);
    else if (q->implied)
      left -= execute(t, q->recipe, r.side, left, tx, true);
    else
      left -= execute_direct(t, r.side, target.book.consume(opposite(r.side), q->price, left), tx);
  }

  result.filled = r.qty - left;
  if (left > 0) {
    if (r.tif == Tif::Ioc || left < policy.residual_cancel) {
      result.cancelled = left;
    } else {
      target.book.rest(result.handle, r.owner, r.side, r.price, left, r.display, r.maker,
                       ++arrivals_);
      result.rested = left;
    }
  }
  protect(tx);
  cancel_residuals(tx);
  for (const auto &p : tx.prints)
    slots_[p.slot].book.print_trade(p.print);
  return std::move(tx.result);
}

// Remove a live resting remainder; filled/terminal lost races remain no-ops.
std::optional<Qty> SegmentEngine::cancel(OrderHandle handle) {
  const std::uint64_t prefix = handle >> 48;
  if (prefix == 0 || prefix > slots_.size())
    return std::nullopt;
  return slots_[prefix - 1].book.cancel(handle);
}

} // namespace marketlab

namespace marketlab {
// Stage a prospective execution with independent node/index ownership and identical priority state.
std::pair<std::unique_ptr<SegmentEngine>, EngineResult>
SegmentEngine::stage_submit(std::uint32_t instrument, const OrderRequest &request) const {
  auto staged = std::unique_ptr<SegmentEngine>(new SegmentEngine(CloneTag{}, *this));
  auto result = staged->submit(instrument, request);
  return {std::move(staged), std::move(result)};
}
// Commit only between owner events; book addresses remain stable for publication callbacks.
// Count displayed and hidden orders once by handle, across every owned book.
std::size_t SegmentEngine::resting_orders() const {
  std::size_t count = 0;
  for (const auto &slot : slots_)
    count += slot.book.resting_orders();
  return count;
}

// Install validated prospective book state while preserving publisher object addresses.
void SegmentEngine::install(SegmentEngine &&staged) {
  if (admit_resting)
    admit_resting(staged.resting_orders());
  if (slots_.size() != staged.slots_.size())
    throw std::logic_error("staged universe mismatch");
  for (std::size_t n = 0; n < slots_.size(); ++n)
    if (slots_[n].spec.id != staged.slots_[n].spec.id)
      throw std::logic_error("staged instrument mismatch");
  for (std::size_t n = 0; n < slots_.size(); ++n) {
    slots_[n].book = std::move(staged.slots_[n].book);
    slots_[n].state = staged.slots_[n].state;
  }
  protection_ = std::move(staged.protection_);
  arrivals_ = staged.arrivals_;
}
void SegmentEngine::add_fx_route(std::uint32_t target, std::uint32_t future, std::uint32_t spot,
                                 std::uint32_t link, const Recipe::Fx &fx,
                                 std::uint32_t allocation_policy) {
  using Role = Recipe::Fx::Role;
  const auto f = slot_of(future), s = slot_of(spot), l = slot_of(link);
  const auto t = slot_of(target);
  if (f == s || f == l || s == l ||
      t != (fx.target == Role::future ? f
            : fx.target == Role::spot ? s
                                      : l) ||
      !slots_[f].spec.legs.empty() || !slots_[s].spec.legs.empty() ||
      !slots_[l].spec.legs.empty() || !slots_[t].book.allocation().direct_first || fx.one <= 0 ||
      fx.size <= 0)
    throw std::invalid_argument("FX route needs three direct-first outright books");
  // Buying the OTC rate buys a plain future and sells an inverted one.
  const int otc = fx.inverted ? -1 : 1;
  Recipe recipe;
  switch (fx.target) {
  case Role::future: // buying it buys (or, inverted, sells) spot + link
    recipe.sources = {{l, otc, 1, 1}, {s, otc, 1, 1}};
    break;
  case Role::spot: // future - link
    recipe.sources = {{f, otc, 1, 1}, {l, -1, 1, 1}};
    break;
  case Role::link: // future - spot
    recipe.sources = {{f, otc, 1, 1}, {s, -1, 1, 1}};
    break;
  }
  recipe.allocation_policy = allocation_policy;
  recipe.fx = fx;
  slots_[t].recipes.push_back(std::move(recipe));
}
// Jointly reconstruct all three leaf prices from one frozen front and both source calendars.
void SegmentEngine::add_calendar_recipe(std::uint32_t target, std::uint32_t first,
                                        std::uint32_t second, Price frozen_front,
                                        std::uint32_t allocation_policy) {
  const auto t = slot_of(target), a = slot_of(first), b = slot_of(second);
  const auto &spec = slots_[t].spec;
  if (spec.legs.size() != 3 || spec.legs[0].ratio != 1 || spec.legs[1].ratio != -2 ||
      spec.legs[2].ratio != 1)
    throw std::invalid_argument("BF_FROM_CALENDARS requires [1,-2,1] leaves");
  Recipe recipe;
  // Sources in slot order, as check_and_order leaves them, so the price terms below keep
  // pointing at the right calendar.
  const std::size_t at_a = a < b ? 0 : 1, at_b = 1 - at_a;
  recipe.sources.resize(2);
  recipe.sources[at_a] = {a, 1, 1, slots_[a].spec.unit};
  recipe.sources[at_b] = {b, -1, 1, -slots_[b].spec.unit};
  recipe.denominator = spec.unit;
  recipe.allocation_policy = allocation_policy;
  const auto front = slot_of(spec.legs.front().instrument);
  for (std::size_t n = 0; n < spec.legs.size(); ++n) {
    const auto leaf = slot_of(spec.legs[n].instrument);
    Recipe::Part part{leaf, spec.legs[n].ratio > 0 ? 1 : -1, std::abs(spec.legs[n].ratio), {}};
    part.constant = exact(atlas::multiply(ratio(frozen_front),
                                          ratio(slots_[front].spec.unit, slots_[leaf].spec.unit)));
    if (n >= 1)
      part.price.push_back({at_a, ratio(-slots_[a].spec.unit, slots_[leaf].spec.unit)});
    if (n >= 2)
      part.price.push_back({at_b, ratio(-slots_[b].spec.unit, slots_[leaf].spec.unit)});
    recipe.parts.push_back(std::move(part));
  }
  std::size_t total = 1;
  for (const auto &slot : slots_)
    total += slot.recipes.size();
  if (total > kMaxRecipes)
    throw EngineCapacityError("SIMULATOR_CAPACITY_EXCEEDED: " + std::to_string(total) +
                              " native recipes");
  slots_[t].recipes.push_back(std::move(recipe));
  std::vector<std::size_t> outrights;
  for (std::size_t n = 0; n < slots_.size(); ++n)
    if (slots_[n].spec.legs.empty())
      outrights.push_back(n);
  check_and_order(t, outrights);
  if (reverse_ties_) // check_and_order restored the standard order
    std::reverse(slots_[t].recipes.begin(), slots_[t].recipes.end());
}
} // namespace marketlab
