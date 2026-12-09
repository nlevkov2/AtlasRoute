// Engine host configuration (`atlas-engine-config/1`).
//
// Purpose and responsibilities
//   Load and validate the one JSON document that tells `atlas-engine` which immutable
//   shared contract bundle to admit, which receiver companion binding (already bound to
//   this binary's measured identity) to run, which gateway segment sessions to open with
//   which pinned identities, which receiver owner feeds the ticker plant, and the engine's
//   own host/boot/client identities and generated-ID prefixes. Every field is explicit;
//   unknown fields and missing required fields are refused with a JSON-pointer path, so a
//   misspelled setting can never silently fall back to a default.
//
// What this file does NOT do
//   It never edits or re-derives the shared bundle, the receiver binding or any catalog
//   economics. Risk limits, starting cash and positions come from the admitted bundle's
//   authoritative configuration, not from this file. Credentials never appear here: a
//   segment names a manifest secret reference only, resolved by the host.
//
// Ownership: engine host workstream. Cold supervisor thread only; the result is immutable.
#pragma once
#include <atlas/core/result.hpp>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace atlas::engine {

// Schema identity of the engine configuration document.
inline constexpr const char *kEngineConfigSchema = "atlas-engine-config/1";

// One gateway segment session the host opens (LAB endpoints 1..4; broker excluded).
struct SegmentConfig {
  std::uint32_t endpoint = 0;
  // Wire session identity sent in Connect and the futures account Ready must echo.
  std::string session_id, expected_account;
  std::string credential_reference;
};

// One receiver owner bound into a ticker plant. `layout_channel` (0 = unchecked) is an
// optional cross-check of the catalog layout channel the owner publishes, which itself
// always comes from the bundle's native binding; `instruments` (empty = the owner's whole
// admitted allowlist) restricts the plant to a subset.
struct TickerOwnerConfig {
  std::uint32_t owner_channel = 0;
  std::uint32_t layout_channel = 0;
  std::vector<std::string> instruments;
};

// One ticker plant: its owners, support selection and matcher depth.
//   selection: "basic_cl" (BASIC_CL_DEPTH1_V1), "deep_cl" (+ DEEP_CL_DEPTH2_V1),
//              "equity_direct" (LAB_EQUITY_DIRECT_V1) or "demo" (all three).
//   matching_depth: when set it must equal the bound scenario's `native_depth`; when
//              absent the scenario's value is used (depth-two rows are executable only
//              when the matcher composes at depth two).
struct TickerConfig {
  std::vector<TickerOwnerConfig> owners;
  std::string selection = "basic_cl";
  std::optional<unsigned> matching_depth;
  std::uint64_t settings_revision = 1;
  std::uint64_t conflict_prefix = 0;
};

// Schedule settings installed into the core policy. `twap_bins` equal TWAP bins
// (1..60, the core's schedule bin bound); `volume_profiles` named prior-bin weights for
// static VWAP (1..60 positive weights each), to which the catalog's VOLUME_PROFILES are
// added at startup; `vwap_profile` the profile a CLI `vwap` parent names (a configured or
// catalog profile; empty = the catalog's only profile, if it defines exactly one).
struct ScheduleConfig {
  std::uint32_t twap_bins = 60;
  std::map<std::string, std::vector<std::uint64_t>> volume_profiles;
  std::string vwap_profile;
};

// Validated engine configuration with paths made absolute.
struct EngineConfig {
  std::filesystem::path shared_bundle, receiver_binding;
  std::string host_id, boot_id;
  // Gateway client identity (Connect) and the API client identity parent specs carry.
  std::string gateway_client_id, api_client_id;
  // Nonzero generated-ID prefixes; each producer domain must be distinct.
  std::uint64_t core_id_prefix = 0, gateway_id_prefix = 0, command_id_prefix = 0;
  std::vector<SegmentConfig> segments;
  std::vector<TickerConfig> tickers;
  // Planner implementation selected for the worker ("direct" = DirectActionPlanner).
  // "direct" (core DirectActionPlanner) or "denomination" (planner/ DenominationPlanner).
  std::string planner = "direct";
  ScheduleConfig schedule;
  // Core policy bounds the host chooses (all others stay at RuntimePolicyV1 defaults).
  std::uint32_t decision_retention = 4096;
  // Bounded lanes.
  std::uint32_t command_lane = 256, job_lane = 16, result_lane = 64;
  // Maximum receiver descriptors drained per core turn before other lanes are serviced.
  std::uint32_t market_batch = 64;
};

// One configuration refusal with its JSON-pointer path.
struct ConfigError {
  std::string path, detail;
};

// Parse configuration bytes; relative paths resolve against `base`.
Result<EngineConfig, ConfigError> parse_engine_config(std::string_view bytes,
                                                      const std::filesystem::path &base);
// Read (bounded to 1 MiB) and parse a configuration file.
Result<EngineConfig, ConfigError> load_engine_config(const std::filesystem::path &path);

} // namespace atlas::engine
