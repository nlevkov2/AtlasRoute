// Focused Task 1B boundary tests. Independent byte files are checked separately by
// both languages; this suite exercises owned lifecycle/event/cut/range/clock records,
// bounded queue/pool behavior and canonical API projections without trading reducers.
#define BOOST_TEST_MODULE AtlasSharedContracts
#include <atlas/contracts/api.hpp>
#include <atlas/contracts/dispatch.hpp>
#include <atlas/contracts/observability.hpp>
#include <atlas/queues/pool.hpp>
#include <atlas/queues/spsc.hpp>
#include <atlas/wire/codec.hpp>
#include <atlas/wire/export.hpp>
#include <boost/test/included/unit_test.hpp>
#include <fstream>
#include <thread>
using namespace atlas;
namespace c = atlas::contracts;
// Generate explicitly typed test identities using the unchanged Task 1A factory.
template <class T> T id(std::uint64_t n = 1) { return T::generated(n, 1).value(); }
// Create an exact positive counter in its own namespace.
template <class T> T count(std::uint64_t n = 1) { return T::make(n).value(); }
// Read a small fixture as owned bytes; this is test code, never a reactor span.
std::string read(const std::filesystem::path &p) {
  std::ifstream f(p);
  return {std::istreambuf_iterator<char>(f), {}};
}
BOOST_AUTO_TEST_CASE(queue_fifo_full_wrap_and_pool_ownership) {
  queues::SpscQueue<std::uint64_t, 3> queue;
  std::uint64_t v{};
  BOOST_CHECK(!queue.try_pop(v));
  for (std::uint64_t i = 0; i < 3; ++i)
    BOOST_REQUIRE(queue.try_push(i));
  BOOST_CHECK(!queue.try_push(99));
  for (std::uint64_t i = 0; i < 3; ++i) {
    BOOST_REQUIRE(queue.try_pop(v));
    BOOST_CHECK_EQUAL(v, i);
  }
  for (std::uint64_t i = 0; i < 100; ++i) {
    BOOST_REQUIRE(queue.try_push(i));
    BOOST_REQUIRE(queue.try_pop(v));
    BOOST_CHECK_EQUAL(v, i);
  }
  queues::OwnedPool<1, 8> pool(1);
  std::array<std::uint8_t, 2> bytes{4, 5};
  auto handle = pool.acquire(1, bytes);
  BOOST_REQUIRE(handle);
  BOOST_CHECK(!pool.acquire(1, bytes));
  auto received = pool.transfer(*handle, 2);
  BOOST_REQUIRE(received);
  BOOST_CHECK(!pool.release(*handle));
  std::array<std::uint8_t, 8> out{};
  BOOST_REQUIRE(pool.read(*received, out));
  BOOST_CHECK_EQUAL(out[1], 5);
  BOOST_REQUIRE(pool.release(*received));
  BOOST_CHECK(!pool.read(*received, out));
  auto reused = pool.acquire(1, bytes);
  BOOST_REQUIRE(reused);
  BOOST_CHECK(reused->generation > received->generation);
  queues::StopLatch latch;
  BOOST_CHECK(!latch.requested());
  latch.request();
  BOOST_CHECK(latch.requested());
}
BOOST_AUTO_TEST_CASE(queue_two_thread_ordered_transfer) {
  queues::SpscQueue<std::uint64_t, 7> queue;
  std::atomic<bool> failed{false};
  std::thread writer([&] {
    for (std::uint64_t i = 0; i < 1000000; ++i)
      while (!queue.try_push(i))
        std::this_thread::yield();
  });
  std::thread reader([&] {
    for (std::uint64_t i = 0; i < 1000000; ++i) {
      std::uint64_t n{};
      while (!queue.try_pop(n))
        std::this_thread::yield();
      if (n != i)
        failed.store(true);
    }
  });
  writer.join();
  reader.join();
  BOOST_CHECK(!failed.load());
#ifndef NDEBUG
  queues::SpscQueue<int, 2> registered;
  BOOST_REQUIRE(registered.try_push(1));
  bool wrong = true;
  std::thread other([&] { wrong = registered.try_push(2); });
  other.join();
  BOOST_CHECK(!wrong);
#endif
}
BOOST_AUTO_TEST_CASE(clock_cuts_and_public_hold) {
  c::ClockStamp a{
      id<HostId>(), id<BootId>(), 1, count<ClockEpoch>(), c::ClockDomain::local_monotonic, 100, {}};
  auto b = a;
  b.value_ns = 150;
  auto interval = c::local_interval(a, b);
  BOOST_REQUIRE(interval.value);
  BOOST_CHECK_EQUAL(interval.value->value(), 50);
  b.boot = id<BootId>(2);
  BOOST_CHECK(!c::local_interval(a, b).value);
  c::ChannelCut cut{ChannelId(1), count<ChannelEpoch>(), count<PacketSeq>(7), 1, 3};
  auto later = cut;
  later.message_ordinal = 2;
  later.event_ordinal = 4;
  BOOST_CHECK(c::covers(later, cut));
  BOOST_CHECK(!c::covers(cut, later));
  later.epoch = count<ChannelEpoch>(2);
  BOOST_CHECK(!c::covers(later, cut));
  c::ParentProjection p;
  p.id = id<ParentId>();
  p.admitted = {Rational::make(10).value(), BasisId(1)};
  p.confirmed = {Rational::make(2).value(), BasisId(1)};
  p.maximum_still_fillable = {Rational::make(8).value(), BasisId(1)};
  p.unspent_grants = {Rational{}, BasisId(1)};
  p.lifecycle = c::ParentLifecycle::active;
  p.reconciliation = c::WaveReconciliation::open;
  c::ChildProjection child;
  child.original = 10;
  child.filled = 2;
  child.leaves = 8;
  child.maximum_still_fillable = 8;
  child.certainty = c::ExecutionCertainty::unknown;
  child.cancellation = c::Cancellation::pending;
  child.lifecycle = c::ChildLifecycle::working;
  p.children.push_back(child);
  BOOST_REQUIRE(c::validate(p));
  p.children[0].maximum_still_fillable = 0;
  BOOST_CHECK(!c::validate(p));
  p.children[0].maximum_still_fillable = 8;
  p.lifecycle = c::ParentLifecycle::paused;
  BOOST_CHECK(!c::validate(p));
  p.children[0].lifecycle = c::ChildLifecycle::terminal;
  p.children[0].certainty = c::ExecutionCertainty::known;
  p.children[0].maximum_still_fillable = 0;
  p.reconciliation = c::WaveReconciliation::private_resolved_public_pending;
  BOOST_CHECK(!c::validate(p));
}
BOOST_AUTO_TEST_CASE(event_boundary_and_operation_fields) {
  c::BookDelta d;
  d.instrument = id<InstrumentId>();
  d.domain = c::BookDomain::explicit_book;
  d.side = Side::sell;
  d.action = c::BookOperation::upsert_price;
  d.price = Price{-25, d.instrument};
  d.quantity = 10;
  d.sequence = count<InstrumentSeq>();
  d.definition_version = 1;
  BOOST_REQUIRE(c::validate(d));
  d.rank = 1;
  BOOST_CHECK(!c::validate(d));
  d.rank.reset();
  d.quantity = 0;
  BOOST_CHECK(!c::validate(d));
  BOOST_CHECK(c::validate(d, true));
  d.quantity = 10;
  c::CompleteMarketEvent event;
  event.run = id<RunId>();
  event.config = count<ConfigEpoch>();
  event.channel = ChannelId(1);
  event.epoch = count<ChannelEpoch>();
  event.ordinal = 1;
  event.validity = c::Validity::valid;
  event.catalog = {event.run, event.config, count<CatalogEpoch>(), {}};
  event.first = {{event.run, event.channel, event.epoch, count<PacketSeq>()}, 0};
  event.last = {{event.run, event.channel, event.epoch, count<PacketSeq>(2)}, 1};
  event.observations.push_back(id<c::ObservationId>());
  event.instrument_cuts.push_back({d.instrument, d.sequence});
  event.ordered_records.push_back(d);
  BOOST_CHECK(!c::validate(event, {}));
  event.ordered_records.push_back(
      c::EventEnd{event.epoch, event.ordinal, event.first, event.last, true});
  BOOST_REQUIRE(c::validate(event, {}));
  event.instrument_cuts[0].sequence = count<InstrumentSeq>(2);
  BOOST_CHECK(!c::validate(event, {}));
}
BOOST_AUTO_TEST_CASE(dag_and_byte_ranges) {
  c::TraceNode a;
  a.run = id<RunId>();
  a.host = id<HostId>();
  a.boot = id<BootId>();
  a.producer = ProducerId(1);
  a.sequence = count<OwnerSeq>();
  a.id = id<TraceId>();
  a.stage = 5;
  a.stamp.host = a.host;
  a.stamp.boot = a.boot;
  auto b = a;
  b.id = id<TraceId>(2);
  b.sequence = count<OwnerSeq>(2);
  std::vector<c::TraceEdge> edges{
      {a.id, b.id, c::TraceEdgeKind::causes, c::CorrelationQuality::exact, ""}};
  BOOST_REQUIRE(c::validate_trace({a, b}, edges, c::Completeness::complete));
  edges.push_back({b.id, a.id, c::TraceEdgeKind::causes, c::CorrelationQuality::exact, ""});
  BOOST_CHECK(!c::validate_trace({a, b}, edges, c::Completeness::complete));
  c::PacketRef p;
  p.capture = id<c::CaptureId>();
  p.ordinal = 1;
  p.captured_length = 100;
  p.original_length = 100;
  p.payload_offset = 20;
  c::ByteAssociation link;
  link.packet = {p.capture, 1, 20, 60};
  link.message_span.begin = 0;
  link.message_span.end = 80;
  link.message_begin = 0;
  link.message_end = 40;
  link.quality = c::CorrelationQuality::exact;
  BOOST_REQUIRE(c::validate(link, p));
  link.packet.end = 101;
  BOOST_CHECK(!c::validate(link, p));
  link.packet.end = 60;
  link.encrypted = true;
  BOOST_CHECK(!c::validate(link, p));
}
BOOST_AUTO_TEST_CASE(chunks_crc_and_financial_group) {
  std::string text = "123456789";
  std::span<const std::uint8_t> raw(reinterpret_cast<const std::uint8_t *>(text.data()),
                                    text.size());
  BOOST_CHECK_EQUAL(wire::crc32c(raw), 0xe3069283U);
  wire::ChunkAssembly assembly(2, 16);
  auto key = id<CommandId>().bytes();
  auto hash = sha256(text).bytes;
  BOOST_REQUIRE(assembly.add(key, 1, 2, hash, raw.subspan(4)));
  BOOST_CHECK(!assembly.complete());
  BOOST_REQUIRE(assembly.add(key, 0, 2, hash, raw.first(4)));
  BOOST_REQUIRE(assembly.complete());
  BOOST_CHECK_EQUAL(assembly.complete().value().size(), 9);
  auto changed = raw.subspan(1, 4);
  BOOST_CHECK(!assembly.add(key, 0, 2, hash, changed));
  auto v = Rational::make(1, 3).value();
  auto posting =
      settle({v, CurrencyId(1)}, Rational::make(1, 100).value(), Rounding::nearest_ties_even);
  BOOST_REQUIRE(posting);
  c::EconomicExecutionGroup group;
  group.execution = id<ExecutionId>();
  group.child = id<ChildId>();
  group.version = 1;
  group.target = id<InstrumentId>();
  group.target_quantity = 2;
  group.cumulative_target_quantity = 2;
  group.postings.push_back({{2, group.target, QuantityDomain::contract},
                            {Rational::make(1).value(), group.target, AllocationPolicyId(1)},
                            "POSITION"});
  group.settlements.push_back(posting.value());
  BOOST_REQUIRE(c::validate(group));
  group.settlements[0].residual.amount = Rational{};
  BOOST_CHECK(!c::validate(group));
}
BOOST_AUTO_TEST_CASE(api_semantics_etag_cursor_and_clock_mapping) {
  auto loaded =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/bundle.json");
  BOOST_REQUIRE(loaded);
  const auto &foundation = *loaded.value()->foundation;
  auto request =
      read(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/api-request.json");
  c::ApiContext context;
  context.client = id<c::ClientId>(3);
  context.scope = "trade";
  context.idempotency_key = "same-key";
  context.client_request_id = "request";
  context.operation_resource = "POST /v1/instructions";
  const auto &host = foundation.configuration.hosts.front();
  context.monotonic_origin = {host.host, host.boot, 1, host.clock, c::ClockDomain::virtual_logical,
                              0,         {}};
  auto first = c::project_parent_request(request, context, foundation);
  BOOST_REQUIRE_MESSAGE(bool(first), (first ? std::string{} : first.error().code));
  auto position = request.find("\"127\"");
  BOOST_REQUIRE(position != std::string::npos);
  request.replace(position, 5, "\"127.000\"");
  auto same = c::project_parent_request(request, context, foundation);
  BOOST_REQUIRE(same);
  BOOST_CHECK(first.value().command.semantic_digest == same.value().command.semantic_digest);
  auto alternate = request;
  auto alias = alternate.find("LAB:ES:DEC26");
  BOOST_REQUIRE(alias != std::string::npos);
  for (const auto &i : foundation.catalog->definitions().instruments)
    if (i.aliases.front() == "LAB:ES:DEC26")
      alternate.replace(alias, 12, i.id.hex());
  auto equivalent = c::project_parent_request(alternate, context, foundation);
  BOOST_REQUIRE(equivalent);
  BOOST_CHECK(equivalent.value().command.semantic_digest == same.value().command.semantic_digest);
  auto guard = request;
  auto guard_at = guard.find("7001.00");
  BOOST_REQUIRE(guard_at != std::string::npos);
  guard.replace(guard_at, 7, "7001.01");
  auto snapped = c::project_parent_request(guard, context, foundation);
  BOOST_REQUIRE(snapped);
  BOOST_CHECK(snapped.value().command.semantic_digest == same.value().command.semantic_digest);
  auto independent_context = context;
  independent_context.client = id<c::ClientId>(551);
  auto independent = c::project_parent_request(request, independent_context, foundation);
  BOOST_REQUIRE(independent);
  auto fixture =
      read(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/core-command.json");
  const std::string digest_key = "\"normalized_digest\":\"";
  auto digest_at = fixture.find(digest_key);
  BOOST_REQUIRE(digest_at != std::string::npos);
  BOOST_CHECK_EQUAL(hash_hex(independent.value().command.semantic_digest),
                    fixture.substr(digest_at + digest_key.size(), 64));
  context.original_if_match = "\"original-strong-etag\"";
  auto changed = c::project_parent_request(request, context, foundation);
  BOOST_REQUIRE(changed);
  BOOST_CHECK(changed.value().command.semantic_digest != same.value().command.semantic_digest);
  auto tag = c::configuration_etag(first.value().normalized_semantics);
  BOOST_CHECK(tag == c::configuration_etag(same.value().normalized_semantics));
  PublicCursor latest{foundation.configuration.run, foundation.configuration.epoch,
                      count<ApiEventSeq>(3)};
  auto old = latest;
  old.sequence = count<ApiEventSeq>(1);
  BOOST_CHECK(!c::decode_cursor(c::encode_cursor(old), latest, 3));
  old.sequence = count<ApiEventSeq>(2);
  BOOST_CHECK(c::decode_cursor(c::encode_cursor(old), latest, 3));
  c::ClockStamp start{
      id<HostId>(), id<BootId>(),      1, count<ClockEpoch>(), c::ClockDomain::local_monotonic,
      100,          id<c::MappingId>()};
  auto end = start;
  end.host = id<HostId>(2);
  end.value_ns = 90;
  end.mapping = id<c::MappingId>(2);
  c::ClockMapping a{*start.mapping, start, start, 0, 1000, 10, 1, 1, "UTC", "NONE"};
  a.realtime.domain = c::ClockDomain::utc_realtime;
  a.realtime.value_ns = 1000;
  auto b = a;
  b.id = *end.mapping;
  b.monotonic = end;
  b.monotonic.value_ns = 100;
  b.realtime = end;
  b.realtime.domain = c::ClockDomain::utc_realtime;
  b.realtime.value_ns = 1000;
  auto mapped = c::mapped_interval(start, end, a, b);
  BOOST_REQUIRE(mapped.value);
  BOOST_CHECK_EQUAL(mapped.value->value(), -10);
  BOOST_CHECK_EQUAL(*mapped.uncertainty_ns, 22);
  end.domain = c::ClockDomain::virtual_logical;
  BOOST_CHECK(!c::mapped_interval(start, end, a, b).value);
}
BOOST_AUTO_TEST_CASE(snapshot_cut_scope_and_dispatch_uncertainty) {
  auto text =
      read(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/market-snapshot.json");
  text.pop_back();
  std::span<const std::uint8_t> bytes(reinterpret_cast<const std::uint8_t *>(text.data()),
                                      text.size());
  atlas::wire::ChannelCut cut{2, 1, 7, 1, 3};
  auto run = id<RunId>(90).bytes();
  BOOST_REQUIRE(atlas::wire::validate_market_snapshot(bytes, run, cut));
  cut.channel_epoch = 2;
  BOOST_CHECK(!atlas::wire::validate_market_snapshot(bytes, run, cut));
  CanonicalPacketKey key{id<RunId>(), ChannelId(1), count<ChannelEpoch>(), count<PacketSeq>()};
  std::array<std::uint8_t, 2> a{1, 2}, b{1, 3};
  BOOST_CHECK(c::compare_observations(key, key, a, a) == c::DuplicateClassification::equivalent);
  BOOST_CHECK(c::compare_observations(key, key, a, b) ==
              c::DuplicateClassification::integrity_failure);
  auto reset = key;
  reset.reset = count<ChannelEpoch>(2);
  BOOST_CHECK(c::compare_observations(key, reset, a, a) ==
              c::DuplicateClassification::different_key);
  c::DispatchToken authorization{id<RunId>(), id<BootId>(), 1, id<ReservationId>(), 1};
  BOOST_CHECK(c::may_start_child_frame(authorization, authorization, false));
  BOOST_CHECK(!c::may_start_child_frame(authorization, authorization, true));
  auto current = authorization;
  current.dispatch_fence_generation = 2;
  BOOST_CHECK(!c::may_start_child_frame(authorization, current, false));
  c::SendAttempt attempt;
  attempt.id = id<c::AttemptId>();
  attempt.intended_begin = 10;
  attempt.intended_end = 100;
  c::TransportOutcome outcome{attempt.id, c::TransportOutcomeKind::partial_possibly_sent,
                              std::pair<std::uint64_t, std::uint64_t>{10, 20}, 20, "partial write"};
  BOOST_CHECK(c::validate(outcome, attempt));
  outcome.kind = c::TransportOutcomeKind::zero_bytes_sent;
  BOOST_CHECK(!c::validate(outcome, attempt));
}

BOOST_AUTO_TEST_CASE(resource_multiplicity_and_large_report_rows) {
  c::PrimitiveResourceKey key{id<InstrumentId>(), 1, Side::sell, Price{100, id<InstrumentId>()}, 1};
  std::vector<c::ResourceConsumption> rows{{key, ContractQty::make(1).value()},
                                           {key, ContractQty::make(2).value()}};
  auto normalized = c::normalize_resources(rows);
  BOOST_REQUIRE(normalized);
  BOOST_CHECK_EQUAL(normalized.value().size(), 1);
  BOOST_CHECK_EQUAL(c::native_steps(normalized.value()[0].lots_per_bundle), 3);
  rows[1].lots_per_bundle = ShareQty::make(1).value();
  BOOST_CHECK(!c::normalize_resources(rows));
  atlas::wire::EconomicGroup group;
  group.execution_id = id<ExecutionId>().bytes();
  group.child_id = id<ChildId>().bytes();
  group.group_version = 1;
  group.instrument_id = id<InstrumentId>().bytes();
  group.target_quantity = 1;
  group.target_price = Rational::make(71).value();
  group.cumulative_target_quantity = 1;
  for (std::uint64_t i = 1; i <= 128; ++i)
    group.postings.value.push_back({id<InstrumentId>(i).bytes(), 1, group.target_price, 1});
  auto encoded = atlas::wire::encode(group);
  BOOST_REQUIRE(encoded);
  auto decoded = atlas::wire::decode_group(encoded.value());
  BOOST_REQUIRE(decoded);
  BOOST_CHECK_EQUAL(decoded.frame->postings.value.size(), 128);
  group.postings.value.push_back(group.postings.value[0]);
  BOOST_CHECK(!atlas::wire::encode(group));
}

BOOST_AUTO_TEST_CASE(correlation_proximity_is_not_exact_identity) {
  c::Correlation relation;
  relation.group = id<CommandId>(400);
  relation.quality = c::CorrelationQuality::ambiguous;
  relation.reason = "same-price/time candidates";
  relation.observable_fields = {"instrument_id", "price", "time_window"};
  relation.private_events.push_back({"EXECUTION", id<RunId>(), id<CommandId>(401)});
  relation.public_events.push_back({"EVENT", id<RunId>(), id<CommandId>(402)});
  relation.public_events.push_back({"EVENT", id<RunId>(), id<CommandId>(403)});
  BOOST_REQUIRE(c::validate(relation));
  relation.quality = c::CorrelationQuality::exact;
  BOOST_CHECK(!c::validate(relation));
  relation.observable_fields.push_back("execution_id");
  BOOST_CHECK(c::validate(relation));
  relation.quality = c::CorrelationQuality::unmatched;
  BOOST_CHECK(!c::validate(relation));
  relation.public_events.clear();
  BOOST_CHECK(c::validate(relation));
}

BOOST_AUTO_TEST_CASE(virtual_trace_completeness_is_separate_from_packet_capture) {
  c::RunResult result;
  result.run = id<RunId>();
  result.lifecycle = c::RunLifecycle::sealed;
  result.qualification = QualificationMode::correctness_only;
  result.packets = c::Completeness::unknown;
  result.traces = c::Completeness::complete;
  result.success = true;
  BOOST_REQUIRE(c::validate(result));
  result.packets = c::Completeness::complete;
  BOOST_CHECK(!c::validate(result));
  result.packets = c::Completeness::unknown;
  result.qualification = QualificationMode::overhead_control;
  BOOST_CHECK(!c::validate(result));
}

BOOST_AUTO_TEST_CASE(direct_candidates_have_no_fabricated_recipe_identity) {
  c::CandidateView candidate;
  candidate.target = id<InstrumentId>();
  candidate.side = Side::buy;
  candidate.theoretical_quote = Rational::make(1).value();
  candidate.displayed = {100, candidate.target};
  candidate.limit = {100, candidate.target};
  candidate.target_quantum = ContractQty::make(1).value();
  candidate.maximum_bundles = BundleCount::make(10).value();
  candidate.policy_version = 1;
  candidate.conflict = id<c::ConflictId>();
  candidate.kind = c::OpportunityKind::direct;
  candidate.actionability = c::Actionability::lab_native;
  c::BookViewRef view;
  view.instrument = candidate.target;
  view.domain = c::BookDomain::explicit_book;
  view.catalog = count<CatalogEpoch>();
  view.lineage_epoch = 1;
  view.version = 1;
  view.cut = {ChannelId(1), count<ChannelEpoch>(), count<PacketSeq>(), 0, 1};
  view.known_depth = 1;
  view.validity = c::Validity::valid;
  view.coverage.status = c::Coverage::complete;
  candidate.sources.push_back(view);
  candidate.consumption.push_back(
      {{candidate.target, 1, Side::sell, Price{100, candidate.target}, 1},
       ContractQty::make(1).value()});
  BOOST_REQUIRE(c::validate(candidate, {}));
  candidate.kind = c::OpportunityKind::local_derived;
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.recipe = RecipeId(1);
  candidate.recipe_version = 1;
  BOOST_CHECK(c::validate(candidate, {}));
  candidate.consumption[0].key.instrument = {};
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.consumption[0].key.instrument = candidate.target;
  // The composition chain: none at depth <= 1; at depth 2 one registered recipe per
  // level, outer recipe first, and only on local rows.
  candidate.composition_depth = 1;
  BOOST_CHECK(c::validate(candidate, {}));
  candidate.composed_recipes = {RecipeId(1)}; // a depth-one row carries no chain
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.composed_recipes.clear();
  candidate.composition_depth = 2;
  BOOST_CHECK(!c::validate(candidate, {})); // a composed row must state its chain
  candidate.composed_recipes = {RecipeId(1), RecipeId(47)};
  BOOST_CHECK(c::validate(candidate, {}));
  candidate.composed_recipes = {RecipeId(47), RecipeId(1)}; // outer recipe not first
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.composed_recipes = {RecipeId(1)}; // one level short of the depth
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.composed_recipes = {RecipeId(1), RecipeId(0)}; // unregistered inner recipe
  BOOST_CHECK(!c::validate(candidate, {}));
  candidate.composed_recipes = {RecipeId(1), RecipeId(47)};
  candidate.kind = c::OpportunityKind::direct; // only local rows compose
  BOOST_CHECK(!c::validate(candidate, {}));
}

BOOST_AUTO_TEST_CASE(proxy_and_zero_incumbents_do_not_consume_native_choice_slots) {
  c::PlanningResult proposal;
  proposal.status = c::SearchStatus::feasible_budget_limit;
  BOOST_CHECK(!c::validate(proposal));
  proposal.incumbent_validated = true;
  BOOST_CHECK(c::validate(proposal));
  proposal.proxy = c::ProxySelection{1, ShareQty::make(13500).value()};
  BOOST_CHECK(c::validate(proposal));
  proposal.status = c::SearchStatus::optimal_in_stated_universe;
  BOOST_CHECK(!c::validate(proposal));
  proposal.exhaustive = true;
  BOOST_CHECK(c::validate(proposal));
}

BOOST_AUTO_TEST_CASE(large_journal_inputs_are_complete_or_explicitly_incomplete) {
  auto fixture =
      read(std::filesystem::path(ATLAS_SOURCE_DIR) / "scenarios/shared/market-event.json");
  // Repeat a valid normalized delta inside the existing complete event. This is
  // serialization/fragmentation evidence, not an executed sequence of book updates.
  const auto start = fixture.find("{\"body\":{\"action\"");
  const auto next = fixture.find("},{\"body\":{\"authoritative\"", start);
  BOOST_REQUIRE(start != std::string::npos && next != std::string::npos);
  const auto delta = fixture.substr(start, next - start + 1);
  std::string records;
  for (unsigned i = 0; i < 400; ++i) {
    if (i)
      records += ',';
    records += delta;
  }
  fixture.replace(start, next - start + 1, records);
  fixture.pop_back();
  atlas::wire::JournalInput input;
  input.schema_kind = 1;
  input.canonical_json.value.assign(fixture.begin(), fixture.end());
  auto logical = atlas::wire::encode_journal_input(input);
  BOOST_REQUIRE(logical);
  BOOST_CHECK(logical.value().size() > 65536);
  atlas::wire::JournalRecord ordinary{1, id<CommandId>().bytes(), input};
  BOOST_CHECK(!atlas::wire::encode(ordinary));
  atlas::wire::JournalHeader header{
      1, id<RunId>().bytes(),   id<HostId>().bytes(), id<BootId>().bytes(),
      1, sha256("config").bytes};
  auto encoded_header = atlas::wire::encode(header);
  BOOST_REQUIRE(encoded_header);
  auto stream = encoded_header.value();
  const auto hash =
      sha256({reinterpret_cast<const char *>(logical.value().data()), logical.value().size()})
          .bytes;
  const auto count = static_cast<std::uint16_t>((logical.value().size() + 59999) / 60000);
  for (std::uint16_t index = 0; index < count; ++index) {
    const auto begin = static_cast<std::size_t>(index) * 60000;
    const auto end = std::min(begin + 60000, logical.value().size());
    atlas::wire::JournalFragment fragment;
    fragment.group_id = ordinary.record_id;
    fragment.group_version = 1;
    fragment.index = index;
    fragment.count = count;
    fragment.logical_type = 1;
    fragment.whole_hash = hash;
    fragment.fragment.value.assign(logical.value().begin() + static_cast<std::ptrdiff_t>(begin),
                                   logical.value().begin() + static_cast<std::ptrdiff_t>(end));
    auto frame = atlas::wire::encode(atlas::wire::JournalRecord{1, ordinary.record_id, fragment});
    BOOST_REQUIRE(frame);
    stream.insert(stream.end(), frame.value().begin(), frame.value().end());
    auto scanned = atlas::wire::export_journal(stream);
    if (index + 1 < count) {
      BOOST_CHECK(scanned.error == atlas::wire::Error::need_more);
      BOOST_CHECK(scanned.rows.empty());
    } else {
      BOOST_CHECK(scanned.error == atlas::wire::Error::none);
      BOOST_CHECK_EQUAL(scanned.rows.size(), 1);
    }
  }
}
