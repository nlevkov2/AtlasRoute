// Test-only builder of tag-three (`atlas-contracts/3.0.0`) shared bundles binding an
// atlas-scenario/1 or atlas-scenario/2 scenario.
//
// Purpose and responsibilities
//   No committed fixture uses the proposed v3 owning tag or scenario format two, and the
//   released v2 fixtures must stay byte-identical. This header therefore derives each
//   test bundle at run time from the committed v2 publisher bundle
//   (`scenarios/catalog-contract-v2/publisher`) inside a fresh temporary directory:
//   copy it, bind a new scenario document, move the owning artifacts (shared bundle,
//   CONFIGURATION, run manifest) to tag three with the generated v3 schemas, select the
//   scenario format, and reseal every exact identity the loader checks (artifact
//   lengths and SHA-256, the bundle index root). A refusal is therefore the semantic
//   check under test, never an accidental hash mismatch.
//
// Ownership and assumptions
//   * Shared by the core contract tests (`tests/shared/scenario_v2.cpp`) and the
//     simulator adapter test (`marketlab/tests/scenario_v3_test.cpp`); header only, and it
//     depends only on nlohmann::json and the core SHA-256.
//   * The imported foundation bundle is never modified: v3 changes transport
//     versioning, not economics, and the loader validates imported artifacts with their
//     original v2 schema.
//   * The scenario keeps the publisher scenario's `matching` override and adds no
//     depth/background/feed settings, so the normalized effective-configuration hash the
//     publisher configuration already binds stays correct without recomputation.
//   * Receiver bindings are not rebound; these bundles are for contract loading and
//     in-process simulator tests only, not for the demo runner. (The source run-manifest
//     tests rebind the copied companion themselves.)
//   * Options can also switch every native owner to recovery mode V2 (binding the
//     generated aggregate schema as NATIVE_RECOVERY_SCHEMA in the run manifest and the
//     bundle) and add the run manifest to the bundle as SOURCE_RUN_MANIFEST, for the
//     tests of the bundle-carried source run manifest
//     (`tests/market_data/source_run_manifest.cpp`).
#pragma once
#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

namespace atlas::test::scenario_v3 {
using Json = nlohmann::json;

// Instrument LAB:CL:M03 on segment endpoint 1 (counter 3, generated-ID prefix 1).
inline constexpr const char *kM03 = "01000000000000000300000000000000";

// Options for one derived bundle; the defaults are the positive v3 + atlas-scenario/2 case.
struct Options {
  unsigned owning_tag = 3;                           // 2 keeps every owning artifact at v2
  std::string document_version = "atlas-scenario/2"; // the scenario file's schema_version
  std::string format_version = "atlas-scenario/2";   // ScenarioBinding.format_version
  std::string scenario_schema = "scenario-v2";       // SCENARIO_SCHEMA artifact: -v1 or -v2
  std::string shared_schema;                         // SHARED_SCHEMA override: shared-v2/-v3
  std::map<std::string, Json> limits;                // scenario_binding.limits overrides
  bool recovery_v2 = false;         // every native owner selects LAB_ALRC_NATIVE_CUT_V2
  bool source_run_manifest = false; // the bundle carries run-manifest.json (v3 role)
};

// Read a file's exact bytes.
inline std::string read_bytes(const std::filesystem::path &path) {
  std::ifstream input(path, std::ios::binary);
  if (!input)
    throw std::runtime_error("missing fixture input " + path.string());
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

// Write the project's compact sorted JSON encoding with a terminal newline.
inline void write_json(const std::filesystem::path &path, const Json &value) {
  std::ofstream(path, std::ios::binary) << value.dump() << '\n';
}

// Exact artifact reference of the bytes now on disk under `base`.
inline Json reference(const std::filesystem::path &base, const std::string &role,
                      const std::string &path) {
  const auto bytes = read_bytes(base / path);
  return {{"role", role},
          {"path", path},
          {"length", std::to_string(bytes.size())},
          {"sha256", hash_hex(sha256(bytes))}};
}

// Replace the single artifact of `role` with a fresh reference to `path`.
inline void rebind(Json &artifacts, const std::filesystem::path &base, const std::string &role,
                   const std::string &path) {
  int hits = 0;
  for (auto &artifact : artifacts)
    if (artifact.at("role") == role) {
      artifact = reference(base, role, path);
      ++hits;
    }
  if (hits != 1)
    throw std::runtime_error("expected exactly one " + role + " artifact");
}

// Switch every native owner of `document` (configuration or run manifest) to recovery
// mode V2, binding the aggregate schema whose exact SHA-256 hex is `schema_hash`.
inline void select_recovery_v2(Json &document, const std::string &schema_hash) {
  for (auto &channel : document.at("channels"))
    if (channel.contains("native")) {
      channel["native"]["recovery_mode"] = "LAB_ALRC_NATIVE_CUT_V2";
      channel["native"]["recovery_schema_sha256"] = schema_hash;
    }
}

// The shared bundle root: SHA-256 of the path-sorted {length, path, sha256} index, the
// same canonical form the loader computes.
inline std::string index_root(const Json &artifacts) {
  std::vector<Json> rows;
  for (const auto &a : artifacts)
    rows.push_back(
        {{"path", a.at("path")}, {"length", a.at("length")}, {"sha256", a.at("sha256")}});
  std::sort(rows.begin(), rows.end(), [](const Json &a, const Json &b) {
    return a.at("path").get<std::string>() < b.at("path").get<std::string>();
  });
  return hash_hex(sha256(Json(rows).dump()));
}

// One FAULT event at `time_ns` with the given fault name and fields.
inline Json fault(const std::string &name, std::map<std::string, std::string> fields,
                  std::uint64_t time_ns) {
  Json event = {{"type", "FAULT"}, {"fault", name}, {"time_ns", std::to_string(time_ns)}};
  for (const auto &[key, value] : fields)
    event[key] = value;
  return event;
}

// The resting LAB:CL:M03 SELL 5 @ 70.00 offer every scenario here starts with.
inline Json m03_offer() {
  return {{"type", "PLACE"}, {"ref", "m03-ask"}, {"instrument", kM03}, {"side", "SELL"},
          {"price", "70"},   {"quantity", "5"},  {"tif", "DAY"},       {"time_ns", "0"}};
}

// A derived bundle directory, removed again when the object is destroyed.
struct Bundle {
  std::filesystem::path dir;
  Bundle() = default;
  Bundle(const Bundle &) = delete;
  Bundle &operator=(const Bundle &) = delete;
  ~Bundle() {
    std::error_code ignored;
    if (!dir.empty())
      std::filesystem::remove_all(dir, ignored);
  }
  std::filesystem::path bundle() const { return dir / "bundle.json"; }
  std::filesystem::path manifest() const { return dir / "run-manifest.json"; }
  std::filesystem::path scenario() const { return dir / "scenarios/t11b.json"; }
};

// Build one resealed bundle under a fresh temporary directory.
//
// `source` is the repository root. `events` become the scenario's events, in order.
inline void build(Bundle &out, const std::filesystem::path &source, const Json &events,
                  const Options &options = {}) {
  static std::atomic<unsigned> counter{0};
  out.dir = std::filesystem::temp_directory_path() /
            ("atlas-scenario-v3-" + std::to_string(::getpid()) + "-" + std::to_string(counter++));
  std::filesystem::remove_all(out.dir);
  std::filesystem::copy(source / "scenarios/catalog-contract-v2/publisher", out.dir,
                        std::filesystem::copy_options::recursive);
  const auto &dir = out.dir;
  const bool v3 = options.owning_tag == 3;
  const std::string owning = v3 ? "atlas-contracts/3.0.0" : "atlas-contracts/2.0.0";
  for (const auto *name : {"shared-v3.schema.json", "scenario-v2.schema.json"})
    std::filesystem::copy_file(source / "contracts" / name, dir / name,
                               std::filesystem::copy_options::overwrite_existing);
  std::filesystem::copy_file(source / "contracts/schemas/foundations-v3.schema.json",
                             dir / "foundations-v3.schema.json",
                             std::filesystem::copy_options::overwrite_existing);
  const std::string shared_file =
      (options.shared_schema.empty() ? (v3 ? "shared-v3" : "shared-v2") : options.shared_schema) +
      std::string(".schema.json");
  const std::string scenario_file = options.scenario_schema + ".schema.json";

  // The scenario keeps the publisher's matching override (see the header comment).
  auto scenario = Json::parse(read_bytes(dir / "scenarios/empty.json"));
  scenario["schema_version"] = options.document_version;
  scenario["events"] = events;
  write_json(out.scenario(), scenario);
  const std::string scenario_path = "scenarios/t11b.json";

  auto configuration = Json::parse(read_bytes(dir / "configuration.json"));
  configuration["schema_version"] = owning;
  configuration["software"]["contract_version"] = owning;
  configuration["software"]["config_version"] = v3 ? "3" : "2";
  configuration["scenario_binding"]["format_version"] = options.format_version;
  for (const auto &[key, value] : options.limits)
    configuration["scenario_binding"]["limits"][key] = value;
  // Mode V2 binds the generated aggregate schema by exact hash in every owning artifact.
  const std::string recovery_schema = "native-market-snapshot-v2.schema.json";
  std::string recovery_hash;
  if (options.recovery_v2) {
    std::filesystem::copy_file(source / "contracts" / recovery_schema, dir / recovery_schema,
                               std::filesystem::copy_options::overwrite_existing);
    recovery_hash = hash_hex(sha256(read_bytes(dir / recovery_schema)));
    select_recovery_v2(configuration, recovery_hash);
  }
  write_json(dir / "configuration.json", configuration);

  auto manifest = Json::parse(read_bytes(out.manifest()));
  manifest["schema_version"] = owning;
  manifest["software"]["contract_version"] = owning;
  manifest["software"]["config_version"] = v3 ? "3" : "2";
  manifest["scenario_binding"] = configuration["scenario_binding"];
  auto &manifest_artifacts = manifest["artifacts"];
  if (v3)
    rebind(manifest_artifacts, dir, "CONFIG_SCHEMA", "foundations-v3.schema.json");
  rebind(manifest_artifacts, dir, "SHARED_SCHEMA", shared_file);
  rebind(manifest_artifacts, dir, "SCENARIO_SCHEMA", scenario_file);
  rebind(manifest_artifacts, dir, "SCENARIO", scenario_path);
  if (options.recovery_v2) {
    select_recovery_v2(manifest, recovery_hash);
    manifest_artifacts.push_back(reference(dir, "NATIVE_RECOVERY_SCHEMA", recovery_schema));
  }
  write_json(out.manifest(), manifest);

  auto bundle = Json::parse(read_bytes(out.bundle()));
  bundle["schema_version"] = owning;
  auto &artifacts = bundle["artifacts"];
  rebind(artifacts, dir, "SHARED_SCHEMA", shared_file);
  rebind(artifacts, dir, "SCENARIO_SCHEMA", scenario_file);
  rebind(artifacts, dir, "SCENARIO", scenario_path);
  rebind(artifacts, dir, "CONFIGURATION", "configuration.json");
  if (options.recovery_v2)
    artifacts.push_back(reference(dir, "NATIVE_RECOVERY_SCHEMA", recovery_schema));
  // Added last, after the manifest's final bytes are written.
  if (options.source_run_manifest)
    artifacts.push_back(reference(dir, "SOURCE_RUN_MANIFEST", "run-manifest.json"));
  bundle["root"] = index_root(artifacts);
  write_json(out.bundle(), bundle);
}
} // namespace atlas::test::scenario_v3
