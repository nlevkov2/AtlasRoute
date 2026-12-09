// Engine host unit tests (engine-host).
//
// Purpose
//   Focused, socket-free checks of the engine host's own pieces, each against an
//   independently stated expectation:
//     * configuration: closed-schema parsing, required identities, prefix separation,
//       segment endpoint bounds and duplicates;
//     * SpscLane: FIFO order, bounded capacity and full refusal;
//     * FileCoreJournal: byte-identical to one in-memory MemoryJournal over the same
//       records, and readable by the core's own journal reader;
//     * PlannerWorker: started -> result -> released for a computed job, released only
//       for a job superseded before it started, the core DirectActionPlanner's choice, and
//       the DenominationPlanner factory bound to catalog economics;
//     * owner-channel shim: the mapped catalog changes only `layout_channel` (layout channel
//       1 -> owner 101), and the real ticker compiler accepts the CL owner 101;
//     * CandidatePublisher: no live parent publishes nothing; a receiver-gap quarantine
//       is released only by a recovery of the owner that withdrew the instrument.
//   The live receiver/gateway/simulator path is covered by the acceptance script
//   (scenarios/engine-demo/run_demo.py), never by doubles here.
#define BOOST_TEST_MODULE AtlasEngineHost
#include <atlas/engine/candidates.hpp>
#include <atlas/engine/config.hpp>
#include <atlas/engine/planner_worker.hpp>
#include <atlas/engine/writer.hpp>
#include <boost/test/included/unit_test.hpp>
#include <fstream>

using namespace atlas;
using namespace atlas::engine;
namespace c = atlas::contracts;
namespace ex = atlas::execution;

namespace {
const std::string kValid = R"({
  "schema": "atlas-engine-config/1",
  "shared_bundle": "bundle.json",
  "receiver_binding": "binding.json",
  "engine": {"host_id": "0e000000000000000100000000000000",
             "boot_id": "0e000000000000000200000000000000",
             "gateway_client_id": "0e000000000000000300000000000000",
             "api_client_id": "0e000000000000000400000000000000",
             "core_id_prefix": 17, "gateway_id_prefix": 18, "command_id_prefix": 19},
  "segments": [{"endpoint": 1, "session_id": "0e000000000000000500000000000000",
                "expected_account": "02000000000000000000000000000100",
                "credential_reference": "secret://lab/run-account"}],
  "tickers": [{"owner_channel": 101, "conflict_prefix": 77}]
})";

// The valid document with the first occurrence of `from` replaced by `to`.
std::string edited(const std::string &from, const std::string &to) {
  std::string text = kValid;
  const auto at = text.find(from);
  BOOST_REQUIRE(at != std::string::npos);
  text.replace(at, from.size(), to);
  return text;
}

// Configuration hash the journal and plant tests bind.
ContentHash config_hash() { return sha256("engine-host-tests"); }

// The committed v2 publisher bundle (the simulator's catalog).
const SharedContractBundle &publisher_bundle() {
  static auto loaded = load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                                          "scenarios/catalog-contract-v2/publisher/bundle.json");
  if (!loaded)
    throw std::runtime_error("publisher bundle failed to load: " + loaded.error().code);
  return *loaded.value();
}

// Drain the worker until `count` outputs arrived or two seconds passed.
std::vector<WorkerOutput> drain(PlannerWorker &worker, std::size_t count) {
  std::vector<WorkerOutput> outputs;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (outputs.size() < count && std::chrono::steady_clock::now() < deadline) {
    if (auto output = worker.poll())
      outputs.push_back(std::move(*output));
    else
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return outputs;
}

// A planning job with one direct action of `bundles` capacity, 1 progress per bundle,
// and a grant of `grant` progress units.
ex::PlanningJobEffect job(std::uint64_t n, std::int64_t bundles, std::int64_t grant) {
  const auto instrument = InstrumentId::generated(1, 1).value();
  const BasisId basis{1};
  c::CandidateView view;
  view.target = instrument;
  view.side = Side::buy;
  view.limit = {7000, instrument};
  view.target_quantum = ContractQty::make(1).value();
  view.maximum_bundles = BundleCount::make(bundles).value();
  view.delivered_progress = {Rational::make(1).value(), basis};
  c::ResourceConsumption use;
  use.key = {instrument, 1, Side::sell, {7000, instrument}, 1};
  use.lots_per_bundle = ContractQty::make(1).value();
  view.consumption = {use};
  view.actionability = c::Actionability::native_verified;
  ex::PlanningJobEffect effect;
  effect.job.id = JobId::generated(5, n).value();
  effect.job.actions = {view};
  effect.job.resources = {{use.key, {}, ContractQty::make(bundles).value()}};
  effect.job.grant.amount = {Rational::make(grant).value(), basis};
  effect.job.grant.consumed = {Rational{}, basis};
  effect.job.grant.returned = {Rational{}, basis};
  effect.context.lease_generation = n;
  effect.context_digest = sha256("job-" + std::to_string(n));
  return effect;
}
} // namespace

BOOST_AUTO_TEST_CASE(config_parses_and_resolves_paths) {
  auto parsed = parse_engine_config(kValid, "/base");
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(parsed), "config refused");
  const auto &config = parsed.value();
  BOOST_TEST(config.shared_bundle == std::filesystem::path("/base/bundle.json"));
  BOOST_TEST(config.receiver_binding == std::filesystem::path("/base/binding.json"));
  BOOST_TEST(config.segments.size() == 1u);
  BOOST_TEST(config.segments[0].endpoint == 1u);
  BOOST_TEST(config.tickers.at(0).owner_channel == 101u);
  BOOST_TEST(config.tickers.at(0).layout_channel == 101u); // defaults to the owner
  BOOST_TEST(config.planner == "direct");
  BOOST_TEST(config.market_batch == 64u);
}

BOOST_AUTO_TEST_CASE(config_refusals) {
  auto refused = [](const std::string &text, const std::string &path) {
    auto parsed = parse_engine_config(text, "/base");
    BOOST_TEST_INFO(text);
    BOOST_REQUIRE(!static_cast<bool>(parsed));
    BOOST_TEST(parsed.error().path == path);
  };
  refused(edited("\"command_id_prefix\": 19", "\"command_id_prefix\": 18"), "/engine");
  refused(edited("\"endpoint\": 1", "\"endpoint\": 5"), "/segments/0/endpoint");
  refused(edited("\"core_id_prefix\": 17", "\"core_id_prefix\": 0"), "/engine/core_id_prefix");
  refused(edited("\"schema\": \"atlas-engine-config/1\"", "\"schema\": \"other\""), "/schema");
  refused(edited("\"tickers\"", "\"bogus\": 1, \"tickers\""), "/bogus");
  refused(edited("0e000000000000000100000000000000", "0E000000000000000100000000000000"),
          "/engine/host_id");
  // Two sessions on one endpoint are refused.
  const std::string segment = R"({"endpoint": 1, "session_id": "0e000000000000000500000000000000",
                "expected_account": "02000000000000000000000000000100",
                "credential_reference": "secret://lab/run-account"})";
  refused(edited("\"segments\": [", "\"segments\": [" + segment + ","), "/segments/1/endpoint");
}

BOOST_AUTO_TEST_CASE(lane_is_bounded_fifo) {
  SpscLane<int> lane(3);
  BOOST_TEST(lane.capacity() == 3u);
  BOOST_TEST(lane.try_push(1));
  BOOST_TEST(lane.try_push(2));
  BOOST_TEST(lane.try_push(3));
  BOOST_TEST(!lane.try_push(4)); // full: refused, nothing overwritten
  BOOST_TEST(*lane.try_pop() == 1);
  BOOST_TEST(lane.try_push(4));
  BOOST_TEST(*lane.try_pop() == 2);
  BOOST_TEST(*lane.try_pop() == 3);
  BOOST_TEST(*lane.try_pop() == 4);
  BOOST_TEST(!lane.try_pop().has_value());
}

BOOST_AUTO_TEST_CASE(file_journal_matches_memory_journal) {
  const auto run = RunId::generated(3, 1).value();
  const auto host = HostId::generated(3, 2).value();
  const auto boot = BootId::generated(3, 3).value();
  const auto path = std::filesystem::temp_directory_path() / "engine-host-tests-core.atjr";
  ex::MemoryJournal memory(run, host, boot, config_hash());
  FileCoreJournal file(path, run, host, boot, config_hash(), 1u << 20);
  for (std::uint64_t n = 1; n <= 3; ++n) {
    ex::CoreInput input;
    input.id = CommandId::generated(19, n).value();
    input.producer = ex::Producer::admin;
    input.owner_sequence = n;
    input.admitted_ns = input.first_byte_ns = input.final_byte_ns = static_cast<std::int64_t>(n);
    input.body = ex::AdminInput{ex::AdminKind::ready, {}, 0, "test"};
    ex::CoreDecision decision;
    decision.input = input.id;
    decision.admission = 2 * n - 1;
    decision.commit = 2 * n;
    decision.kind = ex::DecisionKind::committed;
    BOOST_TEST(memory.input(decision.admission, input));
    BOOST_TEST(file.input(decision.admission, input));
    BOOST_TEST(memory.decision(decision));
    BOOST_TEST(file.decision(decision));
  }
  BOOST_TEST(file.close());
  std::ifstream in(path, std::ios::binary);
  std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
  BOOST_TEST(bytes == memory.bytes());
  const auto read = ex::read_journal(bytes);
  BOOST_TEST(read.entries.size() == 3u);
  std::filesystem::remove(path);
}

BOOST_AUTO_TEST_CASE(file_writer_refuses_beyond_bound) {
  const auto path = std::filesystem::temp_directory_path() / "engine-host-tests-bound.bin";
  BoundedFileWriter writer(path, 4);
  BOOST_TEST(!writer.write("12345")); // larger than the whole bound: refused and latched
  BOOST_TEST(writer.failed());
  BOOST_TEST(!writer.write("1"));
  BOOST_TEST(!writer.close());
  std::filesystem::remove(path);
}

BOOST_AUTO_TEST_CASE(worker_runs_direct_planner_in_order) {
  PlannerWorker worker(direct_planner_factory(), 4, 16);
  worker.start();
  BOOST_REQUIRE(worker.submit(job(1, 3, 5)));
  auto outputs = drain(worker, 3);
  BOOST_REQUIRE(outputs.size() == 3u);
  const auto &started = std::get<ex::WorkerNotice>(outputs[0]);
  BOOST_TEST(static_cast<int>(started.kind) == static_cast<int>(ex::WorkerNoticeKind::started));
  BOOST_TEST(started.lease_generation == 1u);
  const auto &envelope = std::get<ex::PlanningResultEnvelopeV1>(outputs[1]);
  BOOST_TEST(envelope.lease_generation == 1u);
  BOOST_TEST((envelope.context_digest == sha256("job-1")));
  // min(grant 5 / progress 1, capacity 3 bundles) = 3 bundles of the only action.
  BOOST_REQUIRE(envelope.result.selected.size() == 1u);
  BOOST_TEST(envelope.result.selected[0].bundles.value() == 3);
  const auto &released = std::get<ex::WorkerNotice>(outputs[2]);
  BOOST_TEST(static_cast<int>(released.kind) == static_cast<int>(ex::WorkerNoticeKind::released));
  BOOST_TEST(worker.computed() == 1u);
  worker.stop();
}

BOOST_AUTO_TEST_CASE(worker_skips_job_superseded_before_start) {
  PlannerWorker worker(direct_planner_factory(), 4, 16);
  auto superseded = job(2, 3, 5);
  BOOST_REQUIRE(worker.supersede({superseded.job.id, 2}));
  BOOST_REQUIRE(worker.submit(superseded));
  worker.start();
  auto outputs = drain(worker, 1);
  BOOST_REQUIRE(outputs.size() == 1u);
  const auto &released = std::get<ex::WorkerNotice>(outputs[0]);
  BOOST_TEST(static_cast<int>(released.kind) == static_cast<int>(ex::WorkerNoticeKind::released));
  BOOST_TEST(worker.computed() == 0u);
  BOOST_TEST(drain(worker, 1).empty()); // nothing else is published
  worker.stop();
}

BOOST_AUTO_TEST_CASE(owner_shim_changes_only_layout_channel) {
  const auto &catalog = *publisher_bundle().foundation->catalog;
  // The energy owner's admitted allowlist: the companion's canonical sources on 101.
  std::vector<InstrumentId> allowlist;
  std::ifstream companion(std::filesystem::path(ATLAS_SOURCE_DIR) /
                          "scenarios/catalog-contract-v2/publisher/receiver-binding.json");
  const std::string text((std::istreambuf_iterator<char>(companion)),
                         std::istreambuf_iterator<char>());
  for (std::size_t at = text.find("\"channel_id\":101,\"instrument_id\":\"");
       at != std::string::npos; at = text.find("\"channel_id\":101,\"instrument_id\":\"", at + 1)) {
    const auto start = text.find("instrument_id", at) + 16;
    allowlist.push_back(InstrumentId::parse(text.substr(start, 32)).value());
  }
  BOOST_REQUIRE(!allowlist.empty());
  auto mapped = owner_mapped_catalog(catalog, ChannelId(101), allowlist);
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(mapped), "owner map refused");
  const auto &before = catalog.definitions().instruments;
  const auto &after = mapped.value()->definitions().instruments;
  BOOST_REQUIRE(before.size() == after.size());
  for (std::size_t i = 0; i < before.size(); ++i) {
    const bool moved = before[i].layout_channel.value() == 1;
    BOOST_TEST(after[i].layout_channel.value() ==
               (moved ? 101u : before[i].layout_channel.value()));
    BOOST_TEST(after[i].definition_version == before[i].definition_version);
    BOOST_TEST((after[i].multiplier == before[i].multiplier));
    BOOST_TEST(after[i].exposure_basis.value() == before[i].exposure_basis.value());
  }
  // The real ticker compiler accepts the receiver's owner channel through the shim.
  TickerRunIdentity identity{publisher_bundle().configuration.run,
                             BootId::generated(3, 3).value(),
                             publisher_bundle().configuration.config,
                             config_hash(),
                             ProducerId(2),
                             CatalogRef{publisher_bundle().configuration.run,
                                        publisher_bundle().configuration.config,
                                        catalog.definitions().epoch, sha256("catalog")}};
  TickerConfig ticker;
  ticker.owner_channel = 101;
  ticker.conflict_prefix = 77;
  auto service =
      TickerService::create(publisher_bundle().foundation->catalog, identity, ticker, allowlist);
  if (!service)
    BOOST_FAIL(service.error());
  BOOST_TEST(service.value()->owner().value() == 101u);
  std::size_t direct = 0;
  for (const auto &row : service.value()->plant().universe().instruments)
    direct += row.direct_supported;
  BOOST_TEST(direct > 0u);
}

BOOST_AUTO_TEST_CASE(publisher_without_parents_publishes_nothing) {
  CandidatePublisher publisher(23);
  ex::CoreState state;
  BOOST_TEST(publisher.update({}, state).empty());
  BOOST_TEST(publisher.published().empty());
}

// A receiver gap quarantines its instruments until a recovery of THAT owner installs;
// another owner's recovery releases nothing.
BOOST_AUTO_TEST_CASE(publisher_quarantine_released_only_by_owner_recovery) {
  CandidatePublisher publisher(23);
  const auto m03 = InstrumentId::parse("01000000000000000300000000000000").value();
  const auto es = InstrumentId::parse("01000000000000003000000000000000").value();
  const std::vector<InstrumentId> energy{m03}, equity{es};
  publisher.quarantine(ChannelId(101), energy);
  publisher.quarantine(ChannelId(102), equity);
  BOOST_TEST(publisher.quarantined().size() == 2u);
  publisher.release_owner(ChannelId(102));
  BOOST_TEST(publisher.quarantined().size() == 1u);
  BOOST_TEST(publisher.quarantined().contains(m03));
  publisher.release_owner(ChannelId(101));
  BOOST_TEST(publisher.quarantined().empty());
}

// The denomination planner factory binds catalog economics and runs a job through the
// worker exactly like the direct planner: started -> result -> released.
BOOST_AUTO_TEST_CASE(worker_runs_denomination_planner) {
  const auto &catalog = *publisher_bundle().foundation->catalog;
  auto factory = denomination_planner_factory(catalog.definitions());
  BOOST_REQUIRE(static_cast<bool>(factory));
  PlannerWorker worker(factory.value(), 4, 16);
  worker.start();
  BOOST_REQUIRE(worker.submit(job(1, 3, 5)));
  auto outputs = drain(worker, 3);
  BOOST_REQUIRE(outputs.size() == 3u);
  BOOST_TEST(static_cast<int>(std::get<ex::WorkerNotice>(outputs[0]).kind) ==
             static_cast<int>(ex::WorkerNoticeKind::started));
  // The synthetic job's fee policy has no catalog binding, so whatever the planner
  // decides, it answers with a result envelope for this lease.
  BOOST_TEST(std::get<ex::PlanningResultEnvelopeV1>(outputs[1]).lease_generation == 1u);
  BOOST_TEST(static_cast<int>(std::get<ex::WorkerNotice>(outputs[2]).kind) ==
             static_cast<int>(ex::WorkerNoticeKind::released));
  worker.stop();
}
