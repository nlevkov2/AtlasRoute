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
//       the DenominationPlanner factory bound to catalog economics, whose diagnostics are
//       published before the result (one note per action, the same choice);
//     * owner bindings: the bundle's native bindings map receiver owners to catalog
//       layout channels (101 -> 1, 102 -> 2, none for a non-native channel); the real
//       ticker compiler accepts the basic CL plant and the two-owner demo plant at matcher
//       depth 2 and 1 against the original catalog, and refuses a wrong layout binding;
//     * configuration: the multi-owner ticker form, selection and matching depth, and the
//       schedule block (TWAP bins, VWAP profiles) with its refusals; the catalog's
//       LAB:STATIC_VWAP resolved into exact weights 1:2:4:3;
//     * CandidatePublisher: no live parent publishes nothing; a receiver-gap quarantine
//       is released only by a recovery of the owner that withdrew the instrument.
//     * submission targets: instrument aliases and the LAB:SP500:NANO basis label with its
//       substitution-profile denominations;
//     * CLI schedules: a `twap` submission built by the engine's own translation releases
//       grants bin by bin into separate child waves on a real CoreRuntime (the execution
//       harness supplies only the finance/gateway doubles), and a `vwap` submission uses
//       the configured profile's weights (or is refused without one);
//   The live receiver/gateway/simulator path is covered by the acceptance script
//   (scenarios/engine-demo/run_demo.py), never by doubles here.
#define BOOST_TEST_MODULE AtlasEngineHost
#include "../execution/harness.hpp"
#include <atlas/engine/candidates.hpp>
#include <atlas/engine/commands.hpp>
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
  // The single-owner form is one owner binding; layout 0 means "derive".
  BOOST_REQUIRE(config.tickers.at(0).owners.size() == 1u);
  BOOST_TEST(config.tickers.at(0).owners[0].owner_channel == 101u);
  BOOST_TEST(config.tickers.at(0).owners[0].layout_channel == 0u);
  BOOST_TEST(config.tickers.at(0).selection == "basic_cl");
  BOOST_TEST(!config.tickers.at(0).matching_depth.has_value());
  BOOST_TEST(config.planner == "direct");
  BOOST_TEST(config.market_batch == 64u);
}

// A two-owner demo plant: owners array, named selection and a declared matcher depth.
BOOST_AUTO_TEST_CASE(config_parses_multi_owner_ticker) {
  auto parsed = parse_engine_config(
      edited(R"("tickers": [{"owner_channel": 101, "conflict_prefix": 77}])",
             R"("tickers": [{"selection": "demo", "matching_depth": 2, "conflict_prefix": 77,
                 "owners": [{"owner_channel": 101, "layout_channel": 1},
                            {"owner_channel": 102}]}])"),
      "/base");
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(parsed), "config refused");
  const auto &ticker = parsed.value().tickers.at(0);
  BOOST_TEST(ticker.selection == "demo");
  BOOST_TEST(ticker.matching_depth.value() == 2u);
  BOOST_REQUIRE(ticker.owners.size() == 2u);
  BOOST_TEST(ticker.owners[0].layout_channel == 1u);
  BOOST_TEST(ticker.owners[1].owner_channel == 102u);
}

// Schedule settings: TWAP bins, named VWAP profiles and the profile `vwap` parents use.
BOOST_AUTO_TEST_CASE(config_parses_schedule) {
  auto parsed = parse_engine_config(
      edited(R"("tickers")", R"("schedule": {"twap_bins": 4, "volume_profiles": {"front": [1, 3]},
                                 "vwap_profile": "front"}, "tickers")"),
      "/base");
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(parsed), "config refused");
  const auto &schedule = parsed.value().schedule;
  BOOST_TEST(schedule.twap_bins == 4u);
  BOOST_TEST((schedule.volume_profiles.at("front") == std::vector<std::uint64_t>{1, 3}));
  BOOST_TEST(schedule.vwap_profile == "front");
  // Defaults: the core's 60 TWAP bins and no VWAP profile.
  BOOST_TEST(parse_engine_config(kValid, "/base").value().schedule.twap_bins == 60u);
}

// The bound catalog's LAB:STATIC_VWAP (bins 1/10, 1/5, 2/5, 3/10) becomes the exact
// weights 1:2:4:3 and, as the catalog's only profile, the profile `vwap` parents name. A
// configured profile with the catalog's name, or a vwap_profile naming nothing, refuses.
BOOST_AUTO_TEST_CASE(schedule_resolves_catalog_volume_profiles) {
  const auto &catalog = publisher_bundle().foundation->catalog->definitions();
  BOOST_REQUIRE(catalog.volumes.size() == 1u);
  ScheduleConfig configured;
  configured.twap_bins = 4;
  auto resolved = resolve_schedule(configured, catalog);
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(resolved), "schedule refused");
  BOOST_TEST((resolved.value().volume_profiles.at("LAB:STATIC_VWAP") ==
              std::vector<std::uint64_t>{1, 2, 4, 3}));
  BOOST_TEST(resolved.value().vwap_profile == "LAB:STATIC_VWAP");
  BOOST_TEST(resolved.value().twap_bins == 4u);
  ex::RuntimePolicyV1 policy;
  apply_schedule(policy, resolved.value());
  BOOST_TEST(policy.twap_bins == 4u);
  BOOST_TEST(policy.volume_profiles.at("LAB:STATIC_VWAP").size() == 4u);

  auto clash = configured;
  clash.volume_profiles["LAB:STATIC_VWAP"] = {1};
  BOOST_TEST(!static_cast<bool>(resolve_schedule(clash, catalog)));
  auto unknown = configured;
  unknown.vwap_profile = "static4";
  BOOST_TEST(!static_cast<bool>(resolve_schedule(unknown, catalog)));
  // An explicitly configured profile is kept and wins the default.
  auto own = configured;
  own.volume_profiles["front"] = {1, 3};
  own.vwap_profile = "front";
  BOOST_TEST(resolve_schedule(own, catalog).value().vwap_profile == "front");
  // 1/3, 1/6, 1/2 -> 2:1:3 (lcm 6, gcd 1).
  VolumeProfile thirds{
      "T",
      {Rational::make(1, 3).value(), Rational::make(1, 6).value(), Rational::make(1, 2).value()},
      Rational::make(1).value()};
  BOOST_TEST((profile_weights(thirds).value() == std::vector<std::uint64_t>{2, 1, 3}));
}

// Submission targets: an alias names the instrument in its own basis (ES: basis 27); the
// basis label LAB:SP500:NANO names basis 201 with the denominations of
// LAB:SP500_DENOMINATIONS (ES 0x1b, MES 0x1c, NES 0x1d, sorted); anything else refuses.
// The spec of a basis target allows all three and refuses a price guard.
BOOST_AUTO_TEST_CASE(submission_targets_resolve_instruments_and_bases) {
  const auto &catalog = publisher_bundle().foundation->catalog->definitions();
  const auto es = InstrumentId::parse("01000000000000001b00000000000000").value();
  const auto mes = InstrumentId::parse("01000000000000001c00000000000000").value();
  const auto nes = InstrumentId::parse("01000000000000001d00000000000000").value();
  auto named = resolve_target(catalog, "LAB:ES:DEC26");
  BOOST_REQUIRE(static_cast<bool>(named));
  BOOST_TEST((named.value().instrument == es));
  BOOST_TEST(named.value().basis.value() == 27u);
  auto nano = resolve_target(catalog, "LAB:SP500:NANO");
  BOOST_REQUIRE(static_cast<bool>(nano));
  BOOST_TEST(!nano.value().instrument.has_value());
  BOOST_TEST(nano.value().basis.value() == 201u);
  BOOST_TEST((nano.value().allowed == std::vector<InstrumentId>{es, mes, nes}));
  BOOST_TEST(nano.value().profile == "LAB:SP500_DENOMINATIONS");
  BOOST_TEST(resolve_target(catalog, "LAB:NOPE").error() == "UNKNOWN_INSTRUMENT");

  SubmitCommand command;
  command.instruction = "nano-127";
  command.quantity = "127";
  ParentInputs inputs{publisher_bundle().configuration.run,
                      {},
                      c::ClientId::generated(4, 4).value(),
                      InstrumentId{},
                      nano.value().basis,
                      0,
                      nano.value().allowed};
  auto spec = build_parent_spec(command, inputs, ScheduleConfig{});
  BOOST_REQUIRE(static_cast<bool>(spec));
  BOOST_TEST((spec.value().allowed_instruments == std::vector<InstrumentId>{es, mes, nes}));
  BOOST_TEST(spec.value().exposure_basis.value() == 201u);
  BOOST_TEST((spec.value().target.amount == Rational::make(127).value()));
  command.price_guard = "700000";
  BOOST_TEST(build_parent_spec(command, inputs, ScheduleConfig{}).error() == "INVALID_PRICE_GUARD");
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
  // Ticker: unknown selection, depth outside 1..2, both owner forms, duplicate owners.
  const std::string ticker = R"({"owner_channel": 101, "conflict_prefix": 77})";
  const auto with = [&](const std::string &row) { return edited(ticker, row); };
  refused(with(R"({"owner_channel": 101, "conflict_prefix": 77, "selection": "x"})"),
          "/tickers/0/selection");
  refused(with(R"({"owner_channel": 101, "conflict_prefix": 77, "matching_depth": 3})"),
          "/tickers/0/matching_depth");
  refused(
      with(R"({"owner_channel": 101, "conflict_prefix": 77, "owners": [{"owner_channel": 102}]})"),
      "/tickers/0");
  refused(
      with(
          R"({"conflict_prefix": 77, "owners": [{"owner_channel": 101}, {"owner_channel": 101}]})"),
      "/tickers/0");
  // Schedule: bins outside 1..60, zero weights, an empty VWAP profile name (whether a
  // name exists is checked at startup against the configured and catalog profiles).
  refused(edited(R"("tickers")", R"("schedule": {"twap_bins": 61}, "tickers")"),
          "/schedule/twap_bins");
  refused(edited(R"("tickers")", R"("schedule": {"volume_profiles": {"z": [0]}}, "tickers")"),
          "/schedule/volume_profiles/z");
  refused(edited(R"("tickers")", R"("schedule": {"vwap_profile": ""}, "tickers")"),
          "/schedule/vwap_profile");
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

namespace {
// The companion's admitted allowlist of one receiver owner (its canonical sources).
std::vector<InstrumentId> companion_allowlist(std::uint32_t owner) {
  std::vector<InstrumentId> allowlist;
  std::ifstream companion(std::filesystem::path(ATLAS_SOURCE_DIR) /
                          "scenarios/catalog-contract-v2/publisher/receiver-binding.json");
  const std::string text((std::istreambuf_iterator<char>(companion)),
                         std::istreambuf_iterator<char>());
  const auto needle = "\"channel_id\":" + std::to_string(owner) + ",\"instrument_id\":\"";
  for (auto at = text.find(needle); at != std::string::npos; at = text.find(needle, at + 1))
    allowlist.push_back(InstrumentId::parse(text.substr(at + needle.size(), 32)).value());
  return allowlist;
}

// Run identity of a plant compiled in a test (receiver catalog reference of the bundle).
TickerRunIdentity test_identity() {
  const auto &catalog = *publisher_bundle().foundation->catalog;
  return {publisher_bundle().configuration.run,
          BootId::generated(3, 3).value(),
          publisher_bundle().configuration.config,
          config_hash(),
          ProducerId(2),
          CatalogRef{publisher_bundle().configuration.run, publisher_bundle().configuration.config,
                     catalog.definitions().epoch, sha256("catalog")}};
}
} // namespace

// The committed bundle's native bindings: owner 101 publishes catalog layout channel 1
// (CL), 102 publishes 2 (equity); the CL definition channel 201 is not an owner.
BOOST_AUTO_TEST_CASE(native_layout_channels_from_bundle) {
  BOOST_TEST(native_layout_channel(publisher_bundle(), ChannelId(101)).value().value() == 1u);
  BOOST_TEST(native_layout_channel(publisher_bundle(), ChannelId(102)).value().value() == 2u);
  BOOST_TEST(!native_layout_channel(publisher_bundle(), ChannelId(201)).has_value());
}

// The real compiler accepts the basic CL plant and the demo selection over both owners
// (CL and the equity segment) at matcher depth 2 and 1, with explicit layout bindings
// against the original catalog; binding 101 to the equity layout is refused.
BOOST_AUTO_TEST_CASE(ticker_service_compiles_basic_and_demo_plants) {
  const std::vector<TickerOwnerScope> energy{
      {ChannelId(101), ChannelId(1), companion_allowlist(101)}};
  TickerConfig basic;
  basic.owners = {{101, 0, {}}};
  basic.conflict_prefix = 77;
  auto service = TickerService::create(publisher_bundle().foundation->catalog, test_identity(),
                                       basic, energy, 1);
  if (!service)
    BOOST_FAIL(service.error());
  BOOST_TEST(service.value()->serves(ChannelId(101)));
  BOOST_TEST(!service.value()->serves(ChannelId(102)));
  std::size_t direct = 0;
  for (const auto &row : service.value()->plant().universe().instruments)
    direct += row.direct_supported;
  BOOST_TEST(direct > 0u);

  const std::vector<TickerOwnerScope> wrong{
      {ChannelId(101), ChannelId(2), companion_allowlist(101)}};
  BOOST_TEST(!static_cast<bool>(TickerService::create(publisher_bundle().foundation->catalog,
                                                      test_identity(), basic, wrong, 1)));

  const std::vector<TickerOwnerScope> both{
      {ChannelId(101), ChannelId(1), companion_allowlist(101)},
      {ChannelId(102), ChannelId(2), companion_allowlist(102)}};
  TickerConfig demo;
  demo.owners = {{101, 0, {}}, {102, 0, {}}};
  demo.selection = "demo";
  demo.conflict_prefix = 77;
  for (const unsigned depth : {2u, 1u}) {
    auto plant = TickerService::create(publisher_bundle().foundation->catalog, test_identity(),
                                       demo, both, depth);
    if (!plant)
      BOOST_FAIL(plant.error());
    BOOST_TEST(plant.value()->serves(ChannelId(102)));
    BOOST_TEST(plant.value()->matching_depth() == depth);
    BOOST_TEST(plant.value()->plant().universe().owners.size() == 2u);
    // The equity targets (catalog layout channel 2) are compiled on owner 102, which
    // records layout channel 2.
    const auto &catalog = *publisher_bundle().foundation->catalog;
    std::size_t equity = 0;
    for (const auto &row : plant.value()->plant().universe().instruments)
      if (catalog.find(row.id)->layout_channel.value() == 2) {
        ++equity;
        const auto &owner = plant.value()->plant().universe().owners[row.owner_index];
        BOOST_TEST(owner.channel.value() == 102u);
        BOOST_TEST(owner.layout_channel.value() == 2u);
      }
    BOOST_TEST(equity == 3u);
  }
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
  // started -> planner decision -> result -> released.
  auto outputs = drain(worker, 4);
  BOOST_REQUIRE(outputs.size() == 4u);
  BOOST_TEST(static_cast<int>(std::get<ex::WorkerNotice>(outputs[0]).kind) ==
             static_cast<int>(ex::WorkerNoticeKind::started));
  const auto &decision = std::get<PlannerDecision>(outputs[1]);
  const auto &envelope = std::get<ex::PlanningResultEnvelopeV1>(outputs[2]);
  BOOST_TEST(decision.lease_generation == 1u);
  BOOST_TEST((decision.job == envelope.job));
  // One note per job action, and the explained choice is exactly the submitted result.
  BOOST_TEST(decision.diagnostics.actions.size() == 1u);
  BOOST_TEST(static_cast<int>(decision.diagnostics.result.status) ==
             static_cast<int>(envelope.result.status));
  BOOST_TEST(decision.diagnostics.result.selected.size() == envelope.result.selected.size());
  BOOST_TEST(envelope.lease_generation == 1u);
  BOOST_TEST(static_cast<int>(std::get<ex::WorkerNotice>(outputs[3]).kind) ==
             static_cast<int>(ex::WorkerNoticeKind::released));
  worker.stop();
}

namespace {
namespace xt = atlas::execution::test;

// A real CoreRuntime (harness doubles for finance/gateway) whose policy carries the
// engine's configured schedule settings, installed exactly as the host does.
std::unique_ptr<xt::Harness> scheduled_core(const ScheduleConfig &schedule) {
  auto h = std::make_unique<xt::Harness>();
  apply_schedule(h->policy, schedule);
  h->runtime = std::make_unique<ex::CoreRuntime>(h->binding(), h->finance, h->gateway,
                                                 h->permits.get(), nullptr, ex::RuntimeMode::live);
  return h;
}

// Submission context on the harness's identities and clock.
ParentInputs harness_inputs(const xt::Harness &h) {
  return {h.policy.run, h.at(0), h.client, h.instrument, h.basis, h.now, {}};
}

// Exact amount of a parent's live grant.
Rational live_amount(const xt::Harness &h, const ParentId &id) {
  return h.state().grants.at(*h.parent(id).live_grant)->grant.amount.amount;
}

// Fill `child` completely and publish the cut covering its fence, reconciling the wave.
void fill_wave(xt::Harness &h, const ChildId &child, std::uint64_t lots, std::uint64_t n) {
  wire::Fence fence;
  fence.fence_id = xt::make_id<c::FenceId>(0xF0, n).bytes();
  fence.watermarks.value.push_back({5, 1, 10 + n, 0, 1});
  h.report(h.order_report(child, lots, 0, 1));
  h.report(h.fill(child, n, lots, lots, 0, fence));
  h.market({h.candidate(30)}, {c::ChannelCut{ChannelId(5), xt::must(ChannelEpoch::make(1)),
                                             xt::must(PacketSeq::make(10 + n)), 0, 1}});
}

// Fire every core timer due at the harness clock.
void fire_due(xt::Harness &h) {
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, ex::Producer::timer);
}
} // namespace

// TWAP 8 lots over 4 s in 4 configured bins: cumulative entitlement [2, 4, 6, 8]. The
// first grant is 2; after its wave fills nothing more is granted inside bin 1; at bin 2 a
// new grant of 2 becomes a second child wave.
BOOST_AUTO_TEST_CASE(cli_twap_parent_releases_grants_into_waves) {
  ScheduleConfig schedule;
  schedule.twap_bins = 4;
  auto h = scheduled_core(schedule);
  h->start();
  h->market({h->candidate(30)});
  SubmitCommand command;
  command.instruction = "twap-1";
  command.quantity = "8";
  command.algorithm = c::ScheduleAlgorithm::twap;
  command.duration_ns = 4'000'000'000;
  auto spec = build_parent_spec(command, harness_inputs(*h), schedule);
  BOOST_REQUIRE(static_cast<bool>(spec));
  const auto id = h->submit(spec.value());
  BOOST_TEST(live_amount(*h, id) == xt::must(Rational::make(2)));
  const auto first = h->authorize(id, 2);
  fill_wave(*h, first, 2, 1);
  BOOST_TEST(h->parent(id).confirmed == xt::must(Rational::make(2)));
  BOOST_TEST(!h->parent(id).live_grant.has_value());
  h->now += 1'000'000'000; // bin 2
  fire_due(*h);
  BOOST_REQUIRE(h->parent(id).live_grant.has_value());
  BOOST_TEST(live_amount(*h, id) == xt::must(Rational::make(2)));
  const auto second = h->authorize(id, 2);
  fill_wave(*h, second, 2, 2);
  BOOST_TEST(h->parent(id).confirmed == xt::must(Rational::make(4)));
  BOOST_REQUIRE(h->parent(id).children.size() == 2u);
  BOOST_TEST(h->child(first).wave != h->child(second).wave);
}

// Static VWAP with the configured profile {1, 3} over 2 bins: cumulative [2, 8] of 8, so
// the first grant is 2. Without a configured profile the submission is refused.
BOOST_AUTO_TEST_CASE(cli_vwap_parent_uses_configured_profile) {
  ScheduleConfig schedule;
  schedule.volume_profiles["front"] = {1, 3};
  schedule.vwap_profile = "front";
  auto h = scheduled_core(schedule);
  h->start();
  h->market({h->candidate(30)});
  SubmitCommand command;
  command.instruction = "vwap-1";
  command.quantity = "8";
  command.algorithm = c::ScheduleAlgorithm::static_vwap;
  auto spec = build_parent_spec(command, harness_inputs(*h), schedule);
  BOOST_REQUIRE(static_cast<bool>(spec));
  BOOST_TEST(spec.value().schedule.volume_profile.value() == "front");
  const auto id = h->submit(spec.value());
  BOOST_TEST(live_amount(*h, id) == xt::must(Rational::make(2)));
  auto refused = build_parent_spec(command, harness_inputs(*h), ScheduleConfig{});
  BOOST_REQUIRE(!static_cast<bool>(refused));
  BOOST_TEST(refused.error() == "NO_VOLUME_PROFILE");
}
