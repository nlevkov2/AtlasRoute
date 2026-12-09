// Cold legal-recipe compiler for the basic ticker plant (ticker-plant spec §§3, 5, 6.3, 11.1).
//
// Purpose and ownership
//   Ticker/reference owner, core thread, run admission only. Produces the immutable
//   `CompiledUniverse` the plant evaluates against for the whole run. Nothing here reads
//   market state, mutates a catalog, or repairs an inconsistent declaration: any failed
//   proof refuses admission atomically with a structured ValidationError.
//
// Proof obligations implemented here (all exact, no floating point)
//   * Legal intersection: target `legal_recipes` ∩ recipe declaration ∩ profile
//     `native_recipes` ∩ allowed constructions ∩ the 13-record support set ∩ depth one.
//   * Definition closure: every target/source exists at its declared definition version,
//     lives on the same segment/endpoint/currency and the same owning incremental channel,
//     and that channel's selected allowlist contains it.
//   * Exposure: sum_j s[j]*n[j]*a[source j] == s*q*a[target] over dated factors.
//   * Quote: an affine policy's sources and side lists match the recipe and its weights
//     are the proportional w[j]/D == sigma[j]*n[j]/q; recipe 7's OUTRIGHT classification
//     is replaced by a compiled inverse of the validated strategy identity, never by an
//     empty outright formula evaluated as zero.
//   * Allocation: an implied, source-economics-preserving policy licensed for the target,
//     with private scale at least the target's price scale.
//   * Value: a target is proportional only if ratio[i]*multiplier[i] == K*w[i]/D for every
//     leg in one currency; outrights have K = multiplier.
//
// Bounds
//   Label/tuple topology bounds and the byte envelope are computed from admitted counts
//   and actual sizeof costs; an envelope exceeding the budget refuses MEMORY_ADMISSION.
#include <algorithm>
#include <atlas/contracts/financial.hpp>
#include <atlas/implied/canonical.hpp>
#include <atlas/implied/reference_compiler.hpp>
// The plant defines its own storage; admission prices it through TickerPlant::account.
#include <atlas/implied/ticker_plant.hpp>
#include <map>
#include <set>

namespace atlas::implied {
namespace {

using Failure = Result<std::shared_ptr<const CompiledUniverse>, ValidationError>;

// The exact 13 declared records of the basic increment (§3.1).
constexpr std::uint32_t kBasicRecipes[] = {1, 2, 3, 4, 5, 6, 7, 27, 28, 47, 48, 49, 50};

// Return whether a recipe ID belongs to the basic support set.
bool basic_recipe(RecipeId id) {
  return std::find(std::begin(kBasicRecipes), std::end(kBasicRecipes), id.value()) !=
         std::end(kBasicRecipes);
}

// Build a structured admission error with the recipe/instrument path it concerns.
ValidationError error(std::string code, std::string path, std::string detail) {
  return ValidationError{std::move(code), std::move(path), std::move(detail)};
}

// Signed unit of a side: BUY is +1, SELL is -1.
std::int64_t sign_of(Side side) { return side == Side::buy ? 1 : -1; }

// Find a quote policy by identity; nullptr when it is not declared.
const QuotePolicy *find_quote(const CatalogData &data, QuotePolicyId id) {
  for (const auto &policy : data.quotes)
    if (policy.id == id)
      return &policy;
  return nullptr;
}

// Find an allocation policy by identity; nullptr when it is not declared.
const AllocationPolicy *find_allocation(const CatalogData &data, AllocationPolicyId id) {
  for (const auto &policy : data.allocations)
    if (policy.id == id)
      return &policy;
  return nullptr;
}

// Find a recipe declaration by identity; nullptr when it is not declared.
const RecipeSpec *find_recipe(const CatalogData &data, RecipeId id) {
  for (const auto &recipe : data.recipes)
    if (recipe.id == id)
      return &recipe;
  return nullptr;
}

// Find an execution profile by identity; nullptr when it is not declared.
const ExecutionProfile *find_profile(const CatalogData &data, ProfileId id) {
  for (const auto &profile : data.profiles)
    if (profile.id == id)
      return &profile;
  return nullptr;
}

// Render a recipe path for errors, e.g. "/recipes/7/quote_policy".
std::string recipe_path(RecipeId id, const char *field) {
  return "/recipes/" + std::to_string(id.value()) + field;
}

// Flatten one native lot of an instrument over dated factors. The catalog already
// derived `flattened_exposure` with checked products; this maps each leaf instrument to
// its declared factor and refuses a leaf that has no factor rather than inventing a unit.
Result<FactorDelta> exposure_of(const InstrumentSpec &spec,
                                const std::map<InstrumentId, FactorId> &factors) {
  FactorDelta raw;
  for (const auto &leaf : spec.flattened_exposure) {
    const auto found = factors.find(leaf.instrument);
    if (found == factors.end())
      return Result<FactorDelta>::failure(NumericError::unit_mismatch);
    auto amount = Rational::make(leaf.signed_contract_ratio);
    if (!amount || !raw.try_push({found->second, amount.value()}))
      return Result<FactorDelta>::failure(NumericError::capacity);
  }
  return normalize_sparse(raw);
}

// Scale a factor delta by an integer with checked arithmetic.
Result<FactorDelta> scale(const FactorDelta &delta, std::int64_t multiplier) {
  FactorDelta out;
  auto factor = Rational::make(multiplier);
  if (!factor)
    return Result<FactorDelta>::failure(factor.error());
  for (const auto &entry : delta.values()) {
    auto product = multiply(entry.amount, factor.value());
    if (!product)
      return Result<FactorDelta>::failure(product.error());
    if (!out.try_push({entry.key, product.value()}))
      return Result<FactorDelta>::failure(NumericError::capacity);
  }
  return out;
}

// Add two sparse deltas exactly (concatenate then normalize with checked sums).
Result<FactorDelta> add_delta(const FactorDelta &a, const FactorDelta &b) {
  FactorDelta merged = a;
  for (const auto &entry : b.values())
    if (!merged.try_push(entry))
      return Result<FactorDelta>::failure(NumericError::capacity);
  return normalize_sparse(merged);
}

// Compare two normalized deltas exactly.
bool equal_delta(const FactorDelta &a, const FactorDelta &b) {
  if (a.size() != b.size())
    return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (!(a[i].key == b[i].key) || a[i].amount != b[i].amount)
      return false;
  return true;
}

// Number of nonnegative count vectors over `levels` positions summing to `units`:
// C(units+levels-1, levels-1). This is the exact label topology for one requirement.
std::uint64_t count_vectors(std::uint64_t units, std::uint64_t levels) {
  if (levels == 0)
    return 0;
  std::uint64_t result = 1;
  for (std::uint64_t i = 1; i <= units; ++i)
    result = result * (levels - 1 + i) / i;
  return result;
}

// Prove the proportional value identity for a target instrument (§6.3): an outright has
// K = multiplier; an affine strategy needs ratio[i]*mult[i] == K*w[i]/D for every leg,
// one currency and zero constant. Returns false (unsupported) rather than guessing.
bool prove_value(const CatalogData &data, const Catalog &catalog, CompiledInstrument &out) {
  const auto &spec = *out.spec;
  const auto *policy = find_quote(data, spec.quote_policy);
  if (!policy)
    return false;
  if (spec.legs.empty()) {
    if (!std::holds_alternative<OutrightQuote>(policy->parameters))
      return false;
    out.proportional = true;
    out.value_per_quote = spec.multiplier;
    out.quote_legs = {};
    out.quote_weights = {};
    (void)out.quote_legs.try_push(spec.id);
    (void)out.quote_weights.try_push(Rational::make(1).value());
    out.quote_constant = Rational{};
    out.quote_divisor = Rational::make(1).value();
    return true;
  }
  const auto *affine = std::get_if<AffineQuote>(&policy->parameters);
  if (!affine || affine->constant != Rational{} || affine->divisor <= Rational{} ||
      affine->sources.size() != spec.legs.size() || spec.legs.size() > kMaxRecipeSources)
    return false;
  std::optional<Rational> k;
  BoundedVector<InstrumentId, kMaxRecipeSources> legs;
  BoundedVector<Rational, kMaxRecipeSources> weights;
  for (std::size_t i = 0; i < affine->sources.size(); ++i) {
    const auto leg = std::find_if(spec.legs.begin(), spec.legs.end(), [&](const auto &l) {
      return l.instrument == affine->sources[i];
    });
    const auto *leg_spec = catalog.find(affine->sources[i]);
    if (leg == spec.legs.end() || !leg_spec || leg_spec->currency != spec.currency ||
        affine->weights[i] == Rational{})
      return false;
    // ratio*multiplier == K*w/D  =>  K == ratio*multiplier*D/w.
    auto ratio = Rational::make(leg->signed_contract_ratio);
    if (!ratio)
      return false;
    auto numerator = multiply(ratio.value(), leg_spec->multiplier);
    if (!numerator)
      return false;
    auto scaled = multiply(numerator.value(), affine->divisor);
    if (!scaled)
      return false;
    auto candidate = divide(scaled.value(), affine->weights[i]);
    if (!candidate || candidate.value() <= Rational{})
      return false;
    if (k && *k != candidate.value())
      return false;
    k = candidate.value();
    (void)legs.try_push(affine->sources[i]);
    (void)weights.try_push(affine->weights[i]);
  }
  out.proportional = true;
  out.value_per_quote = *k;
  out.quote_legs = legs;
  out.quote_weights = weights;
  out.quote_constant = affine->constant;
  out.quote_divisor = affine->divisor;
  return true;
}

// Days since 1970-01-01 for a proleptic Gregorian civil date (Howard Hinnant's method).
std::int64_t days_from_civil(std::int64_t y, unsigned m, unsigned d) {
  y -= m <= 2 ? 1 : 0;
  const std::int64_t era = (y >= 0 ? y : y - 399) / 400;
  const auto yoe = static_cast<unsigned>(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? static_cast<unsigned>(-3) : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + static_cast<std::int64_t>(doe) - 719468;
}

// Write the canonical projection of one compiled recipe (sorted keys).
void write_recipe(CanonicalWriter &w, const CompiledBasicRecipe &r) {
  w.begin_object();
  w.key("allocation_policy");
  w.unsigned_integer(r.allocation_policy.value());
  w.key("constant");
  w.rational(r.constant);
  w.key("direction");
  w.string(r.direction == Composition::in ? "IN" : "OUT");
  w.key("divisor");
  w.rational(r.divisor);
  w.key("id");
  w.unsigned_integer(r.id.value());
  w.key("inverse_kernel");
  w.boolean(r.inverse_kernel);
  w.key("max_tuples");
  w.unsigned_integer(r.max_tuples);
  w.key("native_eligible");
  w.boolean(r.native_eligible);
  w.key("private_scale");
  w.unsigned_integer(r.private_scale);
  w.key("quote_policy");
  w.unsigned_integer(r.quote_policy.value());
  w.key("side");
  w.string(r.side == Side::buy ? "BUY" : "SELL");
  w.key("sources");
  w.begin_array();
  for (const auto &s : r.sources.values()) {
    w.begin_object();
    w.key("definition_version");
    w.unsigned_integer(s.definition_version);
    w.key("instrument");
    w.id_bytes(s.instrument.bytes());
    w.key("quantity");
    w.integer(s.quantity);
    w.key("transaction_side");
    w.string(s.transaction_side == Side::buy ? "BUY" : "SELL");
    w.key("weight");
    w.rational(s.weight);
    w.end_object();
  }
  w.end_array();
  w.key("target");
  w.id_bytes(r.target.bytes());
  w.key("target_quantum");
  w.integer(r.target_quantum);
  w.key("version");
  w.unsigned_integer(r.version);
  w.end_object();
}

} // namespace

// Return the 13 declared records of the basic CL depth-one selection.
SupportSelection basic_cl_selection() {
  SupportSelection selection;
  for (const auto id : kBasicRecipes)
    selection.recipes.push_back(RecipeId{id});
  return selection;
}

// Parse an exact `YYYY-MM-DDTHH:MM:SSZ` instant; anything else is a parse error rather
// than a guessed timezone or fractional second.
Result<std::int64_t> parse_utc_ns(std::string_view text) noexcept {
  if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' ||
      text[16] != ':' || text[19] != 'Z')
    return Result<std::int64_t>::failure(NumericError::parse);
  const auto number = [&](std::size_t at, std::size_t width, std::int64_t &out) {
    out = 0;
    for (std::size_t i = at; i < at + width; ++i) {
      if (text[i] < '0' || text[i] > '9')
        return false;
      out = out * 10 + (text[i] - '0');
    }
    return true;
  };
  std::int64_t y, mo, d, h, mi, s;
  if (!number(0, 4, y) || !number(5, 2, mo) || !number(8, 2, d) || !number(11, 2, h) ||
      !number(14, 2, mi) || !number(17, 2, s) || mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 ||
      mi > 59 || s > 59)
    return Result<std::int64_t>::failure(NumericError::parse);
  const auto days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
  const std::int64_t seconds = days * 86400 + h * 3600 + mi * 60 + s;
  return checked_mul(seconds, 1'000'000'000);
}

// Resolve a compiled slot by identity.
std::optional<std::uint16_t> CompiledUniverse::slot(InstrumentId id) const noexcept {
  const auto found =
      std::lower_bound(instruments.begin(), instruments.end(), id,
                       [](const auto &row, InstrumentId key) { return row.id < key; });
  if (found == instruments.end() || !(found->id == id))
    return std::nullopt;
  return found->slot;
}

// Compile the immutable basic universe; see the file header for every proof applied.
Result<std::shared_ptr<const CompiledUniverse>, ValidationError>
compile(std::shared_ptr<const Catalog> catalog, const CatalogRef &catalog_ref,
        const EffectiveSettings &settings, const SupportSelection &selection,
        const PlantBounds &bounds) {
  if (!catalog)
    return Failure::failure(error("DEFINITION_MISSING", "/catalog", "no admitted catalog"));
  const auto &data = catalog->definitions();
  // Identity checks: the compiled universe must name exactly the admitted bundle.
  if (!(data.epoch == catalog_ref.catalog) || !catalog_ref.run.valid() ||
      !(catalog_ref.run == settings.run))
    return Failure::failure(
        error("DEFINITION_CONFLICT", "/catalog_ref", "catalog epoch or run does not match"));
  if (settings.settings_revision == 0 || settings.conflict_prefix == 0 || settings.owners.empty())
    return Failure::failure(
        error("UNSUPPORTED_CONSTRUCTION", "/settings",
              "nonzero settings revision, conflict prefix and owners required"));
  if (selection.composition_depth != 1 || selection.searched_levels == 0 ||
      selection.searched_levels > kMaxSearchedLevels ||
      selection.searched_levels > bounds.admitted.searched_levels)
    return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", "/selection",
                                  "basic support is depth one with 1..5 searched levels"));
  if (bounds.snapshot_handles == 0 || bounds.publication_slots < 2 || bounds.fairness_tuples == 0 ||
      bounds.fairness_checks == 0 || bounds.refresh_tuples == 0)
    return Failure::failure(
        error("MEMORY_ADMISSION", "/bounds", "nonzero handle/slot/work bounds"));

  auto universe = std::make_shared<CompiledUniverse>();
  universe->catalog = catalog;
  universe->catalog_ref = catalog_ref;
  universe->settings = settings;
  universe->selection = selection;
  universe->bounds = bounds;
  universe->manifest.label = kBasicSupportLabel;
  universe->manifest.profile = selection.profile;

  const auto *profile = find_profile(data, selection.profile);
  if (!profile)
    return Failure::failure(
        error("PROFILE_MISMATCH", "/selection/profile", "profile not declared"));

  // Exclusions are always listed: the basic support never claims the whole profile.
  const std::pair<const char *, const char *> exclusions[] = {
      {"recipe 8", "EA deferred: quantity (3,2,1) differs from quote weights"},
      {"recipes 9-11", "strips deferred: average quotation and long frontiers"},
      {"recipe 12", "AI deferred: same-tick/leg-count/no-recursion gates"},
      {"recipes 13-15", "mixed-tick patterns deferred: private precision/source improvement"},
      {"recipes 16-25", "option shapes deferred: RFQ activation and UDS barriers"},
      {"recipe 26", "basket deferred"},
      {"recipes 31-32", "BF from two direct calendars deferred: joint calendar economics"},
      {"all other undeclared selections", "outside BASIC_CL_DEPTH1_V1"}};
  for (const auto &[scope, reason] : exclusions)
    universe->manifest.exclusions.push_back({scope, reason});

  // A full-profile request needs results the basic support cannot produce.
  if (selection.require_full_profile)
    for (const auto id : profile->native_recipes)
      if (!basic_recipe(id)) {
        if (!selection.analytic_partial)
          return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, ""),
                                        "full FUTURES_BASE profile requires unsupported recipe"));
        universe->manifest.partial = true;
      }

  std::map<InstrumentId, FactorId> factors;
  for (const auto &factor : data.factors)
    factors.emplace(factor.dated_instrument, factor.id);

  // Resolve owner bindings: channel -> allowlist set.
  std::map<std::uint32_t, std::set<InstrumentId>> allowlists;
  for (const auto &owner : settings.owners) {
    if (owner.channel.value() == 0 ||
        !allowlists
             .emplace(owner.channel.value(),
                      std::set<InstrumentId>(owner.allowlist.begin(), owner.allowlist.end()))
             .second)
      return Failure::failure(
          error("OWNER_MISMATCH", "/settings/owners", "duplicate or zero owner"));
  }

  // Recipes are compiled in recipe-ID order; duplicates are an admission error.
  std::vector<RecipeId> requested = selection.recipes;
  std::sort(requested.begin(), requested.end());
  if (std::adjacent_find(requested.begin(), requested.end()) != requested.end() ||
      requested.empty())
    return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", "/selection/recipes",
                                  "nonempty selection without duplicates required"));

  std::set<InstrumentId> involved;
  std::vector<CompiledBasicRecipe> recipes;
  for (const auto id : requested) {
    // Unsupported, undeclared or profile-excluded records refuse a required selection
    // and are only recorded as exclusions in an explicitly analytic partial admission.
    const auto exclude = [&](std::string code, std::string field, std::string detail) -> bool {
      if (!selection.analytic_partial)
        return false;
      universe->manifest.partial = true;
      universe->manifest.exclusions.push_back(
          {"recipe " + std::to_string(id.value()), code + ": " + detail});
      (void)field;
      return true;
    };
    const auto *recipe = find_recipe(data, id);
    if (!recipe || !basic_recipe(id)) {
      if (exclude("UNSUPPORTED_CONSTRUCTION", "", "not in BASIC_CL_DEPTH1_V1"))
        continue;
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, ""),
                                    recipe ? "outside BASIC_CL_DEPTH1_V1" : "recipe not declared"));
    }
    const auto *target = catalog->find(recipe->target);
    if (!target)
      return Failure::failure(
          error("DEFINITION_MISSING", recipe_path(id, "/target"), "target definition absent"));
    if (std::find(target->legal_recipes.begin(), target->legal_recipes.end(), id) ==
        target->legal_recipes.end()) {
      if (exclude("UNSUPPORTED_CONSTRUCTION", "", "not in target legal_recipes"))
        continue;
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, "/target"),
                                    "recipe is not in the target's legal_recipes"));
    }
    if (std::find(profile->native_recipes.begin(), profile->native_recipes.end(), id) ==
            profile->native_recipes.end() ||
        std::find(profile->allowed_constructions.begin(), profile->allowed_constructions.end(),
                  recipe->direction) == profile->allowed_constructions.end()) {
      if (exclude("PROFILE_MISMATCH", "", "not admitted by the selected profile"))
        continue;
      return Failure::failure(error("PROFILE_MISMATCH", recipe_path(id, ""),
                                    "profile native list/constructions do not admit recipe"));
    }
    if ((recipe->direction != Composition::in && recipe->direction != Composition::out) ||
        recipe->local_depth != 1 || recipe->local_depth > selection.composition_depth)
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, "/direction"),
                                    "basic support is IN/OUT at local depth one"));
    if (std::find(recipe->state_gates.begin(), recipe->state_gates.end(), TradingState::open) ==
        recipe->state_gates.end())
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, "/state_gates"),
                                    "OPEN state gate required"));
    if (recipe->sources.empty() || recipe->sources.size() > kMaxRecipeSources)
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", recipe_path(id, "/sources"),
                                    "basic arity is one to four source instruments"));
    if (recipe->version == 0 || target->definition_version == 0)
      return Failure::failure(error("DEFINITION_CONFLICT", recipe_path(id, "/version"),
                                    "zero recipe or definition version"));
    if (recipe->target_quantum <= 0 || target->quantity.lot_quantum <= 0 ||
        recipe->target_quantum % target->quantity.lot_quantum != 0)
      return Failure::failure(error("ILLEGAL_QUANTUM", recipe_path(id, "/target_quantum"),
                                    "target quantum must be a positive lot-quantum multiple"));
    if (target->quantity.domain != QuantityDomain::contract)
      return Failure::failure(error("UNIT_MISMATCH", recipe_path(id, "/target"),
                                    "basic support is native contract quantities"));

    CompiledBasicRecipe out;
    out.id = id;
    out.version = recipe->version;
    out.target = recipe->target;
    out.side = recipe->side;
    out.direction = recipe->direction;
    out.target_quantum = recipe->target_quantum;
    out.quote_policy = recipe->quote_policy;
    out.allocation_policy = recipe->allocation_policy;
    out.native_eligible = recipe->native_eligible;
    out.displayed_eligible = recipe->displayed_eligible;
    out.publication = recipe->publication_policy;

    // Source closure, side and quantity checks.
    std::set<InstrumentId> seen;
    bool eligibility = !recipe->require_definition_eligibility || target->lab_implied_eligibility;
    for (std::size_t j = 0; j < recipe->sources.size(); ++j) {
      const auto &source = recipe->sources[j];
      const auto path = recipe_path(id, "/sources/") + std::to_string(j);
      const auto *spec = catalog->find(source.instrument);
      if (!spec)
        return Failure::failure(error("DEFINITION_MISSING", path, "source definition absent"));
      if (source.instrument == recipe->target)
        return Failure::failure(error("SELF_SUPPORT", path, "target cannot support itself"));
      if (!seen.insert(source.instrument).second) {
        // Opposite-side reuse would net consumption; same-side repeated records are
        // already restricted by the catalog. Either is refused in the basic increment.
        const bool opposing = std::any_of(
            recipe->sources.begin(), recipe->sources.begin() + static_cast<std::ptrdiff_t>(j),
            [&](const auto &prior) {
              return prior.instrument == source.instrument && prior.side != source.side;
            });
        return Failure::failure(error(opposing ? "OPPOSING_SOURCE_USE" : "UNSUPPORTED_CONSTRUCTION",
                                      path, "repeated source instrument"));
      }
      if (source.definition_version != spec->definition_version)
        return Failure::failure(
            error("DEFINITION_CONFLICT", path,
                  "recipe source version differs from the admitted definition"));
      if (source.quantity <= 0 || source.quantity > kMaxSourceMultiplicity ||
          spec->quantity.lot_quantum <= 0 || source.quantity % spec->quantity.lot_quantum != 0)
        return Failure::failure(
            error("ILLEGAL_QUANTUM", path, "basic multiplicity is 1..2 whole source lots"));
      if (spec->quantity.domain != QuantityDomain::contract || spec->segment != target->segment ||
          spec->endpoint != target->endpoint || spec->currency != target->currency)
        return Failure::failure(error(
            "UNIT_MISMATCH", path, "segment, endpoint, currency and quantity domain must agree"));
      if (spec->layout_channel != target->layout_channel)
        return Failure::failure(
            error("OWNER_MISMATCH", path, "target and sources must share one owning channel"));
      eligibility =
          eligibility && (!recipe->require_definition_eligibility || spec->lab_implied_eligibility);
      CompiledSource compiled;
      compiled.instrument = source.instrument;
      compiled.quantity = source.quantity;
      compiled.transaction_side = source.side;
      // A BUY transaction lifts the resting SELL side and vice versa.
      compiled.resting_side = source.side == Side::buy ? Side::sell : Side::buy;
      compiled.definition_version = source.definition_version;
      (void)out.sources.try_push(compiled);
      involved.insert(source.instrument);
    }
    out.eligibility_ok = eligibility;
    involved.insert(recipe->target);

    // Owner binding: the owning channel must be selected and allowlist every member.
    const auto owner = allowlists.find(target->layout_channel.value());
    if (owner == allowlists.end() || !owner->second.count(recipe->target) ||
        std::any_of(out.sources.values().begin(), out.sources.values().end(),
                    [&](const auto &s) { return !owner->second.count(s.instrument); }))
      return Failure::failure(error("OWNER_MISMATCH", recipe_path(id, "/owner"),
                                    "owning channel not selected or allowlist incomplete"));

    // Exposure proof over dated factors: sum_j s[j]*n[j]*a[j] == s*q*a[target].
    auto target_exposure = exposure_of(*target, factors);
    if (!target_exposure)
      return Failure::failure(error("RECIPE_EXPOSURE", recipe_path(id, "/target"),
                                    "target exposure has no dated factor mapping"));
    auto expected = scale(target_exposure.value(), sign_of(recipe->side) * recipe->target_quantum);
    FactorDelta produced;
    for (const auto &source : out.sources.values()) {
      auto exposure = exposure_of(*catalog->find(source.instrument), factors);
      if (!exposure)
        return Failure::failure(error("RECIPE_EXPOSURE", recipe_path(id, "/sources"),
                                      "source exposure has no dated factor mapping"));
      auto scaled = scale(exposure.value(), sign_of(source.transaction_side) * source.quantity);
      if (!scaled)
        return Failure::failure(
            error("OVERFLOW", recipe_path(id, "/sources"), "exposure overflow"));
      auto sum = add_delta(produced, scaled.value());
      if (!sum)
        return Failure::failure(
            error("OVERFLOW", recipe_path(id, "/sources"), "exposure overflow"));
      produced = sum.value();
    }
    if (!expected || !equal_delta(normalize_sparse(expected.value()).value(), produced))
      return Failure::failure(error("RECIPE_EXPOSURE", recipe_path(id, "/sources"),
                                    "signed source exposure does not deliver s*q*target"));
    out.per_bundle = normalize_sparse(expected.value()).value();

    // Quote kernel.
    const auto *policy = find_quote(data, recipe->quote_policy);
    if (!policy)
      return Failure::failure(
          error("RECIPE_QUOTE", recipe_path(id, "/quote_policy"), "quote policy not declared"));
    const auto q = Rational::make(recipe->target_quantum).value();
    if (const auto *affine = std::get_if<AffineQuote>(&policy->parameters)) {
      if (affine->constant != Rational{} || affine->divisor <= Rational{} ||
          affine->sources.size() != out.sources.size() ||
          affine->weights.size() != affine->sources.size())
        return Failure::failure(error("RECIPE_QUOTE", recipe_path(id, "/quote_policy"),
                                      "initial kernels are zero-constant proportional affine"));
      const auto &sides =
          recipe->side == Side::buy ? affine->ask_source_sides : affine->bid_source_sides;
      for (auto &source : out.sources.values()) {
        const auto at = static_cast<std::size_t>(
            std::find(affine->sources.begin(), affine->sources.end(), source.instrument) -
            affine->sources.begin());
        if (at >= affine->sources.size() || at >= sides.size() ||
            sides[at] != source.transaction_side)
          return Failure::failure(error("RECIPE_QUOTE", recipe_path(id, "/quote_policy"),
                                        "policy sources or source sides differ from recipe"));
        source.weight = affine->weights[at];
      }
      out.constant = affine->constant;
      out.divisor = affine->divisor;
    } else if (std::holds_alternative<OutrightQuote>(policy->parameters) &&
               recipe->direction == Composition::out && target->legs.empty()) {
      // Recipe 7: OUTRIGHT is a target quotation classification. Solve the validated
      // strategy identity X = sum r[i]*leg[i] for the target leg instead (§5.3).
      const InstrumentSpec *strategy = nullptr;
      for (const auto &source : out.sources.values()) {
        const auto *spec = catalog->find(source.instrument);
        if (!spec->legs.empty()) {
          if (strategy)
            return Failure::failure(error("UNSUPPORTED_QUOTE_INVERSE", recipe_path(id, "/sources"),
                                          "exactly one strategy source is required"));
          strategy = spec;
        }
      }
      const QuotePolicy *strategy_policy =
          strategy ? find_quote(data, strategy->quote_policy) : nullptr;
      const auto *x =
          strategy_policy ? std::get_if<AffineQuote>(&strategy_policy->parameters) : nullptr;
      if (!x || x->constant != Rational{} || x->divisor <= Rational{} ||
          x->sources.size() != strategy->legs.size() || x->sources.size() != out.sources.size())
        return Failure::failure(error("UNSUPPORTED_QUOTE_INVERSE", recipe_path(id, "/quote_policy"),
                                      "no zero-constant affine strategy identity to invert"));
      const auto target_at = static_cast<std::size_t>(
          std::find(x->sources.begin(), x->sources.end(), recipe->target) - x->sources.begin());
      if (target_at >= x->sources.size() || x->weights[target_at] == Rational{})
        return Failure::failure(error("UNSUPPORTED_QUOTE_INVERSE", recipe_path(id, "/quote_policy"),
                                      "target weight in the strategy identity is zero"));
      const Rational wt = x->weights[target_at];
      for (auto &source : out.sources.values()) {
        const auto *spec = catalog->find(source.instrument);
        // Equal-multiplier economics is required for this proportional inverse.
        if (spec->multiplier != target->multiplier)
          return Failure::failure(error("UNSUPPORTED_QUOTE_INVERSE", recipe_path(id, "/sources"),
                                        "inverse requires equal multipliers"));
        if (spec == strategy) {
          // P_T = (D_X*P_X - sum_{i!=T} w_i*P_i) / w_T.
          source.weight = divide(x->divisor, wt).value();
          continue;
        }
        const auto at = static_cast<std::size_t>(
            std::find(x->sources.begin(), x->sources.end(), source.instrument) -
            x->sources.begin());
        if (at >= x->sources.size() || at == target_at)
          return Failure::failure(error("UNSUPPORTED_QUOTE_INVERSE", recipe_path(id, "/sources"),
                                        "outright source is not another strategy leg"));
        auto negated = subtract(Rational{}, x->weights[at]);
        auto weight =
            negated ? divide(negated.value(), wt) : Result<Rational>::failure(negated.error());
        if (!weight)
          return Failure::failure(
              error("OVERFLOW", recipe_path(id, "/sources"), "inverse overflow"));
        source.weight = weight.value();
      }
      out.constant = Rational{};
      out.divisor = Rational::make(1).value();
      out.inverse_kernel = true;
    } else {
      return Failure::failure(error(
          recipe->direction == Composition::out ? "UNSUPPORTED_QUOTE_INVERSE" : "RECIPE_QUOTE",
          recipe_path(id, "/quote_policy"), "quote family outside the basic proportional kernels"));
    }
    // Proportionality: w[j]/D == sigma[j]*n[j]/q with sigma = +1 when the source moves
    // with the target side. This ties quote coefficients to integer consumption without
    // ever treating a weight as a lot count.
    for (const auto &source : out.sources.values()) {
      const std::int64_t sigma = source.transaction_side == recipe->side ? 1 : -1;
      auto lhs = divide(source.weight, out.divisor);
      auto rhs = divide(Rational::make(sigma * source.quantity).value(), q);
      if (!lhs || !rhs || lhs.value() != rhs.value())
        return Failure::failure(
            error(out.inverse_kernel ? "UNSUPPORTED_QUOTE_INVERSE" : "RECIPE_QUOTE",
                  recipe_path(id, "/quote_policy"),
                  "quote weights are not the proportional source quantities"));
    }

    // Allocation policy.
    const auto *allocation = find_allocation(data, recipe->allocation_policy);
    // The operative proof is the PRESERVE_SOURCE_ECONOMICS leg-price rule: every consumed
    // source lot keeps its own price. The committed catalog tags IN recipes 1-6 as
    // SOURCE_ECONOMICS but the S23 IN recipes 27/28 as OUTRIGHT, so either tag is
    // admitted for IN; OUT recipes deliver the outright target and must be OUTRIGHT.
    const bool tag_ok = allocation && (recipe->direction == Composition::in
                                           ? allocation->tag == AllocationTag::source_economics ||
                                                 allocation->tag == AllocationTag::outright
                                           : allocation->tag == AllocationTag::outright);
    if (!allocation || !allocation->implied ||
        allocation->leg_price_rule != LegPriceRule::preserve_source_economics || !tag_ok ||
        !contracts::allocation_applies_to(*catalog, recipe->target, recipe->allocation_policy) ||
        allocation->private_scale < target->pricing.scale)
      return Failure::failure(
          error("RECIPE_QUOTE", recipe_path(id, "/allocation_policy"),
                "allocation is not a licensed source-preserving implied policy"));
    out.private_scale = allocation->private_scale;
    out.allow_private_off_tick = allocation->allow_private_off_tick;

    // Exact label/tuple topology from admitted counts (§7.3).
    std::uint64_t tuples = 1, labels = 0;
    for (const auto &source : out.sources.values()) {
      const auto *spec = catalog->find(source.instrument);
      const auto units = static_cast<std::uint64_t>(source.quantity / spec->quantity.lot_quantum);
      const auto per_source = count_vectors(units, selection.searched_levels);
      labels += per_source;
      tuples *= per_source;
    }
    out.max_labels = labels;
    out.max_tuples = tuples;
    recipes.push_back(out);
    universe->manifest.included.push_back(id);
  }
  if (recipes.empty())
    return Failure::failure(
        error("UNSUPPORTED_CONSTRUCTION", "/selection/recipes", "no supported recipe remains"));

  // Dense instrument slots in serialized-ID order (std::set is ordered by bytes).
  for (const auto &id : involved) {
    CompiledInstrument row;
    row.id = id;
    row.spec = catalog->find(id);
    row.slot = static_cast<std::uint16_t>(universe->instruments.size());
    row.definition_version = row.spec->definition_version;
    row.basic = true;
    auto exposure = exposure_of(*row.spec, factors);
    if (!exposure)
      return Failure::failure(error("RECIPE_EXPOSURE", "/instruments", "missing factor mapping"));
    row.exposure = exposure.value();
    row.direct_supported = prove_value(data, *catalog, row);
    row.direct_reason = row.direct_supported ? Reason::none : Reason::unsupported_target;
    auto cutoff = parse_utc_ns(row.spec->lifecycle.cutoff_utc);
    if (!cutoff)
      return Failure::failure(error("DEFINITION_CONFLICT", "/instruments/lifecycle/cutoff_utc",
                                    "unparseable lifecycle cutoff"));
    row.cutoff_ns = cutoff.value();
    // Frozen catalog reference: the anchor named by the instrument's admission reference.
    for (const auto &anchor : data.anchors)
      if (anchor.instrument == id && anchor.id == row.spec->admission.reference)
        row.frozen_reference = anchor.value;
    universe->instruments.push_back(row);
  }

  // Owners: only channels that own compiled instruments, in channel order.
  std::map<std::uint32_t, std::vector<InstrumentId>> members;
  for (const auto &row : universe->instruments)
    members[row.spec->layout_channel.value()].push_back(row.id);
  std::uint64_t counter = 0;
  for (const auto &[channel, ids] : members) {
    CompiledOwner owner;
    owner.channel = ChannelId{channel};
    auto conflict = contracts::ConflictId::generated(settings.conflict_prefix, ++counter);
    if (!conflict)
      return Failure::failure(
          error("OVERFLOW", "/settings/conflict_prefix", "conflict ID generation"));
    owner.conflict = conflict.value();
    std::string buffer;
    CanonicalWriter w(buffer);
    w.begin_array();
    for (const auto &id : ids)
      w.id_bytes(id.bytes());
    w.end_array();
    owner.member_digest = w.digest();
    universe->owners.push_back(owner);
  }
  for (auto &row : universe->instruments)
    for (std::size_t i = 0; i < universe->owners.size(); ++i)
      if (universe->owners[i].channel == row.spec->layout_channel)
        row.owner_index = static_cast<std::uint32_t>(i);

  // Recipe slots, source slots and reverse adjacency.
  for (std::size_t r = 0; r < recipes.size(); ++r) {
    auto &recipe = recipes[r];
    recipe.slot = static_cast<std::uint16_t>(r);
    recipe.target_slot = *universe->slot(recipe.target);
    recipe.owner_index = universe->instruments[recipe.target_slot].owner_index;
    if (!universe->instruments[recipe.target_slot].dependents.try_push(recipe.slot))
      return Failure::failure(
          error("MEMORY_ADMISSION", "/instruments/dependents", "adjacency bound"));
    for (auto &source : recipe.sources.values()) {
      source.slot = *universe->slot(source.instrument);
      if (!universe->instruments[source.slot].dependents.try_push(recipe.slot))
        return Failure::failure(
            error("MEMORY_ADMISSION", "/instruments/dependents", "adjacency bound"));
    }
    std::string buffer;
    CanonicalWriter w(buffer);
    write_recipe(w, recipe);
    recipe.content = w.digest();
  }
  universe->recipes = std::move(recipes);

  // Memory envelope (§11.1). The compiler fixes the row counts; TickerPlant::account then
  // prices every table TickerPlant::create reserves, plus the universe tables and the
  // admitted job copies, from the same counts. Admission and allocation therefore cannot
  // disagree: create refuses if its actual reservation differs from this ledger.
  auto &env = universe->envelope;
  const auto basic_count = static_cast<std::uint64_t>(universe->instruments.size());
  env.record_bytes = sizeof(OpportunityRecord);
  env.direct_capacity = basic_count * 2 * selection.searched_levels;
  env.disseminated_capacity = basic_count * 2 * kMaxNativeLevels;
  std::uint64_t local = 0, largest = 0;
  for (const auto &recipe : universe->recipes) {
    auto sum =
        checked_add(static_cast<std::int64_t>(local), static_cast<std::int64_t>(recipe.max_tuples));
    if (!sum)
      return Failure::failure(error("MEMORY_ADMISSION", "/recipes", "tuple total overflows"));
    local = static_cast<std::uint64_t>(sum.value());
    largest = std::max(largest, recipe.max_tuples);
  }
  const std::uint64_t cap = bounds.admitted.candidates;
  if (env.direct_capacity + env.disseminated_capacity >= cap)
    return Failure::failure(error("MEMORY_ADMISSION", "/bounds/candidates",
                                  "candidate bound below direct/disseminated projection"));
  // Local rows of every recipe share one table capped by the candidate bound; a recipe's
  // retained output can never exceed what is left of it (complete_active enforces this).
  env.local_capacity = std::min(local, cap - env.direct_capacity - env.disseminated_capacity);
  env.local_retention_limited = env.local_capacity < local;
  env.staging_capacity = largest;
  env.publication_slots = bounds.publication_slots;
  env.hold_rows = static_cast<std::uint64_t>(bounds.admitted.children) * kMaxSlices;
  env.lock_rows = static_cast<std::uint64_t>(bounds.admitted.parents) + universe->owners.size();
  const std::uint64_t rows = env.direct_capacity + env.disseminated_capacity + env.local_capacity;
  // Conservative per-row canonical encoding estimate used to reserve the digest buffer;
  // publish counts any growth beyond it (PlantCounters::digest_buffer_overruns).
  env.digest_buffer_bytes = rows * 2048 + 65536;
  if (!TickerPlant::account(*universe, env))
    return Failure::failure(error("MEMORY_ADMISSION", "/bounds", "byte ledger overflows"));
  if (bounds.plant_byte_budget != 0)
    env.budget_bytes = bounds.plant_byte_budget;
  else if (settings.receiver_reserved_bytes >= bounds.admitted.pool_bytes)
    return Failure::failure(error("MEMORY_ADMISSION", "/settings/receiver_reserved_bytes",
                                  "receiver reservation exhausts the engine pool"));
  else
    env.budget_bytes = bounds.admitted.pool_bytes - settings.receiver_reserved_bytes;
  if (env.total_bytes > env.budget_bytes)
    return Failure::failure(error("MEMORY_ADMISSION", "/bounds",
                                  "admitted retention envelope exceeds the byte budget"));

  // Universe digest (§8.4): static reference/profile/support/policy/bound fields only.
  CanonicalWriter w(universe->universe_json);
  w.begin_object();
  w.key("bounds");
  w.begin_object();
  w.key("candidates");
  w.unsigned_integer(cap);
  w.key("fairness_checks");
  w.unsigned_integer(bounds.fairness_checks);
  w.key("fairness_tuples");
  w.unsigned_integer(bounds.fairness_tuples);
  w.key("publication_slots");
  w.unsigned_integer(bounds.publication_slots);
  w.key("refresh_checks");
  w.unsigned_integer(bounds.refresh_checks);
  w.key("refresh_labels");
  w.unsigned_integer(bounds.refresh_labels);
  w.key("refresh_pushes");
  w.unsigned_integer(bounds.refresh_pushes);
  w.key("refresh_tuples");
  w.unsigned_integer(bounds.refresh_tuples);
  w.key("snapshot_handles");
  w.unsigned_integer(bounds.snapshot_handles);
  w.end_object();
  w.key("catalog");
  w.begin_object();
  w.key("content");
  w.hash(catalog_ref.content);
  w.key("epoch");
  w.unsigned_integer(catalog_ref.catalog.value());
  w.end_object();
  w.key("composition_depth");
  w.unsigned_integer(selection.composition_depth);
  w.key("config");
  w.begin_object();
  w.key("epoch");
  w.unsigned_integer(settings.config.value());
  w.key("hash");
  w.hash(settings.config_hash);
  w.end_object();
  w.key("cross_policy");
  w.string("COMBINED_CROSSED_WITHHOLD_V1");
  w.key("label");
  w.string(kBasicSupportLabel);
  w.key("owners");
  w.begin_array();
  for (const auto &owner : universe->owners) {
    w.begin_object();
    w.key("channel");
    w.unsigned_integer(owner.channel.value());
    w.key("conflict");
    w.id_bytes(owner.conflict.bytes());
    w.key("members");
    w.hash(owner.member_digest);
    w.key("topology_revision");
    w.unsigned_integer(owner.topology_revision);
    w.end_object();
  }
  w.end_array();
  w.key("partial");
  w.boolean(universe->manifest.partial);
  w.key("profile");
  w.unsigned_integer(selection.profile.value());
  w.key("projection");
  w.string("ATLAS_TICKER_UNIVERSE_V1");
  w.key("recipes");
  w.begin_array();
  for (const auto &recipe : universe->recipes)
    w.hash(recipe.content);
  w.end_array();
  w.key("retention");
  w.string("FULL_RETENTION_NO_DOMINANCE_V1");
  w.key("run");
  w.id_bytes(settings.run.bytes());
  w.key("searched_levels");
  w.unsigned_integer(selection.searched_levels);
  w.key("settings_revision");
  w.unsigned_integer(settings.settings_revision);
  w.end_object();
  if (!w.ok())
    return Failure::failure(error("FAULT", "/universe", "non-canonical universe projection"));
  universe->universe_digest = w.digest();
  return std::shared_ptr<const CompiledUniverse>(std::move(universe));
}

} // namespace atlas::implied
