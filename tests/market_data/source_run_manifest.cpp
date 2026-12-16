// Tests of the source run manifest carried by a tag-three shared bundle.
//
// Purpose and responsibilities
//   Recovery mode V2 makes the native publisher stamp `run_manifest_sha256` (the hash of
//   the admitted source run-manifest bytes) into every recovery aggregate, but the
//   publisher is given only the shared bundle. Under atlas-contracts/3.0.0 the bundle
//   therefore carries the exact manifest bytes as the artifact `SOURCE_RUN_MANIFEST`, and
//   the publisher reads its hash like config_hash/catalog_hash. These tests pin the rules
//   the core loader (`load_shared_bundle`) and the receiver companion (`admit_receiver`)
//   enforce for that artifact:
//     * optional under mode V1, required (RECOVERY_CONTRACT_UNAVAILABLE) under mode V2;
//     * meaningful only under tag three (a tag-two bundle naming it is refused);
//     * the carried manifest must itself be a tag-three manifest that admits on its own,
//       and its own refusal keeps its code, with the path prefixed /SOURCE_RUN_MANIFEST;
//     * it must describe exactly the run the bundle configures (manifest minus `kind` and
//       `artifacts` equals CONFIGURATION minus `kind`), and every artifact it references
//       must be one the bundle admitted (CONFIGURATION: the bundle's own or the
//       foundation's);
//     * a run manifest can never reference a run manifest (no hash cycle);
//     * the receiver companion must bind the same manifest bytes the bundle carries.
//
// Role in the architecture
//   Engine-side half of the V2 run-manifest agreement with the simulator owner
//   (docs/specs/02-market-data-receiver.md §8.4.2). The simulator side (filling
//   `OwnerContext::run_manifest_sha256` from this artifact) belongs to marketlab.
//
// Ownership and assumptions
//   * Bundles are derived at run time from the committed v2 publisher fixture by
//     `tests/shared/scenario_v3_fixture.hpp` in fresh temporary directories; no committed
//     fixture or released schema is edited.
//   * The receiver case rebinds the copied companion's source-identity fields (shared
//     bundle reference and root, run manifest, market configuration, scenario) to the
//     derived bundle, using the same seeds as `tests/market_data/receiver_config.cpp`.
#define BOOST_TEST_MODULE AtlasSourceRunManifest
#include "../shared/scenario_v3_fixture.hpp"

#include <atlas/market_data/config.hpp>
#include <boost/test/included/unit_test.hpp>

#include <filesystem>
#include <string>

using namespace atlas;
namespace f = atlas::test::scenario_v3;
using f::Json;

namespace {

const std::filesystem::path kSource = ATLAS_SOURCE_DIR;
const std::string kRole = "SOURCE_RUN_MANIFEST";
const std::string kWhere = "/artifacts/SOURCE_RUN_MANIFEST";

// Describe a load outcome for a failure message: empty on success, else code/path/detail.
template <class R> std::string why(const R &result) {
  return result ? std::string()
                : result.error().code + " " + result.error().path + " " + result.error().detail;
}

// Require `result` to fail with exactly `code` at `path`, and, when `detail` is given,
// with a detail containing it (several checks share one code and path, so the detail is
// what proves which check refused).
template <class R>
void refused(const R &result, const std::string &code, const std::string &path,
             const std::string &detail = {}) {
  BOOST_REQUIRE_MESSAGE(!result, "expected " + code + " at " + path + ", but it loaded");
  BOOST_CHECK_EQUAL(result.error().code, code);
  BOOST_CHECK_EQUAL(result.error().path, path);
  BOOST_CHECK_MESSAGE(result.error().detail.find(detail) != std::string::npos,
                      "detail '" + result.error().detail + "' lacks '" + detail + "'");
}

// A minimal valid scenario: the publisher's resting M03 offer only.
Json offer_only() { return Json::array({f::m03_offer()}); }

// Options for a v3 bundle with the given recovery mode and manifest artifact.
f::Options options(bool recovery_v2, bool carries_manifest) {
  f::Options o;
  o.recovery_v2 = recovery_v2;
  o.source_run_manifest = carries_manifest;
  return o;
}

// The bundle's admitted artifact of `role`, or nullptr.
const ArtifactReference *artifact_of(const SharedContractBundle &bundle, const std::string &role) {
  for (const auto &a : bundle.artifacts)
    if (a.role == role)
      return &a;
  return nullptr;
}

// Rewrite the bundle's SOURCE_RUN_MANIFEST reference to `path` and reseal its root.
void point_manifest_at(const f::Bundle &bundle, const std::string &path) {
  auto document = Json::parse(f::read_bytes(bundle.bundle()));
  f::rebind(document["artifacts"], bundle.dir, kRole, path);
  document["root"] = f::index_root(document["artifacts"]);
  f::write_json(bundle.bundle(), document);
}

// Apply `edit` to the run manifest, then reseal the bundle's reference to it.
template <class Edit> void edit_manifest(const f::Bundle &bundle, Edit edit) {
  auto manifest = Json::parse(f::read_bytes(bundle.manifest()));
  edit(manifest);
  f::write_json(bundle.manifest(), manifest);
  point_manifest_at(bundle, "run-manifest.json");
}

} // namespace

// Mode V1: the artifact is optional. Without it the v3 bundle loads as before.
BOOST_AUTO_TEST_CASE(mode_v1_without_manifest_loads) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, false));
  const auto loaded = load_shared_bundle(bundle.bundle());
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
  BOOST_CHECK(artifact_of(*loaded.value(), kRole) == nullptr);
}

// Mode V1 with the artifact: it loads and the admitted reference is the exact hash and
// length of the manifest bytes, which is what the publisher stamps.
BOOST_AUTO_TEST_CASE(mode_v1_carries_manifest) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, true));
  const auto loaded = load_shared_bundle(bundle.bundle());
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
  const auto *manifest = artifact_of(*loaded.value(), kRole);
  BOOST_REQUIRE(manifest != nullptr);
  const auto bytes = f::read_bytes(bundle.manifest());
  BOOST_CHECK_EQUAL(hash_hex(manifest->hash), hash_hex(sha256(bytes)));
  BOOST_CHECK_EQUAL(manifest->length, bytes.size());
}

// Mode V2 without the artifact: refused, never a stand-in hash. The manifest alone admits,
// so the refusal is the missing bundle artifact, not a broken V2 manifest.
BOOST_AUTO_TEST_CASE(mode_v2_requires_manifest) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(true, false));
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  refused(load_shared_bundle(bundle.bundle()), "RECOVERY_CONTRACT_UNAVAILABLE", kWhere);
}

// Mode V2 with the artifact: the 33-artifact bundle (above the v2 bound of 32) loads, every
// native owner keeps mode V2 and the schema hash, and the manifest reference is exact.
BOOST_AUTO_TEST_CASE(mode_v2_with_manifest_loads) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(true, true));
  const auto loaded = load_shared_bundle(bundle.bundle());
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
  const auto &shared = *loaded.value();
  BOOST_CHECK_GT(shared.artifacts.size(), 32U);
  BOOST_REQUIRE(!shared.configuration.v2->native.empty());
  for (const auto &binding : shared.configuration.v2->native) {
    BOOST_CHECK(binding.recovery_mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2);
    BOOST_CHECK(binding.recovery_schema_hash.has_value());
  }
  const auto *manifest = artifact_of(shared, kRole);
  BOOST_REQUIRE(manifest != nullptr);
  BOOST_CHECK_EQUAL(hash_hex(manifest->hash), hash_hex(sha256(f::read_bytes(bundle.manifest()))));
}

// The role exists only under tag three: a tag-two bundle naming it is refused.
BOOST_AUTO_TEST_CASE(tag_two_refuses_role) {
  f::Options o = options(false, true);
  o.owning_tag = 2;
  o.document_version = o.format_version = "atlas-scenario/1";
  o.scenario_schema = "scenario-v1";
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), o);
  refused(load_shared_bundle(bundle.bundle()), "SOURCE_MANIFEST_BINDING", kWhere,
          "exists only under atlas-contracts/3.0.0");
}

// The carried manifest must be tag three: the committed tag-two publisher manifest is refused.
BOOST_AUTO_TEST_CASE(manifest_must_be_tag_three) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, true));
  std::filesystem::copy_file(kSource / "scenarios/catalog-contract-v2/publisher/run-manifest.json",
                             bundle.dir / "legacy-run-manifest.json");
  point_manifest_at(bundle, "legacy-run-manifest.json");
  refused(load_shared_bundle(bundle.bundle()), "SOURCE_MANIFEST_BINDING", kWhere,
          "must use atlas-contracts/3.0.0");
}

// The carried manifest's own refusal keeps its code: a wrong scenario hash inside it is
// the manifest loader's HASH_MISMATCH, not a generic binding failure. The path is
// prefixed so it reads as a path inside the carried manifest.
BOOST_AUTO_TEST_CASE(manifest_refusal_propagates) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, true));
  edit_manifest(bundle, [](Json &manifest) {
    for (auto &a : manifest["artifacts"])
      if (a.at("role") == "SCENARIO")
        a["sha256"] = std::string(64, 'a');
  });
  refused(load_shared_bundle(bundle.bundle()), "HASH_MISMATCH",
          "/SOURCE_RUN_MANIFEST/artifacts/scenarios/t11b.json");
}

// A self-consistent V1 manifest inside a V2 bundle disagrees on the recovery mode.
BOOST_AUTO_TEST_CASE(manifest_recovery_mode_must_agree) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(true, true));
  edit_manifest(bundle, [](Json &manifest) {
    for (auto &channel : manifest["channels"])
      if (channel.contains("native")) {
        channel["native"]["recovery_mode"] = "LAB_ALRC_NATIVE_CUT_V1";
        channel["native"].erase("recovery_schema_sha256");
      }
    auto &artifacts = manifest["artifacts"];
    for (auto it = artifacts.begin(); it != artifacts.end(); ++it)
      if (it->at("role") == "NATIVE_RECOVERY_SCHEMA") {
        artifacts.erase(it);
        break;
      }
  });
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  refused(load_shared_bundle(bundle.bundle()), "SOURCE_MANIFEST_BINDING", kWhere,
          "does not describe the run");
}

// A self-consistent manifest that differs from the bundle only in one channel's epoch: the
// publisher takes epochs from the bundle, so aggregates would name a manifest declaring
// another epoch. Refused by the exact-agreement rule.
BOOST_AUTO_TEST_CASE(manifest_channel_epoch_must_agree) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(true, true));
  edit_manifest(bundle, [](Json &manifest) {
    auto &epoch = manifest["channels"][0]["epoch"];
    epoch = epoch.get<std::string>() == "1" ? "2" : "1";
  });
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  refused(load_shared_bundle(bundle.bundle()), "SOURCE_MANIFEST_BINDING", kWhere,
          "does not describe the run");
}

// The manifest's CONFIGURATION may name the bundle's own owning configuration instead of
// the imported foundation's: both are admitted files, so the bundle loads either way.
BOOST_AUTO_TEST_CASE(manifest_configuration_may_be_the_bundle_one) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(true, true));
  edit_manifest(bundle, [&](Json &manifest) {
    f::rebind(manifest["artifacts"], bundle.dir, "CONFIGURATION", "configuration.json");
  });
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  const auto loaded = load_shared_bundle(bundle.bundle());
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
}

// A self-consistent manifest that references a scenario the bundle did not admit.
BOOST_AUTO_TEST_CASE(manifest_artifacts_must_be_admitted) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, true));
  auto other = Json::parse(f::read_bytes(bundle.scenario()));
  auto second = f::m03_offer();
  second["ref"] = "m03-ask-2";
  other["events"].push_back(second);
  f::write_json(bundle.dir / "scenarios/other.json", other);
  edit_manifest(bundle, [&](Json &manifest) {
    f::rebind(manifest["artifacts"], bundle.dir, "SCENARIO", "scenarios/other.json");
  });
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  refused(load_shared_bundle(bundle.bundle()), "SOURCE_MANIFEST_BINDING", kWhere,
          "references SCENARIO bytes");
}

// A run manifest cannot reference a run manifest: the closed RunManifest artifact enum
// has no such role, so the bundle-to-manifest binding can never form a cycle.
BOOST_AUTO_TEST_CASE(run_manifest_cannot_reference_run_manifest) {
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, false));
  std::filesystem::copy_file(bundle.manifest(), bundle.dir / "inner-run-manifest.json");
  auto manifest = Json::parse(f::read_bytes(bundle.manifest()));
  manifest["artifacts"].push_back(f::reference(bundle.dir, kRole, "inner-run-manifest.json"));
  f::write_json(bundle.manifest(), manifest);
  const auto loaded = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(!loaded, "a run manifest admitted a SOURCE_RUN_MANIFEST artifact");
  BOOST_CHECK_EQUAL(loaded.error().code, "SCHEMA_ENUM");
  BOOST_CHECK_EQUAL(loaded.error().path.rfind("/artifacts", 0), 0U);
}

// The receiver companion must bind the same manifest bytes the bundle carries.
BOOST_AUTO_TEST_CASE(receiver_binds_the_carried_manifest) {
  using namespace atlas::market_data;
  f::Bundle bundle;
  f::build(bundle, kSource, offer_only(), options(false, true));
  // Rebind the copied companion's source identity to the derived bundle.
  const auto companion = bundle.dir / "receiver-binding.json";
  auto binding = Json::parse(f::read_bytes(companion));
  binding["shared_bundle"] = f::reference(bundle.dir, "SOURCE_SHARED_BUNDLE", "bundle.json");
  binding["shared_bundle_root"] = Json::parse(f::read_bytes(bundle.bundle())).at("root");
  binding["source_run_manifest"] = f::reference(bundle.dir, kRole, "run-manifest.json");
  binding["market_configuration_sha256"] =
      hash_hex(sha256(f::read_bytes(bundle.dir / "configuration.json")));
  binding["scenario_sha256"] = hash_hex(sha256(f::read_bytes(bundle.scenario())));
  f::write_json(companion, binding);
  ReceiverCapabilities capabilities;
  capabilities.supported_incremental = {ChannelId(101), ChannelId(102)};
  capabilities.binary = sha256("atlas-md-receiver fixture binary identity");
  capabilities.build = sha256("atlas-md-receiver fixture build identity");
  const auto admitted = admit_receiver(companion, capabilities);
  BOOST_REQUIRE_MESSAGE(
      bool(admitted), std::string("companion refused: ") +
                          (admitted ? "" : admitted.error().path + " " + admitted.error().detail));

  // The same companion naming different (equally valid-looking) manifest bytes is refused.
  std::filesystem::copy_file(bundle.manifest(), bundle.dir / "other-run-manifest.json");
  { std::ofstream(bundle.dir / "other-run-manifest.json", std::ios::app) << ' '; }
  binding["source_run_manifest"] = f::reference(bundle.dir, kRole, "other-run-manifest.json");
  f::write_json(companion, binding);
  const auto refused_binding = admit_receiver(companion, capabilities);
  BOOST_REQUIRE(!refused_binding);
  BOOST_CHECK_EQUAL(receiver_config_error_name(refused_binding.error().error),
                    receiver_config_error_name(ReceiverConfigError::hash_mismatch));
  BOOST_CHECK_EQUAL(refused_binding.error().path, "/source_run_manifest");
}
