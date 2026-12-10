// Parent-bound planner projection and core portfolio revalidation
// (ticker-plant spec §§4.4, 6.5, 7.2, 8.4, 10.1, 10.4). Core thread only.
//
// The projection copies a bounded selection into owned shared contracts; revalidation
// checks the whole portfolio at the current cut. Neither reserves, authorizes or spends.
#include <algorithm>
#include <atlas/implied/canonical.hpp>
#include <atlas/implied/planner_projection.hpp>

namespace atlas::implied {
namespace {

// Find a reference price by instrument.
std::optional<Rational> reference_of(std::span<const AllocatedPrice> references, InstrumentId id) {
  for (const auto &price : references)
    if (price.instrument == id)
      return price.quote_units;
  return std::nullopt;
}

// Whether two records describe the same economic action (capacity and versions aside).
bool same_action(const OpportunityRecord &a, const OpportunityRecord &b) {
  return canonical_key(a) == canonical_key(b);
}

} // namespace

// Canonical identity excludes capacity, stamps and eligibility so a newer view with the
// same economics can be recognized during exact revalidation.
ContentHash canonical_key(const OpportunityRecord &record) {
  std::string buffer;
  CanonicalWriter w(buffer);
  w.begin_object();
  // A composed row names its component chain and depth; depth-one keys are unchanged.
  const bool composed = record.composition_depth > 1;
  if (composed) {
    w.key("composed");
    w.begin_array();
    for (const auto id : record.composed.values())
      w.unsigned_integer(id.value());
    w.end_array();
  }
  w.key("consumption");
  w.begin_array();
  for (const auto &use : record.consumption.values()) {
    w.begin_object();
    w.key("instrument");
    w.id_bytes(use.key.instrument.bytes());
    w.key("lineage");
    w.unsigned_integer(use.key.lineage_epoch);
    w.key("lots");
    w.integer(use.lots_per_bundle);
    w.key("price");
    w.integer(use.key.price.coefficient);
    w.key("side");
    w.string(use.key.side == Side::buy ? "BUY" : "SELL");
    w.end_object();
  }
  w.end_array();
  if (composed) {
    w.key("depth");
    w.unsigned_integer(record.composition_depth);
  }
  w.key("kind");
  w.unsigned_integer(static_cast<std::uint64_t>(record.kind));
  w.key("limit");
  if (record.limit)
    w.integer(*record.limit);
  else
    w.null();
  w.key("q");
  w.integer(record.target_quantum);
  w.key("recipe");
  if (record.recipe)
    w.unsigned_integer(record.recipe->value());
  else
    w.null();
  w.key("recipe_version");
  w.unsigned_integer(record.recipe_version);
  w.key("side");
  w.string(record.side == Side::buy ? "BUY" : "SELL");
  w.key("target");
  w.id_bytes(record.target.bytes());
  w.key("theoretical");
  w.rational(record.theoretical);
  w.key("view_lineage");
  w.unsigned_integer(record.target_stamp.lineage);
  w.end_object();
  return w.digest();
}

// Side-specific BookViewRef: known depth and tail coverage come from the stamped side.
contracts::BookViewRef view_ref(const CompiledUniverse &universe, const SourceStamp &stamp) {
  contracts::BookViewRef view;
  view.instrument = stamp.instrument;
  view.domain = stamp.domain;
  view.catalog = universe.catalog_ref.catalog;
  view.lineage_epoch = stamp.lineage;
  view.version = stamp.view_version;
  view.cut = stamp.cut;
  view.known_depth = stamp.knowledge.occupied;
  view.validity = contracts::Validity::valid;
  view.coverage.status = stamp.knowledge.tail_known_empty ? contracts::Coverage::complete
                                                          : contracts::Coverage::partial;
  view.coverage.scope = "NATIVE_RETAINED_DEPTH_SIDE";
  view.coverage.searched_levels = stamp.knowledge.searched;
  view.coverage.universe = universe.universe_digest;
  return view;
}

// Exact friction per bundle (§6.5). SELL at a better price yields negative friction.
std::optional<ExactSettlement> price_friction(const CompiledUniverse &universe,
                                              const OpportunityRecord &record,
                                              std::span<const AllocatedPrice> references) {
  Rational total;
  if (record.witness.target_leaves.size() != 0) {
    for (const auto &leaf : record.witness.target_leaves.values()) {
      const auto slot = universe.slot(leaf.instrument);
      const auto reference = reference_of(references, leaf.instrument);
      if (!slot || !reference)
        return std::nullopt;
      auto delta = subtract(leaf.price, *reference);
      auto lots = Rational::make(leaf.signed_lots);
      if (!delta || !lots)
        return std::nullopt;
      auto scaled = multiply(lots.value(), universe.instruments[*slot].spec->multiplier);
      auto term = scaled ? multiply(scaled.value(), delta.value())
                         : Result<Rational>::failure(scaled.error());
      auto sum = term ? add(total, term.value()) : Result<Rational>::failure(term.error());
      if (!sum)
        return std::nullopt;
      total = sum.value();
    }
  } else if (record.economics.proportional) {
    const auto slot = universe.slot(record.target);
    if (!slot)
      return std::nullopt;
    const auto qref = reference_quote(universe.instruments[*slot], references);
    if (!qref)
      return std::nullopt;
    auto delta = subtract(record.economics.quote, *qref);
    auto lots = Rational::make(record.economics.signed_target_lots);
    if (!delta || !lots)
      return std::nullopt;
    auto scaled = multiply(lots.value(), record.economics.value_per_quote);
    auto term = scaled ? multiply(scaled.value(), delta.value())
                       : Result<Rational>::failure(scaled.error());
    if (!term)
      return std::nullopt;
    total = term.value();
  } else
    return std::nullopt;
  return ExactSettlement{total, record.economics.currency};
}

// Build the owned planner inputs for one parent: an exact named target
// (TARGET_INSTRUMENT, the original behavior) or every admitted denomination of an exposure
// basis with an exact compiled conversion (TARGET_EXPOSURE).
Result<PlanningMarketInputs, Reason> project_for_parent(TickerPlant &plant,
                                                        const PlantSnapshot &snapshot,
                                                        const ParentContext &context) {
  using Failure = Result<PlanningMarketInputs, Reason>;
  const auto &universe = plant.universe();
  if (!(context.run == universe.settings.run) || !(snapshot.run == context.run)) {
    plant.note(PlantStage::parent_projection, Reason::wrong_run);
    return Failure::failure(Reason::wrong_run);
  }
  const bool exposure = context.mandate == ParentMandate::target_exposure;
  const CompiledConversion *conversion = nullptr;
  // Named target: exact progress and exposure of one target contract in the parent's
  // basis. Either the target's own catalog basis or an exact conversion containing it
  // (ES in LAB:SP500:NANO delivers 100 per contract); any other basis is refused rather
  // than labelling lots with a basis they do not measure.
  Rational named_progress, named_exposure;
  if (exposure) {
    // Only a basis with an admitted exact conversion, and only its own members.
    conversion = universe.conversion(context.basis);
    bool allowed_ok = conversion != nullptr;
    for (const auto &id : context.allowed_instruments)
      allowed_ok = allowed_ok && conversion->member(id) != nullptr;
    if (!allowed_ok) {
      plant.note(PlantStage::parent_projection, Reason::unsupported_target);
      return Failure::failure(Reason::unsupported_target);
    }
    if (context.remaining_progress <= Rational{} || context.choice_limit == 0) {
      plant.note(PlantStage::parent_projection, Reason::illegal_quantum);
      return Failure::failure(Reason::illegal_quantum);
    }
  } else {
    const auto slot = universe.slot(context.target);
    if (!slot || !universe.instruments[*slot].direct_supported || !context.basis.value()) {
      plant.note(PlantStage::parent_projection, Reason::unsupported_target);
      return Failure::failure(Reason::unsupported_target);
    }
    const auto &target = universe.instruments[*slot];
    const auto *converted = universe.conversion(context.basis);
    const auto *member = converted ? converted->member(context.target) : nullptr;
    if (context.basis == target.spec->exposure_basis && target.own_basis_progress) {
      named_progress = *target.own_basis_progress;
      named_exposure = *target.own_basis_progress;
    } else if (member) {
      named_progress = member->progress;
      named_exposure = member->exposure;
    } else {
      plant.note(PlantStage::parent_projection, Reason::unit_mismatch);
      return Failure::failure(Reason::unit_mismatch);
    }
    if (context.remaining_target_lots <= 0 || context.choice_limit == 0) {
      plant.note(PlantStage::parent_projection, Reason::illegal_quantum);
      return Failure::failure(Reason::illegal_quantum);
    }
  }
  // The admission ledger prices job copies at the admitted native-choice bound, so a
  // context asking for more is served at most that many (the rest are omitted and named).
  const std::size_t choice_limit =
      std::min<std::size_t>(context.choice_limit, universe.bounds.admitted.native_choices);

  // Candidate rows: eligible, executable class, the parent's target(s) and side.
  struct Choice {
    const OpportunityRecord *record;
    ExactSettlement friction;
    std::int64_t maximum;
    // Exact basis progress per bundle, and (TARGET_EXPOSURE) the side-adjusted cash
    // value per unit of progress used to compare denominations in one economic unit.
    Rational progress;
    Rational unit_value;
  };
  std::vector<Choice> choices;
  for (const auto *rows : {&snapshot.direct, &snapshot.disseminated, &snapshot.local})
    for (const auto &row : *rows) {
      if (!row.eligible || row.actionability == contracts::Actionability::analytical_only ||
          row.side != context.side || !row.limit)
        continue;
      Rational progress;
      std::int64_t progress_cap = 0;
      Rational unit_value;
      if (exposure) {
        const auto *member = conversion->member(row.target);
        if (!member ||
            (!context.allowed_instruments.empty() &&
             std::find(context.allowed_instruments.begin(), context.allowed_instruments.end(),
                       row.target) == context.allowed_instruments.end()))
          continue;
        // Delivered progress per bundle: catalog progress per contract times q.
        auto per_bundle = multiply(member->progress, Rational::make(row.target_quantum).value());
        auto ratio = per_bundle ? divide(context.remaining_progress, per_bundle.value())
                                : Result<Rational>::failure(per_bundle.error());
        auto cap = ratio ? floor_div(ratio.value().numerator(), ratio.value().denominator())
                         : Result<std::int64_t>::failure(ratio.error());
        // Cash value of one unit of progress at this quote: Q * K / progress-per-contract
        // (USD per nano atom for LAB:SP500:NANO), negated for SELL so lower is better.
        auto value = multiply(row.theoretical, universe.instruments[member->slot].value_per_quote);
        auto per_unit = value ? divide(value.value(), member->progress)
                              : Result<Rational>::failure(value.error());
        if (!cap || !per_unit) {
          plant.note(PlantStage::parent_projection, Reason::overflow);
          return Failure::failure(Reason::overflow);
        }
        progress = per_bundle.value();
        progress_cap = cap.value();
        unit_value = context.side == Side::buy ? per_unit.value()
                                               : subtract(Rational{}, per_unit.value()).value();
      } else {
        if (!(row.target == context.target))
          continue;
        // Exact mandate progress: q target contracts times the per-contract basis
        // progress; whole bundles never exceed the remaining admitted lots (a two-lot
        // bundle cannot fill a one-lot residual).
        auto per_bundle = multiply(named_progress, Rational::make(row.target_quantum).value());
        if (!per_bundle) {
          plant.note(PlantStage::parent_projection, Reason::overflow);
          return Failure::failure(Reason::overflow);
        }
        progress = per_bundle.value();
        progress_cap = context.remaining_target_lots / row.target_quantum;
      }
      const auto maximum = std::min(row.maximum_bundles, progress_cap);
      if (maximum < row.minimum_bundles || maximum <= 0)
        continue;
      const auto friction = price_friction(universe, row, context.admission_prices);
      if (!friction) {
        plant.note(PlantStage::parent_projection, Reason::not_found);
        return Failure::failure(Reason::not_found);
      }
      choices.push_back({&row, *friction, maximum, progress, unit_value});
    }
  // Deterministic full ordering. Named target: side-adjusted quote, exact friction, then
  // the plant's publication order (resources, recipe, tuple) which the snapshot encodes.
  // Exposure basis: quotes and per-bundle friction of different denominations are not
  // comparable, so order only by side-adjusted cash value per unit of progress; equal
  // values keep the plant's publication order (stable sort).
  std::stable_sort(choices.begin(), choices.end(), [&](const Choice &a, const Choice &b) {
    if (exposure)
      return a.unit_value < b.unit_value;
    if (a.record->theoretical != b.record->theoretical)
      return context.side == Side::buy ? a.record->theoretical < b.record->theoretical
                                       : a.record->theoretical > b.record->theoretical;
    return a.friction.amount < b.friction.amount;
  });
  // Choice bound: keep the best known-origin and the best opaque row first (per
  // denomination for an exposure basis, so every admitted denomination stays comparable),
  // then fill in order. This preserves one best row per mode; it does not maximize
  // diversity.
  std::vector<std::size_t> chosen;
  const auto first_of = [&](bool opaque,
                            std::optional<InstrumentId> target) -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < choices.size(); ++i)
      if ((choices[i].record->kind == contracts::OpportunityKind::disseminated_implied) == opaque &&
          (!target || choices[i].record->target == *target))
        return i;
    return std::nullopt;
  };
  const auto keep = [&](std::optional<std::size_t> i) {
    if (i && chosen.size() < choice_limit &&
        std::find(chosen.begin(), chosen.end(), *i) == chosen.end())
      chosen.push_back(*i);
  };
  if (exposure) {
    for (const auto &member : conversion->members)
      for (const bool opaque : {false, true})
        keep(first_of(opaque, member.instrument));
  } else
    for (const bool opaque : {false, true})
      keep(first_of(opaque, std::nullopt));
  for (std::size_t i = 0; i < choices.size() && chosen.size() < choice_limit; ++i)
    keep(i);
  std::sort(chosen.begin(), chosen.end());

  PlanningMarketInputs out;
  out.run = context.run;
  out.parent = context.parent;
  out.parent_version = context.parent_version;
  out.job = context.job;
  out.universe_digest = snapshot.universe_digest;
  out.snapshot_digest = snapshot.digest;
  out.publication_revision = snapshot.publication_revision;
  out.hold_revision = snapshot.hold_revision;
  out.owners = snapshot.owners;
  out.omitted_eligible = choices.size() - chosen.size();
  out.coverage.universe = snapshot.universe_digest;
  // The original BASIC_CL_DEPTH1_V1 named-target scope text is kept verbatim.
  if (!exposure && universe.manifest.label == kBasicSupportLabel)
    out.coverage.scope = "BASIC_CL_DEPTH1_V1 named target; 13 recipes depth one; first " +
                         std::to_string(universe.selection.searched_levels) + " explicit levels";
  else
    out.coverage.scope =
        universe.manifest.label +
        (exposure ? " exposure basis " + std::to_string(context.basis.value()) : " named target") +
        "; composition depth " + std::to_string(universe.selection.composition_depth) + "; first " +
        std::to_string(universe.selection.searched_levels) + " explicit levels";
  out.coverage.searched_levels = universe.selection.searched_levels;
  out.coverage.composition_depth = universe.selection.composition_depth;
  out.coverage.examined = choices.size();
  out.coverage.status = snapshot.aggregate;
  if (out.omitted_eligible != 0) {
    out.coverage.status = contracts::Coverage::partial;
    out.coverage.truncation_reasons.push_back(reason_name(Reason::planner_choice_limit));
  }
  if (snapshot.aggregate != contracts::Coverage::complete)
    out.coverage.truncation_reasons.push_back("DISCOVERY_NOT_COMPLETE");
  std::uint32_t ordinal = 0;
  for (const auto index : chosen) {
    const auto &choice = choices[index];
    const auto &row = *choice.record;
    // Per-action target definition: one instrument for a named target, the row's own
    // denomination for an exposure basis (fees, endpoint and order bounds follow it).
    const auto &target = universe.instruments[*universe.slot(row.target)];
    const auto &fee_policy = target.spec->admission.fee_policy;
    contracts::CandidateView view;
    view.target = row.target;
    view.side = row.side;
    view.theoretical_quote = row.theoretical;
    view.displayed = DisplayedQuote{*row.displayed, row.target};
    view.limit = OrderLimit{*row.limit, row.target};
    view.target_quantum = ContractQty::make(row.target_quantum).value();
    view.maximum_bundles = BundleCount::make(choice.maximum).value();
    const auto signed_q = (row.side == Side::buy ? 1 : -1) * row.target_quantum;
    {
      // Signed exact exposure per bundle in the parent basis: q * per-contract exposure.
      const auto per_contract =
          exposure ? conversion->member(row.target)->exposure : named_exposure;
      auto amount = multiply(per_contract, Rational::make(signed_q).value());
      if (!amount) {
        plant.note(PlantStage::parent_projection, Reason::overflow);
        return Failure::failure(Reason::overflow);
      }
      view.delivered_exposure.push_back(Exposure{amount.value(), context.basis});
    }
    view.delivered_progress = Progress{choice.progress, context.basis};
    view.fee_policy = fee_policy;
    view.friction_policy = kFrictionPolicy;
    auto money = to_money(choice.friction);
    bool rounded = false;
    if (!money) {
      // Ceiling to the 10^-8 grid is conservative even for negative costs; the exact
      // value stays in the companion and is never used for a feasibility proof.
      auto ceiling = round_to_step(choice.friction.amount, Rational::make(1, 100000000).value(),
                                   Rounding::ceil);
      money = ceiling ? to_money({ceiling.value(), choice.friction.unit})
                      : Result<Money>::failure(ceiling.error());
      rounded = true;
      if (!money) {
        plant.note(PlantStage::parent_projection, Reason::overflow);
        return Failure::failure(Reason::overflow);
      }
    }
    view.predicted_friction = money.value();
    for (const auto &use : row.consumption.values())
      view.consumption.push_back({use.key, ContractQty::make(use.lots_per_bundle).value()});
    for (const auto &stamp : row.sources.values())
      view.sources.push_back(view_ref(universe, stamp));
    view.recipe = row.recipe;
    if (row.recipe)
      view.recipe_version = row.recipe_version;
    view.policy_version = universe.settings.settings_revision;
    view.composition_depth = row.composition_depth;
    // The composed chain (outer recipe first) is construction identity: the core keys the
    // view by it (CandidateKey::composed). The chain is empty at depth one or less and
    // names one recipe per level from depth two; validate() below refuses any other shape.
    if (row.composition_depth >= 2)
      for (const auto &recipe : row.composed.values())
        view.composed_recipes.push_back(recipe);
    view.conflict = row.conflict;
    view.evidence = target.spec->evidence;
    view.kind = row.kind;
    view.actionability = row.actionability;
    view.opaque_origins = row.kind == contracts::OpportunityKind::disseminated_implied;
    view.coverage = out.coverage;
    if (const auto check = contracts::validate(view, universe.bounds.admitted); !check) {
      plant.note(PlantStage::parent_projection, Reason::fault);
      return Failure::failure(Reason::fault);
    }
    ActionConstraints constraints;
    constraints.ordinal = ordinal++;
    constraints.minimum_bundles = row.minimum_bundles;
    constraints.maximum_bundles = choice.maximum;
    constraints.maximum_native_order = target.spec->quantity.maximum;
    constraints.lot_quantum = target.spec->quantity.lot_quantum;
    constraints.target_quantum = row.target_quantum;
    constraints.endpoint = target.spec->endpoint;
    constraints.segment = target.spec->segment;
    constraints.mode = view.opaque_origins ? ComponentMode::opaque : ComponentMode::known;
    constraints.conflict = row.conflict;
    constraints.topology_revision = universe.owners[row.owner_index].topology_revision;
    constraints.per_bundle = row.per_bundle;
    constraints.exact_friction = choice.friction;
    constraints.friction_rounded = rounded;
    // Fees use native target contracts (q per bundle), never bundle or leaf counts.
    constraints.fee_contracts_per_bundle = row.target_quantum;
    constraints.fee_policy = fee_policy;
    constraints.kind = row.kind;
    constraints.recipe = row.recipe;
    constraints.recipe_version = row.recipe_version;
    constraints.tuple_ordinal = row.tuple_ordinal;
    constraints.level_rank = row.level_rank;
    constraints.canonical_key = canonical_key(row);
    constraints.composition_depth = row.composition_depth;
    constraints.composed_recipes = row.composed;
    constraints.target = row.target;
    constraints.progress_per_bundle = choice.progress;
    // Resources: residual after known holds at the stamped hold revision (never
    // subtracted again by the planner).
    for (const auto &use : row.consumption.values()) {
      const bool present = std::any_of(out.resources.begin(), out.resources.end(),
                                       [&](const auto &r) { return r.key == use.key; });
      if (present)
        continue;
      contracts::ResourceVersion resource;
      resource.key = use.key;
      for (const auto &stamp : row.sources.values())
        if (stamp.instrument == use.key.instrument)
          resource.view = view_ref(universe, stamp);
      const auto raw = plant.raw_quantity(use.key).value_or(0);
      resource.available =
          ContractQty::make(residual(raw, plant.holds().held(use.key)).available).value();
      out.resources.push_back(resource);
    }
    out.actions.push_back(std::move(view));
    out.constraints.push_back(constraints);
    out.records.push_back(row);
    out.records.back().maximum_bundles = choice.maximum;
  }
  // Selected-universe digest: snapshot, job, hold revision and each action identity.
  std::string buffer;
  CanonicalWriter w(buffer);
  w.begin_object();
  w.key("actions");
  w.begin_array();
  for (const auto &c : out.constraints) {
    w.begin_object();
    w.key("key");
    w.hash(c.canonical_key);
    w.key("maximum");
    w.integer(c.maximum_bundles);
    w.key("ordinal");
    w.unsigned_integer(c.ordinal);
    w.end_object();
  }
  w.end_array();
  w.key("hold_revision");
  w.unsigned_integer(out.hold_revision);
  w.key("job");
  w.id_bytes(context.job.bytes());
  w.key("omitted");
  w.unsigned_integer(out.omitted_eligible);
  w.key("parent");
  w.id_bytes(context.parent.bytes());
  w.key("snapshot");
  w.hash(snapshot.digest);
  w.end_object();
  out.digest = w.digest();
  plant.note(PlantStage::parent_projection,
             out.omitted_eligible ? Reason::planner_choice_limit : Reason::none);
  return out;
}

// Whole-portfolio revalidation at the current cut. Fast path: unchanged owner serials,
// hold revision and view versions. Otherwise each selected action must match a current
// eligible row with identical economics, whose current capacity then applies. The joint
// shared-resource inequality and opaque/lock rules are checked once for the portfolio.
RevalidationOutcome revalidate(TickerPlant &plant, const PlanningMarketInputs &submitted,
                               std::span<const contracts::SelectedAction> selected) {
  RevalidationOutcome out;
  const auto &universe = plant.universe();
  const auto &current = plant.current();
  out.publication_revision = current.publication_revision;
  out.hold_revision = plant.holds().revision();
  const auto reject = [&](Reason reason, std::string path) {
    out.accepted = false;
    out.reason = reason;
    out.path = std::move(path);
    out.current.clear();
    plant.note(PlantStage::portfolio_revalidation, reason);
    return out;
  };
  if (!(submitted.run == universe.settings.run) ||
      !(submitted.universe_digest == universe.universe_digest))
    return reject(Reason::wrong_run, "/run");
  bool fast = submitted.hold_revision == plant.holds().revision();
  std::vector<PortfolioEntry> entries;
  std::vector<std::uint32_t> seen;
  out.current.reserve(selected.size());
  for (const auto &action : selected) {
    const auto path = "/selected/" + std::to_string(action.action_ordinal);
    if (action.action_ordinal >= submitted.records.size() ||
        std::find(seen.begin(), seen.end(), action.action_ordinal) != seen.end())
      return reject(Reason::not_found, path);
    seen.push_back(action.action_ordinal);
    if (action.bundles.value() == 0)
      continue;
    const auto &record = submitted.records[action.action_ordinal];
    const auto &owner = plant.adapter().owner(record.owner_index);
    if (!owner.currently_available)
      return reject(owner.reason == Reason::none ? Reason::owner_unavailable : owner.reason, path);
    // A changed lineage always rejects; it is never rewritten into a new identity.
    if (owner.lineage != record.target_stamp.lineage)
      return reject(Reason::source_version_changed, path);
    const auto &submitted_owner = submitted.owners[record.owner_index];
    bool unchanged = fast && submitted_owner.availability_serial == owner.availability_serial;
    for (const auto &stamp : record.sources.values()) {
      const auto slot = universe.slot(stamp.instrument);
      if (!slot)
        return reject(Reason::fault, path);
      const auto &copy = plant.adapter().instrument(*slot);
      const auto version = stamp.domain == contracts::BookDomain::explicit_book
                               ? copy.explicit_version
                               : copy.implied_version;
      unchanged = unchanged && version == stamp.view_version;
    }
    // Locate the current row with identical economics (always required: the current
    // publication also carries the current cross/lock masks).
    const OpportunityRecord *now = nullptr;
    for (const auto *rows : {&current.direct, &current.disseminated, &current.local})
      for (const auto &row : *rows)
        if (same_action(row, record))
          now = &row;
    if (!now)
      return reject(Reason::source_version_changed, path);
    if (!now->eligible)
      return reject(now->reason, path);
    if (unchanged && now->maximum_bundles < record.maximum_bundles)
      // Unchanged inputs cannot shrink capacity; disagreement is an invariant fault.
      return reject(Reason::fault, path);
    fast = fast && unchanged;
    out.current.push_back(*now);
  }
  // Joint feasibility against raw B and current total H, once for the whole portfolio.
  std::size_t index = 0;
  for (const auto &action : selected) {
    if (action.bundles.value() == 0)
      continue;
    entries.push_back({&out.current[index++], action.bundles.value()});
  }
  const auto lookup = [](const void *context, const contracts::PrimitiveResourceKey &key) {
    return static_cast<const TickerPlant *>(context)->raw_quantity(key);
  };
  if (const auto reason = check_portfolio(entries, plant.holds(), lookup, &plant);
      reason != Reason::none)
    return reject(reason, "/portfolio");
  out.accepted = true;
  out.reason = Reason::none;
  out.fast_path = fast;
  plant.note(PlantStage::portfolio_revalidation, Reason::none, fast);
  return out;
}

// Field-wise equality (the component chain compares element by element).
bool ConstructionKey::operator==(const ConstructionKey &other) const noexcept {
  if (!(target == other.target) || side != other.side || kind != other.kind ||
      recipe != other.recipe || composition_depth != other.composition_depth ||
      composed.size() != other.composed.size())
    return false;
  for (std::size_t i = 0; i < composed.size(); ++i)
    if (!(composed[i] == other.composed[i]))
      return false;
  return true;
}

// Copy the construction-identifying fields of one record.
ConstructionKey construction_key(const OpportunityRecord &record) {
  ConstructionKey key;
  key.target = record.target;
  key.side = record.side;
  key.kind = record.kind;
  key.recipe = record.recipe;
  key.composition_depth = record.composition_depth;
  key.composed = record.composed;
  return key;
}

// First action per (target, side); `records` is index-aligned with `actions`.
std::vector<std::uint32_t> best_per_target(const PlanningMarketInputs &inputs) {
  std::vector<std::uint32_t> out;
  for (std::uint32_t i = 0; i < inputs.records.size(); ++i) {
    const auto &row = inputs.records[i];
    const bool seen = std::any_of(out.begin(), out.end(), [&](std::uint32_t j) {
      return inputs.records[j].target == row.target && inputs.records[j].side == row.side;
    });
    if (!seen)
      out.push_back(i);
  }
  return out;
}

// First action per construction key (bounded by the admitted choice count, so the
// quadratic scan is at most a few hundred comparisons).
std::vector<std::uint32_t> best_per_construction(const PlanningMarketInputs &inputs) {
  std::vector<std::uint32_t> out;
  std::vector<ConstructionKey> keys;
  for (std::uint32_t i = 0; i < inputs.records.size(); ++i) {
    auto key = construction_key(inputs.records[i]);
    if (std::find(keys.begin(), keys.end(), key) != keys.end())
      continue;
    keys.push_back(std::move(key));
    out.push_back(i);
  }
  return out;
}

// Set difference of executable canonical identities, previous minus current.
std::vector<WithdrawnAction> withdrawn_actions(const PlantSnapshot &previous,
                                               const PlantSnapshot &current) {
  const auto offered = [](const OpportunityRecord &row) {
    return row.eligible && row.limit &&
           row.actionability != contracts::Actionability::analytical_only;
  };
  std::vector<ContentHash> now;
  for (const auto *rows : {&current.direct, &current.disseminated, &current.local})
    for (const auto &row : *rows)
      if (offered(row))
        now.push_back(canonical_key(row));
  std::sort(now.begin(), now.end());
  std::vector<WithdrawnAction> out;
  for (const auto *rows : {&previous.direct, &previous.disseminated, &previous.local})
    for (const auto &row : *rows) {
      if (!offered(row))
        continue;
      auto key = canonical_key(row);
      if (!std::binary_search(now.begin(), now.end(), key))
        out.push_back({key, construction_key(row)});
    }
  return out;
}

} // namespace atlas::implied
