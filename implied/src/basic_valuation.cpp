// Exact shallow valuation for the basic ticker plant (ticker-plant spec §§6, 7.1-7.3).
//
// Ownership: pure functions called by the core-owned plant; all output storage belongs
// to the caller. No floating point, saturation, epsilon comparison or snapping exists on
// any path below. See basic_valuation.hpp for the contract.
#include <algorithm>
#include <atlas/implied/basic_valuation.hpp>

namespace atlas::implied {
namespace {

// Receiver side-array index of (domain, resting side).
std::size_t side_slot(contracts::BookDomain domain, Side side) {
  return market_data::side_index(domain, side);
}

// Exact whole-unit quote of a native level at its instrument's scale.
Result<Rational> level_quote(const CompiledInstrument &instrument, std::int64_t coefficient) {
  return from_scaled(coefficient, instrument.spec->pricing.scale);
}

// Signed unit of a side: BUY +1, SELL -1.
std::int64_t sign_of(Side side) { return side == Side::buy ? 1 : -1; }

// Order labels by side-adjusted contribution, then by normalized consumption
// (price coefficient, then lots). Exhaustive enumeration stays correct regardless of this
// order; it only makes tuple ordinals deterministic and monotone for initial kernels.
bool label_less(const SourceLabel &a, const SourceLabel &b) {
  if (a.adjusted != b.adjusted)
    return a.adjusted < b.adjusted;
  const auto n = std::min(a.slices.size(), b.slices.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (a.slices[i].price.coefficient != b.slices[i].price.coefficient)
      return a.slices[i].price.coefficient < b.slices[i].price.coefficient;
    if (a.slices[i].lots != b.slices[i].lots)
      return a.slices[i].lots < b.slices[i].lots;
  }
  return a.slices.size() < b.slices.size();
}

// Fill one slice from a retained level.
Result<Slice> make_slice(const CompiledUniverse &universe, const CompiledSource &source,
                         const market_data::BookLevel &level, std::int64_t lots,
                         std::uint64_t lineage) {
  const auto &instrument = universe.instruments[source.slot];
  auto quote = level_quote(instrument, level.price.coefficient);
  if (!quote)
    return Result<Slice>::failure(quote.error());
  Slice slice;
  slice.instrument = source.instrument;
  slice.transaction_side = source.transaction_side;
  slice.lots = lots;
  slice.price = level.price;
  slice.quote = quote.value();
  slice.key = make_key(source.instrument, source.resting_side, level.price, lineage);
  return slice;
}

// Explicit midpoint anchor: valid, noncrossed, both explicit sides present.
std::optional<Rational> explicit_midpoint(const CompiledUniverse &universe, std::uint16_t slot,
                                          const ReceiverAdapter &adapter) {
  const auto &copy = adapter.instrument(slot);
  const auto &bids = copy.sides[side_slot(contracts::BookDomain::explicit_book, Side::buy)].levels;
  const auto &asks = copy.sides[side_slot(contracts::BookDomain::explicit_book, Side::sell)].levels;
  if (!copy.present || copy.validity != contracts::Validity::valid || copy.explicit_crossed ||
      bids.size() == 0 || asks.size() == 0)
    return std::nullopt;
  auto bid = level_quote(universe.instruments[slot], bids[0].price.coefficient);
  auto ask = level_quote(universe.instruments[slot], asks[0].price.coefficient);
  if (!bid || !ask)
    return std::nullopt;
  auto sum = add(bid.value(), ask.value());
  if (!sum)
    return std::nullopt;
  auto mid = divide(sum.value(), Rational::make(2).value());
  if (!mid)
    return std::nullopt;
  return mid.value();
}

// Predicted legs of a direct proportional strategy from the declared anchor hierarchy:
// canonical trade, then explicit noncrossed midpoint, then frozen catalog reference,
// frozen in the witness. The last leg is solved exactly (anchor-all-but-last) without a
// heap-returning helper; an allocation violating private scale or grid is unsupported,
// never snapped. Scalar friction does not depend on this prediction.
void predict_legs(const CompiledUniverse &universe, const CompiledInstrument &target, Side side,
                  std::int64_t q, Rational quote, const ReceiverAdapter &adapter,
                  AllocationWitness &witness) {
  witness.predicted_legs_supported = false;
  witness.anchors = {};
  witness.predicted_legs = {};
  const auto &data = universe.catalog->definitions();
  const AllocationPolicy *policy = nullptr;
  for (const auto &row : data.allocations)
    if (row.id == target.spec->direct_allocation)
      policy = &row;
  if (!policy || policy->tag != AllocationTag::signed_legs || target.spec->legs.empty() ||
      target.quote_legs.size() < 2)
    return;
  const auto legs = target.quote_legs.size();
  // Q*D - c - sum_{i<last} w_i*a_i, then divide by w_last.
  auto remainder = multiply(quote, target.quote_divisor);
  if (!remainder)
    return;
  auto rest = subtract(remainder.value(), target.quote_constant);
  if (!rest)
    return;
  Rational residual_value = rest.value();
  for (std::size_t i = 0; i < legs; ++i) {
    const auto leg_slot = universe.slot(target.quote_legs[i]);
    if (!leg_slot)
      return;
    const auto &leg = universe.instruments[*leg_slot];
    FrozenAnchor anchor;
    anchor.instrument = leg.id;
    if (const auto &trade = adapter.instrument(*leg_slot).last_trade) {
      anchor.value = *trade;
      anchor.source = AnchorSource::canonical_trade;
    } else if (auto mid = explicit_midpoint(universe, *leg_slot, adapter)) {
      anchor.value = *mid;
      anchor.source = AnchorSource::explicit_midpoint;
    } else if (leg.frozen_reference) {
      anchor.value = *leg.frozen_reference;
      anchor.source = AnchorSource::frozen_reference;
    } else
      return;
    (void)witness.anchors.try_push(anchor);
    if (i + 1 < legs) {
      auto term = multiply(target.quote_weights[i], anchor.value);
      auto next =
          term ? subtract(residual_value, term.value()) : Result<Rational>::failure(term.error());
      if (!next)
        return;
      residual_value = next.value();
    }
  }
  auto last = divide(residual_value, target.quote_weights[legs - 1]);
  if (!last)
    return;
  for (std::size_t i = 0; i < legs; ++i) {
    const auto &leg = universe.instruments[*universe.slot(target.quote_legs[i])];
    const Rational price = i + 1 < legs ? witness.anchors[i].value : last.value();
    std::int64_t ratio = 0;
    for (const auto &definition : target.spec->legs)
      if (definition.instrument == leg.id)
        ratio = definition.signed_contract_ratio;
    auto lots = checked_mul(sign_of(side) * q, ratio);
    if (!lots || !to_scaled_exact(price, policy->private_scale))
      return;
    auto legal = legal_tick(price, leg.spec->pricing.bands);
    if (!policy->allow_private_off_tick && (!legal || !legal.value()))
      return;
    (void)witness.predicted_legs.try_push(LegAllocation{leg.id, lots.value(), price, false});
  }
  witness.predicted_legs_supported = true;
}

} // namespace

// Gates are checked in a fixed order so the first failing reason is deterministic. The
// owner gate is the core's current stamp; an immutable copy's own fields cannot
// override it. Missing definitions are refused, never valued as zero prices.
Reason instrument_gate(const CompiledUniverse &universe, std::uint16_t slot,
                       const ReceiverAdapter &adapter, const GateContext &context, bool order,
                       bool implication) {
  const auto &compiled = universe.instruments[slot];
  const auto &owner = adapter.owner(compiled.owner_index);
  if (!owner.currently_available)
    return owner.reason == Reason::none ? Reason::owner_unavailable : owner.reason;
  const auto &copy = adapter.instrument(slot);
  if (!copy.present || copy.definition_version == 0)
    return Reason::definition_missing;
  if (copy.definition_conflict || copy.definition_version != compiled.definition_version)
    return Reason::definition_conflict;
  if (copy.validity != contracts::Validity::valid ||
      copy.synchronization != contracts::SynchronizationState::live)
    return Reason::stale_input;
  if (!context.lifecycle_known || context.lifecycle_ns >= compiled.cutoff_ns)
    return Reason::lifecycle_cutoff;
  if (copy.trading_state != TradingState::open || (order && !copy.order_permission) ||
      (implication && !copy.implication_permission))
    return Reason::permission_disabled;
  return Reason::none;
}

// Native envelope from present explicit and disseminated top levels, without adding
// quantities or deleting/moving any level; the receiver's own flags are preserved.
bool source_crossed(const CompiledUniverse &universe, std::uint16_t slot,
                    const ReceiverAdapter &adapter) {
  const auto &copy = adapter.instrument(slot);
  if (copy.explicit_crossed)
    return true;
  std::optional<std::int64_t> bid, ask;
  for (const auto domain :
       {contracts::BookDomain::explicit_book, contracts::BookDomain::disseminated_implied}) {
    const auto &bids = copy.sides[side_slot(domain, Side::buy)].levels;
    const auto &asks = copy.sides[side_slot(domain, Side::sell)].levels;
    if (bids.size() != 0 && (!bid || bids[0].price.coefficient > *bid))
      bid = bids[0].price.coefficient;
    if (asks.size() != 0 && (!ask || asks[0].price.coefficient < *ask))
      ask = asks[0].price.coefficient;
  }
  (void)universe;
  return bid && ask && *bid >= *ask;
}

// Dependency stamp of one instrument view side, including that side's own knowledge.
SourceStamp make_stamp(const CompiledUniverse &universe, std::uint16_t slot,
                       contracts::BookDomain domain, Side resting, const ReceiverAdapter &adapter) {
  const auto &copy = adapter.instrument(slot);
  const auto &owner = adapter.owner(universe.instruments[slot].owner_index);
  SourceStamp stamp;
  stamp.instrument = universe.instruments[slot].id;
  stamp.domain = domain;
  stamp.resting_side = resting;
  stamp.view_version =
      domain == contracts::BookDomain::explicit_book ? copy.explicit_version : copy.implied_version;
  stamp.lineage = owner.lineage;
  stamp.availability_serial = owner.availability_serial;
  stamp.definition_version = copy.definition_version;
  stamp.cut = owner.cut;
  stamp.knowledge = copy.sides[side_slot(domain, resting)].knowledge;
  return stamp;
}

// Qref = (c + sum w_i*Pref_i)/D over the target's proved quote kernel.
std::optional<Rational> reference_quote(const CompiledInstrument &target,
                                        std::span<const AllocatedPrice> references) {
  Rational total = target.quote_constant;
  for (std::size_t i = 0; i < target.quote_legs.size(); ++i) {
    const auto found = std::find_if(references.begin(), references.end(), [&](const auto &p) {
      return p.instrument == target.quote_legs[i];
    });
    if (found == references.end())
      return std::nullopt;
    auto term = multiply(target.quote_weights[i], found->quote_units);
    auto sum = term ? add(total, term.value()) : Result<Rational>::failure(term.error());
    if (!sum)
      return std::nullopt;
    total = sum.value();
  }
  auto quote = divide(total, target.quote_divisor);
  if (!quote)
    return std::nullopt;
  return quote.value();
}

// Labels are count vectors over the first searched levels, built directly (never by
// deduplicating permutations of single lots). k*lot_quantum must fit the level's residual
// after current holds; a hypothetical over-capacity vector is simply not a label. Units:
// one check per residual level, one label per pushed label (see header).
Reason advance_labels(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                      const ReceiverAdapter &adapter, const HoldTable &holds, RecipeLabels &out,
                      LabelProgress &progress, WorkAllowance &allowance, RefreshWork &work) {
  if (!progress.started) {
    progress = LabelProgress{};
    progress.started = true;
    out.sources = recipe.sources.size();
    out.deficit = false;
    out.tuples = 1;
    // Side adjustment: a BUY target prefers low quotes, a SELL target high quotes.
    progress.adjust = Rational::make(recipe.side == Side::buy ? 1 : -1).value();
  }
  const auto lineage = adapter.owner(recipe.owner_index).lineage;
  while (progress.source < recipe.sources.size()) {
    const auto j = progress.source;
    const auto &source = recipe.sources[j];
    const auto &instrument = universe.instruments[source.slot];
    const auto lot = instrument.spec->quantity.lot_quantum;
    const auto units = source.quantity / lot;
    if (units != 1 && units != 2)
      return Reason::unsupported_construction;
    auto &labels = out.labels[j];
    const auto &side =
        adapter.instrument(source.slot)
            .sides[side_slot(contracts::BookDomain::explicit_book, source.resting_side)];
    if (!progress.source_open) {
      labels = {};
      progress.levels =
          std::min<std::size_t>(side.levels.size(), universe.selection.searched_levels);
      progress.level = 0;
      progress.first = 0;
      progress.second = 0;
      // Contribution coefficient of this source's weighted sum to Q: w/(n*D).
      auto denominator = multiply(Rational::make(source.quantity).value(), recipe.divisor);
      if (!denominator)
        return Reason::overflow;
      auto coefficient = divide(source.weight, denominator.value());
      if (!coefficient)
        return Reason::overflow;
      progress.coefficient = coefficient.value();
      progress.source_open = true;
    }
    // Residual native steps per searched level after current known holds (1 check each).
    while (progress.level < progress.levels) {
      if (allowance.checks == 0)
        return Reason::none;
      --allowance.checks;
      ++work.checks;
      const auto l = progress.level;
      const auto key =
          make_key(source.instrument, source.resting_side, side.levels[l].price, lineage);
      const auto r = residual(side.levels[l].quantity, holds.held(key));
      progress.residual_at[l] = r.available;
      out.deficit = out.deficit || r.deficit;
      ++progress.level;
    }
    // Push the label for candidate (l, kl, m, km); m absent means a single slice.
    const auto push = [&](std::size_t l, std::int64_t kl, std::optional<std::size_t> m,
                          std::int64_t km) -> Reason {
      SourceLabel label;
      auto first = make_slice(universe, source, side.levels[l], kl * lot, lineage);
      if (!first)
        return Reason::overflow;
      (void)label.slices.try_push(first.value());
      if (m) {
        auto second = make_slice(universe, source, side.levels[*m], km * lot, lineage);
        if (!second)
          return Reason::overflow;
        (void)label.slices.try_push(second.value());
      }
      Rational sum;
      for (const auto &slice : label.slices.values()) {
        auto term = multiply(Rational::make(slice.lots).value(), slice.quote);
        auto next = term ? add(sum, term.value()) : Result<Rational>::failure(term.error());
        if (!next)
          return Reason::overflow;
        sum = next.value();
      }
      label.weighted_sum = sum;
      auto contribution = multiply(progress.coefficient, sum);
      auto adjusted = contribution ? multiply(contribution.value(), progress.adjust)
                                   : Result<Rational>::failure(contribution.error());
      if (!adjusted)
        return Reason::overflow;
      label.adjusted = adjusted.value();
      if (!labels.try_push(label))
        return Reason::label_limit;
      return Reason::none;
    };
    // Candidate order (the canonical sort below makes it immaterial to the result): for a
    // one-lot source each level; for a two-lot source, per level l, two lots at l and then
    // one lot at l plus one at each deeper m.
    const auto advance_candidate = [&] {
      if (units == 1) {
        ++progress.first;
        return;
      }
      if (++progress.second >= progress.levels) {
        ++progress.first;
        progress.second = progress.first;
      }
    };
    while (progress.first < progress.levels) {
      // A push is one label unit; without label allowance the scan waits for the next call.
      if (allowance.labels == 0)
        return Reason::none;
      const auto l = progress.first, m = progress.second;
      bool feasible = false;
      if (units == 1)
        feasible = progress.residual_at[l] >= lot;
      else if (m == l)
        feasible = progress.residual_at[l] >= 2 * lot;
      else
        feasible = progress.residual_at[l] >= lot && progress.residual_at[m] >= lot;
      advance_candidate();
      if (!feasible)
        continue;
      --allowance.labels;
      ++work.labels;
      const auto r = units == 1 || m == l ? push(l, units, std::nullopt, 0) : push(l, 1, m, 1);
      if (r != Reason::none)
        return r;
    }
    std::sort(labels.values().begin(), labels.values().end(), label_less);
    auto product = checked_mul(static_cast<std::int64_t>(out.tuples),
                               static_cast<std::int64_t>(labels.size()));
    if (!product)
      return Reason::overflow;
    out.tuples = static_cast<std::uint64_t>(product.value());
    progress.source_open = false;
    ++progress.source;
  }
  progress.done = true;
  return Reason::none;
}

// One-call wrapper over the resumable builder.
Reason build_labels(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                    const ReceiverAdapter &adapter, const HoldTable &holds, RecipeLabels &out,
                    RefreshWork &work) {
  LabelProgress progress;
  auto allowance = WorkAllowance::unlimited();
  return advance_labels(universe, recipe, adapter, holds, out, progress, allowance, work);
}

// Decode the mixed-radix ordinal (last source varies fastest) and initialize the row
// header; charges the tuple examination itself.
Reason begin_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                   const RecipeLabels &labels, std::uint64_t ordinal, TupleProgress &progress,
                   OpportunityRecord &out, WorkAllowance &allowance, RefreshWork &work) {
  if (allowance.tuples == 0)
    return Reason::none;
  --allowance.tuples;
  ++work.tuples;
  progress = TupleProgress{};
  progress.active = true;
  progress.ordinal = ordinal;
  progress.numerator = recipe.constant;
  out = OpportunityRecord{};
  out.kind = contracts::OpportunityKind::local_derived;
  out.target = recipe.target;
  out.side = recipe.side;
  out.target_quantum = recipe.target_quantum;
  out.recipe = recipe.id;
  out.recipe_version = recipe.version;
  out.composition_depth = recipe.composition_depth;
  out.composed = recipe.composed;
  out.per_bundle = recipe.per_bundle;
  out.owner_index = recipe.owner_index;
  out.conflict = universe.owners[recipe.owner_index].conflict;
  out.tuple_ordinal = ordinal;
  out.depletion_deficit = labels.deficit;
  std::uint64_t rest = ordinal;
  for (std::size_t j = labels.sources; j-- > 0;) {
    const auto size = labels.labels[j].size();
    if (size == 0)
      return Reason::fault;
    progress.index[j] = static_cast<std::size_t>(rest % size);
    rest /= size;
  }
  if (rest != 0)
    return Reason::fault;
  return Reason::none;
}

// Gather slices (Q = (c + sum_j w_j * sum_j/n_j) / D), then test each normalized key's
// residual capacity, then classify. Each slice and each key is one check unit.
Reason advance_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                     const RecipeLabels &labels, const ReceiverAdapter &adapter,
                     const HoldTable &holds, TupleProgress &progress, OpportunityRecord &out,
                     WorkAllowance &allowance, RefreshWork &work) {
  if (!progress.active)
    return Reason::fault;
  const auto &target = universe.instruments[recipe.target_slot];
  while (!progress.gathered) {
    const auto j = progress.source;
    const auto &source = recipe.sources[j];
    const auto &label = labels.labels[j][progress.index[j]];
    if (progress.slice < label.slices.size()) {
      if (allowance.checks == 0)
        return Reason::none;
      --allowance.checks;
      ++work.checks;
      const auto &slice = label.slices[progress.slice];
      if (!out.witness.sources.try_push(slice) || !progress.raw.try_push({slice.key, slice.lots}))
        return Reason::provenance_bound;
      progress.steps += slice.lots;
      ++progress.slice;
      if (progress.slice < label.slices.size())
        continue;
    }
    // Source j complete (arithmetic attached to its last slice unit). Recheck the exact
    // source requirement: with the static exposure proof this keeps the delivered target
    // exposure exact for every tuple.
    if (progress.steps != source.quantity)
      return Reason::fault;
    auto average = divide(label.weighted_sum, Rational::make(source.quantity).value());
    auto term = average ? multiply(source.weight, average.value())
                        : Result<Rational>::failure(average.error());
    auto sum =
        term ? add(progress.numerator, term.value()) : Result<Rational>::failure(term.error());
    if (!sum)
      return Reason::overflow;
    progress.numerator = sum.value();
    progress.steps = 0;
    progress.slice = 0;
    if (++progress.source < labels.sources)
      continue;
    auto quote = divide(progress.numerator, recipe.divisor);
    if (!quote)
      return Reason::overflow;
    progress.quote = quote.value();
    out.theoretical = progress.quote;
    // Positive additive consumption, aggregated before any capacity test.
    if (const auto r = normalize_into(progress.raw.values(), out.consumption); r != Reason::none)
      return r == Reason::provenance_bound ? r : Reason::fault;
    progress.gathered = true;
  }
  const auto uses = out.consumption.values();
  while (progress.use < uses.size()) {
    if (allowance.checks == 0)
      return Reason::none;
    --allowance.checks;
    ++work.checks;
    const auto &use = uses[progress.use];
    // B for this key is the level's raw quantity at the frozen copy.
    std::int64_t raw_quantity = -1;
    const auto slot = universe.slot(use.key.instrument);
    if (!slot)
      return Reason::fault;
    const auto &side = adapter.instrument(*slot)
                           .sides[side_slot(contracts::BookDomain::explicit_book, use.key.side)];
    for (const auto &level : side.levels.values())
      if (level.price == use.key.price)
        raw_quantity = level.quantity;
    if (raw_quantity < 0)
      return Reason::fault;
    const auto r = residual(raw_quantity, holds.held(use.key));
    out.depletion_deficit = out.depletion_deficit || r.deficit;
    auto cap = floor_div(r.available, use.lots_per_bundle);
    if (!cap)
      return Reason::overflow;
    progress.individual = std::min(progress.individual, cap.value());
    ++progress.use;
    if (progress.use < uses.size())
      continue;
  }
  // Final classification (arithmetic attached to the last capacity unit).
  progress.active = false;
  const Rational q = progress.quote;
  out.individual_capacity = progress.individual;
  const auto domain = bundle_domain(progress.individual, recipe.target_quantum,
                                    target.spec->quantity.minimum, target.spec->quantity.maximum);
  out.maximum_bundles = domain.maximum;
  out.minimum_bundles = domain.minimum;

  // Source-limit inequalities: each slice is allocated at its own resting level, so a
  // BUY source fills at >= its ask and a SELL source at <= its bid with equality. No
  // resting source is made worse to create the target quote.
  bool limits = true;
  for (const auto &slice : out.witness.sources.values()) {
    const Rational allocated = slice.quote;
    limits = limits && (slice.transaction_side == Side::buy ? allocated >= slice.quote
                                                            : allocated <= slice.quote);
  }
  out.witness.source_limits_hold = limits;
  out.witness.target_quote = q;
  out.witness.target_lots = recipe.target_quantum;
  out.witness.quote_policy = recipe.quote_policy;
  out.witness.allocation_policy = recipe.allocation_policy;
  out.witness.private_scale_ok = bool(to_scaled_exact(q, recipe.private_scale));
  auto legal = legal_tick(q, target.spec->pricing.bands);
  out.witness.target_grid_ok = legal && legal.value();

  // Target leaves for friction. IN: the consumed source leaves with their transaction
  // signs (a SELL-target IN recipe sells B and buys C, so signs follow the sources). OUT:
  // the target outright itself delivering sign*q lots at the solved price.
  if (recipe.direction == Composition::in) {
    for (const auto &slice : out.witness.sources.values())
      (void)out.witness.target_leaves.try_push(LegAllocation{
          slice.instrument, sign_of(slice.transaction_side) * slice.lots, slice.quote, true});
  } else
    (void)out.witness.target_leaves.try_push(
        LegAllocation{recipe.target, sign_of(recipe.side) * recipe.target_quantum, q, true});
  out.economics.proportional = target.proportional;
  out.economics.value_per_quote = target.value_per_quote;
  out.economics.currency = target.spec->currency;
  out.economics.signed_target_lots = sign_of(recipe.side) * recipe.target_quantum;
  out.economics.quote = q;

  // Display: outward rounding on the destination grid. Leaving the domain is PRICE_DOMAIN.
  auto displayed = displayed_tick(q, target.spec->pricing.bands, recipe.side);
  if (displayed) {
    auto coefficient = to_scaled_exact(displayed.value(), target.spec->pricing.scale);
    if (coefficient)
      out.displayed = coefficient.value();
  }
  // Legal limit: theory itself when exact on the target grid and private scale; an
  // off-grid OUT result is never repaired by rounding two target lots separately.
  const bool exact = out.witness.private_scale_ok && out.witness.target_grid_ok;
  if (exact)
    if (auto coefficient = to_scaled_exact(q, target.spec->pricing.scale))
      out.limit = coefficient.value();

  // Stamps: every consumed source view and the target view (target BUY consumes asks).
  for (const auto &source : recipe.sources.values())
    if (!out.sources.try_push(make_stamp(universe, source.slot,
                                         contracts::BookDomain::explicit_book, source.resting_side,
                                         adapter)))
      return Reason::provenance_bound;
  out.target_stamp = make_stamp(universe, recipe.target_slot, contracts::BookDomain::explicit_book,
                                recipe.side == Side::buy ? Side::sell : Side::buy, adapter);

  // Classification and current eligibility.
  out.actionability = recipe.native_eligible && exact ? contracts::Actionability::lab_native
                                                      : contracts::Actionability::analytical_only;
  if (!out.displayed)
    out.reason = Reason::price_domain;
  else if (!exact)
    out.reason = recipe.inverse_kernel || recipe.direction == Composition::out
                     ? Reason::off_grid_out_allocation_unsupported
                     : Reason::allocation_precision;
  else if (!limits)
    out.reason = Reason::source_limit;
  else if (!recipe.eligibility_ok)
    out.reason = Reason::eligibility_disabled;
  else if (!recipe.native_eligible)
    out.reason = Reason::analytical_only;
  else if (!domain.executable)
    out.reason = Reason::insufficient_source;
  out.eligible = out.reason == Reason::none;
  return Reason::none;
}

// One-call wrapper over the resumable evaluator.
Reason evaluate_tuple(const CompiledUniverse &universe, const CompiledBasicRecipe &recipe,
                      const RecipeLabels &labels, std::uint64_t ordinal,
                      const ReceiverAdapter &adapter, const HoldTable &holds,
                      OpportunityRecord &out, RefreshWork &work) {
  TupleProgress progress;
  auto allowance = WorkAllowance::unlimited();
  if (const auto r = begin_tuple(universe, recipe, labels, ordinal, progress, out, allowance, work);
      r != Reason::none)
    return r;
  return advance_tuple(universe, recipe, labels, adapter, holds, progress, out, allowance, work);
}

// One direct row per searched explicit level of the consumed resting side.
std::size_t build_direct_rows(const CompiledUniverse &universe, std::uint16_t slot, Side side,
                              const ReceiverAdapter &adapter, const HoldTable &holds,
                              std::vector<OpportunityRecord> &out) {
  const auto &target = universe.instruments[slot];
  const Side resting = side == Side::buy ? Side::sell : Side::buy;
  const auto &copy = adapter.instrument(slot);
  const auto &levels = copy.sides[side_slot(contracts::BookDomain::explicit_book, resting)].levels;
  const auto lineage = adapter.owner(target.owner_index).lineage;
  const auto q = target.spec->quantity.lot_quantum;
  const auto searched = std::min<std::size_t>(levels.size(), universe.selection.searched_levels);
  std::size_t appended = 0;
  for (std::size_t l = 0; l < searched && out.size() < out.capacity(); ++l) {
    OpportunityRecord row;
    row.kind = contracts::OpportunityKind::direct;
    row.target = target.id;
    row.side = side;
    row.target_quantum = q;
    row.level_rank = static_cast<std::uint16_t>(l + 1);
    row.owner_index = target.owner_index;
    row.conflict = universe.owners[target.owner_index].conflict;
    auto quote = from_scaled(levels[l].price.coefficient, target.spec->pricing.scale);
    if (!quote)
      continue;
    row.theoretical = quote.value();
    // Native levels already carry validated native prices: display and limit equal them.
    row.displayed = levels[l].price.coefficient;
    row.limit = levels[l].price.coefficient;
    const auto key = make_key(target.id, resting, levels[l].price, lineage);
    (void)row.consumption.try_push({key, q});
    const auto r = residual(levels[l].quantity, holds.held(key));
    row.depletion_deficit = r.deficit;
    row.individual_capacity = r.available / q;
    const auto domain = bundle_domain(row.individual_capacity, q, target.spec->quantity.minimum,
                                      target.spec->quantity.maximum);
    row.maximum_bundles = domain.maximum;
    row.minimum_bundles = domain.minimum;
    auto exposure = target.exposure;
    for (auto &entry : exposure.values())
      entry.amount = multiply(entry.amount, Rational::make(sign_of(side) * q).value()).value();
    row.per_bundle = exposure;
    row.target_stamp =
        make_stamp(universe, slot, contracts::BookDomain::explicit_book, resting, adapter);
    (void)row.sources.try_push(row.target_stamp);
    row.economics.proportional = target.proportional;
    row.economics.value_per_quote = target.value_per_quote;
    row.economics.currency = target.spec->currency;
    row.economics.signed_target_lots = sign_of(side) * q;
    row.economics.quote = row.theoretical;
    row.witness.target_quote = row.theoretical;
    row.witness.target_lots = q;
    row.witness.quote_policy = target.spec->quote_policy;
    row.witness.allocation_policy = target.spec->direct_allocation;
    row.witness.private_scale_ok = true;
    row.witness.target_grid_ok = true;
    row.witness.source_limits_hold = true;
    if (target.spec->legs.empty())
      (void)row.witness.target_leaves.try_push(
          LegAllocation{target.id, sign_of(side) * q, row.theoretical, true});
    else
      predict_legs(universe, target, side, q, row.theoretical, adapter, row.witness);
    row.actionability = target.direct_supported ? contracts::Actionability::lab_native
                                                : contracts::Actionability::analytical_only;
    // Price guard: a native level must lie on the target's own catalog tick grid inside
    // its bands (NES steps 0.50 while ES/MES step 0.25). An off-grid level is never
    // offered as a limit; it stays a PRICE_DOMAIN diagnostic.
    const auto on_grid = legal_tick(row.theoretical, target.spec->pricing.bands);
    const bool grid_ok = on_grid && on_grid.value();
    row.witness.target_grid_ok = grid_ok;
    if (!grid_ok)
      row.limit.reset();
    row.reason = !target.direct_supported ? Reason::unsupported_target
                 : !grid_ok               ? Reason::price_domain
                 : !domain.executable     ? Reason::insufficient_source
                                          : Reason::none;
    row.eligible = row.reason == Reason::none;
    out.push_back(row);
    ++appended;
  }
  return appended;
}

// Disseminated implied rows: observed native level, opaque originating resources.
std::size_t build_disseminated_rows(const CompiledUniverse &universe, std::uint16_t slot, Side side,
                                    const ReceiverAdapter &adapter,
                                    std::vector<OpportunityRecord> &out) {
  const auto &target = universe.instruments[slot];
  const Side resting = side == Side::buy ? Side::sell : Side::buy;
  const auto &copy = adapter.instrument(slot);
  const auto &side_copy =
      copy.sides[side_slot(contracts::BookDomain::disseminated_implied, resting)];
  if (!side_copy.knowledge.published)
    // No GBI/implied feed: unavailable scope, never zero locally calculable liquidity.
    return 0;
  const auto q = target.spec->quantity.lot_quantum;
  std::size_t appended = 0;
  for (std::size_t l = 0; l < side_copy.levels.size() && out.size() < out.capacity(); ++l) {
    OpportunityRecord row;
    row.kind = contracts::OpportunityKind::disseminated_implied;
    row.target = target.id;
    row.side = side;
    row.target_quantum = q;
    row.level_rank = static_cast<std::uint16_t>(l + 1);
    row.owner_index = target.owner_index;
    row.conflict = universe.owners[target.owner_index].conflict;
    auto quote = from_scaled(side_copy.levels[l].price.coefficient, target.spec->pricing.scale);
    if (!quote)
      continue;
    row.theoretical = quote.value();
    row.displayed = side_copy.levels[l].price.coefficient;
    row.limit = side_copy.levels[l].price.coefficient;
    // Capacity is the observed aggregate; the origins (and thus primitive keys) are
    // explicitly unknown, so consumption stays empty.
    row.individual_capacity = side_copy.levels[l].quantity / q;
    const auto domain = bundle_domain(row.individual_capacity, q, target.spec->quantity.minimum,
                                      target.spec->quantity.maximum);
    row.maximum_bundles = domain.maximum;
    row.minimum_bundles = domain.minimum;
    auto exposure = target.exposure;
    for (auto &entry : exposure.values())
      entry.amount = multiply(entry.amount, Rational::make(sign_of(side) * q).value()).value();
    row.per_bundle = exposure;
    row.target_stamp =
        make_stamp(universe, slot, contracts::BookDomain::disseminated_implied, resting, adapter);
    (void)row.sources.try_push(row.target_stamp);
    row.economics.proportional = target.proportional;
    row.economics.value_per_quote = target.value_per_quote;
    row.economics.currency = target.spec->currency;
    row.economics.signed_target_lots = sign_of(side) * q;
    row.economics.quote = row.theoretical;
    row.witness.target_quote = row.theoretical;
    row.witness.target_lots = q;
    row.witness.quote_policy = target.spec->quote_policy;
    row.witness.allocation_policy = target.spec->implied_allocation;
    row.witness.private_scale_ok = true;
    row.witness.target_grid_ok = true;
    row.actionability = target.direct_supported ? contracts::Actionability::lab_native
                                                : contracts::Actionability::analytical_only;
    row.reason = !target.direct_supported ? Reason::unsupported_target
                 : !domain.executable     ? Reason::insufficient_source
                                          : Reason::none;
    row.eligible = row.reason == Reason::none;
    out.push_back(row);
    ++appended;
  }
  return appended;
}

} // namespace atlas::implied
