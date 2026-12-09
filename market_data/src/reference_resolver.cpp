// Immutable native wire map construction and definition verification.
//
// Purpose and responsibilities
//   Implement `NativeReferenceResolver`: build the cold (owner, XLAB, SecurityID) to
//   InstrumentId map from the admitted allowlists and the immutable catalog, verify a
//   decoded definition against a receiver-owned projection of that catalog plus the
//   bound effective policies, and perform the exact per-instrument price and quantity
//   conversions.
//
// Role in the architecture
//   Pure, catalog-reading, state-free stage. It publishes nothing, opens nothing and
//   mutates no catalog. Verification answers a yes/no question with a provenance
//   record; applying that record to receiver state belongs to the reducer.
//
// Ownership and assumptions
//   * `create` is the only validation path, so a constructed resolver is collision
//     free and every `Resolved` row is complete.
//   * The expected-value projection is computed once per instrument at construction.
//     Verification then compares exact integers and strings, never re-deriving
//     economics per message.
//   * Expected native encodings mirror the audited publisher's documented meaning of
//     each field: whole-unit decimals keep the descriptor's own -9 exponent, and the
//     tick monetary amount is catalog tick x multiplier with no second DisplayFactor
//     application. Those are the reviewed meanings, not guesses from observed bytes.
#include <algorithm>
#include <atlas/market_data/reference_resolver.hpp>
#include <cstdio>
#include <set>
#include <string>
#include <utility>

namespace atlas::market_data {
namespace {

// The approved LAB producer prefix of every generated catalog InstrumentId.
constexpr std::uint64_t kLabProducerPrefix = 1;
// Exponent of every native price/decimal mantissa in this schema.
constexpr unsigned kNativeDecimalExponent = 9;
// 10^9, the unit of a native whole-unit decimal mantissa.
constexpr std::int64_t kNativeDecimalUnit = 1'000'000'000;
// Native instrument-attribute bits this subset admits: electronic matching eligible,
// negative prices supported, LAB implied eligibility.
constexpr std::uint32_t kAttributeElectronicMatching = 1U << 0;
constexpr std::uint32_t kAttributeNegativePrice = 1U << 10;
constexpr std::uint32_t kAttributeLabImplied = 1U << 19;
// NoEvents type 7 is the last-eligible-trade event the publisher emits at the
// catalog's trading cutoff; it is the only event type in this subset.
constexpr std::uint8_t kEventTypeLastEligibleTrade = 7;
// The catalog's matching-algorithm letters in MatchingAlgorithm declaration order.
constexpr std::string_view kAlgorithmLetters = "FACOKQST";

// Build a fault without an instrument scope.
ReferenceFault fault(ReferenceError error, std::string field,
                     std::optional<std::int32_t> security_id = std::nullopt) {
  return {error, std::move(field), security_id, std::nullopt};
}

// Build a fault scoped to one resolved instrument.
ReferenceFault scoped_fault(ReferenceError error, std::string field, InstrumentId instrument,
                            std::int32_t security_id) {
  return {error, std::move(field), security_id, instrument};
}

// Decode the LAB counter half of a generated catalog InstrumentId.
//
// Returns absent unless the little-endian producer prefix is exactly 1 and the counter
// is positive and below INT32_MAX, which is the native SecurityID envelope for this
// feed. This deliberately re-derives the mapping instead of calling the simulator's
// helper, so engine code does not depend on simulator sources.
std::optional<std::int32_t> lab_counter(const InstrumentId &id) noexcept {
  std::uint64_t prefix = 0, counter = 0;
  for (std::size_t i = 0; i < 8; ++i) {
    prefix |= static_cast<std::uint64_t>(id.bytes()[i]) << (8 * i);
    counter |= static_cast<std::uint64_t>(id.bytes()[8 + i]) << (8 * i);
  }
  if (prefix != kLabProducerPrefix || counter == 0 ||
      counter >= static_cast<std::uint64_t>(INT32_MAX))
    return std::nullopt;
  return static_cast<std::int32_t>(counter);
}

// Compute 10^exponent as an i64, refusing an exponent that cannot be represented.
std::optional<std::int64_t> power_of_ten(unsigned exponent) noexcept {
  if (exponent > 18)
    return std::nullopt;
  std::int64_t value = 1;
  for (unsigned i = 0; i < exponent; ++i)
    value *= 10;
  return value;
}

// Convert an exact rational whole-unit value to its native -9 exponent mantissa.
//
// Both the tick and the multiplier are published as whole-unit decimals with the
// descriptor's own -9 exponent, so they are scaled by 10^9 and must divide exactly.
std::optional<std::int64_t> native_decimal(const Rational &value) noexcept {
  const auto unit = Rational::make(kNativeDecimalUnit);
  if (!unit)
    return std::nullopt;
  const auto scaled = multiply(value, unit.value());
  if (!scaled || scaled.value().denominator() != 1)
    return std::nullopt;
  return scaled.value().numerator();
}

// Render the publisher's `LAB:ID:<counter>` diagnostic symbol fallback.
std::string symbol_fallback(std::int32_t counter) { return "LAB:ID:" + std::to_string(counter); }

// Mix one byte span into a SHA-256 input buffer in a length-prefixed, canonical form.
//
// Length prefixing prevents two different field sequences from producing the same
// fingerprint bytes, which would let a changed definition reuse a verified
// fingerprint.
void append_field(std::string &buffer, std::string_view value) {
  buffer += std::to_string(value.size());
  buffer += ':';
  buffer += value;
  buffer += ';';
}

// Mix one integer into the fingerprint buffer in minimal decimal spelling.
void append_field(std::string &buffer, long long value) {
  append_field(buffer, std::to_string(value));
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *reference_error_name(ReferenceError error) noexcept {
  switch (error) {
  case ReferenceError::none:
    return "NONE";
  case ReferenceError::unknown_instrument:
    return "UNKNOWN_INSTRUMENT";
  case ReferenceError::wire_map_collision:
    return "WIRE_MAP_COLLISION";
  case ReferenceError::source_identity:
    return "SOURCE_IDENTITY";
  case ReferenceError::owner_mismatch:
    return "OWNER_MISMATCH";
  case ReferenceError::definition_conflict:
    return "DEFINITION_CONFLICT";
  case ReferenceError::definition_missing:
    return "DEFINITION_MISSING";
  case ReferenceError::unsupported_material:
    return "UNSUPPORTED_MATERIAL";
  case ReferenceError::numeric:
    return "NUMERIC";
  case ReferenceError::policy_mismatch:
    return "POLICY_MISMATCH";
  case ReferenceError::depth_mismatch:
    return "DEPTH_MISMATCH";
  case ReferenceError::leg_mismatch:
    return "LEG_MISMATCH";
  }
  return "REFERENCE_UNKNOWN";
}

// Validate all bindings and build the immutable wire map; see the header contract.
Result<std::shared_ptr<const NativeReferenceResolver>, ReferenceFault>
NativeReferenceResolver::create(std::shared_ptr<const Catalog> catalog, CatalogRef catalog_ref,
                                std::vector<OwnerBinding> owners,
                                std::map<InstrumentId, MatchingPolicyId> effective_policies) {
  using Failure = Result<std::shared_ptr<const NativeReferenceResolver>, ReferenceFault>;
  if (!catalog)
    return Failure::failure(fault(ReferenceError::unknown_instrument, "/catalog"));
  // Up to three native owners are supported in the current registry; a larger or
  // unqualified selection is refused before any map is built, let alone a socket.
  if (owners.empty() || owners.size() > 3)
    return Failure::failure(fault(ReferenceError::owner_mismatch, "/owners"));

  auto resolver = std::shared_ptr<NativeReferenceResolver>(new NativeReferenceResolver());
  resolver->catalog_ = std::move(catalog);
  resolver->catalog_ref_ = catalog_ref;
  const auto &definitions = resolver->catalog_->definitions();

  // Every instrument appears in at most one owner's allowlist: two owners publishing
  // one instrument would give it two canonical state sources.
  std::set<std::array<std::uint8_t, 16>> claimed;
  for (auto &owner : owners) {
    if (owner.incremental.value() == 0 || owner.allowlist.empty() || owner.allowlist.size() > 128)
      return Failure::failure(fault(ReferenceError::owner_mismatch, "/owners/allowlist"));
    // The allowlist must be sorted and unique, because serialized InstrumentId order
    // is the order definition and snapshot loops must deliver their reports in.
    if (!std::is_sorted(owner.allowlist.begin(), owner.allowlist.end()) ||
        std::adjacent_find(owner.allowlist.begin(), owner.allowlist.end()) != owner.allowlist.end())
      return Failure::failure(fault(ReferenceError::wire_map_collision, "/owners/allowlist"));
    // GBX is the publisher's ten retained explicit levels; a different declared
    // explicit depth is a binding error rather than a runtime surprise.
    if (owner.explicit_depth == 0 || owner.explicit_depth > 10)
      return Failure::failure(fault(ReferenceError::depth_mismatch, "/owners/explicit_depth"));

    for (const auto &id : owner.allowlist) {
      if (!claimed.insert(id.bytes()).second)
        return Failure::failure(fault(ReferenceError::wire_map_collision, "/owners/allowlist"));
      const auto *spec = resolver->catalog_->find(id);
      if (!spec)
        return Failure::failure(fault(ReferenceError::unknown_instrument, "/owners/allowlist"));
      const auto counter = lab_counter(id);
      // Only LAB-generated identities with the approved prefix map onto this feed.
      if (!counter || spec->name_space != InstrumentNamespace::lab)
        return Failure::failure(fault(ReferenceError::source_identity, "/instrument/id"));
      // The catalog's own source identifier must agree with the pinned alias table, so
      // an edited alias cannot silently retarget a wire identity.
      if (spec->aliases.empty() || spec->source_identifier != spec->aliases.front())
        return Failure::failure(
            fault(ReferenceError::source_identity, "/instrument/source_identifier", *counter));
      // The instrument's catalog layout channel names its source LAB channel, and its
      // segment must be the owner's segment; a wrong segment is not a relabelling.
      if (spec->segment != owner.segment)
        return Failure::failure(
            scoped_fault(ReferenceError::owner_mismatch, "/instrument/segment", id, *counter));
      // Only futures and futures-UDS/strategy instruments are in the six-template
      // subset; options, funds and FX link/spot kinds are outside it.
      const bool supported_kind = spec->kind == InstrumentKind::future ||
                                  spec->kind == InstrumentKind::strategy ||
                                  spec->kind == InstrumentKind::futures_uds;
      if (!supported_kind)
        return Failure::failure(
            scoped_fault(ReferenceError::unsupported_material, "/instrument/kind", id, *counter));
      if (spec->legs.size() > 26)
        return Failure::failure(
            scoped_fault(ReferenceError::leg_mismatch, "/instrument/legs", id, *counter));

      Resolved row;
      row.spec = spec;
      row.owner = owner.incremental;
      row.segment = owner.segment;
      row.security_id = *counter;

      // Resolve the effective matching policy by exact ID. The scenario override is
      // authoritative when present; otherwise the catalog's own policy applies.
      const auto override = effective_policies.find(id);
      row.effective_policy =
          override == effective_policies.end() ? spec->matching_policy : override->second;
      const auto policy = std::find_if(definitions.matching.begin(), definitions.matching.end(),
                                       [&](const auto &p) { return p.id == row.effective_policy; });
      if (policy == definitions.matching.end())
        return Failure::failure(
            scoped_fault(ReferenceError::policy_mismatch, "/matching_policy", id, *counter));
      const auto letter = static_cast<std::size_t>(policy->algorithm);
      if (letter >= kAlgorithmLetters.size())
        return Failure::failure(
            scoped_fault(ReferenceError::policy_mismatch, "/matching_policy", id, *counter));
      row.expected_algorithm = kAlgorithmLetters[letter];

      // The only DisplayFactor this envelope admits is 10^(9-scale): the publisher
      // scales a catalog coefficient by exactly that factor, and a different advertised
      // factor changes the meaning of every price on the instrument.
      if (spec->pricing.scale > kNativeDecimalExponent)
        return Failure::failure(
            scoped_fault(ReferenceError::numeric, "/pricing/scale", id, *counter));
      const auto factor = power_of_ten(kNativeDecimalExponent - spec->pricing.scale);
      if (!factor)
        return Failure::failure(
            scoped_fault(ReferenceError::numeric, "/pricing/scale", id, *counter));
      row.expected_display_factor = *factor;

      // The tick is the first band's step. Variable-tick instruments publish only one
      // MinPriceIncrement, so a multi-band instrument's additional bands remain
      // authoritative catalog facts that SBE cannot represent.
      if (spec->pricing.bands.empty())
        return Failure::failure(
            scoped_fault(ReferenceError::numeric, "/pricing/bands", id, *counter));
      // MinPriceIncrement is a price, not a whole-unit decimal: it goes through the
      // same DisplayFactor conversion as any quote. Storing the expected coefficient at
      // the catalog scale lets verification apply that one conversion rule and reject
      // an inexact advertised tick in the same step.
      const auto tick = to_scaled_exact(spec->pricing.bands.front().step, spec->pricing.scale);
      if (!tick)
        return Failure::failure(
            scoped_fault(ReferenceError::numeric, "/pricing/bands/step", id, *counter));
      row.expected_tick_coefficient = tick.value();

      // Template 54 repeats the future multiplier as UnitOfMeasureQty and the tick
      // monetary amount as MinPriceIncrementAmount. Both are whole-unit decimals.
      if (spec->legs.empty()) {
        const auto multiplier = native_decimal(spec->multiplier);
        const auto amount = multiply(spec->pricing.bands.front().step, spec->multiplier);
        if (!multiplier || !amount)
          return Failure::failure(
              scoped_fault(ReferenceError::numeric, "/instrument/multiplier", id, *counter));
        const auto amount_mantissa = native_decimal(amount.value());
        if (!amount_mantissa)
          return Failure::failure(
              scoped_fault(ReferenceError::numeric, "/instrument/multiplier", id, *counter));
        row.expected_multiplier_mantissa = *multiplier;
        row.expected_tick_amount_mantissa = *amount_mantissa;
      }

      row.explicit_depth = owner.explicit_depth;
      // Expected GBI depth is the maximum implied level count across the instrument's
      // catalog-associated profiles, exactly as the publisher declares it. It is not
      // clamped by the scenario's native route depth: the LAB source publishes the
      // profile's implied levels whatever depth the routes compose at (profile 8
      // composes at depth 1 yet publishes two levels), and this value also sizes the
      // implied book, so a clamp would refuse levels the feed really carries. GBI may be
      // absent until the instrument has published implied state; its absence does not
      // promise zero locally calculable liquidity.
      unsigned implied = 0;
      for (const auto &profile : definitions.profiles)
        if (std::find(spec->profiles.begin(), spec->profiles.end(), profile.id) !=
            spec->profiles.end())
          implied = std::max(implied, profile.implied_levels);
      if (implied > 0)
        row.implied_depth = static_cast<std::uint16_t>(implied);

      // Expected attribute bitset: electronic matching always, negative price when the
      // admitted domain allows negatives, LAB implied eligibility from the catalog.
      row.expected_attributes = kAttributeElectronicMatching;
      if (spec->pricing.lower && spec->pricing.lower->numerator() < 0)
        row.expected_attributes |= kAttributeNegativePrice;
      if (spec->lab_implied_eligibility)
        row.expected_attributes |= kAttributeLabImplied;

      // Expected symbol: the primary alias, or the counter fallback when the alias
      // exceeds the twenty-character native field. This is a diagnostic comparison.
      row.expected_symbol =
          spec->aliases.front().size() <= 20 ? spec->aliases.front() : symbol_fallback(*counter);
      // A strategy's asset is its first leg's product; an outright's is its own.
      if (spec->legs.empty())
        row.expected_asset = spec->product;
      else {
        const auto *first = resolver->catalog_->find(spec->legs.front().instrument);
        if (!first)
          return Failure::failure(
              scoped_fault(ReferenceError::leg_mismatch, "/instrument/legs/0", id, *counter));
        row.expected_asset = first->product;
      }

      if (!resolver->wire_map_.emplace(std::make_pair(owner.incremental.value(), *counter), id)
               .second)
        return Failure::failure(
            scoped_fault(ReferenceError::wire_map_collision, "/wire_map", id, *counter));
      resolver->resolved_.emplace(id, row);
    }
    if (!resolver->owners_.emplace(owner.incremental.value(), owner).second)
      return Failure::failure(fault(ReferenceError::wire_map_collision, "/owners/channel_id"));
  }
  // An override naming an instrument outside every allowlist is a binding error: the
  // receiver must not carry a policy it can never apply.
  for (const auto &[id, policy] : effective_policies) {
    (void)policy;
    if (!resolver->resolved_.contains(id))
      return Failure::failure(fault(ReferenceError::policy_mismatch, "/effective_policies"));
  }
  return std::shared_ptr<const NativeReferenceResolver>(std::move(resolver));
}

// Resolve a wire identity to its immutable catalog specification.
const InstrumentSpec *NativeReferenceResolver::resolve(ChannelId owner, InstrumentNamespace source,
                                                       std::int32_t security_id) const noexcept {
  // Only the XLAB source namespace is mapped: a CME-imported or historical identity is
  // not resolvable on this feed, and there is no fallback by template or segment.
  if (source != InstrumentNamespace::lab)
    return nullptr;
  const auto found = wire_map_.find(std::make_pair(owner.value(), security_id));
  if (found == wire_map_.end())
    return nullptr;
  const auto row = resolved_.find(found->second);
  return row == resolved_.end() ? nullptr : row->second.spec;
}

// Resolve a group/asset-scoped status target within one owner's allowlist.
std::vector<InstrumentId>
NativeReferenceResolver::resolve_group_scope(ChannelId owner, const std::string &security_group,
                                             const std::string &asset) const {
  std::vector<InstrumentId> scope;
  const auto binding = owners_.find(owner.value());
  if (binding == owners_.end())
    return scope;
  for (const auto &id : binding->second.allowlist) {
    const auto row = resolved_.find(id);
    if (row == resolved_.end())
      continue;
    if (row->second.spec->group == security_group && row->second.expected_asset == asset)
      scope.push_back(id);
  }
  return scope;
}

// Return the owning channel's allowlist in serialized InstrumentId order.
const std::vector<InstrumentId> *
NativeReferenceResolver::allowlist(ChannelId owner) const noexcept {
  const auto found = owners_.find(owner.value());
  return found == owners_.end() ? nullptr : &found->second.allowlist;
}

// Return the effective matching policy resolved for one instrument.
std::optional<MatchingPolicyId>
NativeReferenceResolver::effective_policy(InstrumentId instrument) const noexcept {
  const auto row = resolved_.find(instrument);
  if (row == resolved_.end())
    return std::nullopt;
  return row->second.effective_policy;
}

// Return the GBI depth ceiling expected for one instrument.
std::optional<std::uint16_t>
NativeReferenceResolver::expected_implied_depth(InstrumentId instrument) const noexcept {
  const auto row = resolved_.find(instrument);
  if (row == resolved_.end())
    return std::nullopt;
  return row->second.implied_depth;
}

// Verify one decoded definition against the catalog projection and bound policies.
Result<VerifiedDefinition, ReferenceFault>
NativeReferenceResolver::verify(const NativeDefinition &definition, ChannelId owner,
                                MessageKey source) const {
  using Failure = Result<VerifiedDefinition, ReferenceFault>;
  // Identity first: nothing else may be compared against a guessed instrument.
  const auto found = wire_map_.find(std::make_pair(owner.value(), definition.security_id));
  if (found == wire_map_.end())
    return Failure::failure(
        fault(ReferenceError::unknown_instrument, "/SecurityID", definition.security_id));
  const auto id = found->second;
  const auto &row = resolved_.at(id);
  const auto &spec = *row.spec;
  const auto security_id = definition.security_id;
  // Small helper so each projection comparison names its own wire field.
  const auto refuse = [&](ReferenceError error, const char *field) {
    return Failure::failure(scoped_fault(error, field, id, security_id));
  };

  // The current publisher emits only Add. Modify and Delete are unsupported definition
  // changes: they invalidate the affected scope pending a reference/run barrier and are
  // never silently applied to the immutable catalog.
  if (definition.security_update_action != 'A')
    return refuse(ReferenceError::unsupported_material, "/SecurityUpdateAction");
  // A spread template must carry legs and an outright template must not: the kind comes
  // from the template, so a strategy announced on template 54 is material disagreement.
  if (definition.spread != !spec.legs.empty())
    return refuse(ReferenceError::definition_conflict, "/template_id");

  // Delivery association: ApplID is a checked association to the owning incremental
  // channel, never the delivery identity itself.
  if (static_cast<std::uint32_t>(definition.appl_id) != owner.value())
    return refuse(ReferenceError::owner_mismatch, "/ApplID");
  if (definition.market_segment_id != spec.segment.value())
    return refuse(ReferenceError::owner_mismatch, "/MarketSegmentID");
  if (definition.security_exchange != "XLAB")
    return refuse(ReferenceError::definition_conflict, "/SecurityExchange");
  if (definition.security_group != spec.group)
    return refuse(ReferenceError::definition_conflict, "/SecurityGroup");
  if (definition.asset != row.expected_asset)
    return refuse(ReferenceError::definition_conflict, "/Asset");
  // Symbol is diagnostic, but a mismatch still indicates the wrong definition arrived.
  if (definition.symbol != row.expected_symbol)
    return refuse(ReferenceError::definition_conflict, "/Symbol");
  if (definition.security_type != "FUT")
    return refuse(ReferenceError::unsupported_material, "/SecurityType");
  if (definition.cfi_code != (definition.spread ? "FMXXXX" : "FXXXXX"))
    return refuse(ReferenceError::definition_conflict, "/CFICode");

  // Maturity: the catalog spells it as YYYY-MM-DD, and all three parts are represented.
  if (spec.lifecycle.maturity.size() != 10)
    return refuse(ReferenceError::definition_conflict, "/lifecycle/maturity");
  const auto part = [&](std::size_t at, std::size_t width) {
    return static_cast<unsigned>(std::stoul(spec.lifecycle.maturity.substr(at, width)));
  };
  if (!definition.maturity_year || *definition.maturity_year != part(0, 4) ||
      !definition.maturity_month || *definition.maturity_month != part(5, 2) ||
      !definition.maturity_day || *definition.maturity_day != part(8, 2))
    return refuse(ReferenceError::definition_conflict, "/MaturityMonthYear");
  // The week field is not represented for these instruments; a present week would be a
  // different maturity convention.
  if (definition.maturity_week)
    return refuse(ReferenceError::unsupported_material, "/MaturityMonthYear.week");

  // Currency and future settlement currency come from the catalog currency table.
  const auto &currencies = catalog_->definitions().currencies;
  const auto currency = std::find_if(currencies.begin(), currencies.end(),
                                     [&](const auto &c) { return c.id == spec.currency; });
  if (currency == currencies.end())
    return refuse(ReferenceError::definition_conflict, "/currency");
  if (definition.currency != currency->code)
    return refuse(ReferenceError::definition_conflict, "/Currency");
  if (definition.spread) {
    // Template 56 publishes SecuritySubType instead of SettlCurrency.
    if (definition.settl_currency)
      return refuse(ReferenceError::definition_conflict, "/SettlCurrency");
    if (!definition.security_sub_type || definition.security_sub_type->empty())
      return refuse(ReferenceError::definition_conflict, "/SecuritySubType");
  } else {
    if (!definition.settl_currency || *definition.settl_currency != currency->code)
      return refuse(ReferenceError::definition_conflict, "/SettlCurrency");
    if (definition.security_sub_type)
      return refuse(ReferenceError::definition_conflict, "/SecuritySubType");
  }

  // Effective matching algorithm: resolved from the exact policy ID, including the
  // scenario override, never inferred from the advertised letter.
  if (definition.match_algorithm != row.expected_algorithm)
    return refuse(ReferenceError::policy_mismatch, "/MatchAlgorithm");
  // A user-defined flag must agree with the catalog kind: the publisher marks only
  // futures-UDS instruments 'Y'.
  const char expected_user_defined = spec.kind == InstrumentKind::futures_uds ? 'Y' : 'N';
  if (definition.user_defined_instrument != expected_user_defined)
    return refuse(ReferenceError::definition_conflict, "/UserDefinedInstrument");

  // Quantity bounds and lot quantum. MinTradeVol is the catalog lot quantum and
  // MaxTradeVol the per-order maximum; neither is a depth cap.
  if (spec.quantity.lot_quantum <= 0 || spec.quantity.maximum < spec.quantity.lot_quantum)
    return refuse(ReferenceError::numeric, "/quantity");
  if (definition.min_trade_vol != static_cast<std::uint32_t>(spec.quantity.lot_quantum) ||
      definition.max_trade_vol != static_cast<std::uint32_t>(spec.quantity.maximum))
    return refuse(ReferenceError::definition_conflict, "/MinTradeVol");

  // DisplayFactor and tick. The advertised factor must equal the catalog's expected
  // factor, otherwise every price on this instrument would be misscaled.
  if (definition.display_factor_mantissa != row.expected_display_factor)
    return refuse(ReferenceError::definition_conflict, "/DisplayFactor");
  if (!definition.min_price_increment_mantissa)
    return refuse(ReferenceError::definition_conflict, "/MinPriceIncrement");
  // Convert the advertised tick through the instrument's own display rule, so an
  // inexact or misscaled tick is refused by the same exact arithmetic as a quote.
  const auto advertised_tick = native_price_coefficient(
      *definition.min_price_increment_mantissa, row.expected_display_factor, spec.pricing.scale);
  if (!advertised_tick || advertised_tick.value() != row.expected_tick_coefficient)
    return refuse(ReferenceError::definition_conflict, "/MinPriceIncrement");
  if (!definition.spread) {
    // The future multiplier and tick monetary amount are whole-unit decimals; the
    // amount equals catalog tick x multiplier, with no second DisplayFactor applied.
    if (!definition.unit_of_measure_qty_mantissa ||
        *definition.unit_of_measure_qty_mantissa != row.expected_multiplier_mantissa)
      return refuse(ReferenceError::definition_conflict, "/UnitOfMeasureQty");
    if (!definition.min_price_increment_amount_mantissa ||
        *definition.min_price_increment_amount_mantissa != row.expected_tick_amount_mantissa)
      return refuse(ReferenceError::definition_conflict, "/MinPriceIncrementAmount");
  }

  // Exactly one NoEvents row of type 7 at the catalog's trading cutoff.
  if (definition.events.size() != 1)
    return refuse(ReferenceError::unsupported_material, "/NoEvents");
  if (definition.events.front().event_type != kEventTypeLastEligibleTrade)
    return refuse(ReferenceError::unsupported_material, "/NoEvents/EventType");

  // Feed depths: GBX is required and equals the publisher's retained explicit depth;
  // GBI is optional and, when present, equals the expected clamped implied ceiling.
  const NativeFeedType *gbx = nullptr, *gbi = nullptr;
  for (const auto &feed : definition.feeds) {
    if (feed.feed == "GBX" && !gbx)
      gbx = &feed;
    else if (feed.feed == "GBI" && !gbi)
      gbi = &feed;
    else
      // A repeated or unrecognized feed type is additional feed semantics, which is
      // material unsupported input rather than a capability to ignore.
      return refuse(ReferenceError::unsupported_material, "/NoMDFeedTypes");
  }
  if (!gbx || gbx->market_depth != static_cast<std::int8_t>(row.explicit_depth))
    return refuse(ReferenceError::depth_mismatch, "/NoMDFeedTypes/GBX");
  if (gbi) {
    if (!row.implied_depth || gbi->market_depth != static_cast<std::int8_t>(*row.implied_depth))
      return refuse(ReferenceError::depth_mismatch, "/NoMDFeedTypes/GBI");
  }

  // Exactly one instrument-attribute bitset, with no unsupported bit set.
  if (definition.instrument_attributes.size() != 1)
    return refuse(ReferenceError::unsupported_material, "/NoInstAttrib");
  if (definition.instrument_attributes.front() != row.expected_attributes)
    return refuse(ReferenceError::unsupported_material, "/NoInstAttrib/InstAttribValue");
  // Nonempty lot rules are material unsupported input at reference resolution: the
  // decoder parses the group's declared fields, but the receiver admits no lot rule.
  if (!definition.lot_type_rules.empty())
    return refuse(ReferenceError::unsupported_material, "/NoLotTypeRules");

  // Legs in declared order with exact signed ratios, referenced identity and closure.
  if (definition.legs.size() != spec.legs.size())
    return refuse(ReferenceError::leg_mismatch, "/NoLegs");
  if (definition.legs.size() > 26)
    return refuse(ReferenceError::leg_mismatch, "/NoLegs");
  for (std::size_t i = 0; i < definition.legs.size(); ++i) {
    const auto &wire_leg = definition.legs[i];
    const auto &catalog_leg = spec.legs[i];
    // LegSide 1/2 plus a positive magnitude 1..127 encode the catalog's signed ratio.
    // No flattening or reordering may hide a mismatch, so position i is compared to
    // declared position i.
    if (wire_leg.side != 1 && wire_leg.side != 2)
      return refuse(ReferenceError::leg_mismatch, "/NoLegs/LegSide");
    if (wire_leg.ratio <= 0)
      return refuse(ReferenceError::leg_mismatch, "/NoLegs/LegRatioQty");
    const std::int64_t signed_ratio =
        wire_leg.side == 1 ? wire_leg.ratio : -static_cast<std::int64_t>(wire_leg.ratio);
    if (signed_ratio != catalog_leg.signed_contract_ratio)
      return refuse(ReferenceError::leg_mismatch, "/NoLegs/LegRatioQty");
    // Leg closure: the referenced wire identity must be the catalog leg instrument.
    const auto expected = lab_counter(catalog_leg.instrument);
    if (!expected || wire_leg.security_id != *expected)
      return refuse(ReferenceError::leg_mismatch, "/NoLegs/LegSecurityID");
  }

  // Build the material fingerprint. Equivalent repeated Add definitions refresh
  // delivery provenance; a changed fingerprint under the same identity and catalog
  // version is DEFINITION_CONFLICT, which the reducer quarantines.
  std::string material;
  append_field(material, "atlas-md-native-definition/1");
  append_field(material, static_cast<long long>(definition.spread ? 56 : 54));
  append_field(material, static_cast<long long>(definition.security_id));
  append_field(material, static_cast<long long>(definition.appl_id));
  append_field(material, static_cast<long long>(definition.market_segment_id));
  append_field(material, definition.security_exchange);
  append_field(material, definition.security_group);
  append_field(material, definition.asset);
  append_field(material, definition.symbol);
  append_field(material, definition.security_type);
  append_field(material, definition.cfi_code);
  append_field(material, definition.currency);
  append_field(material, definition.settl_currency.value_or(std::string{}));
  append_field(material, definition.security_sub_type.value_or(std::string{}));
  append_field(material, std::string(1, definition.match_algorithm));
  append_field(material, std::string(1, definition.user_defined_instrument));
  append_field(material, static_cast<long long>(definition.min_trade_vol));
  append_field(material, static_cast<long long>(definition.max_trade_vol));
  append_field(material, static_cast<long long>(definition.display_factor_mantissa));
  append_field(material, static_cast<long long>(*definition.min_price_increment_mantissa));
  append_field(material,
               static_cast<long long>(definition.unit_of_measure_qty_mantissa.value_or(0)));
  append_field(material,
               static_cast<long long>(definition.min_price_increment_amount_mantissa.value_or(0)));
  append_field(material, static_cast<long long>(definition.maturity_year.value_or(0)));
  append_field(material, static_cast<long long>(definition.maturity_month.value_or(0)));
  append_field(material, static_cast<long long>(definition.maturity_day.value_or(0)));
  append_field(material, static_cast<long long>(definition.events.front().event_type));
  append_field(material, static_cast<long long>(definition.events.front().event_time));
  for (const auto &feed : definition.feeds) {
    append_field(material, feed.feed);
    append_field(material, static_cast<long long>(feed.market_depth));
  }
  append_field(material, static_cast<long long>(definition.instrument_attributes.front()));
  for (const auto &leg : definition.legs) {
    append_field(material, static_cast<long long>(leg.security_id));
    append_field(material, static_cast<long long>(leg.side));
    append_field(material, static_cast<long long>(leg.ratio));
  }

  VerifiedDefinition verified;
  verified.instrument = id;
  verified.catalog = catalog_ref_;
  verified.definition_version = spec.definition_version;
  verified.effective_policy = row.effective_policy;
  verified.native_fingerprint = sha256(material);
  verified.source = source;
  verified.last_update_time = definition.last_update_time;
  verified.explicit_depth = static_cast<std::uint16_t>(gbx->market_depth);
  if (gbi)
    verified.implied_depth = static_cast<std::uint16_t>(gbi->market_depth);
  return verified;
}

// Convert a native price mantissa into an exact Price for one instrument.
Result<Price, ReferenceFault> NativeReferenceResolver::price(InstrumentId instrument,
                                                             std::int64_t mantissa) const noexcept {
  const auto row = resolved_.find(instrument);
  if (row == resolved_.end())
    return Result<Price, ReferenceFault>::failure(
        fault(ReferenceError::definition_missing, "/instrument"));
  const auto coefficient = native_price_coefficient(mantissa, row->second.expected_display_factor,
                                                    row->second.spec->pricing.scale);
  if (!coefficient)
    return Result<Price, ReferenceFault>::failure(
        scoped_fault(ReferenceError::numeric, "/MDEntryPx", instrument, row->second.security_id));
  // Price carries its instrument key so a coefficient cannot be read at another
  // instrument's scale.
  return Price{coefficient.value(), instrument};
}

// Project a native whole-contract count onto the instrument's quantity domain.
Result<ContractQty, ReferenceFault>
NativeReferenceResolver::quantity(InstrumentId instrument,
                                  std::int64_t native_steps) const noexcept {
  const auto row = resolved_.find(instrument);
  if (row == resolved_.end())
    return Result<ContractQty, ReferenceFault>::failure(
        fault(ReferenceError::definition_missing, "/instrument"));
  const auto &quantity_spec = row->second.spec->quantity;
  // This native subset publishes whole contract counts only; a different quantity
  // domain would need its own projection rather than a reinterpretation of steps.
  if (quantity_spec.domain != QuantityDomain::contract)
    return Result<ContractQty, ReferenceFault>::failure(
        scoped_fault(ReferenceError::unsupported_material, "/quantity/domain", instrument,
                     row->second.security_id));
  const auto value = ContractQty::make(native_steps);
  if (!value)
    return Result<ContractQty, ReferenceFault>::failure(
        scoped_fault(ReferenceError::numeric, "/MDEntrySize", instrument, row->second.security_id));
  // The lot quantum applies to every published size; the per-order maximum does not,
  // because aggregated depth legitimately exceeds it.
  if (quantity_spec.lot_quantum <= 0 || native_steps % quantity_spec.lot_quantum != 0)
    return Result<ContractQty, ReferenceFault>::failure(scoped_fault(
        ReferenceError::numeric, "/quantity/lot_quantum", instrument, row->second.security_id));
  return value.value();
}

// Check that a price belongs to the instrument's admitted domain and tick grid.
Result<bool, ReferenceFault>
NativeReferenceResolver::check_price_domain(InstrumentId instrument, Price price,
                                            bool require_tick) const noexcept {
  const auto row = resolved_.find(instrument);
  if (row == resolved_.end())
    return Result<bool, ReferenceFault>::failure(
        fault(ReferenceError::definition_missing, "/instrument"));
  // A Price may only be interpreted at its own instrument's scale.
  if (price.unit != instrument)
    return Result<bool, ReferenceFault>::failure(
        scoped_fault(ReferenceError::numeric, "/price/unit", instrument, row->second.security_id));
  const auto &pricing = row->second.spec->pricing;
  const auto whole = from_scaled(price.coefficient, pricing.scale);
  if (!whole)
    return Result<bool, ReferenceFault>::failure(scoped_fault(
        ReferenceError::numeric, "/price/coefficient", instrument, row->second.security_id));
  // Negative prices are valid where the instrument domain permits them, so the bounds
  // are compared rather than the sign.
  if ((pricing.lower && whole.value() < *pricing.lower) ||
      (pricing.upper && whole.value() > *pricing.upper))
    return Result<bool, ReferenceFault>::failure(scoped_fault(
        ReferenceError::numeric, "/pricing/bounds", instrument, row->second.security_id));
  if (require_tick) {
    const auto legal = legal_tick(whole.value(), pricing.bands);
    if (!legal || !legal.value())
      return Result<bool, ReferenceFault>::failure(scoped_fault(
          ReferenceError::numeric, "/pricing/bands", instrument, row->second.security_id));
  }
  return true;
}

} // namespace atlas::market_data
