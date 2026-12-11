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
//     * review T7c: catalog admission references as Pref (ES/MES/NES 7000) and the
//       reviewer's denomination counterexample (10 NES at 12.50 USD, not 1 MES at 51.00);
//       recipe and composed rows withdrawn when a SOURCE instrument is quarantined;
//       capacity/cut-only refreshes installed in place without superseding a dispatched
//       job on a real CoreRuntime, decision changes withdrawn; basis-target routing of a
//       single-member profile; matcher depth 0 refused; fail-closed CLI parsing;
//     * CLI schedules: a `twap` submission built by the engine's own translation releases
//       grants bin by bin into separate child waves on a real CoreRuntime (the execution
//       harness supplies only the finance/gateway doubles), and a `vwap` submission uses
//       the configured profile's weights (or is refused without one);
//     * T3f receiver-gap export: a real ReceiverReducer that lost a startup event exports
//       its channel-wide gap reason (and every book reports it) while staying unavailable;
//       a healthy one exports `[]` and no reason; instrument/channel scope matching;
//     * T10l: book rows carry the owner's `cause` and `withdrawal` (null exactly while no
//       record exists); the receiver I/O fault fields of `status` and run.json's
//       `receiver_seal` are exact counts plus a bounded row prefix;
//   The live receiver/gateway/simulator path is covered by the acceptance script
//   (scenarios/engine-demo/run_demo.py), never by doubles here.
#define BOOST_TEST_MODULE AtlasEngineHost
#include "../execution/harness.hpp"
#include "../market_data/native_vectors.hpp"
#include <atlas/engine/candidates.hpp>
#include <atlas/engine/commands.hpp>
#include <atlas/engine/config.hpp>
#include <atlas/engine/host.hpp>
#include <atlas/engine/planner_worker.hpp>
#include <atlas/engine/writer.hpp>
#include <atlas/planner/denomination_planner.hpp>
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

namespace {
// Instruments of the committed catalog used below.
const InstrumentId kM01 = InstrumentId::parse("01000000000000000100000000000000").value();
const InstrumentId kM02 = InstrumentId::parse("01000000000000000200000000000000").value();
const InstrumentId kM03 = InstrumentId::parse("01000000000000000300000000000000").value();
const InstrumentId kM04 = InstrumentId::parse("01000000000000000400000000000000").value();
const InstrumentId kEs = InstrumentId::parse("01000000000000001b00000000000000").value();
const InstrumentId kMes = InstrumentId::parse("01000000000000001c00000000000000").value();
const InstrumentId kNes = InstrumentId::parse("01000000000000001d00000000000000").value();

// A valid, complete source book of `instrument` at version 1, packet 10: the core gate
// refuses a dirty or unavailable source (SOURCE_UNAVAILABLE).
c::BookViewRef live_source(const InstrumentId &instrument) {
  c::BookViewRef source;
  source.instrument = instrument;
  source.lineage_epoch = 1;
  source.version = 1;
  source.cut.packet = PacketSeq::make(10).value();
  source.validity = c::Validity::valid;
  source.coverage.status = c::Coverage::complete;
  return source;
}

// A BUY view of `target` consuming one lot per bundle at `price` on each instrument of
// `uses`, with a source book per consumed instrument (version 1, packet 10). A composed
// view (depth two or more) states its chain: the outer recipe, then inner recipe 47.
c::CandidateView view_over(InstrumentId target, std::vector<InstrumentId> uses, std::int64_t price,
                           std::uint32_t recipe, std::uint32_t depth) {
  c::CandidateView v;
  v.target = target;
  v.side = Side::buy;
  v.limit = {price, target};
  v.target_quantum = ContractQty::make(1).value();
  v.maximum_bundles = BundleCount::make(5).value();
  v.delivered_progress = {Rational::make(1).value(), BasisId(1)};
  v.kind = recipe ? c::OpportunityKind::local_derived : c::OpportunityKind::direct;
  if (recipe) {
    v.recipe = RecipeId(recipe);
    v.recipe_version = 1;
  }
  v.composition_depth = depth;
  if (recipe && depth >= 2) {
    v.composed_recipes.push_back(RecipeId(recipe));
    while (v.composed_recipes.size() < depth)
      v.composed_recipes.push_back(RecipeId(47));
  }
  v.conflict = c::ConflictId::generated(0x4d, 2).value();
  v.actionability = c::Actionability::lab_native;
  for (const auto &instrument : uses) {
    c::ResourceConsumption use;
    use.key = {instrument, 1, Side::buy, {price, instrument}, 1};
    use.lots_per_bundle = ContractQty::make(1).value();
    v.consumption.push_back(use);
    v.sources.push_back(live_source(instrument));
  }
  return v;
}

// A candidate set keyed exactly as the core keys it.
std::map<ex::CandidateKey, PublishedCandidate> keyed(std::vector<c::CandidateView> views) {
  std::map<ex::CandidateKey, PublishedCandidate> next;
  for (auto &view : views)
    next[ex::candidate_key(view)] = {ParentId::generated(9, 1).value(), view, 1, {}};
  return next;
}

// Keys withdrawn and views installed by a publication.
std::pair<std::vector<ex::CandidateKey>, std::vector<c::CandidateView>>
changes(const std::vector<ex::MarketUpdate> &updates) {
  std::pair<std::vector<ex::CandidateKey>, std::vector<c::CandidateView>> out;
  for (const auto &update : updates) {
    out.first.insert(out.first.end(), update.withdrawn.begin(), update.withdrawn.end());
    out.second.insert(out.second.end(), update.candidates.begin(), update.candidates.end());
  }
  return out;
}

// Exact Money coefficient (10^-8 USD) of a rational USD amount.
std::int64_t usd(const Rational &amount) {
  const auto scaled = multiply(amount, Rational::make(100'000'000).value()).value();
  return scaled.numerator() / scaled.denominator();
}
} // namespace

// Pref is each instrument's catalog admission reference anchor: ES/MES/NES 7000, CL 70;
// an instrument outside the catalog refuses.
BOOST_AUTO_TEST_CASE(admission_references_are_catalog_anchors) {
  const auto &catalog = publisher_bundle().foundation->catalog->definitions();
  const std::vector<InstrumentId> ids{kNes, kEs, kM03, kMes};
  auto prices = admission_references(catalog, ids);
  BOOST_REQUIRE_MESSAGE(static_cast<bool>(prices), "references refused");
  BOOST_REQUIRE(prices.value().size() == 4u);
  std::map<InstrumentId, Rational> by_id;
  for (const auto &price : prices.value())
    by_id.emplace(price.instrument, price.quote_units);
  BOOST_TEST((by_id.at(kEs) == Rational::make(7000).value()));
  BOOST_TEST((by_id.at(kMes) == Rational::make(7000).value()));
  BOOST_TEST((by_id.at(kNes) == Rational::make(7000).value()));
  BOOST_TEST((by_id.at(kM03) == Rational::make(70).value()));
  BOOST_TEST((prices.value().front().instrument == kM03)); // sorted by instrument
  const std::vector<InstrumentId> unknown{InstrumentId::generated(0x7e, 1).value()};
  BOOST_TEST(!static_cast<bool>(admission_references(catalog, unknown)));
}

// Reviewer counterexample: MES ask 7010.00, NES ask 7000.50, BUY 10 nano. With the catalog
// Pref (7000) the frictions are MES 10.00 x 5 = 50.00 per bundle and NES 0.50 x 0.5 =
// 0.25, so the planner takes 10 NES (2.50 + 10 x 1.00 fee = 12.50 USD) over 1 MES (50.00 +
// 1.00 = 51.00). Pref taken from each instrument's own ask (the old convention) would make
// both price frictions zero and pick 1 MES on fees alone.
BOOST_AUTO_TEST_CASE(catalog_pref_counterexample_prefers_nes) {
  const auto &catalog = publisher_bundle().foundation->catalog->definitions();
  const std::vector<InstrumentId> ids{kMes, kNes};
  const auto prices = admission_references(catalog, ids).value();
  auto factory = denomination_planner_factory(catalog);
  BOOST_REQUIRE(static_cast<bool>(factory));
  const auto planner = factory.value()();
  const auto *denomination = dynamic_cast<const planner::DenominationPlanner *>(planner.get());
  BOOST_REQUIRE(denomination != nullptr);
  struct Leg {
    InstrumentId id;
    std::int64_t limit, progress, capacity;
    Rational ask;
  };
  const Leg legs[] = {{kMes, 701000, 10, 5, Rational::make(7010).value()},
                      {kNes, 700050, 1, 20, Rational::make(14001, 2).value()}};
  // Plan one 10-nano grant with per-bundle friction (ask - reference) x multiplier.
  const auto plan_with = [&](const std::map<InstrumentId, Rational> &reference) {
    c::PlanningJob job;
    job.id = JobId::generated(0x77, 1).value();
    job.parent = ParentId::generated(0x78, 1).value();
    job.parent_version = 1;
    job.grant.id = GrantId::generated(0x79, 1).value();
    job.grant.parent = job.parent;
    job.grant.config_version = 1;
    job.grant.state = c::GrantState::in_planning;
    job.grant.amount = {Rational::make(10).value(), BasisId(201)};
    job.grant.consumed = {Rational{}, BasisId(201)};
    job.grant.returned = {Rational{}, BasisId(201)};
    job.budget.nodes = 10000;
    for (const auto &leg : legs) {
      const auto *spec = &*std::find_if(catalog.instruments.begin(), catalog.instruments.end(),
                                        [&](const auto &row) { return row.id == leg.id; });
      const auto friction =
          multiply(subtract(leg.ask, reference.at(leg.id)).value(), spec->multiplier).value();
      c::CandidateView v;
      v.target = leg.id;
      v.side = Side::buy;
      v.limit = {leg.limit, leg.id};
      v.target_quantum = ContractQty::make(1).value();
      v.maximum_bundles = BundleCount::make(leg.capacity).value();
      v.delivered_exposure = {{Rational::make(leg.progress).value(), BasisId(201)}};
      v.delivered_progress = {Rational::make(leg.progress).value(), BasisId(201)};
      v.fee_policy = spec->admission.fee_policy;
      v.predicted_friction = {usd(friction), CurrencyId(1)};
      c::PrimitiveResourceKey key{leg.id, 1, Side::buy, {leg.limit, leg.id}, 1};
      c::ResourceConsumption use;
      use.key = key;
      use.lots_per_bundle = ContractQty::make(1).value();
      v.consumption = {use};
      v.conflict = c::ConflictId::generated(0x66, static_cast<std::uint64_t>(leg.progress)).value();
      v.kind = c::OpportunityKind::direct;
      v.actionability = c::Actionability::lab_native;
      job.actions.push_back(v);
      job.resources.push_back({key, {}, ContractQty::make(leg.capacity).value()});
    }
    std::atomic<bool> cancelled{false};
    return denomination->plan(job, cancelled);
  };
  std::map<InstrumentId, Rational> catalog_pref;
  for (const auto &price : prices)
    catalog_pref.emplace(price.instrument, price.quote_units);
  const auto chosen = plan_with(catalog_pref);
  BOOST_REQUIRE(chosen.result.selected.size() == 1u);
  BOOST_TEST(chosen.result.selected[0].action_ordinal == 1u); // NES
  BOOST_TEST(chosen.result.selected[0].bundles.value() == 10);
  BOOST_REQUIRE(chosen.alternatives.size() >= 2u);
  BOOST_TEST(chosen.alternatives[0].friction.coefficient == usd(Rational::make(25, 2).value()));
  bool mes_alternative = false;
  for (const auto &alternative : chosen.alternatives)
    if (alternative.selected.size() == 1u && alternative.selected[0].action_ordinal == 0u) {
      mes_alternative = true;
      BOOST_TEST(alternative.friction.coefficient == usd(Rational::make(51).value()));
    }
  BOOST_TEST(mes_alternative);
  // Own-ask references: both price frictions vanish and fees alone pick 1 MES.
  const auto biased = plan_with({{kMes, legs[0].ask}, {kNes, legs[1].ask}});
  BOOST_REQUIRE(biased.result.selected.size() == 1u);
  BOOST_TEST(biased.result.selected[0].action_ordinal == 0u);
}

// F1: a recipe row (M01 from M02/M03) and a composed row (M01 from M03/M04) are withdrawn
// when their SOURCE M03 is quarantined, while the direct M01 row (target M01, consuming
// only M01) stays; the recovery of the owner reinstalls both. A receiver withdrawal of a
// source instrument forgets exactly the rows that depend on it.
BOOST_AUTO_TEST_CASE(source_quarantine_withdraws_recipe_and_composed_rows) {
  CandidatePublisher publisher(23);
  const auto direct = view_over(kM01, {kM01}, 7040, 0, 0);
  const auto recipe = view_over(kM01, {kM02, kM03}, 7020, 7, 1);
  const auto composed = view_over(kM01, {kM03, kM04}, 7000, 7, 2);
  const auto all = keyed({direct, recipe, composed});
  auto first = changes(publisher.publish(all));
  BOOST_TEST(first.first.empty());
  BOOST_TEST(first.second.size() == 3u);
  const std::vector<InstrumentId> source{kM03};
  publisher.quarantine(ChannelId(101), source);
  BOOST_TEST(publisher.blocked(recipe));
  BOOST_TEST(publisher.blocked(composed));
  BOOST_TEST(!publisher.blocked(direct));
  auto gap = changes(publisher.publish(all));
  const std::set<ex::CandidateKey> withdrawn(gap.first.begin(), gap.first.end());
  BOOST_TEST(withdrawn ==
             (std::set<ex::CandidateKey>{ex::candidate_key(recipe), ex::candidate_key(composed)}));
  BOOST_TEST(gap.second.empty());
  BOOST_TEST(publisher.published().size() == 1u);
  publisher.release_owner(ChannelId(101));
  auto recovered = changes(publisher.publish(all));
  BOOST_TEST(recovered.first.empty());
  BOOST_TEST(recovered.second.size() == 2u);
  // The core dropped the rows over withdrawn M02 (receiver invalidation): only the recipe
  // row depends on it, so only it is installed again by the next publication.
  const std::vector<InstrumentId> invalidated{kM02};
  publisher.forget(invalidated);
  auto again = changes(publisher.publish(all));
  BOOST_TEST(again.first.empty());
  BOOST_REQUIRE(again.second.size() == 1u);
  BOOST_TEST((ex::candidate_key(again.second[0]) == ex::candidate_key(recipe)));
}

// F4: a source tick that changes only cuts/versions and capacity is installed in place;
// the job dispatched over the older view is not superseded on a real CoreRuntime and its
// plan passes the gate against the newer view. A limit change is decision-relevant and
// withdraws the row by key first.
BOOST_AUTO_TEST_CASE(capacity_tick_refreshes_in_place_without_superseding) {
  xt::Harness h;
  h.start();
  CandidatePublisher publisher(23);
  auto row = h.candidate(10);
  row.sources = {live_source(h.instrument)};
  for (auto &update : publisher.publish(keyed({row})))
    h.apply(update, ex::Producer::market);
  const auto parent = h.submit(h.spec(5));
  const auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  // Tick: newer source version and cut, capacity 10 -> 8; nothing a plan depends on.
  auto ticked = row;
  ticked.sources[0].version = 2;
  ticked.sources[0].cut.packet = PacketSeq::make(11).value();
  ticked.maximum_bundles = BundleCount::make(8).value();
  const auto tick = publisher.publish(keyed({ticked}));
  const auto [withdrawn, installed] = changes(tick);
  BOOST_TEST(withdrawn.empty());
  BOOST_REQUIRE(installed.size() == 1u);
  for (auto &update : tick)
    h.apply(update, ex::Producer::market);
  const auto &dispatched = *h.state().jobs.at(job->job.id);
  BOOST_TEST((dispatched.state == c::JobState::queued || dispatched.state == c::JobState::running));
  BOOST_TEST(h.plan(*job, 5).code == "AUTHORIZED");
  BOOST_TEST(h.parent(parent).children.size() == 1u);
  // A worse limit is decision-relevant: withdraw by key, then install.
  auto repriced = ticked;
  repriced.limit = {101, h.instrument};
  const auto [gone, fresh] = changes(publisher.publish(keyed({repriced})));
  BOOST_REQUIRE(gone.size() == 1u);
  BOOST_TEST((gone[0] == ex::candidate_key(row)));
  BOOST_TEST(fresh.size() == 1u);
}

// T3d: a depth-two row's composition chain (outer recipe first) is part of its key, so it
// coexists with the depth-one row of the same outer recipe on a real core. The publisher
// installs and later retracts it under exactly the key the core stored.
BOOST_AUTO_TEST_CASE(composed_chain_keys_install_and_retraction) {
  xt::Harness h;
  h.start();
  CandidatePublisher publisher(23);
  auto shallow = h.candidate(10, 101);
  shallow.kind = c::OpportunityKind::local_derived;
  shallow.recipe = RecipeId(7);
  shallow.recipe_version = 1;
  shallow.composition_depth = 1;
  auto deep = shallow;
  deep.limit = {100, h.instrument};
  deep.composition_depth = 2;
  deep.composed_recipes = {RecipeId(7), RecipeId(47)};
  const auto deep_key = ex::candidate_key(deep);
  const auto shallow_key = ex::candidate_key(shallow);
  BOOST_TEST((deep_key.composed == std::vector<std::uint32_t>{7u, 47u}));
  BOOST_TEST(shallow_key.composed.empty());
  const auto first = publisher.publish(keyed({shallow, deep}));
  const auto [none, installed] = changes(first);
  BOOST_TEST(none.empty());
  BOOST_REQUIRE(installed.size() == 2u);
  for (auto &update : first)
    h.apply(update, ex::Producer::market);
  BOOST_TEST(publisher.published().contains(deep_key));
  BOOST_TEST(h.state().candidates.contains(deep_key));
  BOOST_TEST(h.state().candidates.contains(shallow_key));
  BOOST_TEST((h.state().candidates.at(deep_key)->composed_recipes == deep.composed_recipes));
  // The composed row disappears: one withdrawal under its chained key, which the core
  // matches; the depth-one row is untouched.
  const auto drop = publisher.publish(keyed({shallow}));
  const auto [gone, fresh] = changes(drop);
  BOOST_REQUIRE(gone.size() == 1u);
  BOOST_TEST((gone[0] == deep_key));
  BOOST_TEST(fresh.empty());
  for (auto &update : drop)
    h.apply(update, ex::Producer::market);
  BOOST_TEST(!h.state().candidates.contains(deep_key));
  BOOST_TEST(h.state().candidates.contains(shallow_key));
}

// T3d: the core erases a recipe row when one of its SOURCE books (neither its target nor a
// consumed resource) is invalidated. forget() applies the core's own predicate, so the
// unchanged row is installed again: at once without a quarantine, and after the owner's
// recovery when the receiver also quarantined the source. An unrelated row never churns.
BOOST_AUTO_TEST_CASE(unchanged_row_returns_after_source_owner_recovers) {
  xt::Harness h;
  h.start();
  CandidatePublisher publisher(23);
  auto row = h.candidate(10);
  row.kind = c::OpportunityKind::local_derived;
  row.recipe = RecipeId(7);
  row.recipe_version = 1;
  row.composition_depth = 1;
  row.sources = {live_source(h.instrument2)};
  auto direct = h.candidate(10, 102);
  direct.sources = {live_source(h.instrument)};
  const auto key = ex::candidate_key(row);
  const auto rows = keyed({row, direct});
  for (auto &update : publisher.publish(rows))
    h.apply(update, ex::Producer::market);
  BOOST_REQUIRE(h.state().candidates.contains(key));
  const std::vector<InstrumentId> withdrawn{h.instrument2};
  const auto invalidate = [&] {
    h.apply(ex::MarketUpdate{{}, {}, withdrawn, {}}, ex::Producer::market);
  };
  // Invalidation only (host order: forget, then the core update).
  publisher.forget(withdrawn);
  invalidate();
  BOOST_TEST(!h.state().candidates.contains(key));
  BOOST_TEST(h.state().candidates.contains(ex::candidate_key(direct)));
  const auto back = publisher.publish(rows);
  const auto [kept, reinstalled] = changes(back);
  BOOST_TEST(kept.empty());
  BOOST_REQUIRE(reinstalled.size() == 1u);
  BOOST_TEST((ex::candidate_key(reinstalled[0]) == key));
  for (auto &update : back)
    h.apply(update, ex::Producer::market);
  BOOST_TEST(h.state().candidates.contains(key));
  // Receiver gap: quarantine, forget, invalidate. Nothing moves while the owner is
  // quarantined (the core already dropped the row); recovery installs it unchanged.
  publisher.quarantine(ChannelId(101), withdrawn);
  publisher.forget(withdrawn);
  invalidate();
  const auto [gap_out, gap_in] = changes(publisher.publish(rows));
  BOOST_TEST(gap_out.empty());
  BOOST_TEST(gap_in.empty());
  publisher.release_owner(ChannelId(101));
  const auto recovered = publisher.publish(rows);
  const auto [rec_out, rec_in] = changes(recovered);
  BOOST_TEST(rec_out.empty());
  BOOST_REQUIRE(rec_in.size() == 1u);
  BOOST_TEST((ex::candidate_key(rec_in[0]) == key));
  for (auto &update : recovered)
    h.apply(update, ex::Producer::market);
  BOOST_TEST(h.state().candidates.contains(key));
}

namespace {
// Outcome of delivering one gateway report frame to a real core, as the host exports it.
struct FrameOutcome {
  ex::CoreDecision decision;
  std::string child;                   // gateway.event `child`
  std::vector<ex::PublicEvent> events; // core events the frame caused
};

// Deliver `payload` as the next report frame exactly as EngineHost::turn does: capture
// the input identity, apply, then resolve the export child from the decision.
FrameOutcome deliver(xt::Harness &h, wire::GatewayPayload payload) {
  const auto seq = ++h.report_seq;
  ex::CoreInputBody body = h.gateway_input(seq, h.frame(seq, std::move(payload)));
  const auto before = h.state().events.empty() ? 0 : h.state().events.back().sequence;
  const auto identity = gateway_input_identity(h.state(), body);
  FrameOutcome out;
  out.decision = h.apply(std::move(body), ex::Producer::io_private);
  const std::vector<std::optional<ChildId>> resolved{
      core_input_child(h.state(), identity, out.decision)};
  out.child = resolved_child_hex(resolved);
  for (const auto &event : h.state().events)
    if (event.sequence > before)
      out.events.push_back(event);
  return out;
}

// Whether `events` hold one of `kind`, naming `child` when given.
bool caused(const std::vector<ex::PublicEvent> &events, const std::string &kind,
            std::optional<ChildId> child = std::nullopt) {
  return std::any_of(events.begin(), events.end(),
                     [&](const auto &e) { return e.kind == kind && (!child || e.child == child); });
}

// One parent on the harness instrument with a single authorized two-lot child.
std::pair<ParentId, ChildId> one_child(xt::Harness &h) {
  h.start();
  h.market({h.candidate(10, 100)});
  const auto parent = h.submit(h.spec(2));
  return {parent, h.authorize(parent, 2)};
}

// A one-channel publication fence at `packet` (channel 5, epoch 1), and its covering cut.
wire::Fence fence_at(std::uint64_t packet, std::uint64_t counter) {
  wire::Fence f;
  f.fence_id = c::FenceId::generated(0xF1, counter).value().bytes();
  f.watermarks.value.push_back({5, 1, packet, 0, 1});
  return f;
}
c::ChannelCut cut_through(std::uint64_t packet) {
  return {ChannelId(5), ChannelEpoch::make(1).value(), PacketSeq::make(packet).value(), 0, 1};
}
// A standalone PublicationFence frame for `child`.
wire::PublicationFence fence_frame(const ChildId &child, std::uint64_t packet,
                                   std::uint64_t counter) {
  wire::PublicationFence f;
  f.child_id = child.bytes();
  f.terminal_report_seq = 1;
  f.fence = fence_at(packet, counter);
  return f;
}
} // namespace

// T3e/T7e: a report naming a child the core does not know is refused (UNKNOWN_CHILD) and
// freezes the session; the freeze withdraws the undelivered child X (child.withdrawn X),
// yet the frame is exported under no child: neither the foreign payload id nor X.
BOOST_AUTO_TEST_CASE(refused_frame_exports_no_child_even_when_freeze_withdraws_one) {
  xt::Harness h;
  // A full activation lane keeps the child's activation committed (never delivered).
  h.gateway.activate_result = ex::OutboxResult::full;
  const auto [parent, undelivered] = one_child(h);
  BOOST_TEST(h.gateway.activations.empty());
  const auto foreign = ChildId::generated(0x43, 9).value();
  const auto out = deliver(h, h.order_report(foreign, 2, 0, 1));
  BOOST_TEST(static_cast<int>(out.decision.kind) == static_cast<int>(ex::DecisionKind::fault));
  BOOST_TEST(out.decision.code == "UNKNOWN_CHILD");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(caused(out.events, "child.withdrawn", undelivered));
  BOOST_TEST(out.child.empty());
  // The session is frozen now: a valid report for the known child is not applied.
  const auto after = deliver(h, h.order_report(undelivered, 2, 0, 1));
  BOOST_TEST(after.decision.code == "SESSION_FROZEN");
  BOOST_TEST(after.child.empty());
  (void)parent;
}

// T3e/T7e: the frame that closes a wave (the child's standalone fence, covered by an
// earlier public cut) is exported under that child although its own core events name
// only the wave and parent. A repeat fence after reconciliation is accepted as that
// child's benign duplicate (LATE_FENCE_DUPLICATE) and keeps the child; a fence for a
// child the core does not know is a no-op (FENCE_UNKNOWN_CHILD) under no child.
BOOST_AUTO_TEST_CASE(wave_closing_fence_exports_the_fenced_child) {
  xt::Harness h;
  const auto [parent, child] = one_child(h);
  const auto fill = deliver(h, h.fill(child, 1, 2, 2, 0));
  BOOST_TEST(static_cast<int>(fill.decision.kind) == static_cast<int>(ex::DecisionKind::committed));
  BOOST_TEST(fill.child == child.hex());
  h.market({}, {cut_through(12)});
  BOOST_TEST(!caused(fill.events, "wave.reconciled"));
  const auto closing = deliver(h, fence_frame(child, 12, 1));
  BOOST_TEST(static_cast<int>(closing.decision.kind) ==
             static_cast<int>(ex::DecisionKind::committed));
  BOOST_TEST(caused(closing.events, "wave.reconciled"));
  BOOST_TEST(std::none_of(closing.events.begin(), closing.events.end(),
                          [](const auto &e) { return e.child.has_value(); }));
  BOOST_TEST(closing.child == child.hex());
  const auto repeat = deliver(h, fence_frame(child, 12, 2));
  BOOST_TEST(static_cast<int>(repeat.decision.kind) ==
             static_cast<int>(ex::DecisionKind::duplicate));
  BOOST_TEST(repeat.decision.code == "LATE_FENCE_DUPLICATE");
  BOOST_TEST(repeat.child == child.hex());
  const auto stray = deliver(h, fence_frame(ChildId::generated(0x43, 9).value(), 12, 3));
  BOOST_TEST(static_cast<int>(stray.decision.kind) == static_cast<int>(ex::DecisionKind::noop));
  BOOST_TEST(stray.decision.code == "FENCE_UNKNOWN_CHILD");
  BOOST_TEST(stray.child.empty());
  BOOST_TEST(static_cast<int>(h.parent(parent).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::terminal));
}

// T3e: several resolved children (or none) export no child; one exports its id.
BOOST_AUTO_TEST_CASE(resolved_child_hex_requires_a_single_child) {
  const auto a = ChildId::generated(0x43, 1).value();
  const auto b = ChildId::generated(0x43, 2).value();
  const std::vector<std::optional<ChildId>> one{std::nullopt, a, a};
  const std::vector<std::optional<ChildId>> two{a, b};
  const std::vector<std::optional<ChildId>> none{std::nullopt};
  BOOST_TEST(resolved_child_hex(one) == a.hex());
  BOOST_TEST(resolved_child_hex(two).empty());
  BOOST_TEST(resolved_child_hex(none).empty());
}

// F10/F8: a single named target in a basis other than its own (single-member profile) is
// a basis target; in its own basis it is not; several allowed instruments always are. A
// recipe selection against matcher depth 0 refuses; equity_direct is recipe-free.
BOOST_AUTO_TEST_CASE(basis_routing_and_depth_zero_refusal) {
  const std::vector<TickerOwnerScope> both{
      {ChannelId(101), ChannelId(1), companion_allowlist(101)},
      {ChannelId(102), ChannelId(2), companion_allowlist(102)}};
  TickerConfig demo;
  demo.owners = {{101, 0, {}}, {102, 0, {}}};
  demo.selection = "demo";
  demo.conflict_prefix = 77;
  auto service =
      TickerService::create(publisher_bundle().foundation->catalog, test_identity(), demo, both, 1);
  BOOST_REQUIRE(static_cast<bool>(service));
  std::vector<TickerService *> plants{service.value().get()};
  c::ParentSpec spec;
  spec.allowed_instruments = {kNes};
  spec.exposure_basis = BasisId(201);
  BOOST_TEST(is_basis_target(plants, spec));
  spec.exposure_basis = BasisId(29); // NES's own basis
  BOOST_TEST(!is_basis_target(plants, spec));
  spec.allowed_instruments = {kEs, kMes};
  BOOST_TEST(is_basis_target(plants, spec));
  // The Pref table covers every compiled instrument.
  BOOST_TEST(static_cast<bool>(admission_references(
      publisher_bundle().foundation->catalog->definitions(), compiled_instruments(plants))));

  const auto &catalog = *publisher_bundle().foundation->catalog;
  BOOST_TEST(!static_cast<bool>(support_selection("demo", catalog, 0)));
  BOOST_TEST(!static_cast<bool>(support_selection("basic_cl", catalog, 0)));
  BOOST_TEST(static_cast<bool>(support_selection("equity_direct", catalog, 0)));
}

// F6: CLI arguments are parsed fail closed.
BOOST_AUTO_TEST_CASE(cli_parsing_fails_closed) {
  const auto submit = [](const std::string &line) { return parse_submit(command_words(line)); };
  auto ok = submit("ft-1 BUY LAB:CL:M03 1 immediate 4 7000");
  BOOST_REQUIRE(static_cast<bool>(ok));
  BOOST_TEST(ok.value().duration_ns == 4'000'000'000);
  BOOST_TEST(ok.value().deadline_ns == 60'000'000'000);
  BOOST_TEST(ok.value().price_guard.value() == "7000");
  BOOST_TEST(static_cast<int>(submit("t BUY X 10 twap 8").value().algorithm) ==
             static_cast<int>(c::ScheduleAlgorithm::twap));
  BOOST_TEST(submit("t BUY X 10 twapp 8").error() == "INVALID_ALGORITHM");
  BOOST_TEST(submit("t BUY X 10 twap 8s").error() == "INVALID_DURATION");
  BOOST_TEST(submit("t BUY X 10 twap 0").error() == "INVALID_DURATION");
  BOOST_TEST(submit("t BUY X 10 twap nan").error() == "INVALID_DURATION");
  BOOST_TEST(submit("t BUY X 10 immediate 4 7000 extra").error() == "ARGUMENTS");
  BOOST_TEST(submit("t BUY X").error() == "ARGUMENTS");
  BOOST_TEST(submit("t buy X 1").error() == "INVALID_SIDE");
  BOOST_TEST(parse_seconds("90").value() == 90.0);
  BOOST_TEST(!parse_seconds("90x").has_value());
  BOOST_TEST(!parse_seconds("-1").has_value());
  BOOST_TEST(!parse_seconds("").has_value());
  BOOST_TEST(!parse_seconds("inf").has_value());
  // An unparseable guard reaches the spec builder, which refuses it.
  auto guarded = submit("g BUY X 1 immediate 4 69.99").value();
  ParentInputs inputs{publisher_bundle().configuration.run,
                      {},
                      c::ClientId::generated(4, 4).value(),
                      kM03,
                      BasisId(3),
                      0,
                      {}};
  BOOST_TEST(build_parent_spec(guarded, inputs, ScheduleConfig{}).error() == "INVALID_PRICE_GUARD");
}

namespace {
namespace md = atlas::market_data;
namespace mv = atlas::market_data::vectors;

// A real receiver reducer over the publisher's energy owner (incremental 101, definition
// 201, snapshot 301; CL M01..M03), started FROM_PACKET_ONE with no verified definition,
// so the test drives the receiver's own gap rules rather than a stated gap. Socket-free:
// datagram bytes come from the receiver tests' independent literal encoder and clock
// stamps from a deterministic counter.
struct GapReceiver {
  static constexpr std::uint32_t kIncremental = 101, kDefinitions = 201, kSnapshots = 301;
  std::shared_ptr<const md::NativeReferenceResolver> resolver;
  std::unique_ptr<md::BookStore> store;
  std::unique_ptr<md::ReceiverReducer> reducer;
  std::uint64_t ordinal = 0;
  std::int64_t now_ns = 1'000'000;

  // Build the owner; `successors` bounds the startup buffer (and recovery successors).
  explicit GapReceiver(std::uint32_t successors) {
    const auto catalog = publisher_bundle().foundation->catalog;
    std::vector<InstrumentId> allowlist{kM01, kM02, kM03};
    std::sort(allowlist.begin(), allowlist.end());
    md::NativeReferenceResolver::OwnerBinding owner;
    owner.incremental = ChannelId(kIncremental);
    owner.segment = SegmentId(1);
    owner.allowlist = allowlist;
    owner.explicit_depth = 10;
    auto created = md::NativeReferenceResolver::create(catalog, CatalogRef{}, {owner}, {});
    BOOST_REQUIRE(static_cast<bool>(created));
    resolver = created.value();
    md::BookStore::Settings settings;
    settings.run = RunId::generated(9, 1).value();
    settings.channel = ChannelId(kIncremental);
    settings.epoch = ChannelEpoch::make(1).value();
    std::vector<md::BookStore::InstrumentAdmission> admissions;
    for (const auto &instrument : allowlist) {
      md::BookStore::InstrumentAdmission admission;
      admission.instrument = instrument;
      admission.definition_version = resolver->catalog().find(instrument)->definition_version;
      admission.explicit_depth = 10;
      admission.implied_depth =
          resolver->expected_implied_depth(instrument).value_or(std::uint16_t{0});
      admissions.push_back(admission);
    }
    auto built = md::BookStore::create(settings, admissions);
    BOOST_REQUIRE(static_cast<bool>(built));
    store = std::move(built.value());
    md::ReceiverReducer::OwnerStreams streams;
    streams.incremental = ChannelId(kIncremental);
    streams.definition = ChannelId(kDefinitions);
    streams.snapshot = ChannelId(kSnapshots);
    streams.epoch = ChannelEpoch::make(1).value();
    streams.definition_interval_ns = 1'000'000'000;
    streams.snapshot_interval_ns = 1'000'000'000;
    md::ReceiverReducer::Limits limits;
    limits.successor_packets = successors;
    auto made = md::ReceiverReducer::create(resolver, *store, streams, limits,
                                            md::ReceiverReducer::StartupPolicy::from_packet_one,
                                            settings.run, 4);
    BOOST_REQUIRE(static_cast<bool>(made));
    reducer = std::move(made.value());
  }

  // A deterministic local-monotonic stamp, advancing the counter.
  c::ClockStamp stamp() {
    c::ClockStamp value;
    value.clock_id = 3;
    value.epoch = ClockEpoch::make(1).value();
    value.domain = c::ClockDomain::local_monotonic;
    value.value_ns = now_ns;
    now_ns += 1000;
    return value;
  }

  // Verify every allowlisted definition and report a complete definition loop, as the
  // definition feed would.
  md::ReducerOutput definitions_complete() {
    for (const auto &instrument : *resolver->allowlist(ChannelId(kIncremental))) {
      md::VerifiedDefinition definition;
      definition.instrument = instrument;
      definition.definition_version = resolver->catalog().find(instrument)->definition_version;
      definition.effective_policy = *resolver->effective_policy(instrument);
      definition.explicit_depth = 10;
      BOOST_REQUIRE(static_cast<bool>(reducer->record_definition(definition)));
    }
    md::ReducerOutput output;
    reducer->loop_completed(ChannelId(kDefinitions), stamp(), output);
    return output;
  }

  // Deliver one incremental packet carrying a single new book level on path A.
  md::ReducerOutput book(std::uint32_t packet, std::int32_t wire, std::uint32_t report,
                         std::int64_t coefficient, char side) {
    const std::vector<mv::BookRow> rows{
        {coefficient * 1'000'000'000LL, 4, wire, report, {}, 1, 0, side}};
    md::DatagramInput input;
    input.observation = c::ObservationId::generated(7, ++ordinal).value();
    input.raw_span = CommandId::generated(8, ordinal).value();
    input.receive_ordinal = ordinal;
    input.channel = ChannelId(kIncremental);
    input.epoch = ChannelEpoch::make(1).value();
    input.path = c::ObservationPath::a;
    input.socket_generation = 1;
    input.payload = mv::datagram(packet, 50, {mv::message(11, 46, mv::book_body(100, 0x84, rows))});
    input.applied_at = stamp();
    return reducer->apply(input);
  }
};
} // namespace

// T3f: a healthy receiver exports `unrecovered_gaps: []` and no per-book reason; a
// receiver that lost a material startup event (buffer bound exceeded before definitions
// arrived) exports the channel-wide gap with its packet and reason, every book of the
// owner reports that reason, and the owner stays unavailable even after the definitions
// complete: the export is observability only.
BOOST_AUTO_TEST_CASE(receiver_gap_reason_is_exported_and_absent_when_healthy) {
  GapReceiver healthy(8);
  BOOST_REQUIRE(healthy.definitions_complete().faults.empty());
  const auto committed = healthy.book(1, 1, 1, 6999, '0');
  BOOST_REQUIRE_EQUAL(committed.commits.size(), 1u);
  BOOST_TEST(healthy.store->available());
  BOOST_TEST(unrecovered_gaps_json(healthy.reducer->unrecovered_gaps()) == nlohmann::json::array());
  BOOST_TEST(!unrecovered_gap_reason(healthy.reducer->unrecovered_gaps(), kM01).has_value());
  BOOST_TEST(!unrecovered_gap_reason(healthy.reducer->unrecovered_gaps(), kM03).has_value());

  GapReceiver gapped(2);
  BOOST_TEST(gapped.book(1, 3, 1, 7000, '1').invalidations.empty());
  BOOST_TEST(gapped.book(2, 1, 1, 6999, '0').invalidations.empty());
  // Packet 3 exceeds the two-packet startup buffer: packet 1's M03 ask is lost.
  const auto overflow = gapped.book(3, 1, 2, 6998, '0');
  BOOST_TEST(overflow.commits.empty());
  const auto exported = unrecovered_gaps_json(gapped.reducer->unrecovered_gaps());
  const auto expected = nlohmann::json::parse(
      R"([{"instrument": null, "packet": 1, "reason": "DEFINITION_STARTUP_BOUND"}])");
  BOOST_TEST(exported == expected, exported.dump());
  BOOST_TEST(unrecovered_gap_reason(gapped.reducer->unrecovered_gaps(), kM03).value_or("") ==
             "DEFINITION_STARTUP_BOUND");
  BOOST_TEST(unrecovered_gap_reason(gapped.reducer->unrecovered_gaps(), kM01).value_or("") ==
             "DEFINITION_STARTUP_BOUND");
  BOOST_TEST(!gapped.store->available());
  // Definitions now complete, yet the lost event keeps the owner unavailable and the gap
  // (and its exported reason) in place until a covering recovery installs.
  (void)gapped.definitions_complete();
  BOOST_TEST(!gapped.store->available());
  BOOST_TEST(unrecovered_gaps_json(gapped.reducer->unrecovered_gaps()) == expected);
}

// T3f: an instrument's own gap names its book; a channel-wide gap names every book; a gap
// on another instrument names none. The first matching gap in discard order wins, and
// the export keeps discard order with null for the channel scope.
BOOST_AUTO_TEST_CASE(receiver_gap_reason_matches_instrument_or_channel_scope) {
  const std::vector<UnrecoveredGap> scoped{{kM03, 12, "REPORT_ZERO"}};
  BOOST_TEST(unrecovered_gap_reason(scoped, kM03).value_or("") == "REPORT_ZERO");
  BOOST_TEST(!unrecovered_gap_reason(scoped, kM01).has_value());
  const std::vector<UnrecoveredGap> both{{kM03, 12, "REPORT_ZERO"},
                                         {std::nullopt, 14, "DEFINITION_MISSING"}};
  BOOST_TEST(unrecovered_gap_reason(both, kM03).value_or("") == "REPORT_ZERO");
  BOOST_TEST(unrecovered_gap_reason(both, kM01).value_or("") == "DEFINITION_MISSING");
  const auto exported = unrecovered_gaps_json(both);
  BOOST_REQUIRE_EQUAL(exported.size(), 2u);
  BOOST_TEST(exported[0]["instrument"].get<std::string>() == kM03.hex());
  BOOST_TEST(exported[0]["packet"].get<std::uint32_t>() == 12u);
  BOOST_TEST(exported[0]["reason"].get<std::string>() == "REPORT_ZERO");
  BOOST_TEST(exported[1]["instrument"].is_null());
  BOOST_TEST(exported[1]["reason"].get<std::string>() == "DEFINITION_MISSING");
}

namespace {
// One owner as EngineHost::on_market tracks it: every receiver output goes through
// update_owner_unavailability (the function on_market calls) into a per-owner map, with
// the owner's gate read by owner_gate_holds, and the `markets` row is rendered by the
// same function EngineHost::gates() uses. Several owners may share one map, as in the
// host. Armed receiver timers are kept so a test can fire them as the reactor would.
struct TrackedOwner {
  GapReceiver receiver;
  std::map<ChannelId, OwnerUnavailability> &records;
  std::uint32_t id;
  std::int64_t last_applied_ns = 0;
  std::vector<md::TimerCommand> timers;

  TrackedOwner(std::map<ChannelId, OwnerUnavailability> &shared, std::uint32_t owner,
               std::uint32_t successors = 8)
      : receiver(successors), records(shared), id(owner) {}

  // Fold one receiver output into the map, as on_market does after the receiver applied
  // it. By default the input just applied was stamped `now_ns - 1000` (stamp() advances
  // the counter by 1000 after use); a fired timer passes its own firing time.
  const md::ReducerOutput &track(const md::ReducerOutput &output,
                                 std::optional<std::int64_t> applied_ns = std::nullopt) {
    last_applied_ns = applied_ns.value_or(receiver.now_ns - 1000);
    for (const auto &timer : output.timers)
      if (timer.arm)
        timers.push_back(timer);
    update_owner_unavailability(records, ChannelId(id), output.invalidations, last_applied_ns,
                                owner_gate_holds(receiver.store.get()));
    return output;
  }
  // Fire the most recently armed timer of `kind` at its deadline (or now, if later), as
  // the receiver reactor would, and track the result.
  md::ReducerOutput fire(md::TimerKind kind) {
    const auto armed = std::find_if(timers.rbegin(), timers.rend(),
                                    [&](const md::TimerCommand &t) { return t.kind == kind; });
    BOOST_REQUIRE(armed != timers.rend());
    md::TimerFired fired;
    fired.timer = armed->timer;
    fired.kind = armed->kind;
    fired.channel = armed->channel;
    fired.epoch = armed->epoch;
    fired.processing_generation = armed->processing_generation;
    fired.attempt = armed->attempt;
    fired.scheduled = armed->deadline;
    fired.fired = armed->deadline;
    fired.fired.value_ns = std::max(armed->deadline.value_ns, receiver.now_ns);
    // Later stamps follow the firing.
    receiver.now_ns = fired.fired.value_ns + 1000;
    auto output = receiver.reducer->apply(fired);
    (void)track(output, fired.fired.value_ns);
    return output;
  }
  // This owner's record in the shared map, if any.
  std::optional<OwnerUnavailability> record() const {
    const auto found = records.find(ChannelId(id));
    return found == records.end() ? std::nullopt : std::optional(found->second);
  }
  // This owner's readiness `markets` row.
  nlohmann::json row() const {
    return market_gate_row(ChannelId(id), receiver.store.get(), receiver.reducer.get(), record());
  }
  // This owner's gate input, read as EngineHost::gate_inputs reads it.
  GateInputs::Owner gate() const { return {ChannelId(id), owner_gate_holds(receiver.store.get())}; }
};

// The expected export form of one withdrawal.
nlohmann::json withdrawal_json(const std::string &reason, std::int64_t applied_ns,
                               const std::string &state) {
  return {{"reason", reason},
          {"applied_ns", applied_ns},
          {"clock", "LOCAL_MONOTONIC"},
          {"synchronization_state", state}};
}
} // namespace

// T10f: every synchronization state has its stable export name, and a value outside the
// enumeration is UNKNOWN rather than a real state's name. Severity ranks FAILED highest.
BOOST_AUTO_TEST_CASE(synchronization_state_names_are_stable) {
  using S = c::SynchronizationState;
  BOOST_TEST(std::string(synchronization_state_name(S::unsynchronized)) == "UNSYNCHRONIZED");
  BOOST_TEST(std::string(synchronization_state_name(S::live)) == "LIVE");
  BOOST_TEST(std::string(synchronization_state_name(S::gap_detected)) == "GAP_DETECTED");
  BOOST_TEST(std::string(synchronization_state_name(S::snapshot_pending)) == "SNAPSHOT_PENDING");
  BOOST_TEST(std::string(synchronization_state_name(S::applying_successors)) ==
             "APPLYING_SUCCESSORS");
  BOOST_TEST(std::string(synchronization_state_name(S::failed)) == "FAILED");
  BOOST_TEST(std::string(synchronization_state_name(static_cast<S>(0))) == "UNKNOWN");
  BOOST_TEST(std::string(synchronization_state_name(static_cast<S>(7))) == "UNKNOWN");
  const std::vector<S> ascending{S::live,         S::applying_successors, S::snapshot_pending,
                                 S::gap_detected, S::unsynchronized,      S::failed};
  for (std::size_t i = 1; i < ascending.size(); ++i)
    BOOST_TEST(synchronization_severity(ascending[i - 1]) < synchronization_severity(ascending[i]));
  BOOST_TEST(synchronization_severity(static_cast<S>(7)) > synchronization_severity(S::failed));
}

// T10f: a healthy owner reports LIVE with `withdrawal`/`cause` null. An incremental hole
// after it committed withdraws it with reason GAP_DETECTED at that input's applied time
// while `unrecovered_gaps` stays empty (nothing was discarded); the repair restores it,
// which clears the record (and the map entry) again.
BOOST_AUTO_TEST_CASE(owner_withdrawal_reports_gap_and_clears_on_repair) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner owner(records, 101);
  BOOST_REQUIRE(owner.track(owner.receiver.definitions_complete()).faults.empty());
  // Never available yet and nothing withdrawn: no reason to report, no map entry.
  BOOST_TEST(!owner.receiver.store->available());
  BOOST_TEST(owner.row()["withdrawal"].is_null());
  BOOST_TEST(records.empty());
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  auto row = owner.row();
  BOOST_TEST(row["available"].get<bool>());
  BOOST_TEST(row["synchronization_state"].get<std::string>() == "LIVE");
  BOOST_TEST(row["synchronization"].get<int>() == static_cast<int>(c::SynchronizationState::live));
  BOOST_TEST(row["withdrawal"].is_null());
  BOOST_TEST(row["cause"].is_null());
  BOOST_TEST(row["worst_synchronization_state"].is_null());
  BOOST_TEST(row["unrecovered_gaps"] == nlohmann::json::array());

  // Packet 3 before packet 2: a hole, so availability is withdrawn now.
  const auto hole = owner.track(owner.receiver.book(3, 1, 3, 6992, '0'));
  BOOST_REQUIRE_EQUAL(hole.invalidations.size(), 1u);
  const auto expected = withdrawal_json("GAP_DETECTED", owner.last_applied_ns, "GAP_DETECTED");
  row = owner.row();
  BOOST_TEST(!row["available"].get<bool>());
  BOOST_TEST(row["synchronization_state"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(row["unrecovered_gaps"] == nlohmann::json::array());
  BOOST_TEST(row["withdrawal"] == expected, row["withdrawal"].dump());
  BOOST_TEST(row["cause"] == expected, row["cause"].dump());
  BOOST_TEST(row["worst_synchronization_state"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(records.size() == 1u);

  // Packet 2 closes the hole: packets 2 and 3 commit (each a new, higher best bid) and the
  // owner is LIVE again; the record and its map entry are gone.
  const auto repair = owner.track(owner.receiver.book(2, 1, 2, 6991, '0'));
  BOOST_TEST(repair.invalidations.empty());
  BOOST_TEST(repair.commits.size() == 2u);
  row = owner.row();
  BOOST_TEST(row["available"].get<bool>());
  BOOST_TEST(row["synchronization_state"].get<std::string>() == "LIVE");
  BOOST_TEST(row["withdrawal"].is_null());
  BOOST_TEST(row["cause"].is_null());
  BOOST_TEST(row["worst_synchronization_state"].is_null());
  BOOST_TEST(records.empty());
}

// T10j: the root cause survives re-records with other reasons. A hole (GAP_DETECTED),
// then recovery exhaustion (RECOVERY_EXHAUSTED, FAILED, `unrecovered_gaps` still []),
// then the receiver's own A/B repair deadline firing on the still-open hole
// (UNREPAIRED_GAP, recorded with the owner held at FAILED since T9f: FAILED is sticky and
// only an explicit restart, not implemented, would leave it), then the definition stream's
// freshness deadline (AUX_FRESHNESS re-record while down): `withdrawal` follows the latest each
// time, `cause` stays the first withdrawal since the owner was available, and
// `worst_synchronization_state` stays FAILED.
BOOST_AUTO_TEST_CASE(owner_cause_and_worst_state_survive_rerecords) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner owner(records, 101);
  (void)owner.track(owner.receiver.definitions_complete());
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(),
                      1u);
  const auto cause = withdrawal_json("GAP_DETECTED", owner.last_applied_ns, "GAP_DETECTED");

  md::ReducerOutput failed;
  owner.receiver.reducer->fail_recovery("RECOVERY_EXHAUSTED", owner.receiver.stamp(), failed);
  BOOST_REQUIRE_EQUAL(owner.track(failed).invalidations.size(), 1u);
  auto row = owner.row();
  BOOST_TEST(!row["available"].get<bool>());
  BOOST_TEST(row["synchronization_state"].get<std::string>() == "FAILED");
  BOOST_TEST(row["unrecovered_gaps"] == nlohmann::json::array());
  BOOST_TEST(row["withdrawal"] ==
                 withdrawal_json("RECOVERY_EXHAUSTED", owner.last_applied_ns, "FAILED"),
             row["withdrawal"].dump());
  BOOST_TEST(row["cause"] == cause, row["cause"].dump());
  BOOST_TEST(row["worst_synchronization_state"].get<std::string>() == "FAILED");

  // The repair deadline of the hole fires: new evidence is recorded with its own reason,
  // but the owner stays FAILED (T9f; receiver spec §7.3/§8.5).
  const auto evidence = owner.fire(md::TimerKind::ab_repair);
  BOOST_REQUIRE_EQUAL(evidence.invalidations.size(), 1u);
  BOOST_TEST(evidence.invalidations[0].reason == "UNREPAIRED_GAP");
  row = owner.row();
  BOOST_TEST(row["synchronization_state"].get<std::string>() == "FAILED");
  BOOST_TEST(row["withdrawal"] ==
                 withdrawal_json("UNREPAIRED_GAP", owner.last_applied_ns, "FAILED"),
             row["withdrawal"].dump());
  BOOST_TEST(row["cause"] == cause, row["cause"].dump());
  BOOST_TEST(row["worst_synchronization_state"].get<std::string>() == "FAILED");

  // The definition loop's freshness deadline passes while the owner is down: a
  // different-reason re-record, which still names neither the cause nor the worst state.
  const auto stale = owner.fire(md::TimerKind::auxiliary_freshness);
  BOOST_REQUIRE_EQUAL(stale.invalidations.size(), 1u);
  row = owner.row();
  BOOST_TEST(row["withdrawal"]["reason"].get<std::string>() == "AUX_FRESHNESS");
  BOOST_TEST(row["withdrawal"]["applied_ns"].get<std::int64_t>() == owner.last_applied_ns);
  BOOST_TEST(row["cause"] == cause, row["cause"].dump());
  BOOST_TEST(row["worst_synchronization_state"].get<std::string>() == "FAILED");
  BOOST_TEST(!owner.receiver.store->available());
}

// T10j: the map on_market keeps, over two owners sharing it: a withdrawal adds only that
// owner's entry, an application that withdraws nothing keeps it, a restoration erases
// only that owner's entry.
BOOST_AUTO_TEST_CASE(owner_unavailability_map_update_and_erase) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner a(records, 101), b(records, 102);
  (void)a.track(a.receiver.definitions_complete());
  (void)b.track(b.receiver.definitions_complete());
  BOOST_REQUIRE_EQUAL(a.track(a.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(b.track(b.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_TEST(records.empty());
  BOOST_REQUIRE_EQUAL(a.track(a.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(), 1u);
  BOOST_REQUIRE_EQUAL(b.track(b.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(), 1u);
  BOOST_TEST(records.size() == 2u);
  const auto b_withdrawn_at = b.last_applied_ns;
  // A no-withdrawal input on a down owner (a complete definition loop) keeps its entry.
  md::ReducerOutput loop;
  b.receiver.reducer->loop_completed(ChannelId(GapReceiver::kDefinitions), b.receiver.stamp(),
                                     loop);
  BOOST_TEST(b.track(loop).invalidations.empty());
  BOOST_REQUIRE(b.record().has_value());
  BOOST_TEST(b.record()->latest.applied_ns == b_withdrawn_at);
  // Owner 101 repairs: only its entry goes.
  BOOST_REQUIRE_EQUAL(a.track(a.receiver.book(2, 1, 2, 6991, '0')).commits.size(), 2u);
  BOOST_TEST(records.size() == 1u);
  BOOST_TEST(!a.record().has_value());
  BOOST_TEST(b.record().has_value());
  BOOST_TEST(b.record()->cause.reason == "GAP_DETECTED");
}

// T10j: the fold rule. Within one application the first change of an owner with no
// record is the cause and the last is the latest; later applications with other
// reasons replace only the latest; worst keeps the most severe state; availability after
// the application clears everything; no change keeps the record.
BOOST_AUTO_TEST_CASE(owner_unavailability_rule_and_absent_owner_row) {
  const auto change = [](c::SynchronizationState state, std::string reason) {
    md::AvailabilityChange value;
    value.synchronization = state;
    value.reason = std::move(reason);
    return value;
  };
  using S = c::SynchronizationState;
  const std::vector<md::AvailabilityChange> both{change(S::gap_detected, "GAP_DETECTED"),
                                                 change(S::failed, "RECOVERY_EXHAUSTED")};
  auto record = next_owner_unavailability(std::nullopt, both, 50, false);
  BOOST_REQUIRE(record.has_value());
  BOOST_TEST(record->cause.reason == "GAP_DETECTED");
  BOOST_TEST(record->latest.reason == "RECOVERY_EXHAUSTED");
  BOOST_TEST(record->cause.applied_ns == 50);
  BOOST_TEST(static_cast<int>(record->worst) == static_cast<int>(S::failed));
  // A later, less severe state (the receiver no longer produces one after FAILED since T9f,
  // but the rule must not depend on that) updates `latest` and never lowers `worst`.
  const std::vector<md::AvailabilityChange> regress{change(S::gap_detected, "UNREPAIRED_GAP")};
  record = next_owner_unavailability(record, regress, 70, false);
  BOOST_TEST(record->latest.reason == "UNREPAIRED_GAP");
  BOOST_TEST(record->latest.applied_ns == 70);
  BOOST_TEST(record->cause.reason == "GAP_DETECTED");
  BOOST_TEST(static_cast<int>(record->worst) == static_cast<int>(S::failed));
  const auto kept = next_owner_unavailability(record, {}, 90, false);
  BOOST_REQUIRE(kept.has_value());
  BOOST_TEST(kept->latest.applied_ns == 70);
  BOOST_TEST(!next_owner_unavailability(record, both, 90, true).has_value());
  BOOST_TEST(!next_owner_unavailability(std::nullopt, {}, 90, false).has_value());

  const auto absent = market_gate_row(ChannelId(7), nullptr, nullptr, std::nullopt);
  BOOST_TEST(absent["owner"].get<std::uint32_t>() == 7u);
  BOOST_TEST(!absent["available"].get<bool>());
  BOOST_TEST(absent["synchronization"].get<int>() == 0);
  BOOST_TEST(absent["synchronization_state"].get<std::string>() == "NONE");
  BOOST_TEST(absent["cut"].is_null());
  BOOST_TEST(absent["unrecovered_gaps"] == nlohmann::json::array());
  BOOST_TEST(absent["withdrawal"].is_null());
  BOOST_TEST(absent["cause"].is_null());
  BOOST_TEST(absent["worst_synchronization_state"].is_null());
  const auto with = market_gate_row(ChannelId(7), nullptr, nullptr, record);
  BOOST_TEST(with["withdrawal"]["reason"].get<std::string>() == "UNREPAIRED_GAP");
  BOOST_TEST(with["cause"]["reason"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(with["cause"]["clock"].get<std::string>() == "LOCAL_MONOTONIC");
  BOOST_TEST(with["worst_synchronization_state"].get<std::string>() == "FAILED");
}

// T10j: failed_gates names every failing gate in its fixed order, startup readiness
// ignores only the lifecycle, and live readiness needs RUNNING reached and nothing
// failing. The owner gates come from real receivers through owner_gate_holds.
BOOST_AUTO_TEST_CASE(failed_gates_name_every_broken_gate) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner a(records, 101), b(records, 102);
  (void)a.track(a.receiver.definitions_complete());
  (void)b.track(b.receiver.definitions_complete());
  BOOST_REQUIRE_EQUAL(a.track(a.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  const auto healthy = [](std::size_t slot) {
    GateInputs::Session session;
    session.slot = slot;
    session.known = session.core_ready = session.gateway_ready_new = true;
    return session;
  };
  GateInputs inputs;
  inputs.owners = {a.gate(), b.gate()};
  inputs.plants_published = {true};
  inputs.sessions = {healthy(0), healthy(1)};
  inputs.lifecycle = ex::RunLifecycle::synchronizing;
  using Names = std::vector<std::string>;
  BOOST_TEST((failed_gates(inputs) == Names{"owner:102", "lifecycle"}));
  BOOST_TEST(failed_required_owners(inputs) == nlohmann::json::array({102}));
  BOOST_TEST(!startup_gates_hold(inputs));
  BOOST_REQUIRE_EQUAL(b.track(b.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  inputs.owners = {a.gate(), b.gate()};
  BOOST_TEST((failed_gates(inputs) == Names{"lifecycle"}));
  BOOST_TEST(startup_gates_hold(inputs));
  BOOST_TEST(!live_trading_ready(false, inputs));
  inputs.lifecycle = ex::RunLifecycle::running;
  BOOST_TEST(failed_gates(inputs).empty());
  BOOST_TEST(live_trading_ready(true, inputs));
  BOOST_TEST(!live_trading_ready(false, inputs));
  for (const auto after : {ex::RunLifecycle::stopping, ex::RunLifecycle::draining,
                           ex::RunLifecycle::sealed, ex::RunLifecycle::failed}) {
    auto stopped = inputs;
    stopped.lifecycle = after;
    BOOST_TEST((failed_gates(stopped) == Names{"lifecycle"}));
    BOOST_TEST(!live_trading_ready(true, stopped));
  }
  // Every other gate part, at once, in the fixed order.
  auto broken = inputs;
  broken.plants_published = {true, false};
  broken.sessions[0].frozen = true;
  broken.sessions[0].gap = true;
  broken.sessions[1].core_ready = false;
  broken.sessions[1].gateway_ready_new = false;
  broken.sessions.push_back(GateInputs::Session{2, false, false, false, false, true});
  broken.account_fenced = true;
  broken.journal_ok = false;
  broken.export_ok = false;
  BOOST_TEST((failed_gates(broken) == Names{"plant:1", "session:0:frozen", "session:0:gap",
                                            "session:1:not_ready", "session:1:gateway",
                                            "session:2:missing", "account:fenced", "writer:journal",
                                            "writer:events"}));
  BOOST_TEST(!startup_gates_hold(broken));
  BOOST_TEST(!live_trading_ready(true, broken));
  BOOST_TEST(failed_required_owners(broken) == nlohmann::json::array());
  // A frozen session alone breaks readiness with no failed owner.
  auto frozen = inputs;
  frozen.sessions[1].frozen = true;
  BOOST_TEST((failed_gates(frozen) == Names{"session:1:frozen"}));
  BOOST_TEST(!live_trading_ready(true, frozen));
  // T10r: a fenced account alone breaks live readiness (every submission would be
  // refused ACCOUNT_FENCED) and, before RUNNING, the startup rule too.
  auto fenced = inputs;
  fenced.account_fenced = true;
  BOOST_TEST((failed_gates(fenced) == Names{"account:fenced"}));
  BOOST_TEST(!live_trading_ready(true, fenced));
  BOOST_TEST(failed_required_owners(fenced) == nlohmann::json::array());
  fenced.lifecycle = ex::RunLifecycle::synchronizing;
  BOOST_TEST((failed_gates(fenced) == Names{"account:fenced", "lifecycle"}));
  BOOST_TEST(!startup_gates_hold(fenced));
}

namespace {
// A host stand-in for ReadinessDriver: two REAL receiver owners (101, 102) in one shared
// unavailability map, one plant, one gateway session whose core `frozen` flag a test can
// set, and a core lifecycle. Its hooks compose the gates exactly as EngineHost::gates()
// does (market_gate_row, compose_gates with the gate inputs) and record every driver call
// in order; start_running moves the lifecycle to RUNNING as the core would.
struct DriverHarness {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner a{records, 101}, b{records, 102};
  ReadinessDriver driver;
  ex::RunLifecycle lifecycle = ex::RunLifecycle::synchronizing;
  bool frozen = false;
  bool account_fenced = false; // the core's latched account fence
  std::uint64_t flow = 1;      // stands in for plant republication and session traffic
  std::vector<std::string> calls;
  std::vector<nlohmann::json> lines;
  ReadinessDriver::Hooks hooks;
  std::int64_t now_ns = 1'000'000;

  DriverHarness() {
    hooks.snapshot = [this] { return snapshot(); };
    hooks.inputs = [this] { return inputs(); };
    hooks.start_running = [this]() -> std::optional<bool> {
      calls.push_back("start_running");
      lifecycle = ex::RunLifecycle::running;
      return true;
    };
    hooks.emit_gates = [this](std::int64_t, const nlohmann::json &gates) {
      calls.push_back("emit_gates");
      lines.push_back(gates);
    };
    hooks.emit_running = [this](bool running) {
      calls.push_back(running ? "emit_running:true" : "emit_running:false");
    };
  }
  // The gate inputs as EngineHost::gate_inputs collects them.
  GateInputs inputs() const {
    GateInputs value;
    value.owners = {a.gate(), b.gate()};
    value.plants_published = {true};
    GateInputs::Session session;
    session.known = session.core_ready = session.gateway_ready_new = true;
    session.frozen = frozen;
    value.sessions = {session};
    value.account_fenced = account_fenced;
    value.lifecycle = lifecycle;
    return value;
  }
  // The gates snapshot as EngineHost::gates composes it.
  nlohmann::json snapshot() const {
    auto tickers = nlohmann::json::array({{{"owners", {101, 102}},
                                           {"selection", "demo"},
                                           {"matching_depth", 1},
                                           {"publication_revision", flow},
                                           {"direct_rows", flow % 7}}});
    auto sessions = nlohmann::json::array({{{"slot", 0},
                                            {"endpoint", 1},
                                            {"gateway", "READY_NEW"},
                                            {"core_ready", true},
                                            {"frozen", frozen},
                                            {"gap", false},
                                            {"applied", flow},
                                            {"acked", flow}}});
    return compose_gates(nlohmann::json::array({a.row(), b.row()}), std::move(tickers),
                         std::move(sessions), inputs(), driver.reached_running());
  }
  // One turn `advance_ns` after the previous: what EngineHost::turn does for readiness.
  bool poll(std::int64_t advance_ns) {
    now_ns += advance_ns;
    return driver.poll(now_ns, hooks);
  }
  // Both owners definitions-complete and committed: every gate holds.
  void both_live() {
    (void)a.track(a.receiver.definitions_complete());
    (void)b.track(b.receiver.definitions_complete());
    BOOST_REQUIRE_EQUAL(a.track(a.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
    BOOST_REQUIRE_EQUAL(b.track(b.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  }
};

constexpr std::int64_t kAfterSpacing = ReadinessLinePolicy::kPostRunningSpacingNs + 1;
constexpr std::int64_t kInterval = ReadinessDriver::kCheckIntervalNs;
} // namespace

// T10j: the driver's check order and the RUNNING transition. While a gate fails no
// transition is attempted; the first check where every startup gate holds exports its
// line BEFORE starting RUNNING and then exports readiness.running; after RUNNING the core
// is never moved again by the driver, whatever the gates show.
BOOST_AUTO_TEST_CASE(readiness_driver_order_and_single_transition) {
  DriverHarness h;
  (void)h.a.track(h.a.receiver.definitions_complete());
  (void)h.b.track(h.b.receiver.definitions_complete());
  BOOST_TEST(h.poll(kInterval));
  BOOST_TEST((h.calls == std::vector<std::string>{"emit_gates"}));
  BOOST_TEST(!h.driver.reached_running());
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(h.b.track(h.b.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  h.calls.clear();
  BOOST_TEST(h.poll(kInterval));
  BOOST_TEST(
      (h.calls == std::vector<std::string>{"emit_gates", "start_running", "emit_running:true"}));
  BOOST_TEST(h.driver.reached_running());
  BOOST_TEST(!h.lines.back()["reached_running"].get<bool>()); // the pre-transition snapshot
  h.calls.clear();
  for (int n = 0; n < 4; ++n)
    (void)h.poll(kAfterSpacing);
  BOOST_TEST(std::count(h.calls.begin(), h.calls.end(), "start_running") == 0);
  // A refused READY exports nothing and does not latch RUNNING.
  DriverHarness refused;
  refused.hooks.start_running = [&]() -> std::optional<bool> {
    refused.calls.push_back("start_running");
    return std::nullopt;
  };
  refused.both_live();
  BOOST_TEST(refused.poll(kInterval));
  BOOST_TEST((refused.calls == std::vector<std::string>{"emit_gates", "start_running"}));
  BOOST_TEST(!refused.driver.reached_running());
}

// T10j: the turn() cadence after RUNNING. poll runs a check at most once per interval and
// keeps doing so after RUNNING, so a post-RUNNING degradation reaches the export through
// poll alone (a poll conditioned on "not yet RUNNING" fails here).
BOOST_AUTO_TEST_CASE(readiness_driver_polls_after_running) {
  DriverHarness h;
  h.both_live();
  BOOST_TEST(h.poll(kInterval));
  BOOST_REQUIRE(h.driver.reached_running());
  BOOST_TEST(!h.poll(kInterval - 1)); // inside the interval: no check
  BOOST_TEST(h.poll(kAfterSpacing));  // checks continue after RUNNING
  BOOST_TEST(h.lines.back()["reached_running"].get<bool>());
  BOOST_TEST(h.lines.back()["trading_ready"].get<bool>());
  const auto before = h.lines.size();
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(), 1u);
  BOOST_TEST(h.poll(kAfterSpacing));
  BOOST_REQUIRE_EQUAL(h.lines.size(), before + 1);
  BOOST_TEST(!h.lines.back()["trading_ready"].get<bool>());
  BOOST_TEST(h.lines.back()["failed_required_owners"] == nlohmann::json::array({101}));
}

// T10i/T10j: readiness after RUNNING, end to end through the driver. trading_ready goes
// true at RUNNING, false when a required owner withdraws (hole), true when it repairs,
// false when a session freezes (failed_gates names it, no owner failed), true when it
// thaws, and false when an owner fails (RECOVERY_EXHAUSTED, unrecoverable).
// reached_running stays true; failed_required_owners and failed_gates are exact; a
// line is emitted on each change, never on steady flow (commits moving the cut, plant
// republication, session traffic) and never on a same-reason re-record, but on a
// different-reason re-record (a withdrawal state change).
BOOST_AUTO_TEST_CASE(readiness_stays_truthful_after_running) {
  DriverHarness h;
  h.both_live();
  BOOST_TEST(h.poll(kInterval));
  BOOST_REQUIRE(h.driver.reached_running());
  BOOST_TEST(h.poll(kAfterSpacing));
  auto line = h.lines.back();
  BOOST_TEST(line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
  BOOST_TEST(line["failed_required_owners"] == nlohmann::json::array());
  BOOST_TEST(line["failed_gates"] == nlohmann::json::array());
  const auto lines_at_running = h.lines.size();
  using Gates = nlohmann::json;

  // Steady flow: a new commit on each owner (cut moves), plant and session counters move.
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(2, 1, 2, 6991, '0')).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(h.b.track(h.b.receiver.book(2, 1, 2, 6991, '0')).commits.size(), 1u);
  ++h.flow;
  (void)h.poll(kAfterSpacing);
  ++h.flow;
  (void)h.poll(kAfterSpacing);
  BOOST_TEST(h.lines.size() == lines_at_running);

  // Owner 101 loses packet 3 (4 arrives first): withdrawn, readiness false, one line.
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(4, 1, 4, 6993, '0')).invalidations.size(), 1u);
  (void)h.poll(kAfterSpacing);
  line = h.lines.back();
  BOOST_TEST(h.lines.size() == lines_at_running + 1);
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
  BOOST_TEST(line["failed_required_owners"] == Gates::array({101}));
  BOOST_TEST(line["failed_gates"] == Gates::array({"owner:101"}));
  BOOST_TEST(line["markets"][0]["withdrawal"]["reason"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(line["markets"][1]["withdrawal"].is_null());
  (void)h.poll(kAfterSpacing); // unchanged: no second line
  BOOST_TEST(h.lines.size() == lines_at_running + 1);

  // Packet 3 repairs it: readiness true again, one line.
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(3, 1, 3, 6992, '0')).commits.size(), 2u);
  (void)h.poll(kAfterSpacing);
  line = h.lines.back();
  BOOST_TEST(line["trading_ready"].get<bool>());
  BOOST_TEST(line["failed_gates"] == Gates::array());
  BOOST_TEST(line["markets"][0]["withdrawal"].is_null());

  // The session freezes in the core: no owner failed, yet readiness is false and says why.
  h.frozen = true;
  (void)h.poll(kAfterSpacing);
  line = h.lines.back();
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["failed_required_owners"] == Gates::array());
  BOOST_TEST(line["failed_gates"] == Gates::array({"session:0:frozen"}));
  BOOST_TEST(line["sessions"][0]["frozen"].get<bool>());
  h.frozen = false;
  (void)h.poll(kAfterSpacing);
  BOOST_TEST(h.lines.back()["trading_ready"].get<bool>());

  // Owner 102 loses packet 3 and its recovery is exhausted. The FAILED transition comes
  // inside the spacing window, so it is deferred to the next check, not dropped.
  BOOST_REQUIRE_EQUAL(h.b.track(h.b.receiver.book(4, 1, 4, 6993, '0')).invalidations.size(), 1u);
  (void)h.poll(kAfterSpacing);
  BOOST_TEST(h.lines.back()["markets"][1]["synchronization_state"].get<std::string>() ==
             "GAP_DETECTED");
  md::ReducerOutput failed;
  h.b.receiver.reducer->fail_recovery("RECOVERY_EXHAUSTED", h.b.receiver.stamp(), failed);
  BOOST_REQUIRE_EQUAL(h.b.track(failed).invalidations.size(), 1u);
  const auto before_deferral = h.lines.size();
  BOOST_TEST(h.poll(kInterval)); // a check runs, but the line is deferred
  BOOST_TEST(h.lines.size() == before_deferral);
  (void)h.poll(kAfterSpacing);
  line = h.lines.back();
  BOOST_TEST(h.lines.size() == before_deferral + 1);
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
  BOOST_TEST(line["failed_required_owners"] == Gates::array({102}));
  BOOST_TEST(line["failed_gates"] == Gates::array({"owner:102"}));
  BOOST_TEST(line["markets"][1]["synchronization_state"].get<std::string>() == "FAILED");
  BOOST_TEST(line["markets"][1]["withdrawal"]["reason"].get<std::string>() == "RECOVERY_EXHAUSTED");
  BOOST_TEST(line["markets"][1]["cause"]["reason"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(line["markets"][1]["unrecovered_gaps"] == Gates::array());

  // A same-reason re-record while FAILED moves only applied_ns; owner 101 keeps trading
  // flow. Neither is a readiness change.
  const auto lines_at_failure = h.lines.size();
  md::ReducerOutput again;
  h.b.receiver.reducer->fail_recovery("RECOVERY_EXHAUSTED", h.b.receiver.stamp(), again);
  BOOST_REQUIRE_EQUAL(h.b.track(again).invalidations.size(), 1u);
  BOOST_TEST(h.b.record()->latest.applied_ns == h.b.last_applied_ns);
  BOOST_REQUIRE_EQUAL(h.a.track(h.a.receiver.book(5, 1, 5, 6994, '0')).commits.size(), 1u);
  ++h.flow;
  for (int n = 0; n < 5; ++n)
    (void)h.poll(kAfterSpacing);
  BOOST_TEST(h.lines.size() == lines_at_failure);
  // A different-reason re-record (the hole's repair deadline: UNREPAIRED_GAP, recorded with
  // the owner held at FAILED) is a state change: exactly one line, cause and worst intact.
  (void)h.b.fire(md::TimerKind::ab_repair);
  for (int n = 0; n < 3; ++n)
    (void)h.poll(kAfterSpacing);
  BOOST_REQUIRE_EQUAL(h.lines.size(), lines_at_failure + 1);
  line = h.lines.back();
  BOOST_TEST(line["markets"][1]["withdrawal"]["reason"].get<std::string>() == "UNREPAIRED_GAP");
  BOOST_TEST(line["markets"][1]["cause"]["reason"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(line["markets"][1]["worst_synchronization_state"].get<std::string>() == "FAILED");
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
}

// T10r: an account fence after RUNNING, end to end through the driver. Every owner,
// plant, session and writer holds, yet the fence must make trading_ready false with
// failed_gates exactly ["account:fenced"] (one line), reached_running staying true;
// together with a frozen session (the late-group-within shape) both are named in gate
// order; the line never returns to ready while the fence stays latched.
BOOST_AUTO_TEST_CASE(account_fence_fails_readiness_after_running) {
  DriverHarness h;
  h.both_live();
  BOOST_TEST(h.poll(kInterval));
  BOOST_REQUIRE(h.driver.reached_running());
  BOOST_TEST(h.poll(kAfterSpacing));
  BOOST_REQUIRE(h.lines.back()["trading_ready"].get<bool>());
  const auto lines_at_running = h.lines.size();
  using Gates = nlohmann::json;
  h.account_fenced = true;
  (void)h.poll(kAfterSpacing);
  BOOST_REQUIRE_EQUAL(h.lines.size(), lines_at_running + 1);
  auto line = h.lines.back();
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
  BOOST_TEST(line["failed_required_owners"] == Gates::array());
  BOOST_TEST(line["failed_gates"] == Gates::array({"account:fenced"}));
  for (int n = 0; n < 3; ++n) // latched and unchanged: no further line
    (void)h.poll(kAfterSpacing);
  BOOST_TEST(h.lines.size() == lines_at_running + 1);
  h.frozen = true;
  (void)h.poll(kAfterSpacing);
  line = h.lines.back();
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["failed_gates"] == Gates::array({"session:0:frozen", "account:fenced"}));
}

// T10j: stop. A change deferred by the post-RUNNING spacing when the run stops is
// exported by flush (once), and the stop-time line shows the lifecycle (DRAINING, with
// `lifecycle` in failed_gates and trading_ready false); a second flush adds nothing.
BOOST_AUTO_TEST_CASE(readiness_driver_flushes_a_deferred_change_at_stop) {
  DriverHarness h;
  h.both_live();
  BOOST_TEST(h.poll(kInterval));
  BOOST_TEST(h.poll(kAfterSpacing));
  const auto at_running = h.lines.size();
  h.lifecycle = ex::RunLifecycle::stopping;
  BOOST_TEST(h.poll(kInterval)); // checked, but deferred by the spacing
  BOOST_TEST(h.lines.size() == at_running);
  h.lifecycle = ex::RunLifecycle::draining;
  h.now_ns += 1;
  BOOST_TEST(h.driver.flush(h.now_ns, h.hooks));
  BOOST_REQUIRE_EQUAL(h.lines.size(), at_running + 1);
  const auto line = h.lines.back();
  BOOST_TEST(line["lifecycle"].get<std::string>() == "DRAINING");
  BOOST_TEST(!line["trading_ready"].get<bool>());
  BOOST_TEST(line["reached_running"].get<bool>());
  BOOST_TEST(line["failed_gates"] == nlohmann::json::array({"lifecycle"}));
  BOOST_TEST(!h.driver.flush(h.now_ns + 1, h.hooks));
  BOOST_TEST(h.lines.size() == at_running + 1);
}

// T10j: projection.json carries the final owner rows of the gates snapshot, beside the
// projection and the books, unchanged.
BOOST_AUTO_TEST_CASE(projection_document_carries_the_gates_markets) {
  DriverHarness h;
  h.both_live();
  BOOST_REQUIRE_EQUAL(h.b.track(h.b.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(), 1u);
  const auto gates = h.snapshot();
  const auto document = projection_document({{"parents", nlohmann::json::array()}},
                                            nlohmann::json::array({{{"owner", 101}}}), gates);
  BOOST_TEST(document["markets"] == gates["markets"]);
  BOOST_TEST(document["markets"][1]["cause"]["reason"].get<std::string>() == "GAP_DETECTED");
  BOOST_TEST(document["projection"]["parents"] == nlohmann::json::array());
  BOOST_TEST(document["books"][0]["owner"].get<int>() == 101);
}

// T10i/T10j: before RUNNING the signature keeps its original rule (a moving cut is a
// change, publication revisions only count as "has published"); after RUNNING per-flow
// fields (including `cause.applied_ns`) are ignored while every state field, the
// session `frozen`/`gap` among them, still counts. The line policy defers a change inside
// the post-RUNNING window, emits it after (or at once when flushed), and never emits an
// unchanged state.
BOOST_AUTO_TEST_CASE(readiness_signature_and_line_policy) {
  const auto row = [](std::uint64_t packet, bool available, nlohmann::json withdrawal) {
    return nlohmann::json{{"owner", 101},
                          {"available", available},
                          {"validity", available ? 1 : 2},
                          {"synchronization", available ? 2 : 3},
                          {"synchronization_state", available ? "LIVE" : "GAP_DETECTED"},
                          {"cut", {{"channel", 101}, {"packet", packet}}},
                          {"unrecovered_gaps", nlohmann::json::array()},
                          {"withdrawal", withdrawal},
                          {"cause", withdrawal},
                          {"worst_synchronization_state",
                           available ? nlohmann::json() : nlohmann::json("GAP_DETECTED")}};
  };
  const auto snapshot = [&](bool reached, nlohmann::json market, std::uint64_t revision,
                            std::uint64_t applied, bool frozen = false) {
    GateInputs inputs;
    inputs.owners = {{ChannelId(101), market["available"].get<bool>()}};
    inputs.plants_published = {true};
    inputs.sessions = {GateInputs::Session{0, true, true, frozen, false, true}};
    inputs.lifecycle = reached ? ex::RunLifecycle::running : ex::RunLifecycle::synchronizing;
    return compose_gates(
        nlohmann::json::array({market}),
        nlohmann::json::array(
            {{{"owners", {101}}, {"publication_revision", revision}, {"direct_rows", applied}}}),
        nlohmann::json::array({{{"slot", 0},
                                {"gateway", "READY_NEW"},
                                {"frozen", frozen},
                                {"gap", false},
                                {"applied", applied},
                                {"acked", applied}}}),
        inputs, reached);
  };
  // Before RUNNING: unchanged rule.
  BOOST_TEST(readiness_signature(snapshot(false, row(1, true, nullptr), 1, 0)) ==
             readiness_signature(snapshot(false, row(1, true, nullptr), 9, 0)));
  BOOST_TEST(readiness_signature(snapshot(false, row(1, true, nullptr), 1, 0)) !=
             readiness_signature(snapshot(false, row(2, true, nullptr), 1, 0)));
  // After RUNNING: cut, direct_rows, applied/acked and record times are flow, not state.
  const auto gap = [](std::int64_t at) {
    return withdrawal_json("GAP_DETECTED", at, "GAP_DETECTED");
  };
  BOOST_TEST(readiness_signature(snapshot(true, row(1, true, nullptr), 1, 1)) ==
             readiness_signature(snapshot(true, row(2, true, nullptr), 5, 9)));
  BOOST_TEST(readiness_signature(snapshot(true, row(1, false, gap(10)), 1, 1)) ==
             readiness_signature(snapshot(true, row(3, false, gap(99)), 2, 4)));
  BOOST_TEST(readiness_signature(snapshot(true, row(1, true, nullptr), 1, 1)) !=
             readiness_signature(snapshot(true, row(1, false, gap(10)), 1, 1)));
  BOOST_TEST(readiness_signature(snapshot(true, row(1, true, nullptr), 1, 1)) !=
             readiness_signature(snapshot(true, row(1, true, nullptr), 1, 1, true)));
  auto other_reason = row(1, false, gap(10));
  other_reason["withdrawal"]["reason"] = "AUX_FRESHNESS";
  BOOST_TEST(readiness_signature(snapshot(true, row(1, false, gap(10)), 1, 1)) !=
             readiness_signature(snapshot(true, other_reason, 1, 1)));

  ReadinessLinePolicy policy;
  constexpr auto spacing = ReadinessLinePolicy::kPostRunningSpacingNs;
  // Before RUNNING every change is due at once, however close together.
  BOOST_TEST(policy.offer("a", false, 0));
  BOOST_TEST(policy.offer("b", false, 1));
  BOOST_TEST(!policy.offer("b", false, 2));
  // After RUNNING: a change inside the window is deferred, then emitted after it.
  BOOST_TEST(!policy.offer("c", true, 1 + spacing - 1));
  BOOST_TEST(policy.offer("c", true, 1 + spacing));
  BOOST_TEST(!policy.offer("c", true, 1 + 3 * spacing));
  // A change that reverts inside the window leaves nothing to report.
  BOOST_TEST(!policy.offer("d", true, 1 + spacing + 1));
  BOOST_TEST(!policy.offer("c", true, 1 + 3 * spacing));
  // A flush ignores the window, never the equality.
  BOOST_TEST(policy.offer("e", true, 1 + 3 * spacing + 1, true));
  BOOST_TEST(!policy.offer("e", true, 1 + 3 * spacing + 2, true));
}

// T10l: book rows carry the owner's `cause` beside `withdrawal`, exactly the values of
// the owner's readiness row. Both are null on every row of a healthy (available) owner;
// after a hole both name the GAP_DETECTED withdrawal; after a recovery exhaustion
// `withdrawal` follows the latest while `cause` keeps the first; after the repair both
// are null again. The rows keep their depth throughout (stale while withdrawn).
BOOST_AUTO_TEST_CASE(book_rows_carry_owner_cause_and_withdrawal) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner owner(records, 101);
  const auto rows = [&] {
    return owner_book_rows(ChannelId(101), owner.receiver.store.get(), owner.receiver.reducer.get(),
                           owner.record());
  };
  // No generation yet: no row, whatever the record says.
  BOOST_TEST(owner_book_rows(ChannelId(101), nullptr, nullptr, std::nullopt).empty());
  (void)owner.track(owner.receiver.definitions_complete());
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_REQUIRE(owner.receiver.store->available());
  auto listed = rows();
  BOOST_REQUIRE(!listed.empty());
  for (const auto &row : listed) {
    BOOST_REQUIRE(row.contains("cause"));
    BOOST_TEST(row["cause"].is_null());
    BOOST_TEST(row["withdrawal"].is_null());
    BOOST_TEST(row["owner"].get<int>() == 101);
  }

  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(),
                      1u);
  const auto cause = withdrawal_json("GAP_DETECTED", owner.last_applied_ns, "GAP_DETECTED");
  listed = rows();
  BOOST_REQUIRE(!listed.empty());
  for (const auto &row : listed) {
    BOOST_TEST(row["cause"] == cause, row["cause"].dump());
    BOOST_TEST(row["withdrawal"] == cause, row["withdrawal"].dump());
    BOOST_TEST(row["cause"] == owner.row()["cause"]);
    BOOST_TEST(!row["sides"].empty());
  }

  md::ReducerOutput failed;
  owner.receiver.reducer->fail_recovery("RECOVERY_EXHAUSTED", owner.receiver.stamp(), failed);
  BOOST_REQUIRE_EQUAL(owner.track(failed).invalidations.size(), 1u);
  const auto latest = withdrawal_json("RECOVERY_EXHAUSTED", owner.last_applied_ns, "FAILED");
  listed = rows();
  BOOST_REQUIRE(!listed.empty());
  for (const auto &row : listed) {
    BOOST_TEST(row["cause"] == cause, row["cause"].dump());
    BOOST_TEST(row["withdrawal"] == latest, row["withdrawal"].dump());
    BOOST_TEST(row["withdrawal"] == owner.row()["withdrawal"]);
  }
}

// T10l: the repair of a hole clears both records on every book row (the owner is
// available again), in the same application that restores the owner's readiness row.
BOOST_AUTO_TEST_CASE(book_row_cause_clears_when_the_owner_is_available) {
  std::map<ChannelId, OwnerUnavailability> records;
  TrackedOwner owner(records, 101);
  (void)owner.track(owner.receiver.definitions_complete());
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(1, 1, 1, 6990, '0')).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(3, 1, 3, 6992, '0')).invalidations.size(),
                      1u);
  BOOST_REQUIRE_EQUAL(owner.track(owner.receiver.book(2, 1, 2, 6991, '0')).commits.size(), 2u);
  BOOST_REQUIRE(owner.receiver.store->available());
  const auto listed = owner_book_rows(ChannelId(101), owner.receiver.store.get(),
                                      owner.receiver.reducer.get(), owner.record());
  BOOST_REQUIRE(!listed.empty());
  for (const auto &row : listed) {
    BOOST_TEST(row["cause"].is_null());
    BOOST_TEST(row["withdrawal"].is_null());
    BOOST_TEST(row["synchronization_state"].get<std::string>() == "LIVE");
  }
  BOOST_TEST(owner.row()["cause"].is_null());
}

namespace {
// A receiver fault summary as NativeReceiverIo::fault_summary returns it: `retained`
// HANDLE_UNREADABLE rows with loss generations 1.., and the given exact counts.
md::IoFaultSummary fault_summary(std::size_t retained, std::uint64_t unreadable,
                                 std::uint64_t leaked, std::uint64_t drain) {
  md::IoFaultSummary summary;
  summary.counts[static_cast<std::size_t>(md::IoError::handle_unreadable)] = unreadable;
  summary.counts[static_cast<std::size_t>(md::IoError::slot_leaked)] = leaked;
  summary.counts[static_cast<std::size_t>(md::IoError::drain_incomplete)] = drain;
  summary.total = unreadable + leaked + drain;
  for (std::size_t index = 0; index < retained; ++index)
    summary.first.push_back(
        {md::IoError::handle_unreadable, "INGRESS_HANDLE_UNREADABLE", ChannelId(101), index + 1});
  return summary;
}
} // namespace

// T10l: the receiver I/O fault fields of `status` and `receiver_seal`. The total and the
// per-error counts are exact however many rows exist (every error but NONE is named, the
// counts sum to the total); only the first kExportedIoFaults rows are shown, verbatim
// and in order. With no fault every count is zero and the rows are empty.
BOOST_AUTO_TEST_CASE(io_fault_fields_are_exact_and_bounded) {
  const auto fields = io_fault_fields(fault_summary(md::kRetainedIoFaults, 120, 9, 1));
  BOOST_TEST(fields["io_fault_count"].get<std::uint64_t>() == 130u);
  const auto &counts = fields["io_fault_counts"];
  BOOST_TEST(counts.size() == md::kIoErrorCount - 1);
  BOOST_TEST(!counts.contains("NONE"));
  BOOST_TEST(counts["HANDLE_UNREADABLE"].get<std::uint64_t>() == 120u);
  BOOST_TEST(counts["SLOT_LEAKED"].get<std::uint64_t>() == 9u);
  BOOST_TEST(counts["DRAIN_INCOMPLETE"].get<std::uint64_t>() == 1u);
  BOOST_TEST(counts["INGRESS_FULL"].get<std::uint64_t>() == 0u);
  std::uint64_t summed = 0;
  for (const auto &[name, value] : counts.items())
    summed += value.get<std::uint64_t>();
  BOOST_TEST(summed == 130u);
  const auto &rows = fields["io_faults"];
  BOOST_REQUIRE_EQUAL(rows.size(), kExportedIoFaults);
  for (std::size_t index = 0; index < rows.size(); ++index) {
    BOOST_TEST(rows[index]["error"].get<std::string>() == "HANDLE_UNREADABLE");
    BOOST_TEST(rows[index]["detail"].get<std::string>() == "INGRESS_HANDLE_UNREADABLE");
    BOOST_TEST(rows[index]["channel"].get<int>() == 101);
    BOOST_TEST(rows[index]["loss_generation"].get<std::uint64_t>() == index + 1);
  }

  // Fewer rows than the export bound are all shown; a row without a channel says null.
  auto few = fault_summary(2, 2, 0, 0);
  few.first[1].channel.reset();
  const auto shown = io_fault_fields(few);
  BOOST_REQUIRE_EQUAL(shown["io_faults"].size(), 2u);
  BOOST_TEST(shown["io_faults"][1]["channel"].is_null());

  const auto none = io_fault_fields(md::IoFaultSummary{});
  BOOST_TEST(none["io_fault_count"].get<std::uint64_t>() == 0u);
  BOOST_TEST(none["io_faults"] == nlohmann::json::array());
  BOOST_TEST(none["io_fault_counts"].size() == md::kIoErrorCount - 1);
  for (const auto &[name, value] : none["io_fault_counts"].items())
    BOOST_TEST(value.get<std::uint64_t>() == 0u, name);
}

// T10l: run.json's `receiver_seal` keeps success, reason and packets from the seal and
// adds the whole run's exact fault counts and first rows, so a DRAIN_INCOMPLETE or
// SLOT_LEAKED beyond the retained rows is still visible at stop.
BOOST_AUTO_TEST_CASE(receiver_seal_exports_the_run_faults) {
  MarketSeal seal;
  seal.verdict.success = false;
  seal.verdict.reason = "DRAIN_INCOMPLETE";
  seal.io.packets = c::Completeness::incomplete;
  seal.io_faults = fault_summary(md::kRetainedIoFaults, 70, 2, 1);
  // T10o: two releases were deferred during the run (their leaks are the SLOT_LEAKED 2).
  seal.releases.deferred = 2;
  const auto body = receiver_seal_json(seal);
  BOOST_TEST(body["releases_deferred"].get<std::uint64_t>() == 2u);
  BOOST_TEST(!body["success"].get<bool>());
  BOOST_TEST(body["reason"].get<std::string>() == "DRAIN_INCOMPLETE");
  BOOST_TEST(body["packets"] == nlohmann::json(c::Completeness::incomplete));
  BOOST_TEST(body["io_fault_count"].get<std::uint64_t>() == 73u);
  BOOST_TEST(body["io_fault_counts"]["DRAIN_INCOMPLETE"].get<std::uint64_t>() == 1u);
  BOOST_TEST(body["io_fault_counts"]["SLOT_LEAKED"].get<std::uint64_t>() == 2u);
  BOOST_TEST(body["io_fault_counts"]["HANDLE_UNREADABLE"].get<std::uint64_t>() == 70u);
  BOOST_TEST(body["io_faults"].size() == kExportedIoFaults);
  // Same field shapes as status (one function renders both).
  BOOST_TEST(body["io_faults"] == io_fault_fields(seal.io_faults)["io_faults"]);

  // A clean seal: success, no fault.
  MarketSeal clean;
  clean.verdict.success = true;
  clean.verdict.reason = "CAPTURE_COMPLETENESS_UNESTABLISHED";
  const auto healthy = receiver_seal_json(clean);
  BOOST_TEST(healthy["success"].get<bool>());
  BOOST_TEST(healthy["io_fault_count"].get<std::uint64_t>() == 0u);
  BOOST_TEST(healthy["releases_deferred"].get<std::uint64_t>() == 0u);
  BOOST_TEST(healthy["io_faults"] == nlohmann::json::array());
}
