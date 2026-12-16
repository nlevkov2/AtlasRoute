// Admission and routing tests (spec §§5, 13).
//
// Purpose
//   Admit the committed shared bundle for all four LAB segments and check the derived
//   settings; refuse every misbinding the specification lists (broker endpoint, wrong
//   pair, epoch, capability bytes/hash, unknown credential reference, memory budget,
//   duplicate endpoints) with all errors collected; and route orders only to the owning
//   segment with exact catalog epoch, IOC limit profile and shared validation.
//
// Ownership
//   Pure: no sockets. The bundle is read, never mutated.
#define BOOST_TEST_MODULE AtlasOrderGatewayConfig
#include "support.hpp"
#include <atlas/order_gateway/binding_loader.hpp>
#include <boost/test/included/unit_test.hpp>

using namespace atlas;
using namespace atlas::order_gateway;

namespace {

// True when some admission error carries `reason`.
bool has(const std::vector<AdmissionError> &errors, Reason reason) {
  return std::any_of(errors.begin(), errors.end(),
                     [&](const AdmissionError &e) { return e.reason == reason; });
}

// Descriptor for an order on `session` built from a native order.
NewOrderDescriptor descriptor(const wire::NewOrder &order) {
  NewOrderDescriptor d;
  d.request_id = order.request_id;
  d.child_id = order.child_id;
  d.instrument_id = order.instrument_id;
  d.catalog_epoch = order.catalog_epoch;
  d.definition_version = order.definition_version;
  d.side = order.side;
  d.order_type = order.order_type;
  d.tif = order.tif;
  d.quantity = order.quantity;
  d.limit_price = order.limit_price;
  return d;
}

} // namespace

BOOST_AUTO_TEST_CASE(admits_all_four_segments_from_the_shared_bundle) {
  const auto settings = test::admitted(test::binding({1, 2, 3, 4}));
  BOOST_TEST_REQUIRE(settings.sessions.size() == 4u);
  for (std::size_t k = 0; k < 4; ++k) {
    const auto &s = settings.sessions[k];
    BOOST_TEST(s.slot == k);
    BOOST_TEST(s.endpoint == k + 1);
    BOOST_TEST(s.segment == k + 1);
    BOOST_TEST(s.address == "127.0.0.1");
    BOOST_TEST(s.port == 10001 + k);
    BOOST_TEST(s.expected_epoch == 1u);
    BOOST_TEST(!s.instruments.empty());
    BOOST_TEST(std::is_sorted(s.instruments.begin(), s.instruments.end()));
    BOOST_TEST(s.capability.ioc);
    BOOST_TEST(!s.capability.uds);
    BOOST_TEST(!s.capability.rfq);
    BOOST_TEST(s.config_hash != wire::Hash{});
    BOOST_TEST(s.catalog_hash != wire::Hash{});
    BOOST_TEST(s.config_hash != s.catalog_hash);
  }
  // Instruments are partitioned: no instrument routes to two segments.
  for (std::size_t a = 0; a < 4; ++a)
    for (std::size_t b = a + 1; b < 4; ++b)
      for (const auto &id : settings.sessions[a].instruments)
        BOOST_TEST(!std::binary_search(settings.sessions[b].instruments.begin(),
                                       settings.sessions[b].instruments.end(), id));
  BOOST_TEST(settings.memory.total > 0u);
  BOOST_TEST(settings.max_frame_bytes == 65536u);
}

BOOST_AUTO_TEST_CASE(refuses_misbindings_and_collects_every_error) {
  auto input = test::binding({1, 2});
  input.segments[0].endpoint = 5; // broker endpoint is never a segment session
  input.segments[0].segment = 5;
  input.segments[1].expected_epoch = 2;
  input.segments[1].expected_capability_hash[0] ^= 1;
  auto result = admit(test::bundle(), input, test::empty_credentials());
  BOOST_TEST_REQUIRE(!result);
  const auto &errors = result.error();
  BOOST_TEST(has(errors, Reason::route_mismatch));
  BOOST_TEST(has(errors, Reason::epoch_mismatch));
  BOOST_TEST(has(errors, Reason::capability_mismatch));
  BOOST_TEST(errors.size() >= 3u);
}

BOOST_AUTO_TEST_CASE(refuses_registry_and_identity_violations) {
  auto pair = test::binding({1});
  pair.segments[0].segment = 2;
  BOOST_TEST(
      has(admit(test::bundle(), pair, test::empty_credentials()).error(), Reason::route_mismatch));
  auto duplicate = test::binding({1, 1});
  duplicate.segments[1].session_id = test::id(4242);
  BOOST_TEST(has(admit(test::bundle(), duplicate, test::empty_credentials()).error(),
                 Reason::route_mismatch));
  auto zero = test::binding({1});
  zero.client_id = wire::Id{};
  BOOST_TEST(has(admit(test::bundle(), zero, test::empty_credentials()).error(),
                 Reason::identity_mismatch));
  auto prefix = test::binding({1});
  prefix.id_prefix = 0;
  BOOST_TEST(!admit(test::bundle(), prefix, test::empty_credentials()));
}

BOOST_AUTO_TEST_CASE(refuses_unbound_capabilities_and_credentials) {
  auto unbound = test::binding({1});
  unbound.segments[0].capability_descriptor = "marketlab-v1:IOC:OUTRIGHT,UDS";
  unbound.segments[0].expected_capability_hash =
      sha256(unbound.segments[0].capability_descriptor).bytes;
  BOOST_TEST(has(admit(test::bundle(), unbound, test::empty_credentials()).error(),
                 Reason::capability_mismatch));
  auto reference = test::binding({1});
  reference.segments[0].credential_reference = "secret://not/in/manifest";
  BOOST_TEST(has(admit(test::bundle(), reference, test::empty_credentials()).error(),
                 Reason::credential_reference));
  // A manifest reference that the resolver cannot resolve is refused as well.
  auto unresolved = admit(test::bundle(), test::binding({1}),
                          [](std::string_view) { return std::optional<wire::Bytes>{}; });
  BOOST_TEST(has(unresolved.error(), Reason::credential_reference));
  auto oversized = admit(test::bundle(), test::binding({1}), [](std::string_view) {
    return std::optional<wire::Bytes>(wire::Bytes(257, 1));
  });
  BOOST_TEST(has(oversized.error(), Reason::credential_reference));
}

BOOST_AUTO_TEST_CASE(refuses_layouts_beyond_the_memory_budget) {
  auto input = test::binding({1, 2, 3, 4});
  input.memory_limit_bytes = 1 << 20;
  BOOST_TEST(
      has(admit(test::bundle(), input, test::empty_credentials()).error(), Reason::memory_budget));
  auto bad_deadline = test::binding({1});
  bad_deadline.deadlines.connect_ns = 0;
  BOOST_TEST(has(admit(test::bundle(), bad_deadline, test::empty_credentials()).error(),
                 Reason::config_mismatch));
  auto reserve = test::binding({1});
  reserve.credits.urgent_reserve = reserve.credits.control_burst;
  BOOST_TEST(!admit(test::bundle(), reserve, test::empty_credentials()));
}

BOOST_AUTO_TEST_CASE(routes_orders_only_to_the_owning_segment) {
  const auto settings = test::admitted(test::binding({1, 2}));
  const auto &catalog = *settings.catalog;
  const auto order = test::valid_order(settings.sessions[0], 1);
  BOOST_TEST((check_order_route(settings.sessions[0], catalog, descriptor(order)) == Reason::none));
  // The same instrument is never rerouted to another segment.
  BOOST_TEST((check_order_route(settings.sessions[1], catalog, descriptor(order)) ==
              Reason::route_mismatch));
  auto stale = descriptor(order);
  stale.catalog_epoch += 1;
  BOOST_TEST(
      (check_order_route(settings.sessions[0], catalog, stale) == Reason::authorization_stale));
  auto day = descriptor(order);
  day.tif = static_cast<std::uint8_t>(wire::TIFCode::day_value);
  BOOST_TEST(
      (check_order_route(settings.sessions[0], catalog, day) == Reason::unsupported_profile));
  auto quantity = descriptor(order);
  quantity.quantity = 0;
  BOOST_TEST(
      (check_order_route(settings.sessions[0], catalog, quantity) == Reason::invalid_request));
}

BOOST_AUTO_TEST_CASE(capability_profiles_and_addresses) {
  const auto baseline = bound_capability(kBaselineCapabilityDescriptor);
  BOOST_TEST_REQUIRE(baseline.has_value());
  BOOST_TEST(baseline->ioc);
  BOOST_TEST(!baseline->day);
  BOOST_TEST(!bound_capability("marketlab-v2:IOC:OUTRIGHT"));
  BOOST_TEST(numeric_address("127.0.0.1"));
  BOOST_TEST(numeric_address("::1"));
  BOOST_TEST(!numeric_address("localhost"));
}

// ---------------------------------------------------------------------------------------
// Companion binding file (atlas-order-gateway-client/1)
// ---------------------------------------------------------------------------------------

namespace {

// A complete, canonical binding document for endpoint 1 of the committed bundle. Field
// values mirror test::binding({1}); `edit` replaces one raw "key": value fragment.
std::string binding_json(const std::vector<std::pair<std::string, std::string>> &edits = {}) {
  const auto &b = test::bundle();
  const auto config = artifact_hash(b.artifacts, "CONFIGURATION").value();
  const auto catalog = artifact_hash(b.foundation->artifacts, "CATALOG").value();
  const auto seg = test::segment_binding(1);
  const Deadlines d;
  const CreditPolicy c;
  const auto q = [](const std::string &v) { return "\"" + v + "\""; };
  const auto n = [&](std::int64_t v) { return q(std::to_string(v)); };
  std::vector<std::pair<std::string, std::string>> fields = {
      {"schema", q(std::string(kBindingSchema))},
      {"run_id", q(b.configuration.run.hex())},
      {"config_hash", q(hash_hex(config))},
      {"catalog_hash", q(hash_hex(catalog))},
      {"client_id", q(id_hex(test::id(1)))},
      {"account_id", q(id_hex(seg.expected_account))},
      {"host_id", q(id_hex(test::id(2)))},
      {"boot_id", q(id_hex(test::id(3)))},
      {"id_prefix", q("9")},
      {"producer_id", "17"},
      {"rx_pool_id", std::to_string(kRxPoolRegistryId)},
      {"segments",
       "[{\"endpoint\":1,\"segment\":1,\"session_id\":" + q(id_hex(seg.session_id)) +
           ",\"expected_account\":" + q(id_hex(seg.expected_account)) +
           ",\"expected_epoch\":\"1\",\"capability_descriptor\":" + q(seg.capability_descriptor) +
           ",\"capability_hash\":" + q(hash_hex(ContentHash{seg.expected_capability_hash})) +
           ",\"credential_reference\":" + q(seg.credential_reference) + "}]"},
      {"deadlines",
       "{\"connect_ns\":" + n(d.connect_ns) + ",\"handshake_ns\":" + n(d.handshake_ns) +
           ",\"incomplete_frame_ns\":" + n(d.incomplete_frame_ns) + ",\"frame_write_ns\":" +
           n(d.frame_write_ns) + ",\"max_queue_residence_ns\":" + n(d.max_queue_residence_ns) +
           ",\"control_queue_ns\":" + n(d.control_queue_ns) +
           ",\"heartbeat_interval_ns\":" + n(d.heartbeat_interval_ns) +
           ",\"heartbeat_missed_intervals\":" + std::to_string(d.heartbeat_missed_intervals) +
           ",\"first_report_ns\":" + n(d.first_report_ns) + ",\"terminal_report_ns\":" +
           n(d.terminal_report_ns) + ",\"recovery_episode_ns\":" + n(d.recovery_episode_ns) +
           ",\"read_stall_ns\":" + n(d.read_stall_ns) + ",\"fence_ns\":" + n(d.fence_ns) +
           ",\"shutdown_drain_ns\":" + n(d.shutdown_drain_ns) + ",\"reconnect_attempts\":" +
           std::to_string(d.reconnect_attempts) + ",\"backoff_first_ns\":" + n(d.backoff_first_ns) +
           ",\"backoff_second_ns\":" + n(d.backoff_second_ns) + "}"},
      {"credits", "{\"new_rate\":" + std::to_string(c.new_rate) +
                      ",\"new_burst\":" + std::to_string(c.new_burst) +
                      ",\"control_rate\":" + std::to_string(c.control_rate) +
                      ",\"control_burst\":" + std::to_string(c.control_burst) +
                      ",\"urgent_reserve\":" + std::to_string(c.urgent_reserve) + "}"},
      {"memory_limit_bytes", q(std::to_string(64ull << 20))},
      {"remaining_pool_budget_bytes", q("0")},
  };
  for (const auto &[key, value] : edits) {
    auto it =
        std::find_if(fields.begin(), fields.end(), [&](const auto &f) { return f.first == key; });
    if (it == fields.end()) {
      if (!value.empty())
        fields.emplace_back(key, value);
    } else if (value.empty())
      fields.erase(it);
    else
      it->second = value;
  }
  std::string out = "{";
  for (std::size_t k = 0; k < fields.size(); ++k)
    out += (k ? "," : "") + q(fields[k].first) + ":" + fields[k].second;
  return out + "}";
}

// True when some error names `path`.
bool names(const std::vector<AdmissionError> &errors, const std::string &path) {
  return std::any_of(errors.begin(), errors.end(),
                     [&](const AdmissionError &e) { return e.path == path; });
}

} // namespace

BOOST_AUTO_TEST_CASE(binding_file_parses_and_admits_against_the_bundle) {
  const auto loaded = parse_binding(binding_json());
  BOOST_TEST_REQUIRE(bool(loaded));
  BOOST_TEST(loaded.value().input.segments.size() == 1u);
  BOOST_TEST(loaded.value().producer_id == 17u);
  const auto admitted = admit_loaded(test::bundle(), loaded.value(), test::empty_credentials());
  BOOST_TEST_REQUIRE(bool(admitted));
  BOOST_TEST(admitted.value().sessions.at(0).endpoint == 1u);
  // The same values as the in-code binding admit identically.
  const auto direct = test::admitted(test::binding({1}));
  BOOST_TEST((admitted.value().sessions.at(0).session_id == direct.sessions.at(0).session_id));
}

BOOST_AUTO_TEST_CASE(binding_file_is_closed_and_canonical) {
  // Unknown field, missing field, duplicate key.
  BOOST_TEST(names(parse_binding(binding_json({{"surprise", "1"}})).error(), "/surprise"));
  BOOST_TEST(names(parse_binding(binding_json({{"client_id", ""}})).error(), "/client_id"));
  auto duplicate = binding_json();
  duplicate.insert(1, "\"producer_id\":18,");
  BOOST_TEST(!parse_binding(duplicate));
  // Uppercase hex, non-canonical decimal, number where a decimal string is required.
  BOOST_TEST(names(
      parse_binding(binding_json({{"client_id", "\"0123456789ABCDEF0123456789ABCDEF\""}})).error(),
      "/client_id"));
  BOOST_TEST(names(parse_binding(binding_json({{"id_prefix", "\"09\""}})).error(), "/id_prefix"));
  BOOST_TEST(names(parse_binding(binding_json({{"id_prefix", "9"}})).error(), "/id_prefix"));
  BOOST_TEST(names(
      parse_binding(binding_json({{"memory_limit_bytes", "\"18446744073709551616\""}})).error(),
      "/memory_limit_bytes"));
  BOOST_TEST(!parse_binding(binding_json({{"schema", "\"atlas-order-gateway-client/2\""}})));
  BOOST_TEST(!parse_binding("{not json"));
  // Several errors are reported together.
  const auto many = parse_binding(binding_json({{"id_prefix", "\"01\""}, {"producer_id", "-1"}}));
  BOOST_TEST_REQUIRE(!many);
  BOOST_TEST(many.error().size() >= 2u);
}

BOOST_AUTO_TEST_CASE(binding_for_another_run_or_configuration_is_refused) {
  const auto other = "\"" + std::string(64, 'a') + "\"";
  auto wrong_config = parse_binding(binding_json({{"config_hash", other}}));
  BOOST_TEST_REQUIRE(bool(wrong_config));
  auto refused = admit_loaded(test::bundle(), wrong_config.value(), test::empty_credentials());
  BOOST_TEST_REQUIRE(!refused);
  BOOST_TEST(names(refused.error(), "/config_hash"));
  auto wrong_catalog = parse_binding(binding_json({{"catalog_hash", other}}));
  BOOST_TEST(
      names(admit_loaded(test::bundle(), wrong_catalog.value(), test::empty_credentials()).error(),
            "/catalog_hash"));
  auto wrong_run = parse_binding(binding_json({{"run_id", "\"" + id_hex(test::id(777)) + "\""}}));
  BOOST_TEST(
      names(admit_loaded(test::bundle(), wrong_run.value(), test::empty_credentials()).error(),
            "/run_id"));
  auto wrong_pool = parse_binding(binding_json({{"rx_pool_id", "1"}}));
  BOOST_TEST(
      names(admit_loaded(test::bundle(), wrong_pool.value(), test::empty_credentials()).error(),
            "/rx_pool_id"));
}
