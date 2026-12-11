// Shared core assembly (see assembly.hpp): bundle, receiver and gateway admission, the
// core RuntimePolicyV1 and the initial LedgerFinancialPort state. Moved verbatim out of
// EngineHost::create() so the live host and journal replay share one derivation.
// Ownership: engine host workstream. Thread/role: single caller thread; reads only.
#include <atlas/engine/assembly.hpp>
#include <atlas/execution/ledger_financial_port.hpp>
#include <fstream>
#include <map>
#include <mutex>

namespace atlas::engine {
namespace c = atlas::contracts;
namespace ex = atlas::execution;
namespace gw = atlas::order_gateway;
namespace md = atlas::market_data;

// The build identity of this engine binary (see engine/CMakeLists.txt).
ContentHash measure_engine_build();

namespace {
// Hash of the artifact with `role` in a bundle's artifact list, if present.
std::optional<ContentHash> artifact(const std::vector<ArtifactReference> &rows,
                                    std::string_view role) {
  for (const auto &row : rows)
    if (row.role == role)
      return row.hash;
  return std::nullopt;
}
} // namespace

// The executing binary's SHA-256 (as the receiver runner measures it). The image of a
// running process cannot change (/proc/self/exe names the mapped inode even if the path
// is replaced), so the first successful measurement per path is memoized: hashing a
// sanitizer build under emulation takes tens of seconds and one process (a test, or a
// replay followed by another assembly) may assemble more than once.
std::optional<ContentHash> measure_binary(const std::string &invoked) {
  static std::mutex mutex;
  static std::map<std::string, ContentHash> measured;
  for (const auto &path : {std::string("/proc/self/exe"), invoked}) {
    {
      std::lock_guard lock(mutex);
      if (auto hit = measured.find(path); hit != measured.end())
        return hit->second;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file)
      continue;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.bad() && !bytes.empty()) {
      const auto hash = sha256(bytes);
      std::lock_guard lock(mutex);
      measured.emplace(path, hash);
      return hash;
    }
  }
  return std::nullopt;
}

// Admit every configured input and derive the core policy and initial ledger state.
// Order matters only for which refusal is reported first; nothing here has effects.
Result<CoreAssembly, std::string> assemble_core(const EngineConfig &config,
                                                const std::string &invoked) {
  using Failure = Result<CoreAssembly, std::string>;
  CoreAssembly out;

  // Shared contract bundle (the simulator's own) and its catalog.
  auto bundle = load_shared_bundle(config.shared_bundle);
  if (!bundle)
    return Failure::failure("SHARED_BUNDLE: " + bundle.error().code + " " + bundle.error().path +
                            " " + bundle.error().detail);
  out.bundle = bundle.value();
  out.catalog = out.bundle->foundation->catalog;
  const auto &manifest = out.bundle->configuration;

  // Receiver: admission requires the binding to name this executing binary/build.
  auto binary = measure_binary(invoked);
  if (!binary)
    return Failure::failure("CAPABILITY_UNAVAILABLE: engine binary identity unmeasurable");
  md::ReceiverCapabilities caps;
  caps.engine_native_decoder_tested = false;
  caps.supported_incremental = {ChannelId(101), ChannelId(102), ChannelId(103)};
  caps.binary = *binary;
  caps.build = measure_engine_build();
  auto admitted = md::admit_receiver(config.receiver_binding, caps);
  if (!admitted)
    return Failure::failure(
        "RECEIVER: " + std::string(md::receiver_config_error_name(admitted.error().error)) + ":" +
        admitted.error().path + ": " + admitted.error().detail);
  out.receiver = std::make_unique<md::ReceiverAdmission>(std::move(admitted.value()));
  const auto &binding = out.receiver->binding;
  // The receiver and the gateway must describe the same run and catalog.
  if (binding.run != manifest.run)
    return Failure::failure("RUN_MISMATCH: receiver binding run differs from the shared bundle");
  const auto catalog_hash = artifact(out.bundle->foundation->artifacts, "CATALOG");
  if (!catalog_hash || !(*catalog_hash == binding.catalog_sha256))
    return Failure::failure("CATALOG_MISMATCH: receiver binding catalog differs from the bundle");

  // Gateway admission: one session per configured segment, empty LAB credentials.
  gw::BindingInput input;
  auto id_of = [](const std::string &text) { return parse_id_bytes(text); };
  auto client_id = id_of(config.gateway_client_id);
  auto host_id = id_of(config.host_id);
  auto boot_id = id_of(config.boot_id);
  if (!client_id || !host_id || !boot_id)
    return Failure::failure("CONFIG: invalid gateway/host/boot id");
  input.client_id = client_id.value();
  input.host_id = host_id.value();
  input.boot_id = boot_id.value();
  input.id_prefix = config.gateway_id_prefix;
  for (const auto &segment : config.segments) {
    gw::SegmentBindingInput row;
    row.endpoint = segment.endpoint;
    row.segment = segment.endpoint;
    auto session = id_of(segment.session_id);
    auto account = id_of(segment.expected_account);
    if (!session || !account)
      return Failure::failure("CONFIG: invalid session or account id");
    row.session_id = session.value();
    row.expected_account = account.value();
    row.expected_epoch = 1;
    row.capability_descriptor = std::string(gw::kBaselineCapabilityDescriptor);
    row.expected_capability_hash = sha256(row.capability_descriptor).bytes;
    row.credential_reference = segment.credential_reference;
    input.segments.push_back(std::move(row));
  }
  auto gateway = gw::admit(*out.bundle, input, [](std::string_view) -> std::optional<wire::Bytes> {
    return wire::Bytes{}; // the LAB simulator authenticates no credential
  });
  if (!gateway) {
    const auto &first = gateway.error().front();
    return Failure::failure("GATEWAY_ADMISSION: " + first.path + " " + first.detail);
  }
  out.settings = std::make_shared<gw::ClientSettings>(std::move(gateway.value()));

  // Core policy: identities, hashes, routes of every admitted session instrument.
  auto &policy = out.policy;
  policy.run = manifest.run;
  policy.epoch = manifest.epoch;
  policy.boot = BootId::parse(config.boot_id).value();
  policy.host = HostId::parse(config.host_id).value();
  policy.config_hash.bytes = out.settings->sessions.front().config_hash;
  policy.catalog_hash.bytes = out.settings->sessions.front().catalog_hash;
  const auto profile = artifact(out.bundle->foundation->artifacts, "PROFILES");
  if (!profile)
    return Failure::failure("BUNDLE: foundation has no PROFILES artifact");
  policy.profile_hash = *profile;
  policy.id_prefix = config.core_id_prefix;
  policy.decision_retention = config.decision_retention;
  // Waves are reconciled against the native channels the receiver actually owns.
  for (const auto owner : binding.selected_incremental_channels)
    policy.public_channels.push_back(owner);
  for (const auto &session : out.settings->sessions)
    for (const auto &raw : session.instruments) {
      auto id = InstrumentId::parse(id_hex(raw));
      if (!id)
        continue;
      const auto *spec = out.catalog->find(id.value());
      if (!spec)
        continue;
      policy.routes.push_back({id.value(), session.key, QuantityDomain::contract,
                               c::AccountScope::futures, session.endpoint,
                               spec->catalog_epoch.value(), spec->definition_version});
    }

  // Real financial authority: the canonical ledger adapter over the run configuration.
  auto initial = ex::LedgerFinancialPort::initial(
      manifest.run,
      ex::LedgerPortBinding{policy.config_hash, policy.catalog_hash, policy.profile_hash},
      out.catalog, manifest.account_limits, manifest.authoritative.futures_cash,
      manifest.authoritative.broker_cash, {}, {});
  if (!initial)
    return Failure::failure("LEDGER: " + initial.error().code + " " + initial.error().path + " " +
                            initial.error().detail);
  out.initial_finance = initial.value();

  // Configured TWAP bins, the configured and catalog VWAP profiles; the core turns
  // schedules into grants. Installed last so the ledger binding above is unaffected.
  auto schedule = resolve_schedule(config.schedule, out.catalog->definitions());
  if (!schedule)
    return Failure::failure(schedule.error());
  out.schedule = std::move(schedule.value());
  apply_schedule(policy, out.schedule);
  return out;
}

} // namespace atlas::engine
