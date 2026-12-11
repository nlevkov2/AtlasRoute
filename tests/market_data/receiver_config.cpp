// R4 acceptance tests for the companion receiver binding and admission.
//
// Purpose and responsibilities
//   Cover the serialized-configuration half of MR-25 and the readiness separation of
//   MR-20: a shape-valid legacy binding is admitted for unready development, every
//   negative mutation refuses with its own stable code and exact field path, the
//   effective hash is a deterministic function of the materialized defaults, and no
//   admission path opens a socket.
//
// Role in the architecture
//   These tests are the component runner's cold startup. They exercise
//   `admit_receiver` against the committed publisher fixture, which binds the real
//   source run manifest, shared bundle root, catalog, native layout, clock registry
//   and scenario artifacts.
//
// Ownership and assumptions
//   * No socket, no clock and no simulator process. Negative vectors are applied to a
//     copy of the fixture in a temporary directory; the committed fixture is never
//     edited.
//   * The fixture's binary and build identities are derived from the two documented
//     seed strings the generator uses, so the test and the fixture agree without
//     either inventing a hash. A live run binds its own measured binary instead.
#define BOOST_TEST_MODULE AtlasMarketDataReceiverConfig
#include <atlas/market_data/config.hpp>
#include <boost/test/included/unit_test.hpp>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
namespace c = atlas::contracts;

namespace {

// The committed publisher fixture directory and the companion inside it.
const std::filesystem::path kFixtureDirectory =
    std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/catalog-contract-v2/publisher";
constexpr const char *kCompanion = "receiver-binding.json";
// The documented seeds the fixture generator derives its identities from. A live
// receiver binds its actually measured binary and build instead.
constexpr const char *kBinarySeed = "atlas-md-receiver fixture binary identity";
constexpr const char *kBuildSeed = "atlas-md-receiver fixture build identity";

// Return the binary-owned capability facts that match the committed fixture.
//
// `engine_native_decoder_tested` is deliberately false: the fixture's evidence is
// IMPLEMENTED, so the component is admissible but explicitly not receiver ready.
ReceiverCapabilities fixture_capabilities(bool decoder_tested = false) {
  ReceiverCapabilities capabilities;
  capabilities.engine_native_decoder_tested = decoder_tested;
  capabilities.supported_incremental = {ChannelId(101), ChannelId(102)};
  capabilities.binary = sha256(kBinarySeed);
  capabilities.build = sha256(kBuildSeed);
  return capabilities;
}

// Read one fixture file's exact bytes.
std::string read_file(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  BOOST_REQUIRE_MESSAGE(input.good(), "missing fixture " + path.string());
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

// Copy the whole fixture directory into a fresh temporary tree.
//
// Mutations are applied to the copy so the committed fixture is never edited, which is
// what keeps the negative vectors honest.
class FixtureCopy {
public:
  FixtureCopy() {
    directory_ = std::filesystem::temp_directory_path() /
                 ("atlas-md-receiver-" + std::to_string(++counter_) + "-" +
                  std::to_string(static_cast<unsigned long long>(
                      std::filesystem::hash_value(kFixtureDirectory))));
    std::filesystem::remove_all(directory_);
    std::filesystem::copy(kFixtureDirectory, directory_, std::filesystem::copy_options::recursive);
  }
  ~FixtureCopy() {
    std::error_code code;
    std::filesystem::remove_all(directory_, code);
  }
  FixtureCopy(const FixtureCopy &) = delete;
  FixtureCopy &operator=(const FixtureCopy &) = delete;

  // Return the copied companion's path.
  std::filesystem::path companion() const { return directory_ / kCompanion; }
  // Replace one exact substring inside a copied file, requiring a unique occurrence.
  void edit(const char *relative, const std::string &before, const std::string &after) {
    const auto path = directory_ / relative;
    auto content = read_file(path);
    const auto at = content.find(before);
    BOOST_REQUIRE_MESSAGE(at != std::string::npos, "fixture text not found: " + before);
    BOOST_REQUIRE_MESSAGE(content.find(before, at + before.size()) == std::string::npos,
                          "fixture text is not unique: " + before);
    content.replace(at, before.size(), after);
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output << content;
  }

private:
  static int counter_;
  std::filesystem::path directory_;
};
int FixtureCopy::counter_ = 0;

} // namespace

// MR-25: the committed shape-valid legacy binding is admitted, its defaults are
// materialized, and its readiness outcomes are reported separately.
BOOST_AUTO_TEST_CASE(legacy_binding_is_admitted_unready) {
  const auto admitted = admit_receiver(kFixtureDirectory / kCompanion, fixture_capabilities());
  if (!admitted)
    BOOST_FAIL(std::string("admission refused: ") +
               receiver_config_error_name(admitted.error().error) + " " + admitted.error().path +
               " " + admitted.error().detail);
  const auto &binding = admitted.value().binding;
  // Outcome one: admitted and living. Sockets and the owner loop could run.
  BOOST_CHECK(admitted.value().readiness.admitted);
  // Outcome two is impossible here: the fixture's evidence is IMPLEMENTED and this
  // build reports no tested decoder capability.
  BOOST_CHECK(!admitted.value().readiness.component_ready_possible);
  // Outcome three is never available from the component runner.
  BOOST_CHECK(!admitted.value().readiness.engine_trading_ready);
  const auto &reasons = admitted.value().readiness.unready_reasons;
  const auto has = [&](const char *code) {
    return std::find(reasons.begin(), reasons.end(), code) != reasons.end();
  };
  BOOST_CHECK(has("DECODER_CAPABILITY_UNTESTED"));
  BOOST_CHECK(has("CAPABILITY_EVIDENCE_IMPLEMENTED_ONLY"));
  BOOST_CHECK(has("BOOKS_UNSYNCHRONIZED"));
  BOOST_CHECK(has("ENGINE_TRADING_UNAVAILABLE"));
  // Legacy mode V1 cannot represent a never-updated instrument, so full-channel ALRC
  // installation stays blocked for every selected owner until B1 is bound.
  BOOST_CHECK(has("RECOVERY_LEGACY_MODE_V1"));

  // The committed selection and its canonical sources.
  BOOST_REQUIRE_EQUAL(binding.selected_incremental_channels.size(), 2u);
  BOOST_CHECK_EQUAL(binding.selected_incremental_channels.at(0).value(), 101u);
  BOOST_CHECK_EQUAL(binding.selected_incremental_channels.at(1).value(), 102u);
  // Thirty-eight energy plus three equity instruments, each exactly once.
  BOOST_CHECK_EQUAL(binding.canonical_sources.size(), 41u);
  // Every §9.5 default was materialized from the two empty objects.
  BOOST_CHECK_EQUAL(binding.limits.reorder_packets, 256u);
  BOOST_CHECK_EQUAL(binding.limits.duplicate_cache_packets, 512u);
  BOOST_CHECK_EQUAL(binding.limits.immutable_generations, 8u);
  BOOST_CHECK_EQUAL(binding.limits.reader_leases, 32u);
  BOOST_CHECK_EQUAL(binding.timers.ab_repair_ns, 2000000u);
  BOOST_CHECK_EQUAL(binding.timers.event_timeout_ns, 100000000u);
  BOOST_CHECK_EQUAL(binding.timers.recovery_attempt_ns, 2000000000u);
  BOOST_CHECK_EQUAL(binding.timers.retry_backoff_ns[0], 100000000u);
  BOOST_CHECK_EQUAL(binding.timers.retry_backoff_ns[1], 200000000u);
  BOOST_CHECK_EQUAL(binding.timers.recovery_attempts, 3u);
  BOOST_CHECK_EQUAL(binding.timers.drain_timeout_ns, 5000000000u);
  // Defaults for the optional members.
  BOOST_CHECK(binding.startup_policy == StartupPolicy::midstream_snapshot);
  BOOST_CHECK(binding.transport_mode == TransportMode::manifest_unicast);
  BOOST_REQUIRE_EQUAL(binding.peer_addresses.size(), 1u);
  BOOST_CHECK_EQUAL(binding.peer_addresses.front(), "127.0.0.1");
  BOOST_CHECK(binding.multicast_bindings.empty());
  // The producers are the next free committed values after execution, market and
  // collector, in IO then CORE order.
  BOOST_REQUIRE_EQUAL(binding.producers.size(), 2u);
  BOOST_CHECK(!binding.producers.at(0).core);
  BOOST_CHECK_EQUAL(binding.producers.at(0).producer.value(), 4u);
  BOOST_CHECK(binding.producers.at(1).core);
  BOOST_CHECK_EQUAL(binding.producers.at(1).producer.value(), 5u);
  // The receiver declares its own local-monotonic observation clock rather than
  // relabelling a simulated source clock as observed.
  BOOST_CHECK(binding.receiver_clock.domain == c::ClockDomain::local_monotonic);
  BOOST_CHECK_EQUAL(binding.receiver_clock.clock_id, 3u);

  // The admitted identities are exactly the specification's inspected baseline.
  BOOST_CHECK_EQUAL(hash_hex(binding.shared_bundle_root),
                    "8c14c478060bd18c686395f535def8e978a1e7d6870dc8f98af974237469b053");
  BOOST_CHECK_EQUAL(hash_hex(binding.market_configuration_sha256),
                    "2b467ad98fcdab21acbc7e5c12d49e348c4d12585d0d2627a001cee18271ee14");
  BOOST_CHECK_EQUAL(binding.source_run_manifest.length, 20841u);
  BOOST_CHECK_EQUAL(hash_hex(binding.source_run_manifest.hash),
                    "2ebd3adbebd5830927623bbff4a554ef2eba90e8ce8c46eec336b5f4819246d4");
  BOOST_CHECK_EQUAL(binding.shared_bundle.length, 5629u);
  BOOST_CHECK_EQUAL(hash_hex(binding.shared_bundle.hash),
                    "c5c2eefcdabc165cb89f6073eba49d54f3b38917f490ea99c352399153aac30b");
  // The companion binds the released shared-v2 bytes as its legacy aggregate schema.
  BOOST_REQUIRE_EQUAL(binding.recoveries.size(), 2u);
  for (const auto &recovery : binding.recoveries) {
    BOOST_CHECK(recovery.mode == c::NativeRecoveryMode::lab_alrc_native_cut_v1);
    BOOST_CHECK_EQUAL(recovery.aggregate_schema.length, 152626u);
    BOOST_CHECK_EQUAL(hash_hex(recovery.aggregate_schema.hash),
                      "2ead9f5815702b296797dfe9e38bd2d12fab62927c94914987c2f4361e97215c");
  }
  // The compiled decoder constants and the admitted layout describe the same bytes.
  BOOST_CHECK_EQUAL(hash_hex(binding.native_layout_sha256),
                    "4269f7e239e15a3d4b7da23aebc3eab57d442b45f0200d60c5ef45c649099c80");

  // The immutable wire map covers every canonical source.
  BOOST_REQUIRE(admitted.value().resolver != nullptr);
  BOOST_REQUIRE(admitted.value().resolver->allowlist(ChannelId(101)) != nullptr);
  BOOST_CHECK_EQUAL(admitted.value().resolver->allowlist(ChannelId(101))->size(), 38u);
  BOOST_CHECK_EQUAL(admitted.value().resolver->allowlist(ChannelId(102))->size(), 3u);
  // Rates was not selected, so it has no wire map.
  BOOST_CHECK(admitted.value().resolver->allowlist(ChannelId(103)) == nullptr);

  // The worst-case reservation fits the admitted global ceiling and leaves at least two
  // publishable generations.
  BOOST_CHECK_LE(admitted.value().budget.total, binding.limits.pool_bytes);
  BOOST_CHECK_GE(admitted.value().budget.publishable_generations, 2u);
  BOOST_CHECK_EQUAL(admitted.value().budget.reader_leases, 32u);
}

// MR-25: the effective identity is a deterministic function of the materialized
// binding and is not a field of the document it hashes.
BOOST_AUTO_TEST_CASE(effective_hash_is_deterministic) {
  const auto first = admit_receiver(kFixtureDirectory / kCompanion, fixture_capabilities());
  const auto second = admit_receiver(kFixtureDirectory / kCompanion, fixture_capabilities());
  BOOST_REQUIRE(bool(first) && bool(second));
  BOOST_CHECK(first.value().binding.effective_hash == second.value().binding.effective_hash);
  // The canonical serialization hashes to exactly that identity, and it contains no
  // self-referential hash field.
  const auto canonical = canonical_receiver_binding(first.value().binding);
  BOOST_CHECK(sha256(canonical) == first.value().binding.effective_hash);
  BOOST_CHECK(canonical.find(hash_hex(first.value().binding.effective_hash)) == std::string::npos);
  // Canonical form is compact with sorted keys and no trailing newline.
  BOOST_CHECK(canonical.front() == '{' && canonical.back() == '}');
  BOOST_CHECK(canonical.find(": ") == std::string::npos);
  BOOST_CHECK(canonical.find('\n') == std::string::npos);
  BOOST_CHECK(canonical.find("\"canonical_sources\"") < canonical.find("\"catalog_sha256\""));
  BOOST_CHECK(canonical.find("\"run_epoch\"") < canonical.find("\"run_id\""));

  // Supplying the same defaults explicitly yields the same effective identity, because
  // omitted members are materialized before hashing.
  FixtureCopy copy;
  copy.edit(kCompanion, "\"limits\":{}",
            "\"limits\":{\"reorder_packets\":256,\"duplicate_cache_packets\":512}");
  copy.edit(kCompanion, "\"timers\":{}", "\"timers\":{\"ab_repair_ns\":\"2000000\"}");
  const auto explicit_defaults = admit_receiver(copy.companion(), fixture_capabilities());
  if (!explicit_defaults)
    BOOST_FAIL(std::string("explicit defaults refused: ") +
               receiver_config_error_name(explicit_defaults.error().error) + " " +
               explicit_defaults.error().path);
  BOOST_CHECK(explicit_defaults.value().binding.effective_hash ==
              first.value().binding.effective_hash);
}

// MR-25: every negative mutation refuses with its own stable code and field path.
BOOST_AUTO_TEST_CASE(negative_mutations) {
  // Apply one mutation to a fresh copy and require the expected refusal.
  const auto refuse = [](const std::vector<std::array<std::string, 3>> &edits,
                         ReceiverConfigError expected, const char *why,
                         bool decoder_tested = false) {
    FixtureCopy copy;
    for (const auto &edit : edits)
      copy.edit(edit[0].c_str(), edit[1], edit[2]);
    const auto result = admit_receiver(copy.companion(), fixture_capabilities(decoder_tested));
    BOOST_REQUIRE_MESSAGE(!result, std::string("admitted an invalid binding: ") + why);
    BOOST_CHECK_MESSAGE(std::string(receiver_config_error_name(result.error().error)) ==
                            receiver_config_error_name(expected),
                        std::string(why) + ": expected " + receiver_config_error_name(expected) +
                            " got " + receiver_config_error_name(result.error().error) + " at " +
                            result.error().path);
  };

  // A selection naming an auxiliary stream rather than an incremental owner.
  refuse({{{kCompanion, "\"selected_incremental_channels\":[101,102]",
            "\"selected_incremental_channels\":[101,201]"}}},
         ReceiverConfigError::receiver_config, "auxiliary stream selected as an owner");
  // A selection the binary does not support at all.
  refuse({{{kCompanion, "\"selected_incremental_channels\":[101,102]",
            "\"selected_incremental_channels\":[101,103]"}}},
         ReceiverConfigError::capability_unavailable, "unsupported owner selected");
  // A canonical source row naming the wrong owner for its instrument.
  refuse(
      {{{kCompanion, "{\"channel_id\":102,\"instrument_id\":\"01000000000000001b00000000000000\"}",
         "{\"channel_id\":101,\"instrument_id\":\"01000000000000001b00000000000000\"}"}}},
      ReceiverConfigError::canonical_source_scope, "instrument on another owner");
  // A duplicated canonical source row.
  refuse(
      {{{kCompanion, "{\"channel_id\":101,\"instrument_id\":\"01000000000000000100000000000000\"},",
         "{\"channel_id\":101,\"instrument_id\":\"01000000000000000100000000000000\"},"
         "{\"channel_id\":101,\"instrument_id\":\"01000000000000000100000000000000\"},"}}},
      ReceiverConfigError::canonical_source_scope, "duplicate canonical source");
  // A receiver-only mode V2 selection over a V1 source binding.
  refuse({{{kCompanion, "\"channel_id\":101,\"mode\":\"LAB_ALRC_NATIVE_CUT_V1\"",
            "\"channel_id\":101,\"mode\":\"LAB_ALRC_NATIVE_CUT_V2\""}}},
         ReceiverConfigError::recovery_mode_mismatch, "receiver mode V2 over a V1 source");
  // A wrong shared-bundle root.
  refuse({{{kCompanion,
            "\"shared_bundle_root\":\"8c14c478060bd18c686395f535def8e978a1e7d6870dc8f98af9742374"
            "69b053\"",
            "\"shared_bundle_root\":\"" + std::string(64, 'a') + "\""}}},
         ReceiverConfigError::hash_mismatch, "wrong shared bundle root");
  // A wrong catalog hash.
  refuse({{{kCompanion,
            "\"catalog_sha256\":\"d6a1dc383235c7eb300d900710444cf732d421427f668688aa871dc74868a7"
            "73\"",
            "\"catalog_sha256\":\"" + std::string(64, 'b') + "\""}}},
         ReceiverConfigError::hash_mismatch, "wrong catalog hash");
  // Binding the foundation's CONFIGURATION reference instead of the shared bundle's own
  // CONFIGURATION artifact. Those two artifacts differ in this baseline.
  refuse({{{kCompanion,
            "\"market_configuration_sha256\":\"2b467ad98fcdab21acbc7e5c12d49e348c4d12585d0d2627a0"
            "01cee18271ee14\"",
            "\"market_configuration_sha256\":\"b3636c9661c177a1441556d5d27c94a1c3b010bcecbd6d40c6"
            "58928b51b8f1e4\""}}},
         ReceiverConfigError::hash_mismatch, "foundation CONFIGURATION bound instead of shared");
  // A socket observation clock falsely declared virtual.
  refuse({{{kCompanion, "\"domain\":\"LOCAL_MONOTONIC\"", "\"domain\":\"VIRTUAL_LOGICAL\""}}},
         ReceiverConfigError::clock_binding, "virtual clock for live reception");
  // A producer prefix that collides with the committed source registry.
  refuse({{{kCompanion, "{\"prefix\":\"4\",\"producer_id\":4,\"role\":\"IO\"}",
            "{\"prefix\":\"2\",\"producer_id\":4,\"role\":\"IO\"}"}}},
         ReceiverConfigError::producer_collision, "prefix 2 reused by the receiver");
  // A producer identity that collides with the committed source registry.
  refuse({{{kCompanion, "{\"prefix\":\"4\",\"producer_id\":4,\"role\":\"IO\"}",
            "{\"prefix\":\"4\",\"producer_id\":2,\"role\":\"IO\"}"}}},
         ReceiverConfigError::producer_collision, "producer identity 2 reused");
  // An unknown limit field is refused by the closed schema.
  refuse({{{kCompanion, "\"limits\":{}", "\"limits\":{\"skip_gaps\":true}"}}},
         ReceiverConfigError::receiver_config, "unknown limit field");
  // A zero timeout cannot disable an integrity deadline.
  refuse({{{kCompanion, "\"timers\":{}", "\"timers\":{\"ab_repair_ns\":\"0\"}"}}},
         ReceiverConfigError::receiver_config, "zero repair deadline");
  // A noncanonical number spelling is refused.
  refuse({{{kCompanion, "\"timers\":{}", "\"timers\":{\"ab_repair_ns\":\"02000000\"}"}}},
         ReceiverConfigError::receiver_config, "leading-zero timeout");
  // A JSON number where a canonical decimal string is required.
  refuse({{{kCompanion, "\"timers\":{}", "\"timers\":{\"ab_repair_ns\":2000000}"}}},
         ReceiverConfigError::receiver_config, "numeric timeout");
  // A changed retry cardinality is a receiver-policy version change, not a tunable.
  refuse({{{kCompanion, "\"timers\":{}", "\"timers\":{\"recovery_attempts\":4}"}}},
         ReceiverConfigError::receiver_config, "changed retry cardinality");
  // Nonempty multicast bindings under the manifest unicast transport.
  refuse({{{kCompanion, "\"transport_mode\":\"MANIFEST_UNICAST\"",
            "\"transport_mode\":\"MANIFEST_UNICAST\",\"multicast_bindings\":"
            "[{\"channel_id\":101,\"group_address\":\"239.0.0.1\","
            "\"interface_address\":\"127.0.0.1\",\"path\":\"A\",\"port\":16000}]"}}},
         ReceiverConfigError::receiver_config, "multicast bound under unicast transport");
  // The test transport with no multicast bindings at all.
  refuse({{{kCompanion, "\"transport_mode\":\"MANIFEST_UNICAST\"",
            "\"transport_mode\":\"TEST_MULTICAST\""}}},
         ReceiverConfigError::receiver_config, "test transport without flows");
  // A schema artifact with the expected identity but different bytes.
  refuse({{{"market-data-receiver-v1.schema.json", "\"atlas-md-receiver/1\"",
            "\"atlas-md-receiver/1 \""}}},
         ReceiverConfigError::file_io, "replaced companion schema bytes");
  // An evidence file whose hashes disagree with the bound binary identity.
  refuse({{{kCompanion,
            "\"receiver_binary_sha256\":\"8f0367caf364746d7d49328c36b9ddb3c91e6f47e112b47b13f1ad"
            "408cdd117a\"",
            "\"receiver_binary_sha256\":\"" + std::string(64, 'c') + "\""}}},
         ReceiverConfigError::capability_unavailable, "forged bound binary identity");
  // A snapshot budget above the shared bundle's admitted recovery bytes.
  refuse({{{kCompanion, "\"limits\":{}", "\"limits\":{\"snapshot_bytes\":\"33554432\"}"}}},
         ReceiverConfigError::bound_exceeded, "snapshot budget above the admitted ceiling");
  // An immutable reservation too small for two publishable generations.
  refuse({{{kCompanion, "\"limits\":{}", "\"limits\":{\"immutable_bytes\":\"1\"}"}}},
         ReceiverConfigError::bound_exceeded, "immutable reservation below two generations");
}

// MR-20: a TESTED evidence state plus a tested decoder capability is what makes the
// component-ready outcome possible; neither alone is sufficient.
BOOST_AUTO_TEST_CASE(capability_honesty) {
  // The committed fixture is IMPLEMENTED, so even a tested decoder capability leaves
  // the component-ready outcome impossible.
  const auto implemented =
      admit_receiver(kFixtureDirectory / kCompanion, fixture_capabilities(true));
  BOOST_REQUIRE(bool(implemented));
  BOOST_CHECK(implemented.value().readiness.admitted);
  BOOST_CHECK(!implemented.value().readiness.component_ready_possible);

  // Promoting the evidence file to TESTED alone is not enough either: without the
  // binary's own tested capability the outcome stays impossible.
  {
    FixtureCopy copy;
    copy.edit("receiver-capability-evidence.json", "\"state\":\"IMPLEMENTED\"",
              "\"state\":\"TESTED\"");
    // The companion binds the evidence by exact bytes, so the reference is resealed.
    const auto evidence =
        read_file(copy.companion().parent_path() / "receiver-capability-evidence.json");
    copy.edit(kCompanion, "\"length\":\"618\",\"path\":\"receiver-capability-evidence.json\"",
              "\"length\":\"" + std::to_string(evidence.size()) +
                  "\",\"path\":\"receiver-capability-evidence.json\"");
    copy.edit(kCompanion,
              "\"sha256\":\"75b4bf25b0e055f02b7f71a19033605989f4e21ad169269697e67639cd65e54b\"",
              "\"sha256\":\"" + hash_hex(sha256(evidence)) + "\"");
    const auto untested = admit_receiver(copy.companion(), fixture_capabilities(false));
    if (!untested)
      BOOST_FAIL(std::string("resealed evidence refused: ") +
                 receiver_config_error_name(untested.error().error) + " " + untested.error().path);
    BOOST_CHECK(!untested.value().readiness.component_ready_possible);
    const auto &reasons = untested.value().readiness.unready_reasons;
    BOOST_CHECK(std::find(reasons.begin(), reasons.end(), "DECODER_CAPABILITY_UNTESTED") !=
                reasons.end());
    // Both facts together make the outcome possible, and engine trading still is not.
    const auto both = admit_receiver(copy.companion(), fixture_capabilities(true));
    BOOST_REQUIRE(bool(both));
    BOOST_CHECK(both.value().readiness.component_ready_possible);
    BOOST_CHECK(!both.value().readiness.engine_trading_ready);
  }
}

// MR-18/MR-25: existing manifests need no companion file, and the released loaders
// reject the companion as an unknown root rather than interpreting it.
BOOST_AUTO_TEST_CASE(companion_is_separate_from_released_loaders) {
  // The committed shared bundle still loads on its own, with no companion involved.
  const auto bundle = load_shared_bundle(kFixtureDirectory / "bundle.json");
  if (!bundle)
    BOOST_FAIL(std::string("committed bundle must still load: ") + bundle.error().code);
  // The released shared schemas do not recognize the companion root at all.
  const auto companion = read_file(kFixtureDirectory / kCompanion);
  BOOST_CHECK(!validate_shared_json("v2:configuration", companion));
  BOOST_CHECK(!validate_shared_json("v2:RunManifest", companion));
  BOOST_CHECK(!validate_shared_json("v3:RunManifest", companion));
  // Only the receiver's own trusted registry accepts it.
  BOOST_CHECK(bool(validate_shared_json("receiver:ReceiverRunBinding", companion)));
  // The companion's own schema and journal schema are the exact compiled bytes.
  BOOST_CHECK_EQUAL(
      hash_hex(sha256(read_file(kFixtureDirectory / "market-data-receiver-v1.schema.json"))),
      receiver_schema_sha256());
  BOOST_CHECK_EQUAL(
      hash_hex(sha256(read_file(kFixtureDirectory / "receiver-journal-v1.schema.json"))),
      receiver_journal_schema_sha256());
  // A missing companion refuses with a file error rather than a partial admission.
  const auto absent =
      admit_receiver(kFixtureDirectory / "receiver-binding-absent.json", fixture_capabilities());
  BOOST_REQUIRE(!absent);
  BOOST_CHECK_EQUAL(receiver_config_error_name(absent.error().error), "FILE_IO");
}
