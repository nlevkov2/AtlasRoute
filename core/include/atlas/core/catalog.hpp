// Immutable economic/reference definitions shared by engine, simulator and API tooling.
// These are declarative metadata, never matching/valuation implementations. Catalog
// publication follows complete static validation; callers receive only const snapshots.
// Version-two fields are explicit and default to the pinned v1 interpretation only
// for legacy typed construction; JSON v2 requires all material policy fields.
#pragma once
#include <atlas/core/bounded_vector.hpp>
#include <atlas/core/quantity.hpp>
#include <atlas/core/ticks.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
namespace atlas {
struct ValidationError {
  std::string code, path, detail;
};
enum class InstrumentNamespace { lab, cme_imported, historical_provider };
enum class InstrumentKind {
  future,
  strategy,
  option,
  fund,
  fx_spot,
  fx_link,
  futures_uds,
  option_uds
};
enum class Family {
  outright,
  sp,
  sd,
  aq,
  bf,
  cf,
  sa,
  fs,
  ab,
  pk,
  ai,
  ratio,
  ea,
  option_calendar,
  vertical,
  diagonal,
  straddle,
  strangle,
  double_pair,
  guts,
  risk_reversal,
  gd,
  mixed_sp,
  mixed_bf,
  mixed_calendars,
  fx_non_inverted,
  fx_inverted,
  fund
};
enum class EvidenceState { verified_true, verified_false, unknown, historical };
enum class SupportState { declared, implemented, tested };
enum class TradingState { unknown, closed, preopen, open, halted, expired };
enum class OptionActivation { inactive, waiting, active };
enum class OrderType { limit };
enum class TimeInForce { ioc, day };
enum class SettlementKind { cash, physical, premium, spot, nav };
enum class OptionType { call, put };
struct OptionDefinition {
  InstrumentId underlying;
  Rational strike;
  OptionType type;
};
enum class MatchingAlgorithm { f, a, c, o, k, q, s, t };
enum class AllocationTag {
  source_economics,
  outright,
  sa_direct,
  fs_settlement,
  signed_legs,
  grouped,
  settlement_relative,
  mixed_tick,
  fx_non_inverted,
  fx_inverted
};
enum class ResidualPolicy { exact, nearest_even_cent, carry_exact };
enum class SourceEligibility { direct_customer, direct_leaves, none };
enum class Composition { in, out, bf_from_calendars, ai_allowed, fx_triangle };

struct CurrencySpec {
  CurrencyId id;
  std::string code;
  unsigned posting_scale{};
};
struct ReferenceAnchor {
  ReferenceId id;
  InstrumentId instrument;
  Rational value;
  std::string as_of;
};
struct DefinitionLeg {
  InstrumentId instrument;
  std::int64_t signed_contract_ratio{};
};
struct DefinitionGroup {
  std::vector<std::uint32_t> leg_ordinals;
  std::int32_t sign{};
  Rational divisor;
};
struct EconomicFactor {
  FactorId id;
  InstrumentId dated_instrument;
  std::string date, unit;
};
struct ExposureBasis {
  BasisId id;
  std::string label;
  std::vector<FactorId> factors;
  std::vector<Rational> direction, progress_functional;
};
struct OutrightQuote {};
struct AffineQuote {
  std::vector<InstrumentId> sources;
  std::vector<Rational> weights;
  Rational divisor, constant;
  std::vector<ReferenceId> frozen_references;
  std::vector<Side> ask_source_sides, bid_source_sides;
};
struct AverageQuote {
  std::vector<InstrumentId> sources;
  Rational divisor;
};
struct GroupedQuote {
  std::vector<DefinitionGroup> groups;
};
struct SettlementRelativeQuote {
  AffineQuote affine;
  std::vector<ReferenceId> anchors;
};
struct MixedTickQuote {
  AffineQuote affine;
  std::string pattern;
  unsigned private_scale{};
};
struct FxQuote {
  InstrumentId future, link, spot;
  CurrencyId base, quote, contract_currency, report_currency, settlement_currency;
  Rational contract_size, report_step;
  std::int64_t minimum_spot_quantity{}, residual_cancel_threshold{};
  unsigned price_scale{};
  Rounding spot_report_rounding, futures_report_rounding;
};
struct NonInvertedFxQuote {
  FxQuote parameters;
};
struct InvertedFxQuote {
  FxQuote parameters;
};
using QuoteParameters =
    std::variant<OutrightQuote, AffineQuote, AverageQuote, GroupedQuote, SettlementRelativeQuote,
                 MixedTickQuote, NonInvertedFxQuote, InvertedFxQuote>;
struct QuotePolicy {
  QuotePolicyId id;
  QuoteParameters parameters;
};
enum class LegPriceRule {
  existing_tag_rule,
  equal_shift_frozen,
  anchor_all_but_last_frozen,
  preserve_source_economics,
  joint_calendar_source_economics
};
struct AllocationPolicy {
  AllocationPolicyId id;
  AllocationTag tag;
  bool implied{}, posting{};
  std::vector<ReferenceId> anchors;
  std::string anchor_fallback;
  unsigned private_scale{};
  ResidualPolicy residual;
  bool nonposting_view{};
  std::optional<AllocationPolicyId> reporting_view;
  LegPriceRule leg_price_rule = LegPriceRule::existing_tag_rule;
  bool allow_private_off_tick = false;
};
struct LocalSupport {
  SupportState state;
  std::string feature, version;
  std::vector<std::string> test_references;
};
struct RuleEvidence {
  EvidenceId id;
  EvidenceState state;
  std::string claim, product, shape, direction, source_url, retrieval_utc;
  std::optional<ContentHash> retained_hash;
  std::string effective_from, effective_until, limitations;
  std::string provenance;
};
struct MatchingStage {
  std::string stage;
  Rational fraction;
  std::int64_t minimum_allocation{}, top_cap{}, minimum_displayed{};
  Rounding rounding;
  std::vector<Rational> lmm_entitlements;
  bool options_only{};
  bool customer_only{}, implied_top{}, implied_lmm{}, refresh_loses_priority{};
};
struct MatchingPolicy {
  MatchingPolicyId id;
  MatchingAlgorithm algorithm;
  std::vector<MatchingStage> stages;
  std::vector<std::string> tie_order, implied_source_order;
  std::string source_order_version, overlap_policy;
  bool direct_before_implied_at_equal_price{};
};
struct ExecutionProfile {
  ProfileId id;
  std::string name;
  unsigned native_depth{}, display_depth{}, client_depth{}, implied_levels{}, spot_levels{},
      futures_link_levels{};
  SourceEligibility source_eligibility;
  std::vector<RecipeId> native_recipes, displayed_recipes;
  std::vector<Composition> allowed_constructions;
  std::vector<MatchingPolicyId> matching_policies;
  std::vector<std::string> tie_order;
  DurationNs rfq_wait, activation_window;
  Rational cabinet_price, cabinet_threshold;
  unsigned protection_execution_limit{};
  std::int64_t protection_position_limit{};
  bool cabinet_minimum_tick_exception{};
  std::string aggregate_priority, source_priority;
  bool rfq_requires_open_group{}, implied_may_aggress_implied{};
  bool repeated_rfq_extends{}, non_open_ends_activation{}, cabinet{}, variable_ticks{},
      quote_protection{};
  bool allow_recursive{}, same_tick_only{}, allow_futures_substitution{};
  unsigned max_legs{};
  LocalSupport matcher, decoder;
};
struct QuantitySpec {
  QuantityDomain domain;
  Rational step;
  std::int64_t minimum{}, maximum{}, lot_quantum{};
};
struct LifecycleSpec {
  std::string maturity, expiry_utc, cutoff_utc, settlement_date;
  SettlementKind settlement_kind;
  CalendarId calendar;
  std::string session;
};
struct PricingSpec {
  std::string quote_unit;
  unsigned scale{}, allocation_scale{};
  std::optional<Rational> lower, upper;
  std::vector<TickBand> bands;
  std::string displayed_rounding, guard_rounding, settlement_rounding;
};
struct RiskRow {
  FactorId factor;
  Rational coefficient, limit;
};
struct FinancialAdmission {
  FeePolicyId fee_policy;
  Money margin;
  std::vector<RiskRow> stress_rows;
  std::int64_t gross_cap{};
  Rational buy_guard, sell_guard;
  ReferenceId reference, settlement;
};
struct InstrumentSpec {
  InstrumentId id;
  InstrumentNamespace name_space;
  std::string source_identifier;
  std::vector<std::string> aliases;
  std::uint64_t definition_version{};
  CatalogEpoch catalog_epoch;
  InstrumentKind kind;
  std::string product, group;
  SegmentId segment;
  EndpointId endpoint;
  LifecycleSpec lifecycle;
  std::optional<OptionDefinition> option;
  CurrencyId currency;
  std::optional<CurrencyId> base_currency, quote_currency;
  QuantitySpec quantity;
  PricingSpec pricing;
  Rational multiplier;
  std::string value_policy;
  BasisId exposure_basis;
  std::vector<DefinitionLeg> legs;
  std::vector<DefinitionGroup> groups;
  Family family;
  QuotePolicyId quote_policy;
  AllocationPolicyId direct_allocation, implied_allocation;
  MatchingPolicyId matching_policy;
  std::vector<RecipeId> legal_recipes;
  std::vector<ProfileId> profiles;
  std::optional<bool> source_implied_eligibility;
  bool lab_implied_eligibility{};
  TradingState diagnostic_state;
  std::string source_state_code;
  bool order_permission{}, implication_permission{}, option_group_open{};
  OptionActivation option_activation;
  std::vector<OrderType> order_types;
  std::vector<TimeInForce> time_in_force;
  LocalSupport serialization, matcher, decoder;
  std::vector<EvidenceId> evidence;
  ChannelId layout_channel;
  std::string format;
  FinancialAdmission admission;
  // Flattening is derived by validation; declared leg/group order stays intact above.
  std::vector<DefinitionLeg> flattened_exposure;
  std::vector<std::uint16_t> lmm_ids;
};
struct RecipeSource {
  InstrumentId instrument;
  std::uint64_t definition_version{};
  std::int64_t quantity{};
  Side side;
};
enum class PublicationPolicy { native_and_required_leg_trades, strategies_only };
struct RecipeSpec {
  RecipeId id;
  std::uint64_t version{};
  InstrumentId target;
  Side side;
  Composition direction;
  std::vector<RecipeSource> sources;
  std::int64_t target_quantum{};
  QuotePolicyId quote_policy;
  AllocationPolicyId allocation_policy;
  std::vector<TradingState> state_gates;
  bool require_definition_eligibility{}, require_option_activation{};
  unsigned local_depth{};
  bool native_eligible{}, displayed_eligible{};
  PublicationPolicy publication_policy = PublicationPolicy::native_and_required_leg_trades;
};
struct FeePolicy {
  FeePolicyId id;
  CurrencyId currency;
  Rational minimum, per_unit, minimum_notional;
  unsigned posting_scale{};
  Rounding rounding;
  bool cumulative{};
};
struct CalendarSpec {
  CalendarId id;
  std::string timezone, date, open_utc, close_utc;
};
struct SubstitutionProfile {
  std::string id;
  BasisId basis;
  std::vector<InstrumentId> instruments;
  std::vector<std::vector<Rational>> exact_exposures;
  std::vector<Rational> progress;
  std::optional<InstrumentId> proxy;
  std::vector<Rational> nominal;
  std::vector<std::vector<Rational>> scenarios;
  Rational nominal_progress, share_step;
  std::vector<Rational> cumulative_tolerance, transient_tolerance;
};
struct FundHoldings {
  InstrumentId instrument;
  std::string as_of;
  std::int64_t shares_outstanding{};
  std::vector<DefinitionLeg> holdings;
  Money nav;
  Rational reference_price, cash_accrual, expense;
};
struct VolumeProfile {
  std::string id;
  std::vector<Rational> bins;
  Rational prior_weight;
};
struct CatalogData {
  unsigned contract_version = 1;
  CatalogEpoch epoch;
  std::vector<CurrencySpec> currencies;
  std::vector<EconomicFactor> factors;
  std::vector<ExposureBasis> bases;
  std::vector<ReferenceAnchor> anchors;
  std::vector<QuotePolicy> quotes;
  std::vector<AllocationPolicy> allocations;
  std::vector<MatchingPolicy> matching;
  std::vector<FeePolicy> fees;
  std::vector<CalendarSpec> calendars;
  std::vector<RuleEvidence> evidence;
  std::vector<ExecutionProfile> profiles;
  std::vector<InstrumentSpec> instruments;
  std::vector<RecipeSpec> recipes;
  std::vector<SubstitutionProfile> substitutions;
  std::vector<FundHoldings> holdings;
  std::vector<VolumeProfile> volumes;
};
// Immutable snapshot: validation is the only public construction path.
class Catalog {
  CatalogData data_;
  // Own a fully validated immutable definition set; only create() invokes this constructor.
  explicit Catalog(CatalogData data) : data_(std::move(data)) {}

public:
  // Validate all references/economics before publishing any definition to a consumer.
  static Result<std::shared_ptr<const Catalog>, ValidationError> create(CatalogData data);
  // Return the complete read-only domain definition; no JSON/Boost dependency is exposed.
  const CatalogData &definitions() const noexcept { return data_; }
  // Resolve a stable identity; nullptr means unknown, never a substituted zero definition.
  const InstrumentSpec *find(InstrumentId id) const noexcept;
};
} // namespace atlas
