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
// LAB_EQUITY_DIRECT_V1 denominations, resolved by catalog alias rather than by hex ID.
constexpr const char *kEquityAliases[] = {"LAB:ES:DEC26", "LAB:MES:DEC26", "LAB:NES:DEC26"};
// Label of the exposure basis the equity denominations convert into.
constexpr const char *kEquityBasisLabel = "LAB:SP500:NANO";
// The one DEEP_CL_DEPTH2_V1 composition: recipe 7 (BUY LAB:CL:M01 from RATIO + M02) with
// its BUY LAB:CL:M02 source supplied by recipe 47 (BUY M02 from CAL:M02_M03 + M03).
constexpr std::uint32_t kDeepOuter = 7, kDeepInner = 47;
// FUTURES_DEEP: the catalog profile that declares recursive depth-two native construction.
constexpr std::uint32_t kDeepProfile = 2;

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

// Exact progress of one native lot in the instrument's own exposure basis (§8.6). The
// lot's dated-factor exposure must be k times the basis direction over exactly the basis
// factors; progress is then the basis functional applied to that exposure. Any other
// shape has no exact named-target progress and yields nullopt (the planner refuses).
std::optional<Rational> own_basis_progress(const CatalogData &data, const CompiledInstrument &row) {
  const ExposureBasis *basis = nullptr;
  for (const auto &b : data.bases)
    if (b.id == row.spec->exposure_basis)
      basis = &b;
  if (!basis || basis->factors.empty() || basis->factors.size() != basis->direction.size() ||
      basis->factors.size() != basis->progress_functional.size() ||
      row.exposure.size() != basis->factors.size())
    return std::nullopt;
  std::optional<Rational> k;
  Rational progress;
  for (std::size_t f = 0; f < basis->factors.size(); ++f) {
    const SparseEntry<FactorId> *entry = nullptr;
    for (const auto &e : row.exposure.values())
      if (e.key == basis->factors[f])
        entry = &e;
    if (!entry || basis->direction[f] == Rational{})
      return std::nullopt;
    auto ratio = divide(entry->amount, basis->direction[f]);
    if (!ratio || (k && *k != ratio.value()))
      return std::nullopt;
    k = ratio.value();
    auto term = multiply(basis->progress_functional[f], entry->amount);
    auto sum = term ? add(progress, term.value()) : Result<Rational>::failure(term.error());
    if (!sum)
      return std::nullopt;
    progress = sum.value();
  }
  // Require functional . direction == 1 so the progress also equals the multiple k of the
  // direction, i.e. the exposure amount in basis units (true for every committed basis).
  Rational unit;
  for (std::size_t f = 0; f < basis->factors.size(); ++f) {
    auto term = multiply(basis->progress_functional[f], basis->direction[f]);
    auto sum = term ? add(unit, term.value()) : Result<Rational>::failure(term.error());
    if (!sum)
      return std::nullopt;
    unit = sum.value();
  }
  if (progress <= Rational{} || unit != Rational::make(1).value() || !k || *k != progress)
    return std::nullopt;
  return progress;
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

// Build the flattened depth-two recipe in which `outer`'s source on `inner.target` is
// supplied by whole bundles of `inner` (DEEP_CL_DEPTH2_V1), then re-prove exposure,
// quote proportionality and source multiplicity on the flattened explicit leaves. Both
// inputs already passed every depth-one proof. The result keeps the outer recipe's
// identity, target, side, q, quote and allocation policy: the outer recipe is the one
// that delivers (and posts) the target; the inner target is never consumed.
Result<CompiledBasicRecipe, ValidationError>
compose(const Catalog &catalog, const std::map<InstrumentId, FactorId> &factors,
        const CompiledBasicRecipe &outer, const CompiledBasicRecipe &inner,
        const SupportSelection &selection, const std::string &path) {
  using Out = Result<CompiledBasicRecipe, ValidationError>;
  std::optional<std::size_t> replaced;
  for (std::size_t j = 0; j < outer.sources.size(); ++j)
    if (outer.sources[j].instrument == inner.target)
      replaced = j;
  if (!replaced || outer.sources[*replaced].transaction_side != inner.side)
    return Out::failure(error("UNSUPPORTED_CONSTRUCTION", path,
                              "inner recipe does not deliver an outer source on its side"));
  if (outer.constant != Rational{} || inner.constant != Rational{} || inner.divisor <= Rational{})
    return Out::failure(
        error("RECIPE_QUOTE", path, "composition requires zero-constant proportional kernels"));
  const auto &supplied = outer.sources[*replaced];
  if (supplied.quantity % inner.target_quantum != 0)
    return Out::failure(
        error("ILLEGAL_QUANTUM", path, "replaced source is not a whole number of inner bundles"));
  // Inner bundles per outer bundle (one for 7 with 47: one M02 lot from one bundle).
  const std::int64_t bundles = supplied.quantity / inner.target_quantum;

  CompiledBasicRecipe out = outer;
  out.sources = {};
  // Append one flattened source, merging a repeated same-side instrument (its weight and
  // quantity add; proportionality below proves the merge exact) and refusing self-support
  // or opposite-side reuse of one book, as the matcher's composition does.
  const auto add_source = [&](const CompiledSource &source) -> std::optional<ValidationError> {
    if (source.instrument == out.target)
      return error("SELF_SUPPORT", path, "composition consumes its own target");
    for (auto &existing : out.sources.values())
      if (existing.instrument == source.instrument) {
        if (existing.transaction_side != source.transaction_side)
          return error("OPPOSING_SOURCE_USE", path, "composition takes both sides of one book");
        auto quantity = checked_add(existing.quantity, source.quantity);
        auto weight = add(existing.weight, source.weight);
        if (!quantity || !weight)
          return error("OVERFLOW", path, "merged source overflow");
        existing.quantity = quantity.value();
        existing.weight = weight.value();
        return std::nullopt;
      }
    if (!out.sources.try_push(source))
      return error("UNSUPPORTED_CONSTRUCTION", path, "flattened arity exceeds four sources");
    return std::nullopt;
  };
  for (std::size_t j = 0; j < outer.sources.size(); ++j) {
    if (j != *replaced) {
      if (auto failed = add_source(outer.sources[j]))
        return Out::failure(*failed);
      continue;
    }
    for (const auto &leaf : inner.sources.values()) {
      CompiledSource source = leaf;
      // The inner quote stands for the replaced source's average price, so a leaf's
      // coefficient in the outer quote is w_outer[j] * w_inner[k] / D_inner.
      auto quantity = checked_mul(leaf.quantity, bundles);
      auto product = multiply(supplied.weight, leaf.weight);
      auto weight = product ? divide(product.value(), inner.divisor)
                            : Result<Rational>::failure(product.error());
      if (!quantity || !weight)
        return Out::failure(error("OVERFLOW", path, "flattened source overflow"));
      source.quantity = quantity.value();
      source.weight = weight.value();
      if (auto failed = add_source(source))
        return Out::failure(*failed);
    }
  }
  const auto *target = catalog.find(out.target);
  auto expected = exposure_of(*target, factors);
  if (!expected)
    return Out::failure(error("RECIPE_EXPOSURE", path, "target exposure has no dated factor"));
  auto wanted = scale(expected.value(), sign_of(out.side) * out.target_quantum);
  FactorDelta produced;
  for (const auto &source : out.sources.values()) {
    const auto *spec = catalog.find(source.instrument);
    if (source.quantity <= 0 || source.quantity > kMaxSourceMultiplicity ||
        source.quantity % spec->quantity.lot_quantum != 0)
      return Out::failure(
          error("ILLEGAL_QUANTUM", path, "flattened multiplicity is 1..2 whole source lots"));
    auto exposure = exposure_of(*spec, factors);
    auto scaled = exposure
                      ? scale(exposure.value(), sign_of(source.transaction_side) * source.quantity)
                      : Result<FactorDelta>::failure(exposure.error());
    auto sum =
        scaled ? add_delta(produced, scaled.value()) : Result<FactorDelta>::failure(scaled.error());
    if (!sum)
      return Out::failure(error("RECIPE_EXPOSURE", path, "flattened exposure overflow"));
    produced = sum.value();
  }
  if (!wanted || !equal_delta(normalize_sparse(wanted.value()).value(), produced))
    return Out::failure(
        error("RECIPE_EXPOSURE", path, "flattened leaves do not deliver s*q*target exposure"));
  // Proportionality on the flattened leaves: w/D == sigma*n/q (§5.3), exactly as for a
  // declared recipe, so the evaluator's average-price arithmetic stays exact.
  const auto q = Rational::make(out.target_quantum).value();
  for (const auto &source : out.sources.values()) {
    const std::int64_t sigma = source.transaction_side == out.side ? 1 : -1;
    auto lhs = divide(source.weight, out.divisor);
    auto rhs = divide(Rational::make(sigma * source.quantity).value(), q);
    if (!lhs || !rhs || lhs.value() != rhs.value())
      return Out::failure(error("RECIPE_QUOTE", path,
                                "flattened weights are not the proportional source quantities"));
  }
  std::uint64_t tuples = 1, labels = 0;
  for (const auto &source : out.sources.values()) {
    const auto *spec = catalog.find(source.instrument);
    const auto per_source =
        count_vectors(static_cast<std::uint64_t>(source.quantity / spec->quantity.lot_quantum),
                      selection.searched_levels);
    labels += per_source;
    tuples *= per_source;
  }
  out.max_labels = labels;
  out.max_tuples = tuples;
  out.composition_depth = 2;
  out.composed = {};
  (void)out.composed.try_push(outer.id);
  (void)out.composed.try_push(inner.id);
  out.intermediate = inner.target;
  out.eligibility_ok = outer.eligibility_ok && inner.eligibility_ok;
  // Executable only when the run's matcher composes at depth two; the published
  // construction depth stays one, so a composed route is never disseminated.
  out.native_eligible =
      outer.native_eligible && inner.native_eligible && selection.matching_depth >= 2;
  out.displayed_eligible = false;
  return out;
}

// Write the canonical projection of one compiled recipe (sorted keys). Composition keys
// appear only for a composed recipe, so depth-one recipe digests are unchanged.
void write_recipe(CanonicalWriter &w, const CompiledBasicRecipe &r) {
  w.begin_object();
  w.key("allocation_policy");
  w.unsigned_integer(r.allocation_policy.value());
  if (r.composition_depth > 1) {
    w.key("composed");
    w.begin_array();
    for (const auto id : r.composed.values())
      w.unsigned_integer(id.value());
    w.end_array();
    w.key("composition_depth");
    w.unsigned_integer(r.composition_depth);
  }
  w.key("constant");
  w.rational(r.constant);
  w.key("direction");
  w.string(r.direction == Composition::in ? "IN" : "OUT");
  w.key("divisor");
  w.rational(r.divisor);
  w.key("id");
  w.unsigned_integer(r.id.value());
  if (r.composition_depth > 1) {
    w.key("intermediate");
    w.id_bytes(r.intermediate.bytes());
  }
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

// ES/MES/NES by alias, basis LAB:SP500:NANO by label, recipe profile from the ES
// definition. A missing alias or basis is left out here and refused by `compile`.
SupportSelection equity_direct_selection(const Catalog &catalog) {
  SupportSelection selection;
  for (const auto *alias : kEquityAliases)
    for (const auto &spec : catalog.definitions().instruments)
      if (std::find(spec.aliases.begin(), spec.aliases.end(), alias) != spec.aliases.end()) {
        selection.direct_instruments.push_back(spec.id);
        if (!spec.profiles.empty() && selection.direct_instruments.size() == 1)
          selection.profile = spec.profiles.front();
      }
  for (const auto &basis : catalog.definitions().bases)
    if (basis.label == kEquityBasisLabel)
      selection.exposure_bases.push_back(basis.id);
  return selection;
}

// The 13 basic records plus 7-with-47 at composition depth two under FUTURES_DEEP.
SupportSelection deep_cl_selection(unsigned matching_depth) {
  auto selection = basic_cl_selection();
  selection.composition_depth = 2;
  selection.compositions.push_back({RecipeId{kDeepOuter}, RecipeId{kDeepInner}});
  selection.matching_depth = matching_depth;
  selection.depth_profile = ProfileId{kDeepProfile};
  return selection;
}

// Union of the deep CL selection and the equity direct targets/conversion.
SupportSelection demo_selection(const Catalog &catalog, unsigned matching_depth) {
  auto selection = deep_cl_selection(matching_depth);
  const auto equity = equity_direct_selection(catalog);
  selection.direct_instruments = equity.direct_instruments;
  selection.exposure_bases = equity.exposure_bases;
  return selection;
}

// Linear lookup over at most a handful of denominations.
const CompiledConversion::Member *CompiledConversion::member(InstrumentId id) const noexcept {
  for (const auto &row : members)
    if (row.instrument == id)
      return &row;
  return nullptr;
}

// Linear lookup over the admitted conversions.
const CompiledConversion *CompiledUniverse::conversion(BasisId basis) const noexcept {
  for (const auto &row : conversions)
    if (row.basis == basis)
      return &row;
  return nullptr;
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
  // Depth two exists only as an explicit DEEP_CL_DEPTH2_V1 composition list; a bare
  // depth-two request (or compositions at depth one) is refused, never widened.
  const bool composing = !selection.compositions.empty();
  if (selection.composition_depth < 1 || selection.composition_depth > 2 ||
      (selection.composition_depth == 2) != composing || selection.matching_depth > 2 ||
      selection.composition_depth > bounds.admitted.local_depth || selection.searched_levels == 0 ||
      selection.searched_levels > kMaxSearchedLevels ||
      selection.searched_levels > bounds.admitted.searched_levels)
    return Failure::failure(
        error("UNSUPPORTED_CONSTRUCTION", "/selection",
              "depth one with 1..5 searched levels; depth two only as DEEP_CL_DEPTH2_V1"));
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
      {"all other undeclared selections", "outside BASIC_CL_DEPTH1_V1"},
      {"composition depth two",
       "only DEEP_CL_DEPTH2_V1 (recipe 7 with its BUY LAB:CL:M02 source from recipe 47); "
       "every other composition, including the SELL mirror, is excluded"},
      {"recipe-free direct targets", "only LAB_EQUITY_DIRECT_V1 (LAB:ES/MES/NES:DEC26)"},
      {"exposure bases",
       "only single-factor exact substitution profiles; proxy/fund substitution excluded"}};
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

  // Resolve owner bindings. Receiver owner channels and catalog layout channels are
  // different numbering spaces (native owner 101 publishes layout channel 1), so every
  // owner check below goes through `owner_of(layout channel)` and never compares a
  // layout channel with an owner channel directly.
  std::map<std::uint32_t, std::set<InstrumentId>> allowlists; // owner channel -> allowlist
  std::map<std::uint32_t, ChannelId> owner_by_layout;         // layout channel -> owner
  std::map<std::uint32_t, ChannelId> layout_by_owner;         // owner channel -> layout
  for (std::size_t o = 0; o < settings.owners.size(); ++o) {
    const auto &owner = settings.owners[o];
    const auto path = "/settings/owners/" + std::to_string(o);
    const auto layout = owner.layout_channel.value_or(owner.channel);
    if (owner.channel.value() == 0 || layout.value() == 0 ||
        !allowlists
             .emplace(owner.channel.value(),
                      std::set<InstrumentId>(owner.allowlist.begin(), owner.allowlist.end()))
             .second)
      return Failure::failure(error("OWNER_MISMATCH", path, "duplicate or zero owner"));
    if (!owner_by_layout.emplace(layout.value(), owner.channel).second)
      return Failure::failure(error("OWNER_MISMATCH", path,
                                    "layout channel " + std::to_string(layout.value()) +
                                        " is bound to more than one receiver owner"));
    layout_by_owner.emplace(owner.channel.value(), layout);
    // An owner can only publish instruments of its own layout channel.
    for (const auto &id : owner.allowlist) {
      const auto *spec = catalog->find(id);
      if (!spec)
        return Failure::failure(
            error("DEFINITION_MISSING", path + "/allowlist", "allowlisted instrument absent"));
      if (spec->layout_channel != layout)
        return Failure::failure(error("OWNER_MISMATCH", path + "/allowlist",
                                      spec->source_identifier + " is on layout channel " +
                                          std::to_string(spec->layout_channel.value()) +
                                          ", not the owner's layout channel " +
                                          std::to_string(layout.value())));
    }
  }
  // The receiver owner bound to one catalog layout channel, if any.
  const auto owner_of = [&](ChannelId layout) -> std::optional<ChannelId> {
    const auto found = owner_by_layout.find(layout.value());
    if (found == owner_by_layout.end())
      return std::nullopt;
    return found->second;
  };

  // Recipes are compiled in recipe-ID order; duplicates are an admission error.
  std::vector<RecipeId> requested = selection.recipes;
  std::sort(requested.begin(), requested.end());
  // A direct-only (LAB_EQUITY_DIRECT_V1) selection legitimately has no recipe.
  if (std::adjacent_find(requested.begin(), requested.end()) != requested.end() ||
      (requested.empty() && selection.direct_instruments.empty()))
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

    // Owner binding: the target's layout channel must be bound to a selected receiver
    // owner whose allowlist names every member (sources share the layout channel above).
    const auto bound = owner_of(target->layout_channel);
    if (!bound)
      return Failure::failure(error("OWNER_MISMATCH", recipe_path(id, "/owner"),
                                    "layout channel " +
                                        std::to_string(target->layout_channel.value()) +
                                        " has no receiver owner binding"));
    const auto owner = allowlists.find(bound->value());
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
  // LAB_EQUITY_DIRECT_V1: recipe-free direct targets. They are projected from their own
  // native explicit levels only, so the proofs are definition closure, a single-book
  // outright future with an OUTRIGHT quote, native contract quantities, LIMIT orders and
  // an owning channel whose selected allowlist contains them.
  std::set<InstrumentId> equity, direct_admitted;
  for (const auto *alias : kEquityAliases)
    for (const auto &spec : data.instruments)
      if (std::find(spec.aliases.begin(), spec.aliases.end(), alias) != spec.aliases.end())
        equity.insert(spec.id);
  for (std::size_t i = 0; i < selection.direct_instruments.size(); ++i) {
    const auto id = selection.direct_instruments[i];
    const auto path = "/selection/direct_instruments/" + std::to_string(i);
    const auto *spec = catalog->find(id);
    if (!spec)
      return Failure::failure(error("DEFINITION_MISSING", path, "direct target absent"));
    if (direct_admitted.count(id))
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", path, "duplicate direct target"));
    if (!equity.count(id)) {
      if (selection.analytic_partial) {
        universe->manifest.partial = true;
        universe->manifest.exclusions.push_back(
            {"direct target " + spec->source_identifier, "outside LAB_EQUITY_DIRECT_V1"});
        continue;
      }
      return Failure::failure(error("UNSUPPORTED_TARGET", path, "outside LAB_EQUITY_DIRECT_V1"));
    }
    const auto *quote = find_quote(data, spec->quote_policy);
    if (!spec->legs.empty() || spec->kind != InstrumentKind::future ||
        spec->family != Family::outright || !quote ||
        !std::holds_alternative<OutrightQuote>(quote->parameters) || spec->pricing.bands.empty())
      return Failure::failure(
          error("UNSUPPORTED_TARGET", path, "direct support is a single-book outright future"));
    if (spec->definition_version == 0)
      return Failure::failure(error("DEFINITION_CONFLICT", path, "zero definition version"));
    if (spec->quantity.domain != QuantityDomain::contract || spec->quantity.lot_quantum <= 0 ||
        spec->quantity.minimum <= 0 || spec->quantity.maximum < spec->quantity.minimum)
      return Failure::failure(
          error("UNIT_MISMATCH", path, "direct support is native contract quantities"));
    if (std::find(spec->order_types.begin(), spec->order_types.end(), OrderType::limit) ==
        spec->order_types.end())
      return Failure::failure(error("UNSUPPORTED_TARGET", path, "LIMIT orders required"));
    const auto bound = owner_of(spec->layout_channel);
    if (!bound)
      return Failure::failure(error("OWNER_MISMATCH", path,
                                    "layout channel " +
                                        std::to_string(spec->layout_channel.value()) +
                                        " has no receiver owner binding"));
    const auto owner = allowlists.find(bound->value());
    if (owner == allowlists.end() || !owner->second.count(id))
      return Failure::failure(
          error("OWNER_MISMATCH", path, "owning channel not selected or allowlist incomplete"));
    direct_admitted.insert(id);
    involved.insert(id);
  }
  if (recipes.empty() && direct_admitted.empty())
    return Failure::failure(
        error("UNSUPPORTED_CONSTRUCTION", "/selection/recipes", "no supported recipe remains"));

  // DEEP_CL_DEPTH2_V1. Recursion legality comes from a catalog profile that declares
  // depth-two native construction (FUTURES_DEEP: native depth 2, recursive, display
  // depth 1); executability comes from the run's declared matcher depth (below two the
  // composed rows stay analytical). Only 7-with-47 is supported.
  if (composing) {
    const auto *deep = find_profile(data, selection.depth_profile);
    if (!deep || deep->native_depth < 2 || !deep->allow_recursive || deep->display_depth != 1)
      return Failure::failure(
          error("PROFILE_MISMATCH", "/selection/depth_profile",
                "no declared recursive depth-two profile with display depth one"));
    if (selection.matching_depth < 2)
      universe->manifest.notes.push_back(
          "run matching depth below two: DEEP_CL_DEPTH2_V1 rows are ANALYTICAL_ONLY "
          "(paired depth-one run)");
    std::set<std::pair<std::uint32_t, std::uint32_t>> seen_pairs;
    const std::size_t base_count = recipes.size();
    for (std::size_t c = 0; c < selection.compositions.size(); ++c) {
      const auto &want = selection.compositions[c];
      const auto path = "/selection/compositions/" + std::to_string(c);
      if (!seen_pairs.emplace(want.outer.value(), want.inner.value()).second)
        return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", path, "duplicate composition"));
      if (want.outer.value() != kDeepOuter || want.inner.value() != kDeepInner) {
        if (selection.analytic_partial) {
          universe->manifest.partial = true;
          universe->manifest.exclusions.push_back(
              {"composition " + std::to_string(want.outer.value()) + " with " +
                   std::to_string(want.inner.value()),
               "outside DEEP_CL_DEPTH2_V1"});
          continue;
        }
        return Failure::failure(
            error("UNSUPPORTED_CONSTRUCTION", path, "outside DEEP_CL_DEPTH2_V1"));
      }
      const auto find_base = [&](RecipeId id) -> const CompiledBasicRecipe * {
        for (std::size_t r = 0; r < base_count; ++r)
          if (recipes[r].id == id)
            return &recipes[r];
        return nullptr;
      };
      const auto *outer = find_base(want.outer);
      const auto *inner = find_base(want.inner);
      if (!outer || !inner)
        return Failure::failure(
            error("UNSUPPORTED_CONSTRUCTION", path, "component recipe not admitted at depth one"));
      const auto allowed = [&](Composition direction) {
        return std::find(deep->allowed_constructions.begin(), deep->allowed_constructions.end(),
                         direction) != deep->allowed_constructions.end();
      };
      if (!allowed(outer->direction) || !allowed(inner->direction))
        return Failure::failure(error("PROFILE_MISMATCH", path,
                                      "depth profile does not allow the component directions"));
      auto composed = compose(*catalog, factors, *outer, *inner, selection, path);
      if (!composed)
        return Failure::failure(composed.error());
      // FUTURES_DEEP is declared as the FUTURES_BASE topology at depth two (master spec
      // §8.4), but the committed catalog's FUTURES_DEEP native list was not extended
      // when recipes 31-34/47-54 were added to FUTURES_BASE. Record the gap explicitly.
      for (const auto id : {want.outer, want.inner})
        if (std::find(deep->native_recipes.begin(), deep->native_recipes.end(), id) ==
            deep->native_recipes.end())
          universe->manifest.notes.push_back(
              "catalog gap: profile " + std::to_string(deep->id.value()) +
              " native_recipes omits recipe " + std::to_string(id.value()) +
              "; admitted from profile " + std::to_string(selection.profile.value()) +
              " under the FUTURES_DEEP same-topology rule");
      recipes.push_back(composed.value());
    }
  }

  // Support label: the named capabilities actually admitted, joined in a fixed order.
  // A pure basic selection keeps exactly "BASIC_CL_DEPTH1_V1".
  {
    std::string label;
    const auto append = [&](const char *name) {
      label += label.empty() ? "" : "+";
      label += name;
    };
    if (std::any_of(recipes.begin(), recipes.end(),
                    [](const auto &r) { return r.composition_depth == 1; }))
      append(kBasicSupportLabel);
    if (std::any_of(recipes.begin(), recipes.end(),
                    [](const auto &r) { return r.composition_depth == 2; }))
      append(kDeepSupportLabel);
    if (!direct_admitted.empty())
      append(kEquityDirectLabel);
    universe->manifest.label = label;
  }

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
    row.own_basis_progress = own_basis_progress(data, row);
    auto cutoff = parse_utc_ns(row.spec->lifecycle.cutoff_utc);
    if (!cutoff)
      return Failure::failure(error("DEFINITION_CONFLICT", "/instruments/lifecycle/cutoff_utc",
                                    "unparseable lifecycle cutoff"));
    row.cutoff_ns = cutoff.value();
    // Frozen catalog reference: the anchor named by the instrument's admission reference.
    for (const auto &anchor : data.anchors)
      if (anchor.instrument == id && anchor.id == row.spec->admission.reference)
        row.frozen_reference = anchor.value;
    // A recipe-free target exists only for its direct projection: without a proved
    // proportional value it would have nothing executable to offer, so refuse it.
    if (direct_admitted.count(id) && !row.direct_supported)
      return Failure::failure(error("UNSUPPORTED_TARGET", "/selection/direct_instruments",
                                    "direct target has no proved outright value"));
    universe->instruments.push_back(row);
  }

  // Owners: only receiver owner channels that own compiled instruments, in owner channel
  // order. Every compiled instrument passed a recipe or direct owner check, so its
  // layout channel is bound.
  std::map<std::uint32_t, std::vector<InstrumentId>> members;
  for (const auto &row : universe->instruments) {
    const auto bound = owner_of(row.spec->layout_channel);
    if (!bound)
      return Failure::failure(error("OWNER_MISMATCH", "/instruments",
                                    row.spec->source_identifier + " has no receiver owner"));
    members[bound->value()].push_back(row.id);
  }
  std::uint64_t counter = 0;
  for (const auto &[channel, ids] : members) {
    CompiledOwner owner;
    owner.channel = ChannelId{channel};
    owner.layout_channel = layout_by_owner.at(channel);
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
      if (universe->owners[i].layout_channel == row.spec->layout_channel)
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
    // A composed recipe also depends on its intermediate's gates (never its levels).
    if (recipe.composition_depth > 1) {
      recipe.intermediate_slot = universe->slot(recipe.intermediate);
      if (!recipe.intermediate_slot ||
          !universe->instruments[*recipe.intermediate_slot].dependents.try_push(recipe.slot))
        return Failure::failure(
            error("MEMORY_ADMISSION", "/instruments/dependents", "adjacency bound"));
    }
    std::string buffer;
    CanonicalWriter w(buffer);
    write_recipe(w, recipe);
    recipe.content = w.digest();
  }
  universe->recipes = std::move(recipes);

  // Exact exposure conversions (§8.6) from the catalog's exact substitution profile of
  // each selected basis. Nothing is assumed about contract sizes: every ratio below is
  // read from the catalog and cross-checked against the definitions it relates.
  for (std::size_t b = 0; b < selection.exposure_bases.size(); ++b) {
    const auto basis_id = selection.exposure_bases[b];
    const auto path = "/selection/exposure_bases/" + std::to_string(b);
    if (universe->conversion(basis_id))
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", path, "duplicate basis"));
    const ExposureBasis *basis = nullptr;
    for (const auto &row : data.bases)
      if (row.id == basis_id)
        basis = &row;
    if (!basis)
      return Failure::failure(error("DEFINITION_MISSING", path, "basis not declared"));
    if (basis->factors.size() != 1 || basis->progress_functional.size() != 1)
      return Failure::failure(
          error("UNSUPPORTED_CONSTRUCTION", path, "only single-factor exposure bases"));
    const SubstitutionProfile *profile = nullptr;
    for (const auto &row : data.substitutions)
      if (row.basis == basis_id) {
        if (profile)
          return Failure::failure(
              error("DEFINITION_CONFLICT", path, "more than one substitution profile"));
        profile = &row;
      }
    if (!profile)
      return Failure::failure(error("DEFINITION_MISSING", path, "no exact conversion declared"));
    if (profile->proxy || !profile->nominal.empty() || !profile->scenarios.empty() ||
        profile->instruments.empty())
      return Failure::failure(error("UNSUPPORTED_CONSTRUCTION", path,
                                    "proxy/fund substitution is not an exact denomination set"));
    const EconomicFactor *factor = nullptr;
    for (const auto &row : data.factors)
      if (row.id == basis->factors.front())
        factor = &row;
    if (!factor)
      return Failure::failure(error("DEFINITION_MISSING", path, "basis factor not declared"));
    CompiledConversion conversion;
    conversion.basis = basis_id;
    conversion.profile = profile->id;
    std::optional<Rational> value_per_unit;
    std::optional<CurrencyId> currency;
    for (std::size_t i = 0; i < profile->instruments.size(); ++i) {
      const auto id = profile->instruments[i];
      const auto slot = universe->slot(id);
      if (!slot || !universe->instruments[*slot].direct_supported)
        return Failure::failure(
            error("UNSUPPORTED_TARGET", path, "conversion member is not a compiled direct target"));
      const auto &spec = *universe->instruments[*slot].spec;
      if (profile->exact_exposures[i].size() != 1 || profile->exact_exposures[i][0] <= Rational{})
        return Failure::failure(
            error("UNIT_MISMATCH", path, "member exposure is not one positive factor amount"));
      const auto exposure = profile->exact_exposures[i][0];
      // Progress must be the basis progress functional applied to the exact exposure.
      auto implied_progress = multiply(basis->progress_functional.front(), exposure);
      if (!implied_progress || implied_progress.value() != profile->progress[i])
        return Failure::failure(
            error("UNIT_MISMATCH", path, "progress is not the basis functional of the exposure"));
      // Same maturity/settlement as the basis factor (economic scaling never makes
      // different dates fungible).
      if (spec.lifecycle.maturity != factor->date || spec.lifecycle.settlement_date != factor->date)
        return Failure::failure(error("UNIT_MISMATCH", path,
                                      "member maturity/settlement differs from the factor date"));
      // One constant cash value per exposure unit: exposure/multiplier is the same for
      // every member (ES 100/50 = MES 10/5 = NES 1/0.5 for LAB:SP500:NANO).
      auto per_unit = divide(exposure, spec.multiplier);
      if (!per_unit || (value_per_unit && *value_per_unit != per_unit.value()) ||
          (currency && !(*currency == spec.currency)))
        return Failure::failure(
            error("UNIT_MISMATCH", path, "members do not share one value per exposure unit"));
      value_per_unit = per_unit.value();
      currency = spec.currency;
      conversion.members.push_back({id, *slot, exposure, profile->progress[i]});
    }
    universe->conversions.push_back(std::move(conversion));
  }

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
  // Additive keys are written only when used, so a pure BASIC_CL_DEPTH1_V1 universe
  // keeps its previous canonical projection and digest byte for byte.
  if (composing) {
    w.key("compositions");
    w.begin_array();
    for (const auto &recipe : universe->recipes)
      if (recipe.composition_depth > 1) {
        w.begin_object();
        w.key("inner");
        w.unsigned_integer(recipe.composed[1].value());
        w.key("outer");
        w.unsigned_integer(recipe.composed[0].value());
        w.end_object();
      }
    w.end_array();
  }
  w.key("config");
  w.begin_object();
  w.key("epoch");
  w.unsigned_integer(settings.config.value());
  w.key("hash");
  w.hash(settings.config_hash);
  w.end_object();
  w.key("cross_policy");
  w.string("COMBINED_CROSSED_WITHHOLD_V1");
  if (composing) {
    w.key("depth_profile");
    w.unsigned_integer(selection.depth_profile.value());
  }
  if (!direct_admitted.empty()) {
    w.key("direct_instruments");
    w.begin_array();
    for (const auto &id : direct_admitted) // std::set: serialized-ID order
      w.id_bytes(id.bytes());
    w.end_array();
  }
  if (!universe->conversions.empty()) {
    w.key("exposure_bases");
    w.begin_array();
    for (const auto &conversion : universe->conversions) {
      w.begin_object();
      w.key("basis");
      w.unsigned_integer(conversion.basis.value());
      w.key("members");
      w.begin_array();
      for (const auto &member : conversion.members) {
        w.begin_object();
        w.key("exposure");
        w.rational(member.exposure);
        w.key("instrument");
        w.id_bytes(member.instrument.bytes());
        w.key("progress");
        w.rational(member.progress);
        w.end_object();
      }
      w.end_array();
      w.key("profile");
      w.string(conversion.profile);
      w.end_object();
    }
    w.end_array();
  }
  w.key("label");
  w.string(universe->manifest.label);
  if (composing) {
    w.key("matching_depth");
    w.unsigned_integer(selection.matching_depth);
  }
  w.key("owners");
  w.begin_array();
  for (const auto &owner : universe->owners) {
    w.begin_object();
    w.key("channel");
    w.unsigned_integer(owner.channel.value());
    w.key("conflict");
    w.id_bytes(owner.conflict.bytes());
    // Written only for an explicit relabelling binding, so identity bindings keep the
    // previous universe digest.
    if (!(owner.layout_channel == owner.channel)) {
      w.key("layout_channel");
      w.unsigned_integer(owner.layout_channel.value());
    }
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
