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

// Build the owned planner inputs for one exact named-target parent.
Result<PlanningMarketInputs, Reason> project_for_parent(TickerPlant &plant,
                                                        const PlantSnapshot &snapshot,
                                                        const ParentContext &context) {
  using Failure = Result<PlanningMarketInputs, Reason>;
  const auto &universe = plant.universe();
  if (!(context.run == universe.settings.run) || !(snapshot.run == context.run)) {
    plant.note(PlantStage::parent_projection, Reason::wrong_run);
    return Failure::failure(Reason::wrong_run);
  }
  const auto slot = universe.slot(context.target);
  if (!slot || !universe.instruments[*slot].direct_supported || !context.basis.value()) {
    plant.note(PlantStage::parent_projection, Reason::unsupported_target);
    return Failure::failure(Reason::unsupported_target);
  }
  if (context.remaining_target_lots <= 0 || context.choice_limit == 0) {
    plant.note(PlantStage::parent_projection, Reason::illegal_quantum);
    return Failure::failure(Reason::illegal_quantum);
  }
  const auto &target = universe.instruments[*slot];
  // The admission ledger prices job copies at the admitted native-choice bound, so a
  // context asking for more is served at most that many (the rest are omitted and named).
  const std::size_t choice_limit =
      std::min<std::size_t>(context.choice_limit, universe.bounds.admitted.native_choices);

  // Candidate rows: eligible, executable class, exact named target and side.
  struct Choice {
    const OpportunityRecord *record;
    ExactSettlement friction;
    std::int64_t maximum;
  };
  std::vector<Choice> choices;
  for (const auto *rows : {&snapshot.direct, &snapshot.disseminated, &snapshot.local})
    for (const auto &row : *rows) {
      if (!row.eligible || row.actionability == contracts::Actionability::analytical_only ||
          !(row.target == context.target) || row.side != context.side || !row.limit)
        continue;
      // Exact mandate progress: whole bundles advancing q target lots, never above the
      // remaining admitted lots (a two-lot bundle cannot fill a one-lot residual).
      const auto progress_cap = context.remaining_target_lots / row.target_quantum;
      const auto maximum = std::min(row.maximum_bundles, progress_cap);
      if (maximum < row.minimum_bundles || maximum <= 0)
        continue;
      const auto friction = price_friction(universe, row, context.admission_prices);
      if (!friction) {
        plant.note(PlantStage::parent_projection, Reason::not_found);
        return Failure::failure(Reason::not_found);
      }
      choices.push_back({&row, *friction, maximum});
    }
  // Deterministic full ordering: side-adjusted quote, exact friction, then the plant's
  // publication order (resources, recipe, tuple) which the snapshot already encodes.
  std::stable_sort(choices.begin(), choices.end(), [&](const Choice &a, const Choice &b) {
    if (a.record->theoretical != b.record->theoretical)
      return context.side == Side::buy ? a.record->theoretical < b.record->theoretical
                                       : a.record->theoretical > b.record->theoretical;
    return a.friction.amount < b.friction.amount;
  });
  // Choice bound: keep the best known-origin and the best opaque row first, then fill in
  // order. This preserves one best-price row per mode; it does not maximize diversity.
  std::vector<std::size_t> chosen;
  const auto first_of = [&](bool opaque) -> std::optional<std::size_t> {
    for (std::size_t i = 0; i < choices.size(); ++i)
      if ((choices[i].record->kind == contracts::OpportunityKind::disseminated_implied) == opaque)
        return i;
    return std::nullopt;
  };
  for (const bool opaque : {false, true})
    if (const auto i = first_of(opaque); i && chosen.size() < choice_limit)
      chosen.push_back(*i);
  for (std::size_t i = 0; i < choices.size() && chosen.size() < choice_limit; ++i)
    if (std::find(chosen.begin(), chosen.end(), i) == chosen.end())
      chosen.push_back(i);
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
  out.coverage.scope = "BASIC_CL_DEPTH1_V1 named target; 13 recipes depth one; first " +
                       std::to_string(universe.selection.searched_levels) + " explicit levels";
  out.coverage.searched_levels = universe.selection.searched_levels;
  out.coverage.composition_depth = 1;
  out.coverage.examined = choices.size();
  out.coverage.status = snapshot.aggregate;
  if (out.omitted_eligible != 0) {
    out.coverage.status = contracts::Coverage::partial;
    out.coverage.truncation_reasons.push_back(reason_name(Reason::planner_choice_limit));
  }
  if (snapshot.aggregate != contracts::Coverage::complete)
    out.coverage.truncation_reasons.push_back("DISCOVERY_NOT_COMPLETE");
  const auto &fee_policy = target.spec->admission.fee_policy;
  std::uint32_t ordinal = 0;
  for (const auto index : chosen) {
    const auto &choice = choices[index];
    const auto &row = *choice.record;
    contracts::CandidateView view;
    view.target = row.target;
    view.side = row.side;
    view.theoretical_quote = row.theoretical;
    view.displayed = DisplayedQuote{*row.displayed, row.target};
    view.limit = OrderLimit{*row.limit, row.target};
    view.target_quantum = ContractQty::make(row.target_quantum).value();
    view.maximum_bundles = BundleCount::make(choice.maximum).value();
    const auto signed_q = (row.side == Side::buy ? 1 : -1) * row.target_quantum;
    view.delivered_exposure.push_back(Exposure{Rational::make(signed_q).value(), context.basis});
    view.delivered_progress = Progress{Rational::make(row.target_quantum).value(), context.basis};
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

} // namespace atlas::implied
