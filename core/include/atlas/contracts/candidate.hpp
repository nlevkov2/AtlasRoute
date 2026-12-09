// Candidate/resource contracts shared by valuation, planner and independent matcher
// consumers. Resource lineage is client reconciliation identity, never an exchange
// order handle. Consumption counts native lots per legal integer bundle, including
// repeated resources and split levels; quote and exposure meanings remain separate.
#pragma once
#include <atlas/contracts/market.hpp>
namespace atlas::contracts {
struct PrimitiveResourceKey {
  InstrumentId instrument;
  std::uint32_t known_source_domain{};
  Side side{};
  Price price;
  std::uint64_t lineage_epoch{};
  auto operator<=>(const PrimitiveResourceKey &) const = default;
};
struct ResourceVersion {
  PrimitiveResourceKey key;
  BookViewRef view;
  NativeQuantity available;
};
struct ResourceConsumption {
  PrimitiveResourceKey key;
  NativeQuantity lots_per_bundle;
};
struct CandidateView {
  InstrumentId target;
  Side side{};
  Rational theoretical_quote;
  DisplayedQuote displayed;
  OrderLimit limit;
  NativeQuantity target_quantum;
  BundleCount maximum_bundles;
  std::vector<Exposure> delivered_exposure;
  Progress delivered_progress;
  FeePolicyId fee_policy;
  std::string friction_policy;
  Money predicted_friction;
  std::vector<ResourceConsumption> consumption;
  std::vector<BookViewRef> sources;
  std::optional<RecipeId> recipe;
  std::optional<std::uint64_t> recipe_version;
  std::uint64_t policy_version{};
  std::uint32_t composition_depth{};
  // Component recipe chain of a composed local construction, outer recipe first (equal
  // to `recipe`), then the inner recipe that supplies one of its sources. Empty exactly
  // when composition_depth <= 1 (direct, disseminated and depth-one rows); for depth >= 2
  // it has composition_depth entries (validate() enforces both). It is construction
  // identity: two depth-two compositions sharing an outer recipe differ only here.
  std::vector<RecipeId> composed_recipes;
  ConflictId conflict;
  std::vector<EvidenceId> evidence;
  OpportunityKind kind{};
  Actionability actionability{};
  bool opaque_origins{};
  CoverageRecord coverage;
};
// Canonicalize repeated primitive requirements by exact addition; opposing exposure
// never cancels resource consumption. Different native domains cannot be combined.
Result<std::vector<ResourceConsumption>, ValidationError>
normalize_resources(std::vector<ResourceConsumption> consumption);
// Check legal bundles, source freshness, bounds and opaque-mode classification.
// Capacity calculation and discovery are explicitly future trading algorithms.
Check validate(const CandidateView &candidate, const AdmittedBounds &bounds);
} // namespace atlas::contracts
