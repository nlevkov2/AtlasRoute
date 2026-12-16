// Contract tests for scenario format atlas-scenario/2 under the tag-three owning contract.
//
// Purpose and responsibilities
//   atlas-scenario/2 (`contracts/scenario-v2.schema.json`, defined only in the v3
//   vocabulary) adds the simulator faults FENCE_DROP {endpoint, count} and LATE_GROUP
//   {endpoint}. These tests load complete derived bundles through the same entry points
//   every process uses (`load_shared_bundle`: engine, simulator and receiver;
//   `load_run_manifest`: contract-only admission) and prove:
//     * a v3 bundle binding format two with both faults loads, and the typed scenario
//       carries the right fault kinds, endpoints and counts;
//     * a v3 bundle binding the legacy format one loads, which also proves the owning
//       shared schema check is tag aware (before this change no v3 bundle could load,
//       because the native-artifact check demanded shared-v2 bytes);
//     * every mixed or malformed combination is refused with a stable code and path:
//       the new faults under format one, a format-two document under a format-one
//       binding and the reverse, a format-two binding with the format-one schema
//       artifact and the reverse, format two
//       under a tag-two owning contract, a v3 bundle with the v2 shared schema,
//       malformed or missing counts, an unknown endpoint, a count above the reviewed
//       report-fault limit, and LATE_GROUP with a count; the pure event validator's own
//       FENCE_DROP count bound is exercised directly.
//
// Ownership and assumptions
//   * Fixtures are derived at run time by `scenario_v3_fixture.hpp` from the committed v2
//     publisher bundle; no committed fixture changes.
//   * Released v1/v2 scenario/shared bytes are pinned separately in
//     `tests/market_data/native_contracts.cpp` (`released_schemas_unchanged`).
//   * The tag and the fault vocabulary are proposals (docs/contracts/ownership.md).
#define BOOST_TEST_MODULE AtlasScenarioV2
#include "scenario_v3_fixture.hpp"

#include <atlas/contracts/scenario.hpp>
#include <boost/test/included/unit_test.hpp>

using namespace atlas;
namespace c = atlas::contracts;
namespace f = atlas::test::scenario_v3;
using f::Json;

namespace {

const std::filesystem::path kSource = ATLAS_SOURCE_DIR;

// FENCE_DROP on segment endpoint 1 with the given count text.
Json fence_drop(const std::string &count = "3") {
  return f::fault("FENCE_DROP", {{"endpoint", "1"}, {"count", count}}, 1);
}
// LATE_GROUP on segment endpoint 1.
Json late_group() { return f::fault("LATE_GROUP", {{"endpoint", "1"}}, 2); }

// Format-one options: legacy scenario document, binding and schema artifact under v3.
f::Options format_one() {
  f::Options options;
  options.document_version = options.format_version = "atlas-scenario/1";
  options.scenario_schema = "scenario-v1";
  return options;
}

// Require `result` to fail with exactly `code` at `path`.
template <class R> void refused(const R &result, const std::string &code, const std::string &path) {
  BOOST_REQUIRE_MESSAGE(!result, "expected " + code + " at " + path + ", but it loaded");
  BOOST_CHECK_EQUAL(result.error().code, code);
  BOOST_CHECK_EQUAL(result.error().path, path);
}

// Require the bundle and its run manifest to refuse identically: both owning loaders
// reach the same artifact and scenario checks.
void both_refuse(const f::Bundle &bundle, const std::string &code, const std::string &path) {
  refused(load_shared_bundle(bundle.bundle()), code, path);
  refused(load_run_manifest(bundle.manifest(), RunConsumer::contract_only), code, path);
}

// Describe a load outcome for a failure message: empty on success, else code/path/detail.
template <class R> std::string why(const R &result) {
  return result ? std::string()
                : result.error().code + " " + result.error().path + " " + result.error().detail;
}

// Require the bundle and its run manifest to load; return the loaded shared bundle.
std::shared_ptr<const SharedContractBundle> both_load(const f::Bundle &bundle) {
  const auto loaded = load_shared_bundle(bundle.bundle());
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
  const auto manifest = load_run_manifest(bundle.manifest(), RunConsumer::contract_only);
  BOOST_REQUIRE_MESSAGE(bool(manifest), why(manifest));
  return loaded.value();
}

// Load the bundle's scenario with the shared loader's metadata-only support.
std::shared_ptr<const c::Scenario> scenario_of(const f::Bundle &bundle,
                                               const SharedContractBundle &shared) {
  const auto &run = shared.configuration;
  c::ScenarioSupport support;
  support.metadata_only = true;
  support.instruments = run.v2->instruments;
  support.streams = run.v2->channels;
  for (const auto &segment : run.segments)
    support.endpoints.push_back(segment.id);
  support.endpoints.push_back(run.broker.id);
  auto loaded =
      c::load_scenario_artifact(bundle.scenario(), *shared.foundation->catalog, run, support);
  BOOST_REQUIRE_MESSAGE(bool(loaded), why(loaded));
  return loaded.value();
}

} // namespace

// Format two under v3 admits both faults; the typed events keep kind, endpoint and count.
BOOST_AUTO_TEST_CASE(v3_format_two_admits_both_faults) {
  f::Bundle bundle;
  f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop("3"), late_group()}));
  const auto shared = both_load(bundle);
  BOOST_CHECK_EQUAL(shared->configuration.v2->scenario_format, 2U);
  const auto scenario = scenario_of(bundle, *shared);
  BOOST_REQUIRE_EQUAL(scenario->events.size(), 3U);
  const auto *drop = std::get_if<c::EndpointFault>(&scenario->events[1].action);
  BOOST_REQUIRE(drop != nullptr);
  BOOST_CHECK(drop->kind == c::EndpointFault::Kind::fence_drop);
  BOOST_CHECK_EQUAL(drop->endpoint.value(), 1U);
  BOOST_CHECK_EQUAL(drop->value, 3U);
  const auto *late = std::get_if<c::EndpointFault>(&scenario->events[2].action);
  BOOST_REQUIRE(late != nullptr);
  BOOST_CHECK(late->kind == c::EndpointFault::Kind::late_group);
  BOOST_CHECK_EQUAL(late->endpoint.value(), 1U);
  BOOST_CHECK_EQUAL(late->value, 0U);
}

// The count follows atlas-scenario/1 numeric text, so zero is admitted. It is not a no-op:
// the simulator's FENCE_DROP replaces the endpoint's remaining budget
// (Gateway::drop_fences), so count 0 cancels any drop budget not yet spent.
BOOST_AUTO_TEST_CASE(v3_format_two_admits_zero_count) {
  f::Bundle bundle;
  f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop("0")}));
  const auto shared = both_load(bundle);
  // Keep the owning pointer alive while the event is inspected.
  const auto scenario = scenario_of(bundle, *shared);
  const auto *drop = std::get_if<c::EndpointFault>(&scenario->events[1].action);
  BOOST_REQUIRE(drop != nullptr);
  BOOST_CHECK(drop->kind == c::EndpointFault::Kind::fence_drop);
  BOOST_CHECK_EQUAL(drop->value, 0U);
}

// Legacy format one under a v3 owning contract loads (the tag-aware shared schema check).
BOOST_AUTO_TEST_CASE(v3_format_one_legacy_loads) {
  f::Bundle bundle;
  f::build(bundle, kSource,
           Json::array(
               {f::m03_offer(), f::fault("REPORT_DROP", {{"endpoint", "1"}, {"count", "1"}}, 1)}),
           format_one());
  const auto shared = both_load(bundle);
  BOOST_CHECK_EQUAL(shared->configuration.v2->scenario_format, 1U);
  BOOST_CHECK_EQUAL(scenario_of(bundle, *shared)->events.size(), 2U);
}

// The new faults are not part of atlas-scenario/1, even under a v3 owning contract.
BOOST_AUTO_TEST_CASE(format_one_refuses_new_faults) {
  for (const auto &event : {fence_drop(), late_group()}) {
    f::Bundle bundle;
    f::build(bundle, kSource, Json::array({f::m03_offer(), event}), format_one());
    both_refuse(bundle, "SCHEMA_VARIANT", "/events/1");
  }
}

// A format-two document cannot be smuggled in under a format-one binding.
BOOST_AUTO_TEST_CASE(format_two_document_under_format_one_binding) {
  f::Bundle bundle;
  auto options = format_one();
  options.document_version = "atlas-scenario/2";
  f::build(bundle, kSource, Json::array({f::m03_offer()}), options);
  both_refuse(bundle, "SCHEMA_CONST", "/schema_version");
}

// The symmetric case: a format-one binding must not carry the format-two schema artifact.
BOOST_AUTO_TEST_CASE(format_one_refuses_scenario_v2_schema) {
  f::Bundle bundle;
  auto options = format_one();
  options.scenario_schema = "scenario-v2";
  f::build(bundle, kSource, Json::array({f::m03_offer()}), options);
  both_refuse(bundle, "SCHEMA_IDENTITY", "/artifacts/SCENARIO_SCHEMA");
}

// The symmetric case: a format-two binding refuses an atlas-scenario/1 document (the
// ScenarioV2 definition's schema_version const).
BOOST_AUTO_TEST_CASE(format_two_binding_refuses_format_one_document) {
  f::Bundle bundle;
  f::Options options;
  options.document_version = "atlas-scenario/1";
  f::build(bundle, kSource, Json::array({f::m03_offer()}), options);
  both_refuse(bundle, "SCHEMA_CONST", "/schema_version");
}

// The pure event validator's own FENCE_DROP bound (1,000,000, shared with the report
// count faults). The loaders cannot reach it: the bound limit report_fault_count is
// itself at most 1,000,000 and refuses first, so it is exercised directly.
BOOST_AUTO_TEST_CASE(validator_bounds_fence_drop_count) {
  c::ScenarioSupport support;
  support.metadata_only = true;
  support.endpoints.push_back(EndpointId(1));
  c::Scenario scenario;
  scenario.events.push_back(
      {1, c::EndpointFault{c::EndpointFault::Kind::fence_drop, EndpointId(1), 1000000}});
  BOOST_CHECK(c::validate_scenario_events(scenario, support));
  scenario.events.back().action =
      c::EndpointFault{c::EndpointFault::Kind::fence_drop, EndpointId(1), 1000001};
  refused(c::validate_scenario_events(scenario, support), "BOUND_EXCEEDED", "/events/0/fault");
}

// A format-two binding must carry the format-two schema artifact.
BOOST_AUTO_TEST_CASE(format_two_requires_scenario_v2_schema) {
  f::Bundle bundle;
  f::Options options;
  options.scenario_schema = "scenario-v1";
  f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop()}), options);
  both_refuse(bundle, "SCHEMA_IDENTITY", "/artifacts/SCENARIO_SCHEMA");
}

// Format two does not exist under the released tag-two owning contract.
BOOST_AUTO_TEST_CASE(tag_two_refuses_format_two) {
  f::Bundle bundle;
  f::Options options;
  options.owning_tag = 2;
  f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop()}), options);
  both_refuse(bundle, "SCHEMA_CONST", "/scenario_binding/format_version");
}

// A v3 owning artifact set must bind the v3 shared schema, not the v2 one. The bundle
// loader refuses at its own SHARED_SCHEMA check; the run manifest reaches the
// tag-aware native-artifact check.
BOOST_AUTO_TEST_CASE(v3_requires_v3_shared_schema) {
  f::Bundle bundle;
  f::Options options;
  options.shared_schema = "shared-v2";
  f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop()}), options);
  both_refuse(bundle, "SCHEMA_IDENTITY", "/artifacts/SHARED_SCHEMA");
}

// Malformed and missing fields, unknown endpoints and the reviewed count bound.
BOOST_AUTO_TEST_CASE(format_two_field_and_bound_refusals) {
  {
    f::Bundle bundle; // leading zero is not canonical numeric text
    f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop("01")}));
    both_refuse(bundle, "SCHEMA_VARIANT", "/events/1");
  }
  {
    f::Bundle bundle; // FENCE_DROP requires a count
    auto event = fence_drop();
    event.erase("count");
    f::build(bundle, kSource, Json::array({f::m03_offer(), event}));
    both_refuse(bundle, "SCHEMA_VARIANT", "/events/1");
  }
  {
    f::Bundle bundle; // LATE_GROUP takes no count
    auto event = late_group();
    event["count"] = "1";
    f::build(bundle, kSource, Json::array({f::m03_offer(), event}));
    both_refuse(bundle, "SCHEMA_VARIANT", "/events/1");
  }
  {
    f::Bundle bundle; // endpoint 99 is not a selected segment or the broker
    f::build(bundle, kSource,
             Json::array({f::m03_offer(), f::fault("LATE_GROUP", {{"endpoint", "99"}}, 2)}));
    both_refuse(bundle, "UNKNOWN_REFERENCE", "/events/1/endpoint");
  }
  {
    f::Bundle bundle; // FENCE_DROP shares REPORT_DROP's reviewed count limit
    f::Options options;
    options.limits["report_fault_count"] = 1;
    f::build(bundle, kSource, Json::array({f::m03_offer(), fence_drop("2")}), options);
    both_refuse(bundle, "BOUND_EXCEEDED", "/events/1");
  }
}

// Trusted definition dispatch: only v3:ScenarioV2 knows the new faults, and it accepts
// only its own tag. v2/v3 `Scenario` are the unchanged atlas-scenario/1 definition.
BOOST_AUTO_TEST_CASE(definition_dispatch) {
  for (const auto &event : {fence_drop(), late_group()}) {
    const Json two = {{"schema_version", "atlas-scenario/2"}, {"events", Json::array({event})}};
    const Json one = {{"schema_version", "atlas-scenario/1"}, {"events", Json::array({event})}};
    BOOST_CHECK(validate_shared_json("v3:ScenarioV2", two.dump()));
    BOOST_CHECK(!validate_shared_json("v3:ScenarioV2", one.dump()));
    BOOST_CHECK(!validate_shared_json("v3:Scenario", one.dump()));
    BOOST_CHECK(!validate_shared_json("v2:Scenario", one.dump()));
    BOOST_CHECK(!validate_shared_json("v2:ScenarioV2", two.dump()));
  }
}
