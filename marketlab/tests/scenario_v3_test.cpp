// Shared atlas-scenario/2 faults reach the simulator: v3 bundle -> adapter -> Exchange::scripted.
//
// Purpose and responsibilities
//   The simulator reads a shared (v2/v3) bundle's scenario only through the core loader
//   and `load_shared_scenario`, which maps each typed `EndpointFault` to a marketlab
//   `Fault`. This test derives a tag-three bundle binding atlas-scenario/2 with
//   FENCE_DROP {endpoint 1, count 1} and LATE_GROUP {endpoint 1}, then proves in process,
//   with real gateway frames and no sockets:
//     * the adapter yields FenceDrop/LateGroup with the bound endpoint, count and name;
//     * Exchange::scripted applies them: the truth log records both at their script
//       indexes, the first child that trades and ends on endpoint 1 is never fenced while
//       the second one is, and LATE_GROUP emits one more execution for that latest
//       child under a new execution ID with its cumulative quantity raised by one.
//   The live-socket and replay behaviour of both faults is covered by faults_test over
//   marketlab-scenario/1; this test covers only the shared-contract path into them.
//
// Ownership and assumptions
//   * The bundle is derived at run time by tests/shared/scenario_v3_fixture.hpp from the
//     committed v2 publisher bundle; nothing committed is modified.
//   * Driving Exchange directly mirrors Exchange::replay (frame, then committed()).
//   Exit 0 = pass.
#include "../../tests/shared/scenario_v3_fixture.hpp"
#include "marketlab/exchange.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/scenario.hpp"

#include <atlas/wire/codec.hpp>

#include <cstdio>

using namespace marketlab;
namespace wire = atlas::wire;
namespace f = atlas::test::scenario_v3;

namespace {
// Fail the test with a message; independent of NDEBUG so Release runs check too.
void require(bool condition, const char *what) {
  if (!condition)
    throw std::runtime_error(std::string("scenario_v3_test: ") + what);
}

// Test-side opaque client identity (engine producer prefix).
wire::Id id(std::uint64_t counter) {
  return atlas::CommandId::generated(1, counter).value().bytes();
}

// Decode one complete gateway frame.
wire::GatewayFrame decode(const std::vector<std::uint8_t> &bytes) {
  const auto d = wire::decode_gateway(bytes);
  require(d && d.consumed == bytes.size(), "undecodable gateway frame");
  return *d.frame;
}

// The economic groups and fenced children in `frames`, in order.
struct Seen {
  std::vector<wire::EconomicGroup> groups;
  std::vector<wire::Id> fenced;
};
// Decode every frame in `frames` and collect its single-fragment economic groups and the
// children named by PublicationFence frames; any other frame type is ignored.
Seen scan(const Frames &frames) {
  Seen seen;
  for (const auto &bytes : frames) {
    const auto frame = decode(bytes);
    if (const auto *fragment = std::get_if<wire::ExecutionFragment>(&frame.payload)) {
      require(fragment->fragment_count == 1, "multi-fragment group");
      const auto group = wire::decode_group(fragment->fragment.value);
      require(bool(group), "undecodable economic group");
      seen.groups.push_back(*group.frame);
    } else if (const auto *fence = std::get_if<wire::PublicationFence>(&frame.payload)) {
      seen.fenced.push_back(fence->child_id);
    }
  }
  return seen;
}

// Load a v3 atlas-scenario/2 bundle through the shared loaders, check the typed faults
// carry their endpoint and count, then drive Exchange::scripted and the endpoint gateway:
// FENCE_DROP must suppress exactly one fence, LATE_GROUP must repeat the last group
// unfenced with a new execution ID, and the truth log must record both faults.
void shared_faults_reach_scripted() {
  f::Bundle bundle;
  f::build(bundle, ATLAS_SOURCE_DIR,
           f::Json::array({f::m03_offer(),
                           f::fault("FENCE_DROP", {{"endpoint", "1"}, {"count", "1"}}, 1),
                           f::fault("LATE_GROUP", {{"endpoint", "1"}}, 10)}));
  const auto loaded = atlas::load_shared_bundle(bundle.bundle());
  require(bool(loaded), "v3 bundle refused");
  const auto &shared = *loaded.value();

  // Adapter: the typed shared faults become the simulator's own fault kinds.
  const auto scenario = load_shared_scenario(bundle.scenario(), shared, true);
  require(scenario.events.size() == 3, "event count");
  const auto &drop = scenario.events[1];
  require(drop.kind == ScenarioEvent::Kind::Fault && drop.fault.kind == Fault::Kind::FenceDrop &&
              drop.fault.name == "FENCE_DROP" && drop.fault.endpoint == 1 && drop.fault.count == 1,
          "FENCE_DROP adapted");
  const auto &late = scenario.events[2];
  require(late.kind == ScenarioEvent::Kind::Fault && late.fault.kind == Fault::Kind::LateGroup &&
              late.fault.name == "LATE_GROUP" && late.fault.endpoint == 1,
          "LATE_GROUP adapted");

  const auto compiled = publisher_capabilities();
  Exchange exchange(shared, bundle.bundle(), scenario.generator.seed, false, scenario, true,
                    &compiled);
  std::vector<f::Json> truth;
  exchange.truth([&](const std::string &line) { truth.push_back(f::Json::parse(line)); });
  std::map<std::uint32_t, Frames> unsolicited;
  exchange.on_reports = [&](std::uint32_t endpoint, Frames frames) {
    auto &sink = unsolicited[endpoint];
    sink.insert(sink.end(), frames.begin(), frames.end());
  };
  exchange.open(0);
  exchange.scripted(0, 1); // the resting M03 offer
  exchange.scripted(1, 2); // FENCE_DROP endpoint 1, count 1

  auto &gateway = exchange.gateway(1);
  const auto *spec = shared.foundation->catalog->find(atlas::InstrumentId::parse(f::kM03).value());
  require(spec != nullptr, "M03 in catalog");
  const auto send = [&](wire::GatewayPayload payload, std::uint64_t seq, SimTime now) {
    const auto bytes = wire::encode(wire::GatewayFrame{shared.configuration.run.bytes(),
                                                       seq ? 1U : 0U, seq, 1, std::move(payload)});
    require(bool(bytes), "frame encoding");
    Frames out = gateway.on_frame(bytes.value(), now);
    const Frames fences = exchange.committed(1); // as Exchange::replay does after a frame
    out.insert(out.end(), fences.begin(), fences.end());
    return out;
  };
  send(
      wire::Connect{
          id(900), id(901), 0, 0, config_hash(shared).bytes, catalog_hash(shared).bytes, {}},
      0, 3);
  // Immediate BUY 1 @ 70.00 (scale 2), IOC: fills against the offer and ends.
  const auto buy = [&](std::uint64_t child) {
    return wire::NewOrder{id(child + 100'000),
                          id(child),
                          spec->id.bytes(),
                          spec->catalog_epoch.value(),
                          spec->definition_version,
                          1,
                          1,
                          1,
                          1,
                          7000};
  };
  const auto first = scan(send(buy(1), 1, 4));
  require(first.groups.size() == 1 && first.groups[0].child_id == id(1), "child 1 filled");
  require(first.fenced.empty(), "child 1 must stay unfenced (FENCE_DROP count 1)");
  const auto second = scan(send(buy(2), 2, 5));
  require(second.groups.size() == 1 && second.groups[0].child_id == id(2), "child 2 filled");
  require(second.fenced.size() == 1 && second.fenced[0] == id(2), "child 2 fenced as usual");

  exchange.scripted(2, 10); // LATE_GROUP endpoint 1
  const auto repeated = scan(unsolicited[1]);
  require(repeated.groups.size() == 1 && repeated.fenced.empty(), "one unfenced late group");
  const auto &again = repeated.groups[0];
  require(again.child_id == id(2) && again.execution_id != second.groups[0].execution_id &&
              again.cumulative_target_quantity == second.groups[0].cumulative_target_quantity + 1,
          "late group repeats child 2 under a new execution, cumulative + 1");

  // Both faults went through Exchange::scripted at their script indexes.
  std::vector<std::pair<std::string, int>> faults;
  for (const auto &line : truth)
    if (line.at("type") == "fault")
      faults.emplace_back(line.at("fault").get<std::string>(), line.at("script_index").get<int>());
  require(faults == std::vector<std::pair<std::string, int>>{{"FENCE_DROP", 1}, {"LATE_GROUP", 2}},
          "truth records both scripted faults");
}
// Mode V2 with the bundle-carried SOURCE_RUN_MANIFEST: the simulator now admits the bundle,
// and its V2 recovery aggregate stamps the hash of the exact run-manifest bytes, with the cut
// packet's message count as checked against the packet sent.
void v2_recovery_stamps_carried_manifest() {
  f::Options options;
  options.recovery_v2 = true;
  options.source_run_manifest = true;
  f::Bundle bundle;
  f::build(bundle, ATLAS_SOURCE_DIR, f::Json::array({f::m03_offer()}), options);
  const auto loaded = atlas::load_shared_bundle(bundle.bundle());
  require(bool(loaded), "v3 V2 bundle with SOURCE_RUN_MANIFEST refused");
  const auto &shared = *loaded.value();
  const auto scenario = load_shared_scenario(bundle.scenario(), shared, true);
  const auto compiled = publisher_capabilities();
  Exchange exchange(shared, bundle.bundle(), scenario.generator.seed, false, scenario, true,
                    &compiled);
  exchange.open(0);
  exchange.scripted(0, 1); // the resting M03 offer: a native event, so a cut exists

  const auto &native = shared.configuration.v2->native;
  const auto binding = std::find_if(native.begin(), native.end(),
                                    [](const auto &b) { return b.source.value() == 1; });
  require(binding != native.end(), "no native owner for endpoint 1");
  auto &endpoint = exchange.endpoints().at(1);
  require(endpoint.native != nullptr, "endpoint 1 has no native publisher");
  const auto request = wire::encode(
      wire::RecoveryFrame{shared.configuration.run.bytes(), binding->incremental.value(),
                          endpoint.native->cut().channel_epoch, id(777), wire::SnapshotRequest{}});
  require(bool(request), "recovery request encoding");
  std::string json;
  bool complete = false;
  for (const auto &reply : endpoint.native->recover(request.value(), *endpoint.publisher)) {
    const auto frame = wire::decode_recovery(reply);
    require(bool(frame), "undecodable recovery reply");
    require(!std::holds_alternative<wire::RecoveryReject>(frame.frame->payload),
            "mode V2 recovery rejected");
    if (const auto *chunk = std::get_if<wire::SnapshotChunk>(&frame.frame->payload))
      json.append(reinterpret_cast<const char *>(chunk->content.value.data()),
                  chunk->content.value.size());
    complete |= std::holds_alternative<wire::SnapshotComplete>(frame.frame->payload);
  }
  require(complete, "no SnapshotComplete");
  const auto aggregate = f::Json::parse(json);
  require(aggregate.at("schema_version") == "atlas-native-market-snapshot/2", "not a V2 aggregate");
  require(aggregate.at("run_manifest_sha256") ==
              atlas::hash_hex(atlas::sha256(f::read_bytes(bundle.manifest()))),
          "run_manifest_sha256 is not the carried manifest's hash");
  require(aggregate.at("cut_packet_message_count") ==
              aggregate.at("cut").at("message_ordinal").get<int>() + 1,
          "cut packet message count");
}
} // namespace

int main() {
  try {
    shared_faults_reach_scripted();
    v2_recovery_stamps_carried_manifest();
  } catch (const std::exception &e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
  }
  std::puts("scenario_v3_test: all passed");
}
