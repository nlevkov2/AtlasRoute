#include "marketlab/segment_engine.hpp"

#include <algorithm>
#include <map>
#include <stdexcept>
#include <unordered_set>

namespace marketlab {

namespace {
Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }
int direction(Side s) { return s == Side::Buy ? 1 : -1; }
// Better for the aggressor: lower when buying, higher when selling.
bool better(Price a, Price b, Side aggressor) { return aggressor == Side::Buy ? a < b : a > b; }
bool crosses(Price p, Price limit, Side aggressor) {
  return aggressor == Side::Buy ? p <= limit : p >= limit;
}

struct PendingPrint {
  std::size_t slot;
  TradePrint print;
};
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
} // namespace

SegmentEngine::SegmentEngine(std::vector<EngineInstrument> instruments) {
  if (instruments.size() >= (1u << 16) - 1)
    throw std::invalid_argument("SegmentEngine: too many instruments");
  std::unordered_set<std::uint32_t> ids;
  std::vector<std::uint32_t> outrights;
  for (const auto &i : instruments) {
    if (!ids.insert(i.id).second)
      throw std::invalid_argument("SegmentEngine: duplicate instrument ID");
    if (i.legs.empty())
      outrights.push_back(i.id);
  }
  slots_.reserve(instruments.size());
  for (std::size_t k = 0; k < instruments.size(); ++k) {
    const auto &i = instruments[k];
    std::vector<std::int64_t> v(outrights.size(), 0);
    if (i.legs.empty()) {
      v[static_cast<std::size_t>(std::find(outrights.begin(), outrights.end(), i.id) -
                                 outrights.begin())] = 1;
    } else {
      for (const Leg &leg : i.legs) {
        const auto it = std::find(outrights.begin(), outrights.end(), leg.instrument);
        if (it == outrights.end() || (leg.ratio != 1 && leg.ratio != -1))
          throw std::invalid_argument(
              "SegmentEngine: leg must be a unit-ratio outright on this segment");
        v[static_cast<std::size_t>(it - outrights.begin())] += leg.ratio;
      }
    }
    slots_.push_back(
        Slot{i, std::move(v), OrderBook(i.rules, k + 1, i.allocation), {}, TradingState::open});
  }

  // Compile the native recipe universe: unordered source pairs, then signs, in declaration order.
  const std::size_t n = slots_.size();
  for (std::size_t t = 0; t < n; ++t)
    for (std::size_t a = 0; a < n; ++a)
      for (std::size_t b = a + 1; b < n; ++b) {
        if (a == t || b == t)
          continue;
        for (int sa : {1, -1})
          for (int sb : {1, -1}) {
            bool match = true;
            for (std::size_t x = 0; x < outrights.size() && match; ++x)
              match =
                  sa * slots_[a].exposure[x] + sb * slots_[b].exposure[x] == slots_[t].exposure[x];
            if (match)
              slots_[t].recipes.push_back(Recipe{{{{a, sa}, {b, sb}}}});
          }
      }
}

std::size_t SegmentEngine::slot_of(std::uint32_t instrument) const {
  for (std::size_t k = 0; k < slots_.size(); ++k)
    if (slots_[k].spec.id == instrument)
      return k;
  throw std::invalid_argument("SegmentEngine: instrument not on segment");
}

bool SegmentEngine::has(std::uint32_t instrument) const {
  return std::any_of(slots_.begin(), slots_.end(),
                     [&](const Slot &s) { return s.spec.id == instrument; });
}
OrderBook &SegmentEngine::book(std::uint32_t instrument) {
  return slots_[slot_of(instrument)].book;
}
const OrderBook &SegmentEngine::book(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].book;
}
const std::vector<Recipe> &SegmentEngine::recipes(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].recipes;
}
const std::vector<std::int64_t> &SegmentEngine::exposure(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].exposure;
}
TradingState SegmentEngine::state(std::uint32_t instrument) const {
  return slots_[slot_of(instrument)].state;
}
void SegmentEngine::set_state(std::uint32_t instrument, TradingState state) {
  slots_[slot_of(instrument)].state = state;
}
std::vector<std::uint32_t> SegmentEngine::instruments() const {
  std::vector<std::uint32_t> out;
  for (const auto &s : slots_)
    out.push_back(s.spec.id);
  return out;
}

std::optional<Price> SegmentEngine::source_price(std::size_t slot, int effective_sign) const {
  if (slots_[slot].state != TradingState::open)
    return std::nullopt;
  const OrderBook &b = slots_[slot].book;
  return effective_sign > 0 ? b.best_ask() : b.best_bid();
}

std::optional<SegmentEngine::Quote> SegmentEngine::best_quote(std::size_t target,
                                                              Side aggressor) const {
  const Slot &t = slots_[target];
  if (t.state != TradingState::open)
    return std::nullopt;
  const int d = direction(aggressor);
  std::optional<Quote> best;
  if (const auto direct = aggressor == Side::Buy ? t.book.best_ask() : t.book.best_bid())
    best = Quote{*direct, false, 0};
  for (std::size_t r = 0; r < t.recipes.size(); ++r) {
    Price sum = 0;
    bool ok = true;
    for (const auto &src : t.recipes[r].sources) {
      const auto p = source_price(src.slot, d * src.sign);
      if (!p) {
        ok = false;
        break;
      }
      sum += d * src.sign * *p; // aggressor cash paid per unit
    }
    if (!ok)
      continue;
    const Price price = d * sum;
    if (price % t.book.rules().tick != 0)
      continue;
    if (!best || better(price, best->price, aggressor))
      best = Quote{price, true, r}; // direct wins ties
  }
  return best;
}

std::optional<Price> SegmentEngine::best_executable(std::uint32_t instrument,
                                                    Side aggressor) const {
  const auto q = best_quote(slot_of(instrument), aggressor);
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
  const int d = direction(aggressor);
  std::map<std::pair<std::size_t, int>, std::vector<LevelState>> scratch; // worst first, by source
  auto source = [&](const Recipe::Source &src) -> std::vector<LevelState> & {
    const int sign = d * src.sign;
    const auto [it, added] = scratch.try_emplace({src.slot, sign});
    if (added && slots_[src.slot].state == TradingState::open) {
      it->second = slots_[src.slot].book.levels();
      const Side resting = sign > 0 ? Side::Sell : Side::Buy;
      std::erase_if(it->second, [&](const LevelState &l) { return l.side != resting; });
      std::reverse(it->second.begin(), it->second.end());
    }
    return it->second;
  };
  std::vector<std::pair<Price, Qty>> out;
  for (;;) {
    std::optional<std::pair<Price, std::size_t>> best;
    for (const std::size_t r : recipes) {
      const auto &sources = t.recipes.at(r).sources;
      auto &a = source(sources[0]), &b = source(sources[1]);
      if (a.empty() || b.empty())
        continue;
      const Price price = sources[0].sign * a.back().price + sources[1].sign * b.back().price;
      if (price % t.book.rules().tick == 0 && (!best || better(price, best->first, aggressor)))
        best = {price, r};
    }
    if (!best || ((out.empty() || out.back().first != best->first) && out.size() == levels))
      return out;
    const auto &sources = t.recipes[best->second].sources;
    auto &a = source(sources[0]), &b = source(sources[1]);
    const Qty qty = std::min(a.back().qty, b.back().qty);
    for (auto *s : {&a, &b})
      if ((s->back().qty -= qty) == 0)
        s->pop_back();
    if (out.empty() || out.back().first != best->first)
      out.emplace_back(best->first, 0);
    out.back().second += qty;
  }
}

EngineResult SegmentEngine::submit(std::uint32_t instrument, const OrderRequest &r) {
  const std::size_t t = slot_of(instrument);
  Slot &target = slots_[t];
  EngineResult result;
  result.reject =
      target.state == TradingState::open ? target.book.validate(r) : RejectReason::NotOpen;
  if (!result.accepted())
    return result;
  result.handle = target.book.allocate_handle();

  const int d = direction(r.side);
  std::vector<PendingPrint> prints;
  Qty left = r.qty;
  while (left > 0) {
    const auto q = best_quote(t, r.side);
    if (!q || !crosses(q->price, r.price, r.side))
      break;

    if (!q->implied) {
      for (const Fill &f : target.book.consume(opposite(r.side), q->price, left)) {
        left -= f.qty;
        result.executions.push_back(Execution{f.price, f.qty, false, 0, {}, {}});
        result.resting_fills.push_back({target.spec.id, opposite(r.side), f});
        add_print(prints, t, r.side, f.price, f.qty, 1);
      }
      continue;
    }

    const Recipe &recipe = target.recipes[q->recipe];
    Qty slice = left;
    std::array<Price, 2> prices{};
    for (std::size_t k = 0; k < 2; ++k) {
      const int eff = d * recipe.sources[k].sign;
      prices[k] = *source_price(recipe.sources[k].slot, eff);
      const Side resting = eff > 0 ? Side::Sell : Side::Buy;
      slice = std::min(slice, slots_[recipe.sources[k].slot].book.depth_at(resting, prices[k]));
    }
    std::uint32_t source_orders = 0;
    for (std::size_t k = 0; k < 2; ++k) {
      const auto &src = recipe.sources[k];
      const int eff = d * src.sign;
      const Side resting = eff > 0 ? Side::Sell : Side::Buy;
      Qty taken = 0;
      for (const Fill &f : slots_[src.slot].book.consume(resting, prices[k], slice)) {
        taken += f.qty;
        ++source_orders;
        result.resting_fills.push_back({slots_[src.slot].spec.id, resting, f});
        add_print(prints, src.slot, opposite(resting), f.price, f.qty, 1);
      }
      if (taken != slice)
        throw std::logic_error("implied slice: source capacity changed mid-transaction");
    }
    left -= slice;
    result.executions.push_back(
        Execution{q->price,
                  slice,
                  true,
                  q->recipe,
                  {slots_[recipe.sources[0].slot].spec.id, slots_[recipe.sources[1].slot].spec.id},
                  prices});
    add_print(prints, t, r.side, q->price, slice, source_orders);
  }

  result.filled = r.qty - left;
  if (left > 0) {
    if (r.tif == Tif::Ioc) {
      result.cancelled = left;
    } else {
      target.book.rest(result.handle, r.owner, r.side, r.price, left);
      result.rested = left;
    }
  }
  for (const auto &p : prints)
    slots_[p.slot].book.print_trade(p.print);
  return result;
}

std::optional<Qty> SegmentEngine::cancel(OrderHandle handle) {
  const std::uint64_t prefix = handle >> 48;
  if (prefix == 0 || prefix > slots_.size())
    return std::nullopt;
  return slots_[prefix - 1].book.cancel(handle);
}

} // namespace marketlab
