// Shared fixtures for the order gateway client tests.
//
// Purpose and responsibilities
//   Build admitted `ClientSettings` from the committed shared bundle (never a hand-made
//   configuration), find a catalog-valid IOC limit order for a session by asking the
//   shared validator rather than encoding pricing rules here, and encode/decode LAB
//   gateway frames with the shared codec.
//
// Ownership and assumptions
//   * Test-only. Nothing here is linked into a library.
//   * Credentials resolve to empty bytes, matching the simulator's default configuration.
//   * Tests that need a scripted peer override `address`/`port` in a copy of the admitted
//     settings so they use ephemeral loopback ports, never the shared manifest ports.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/core/numeric.hpp>
#include <atlas/order_gateway/config.hpp>
#include <atlas/wire/codec.hpp>
#include <cmath>
#include <memory>
#include <stdexcept>

namespace atlas::order_gateway::test {

// The committed shared bundle, loaded once.
inline const SharedContractBundle &bundle() {
  static const auto loaded =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/bundle.json");
  if (!loaded)
    throw std::runtime_error("shared bundle failed to load");
  return *loaded.value();
}

// Deterministic engine-prefixed identity for test requests/children.
inline wire::Id id(std::uint64_t counter) {
  return CommandId::generated(7, counter).value().bytes();
}

// One segment binding with the baseline capability descriptor.
inline SegmentBindingInput segment_binding(std::uint32_t endpoint) {
  SegmentBindingInput input;
  input.endpoint = endpoint;
  input.segment = endpoint;
  input.session_id = id(1000 + endpoint);
  input.expected_account = id(2000 + endpoint);
  input.expected_epoch = 1;
  input.capability_descriptor = std::string(kBaselineCapabilityDescriptor);
  input.expected_capability_hash = sha256(input.capability_descriptor).bytes;
  input.credential_reference = "secret://lab/run-account";
  return input;
}

// A binding for the given endpoints with test-friendly default deadlines.
inline BindingInput binding(std::initializer_list<std::uint32_t> endpoints) {
  BindingInput b;
  b.client_id = id(1);
  b.host_id = id(2);
  b.boot_id = id(3);
  b.id_prefix = 9;
  for (auto endpoint : endpoints)
    b.segments.push_back(segment_binding(endpoint));
  return b;
}

// Credential resolver: every manifest reference resolves to empty bytes.
inline CredentialResolver empty_credentials() {
  return [](std::string_view) -> std::optional<wire::Bytes> { return wire::Bytes{}; };
}

// Admitted settings or throw with the first admission error.
inline ClientSettings admitted(const BindingInput &input) {
  auto result = admit(bundle(), input, empty_credentials());
  if (!result)
    throw std::runtime_error("admission failed: " + result.error().front().path + " " +
                             result.error().front().detail);
  return std::move(result.value());
}

// A catalog-valid IOC limit order for `session`, found through the shared validator.
inline wire::NewOrder valid_order(const SessionSettings &session, std::uint64_t child) {
  const auto &catalog = *bundle().foundation->catalog;
  for (const auto &raw : session.instruments) {
    const auto parsed = InstrumentId::parse(id_hex(raw));
    if (!parsed)
      continue;
    const auto *spec = catalog.find(parsed.value());
    if (!spec || !spec->legs.empty())
      continue;
    const auto lot =
        static_cast<std::uint64_t>(std::max<std::int64_t>(1, spec->quantity.lot_quantum));
    auto quantity = static_cast<std::uint64_t>(std::max<std::int64_t>(1, spec->quantity.minimum));
    quantity = (quantity + lot - 1) / lot * lot;
    wire::NewOrder order{id(child + 500000),
                         id(child),
                         raw,
                         spec->catalog_epoch.value(),
                         spec->definition_version,
                         1,
                         1,
                         1,
                         quantity,
                         0};
    for (int exponent = 0; exponent <= static_cast<int>(spec->pricing.scale) + 4; ++exponent)
      for (std::int64_t mantissa = 1; mantissa < 100; ++mantissa) {
        order.limit_price = mantissa * static_cast<std::int64_t>(std::pow(10, exponent));
        if (wire::validate_order(order, session.endpoint, catalog))
          return order;
      }
  }
  throw std::runtime_error("no valid order found for session");
}

// Encode one frame for a session.
inline wire::Bytes frame(const SessionSettings &s, std::uint64_t epoch, std::uint64_t sequence,
                         wire::GatewayPayload payload) {
  auto bytes =
      wire::encode(wire::GatewayFrame{s.run_id, epoch, sequence, s.endpoint, std::move(payload)});
  if (!bytes)
    throw std::runtime_error("frame encoding failed");
  return bytes.value();
}

// A SessionReady that satisfies `validate_ready` for these settings.
inline wire::SessionReady ready(const SessionSettings &s, const Deadlines &d,
                                std::uint64_t next_command, std::uint64_t latest_report) {
  wire::SessionReady r;
  r.session_id = s.session_id;
  r.account_id = s.account_id;
  r.next_command_seq = next_command;
  r.latest_report_seq = latest_report;
  r.catalog_epoch = s.catalog_epoch;
  r.capabilities_hash = s.capability_hash;
  r.limits.heartbeat_interval_ns = static_cast<std::uint64_t>(d.heartbeat_interval_ns);
  r.limits.missed_intervals = static_cast<std::uint16_t>(d.heartbeat_missed_intervals);
  r.limits.new_rate = 1000;
  r.limits.new_burst = 200;
  r.limits.control_rate = 100;
  r.limits.control_burst = 20;
  r.limits.command_capacity = 1024;
  r.limits.retained_reports = 4096;
  r.limits.replay_max_records = 1024;
  r.limits.max_frame_bytes = 65536;
  return r;
}

// A minimal accepted/working/terminal order report for a child.
inline wire::OrderReport report(std::uint64_t report_counter, const wire::Id &child,
                                wire::GatewayLifecycleCode lifecycle) {
  wire::OrderReport r;
  r.report_id = id(900000 + report_counter);
  r.child_id = child;
  r.state.original = 1;
  r.state.leaves = lifecycle == wire::GatewayLifecycleCode::terminal_value ? 0 : 1;
  r.state.lifecycle = static_cast<std::uint8_t>(lifecycle);
  if (lifecycle == wire::GatewayLifecycleCode::terminal_value)
    r.state.terminal_reason = 1;
  r.state.cancel_state = 1;
  r.state.cumulative_fee.currency_id = 1;
  return r;
}

// A canonical, schema-valid v1 AccountRecovery aggregate for an empty futures account
// at `cut` (keys in canonical sorted order, compact). Built by hand from the shared
// schema so the test does not reuse the simulator's serializer.
inline std::string account_snapshot_json(const ClientSettings &client, const SessionSettings &s,
                                         const wire::RecoveryCut &cut) {
  const std::string money = R"({"amount":")" + format_decimal(0, 8).value() + R"(","currency":1})";
  return std::string("{") + R"("accepted_child_capacity":"65536",)" + R"("account_id":")" +
         id_hex(s.account_id) + R"(",)" + R"("account_scope":"FUTURES",)" + R"("balances":[)" +
         money + "]," + R"("children":[],)" + R"("config_hash":")" +
         hash_hex(ContentHash{s.config_hash}) + R"(",)" + R"("corrections":[],)" +
         R"("cumulative_fees":[],)" + R"("cut":{"account_revision":")" +
         std::to_string(cut.account_revision) + R"(","applied_command_seq":")" +
         std::to_string(cut.applied_command_seq) + R"(","included_report_seq":")" +
         std::to_string(cut.included_report_seq) + R"(","session_epoch":")" +
         std::to_string(cut.session_epoch) + R"(","session_id":")" + id_hex(cut.session_id) +
         R"("},)" + R"("economic_identity_capacity":"65536",)" + R"("executions":[],)" +
         R"("format_version":1,)" + R"("history_complete":true,)" +
         R"("missing_history_reason":"",)" + R"("positions":[],)" + R"("run_id":")" +
         id_hex(client.run_id) + R"(",)" + R"("terminal_residuals":[]})";
}

// One-chunk RecoverySnapshotChunk carrying `json` for `request` at `cut`.
inline wire::RecoverySnapshotChunk snapshot_chunk(const wire::Id &request, const wire::Id &snapshot,
                                                  const wire::RecoveryCut &cut,
                                                  const std::string &json) {
  wire::RecoverySnapshotChunk chunk;
  chunk.request_id = request;
  chunk.snapshot_id = snapshot;
  chunk.cut = cut;
  chunk.chunk_index = 0;
  chunk.chunk_count = 1;
  chunk.content.value.assign(json.begin(), json.end());
  chunk.total_hash = sha256(json).bytes;
  return chunk;
}

// Decode a frame or throw.
inline wire::GatewayFrame decode(std::span<const std::uint8_t> bytes) {
  const auto decoded = wire::decode_gateway(bytes);
  if (!decoded || decoded.consumed != bytes.size())
    throw std::runtime_error("frame failed to decode");
  return *decoded.frame;
}

} // namespace atlas::order_gateway::test
