// Cold admission of the order gateway client: segment resolution, exact identities,
// capability binding and memory budget (spec §5, §14.1).
//
// Purpose and responsibilities
//   Resolve the validated shared contract bundle plus the companion gateway binding into
//   immutable `ClientSettings` before any socket exists. Every failure is reported with a
//   stable reason and path, and admission fails as a whole: no partial settings escape.
//
// Resolution rules
//   * `Connect.config_hash` is the shared bundle's CONFIGURATION artifact hash and
//     `Connect.catalog_hash` the foundation CATALOG artifact hash, resolved by artifact
//     role and exact bytes (never recomputed with simulator utilities).
//   * Each selected segment binding must match exactly one manifest segment entry with
//     the same endpoint and segment; the LAB registry requires 1→energy(1), 2→equity(2),
//     3→rates(3), 4→FX(4). Endpoint 5 (broker) is excluded from this module.
//   * Protocol `lab_gateway_v1`, a numeric IPv4/IPv6 address (no DNS), nonzero port,
//     pinned session/account/client identities and a positive expected session epoch.
//   * Each admitted instrument routes by its catalog `segment`/`endpoint`, never by symbol
//     text. Strategy legs must belong to the same segment/endpoint as the target.
//   * The expected capability hash must equal SHA-256 of the supplied descriptor bytes and
//     the descriptor must be a reviewed, statically bound profile. The baseline profile is
//     the simulator's exact implementation string; it is not an exhaustive instrument
//     capability claim. An unbound hash prevents READY_NEW.
//   * The checked memory layout sum must fit the gateway limit and the remaining run-wide
//     pool budget the caller states for this module.
//
// Ownership
//   Cold supervisor thread constructs; the result is immutable and shared read-only with
//   the core facade and the reactor. Credentials are resolved through the caller's
//   secret resolver and held only in `SessionSettings::credential`; they are never part of
//   reason/detail strings.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/order_gateway/types.hpp>
#include <atlas/wire/primitives.hpp>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace atlas::order_gateway {

// Schema identity of the companion binding.
inline constexpr std::string_view kBindingSchema = "atlas-order-gateway-client/1";
// Exact baseline capability descriptor bytes used by the inspected simulator segments.
inline constexpr std::string_view kBaselineCapabilityDescriptor =
    "marketlab-v1:IOC:OUTRIGHT,SP,SD,AQ,BF,CF,RATIO,EA,SA,FS";

// One structured admission error.
struct AdmissionError {
  Reason reason = Reason::none;
  std::string path, detail;
};

// Statically reviewed capability profile bound to a descriptor hash.
struct CapabilityProfile {
  wire::Hash hash{};
  bool ioc = false, day = false, limit_orders = false;
  std::vector<Family> families;
  bool uds = false, rfq = false; // unsupported in this build; always false
};

// Companion binding for one selected segment session.
struct SegmentBindingInput {
  std::uint32_t endpoint = 0, segment = 0;
  wire::Id session_id{};       // wire session identity sent in Connect
  wire::Id expected_account{}; // Ready must echo this account
  std::uint64_t expected_epoch = 1;
  wire::Hash expected_capability_hash{};
  std::string capability_descriptor; // exact bytes whose SHA-256 is the expected hash
  std::string credential_reference;  // a manifest secret reference; resolved by caller
};

// Companion binding for the whole client.
struct BindingInput {
  std::string schema{kBindingSchema};
  wire::Id client_id{};
  wire::Id host_id{}, boot_id{};
  std::uint64_t id_prefix = 0; // nonzero producer prefix for attempt/request IDs
  std::vector<SegmentBindingInput> segments;
  Deadlines deadlines{};
  CreditPolicy credits{};
  std::uint64_t memory_limit_bytes = 64ull << 20;
  // Bytes of the run-wide pool budget still available to this module after the receiver
  // and other engine modules have been charged. Zero means "the manifest bound".
  std::uint64_t remaining_pool_budget_bytes = 0;
};

// Resolves a secret reference to credential bytes (at most 256), or nullopt.
using CredentialResolver = std::function<std::optional<wire::Bytes>(std::string_view reference)>;

// Immutable, admitted settings of one segment session.
struct SessionSettings {
  std::uint8_t slot = 0;
  SessionKey key{};
  std::uint32_t endpoint = 0, segment = 0;
  std::string address;
  std::uint16_t port = 0;
  wire::Id run_id{}, session_id{}, client_id{}, account_id{};
  std::uint64_t expected_epoch = 1;
  std::uint64_t catalog_epoch = 0;
  wire::Hash config_hash{}, catalog_hash{}, capability_hash{};
  CapabilityProfile capability;
  wire::Bytes credential; // never logged or exported
  // Instruments this session may carry, by exact 16-byte identity.
  std::vector<wire::Id> instruments;
  // True when another admitted session carries the same futures account. Scalar
  // snapshots cannot atomically replace such an account (spec §12.3).
  bool account_shared = false;
  // Whether the admitted capability profile provides account-wide vector recovery
  // (account recovery aggregate v3). No such profile exists yet, so admission never
  // sets it; it exists so the dependency is explicit at the use site.
  bool account_vector_recovery = false;
};

// Checked memory layout of the admitted configuration.
struct MemoryLayout {
  std::uint64_t rx_pool = 0, attempt_buffers = 0, lanes = 0, pending = 0, duplicate_caches = 0,
                integrity = 0, successors = 0, recovery = 0, metadata = 0, total = 0;
};

// Immutable admitted client settings.
struct ClientSettings {
  wire::Id run_id{}, host_id{}, boot_id{}, client_id{};
  std::uint64_t id_prefix = 0;
  std::shared_ptr<const Catalog> catalog;
  std::vector<SessionSettings> sessions; // slot == index
  Deadlines deadlines{};
  CreditPolicy credits{};
  std::uint64_t max_frame_bytes = kMaxFrameBytes;
  std::uint32_t retained_report_digests = 65536;
  std::uint32_t successor_frames = 256;
  std::uint64_t successor_bytes = 1ull << 20;
  std::uint32_t recovery_chunks = 32;
  std::uint64_t recovery_bytes = 1ull << 20;
  MemoryLayout memory;
  // TEST-ONLY maximum bytes per async_write_some (0 = unlimited). Used by transport tests
  // to guarantee several write completions per frame; never set by admission.
  std::size_t test_write_slice = 0;
  // TEST-ONLY SO_SNDBUF for new sockets (0 = kernel default). With a peer that stops
  // reading it forces genuine kernel write stalls; never set by admission.
  int test_send_buffer = 0;
  // Identities retained for evidence.
  ContentHash bundle_root{}, run_manifest_hash{};
};

// Resolve and validate everything before any socket is opened.
Result<ClientSettings, std::vector<AdmissionError>> admit(const SharedContractBundle &bundle,
                                                          const BindingInput &binding,
                                                          const CredentialResolver &credentials);

// Statically bound capability profiles known to this binary.
std::optional<CapabilityProfile> bound_capability(std::string_view descriptor);

// Compute the checked memory layout for `settings`' bounds (pure, for tests/evidence).
MemoryLayout memory_layout(std::size_t sessions, std::uint32_t digests,
                           std::uint32_t successor_frames, std::uint64_t successor_bytes,
                           std::uint64_t recovery_bytes);

// Find the CONFIGURATION / CATALOG artifact hashes by role (exact bytes).
std::optional<ContentHash> artifact_hash(const std::vector<ArtifactReference> &artifacts,
                                         std::string_view role);

// True for a canonical numeric IPv4 or IPv6 literal; never resolves names.
bool numeric_address(const std::string &address);

// Cheap per-order routing check repeated at enqueue and at frame start: the instrument
// must be admitted on this session, with matching epoch/definition/TIF/type, and the
// strict `wire::validate_order` must accept it. Returns the failing reason or none.
Reason check_order_route(const SessionSettings &session, const Catalog &catalog,
                         const NewOrderDescriptor &order);

} // namespace atlas::order_gateway
