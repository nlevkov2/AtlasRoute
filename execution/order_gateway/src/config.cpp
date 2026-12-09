// Cold admission of the order gateway client; see config.hpp for the rules.
//
// Purpose and ownership
//   Runs once on the cold supervisor thread before any socket exists. Collects every
//   error it can find (rather than stopping at the first) so an operator sees the whole
//   mismatch set, then publishes immutable settings only if the set is empty.
//
// Bounds and evidence
//   Memory admission uses the fixed compiled maxima from types.hpp plus the configured
//   digest/successor/recovery bounds, with checked addition. Credentials never appear in
//   error detail strings; only the reference name does.
#include <algorithm>
#include <arpa/inet.h>
#include <atlas/order_gateway/config.hpp>
#include <atlas/wire/codec.hpp>
#include <limits>
#include <set>

namespace atlas::order_gateway {
namespace {

// Expected LAB endpoint→segment registry for this module (spec §2).
bool registry_pair(std::uint32_t endpoint, std::uint32_t segment) {
  return endpoint >= 1 && endpoint <= 4 && endpoint == segment;
}

// Map one descriptor family token to the catalog family.
std::optional<Family> family_token(std::string_view token) {
  static const std::pair<std::string_view, Family> table[] = {{"OUTRIGHT", Family::outright},
                                                              {"SP", Family::sp},
                                                              {"SD", Family::sd},
                                                              {"AQ", Family::aq},
                                                              {"BF", Family::bf},
                                                              {"CF", Family::cf},
                                                              {"RATIO", Family::ratio},
                                                              {"EA", Family::ea},
                                                              {"SA", Family::sa},
                                                              {"FS", Family::fs}};
  for (const auto &[name, family] : table)
    if (name == token)
      return family;
  return std::nullopt;
}

// Checked u64 accumulation; saturates to max on overflow so admission fails closed.
void add(std::uint64_t &total, std::uint64_t value) {
  total = value > std::numeric_limits<std::uint64_t>::max() - total
              ? std::numeric_limits<std::uint64_t>::max()
              : total + value;
}

} // namespace

// Stable spelling for every reason code.
const char *reason_name(Reason reason) noexcept {
  switch (reason) {
  case Reason::none:
    return "NONE";
  case Reason::route_mismatch:
    return "ROUTE_MISMATCH";
  case Reason::config_mismatch:
    return "CONFIG_MISMATCH";
  case Reason::capability_mismatch:
    return "CAPABILITY_MISMATCH";
  case Reason::epoch_mismatch:
    return "EPOCH_MISMATCH";
  case Reason::protocol_length:
    return "PROTOCOL_LENGTH";
  case Reason::protocol_version:
    return "PROTOCOL_VERSION";
  case Reason::protocol_type:
    return "PROTOCOL_TYPE";
  case Reason::protocol_body:
    return "PROTOCOL_BODY";
  case Reason::sequence_gap:
    return "SEQUENCE_GAP";
  case Reason::integrity_conflict:
    return "INTEGRITY_CONFLICT";
  case Reason::unverifiable_duplicate:
    return "UNVERIFIABLE_DUPLICATE";
  case Reason::local_backpressure:
    return "LOCAL_BACKPRESSURE";
  case Reason::ingress_stalled:
    return "INGRESS_STALLED";
  case Reason::credit_wait_expired:
    return "CREDIT_WAIT_EXPIRED";
  case Reason::connect_timeout:
    return "CONNECT_TIMEOUT";
  case Reason::handshake_timeout:
    return "HANDSHAKE_TIMEOUT";
  case Reason::frame_timeout:
    return "FRAME_TIMEOUT";
  case Reason::write_timeout:
    return "WRITE_TIMEOUT";
  case Reason::report_timeout:
    return "REPORT_TIMEOUT";
  case Reason::snapshot_required:
    return "SNAPSHOT_REQUIRED";
  case Reason::recovery_history_missing:
    return "RECOVERY_HISTORY_MISSING";
  case Reason::recovery_exhausted:
    return "RECOVERY_EXHAUSTED";
  case Reason::counter_exhausted:
    return "COUNTER_EXHAUSTED";
  case Reason::fence_incomplete:
    return "FENCE_INCOMPLETE";
  case Reason::drain_incomplete:
    return "DRAIN_INCOMPLETE";
  case Reason::connect_failed:
    return "CONNECT_FAILED";
  case Reason::peer_closed:
    return "PEER_CLOSED";
  case Reason::read_failed:
    return "READ_FAILED";
  case Reason::write_failed:
    return "WRITE_FAILED";
  case Reason::handshake_refused:
    return "HANDSHAKE_REFUSED";
  case Reason::identity_mismatch:
    return "IDENTITY_MISMATCH";
  case Reason::heartbeat_expired:
    return "HEARTBEAT_EXPIRED";
  case Reason::authorization_stale:
    return "AUTHORIZATION_STALE";
  case Reason::authorization_expired:
    return "AUTHORIZATION_EXPIRED";
  case Reason::dispatch_revoked:
    return "DISPATCH_REVOKED";
  case Reason::session_not_ready:
    return "SESSION_NOT_READY";
  case Reason::control_stalled:
    return "CONTROL_STALLED";
  case Reason::shutdown:
    return "SHUTDOWN";
  case Reason::resource_exhausted:
    return "RESOURCE_EXHAUSTED";
  case Reason::invalid_request:
    return "INVALID_REQUEST";
  case Reason::unsupported_profile:
    return "UNSUPPORTED_PROFILE";
  case Reason::memory_budget:
    return "MEMORY_BUDGET";
  case Reason::zero_progress:
    return "ZERO_PROGRESS";
  case Reason::reconnect_exhausted:
    return "RECONNECT_EXHAUSTED";
  case Reason::session_closed:
    return "SESSION_CLOSED";
  case Reason::shared_account_recovery_unavailable:
    return "SHARED_ACCOUNT_RECOVERY_UNAVAILABLE";
  case Reason::ownership_fault:
    return "OWNERSHIP_FAULT";
  case Reason::credential_reference:
    return "CREDENTIAL_REFERENCE";
  }
  return "REASON_UNKNOWN";
}

// Stable spelling for every session state projection.
const char *session_state_name(SessionState state) noexcept {
  switch (state) {
  case SessionState::configured:
    return "CONFIGURED";
  case SessionState::connecting:
    return "CONNECTING";
  case SessionState::handshaking:
    return "HANDSHAKING";
  case SessionState::reconciling:
    return "RECONCILING";
  case SessionState::ready_new:
    return "READY_NEW";
  case SessionState::quiesced:
    return "QUIESCED";
  case SessionState::quiesced_recovery:
    return "QUIESCED_RECOVERY";
  case SessionState::snapshot_pending:
    return "SNAPSHOT_PENDING";
  case SessionState::disconnected:
    return "DISCONNECTED";
  case SessionState::backoff:
    return "BACKOFF";
  case SessionState::blocked_reconciliation:
    return "BLOCKED_RECONCILIATION";
  case SessionState::failed:
    return "FAILED";
  case SessionState::quiesced_shutdown:
    return "QUIESCED_SHUTDOWN";
  case SessionState::draining:
    return "DRAINING";
  case SessionState::closed:
    return "CLOSED";
  }
  return "STATE_UNKNOWN";
}

// Resolve an artifact's exact-byte hash by role; absent or duplicated roles fail.
std::optional<ContentHash> artifact_hash(const std::vector<ArtifactReference> &artifacts,
                                         std::string_view role) {
  std::optional<ContentHash> found;
  for (const auto &artifact : artifacts)
    if (artifact.role == role) {
      if (found)
        return std::nullopt; // ambiguous role: refuse rather than pick one
      found = artifact.hash;
    }
  return found;
}

// Accept only numeric literals; no resolver, no DNS, no discovery.
bool numeric_address(const std::string &address) {
  unsigned char buffer[16];
  return inet_pton(AF_INET, address.c_str(), buffer) == 1 ||
         inet_pton(AF_INET6, address.c_str(), buffer) == 1;
}

// Statically reviewed descriptor bindings. Different meanings require different hashes.
std::optional<CapabilityProfile> bound_capability(std::string_view descriptor) {
  if (descriptor != kBaselineCapabilityDescriptor)
    return std::nullopt;
  CapabilityProfile profile;
  profile.hash = atlas::sha256(descriptor).bytes;
  profile.ioc = true;
  profile.limit_orders = true;
  // Parse the family list after "marketlab-v1:IOC:".
  const auto list = descriptor.substr(descriptor.rfind(':') + 1);
  std::size_t start = 0;
  while (start <= list.size()) {
    const auto end = std::min(list.find(',', start), list.size());
    if (auto family = family_token(list.substr(start, end - start)))
      profile.families.push_back(*family);
    else
      return std::nullopt;
    start = end + 1;
  }
  return profile;
}

// Fixed preallocated/maximum memory the admitted configuration can hold.
MemoryLayout memory_layout(std::size_t sessions, std::uint32_t digests,
                           std::uint32_t successor_frames, std::uint64_t successor_bytes,
                           std::uint64_t recovery_bytes) {
  MemoryLayout m;
  m.rx_pool = std::uint64_t{kRxPoolSlots} * kMaxFrameBytes;
  // Each attempt: read scratch, bounded assembly, one immutable active-write frame and
  // one held inbound frame awaiting pool/lane capacity.
  m.attempt_buffers = std::uint64_t{kMaxAttempts} * (kReadScratchBytes + 3 * kMaxFrameBytes);
  m.lanes = kNewLaneCapacity * sizeof(NewOrderDescriptor) +
            kControlLaneCapacity * sizeof(ControlDescriptor) +
            (kEventLaneCapacity + kLifecycleLaneCapacity) * sizeof(IoEvent);
  m.pending = sessions * (kPendingNewPerSession * sizeof(NewOrderDescriptor) +
                          kPendingControlPerSession * sizeof(ControlDescriptor));
  m.duplicate_caches = sessions * kPhysicalDuplicateCache * (sizeof(std::uint64_t) + 32);
  // Original-report digests plus report-identity digests, with map node overhead.
  m.integrity = sessions * std::uint64_t{digests} * 2 * (8 + 32 + 32);
  m.successors = sessions * (successor_bytes + std::uint64_t{successor_frames} * 64);
  m.recovery = recovery_bytes; // one account episode at a time
  m.metadata = 1ull << 20;     // fixed tables, fence detail, attempt records
  for (auto part : {m.rx_pool, m.attempt_buffers, m.lanes, m.pending, m.duplicate_caches,
                    m.integrity, m.successors, m.recovery, m.metadata})
    add(m.total, part);
  return m;
}

// Resolve the whole binding against the bundle; all-or-nothing.
Result<ClientSettings, std::vector<AdmissionError>> admit(const SharedContractBundle &bundle,
                                                          const BindingInput &binding,
                                                          const CredentialResolver &credentials) {
  using Out = Result<ClientSettings, std::vector<AdmissionError>>;
  std::vector<AdmissionError> errors;
  const auto fail = [&](Reason reason, std::string path, std::string detail) {
    errors.push_back({reason, std::move(path), std::move(detail)});
  };
  ClientSettings settings;
  const auto &run = bundle.configuration;
  if (binding.schema != kBindingSchema)
    fail(Reason::config_mismatch, "/schema", "unsupported binding schema");
  if (!bundle.foundation || !bundle.foundation->catalog)
    fail(Reason::config_mismatch, "/bundle", "bundle has no foundation catalog");
  if (binding.id_prefix == 0)
    fail(Reason::config_mismatch, "/id_prefix", "producer prefix must be nonzero");
  if (binding.client_id == wire::Id{})
    fail(Reason::identity_mismatch, "/client_id", "client identity must be nonzero");
  if (binding.host_id == wire::Id{} || binding.boot_id == wire::Id{})
    fail(Reason::identity_mismatch, "/boot", "host and boot identities must be nonzero");
  const auto config_hash = artifact_hash(bundle.artifacts, "CONFIGURATION");
  if (!config_hash)
    fail(Reason::config_mismatch, "/artifacts/CONFIGURATION", "missing or ambiguous");
  std::optional<ContentHash> catalog_hash;
  if (bundle.foundation) {
    catalog_hash = artifact_hash(bundle.foundation->artifacts, "CATALOG");
    if (!catalog_hash)
      fail(Reason::config_mismatch, "/foundation/artifacts/CATALOG", "missing or ambiguous");
  }
  // Deadlines must be positive; the episode budget wins over nominal retries.
  const auto &d = binding.deadlines;
  for (auto value :
       {d.connect_ns, d.handshake_ns, d.incomplete_frame_ns, d.frame_write_ns,
        d.max_queue_residence_ns, d.control_queue_ns, d.heartbeat_interval_ns, d.first_report_ns,
        d.terminal_report_ns, d.recovery_episode_ns, d.read_stall_ns, d.fence_ns,
        d.shutdown_drain_ns, d.backoff_first_ns, d.backoff_second_ns})
    if (value <= 0) {
      fail(Reason::config_mismatch, "/deadlines", "every deadline must be positive");
      break;
    }
  if (d.heartbeat_missed_intervals == 0 || d.reconnect_attempts == 0 || d.reconnect_attempts > 3)
    fail(Reason::config_mismatch, "/deadlines", "heartbeat misses/reconnect attempts out of range");
  const auto &c = binding.credits;
  if (!c.new_rate || !c.new_burst || !c.control_rate || !c.control_burst ||
      c.urgent_reserve >= c.control_burst)
    fail(Reason::config_mismatch, "/credits",
         "credit policy must be positive with a usable reserve");
  if (binding.segments.empty() || binding.segments.size() > kMaxSessions)
    fail(Reason::route_mismatch, "/segments", "between one and four segment sessions required");

  std::set<std::uint32_t> endpoints;
  std::set<wire::Id> session_ids;
  for (std::size_t i = 0; i < binding.segments.size() && i < kMaxSessions; ++i) {
    const auto &input = binding.segments[i];
    const auto path = "/segments/" + std::to_string(i);
    SessionSettings session;
    session.slot = static_cast<std::uint8_t>(i);
    session.endpoint = input.endpoint;
    session.segment = input.segment;
    if (input.endpoint == 5)
      fail(Reason::route_mismatch, path, "broker endpoint 5 is excluded from the segment client");
    else if (!registry_pair(input.endpoint, input.segment))
      fail(Reason::route_mismatch, path, "endpoint/segment pair outside the LAB registry");
    if (!endpoints.insert(input.endpoint).second)
      fail(Reason::route_mismatch, path, "duplicate endpoint binding");
    if (input.session_id == wire::Id{} || !session_ids.insert(input.session_id).second)
      fail(Reason::identity_mismatch, path + "/session_id", "zero or duplicate session identity");
    if (input.expected_account == wire::Id{})
      fail(Reason::identity_mismatch, path + "/expected_account", "account identity required");
    if (input.expected_epoch == 0)
      fail(Reason::epoch_mismatch, path + "/expected_epoch", "expected epoch must be positive");
    // Exactly one manifest binding with this endpoint and segment.
    const EndpointBinding *manifest = nullptr;
    std::size_t matches = 0;
    for (const auto &entry : run.segments)
      if (entry.id.value() == input.endpoint) {
        ++matches;
        if (entry.segment.value() == input.segment)
          manifest = &entry;
      }
    if (matches != 1 || !manifest) {
      fail(Reason::route_mismatch, path, "no unique manifest segment for endpoint/segment");
    } else {
      if (manifest->protocol != Protocol::lab_gateway_v1)
        fail(Reason::route_mismatch, path, "manifest protocol is not LAB_GATEWAY_V1");
      if (!numeric_address(manifest->address))
        fail(Reason::route_mismatch, path, "manifest address must be a numeric literal");
      if (manifest->port == 0)
        fail(Reason::route_mismatch, path, "manifest port must be nonzero");
      if (manifest->session_epoch.value() != input.expected_epoch)
        fail(Reason::epoch_mismatch, path, "binding epoch differs from manifest session epoch");
      session.address = manifest->address;
      session.port = manifest->port;
      session.key = SessionKey{run.run, manifest->id, manifest->segment, manifest->session,
                               manifest->session_epoch};
    }
    // Capability: exact hash of exact descriptor bytes, statically bound.
    const auto descriptor_hash = atlas::sha256(input.capability_descriptor).bytes;
    if (descriptor_hash != input.expected_capability_hash)
      fail(Reason::capability_mismatch, path, "capability hash differs from descriptor bytes");
    auto profile = bound_capability(input.capability_descriptor);
    if (!profile)
      fail(Reason::capability_mismatch, path, "capability descriptor is not a bound profile");
    else
      session.capability = *profile;
    // Credential via the manifest's secret references only.
    const auto &references = run.secret_references;
    if (std::find(references.begin(), references.end(), input.credential_reference) ==
        references.end()) {
      fail(Reason::credential_reference, path, "credential reference not in the run manifest");
    } else {
      auto credential = credentials ? credentials(input.credential_reference) : std::nullopt;
      if (!credential || credential->size() > 256)
        fail(Reason::credential_reference, path, "credential reference did not resolve");
      else
        session.credential = std::move(*credential);
    }
    session.run_id = run.run.bytes();
    session.session_id = input.session_id;
    session.client_id = binding.client_id;
    session.account_id = input.expected_account;
    session.expected_epoch = input.expected_epoch;
    if (config_hash)
      session.config_hash = config_hash->bytes;
    if (catalog_hash)
      session.catalog_hash = catalog_hash->bytes;
    session.capability_hash = input.expected_capability_hash;
    settings.sessions.push_back(std::move(session));
  }
  // An account carried by more than one session is shared: its recovery must be one
  // account-wide cut, which needs the (not yet available) v3 vector contract.
  for (auto &session : settings.sessions)
    session.account_shared =
        std::count_if(settings.sessions.begin(), settings.sessions.end(), [&](const auto &other) {
          return other.account_id == session.account_id;
        }) > 1;

  // Instrument routing: catalog endpoint/segment only; strategies stay native.
  if (bundle.foundation && bundle.foundation->catalog) {
    const auto &catalog = *bundle.foundation->catalog;
    settings.catalog = bundle.foundation->catalog;
    for (auto &session : settings.sessions) {
      session.catalog_epoch = catalog.definitions().epoch.value();
      for (const auto &spec : catalog.definitions().instruments) {
        if (spec.endpoint.value() != session.endpoint)
          continue;
        if (spec.segment.value() != session.segment) {
          fail(Reason::route_mismatch, "/catalog/" + spec.id.hex(),
               "instrument endpoint and segment disagree with the registry");
          continue;
        }
        bool legs_ok = true;
        for (const auto &leg : spec.legs) {
          const auto *leaf = catalog.find(leg.instrument);
          if (!leaf || leaf->endpoint != spec.endpoint || leaf->segment != spec.segment)
            legs_ok = false;
        }
        if (!legs_ok) {
          fail(Reason::route_mismatch, "/catalog/" + spec.id.hex(),
               "strategy leg owned by another segment");
          continue;
        }
        // Capability intersection: IOC limit orders in a bound family.
        const bool ioc = std::find(spec.time_in_force.begin(), spec.time_in_force.end(),
                                   TimeInForce::ioc) != spec.time_in_force.end();
        const auto &families = session.capability.families;
        if (ioc && session.capability.ioc &&
            std::find(families.begin(), families.end(), spec.family) != families.end())
          session.instruments.push_back(spec.id.bytes());
      }
      std::sort(session.instruments.begin(), session.instruments.end());
      if (session.instruments.empty())
        fail(Reason::unsupported_profile, "/segments/" + std::to_string(session.slot),
             "no catalog instrument intersects the bound capability profile");
    }
  }

  // Memory: the whole layout must fit both the gateway limit and the remaining budget.
  settings.memory =
      memory_layout(settings.sessions.size(), settings.retained_report_digests,
                    settings.successor_frames, settings.successor_bytes, settings.recovery_bytes);
  const auto pool_budget = binding.remaining_pool_budget_bytes != 0
                               ? binding.remaining_pool_budget_bytes
                               : run.bounds.pool_bytes;
  if (settings.memory.total > binding.memory_limit_bytes || settings.memory.total > pool_budget)
    fail(Reason::memory_budget, "/memory",
         "checked layout " + std::to_string(settings.memory.total) + " exceeds admitted budget");
  if (run.bounds.frame_bytes < kHeaderBytes)
    fail(Reason::protocol_length, "/bounds/frame_bytes", "frame bound below header size");
  settings.max_frame_bytes = std::min<std::uint64_t>(run.bounds.frame_bytes, kMaxFrameBytes);

  if (!errors.empty())
    return Out::failure(std::move(errors));
  settings.run_id = run.run.bytes();
  settings.host_id = binding.host_id;
  settings.boot_id = binding.boot_id;
  settings.client_id = binding.client_id;
  settings.id_prefix = binding.id_prefix;
  settings.deadlines = binding.deadlines;
  settings.credits = binding.credits;
  settings.bundle_root = bundle.root;
  if (auto manifest = artifact_hash(bundle.artifacts, "RUN_MANIFEST"))
    settings.run_manifest_hash = *manifest;
  return settings;
}

// Repeated cheap routing/semantic check at enqueue and frame start.
Reason check_order_route(const SessionSettings &session, const Catalog &catalog,
                         const NewOrderDescriptor &order) {
  if (!std::binary_search(session.instruments.begin(), session.instruments.end(),
                          order.instrument_id))
    return Reason::route_mismatch;
  if (order.catalog_epoch != session.catalog_epoch)
    return Reason::authorization_stale;
  if (order.tif != static_cast<std::uint8_t>(wire::TIFCode::ioc_value) || !session.capability.ioc)
    return Reason::unsupported_profile;
  if (order.order_type != static_cast<std::uint8_t>(wire::OrderTypeCode::limit_value))
    return Reason::unsupported_profile;
  wire::NewOrder native{
      order.request_id,         order.child_id,   order.instrument_id, order.catalog_epoch,
      order.definition_version, order.side,       order.order_type,    order.tif,
      order.quantity,           order.limit_price};
  const auto valid = wire::validate_order(native, session.endpoint, catalog);
  if (!valid)
    return valid.error() == wire::Error::scope ? Reason::route_mismatch : Reason::invalid_request;
  return Reason::none;
}

} // namespace atlas::order_gateway
