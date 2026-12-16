// Focused v2 pure-contract acceptance tests. Literal affine answers are independent
// of generated catalogs; native tests exercise the full thirteen-stream registry,
// atomic collision refusal and consumer-specific capability boundaries. These
// checks do not qualify network publication, correction reducers or layout audits.
#define BOOST_TEST_MODULE AtlasCatalogV2
#include <atlas/contracts/financial.hpp>
#include <atlas/contracts/native.hpp>
#include <atlas/contracts/scenario.hpp>
#include <boost/test/included/unit_test.hpp>
using namespace atlas;
namespace c = atlas::contracts;
// Construct literal rational fixture values without decimal floating point.
Rational r(std::int64_t n, std::int64_t d = 1) { return Rational::make(n, d).value(); }
// Independent FIN-10/11 expected values pin the master's numerator convention.
BOOST_AUTO_TEST_CASE(nonzero_constant_and_settlement_baseline) {
  std::vector<Rational> weights{r(1), r(-1)}, prices{r(70), r(68)};
  BOOST_CHECK(c::evaluate_affine(r(6), r(4), weights, prices).value() == r(2));
  prices[1] = r(86);
  BOOST_CHECK(c::evaluate_affine(r(6), r(4), weights, prices).value() == r(-5, 2));
  auto allocated = c::allocate_affine_last(r(2), r(6), r(4), weights, prices);
  BOOST_REQUIRE(allocated);
  BOOST_CHECK(allocated.value()[0] == r(70));
  BOOST_CHECK(allocated.value()[1] == r(68));
  allocated =
      c::allocate_affine_last(r(-2), r(6), r(4), weights, std::vector<Rational>{r(70), r(70)});
  BOOST_REQUIRE(allocated);
  BOOST_CHECK(allocated.value()[1] == r(84));
  weights[1] = r(1);
  prices = {r(70), r(70)};
  auto shifted = c::allocate_equal_shift(r(2), r(6), r(4), weights, prices, true);
  BOOST_REQUIRE(shifted);
  BOOST_CHECK(shifted.value()[0] == r(71) && shifted.value()[1] == r(71));
  const auto relative_last =
      c::allocate_affine_last(r(2), r(6), r(4), weights, std::vector<Rational>{r(0), r(0)});
  BOOST_REQUIRE(relative_last);
  BOOST_CHECK(add(r(70), relative_last.value()[1]).value() == r(72));
  allocated = c::allocate_affine_last(r(8), r(6), r(4), weights, std::vector<Rational>{r(0), r(0)});
  BOOST_REQUIRE(allocated);
  BOOST_CHECK(allocated.value()[1] == r(26));
}
// Zero-weight, bad dimensions and intermediate overflow must refuse before effects.
BOOST_AUTO_TEST_CASE(affine_errors_and_pk_equal_shift) {
  std::vector<Rational> weights(4, r(1));
  std::vector<Rational> frozen{r(99), r(98), r(97), r(96)};
  auto allocated = c::allocate_equal_shift(r(1, 50), r(0), r(4), weights, frozen, true);
  BOOST_REQUIRE(allocated);
  std::vector<Rational> changes;
  for (std::size_t i = 0; i < frozen.size(); ++i)
    changes.push_back(subtract(allocated.value()[i], frozen[i]).value());
  BOOST_CHECK(c::evaluate_affine(r(0), r(4), weights, changes).value() == r(1, 50));
  BOOST_CHECK(changes[0] == r(1, 50));
  BOOST_CHECK(divide(changes[0], r(1, 100)).value() == r(2));
  weights.back() = r(0);
  BOOST_CHECK(!c::allocate_affine_last(r(2), r(0), r(1), weights, frozen));
  BOOST_CHECK(!c::evaluate_affine(r(0), r(0), weights, frozen));
  BOOST_CHECK(!c::evaluate_affine(r(0), r(1), weights, std::vector<Rational>{r(1)}));
  BOOST_CHECK(!c::evaluate_affine(r(INT64_MAX), r(1), std::vector<Rational>{r(1)},
                                  std::vector<Rational>{r(1)}));
}
// Generate separate typed endpoint and session identities for each fixture flow.
EndpointBinding endpoint(std::uint32_t n, std::uint32_t segment, Protocol protocol) {
  return {EndpointId(n),
          SegmentId(segment),
          "127.0.0.1",
          static_cast<std::uint16_t>(15000 + n),
          protocol,
          SessionId(n),
          SessionEpoch::make(1).value(),
          ConnectionIncarnation::make(1).value()};
}
// Assemble all default streams and require stream-specific identity preservation.
BOOST_AUTO_TEST_CASE(thirteen_stream_registry_and_role_readiness) {
  std::vector<ChannelBinding> channels;
  std::vector<c::NativeBinding> native;
  auto hash = sha256("independent layout fixture");
  for (std::uint32_t s = 1; s <= 4; ++s) {
    channels.push_back({ChannelId(s), SegmentId(s), ChannelEpoch::make(1).value(),
                        endpoint(s * 10, s, Protocol::udp_unicast),
                        endpoint(s * 10 + 1, s, Protocol::udp_unicast),
                        endpoint(s * 10 + 2, s, Protocol::tcp), "LAB_EXTENSION"});
  }
  for (std::uint32_t s = 1; s <= 3; ++s) {
    const auto first = 201 + 10 * (s - 1);
    channels.push_back({ChannelId(100 + s), SegmentId(s), ChannelEpoch::make(1).value(),
                        endpoint(first, s, Protocol::udp_unicast),
                        endpoint(first + 1, s, Protocol::udp_unicast),
                        endpoint(first + 2, s, Protocol::tcp), "DOCUMENTED_SUBSET"});
    native.push_back({ChannelId(100 + s),
                      ChannelId(200 + s),
                      ChannelId(300 + s),
                      ChannelId(s),
                      "CME-MDP3-S1-V13-ATLAS-LAB-1",
                      hash,
                      {InstrumentId::generated(1, s).value()},
                      endpoint(first + 3, s, Protocol::udp_unicast),
                      endpoint(first + 4, s, Protocol::udp_unicast),
                      endpoint(first + 5, s, Protocol::udp_unicast),
                      endpoint(first + 6, s, Protocol::udp_unicast),
                      1000000000,
                      1000000000,
                      1420,
                      // Legacy bindings stay on mode V1 and carry no aggregate schema
                      // hash, which is what keeps their released behavior unchanged.
                      c::NativeRecoveryMode::lab_alrc_native_cut_v1,
                      std::nullopt});
  }
  auto streams = c::resolve_channel_streams(channels, native, hash);
  BOOST_REQUIRE(streams);
  BOOST_CHECK_EQUAL(streams.value().size(), 13);
  c::NativeReadiness readiness{
      true, true, false, {ChannelId(103), ChannelId(203), ChannelId(303)}, {}};
  BOOST_CHECK(c::validate_native_readiness(streams.value(), readiness,
                                           c::ConsumerRole::simulator_publisher));
  BOOST_CHECK(
      !c::validate_native_readiness(streams.value(), readiness, c::ConsumerRole::engine_trading));
  readiness.enabled_publication.pop_back();
  BOOST_CHECK(!c::validate_native_readiness(streams.value(), readiness,
                                            c::ConsumerRole::simulator_publisher));
  native.back().definition = native.back().incremental;
  BOOST_CHECK(!c::resolve_channel_streams(channels, native, hash));
  native.back().definition = ChannelId(203);
  native.back().definition_a = native.back().snapshot_a;
  BOOST_CHECK(!c::resolve_channel_streams(channels, native, hash));
}
// Explicit namespace dispatch prevents v1 validation from widening to v2 shapes.
BOOST_AUTO_TEST_CASE(trusted_scenario_shape_and_legacy_refusal) {
  auto empty = c::evaluate_affine(r(0), r(1), std::vector<Rational>{}, std::vector<Rational>{});
  BOOST_CHECK(!empty);
  const auto scenario = R"({"schema_version":"atlas-scenario/1","events":[]})";
  BOOST_CHECK(validate_shared_json("v2:Scenario", scenario));
  BOOST_CHECK(!validate_shared_json("Scenario", scenario));
  BOOST_CHECK(!validate_shared_json(
      "v2:Scenario", R"({"schema_version":"atlas-scenario/1","events":[],"unknown":true})"));
  BOOST_CHECK(!validate_shared_json(
      "v2:Scenario", R"({"schema_version":"atlas-scenario/1","events":[],"events":[]})"));
  BOOST_CHECK(!validate_shared_json(
      "v2:Scenario",
      R"({"schema_version":"atlas-scenario/1","events":[{"type":"FAULT","time_ns":"0","fault":"MAGIC"}]})"));
}

// Equal-time array order and no-op cancellation races are deterministic prerequisites.
BOOST_AUTO_TEST_CASE(scenario_reference_and_transport_admission) {
  const auto instrument = InstrumentId::generated(1, 1).value();
  c::ScenarioSupport support{false, {instrument}, {EndpointId(4)}, {}};
  c::Scenario scenario;
  scenario.events.push_back(
      {1, c::ScenarioPlace{"order", instrument, Side::buy, r(70), 5, 0, true, 0}});
  scenario.events.push_back({1, c::ScenarioCancel{"order"}});
  BOOST_CHECK(c::validate_scenario_events(scenario, support));
  scenario.events.push_back({2, c::ScenarioCancel{"order"}});
  BOOST_CHECK(!c::validate_scenario_events(scenario, support));
  scenario.events.pop_back();
  scenario.events[0].time_ns = 2;
  BOOST_CHECK(!c::validate_scenario_events(scenario, support));
  scenario.events = {{0, c::StallFault{1}}};
  BOOST_CHECK(!c::validate_scenario_events(scenario, support));
  support.live_transport = true;
  BOOST_CHECK(c::validate_scenario_events(scenario, support));
  scenario.events = {{0, c::StallFault{5000000001ULL}}};
  BOOST_CHECK(!c::validate_scenario_events(scenario, support));
  scenario.events = {{0, c::FeedFault{ChannelId(103), c::FeedKind::definition,
                                      c::FeedFault::Path::both, 0, 0, 0}}};
  BOOST_CHECK(!c::validate_scenario_events(scenario, support));
}
