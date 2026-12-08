// Engine-owned immutable native reference resolution.
//
// Purpose and responsibilities
//   Map a native wire identity -- (owning incremental ChannelId, source namespace
//   XLAB, SecurityID) -- to an allowlisted catalog InstrumentId, and verify a decoded
//   template 54/56 definition against a receiver-owned projection of the immutable
//   catalog plus the bound effective scenario policies. It also owns the exact
//   per-instrument price and quantity conversions, because both need the
//   instrument's catalog scale and expected DisplayFactor.
//
// Role in the architecture
//   Second core-owned stage, between the pure decoder and the receiver reducer. It
//   turns representation into identity and economics. Everything it returns is a
//   verified fact about an instrument that already exists in the immutable catalog:
//   it never inserts, mutates or invents a definition, and it never resolves identity
//   from a template, segment or source LAB channel as a fallback.
//
// Ownership and assumptions
//   * The resolver holds a shared_ptr to the immutable Catalog and is itself
//     immutable after construction. Construction is the only validation path, so a
//     constructed resolver always has a collision-free wire map.
//   * The wire map is cold state built once per run/configuration barrier. New static
//     economics, leg ratios, scales or policies require a new resolver, which is why
//     there is no mutating member.
//   * Only the LAB producer prefix 1 with a positive counter below INT32_MAX is a
//     valid native SecurityID source. The simulator's own `local_id` helper is
//     deliberately not called from engine code; this header re-derives the mapping
//     from `InstrumentSpec::source_identifier` and the catalog table.
//   * `Symbol` is a diagnostic comparison only, including the publisher's
//     `LAB:ID:<counter>` fallback for aliases longer than twenty characters.
//   * Catalog facts that SBE does not carry -- allocation and quote policies, some
//     strategy multiplier economics, recipe eligibility -- stay authoritative catalog
//     facts. Verification neither checks nor replaces them.
#pragma once
#include <atlas/contracts/market.hpp>
#include <atlas/contracts/native.hpp>
#include <atlas/core/catalog.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable reference-resolution fault codes, exported in evidence and journals.
enum class ReferenceError : std::uint16_t {
  none = 0,
  // The wire identity is not in the owning channel's allowlist, or is not a LAB ID.
  unknown_instrument = 1,
  // Two catalog instruments claim one wire identity, or an allowlist repeats one.
  wire_map_collision = 2,
  // The catalog source identifier does not match the approved LAB prefix/counter form.
  source_identity = 3,
  // The definition arrived on, or declares, the wrong owning channel or segment.
  owner_mismatch = 4,
  // A represented material field disagrees with the immutable catalog projection.
  definition_conflict = 5,
  // A required native definition has not been verified yet.
  definition_missing = 6,
  // Material input outside the admitted subset: Modify/Delete action, nonempty lot
  // rules, unexpected attribute bits, extra event or feed semantics.
  unsupported_material = 7,
  // A value is not exactly representable in its financial domain.
  numeric = 8,
  // The advertised matching algorithm letter disagrees with the effective policy.
  policy_mismatch = 9,
  // A declared feed depth disagrees with the expected GBX/GBI ceiling.
  depth_mismatch = 10,
  // Leg count, order, ratio sign/magnitude, identity or closure is wrong.
  leg_mismatch = 11
};
// Return the stable spelling used in journals, evidence and tests.
const char *reference_error_name(ReferenceError error) noexcept;

// One failure with the narrowest scope known at the point of refusal. `field` names
// the wire field or catalog projection element that disagreed, so a review can tell a
// tick mismatch from a leg mismatch without re-deriving it.
struct ReferenceFault {
  ReferenceError error = ReferenceError::none;
  std::string field;
  // Present when the failing input carried a readable wire identity.
  std::optional<std::int32_t> security_id;
  // Present once identity resolved; absent means the scope is the owning group.
  std::optional<InstrumentId> instrument;
};

// Verified definition provenance. This is what the receiver records when a native
// definition is accepted: it binds the catalog identity and version actually matched,
// the effective policy that was resolved by exact ID, and a fingerprint of the
// material native fields so a later conflicting definition under the same identity and
// version is detected rather than silently applied.
struct VerifiedDefinition {
  InstrumentId instrument;
  CatalogRef catalog;
  // Catalog `definition_version`. SBE carries no AtlasRoute definition-version
  // integer, so this comes from the catalog and never from LastUpdateTime.
  std::uint64_t definition_version = 0;
  MatchingPolicyId effective_policy;
  // SHA-256 over the canonical projection of the material native fields.
  ContentHash native_fingerprint;
  // Source delivery provenance of the observation that carried it.
  MessageKey source;
  // Retained raw source metadata. `last_update_time` changes on market updates in the
  // current publisher, so it is diagnostic provenance, never a version.
  std::uint64_t last_update_time = 0;
  // Declared feed depths actually represented, after projection checks passed.
  std::uint16_t explicit_depth = 0;
  std::optional<std::uint16_t> implied_depth;
};

class NativeReferenceResolver {
public:
  // One owning native incremental channel's immutable binding.
  struct OwnerBinding {
    // Owning incremental channel: the only delivery identity native rows associate to.
    ChannelId incremental;
    // Segment the owning channel belongs to; definitions must declare it.
    SegmentId segment;
    // Allowlisted instruments, exactly as the admitted source binding published them.
    std::vector<InstrumentId> allowlist;
    // The publisher's retained explicit display depth, declared as GBX.
    std::uint16_t explicit_depth = 10;
    // Bound native scenario implied depth; the GBI ceiling is the maximum implied
    // level count across the instrument's catalog profiles clamped by this value.
    std::uint16_t scenario_implied_depth = 1;
  };

  // Validate all bindings and build the immutable wire map.
  //
  // `effective_policies` is the admitted scenario's exact MatchingPolicyId override
  // table keyed by InstrumentId; an absent entry means the catalog's own policy. The
  // override is resolved by exact ID, never by letter-to-policy inference, because
  // several catalog policies share an algorithm letter.
  //
  // Failure returns no partially built resolver: a collision, a non-LAB identity, a
  // wrong owner or segment, or an allowlist outside the catalog all refuse atomically.
  static Result<std::shared_ptr<const NativeReferenceResolver>, ReferenceFault>
  create(std::shared_ptr<const Catalog> catalog, CatalogRef catalog_ref,
         std::vector<OwnerBinding> owners,
         std::map<InstrumentId, MatchingPolicyId> effective_policies);

  // Resolve a wire identity to its immutable catalog specification.
  //
  // Returns nullptr when the identity is unknown on that owner: unknown identity is
  // never inserted into the catalog and never resolved through another owner.
  const InstrumentSpec *resolve(ChannelId owner, InstrumentNamespace source,
                                std::int32_t security_id) const noexcept;

  // Resolve a group/asset-scoped status target: a status whose SecurityID is absent
  // applies to exactly the allowlisted instruments of that owner whose catalog group
  // and asset match. An empty result means the scope is unknown and the caller must
  // fence the owning group.
  std::vector<InstrumentId> resolve_group_scope(ChannelId owner, const std::string &security_group,
                                                const std::string &asset) const;

  // Verify one decoded definition against the catalog projection and bound policies.
  //
  // `owner` is the delivery stream's owning incremental channel, taken from the
  // resolved registry rather than from the message's ApplID; ApplID is then checked
  // against it as an association. Only SecurityUpdateAction 'A' is supported: Modify
  // and Delete invalidate the affected scope pending a reference barrier.
  Result<VerifiedDefinition, ReferenceFault> verify(const NativeDefinition &definition,
                                                    ChannelId owner, MessageKey source) const;

  // Convert a native price mantissa into an exact Price for one instrument.
  //
  // The instrument's expected DisplayFactor and catalog scale are applied, the
  // division must be exact, and the result must fit i64. A feed value outside the
  // representable native envelope fails explicitly even when the catalog's i64 could
  // hold a wider price. Enforcing the instrument's tick or order-entry grid is a
  // separate decision: a public strategy print may legitimately be off that grid.
  Result<Price, ReferenceFault> price(InstrumentId instrument,
                                      std::int64_t mantissa) const noexcept;

  // Project a native whole-contract count onto the instrument's quantity domain.
  //
  // Aggregated MBP depth may exceed the instrument's per-order maximum: that maximum
  // is an order-entry limit, not a depth cap. Only the nonnegative domain, the native
  // wire width and the catalog lot quantum are enforced here.
  Result<ContractQty, ReferenceFault> quantity(InstrumentId instrument,
                                               std::int64_t native_steps) const noexcept;

  // Check that a price belongs to the instrument's admitted domain and tick grid.
  // Book depth prices must satisfy this; public trade prints must not be forced onto
  // the order-entry grid and therefore call it with `require_tick=false`.
  Result<bool, ReferenceFault> check_price_domain(InstrumentId instrument, Price price,
                                                  bool require_tick) const noexcept;

  // Return the immutable catalog this resolver was built against.
  const Catalog &catalog() const noexcept { return *catalog_; }
  // Return the catalog reference recorded with every verified definition.
  const CatalogRef &catalog_ref() const noexcept { return catalog_ref_; }
  // Return the owning channel's allowlist in serialized InstrumentId order, which is
  // the order definition and snapshot loops must deliver reports in.
  const std::vector<InstrumentId> *allowlist(ChannelId owner) const noexcept;
  // Return the effective matching policy resolved for one instrument.
  std::optional<MatchingPolicyId> effective_policy(InstrumentId instrument) const noexcept;
  // Return the GBI depth ceiling expected for one instrument, or absent when the
  // instrument publishes no implied feed.
  std::optional<std::uint16_t> expected_implied_depth(InstrumentId instrument) const noexcept;

private:
  // Only `create` constructs a validated resolver.
  NativeReferenceResolver() = default;

  // Per-instrument resolved facts, computed once at construction so verification does
  // no catalog search on the hot path.
  struct Resolved {
    const InstrumentSpec *spec = nullptr;
    ChannelId owner;
    SegmentId segment;
    std::int32_t security_id = 0;
    MatchingPolicyId effective_policy;
    char expected_algorithm = 0;
    // 10^(9-scale): the only DisplayFactor this envelope admits for the instrument.
    std::int64_t expected_display_factor = 0;
    std::uint16_t explicit_depth = 0;
    std::optional<std::uint16_t> implied_depth;
    // Expected tick as a coefficient at the instrument's catalog scale. The wire
    // MinPriceIncrement is converted through the display rule before comparison.
    std::int64_t expected_tick_coefficient = 0;
    std::optional<std::int64_t> expected_multiplier_mantissa;
    std::optional<std::int64_t> expected_tick_amount_mantissa;
    std::uint32_t expected_attributes = 0;
    std::uint64_t expected_event_time = 0;
    std::string expected_symbol, expected_asset, expected_sub_type;
  };

  std::shared_ptr<const Catalog> catalog_;
  CatalogRef catalog_ref_{};
  // (owner channel, security id) -> resolved instrument. Keyed on the owning channel
  // so the same counter on two owners cannot alias.
  std::map<std::pair<std::uint32_t, std::int32_t>, InstrumentId> wire_map_;
  std::map<InstrumentId, Resolved> resolved_;
  std::map<std::uint32_t, OwnerBinding> owners_;
};

} // namespace atlas::market_data
