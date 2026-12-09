// R2 acceptance tests for canonical arbitration, events, books and status.
//
// Purpose and responsibilities
//   Cover MR-05 (A/B canonical application), MR-06 (reorder, loss and limits), MR-07
//   (complete events), MR-08 (report sequence and rank operations), MR-09 (domain and
//   status validity), MR-10 (identity and epochs) and the pure cursor and receipt
//   cases of MR-21, MR-22 and MR-24.
//
// Role in the architecture
//   These tests are the fake core owner. They drive `ReceiverReducer` through its real
//   entry points in an explicit application order, exactly as the component runner and
//   the eventual engine core will, and assert against independently authored expected
//   books, cuts, classifications and receipt evidence. Input bytes come from the
//   shared literal encoder, which is a second implementation of the wire layout.
//
// Ownership and assumptions
//   * No socket, no clock and no simulator process. Clock stamps are supplied by the
//     harness so timer behavior is deterministic and independent of wall time.
//   * The expected final books in this file were written by hand from the rank rules
//     in the specification; none is read back from the reducer under test.
#define BOOST_TEST_MODULE AtlasMarketDataNativeState
#include <atlas/core/config.hpp>
#include <atlas/market_data/receiver.hpp>
#include <boost/test/included/unit_test.hpp>

#include "native_vectors.hpp"
#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
using namespace atlas::market_data::vectors;
namespace c = atlas::contracts;

namespace {

// Committed catalog identities used by every vector in this file.
constexpr const char *kM01 = "01000000000000000100000000000000";
constexpr const char *kM02 = "01000000000000000200000000000000";
constexpr const char *kM03 = "01000000000000000300000000000000";
// The LAB wire counter of the instrument the single-instrument vectors use. The other
// two allowlisted instruments are exercised through the group-scoped status and the
// full-scope baseline replacement rather than by their own wire identity.
constexpr std::int32_t kWireM01 = 1;
// The owning energy incremental channel and its two auxiliary streams.
constexpr std::uint32_t kIncremental = 101, kDefinitions = 201, kSnapshots = 301;

// Parse one committed catalog identity.
InstrumentId id(const char *hex) { return InstrumentId::parse(hex).value(); }

// Load the committed publisher bundle's immutable catalog as a cold artifact.
std::shared_ptr<const Catalog> publisher_catalog() {
  static const auto bundle =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                         "scenarios/catalog-contract-v2/publisher/bundle.json");
  if (!bundle)
    BOOST_FAIL(std::string("publisher bundle unavailable: ") + bundle.error().code + " " +
               bundle.error().path + " " + bundle.error().detail);
  return bundle.value()->foundation->catalog;
}

// The fake core owner: it owns the store and reducer, assigns application order and
// supplies deterministic clock stamps.
//
// It deliberately exposes the same ports the real core will implement, so a test can
// observe exactly what the core would: classifications, invalidations, commits, trade
// callbacks, recovery requests, timer commands and faults.
struct FakeCore {
  std::shared_ptr<const NativeReferenceResolver> resolver;
  std::unique_ptr<BookStore> store;
  std::unique_ptr<ReceiverReducer> reducer;
  std::uint64_t receive_ordinal = 0;
  std::int64_t now_ns = 1'000'000;
  std::uint64_t id_counter = 0;

  // Build a fake core over the three committed energy instruments.
  //
  // `policy` selects the startup anchoring rule. `verified`, when supplied, names the
  // only instruments whose definitions are verified at construction; the others stay
  // unverified until `verify` records them, exactly as a definition loop that completes
  // after the first incremental packets would. `limits` lets a test shrink the reducer's
  // bounds, for example the successor store that also holds startup incrementals.
  explicit FakeCore(
      std::vector<InstrumentId> allowlist = {},
      ReceiverReducer::StartupPolicy policy = ReceiverReducer::StartupPolicy::midstream_snapshot,
      std::optional<std::vector<InstrumentId>> verified = std::nullopt,
      ReceiverReducer::Limits limits = {}) {
    if (allowlist.empty())
      allowlist = {id(kM01), id(kM02), id(kM03)};
    std::sort(allowlist.begin(), allowlist.end());
    NativeReferenceResolver::OwnerBinding owner;
    owner.incremental = ChannelId(kIncremental);
    owner.segment = SegmentId(1);
    owner.allowlist = allowlist;
    owner.explicit_depth = 10;
    auto created = NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {owner}, {});
    if (!created)
      BOOST_FAIL(std::string("resolver refused: ") + reference_error_name(created.error().error) +
                 " " + created.error().field);
    resolver = created.value();

    BookStore::Settings settings;
    settings.run = RunId::generated(9, 1).value();
    settings.channel = ChannelId(kIncremental);
    settings.epoch = ChannelEpoch::make(1).value();
    std::vector<BookStore::InstrumentAdmission> admissions;
    for (const auto &instrument : allowlist) {
      BookStore::InstrumentAdmission admission;
      admission.instrument = instrument;
      admission.definition_version = resolver->catalog().find(instrument)->definition_version;
      admission.explicit_depth = 10;
      admission.implied_depth =
          resolver->expected_implied_depth(instrument).value_or(std::uint16_t{0});
      admissions.push_back(admission);
    }
    auto built = BookStore::create(settings, admissions);
    if (!built)
      BOOST_FAIL(std::string("store refused: ") + book_error_name(built.error().error));
    store = std::move(built.value());

    ReceiverReducer::OwnerStreams streams;
    streams.incremental = ChannelId(kIncremental);
    streams.definition = ChannelId(kDefinitions);
    streams.snapshot = ChannelId(kSnapshots);
    streams.epoch = ChannelEpoch::make(1).value();
    streams.definition_interval_ns = 1'000'000'000;
    streams.snapshot_interval_ns = 1'000'000'000;
    auto made = ReceiverReducer::create(resolver, *store, streams, limits, policy, settings.run, 4);
    if (!made)
      BOOST_FAIL(std::string("reducer refused: ") + receiver_error_name(made.error().error));
    reducer = std::move(made.value());

    // Verify the definitions the rows depend on. A real run verifies them from the
    // definition feed; here the already tested resolver output is recorded directly so
    // the state tests exercise the reducer rather than re-testing R1.
    for (const auto &instrument : verified.value_or(allowlist))
      verify(instrument);
  }

  // Record one verified definition, as a completed definition loop would.
  void verify(InstrumentId instrument) {
    VerifiedDefinition definition;
    definition.instrument = instrument;
    definition.definition_version = resolver->catalog().find(instrument)->definition_version;
    definition.effective_policy = *resolver->effective_policy(instrument);
    definition.explicit_depth = 10;
    BOOST_REQUIRE(bool(reducer->record_definition(definition)));
  }

  // Report a provably complete definition loop to the reducer, which is what refreshes
  // definition freshness and republishes availability if every gate passes.
  ReducerOutput definition_loop_completed() {
    ReducerOutput output;
    reducer->loop_completed(ChannelId(kDefinitions), stamp(), output);
    return output;
  }

  // The reducer output of the most recent installation transaction.
  ReducerOutput installed;

  // Return a deterministic clock stamp and advance the harness clock.
  c::ClockStamp stamp(std::int64_t advance = 1000) {
    c::ClockStamp value;
    value.clock_id = 3;
    value.epoch = ClockEpoch::make(1).value();
    value.domain = c::ClockDomain::local_monotonic;
    value.value_ns = now_ns;
    now_ns += advance;
    return value;
  }

  // Deliver one datagram on one path and return the reducer's output.
  ReducerOutput deliver(const std::vector<std::uint8_t> &payload, std::uint32_t channel,
                        c::ObservationPath path = c::ObservationPath::a,
                        std::int64_t advance = 1000) {
    DatagramInput input;
    input.observation = c::ObservationId::generated(7, ++id_counter).value();
    input.raw_span = CommandId::generated(8, id_counter).value();
    input.receive_ordinal = ++receive_ordinal;
    input.channel = ChannelId(channel);
    input.epoch = ChannelEpoch::make(1).value();
    input.path = path;
    input.socket_generation = 1;
    input.payload = payload;
    input.applied_at = stamp(advance);
    return reducer->apply(input);
  }

  // Install an exact baseline through the reducer's single recovery transaction.
  //
  // This is the production installation path (`ReceiverReducer::install`), not a
  // shortcut: books, baselines, cursors and lineage are staged together, every retained
  // successor is replayed, and the result publishes only when every check passed. The
  // candidate carries no depth rows, so every side is installed empty with its tail
  // knowledge exactly as the full-scope replacement defines it. The output of the
  // transaction is kept in `installed` for tests that inspect it.
  void anchor(std::uint32_t packet, std::uint32_t message_ordinal, std::uint64_t event_ordinal,
              std::uint32_t cut_packet_message_count,
              const std::vector<std::pair<InstrumentId, std::uint32_t>> &baselines) {
    auto result = try_anchor(packet, message_ordinal, event_ordinal, cut_packet_message_count,
                             baselines, reducer->loss_generation());
    if (!result)
      BOOST_FAIL(std::string("install refused: ") + receiver_error_name(result.error().error) +
                 " " + result.error().field);
  }

  // Attempt one installation with an explicit frozen loss generation, returning the
  // reducer's verdict so refusal tests can inspect it.
  //
  // `depth` carries the candidate's normalized occupied levels; empty installs every side
  // empty.
  Result<ReceiverReducer::InstallOutcome, ReceiverFault>
  try_anchor(std::uint32_t packet, std::uint32_t message_ordinal, std::uint64_t event_ordinal,
             std::uint32_t cut_packet_message_count,
             std::vector<std::pair<InstrumentId, std::uint32_t>> baselines,
             std::uint64_t loss_generation, std::vector<BookOperation> depth = {}) {
    BaselineCandidate candidate;
    candidate.source = SnapshotSource::alrc;
    candidate.attempt = c::AttemptId::generated(9, ++id_counter).value();
    candidate.snapshot = c::SnapshotId::generated(9, id_counter).value();
    candidate.snapshot_sha256 = sha256("fake-core-anchor-" + std::to_string(id_counter));
    candidate.cut.channel = ChannelId(kIncremental);
    candidate.cut.epoch = ChannelEpoch::make(1).value();
    candidate.cut.packet = PacketSeq::make(packet).value();
    candidate.cut.message_ordinal = message_ordinal;
    candidate.cut.event_ordinal = event_ordinal;
    candidate.cut_packet_message_count = cut_packet_message_count;
    std::sort(baselines.begin(), baselines.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    candidate.baselines = std::move(baselines);
    candidate.depth = std::move(depth);
    candidate.loss_generation = loss_generation;
    installed = ReducerOutput{};
    return reducer->install(candidate, stamp(), installed);
  }

  // Return the full baseline map with every instrument never updated.
  std::vector<std::pair<InstrumentId, std::uint32_t>> zero_baselines() const {
    std::vector<std::pair<InstrumentId, std::uint32_t>> baselines;
    for (const auto &instrument : *resolver->allowlist(ChannelId(kIncremental)))
      baselines.emplace_back(instrument, 0u);
    return baselines;
  }

  // Return one instrument's current side, for independent book comparison.
  const BookSide &side(const char *instrument, c::BookDomain domain, Side which) const {
    const auto *state = store->state(id(instrument));
    BOOST_REQUIRE(state != nullptr);
    return state->sides[side_index(domain, which)];
  }
};

// One expected level, written by hand in the test's own terms.
struct ExpectedLevel {
  std::int64_t coefficient;
  std::int64_t quantity;
};

// Compare one side against an independently authored expected level array.
//
// Tail knowledge: every FakeCore book starts from `anchor`, which installs a full-scope
// recovery snapshot with no rows, so each side is proven empty (KNOWN_EMPTY). The
// specification's rank rules (§ rank operations: "a fully known shallow/empty side
// retains its known-empty suffix") keep that knowledge through inserts, changes and
// deletes on a side that was never depth capped, so the shallow sides below expect
// `tail_known_empty == true`. Earlier revisions expected false only because their
// anchor shortcut never installed the sides at all.
void expect_levels(const BookSide &side, const std::vector<ExpectedLevel> &expected,
                   bool tail_known_empty) {
  BOOST_REQUIRE_EQUAL(side.levels.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_EQUAL(side.levels[i].price.coefficient, expected[i].coefficient);
    BOOST_CHECK_EQUAL(side.levels[i].quantity, expected[i].quantity);
  }
  BOOST_CHECK_EQUAL(side.tail_known_empty, tail_known_empty);
}

// Build the mantissa of a scale-2 coefficient, as the publisher encodes it.
std::int64_t mantissa(std::int64_t coefficient) { return coefficient * 1'000'000'000LL; }

// Build one template 46 book message carrying the supplied rows.
std::vector<std::uint8_t> book_message(std::uint8_t indicator, const std::vector<BookRow> &rows) {
  return message(11, 46, book_body(100, indicator, rows));
}

// Build one template 48 trade message carrying the supplied rows.
std::vector<std::uint8_t> trade_message(std::uint8_t indicator, const std::vector<TradeRow> &rows) {
  return message(11, 48, trade_body(100, indicator, rows));
}

// Build one template 30 status message.
std::vector<std::uint8_t>
status_message(std::uint8_t indicator, std::optional<std::int32_t> security, std::uint8_t status) {
  return message(30, 30, status_body(100, "ENERGY", "CL", security, indicator, status));
}

} // namespace

// MR-07/MR-08: one complete event publishes exactly one generation, and no change is
// visible before the event-end bit.
BOOST_AUTO_TEST_CASE(single_complete_event_commits_once) {
  FakeCore core;
  // An exact baseline is required before any event may commit: a midstream receiver
  // cannot invent event ordinal one.
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  BOOST_REQUIRE(core.reducer->next_event_ordinal().has_value());
  BOOST_CHECK_EQUAL(*core.reducer->next_event_ordinal(), 8u);

  // Packet 11 carries a book message with no event end, then the event-end message.
  const auto first = core.deliver(
      datagram(11, 50, {book_message(0x04, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  // No commit before bit 7: the category-final bit 2 is only a boundary.
  BOOST_CHECK(first.commits.empty());
  BOOST_CHECK(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size() == 0);

  const auto second = core.deliver(
      datagram(12, 60, {trade_message(0x81, {{mantissa(7000), 3, kWireM01, 2}})}), kIncremental);
  BOOST_REQUIRE_EQUAL(second.commits.size(), 1u);
  const auto &generation = *second.commits.front();
  // The cut names the last message of the event and the anchored successor ordinal.
  BOOST_CHECK_EQUAL(generation.cut.packet.value(), 12u);
  BOOST_CHECK_EQUAL(generation.cut.message_ordinal, 0u);
  BOOST_CHECK_EQUAL(generation.cut.event_ordinal, 8u);
  BOOST_CHECK_EQUAL(generation.core_sequence.value(), 8u);
  // Exactly one canonical trade entry per accepted native entry key.
  BOOST_REQUIRE_EQUAL(second.trades.size(), 1u);
  BOOST_CHECK_EQUAL(second.trades.front().price.coefficient, 7000);
  BOOST_CHECK_EQUAL(second.trades.front().native_quantity, 3);
  BOOST_CHECK(second.trades.front().unit == QuantityDomain::contract);
  // Both rows belonged to one instrument's report domain: 1 then 2 from baseline zero.
  const auto *state = core.store->state(id(kM01));
  BOOST_REQUIRE(state != nullptr);
  BOOST_REQUIRE(state->report_baseline.has_value());
  BOOST_CHECK_EQUAL(state->report_baseline->value(), 2u);
  // The book change became visible only at the commit.
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
  // Instruments not named by the event keep their never-updated baseline.
  BOOST_CHECK(!core.store->state(id(kM02))->report_baseline.has_value());
  BOOST_CHECK_EQUAL(*core.reducer->next_event_ordinal(), 9u);
}

// MR-07: two complete events in one datagram produce two separate transactions, each
// with its own core sequence.
BOOST_AUTO_TEST_CASE(two_events_in_one_datagram) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto output = core.deliver(
      datagram(11, 50,
               {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}}),
                book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(output.commits.size(), 2u);
  BOOST_CHECK_EQUAL(output.commits.at(0)->cut.event_ordinal, 8u);
  BOOST_CHECK_EQUAL(output.commits.at(0)->cut.message_ordinal, 0u);
  BOOST_CHECK_EQUAL(output.commits.at(1)->cut.event_ordinal, 9u);
  BOOST_CHECK_EQUAL(output.commits.at(1)->cut.message_ordinal, 1u);
  // Independently expected final book: 6999 then 6998, strictly descending.
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}, {6998, 2}},
                true);
}

// MR-08: a completed event delivered in category report order [3,1,2] normalizes to a
// contiguous [1,2,3] once; [1,3] and a repeated 2 fail with no commit.
BOOST_AUTO_TEST_CASE(report_set_normalization) {
  {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    // The publisher assigns reports before category packing, so a trade carrying
    // report 3 may precede the quote rows carrying 1 and 2 inside one event.
    const auto output = core.deliver(
        datagram(11, 50,
                 {trade_message(0x01, {{mantissa(7000), 1, kWireM01, 3}}),
                  book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'},
                                      {mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_REQUIRE_EQUAL(output.commits.size(), 1u);
    BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 3u);
    // Each logical entry applied exactly once.
    expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}, {6998, 2}},
                  true);
    BOOST_CHECK_EQUAL(output.trades.size(), 1u);
  }
  {
    // A hole in the report set fails the event with no commit.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto output = core.deliver(
        datagram(11, 50,
                 {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'},
                                      {mantissa(6998), 2, kWireM01, 3, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(output.commits.size() <= 1u);
    BOOST_CHECK(!output.invalidations.empty());
    BOOST_CHECK(!output.requests.empty());
    // No partial record survives the failed event.
    BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
    BOOST_CHECK(!core.store->state(id(kM01))->report_baseline.has_value());
  }
  {
    // A repeated report number fails even though the set looks contiguous.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto output = core.deliver(
        datagram(11, 50,
                 {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'},
                                      {mantissa(6998), 2, kWireM01, 1, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  }
  {
    // A cross-event regression is a failure, not a duplicate: baseline 2 then report 2.
    FakeCore core;
    auto baselines = core.zero_baselines();
    for (auto &row : baselines)
      if (row.first == id(kM01))
        row.second = 2;
    core.anchor(10, 0, 7, 1, baselines);
    const auto output = core.deliver(
        datagram(11, 50, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 1, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 2u);
  }
  {
    // An incremental report of zero is always invalid; zero is only a baseline.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto output = core.deliver(
        datagram(11, 50, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 0, {}, 1, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    BOOST_CHECK(!core.store->state(id(kM01))->report_baseline.has_value());
  }
}

// MR-08: independently authored pre and post arrays for the rank operations, including
// full-depth insertion, repeated same-rank changes and a deletion revealing an unknown
// tail.
BOOST_AUTO_TEST_CASE(rank_operations) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  std::uint32_t report = 0;
  std::uint32_t packet = 10;
  // Apply one single-row event and require it to commit.
  const auto apply = [&](BookRow row) {
    row.security_id = kWireM01;
    row.report_sequence = ++report;
    const auto output =
        core.deliver(datagram(++packet, 50, {book_message(0x84, {row})}), kIncremental);
    return output;
  };
  // Build a fully known three-level buy side: 7000, 6999, 6998.
  BOOST_REQUIRE_EQUAL(apply({mantissa(7000), 5, 0, 0, {}, 1, 0, '0'}).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(apply({mantissa(6998), 3, 0, 0, {}, 2, 0, '0'}).commits.size(), 1u);
  // Insert at rank 2 shifts the deeper level down without creating a hole.
  BOOST_REQUIRE_EQUAL(apply({mantissa(6999), 4, 0, 0, {}, 2, 0, '0'}).commits.size(), 1u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{7000, 5}, {6999, 4}, {6998, 3}}, true);
  // A change at an existing rank with the matching price only changes the quantity.
  BOOST_REQUIRE_EQUAL(apply({mantissa(6999), 9, 0, 0, {}, 2, 1, '0'}).commits.size(), 1u);
  // A repeated same-rank change is legal and keeps one level.
  BOOST_REQUIRE_EQUAL(apply({mantissa(6999), 11, 0, 0, {}, 2, 1, '0'}).commits.size(), 1u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{7000, 5}, {6999, 11}, {6998, 3}}, true);
  // A delete shifts deeper known ranks up; this side was never depth capped, so the
  // known-empty suffix is not claimed by the test either way.
  BOOST_REQUIRE_EQUAL(apply({std::nullopt, std::nullopt, 0, 0, {}, 2, 2, '0'}).commits.size(), 1u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}, {6998, 3}},
                true);

  // A price move at the same rank is refused: it must be delete plus insert.
  {
    FakeCore moved;
    moved.anchor(10, 0, 7, 1, moved.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        moved
            .deliver(
                datagram(11, 50,
                         {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
                kIncremental)
            .commits.size(),
        1u);
    const auto output = moved.deliver(
        datagram(12, 50, {book_message(0x84, {{mantissa(6999), 5, kWireM01, 2, {}, 1, 1, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    // The refused event left the book exactly as it was.
    expect_levels(moved.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
  }
  // Zero size on a change is never an implicit delete.
  {
    FakeCore zero;
    zero.anchor(10, 0, 7, 1, zero.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        zero.deliver(
                datagram(11, 50,
                         {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
                kIncremental)
            .commits.size(),
        1u);
    const auto output = zero.deliver(
        datagram(12, 50, {book_message(0x84, {{mantissa(7000), 0, kWireM01, 2, {}, 1, 1, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    expect_levels(zero.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
  }
  // An insert that would create an unexplained hole is refused.
  {
    FakeCore hole;
    hole.anchor(10, 0, 7, 1, hole.zero_baselines());
    const auto output = hole.deliver(
        datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 3, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    BOOST_CHECK_EQUAL(hole.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  }
  // An insert that breaks the side's strict price order is refused.
  {
    FakeCore order;
    order.anchor(10, 0, 7, 1, order.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        order
            .deliver(
                datagram(11, 50,
                         {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
                kIncremental)
            .commits.size(),
        1u);
    const auto output = order.deliver(
        datagram(12, 50, {book_message(0x84, {{mantissa(7001), 5, kWireM01, 2, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
    expect_levels(order.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
  }
  // A delete at a nonexistent rank is refused rather than ignored.
  {
    FakeCore absent;
    absent.anchor(10, 0, 7, 1, absent.zero_baselines());
    const auto output = absent.deliver(
        datagram(11, 50,
                 {book_message(0x84, {{std::nullopt, std::nullopt, kWireM01, 1, {}, 1, 2, '0'}})}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
  }
}

// MR-09: explicit and disseminated-implied domains stay separate, no local-derived row
// appears, and a crossed pair is observable and flagged rather than repaired.
BOOST_AUTO_TEST_CASE(domain_separation_and_crossing) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // SP:LAB is not in this allowlist, so use CL:M01's own implied side, which the bound
  // scenario depth caps at one level.
  const auto output = core.deliver(
      datagram(11, 50,
               {book_message(0x84, {{mantissa(7001), 4, kWireM01, 1, {}, 1, 0, '0'},
                                    {mantissa(7000), 3, kWireM01, 2, {}, 1, 0, '1'},
                                    {mantissa(6990), 2, kWireM01, 3, {}, 1, 0, 'E'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(output.commits.size(), 1u);
  // Explicit 7001 bid versus explicit 7000 ask is crossed and stays observable.
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7001, 4}}, true);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7000, 3}}, true);
  const auto *state = core.store->state(id(kM01));
  BOOST_CHECK(state->explicit_crossed);
  // The implied domain carries its own level and is not crossed by the explicit one.
  expect_levels(core.side(kM01, c::BookDomain::disseminated_implied, Side::buy), {{6990, 2}}, true);
  BOOST_CHECK(!state->implied_crossed);
  // No local-derived row exists: that domain has no side in the fixed four-side table.
  for (const auto &side : state->sides)
    BOOST_CHECK(side.domain != c::BookDomain::local_derived);
  // The implied side's ceiling is the profile's implied level count as the publisher
  // declares it (two), not the native route depth: a second implied level is retained
  // and a third, beyond the declared GBI ceiling, is refused rather than retained.
  const auto second = core.deliver(
      datagram(12, 50, {book_message(0x84, {{mantissa(6989), 1, kWireM01, 4, {}, 2, 0, 'E'}})}),
      kIncremental);
  BOOST_CHECK(second.invalidations.empty());
  expect_levels(core.side(kM01, c::BookDomain::disseminated_implied, Side::buy),
                {{6990, 2}, {6989, 1}}, true);
  const auto refused = core.deliver(
      datagram(13, 50, {book_message(0x84, {{mantissa(6988), 1, kWireM01, 5, {}, 3, 0, 'E'}})}),
      kIncremental);
  BOOST_CHECK(!refused.invalidations.empty());
}

// MR-09: every documented status mapping, the group-scoped form, halt without depth
// repair and the expired-reopen refusal.
BOOST_AUTO_TEST_CASE(status_normalization_and_permissions) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  std::uint32_t packet = 10;
  // Apply one status-only event scoped to one instrument.
  const auto apply_status = [&](std::uint8_t code, std::optional<std::int32_t> security) {
    return core.deliver(datagram(++packet, 50, {status_message(0x80, security, code)}),
                        kIncremental);
  };
  struct Expectation {
    std::uint8_t code;
    TradingState state;
    bool order_permission;
  };
  // Independently authored mapping table, from the specification's §7.2 list.
  const std::vector<Expectation> table{
      {4, TradingState::closed, false},   {21, TradingState::preopen, false},
      {17, TradingState::open, true},     {2, TradingState::halted, false},
      {20, TradingState::unknown, false}, {15, TradingState::unknown, false},
      {24, TradingState::unknown, false}, {25, TradingState::unknown, false},
      {26, TradingState::unknown, false}, {201, TradingState::unknown, false},
      {202, TradingState::unknown, false}};
  for (const auto &row : table) {
    const auto output = apply_status(row.code, kWireM01);
    BOOST_REQUIRE_MESSAGE(output.commits.size() == 1u,
                          "status " << int(row.code) << " did not commit");
    const auto *state = core.store->state(id(kM01));
    BOOST_CHECK_MESSAGE(state->trading_state == row.state, "status " << int(row.code));
    BOOST_CHECK_MESSAGE(state->order_permission == row.order_permission,
                        "status " << int(row.code));
    // Non-OPEN states disable both permissions.
    if (row.state != TradingState::open)
      BOOST_CHECK(!state->implication_permission);
    // A status-only event allocates no report number.
    BOOST_CHECK(!state->report_baseline.has_value());
  }
  // NoChange retains the prior trading state rather than normalizing to a new one.
  BOOST_REQUIRE_EQUAL(apply_status(17, kWireM01).commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(apply_status(103, kWireM01).commits.size(), 1u);
  BOOST_CHECK(core.store->state(id(kM01))->trading_state == TradingState::open);
  // An undocumented enum value is a material error, not a conservative normalization.
  const auto undocumented = apply_status(99, kWireM01);
  BOOST_CHECK(!undocumented.invalidations.empty());

  // An absent SecurityID is a group/asset-scoped status applying to the whole known
  // scope, which here is all three allowlisted CL instruments.
  {
    FakeCore scoped;
    scoped.anchor(10, 0, 7, 1, scoped.zero_baselines());
    const auto output =
        scoped.deliver(datagram(11, 50, {status_message(0x80, std::nullopt, 17)}), kIncremental);
    BOOST_REQUIRE_EQUAL(output.commits.size(), 1u);
    for (const char *instrument : {kM01, kM02, kM03})
      BOOST_CHECK(scoped.store->state(id(instrument))->trading_state == TradingState::open);
  }
  // Halt preserves last depth diagnostically and does not repair it on reopen.
  {
    FakeCore halted;
    halted.anchor(10, 0, 7, 1, halted.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        halted
            .deliver(
                datagram(11, 50,
                         {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
                kIncremental)
            .commits.size(),
        1u);
    BOOST_REQUIRE_EQUAL(
        halted.deliver(datagram(12, 50, {status_message(0x80, kWireM01, 2)}), kIncremental)
            .commits.size(),
        1u);
    // Depth is retained while trading permission is withdrawn.
    expect_levels(halted.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
    BOOST_CHECK(!halted.store->state(id(kM01))->order_permission);
    BOOST_REQUIRE_EQUAL(
        halted.deliver(datagram(13, 50, {status_message(0x80, kWireM01, 17)}), kIncremental)
            .commits.size(),
        1u);
    // Entering OPEN does not itself repair or clear the retained depth.
    expect_levels(halted.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
    BOOST_CHECK(halted.store->state(id(kM01))->order_permission);
  }
  // EXPIRED cannot reopen within the same immutable lifecycle.
  {
    FakeCore expired;
    expired.anchor(10, 0, 7, 1, expired.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        expired.deliver(datagram(11, 50, {status_message(0x80, kWireM01, 18)}), kIncremental)
            .commits.size(),
        1u);
    BOOST_CHECK(expired.store->state(id(kM01))->trading_state == TradingState::expired);
    const auto reopened =
        expired.deliver(datagram(12, 50, {status_message(0x80, kWireM01, 17)}), kIncremental);
    BOOST_CHECK(!reopened.invalidations.empty());
    BOOST_CHECK(expired.store->state(id(kM01))->trading_state == TradingState::expired);
  }
  // SecurityTradingEvent values outside zero are material unsupported behavior.
  {
    FakeCore event;
    event.anchor(10, 0, 7, 1, event.zero_baselines());
    const auto output = event.deliver(
        datagram(11, 50,
                 {message(30, 30, status_body(100, "ENERGY", "CL", kWireM01, 0x80, 17, 0, 5))}),
        kIncremental);
    BOOST_CHECK(!output.invalidations.empty());
  }
}

// MR-05: A-first and B-first permutations and repeated same-path copies produce
// identical final books and cuts, each logical entry applies once, and both physical
// observations persist.
BOOST_AUTO_TEST_CASE(ab_canonical_application) {
  const auto packets = [] {
    return std::vector<std::vector<std::uint8_t>>{
        datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
        datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})})};
  }();

  // Independently expected result for every permutation: two levels, cut at 12/0/9.
  const auto check = [&](FakeCore &core) {
    expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}, {6999, 4}},
                  true);
    BOOST_REQUIRE(core.reducer->committed_cut().has_value());
    BOOST_CHECK_EQUAL(core.reducer->committed_cut()->packet.value(), 12u);
    BOOST_CHECK_EQUAL(core.reducer->committed_cut()->event_ordinal, 9u);
    BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 2u);
  };

  {
    // A first, then the identical B copy of each packet.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    std::size_t commits = 0;
    for (const auto &packet : packets) {
      const auto a = core.deliver(packet, kIncremental, c::ObservationPath::a);
      commits += a.commits.size();
      BOOST_REQUIRE_EQUAL(a.selections.size(), 1u);
      BOOST_CHECK(a.selections.front().classification == SelectionClass::selected);
      const auto b = core.deliver(packet, kIncremental, c::ObservationPath::b);
      // The second copy has no second decode effect, event, report or trade volume.
      BOOST_CHECK(b.commits.empty());
      BOOST_REQUIRE_EQUAL(b.selections.size(), 1u);
      BOOST_CHECK(b.selections.front().classification == SelectionClass::equivalent);
      BOOST_CHECK(b.selections.front().comparison == ComparisonClass::exact_equal);
      // Both physical observations persist and link to each other.
      BOOST_REQUIRE(b.selections.front().compared.has_value());
      BOOST_CHECK(*b.selections.front().compared == a.selections.front().observation);
    }
    BOOST_CHECK_EQUAL(commits, 2u);
    check(core);
    // Both paths recorded their own receipts; neither inflated the other's.
    const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
    BOOST_REQUIRE(cursors != nullptr);
    BOOST_CHECK_EQUAL(cursors->path_a_receipts, 2u);
    BOOST_CHECK_EQUAL(cursors->path_b_receipts, 2u);
  }
  {
    // B first, then A: the canonical outcome is identical.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    for (const auto &packet : packets) {
      core.deliver(packet, kIncremental, c::ObservationPath::b);
      core.deliver(packet, kIncremental, c::ObservationPath::a);
    }
    check(core);
  }
  {
    // Repeated copies on one path are equivalent, never reapplied.
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    for (const auto &packet : packets) {
      core.deliver(packet, kIncremental, c::ObservationPath::a);
      core.deliver(packet, kIncremental, c::ObservationPath::a);
      core.deliver(packet, kIncremental, c::ObservationPath::a);
    }
    check(core);
  }
}

// MR-05: equal key with different bytes is an integrity fault, including a late copy
// arriving after the commit. Differing SendingTime alone is enough, because the
// comparison region is the entire payload.
BOOST_AUTO_TEST_CASE(integrity_conflict_on_differing_bytes) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto original =
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})});
  // Same canonical key, different SendingTime: the bytes differ, so this is disputed
  // provenance rather than a duplicate.
  const auto altered =
      datagram(11, 51, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})});
  BOOST_REQUIRE_EQUAL(core.deliver(original, kIncremental, c::ObservationPath::a).commits.size(),
                      1u);
  const auto conflict = core.deliver(altered, kIncremental, c::ObservationPath::b);
  BOOST_REQUIRE_EQUAL(conflict.selections.size(), 1u);
  BOOST_CHECK(conflict.selections.front().classification == SelectionClass::conflict);
  BOOST_CHECK(conflict.selections.front().comparison == ComparisonClass::different);
  BOOST_CHECK(!conflict.invalidations.empty());
  // Repeated conflicts remain failed until an explicit owner restart or barrier.
  BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::failed);
  // The previously published generation stays in history; the earlier commit is not
  // concealed, and no attempt is made to undo it.
  BOOST_CHECK(core.reducer->committed_cut().has_value());
  BOOST_CHECK(!conflict.faults.empty());
  BOOST_CHECK_EQUAL(receiver_error_name(conflict.faults.front().error), "INTEGRITY_CONFLICT");
}

// MR-06: a hole repaired inside the window causes no snapshot and one eventual event;
// an unrepaired hole invalidates the group and requests recovery.
BOOST_AUTO_TEST_CASE(reorder_repair_and_expiry) {
  {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    // Packet 12 arrives before 11 and is buffered; views go STALE immediately.
    const auto future = core.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_REQUIRE_EQUAL(future.selections.size(), 1u);
    BOOST_CHECK(future.selections.front().classification == SelectionClass::future_buffered);
    BOOST_CHECK(future.commits.empty());
    BOOST_REQUIRE(!future.invalidations.empty());
    BOOST_CHECK(future.invalidations.front().validity == c::Validity::stale);
    // A nonextending repair deadline was armed at the first evidence of the hole.
    BOOST_REQUIRE(!future.timers.empty());
    BOOST_CHECK(future.timers.front().kind == TimerKind::ab_repair);
    BOOST_CHECK(future.timers.front().arm);
    const auto repair_timer = future.timers.front().timer;

    // Packet 11 repairs the hole; both packets then commit in order with no snapshot.
    const auto repaired = core.deliver(
        datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK_EQUAL(repaired.commits.size(), 2u);
    BOOST_CHECK(repaired.requests.empty());
    // The repair timer is cancelled because the hole no longer exists.
    const auto cancelled = std::find_if(
        repaired.timers.begin(), repaired.timers.end(),
        [&](const TimerCommand &command) { return command.timer == repair_timer && !command.arm; });
    BOOST_CHECK(cancelled != repaired.timers.end());
    expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}, {6999, 4}},
                  true);
    // Receipt evidence shows both packets actually arrived and the prefix advanced.
    const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
    BOOST_CHECK_EQUAL(*cursors->highest_received_sequence, 12u);
  }
  {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto future = core.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
        kIncremental);
    BOOST_REQUIRE(!future.timers.empty());
    const auto armed = future.timers.front();
    // Firing exactly at the deadline expires the window: the owning incremental group
    // is invalidated and snapshot recovery begins, because a packet hole has unknown
    // instrument scope.
    TimerFired fired;
    fired.timer = armed.timer;
    fired.kind = TimerKind::ab_repair;
    fired.channel = ChannelId(kIncremental);
    fired.epoch = ChannelEpoch::make(1).value();
    fired.processing_generation = armed.processing_generation;
    fired.scheduled = armed.deadline;
    fired.fired = armed.deadline;
    const auto expiry = core.reducer->apply(fired);
    BOOST_REQUIRE(!expiry.invalidations.empty());
    BOOST_CHECK(expiry.invalidations.front().validity == c::Validity::invalid);
    BOOST_REQUIRE_EQUAL(expiry.requests.size(), 1u);
    // Recovery is requested for the full owner allowlist, never a subset.
    BOOST_CHECK_EQUAL(expiry.requests.front().scope.size(), 3u);
    BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::snapshot_pending);
    // A timer that fires before its deadline is rejected without satisfying the gap.
    TimerFired early = fired;
    early.fired.value_ns = armed.deadline.value_ns - 1;
    const auto rejected = core.reducer->apply(early);
    BOOST_REQUIRE(!rejected.faults.empty());
    BOOST_CHECK_EQUAL(receiver_error_name(rejected.faults.front().error), "EARLY_TIMER");
  }
}

// MR-06: an ingress-loss latch is visible to the core even when no descriptor fits, and
// it fences the owning group and requests recovery.
BOOST_AUTO_TEST_CASE(ingress_loss_latch) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  IngressFault loss;
  loss.all_selected = false;
  loss.channel = ChannelId(kIncremental);
  loss.epoch = ChannelEpoch::make(1).value();
  loss.loss_generation = 1;
  loss.receive_ordinal = 42;
  loss.lost_observations = 3;
  loss.highest_header_observed = 11;
  loss.observed_at = core.stamp();
  loss.reason = "POOL_FULL";
  const auto output = core.reducer->apply(loss);
  BOOST_REQUIRE(!output.invalidations.empty());
  BOOST_CHECK(output.invalidations.front().validity == c::Validity::invalid);
  BOOST_REQUIRE_EQUAL(output.requests.size(), 1u);
  BOOST_CHECK_EQUAL(output.requests.front().loss_generation, 1u);
  BOOST_CHECK_EQUAL(core.reducer->loss_generation(), 1u);
  // A readable but unverified header is recorded separately and is never a receipt.
  const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
  BOOST_REQUIRE(cursors->highest_header_observed.has_value());
  BOOST_CHECK_EQUAL(*cursors->highest_header_observed, 11u);
  BOOST_CHECK(!cursors->highest_received_sequence.has_value());
  BOOST_CHECK_EQUAL(cursors->received_prefix, 0u);
  // An installation frozen at the old generation cannot be installed over a newer loss.
  auto refused = core.try_anchor(20, 0, 20, 1, core.zero_baselines(), 0);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(receiver_error_name(refused.error().error), "INGRESS_LOSS");
}

// MR-10/MR-21: midstream initialization seeds a processing cursor without inventing
// receipts, and refuses to commit before an exact anchor exists.
BOOST_AUTO_TEST_CASE(midstream_initialization_and_receipt_honesty) {
  FakeCore core;
  // First verified incremental packet 800 with no anchor: state stays unanchored and
  // no event may commit even though the datagram carries an end bit.
  const auto first = core.deliver(
      datagram(800, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(first.commits.empty());
  // §6.3 MIDSTREAM_SNAPSHOT: the packet is buffered as a bounded successor and ALRC is
  // requested without an after_cut, because no complete cut exists yet.
  BOOST_REQUIRE_EQUAL(first.requests.size(), 1u);
  BOOST_CHECK(!first.requests.front().after_cut.has_value());
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(!core.reducer->next_event_ordinal().has_value());
  const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
  BOOST_REQUIRE(cursors != nullptr);
  // Processing seeded at 800; the unknown receipt prefix 1..799 is recorded and the
  // received prefix stays zero, not 799.
  BOOST_REQUIRE(cursors->processing_next.has_value());
  BOOST_CHECK_EQUAL(*cursors->processing_next, 801u);
  BOOST_CHECK_EQUAL(cursors->received_prefix, 0u);
  BOOST_REQUIRE_EQUAL(cursors->unknown_ranges.size(), 1u);
  BOOST_CHECK_EQUAL(cursors->unknown_ranges.front().first, 1u);
  BOOST_CHECK_EQUAL(cursors->unknown_ranges.front().second, 799u);
  BOOST_CHECK_EQUAL(*cursors->highest_received_sequence, 800u);

  // The specification's §8.1.2 anchor: ALRC cut (802,0,70) with k=1 and baselines
  // A=5 / B=0 / C=2 covers the prefix, resumes processing at 803 with next event 71.
  std::vector<std::pair<InstrumentId, std::uint32_t>> baselines{
      {id(kM01), 5}, {id(kM02), 0}, {id(kM03), 2}};
  std::sort(baselines.begin(), baselines.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  core.anchor(802, 0, 70, 1, baselines);
  BOOST_CHECK_EQUAL(*core.reducer->next_event_ordinal(), 71u);
  BOOST_CHECK_EQUAL(*core.reducer->cursors(ChannelId(kIncremental))->processing_next, 803u);
  // A snapshot alone never advances receipt evidence or fills the missing prefix.
  BOOST_CHECK_EQUAL(core.reducer->cursors(ChannelId(kIncremental))->received_prefix, 0u);
  BOOST_CHECK_EQUAL(*core.reducer->cursors(ChannelId(kIncremental))->highest_received_sequence,
                    800u);
  // Receiving event 71 in packet 803 applies A report 6 exactly once.
  const auto resumed = core.deliver(
      datagram(803, 70, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 6, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(resumed.commits.size(), 1u);
  BOOST_CHECK_EQUAL(resumed.commits.front()->cut.event_ordinal, 71u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 6u);
  // The untouched instruments keep exactly the installed baselines, with no merge.
  BOOST_CHECK(!core.store->state(id(kM02))->report_baseline.has_value());
  BOOST_CHECK_EQUAL(core.store->state(id(kM03))->report_baseline->value(), 2u);
  // Receipt evidence still reports the real holes rather than the covered state.
  BOOST_CHECK_EQUAL(core.reducer->cursors(ChannelId(kIncremental))->received_prefix, 0u);
}

// MR-24: a snapshot-covered packet delivered late after installation adds receipt
// evidence now, with no market effect and no endless recovery.
BOOST_AUTO_TEST_CASE(covered_late_copies) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // Install a snapshot covering through packet 12 while packet 11 was never received.
  core.anchor(12, 1, 9, 2, core.zero_baselines());
  BOOST_CHECK_EQUAL(*core.reducer->cursors(ChannelId(kIncremental))->processing_next, 13u);

  // The absent packet 11 arrives afterwards with no cached comparison bytes.
  const auto late = core.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(late.selections.size(), 1u);
  BOOST_CHECK(late.selections.front().classification == SelectionClass::covered_late_unverifiable);
  BOOST_CHECK(late.selections.front().comparison == ComparisonClass::unavailable);
  // A covered first late observation has no invented chosen-copy identity.
  BOOST_CHECK(!late.selections.front().chosen.has_value());
  // Coverage remains authoritative, so this case alone neither invalidates nor
  // triggers another recovery.
  BOOST_CHECK(late.commits.empty());
  BOOST_CHECK(late.requests.empty());
  BOOST_CHECK(late.invalidations.empty());
  // It does add receipt evidence now.
  const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
  BOOST_CHECK_EQUAL(*cursors->highest_received_sequence, 11u);
  BOOST_CHECK_EQUAL(cursors->received_prefix, 0u);
}

// MR-10: the three delivery streams keep independent cursors, so equal sequence one on
// each stream is three distinct canonical identities.
BOOST_AUTO_TEST_CASE(independent_stream_identities) {
  FakeCore core;
  const auto book =
      datagram(1, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})});
  const auto snapshot = datagram(
      1, 50,
      {message(59, 52,
               snapshot_body(802, 1, kWireM01, 5, 100, 17, {{mantissa(7000), 5, 1, '0'}}))});
  const auto definition = datagram(1, 50, {message(224, 54, future_definition_body({}))});
  const auto incremental = core.deliver(book, kIncremental);
  const auto snapshots = core.deliver(snapshot, kSnapshots);
  const auto definitions = core.deliver(definition, kDefinitions);
  // Each stream produced its own selection with its own channel in the packet key.
  BOOST_REQUIRE_EQUAL(incremental.selections.size(), 1u);
  BOOST_REQUIRE_EQUAL(snapshots.selections.size(), 1u);
  BOOST_REQUIRE_EQUAL(definitions.selections.size(), 1u);
  BOOST_CHECK_EQUAL(incremental.selections.front().packet.channel.value(), kIncremental);
  BOOST_CHECK_EQUAL(snapshots.selections.front().packet.channel.value(), kSnapshots);
  BOOST_CHECK_EQUAL(definitions.selections.front().packet.channel.value(), kDefinitions);
  // All three carry sequence one in their own domain and are distinct identities.
  for (const auto *output : {&incremental, &snapshots, &definitions})
    BOOST_CHECK_EQUAL(output->selections.front().packet.sequence.value(), 1u);
  // Each stream's cursors advanced independently.
  for (std::uint32_t channel : {kIncremental, kSnapshots, kDefinitions}) {
    const auto *cursors = core.reducer->cursors(ChannelId(channel));
    BOOST_REQUIRE(cursors != nullptr);
    BOOST_CHECK_EQUAL(*cursors->highest_received_sequence, 1u);
    BOOST_CHECK_EQUAL(cursors->received_prefix, 1u);
  }
  // A datagram on an unbound channel refuses before any canonical identity exists.
  DatagramInput unbound;
  unbound.observation = c::ObservationId::generated(7, 999).value();
  unbound.channel = ChannelId(104);
  unbound.epoch = ChannelEpoch::make(1).value();
  unbound.payload = book;
  unbound.applied_at = core.stamp();
  const auto refused = core.reducer->apply(unbound);
  BOOST_CHECK(refused.selections.empty());
  BOOST_REQUIRE(!refused.faults.empty());
  BOOST_CHECK_EQUAL(receiver_error_name(refused.faults.front().error), "UNBOUND_FLOW");
  // A datagram with the wrong channel epoch likewise refuses.
  DatagramInput wrong_epoch = unbound;
  wrong_epoch.channel = ChannelId(kIncremental);
  wrong_epoch.epoch = ChannelEpoch::make(2).value();
  const auto epoch_refused = core.reducer->apply(wrong_epoch);
  BOOST_CHECK(epoch_refused.selections.empty());
  BOOST_REQUIRE(!epoch_refused.faults.empty());
  BOOST_CHECK_EQUAL(receiver_error_name(epoch_refused.faults.front().error), "UNBOUND_FLOW");
}

// MR-07: an unsupported MatchEventIndicator bit rejects the event and fences the group.
BOOST_AUTO_TEST_CASE(unsupported_indicator_bits) {
  for (std::uint8_t bit :
       {std::uint8_t{0x02}, std::uint8_t{0x08}, std::uint8_t{0x20}, std::uint8_t{0x40}}) {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto output =
        core.deliver(datagram(11, 50,
                              {book_message(static_cast<std::uint8_t>(0x80 | bit),
                                            {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
                     kIncremental);
    BOOST_CHECK(output.commits.size() <= 1u);
    BOOST_REQUIRE_MESSAGE(!output.invalidations.empty(), "bit " << int(bit) << " was accepted");
    BOOST_CHECK(!output.requests.empty());
    // No partial record survives.
    BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  }
}

// MR-07: a missing event end leaves nothing visible, and the event timeout then fences
// the group and requests recovery.
BOOST_AUTO_TEST_CASE(event_timeout_without_end_marker) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto opened = core.deliver(
      datagram(11, 50, {book_message(0x04, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(opened.commits.empty());
  const auto armed =
      std::find_if(opened.timers.begin(), opened.timers.end(), [](const TimerCommand &command) {
        return command.kind == TimerKind::event_timeout && command.arm;
      });
  BOOST_REQUIRE(armed != opened.timers.end());
  TimerFired fired;
  fired.timer = armed->timer;
  fired.kind = TimerKind::event_timeout;
  fired.channel = ChannelId(kIncremental);
  fired.epoch = ChannelEpoch::make(1).value();
  fired.scheduled = armed->deadline;
  fired.fired = armed->deadline;
  const auto expiry = core.reducer->apply(fired);
  BOOST_REQUIRE(!expiry.invalidations.empty());
  BOOST_CHECK(!expiry.requests.empty());
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  // A second firing of the now cancelled timer is recorded with no further effect.
  const auto stale = core.reducer->apply(fired);
  BOOST_CHECK(stale.invalidations.empty());
}

// MR-14 (pure part): a run barrier arms every required auxiliary freshness deadline at
// START even when no packet ever arrives, and STOP seals without a synthetic end.
BOOST_AUTO_TEST_CASE(run_barriers) {
  FakeCore core;
  RunBarrier start;
  start.barrier = CommandId::generated(5, 1).value();
  start.start = true;
  start.reason = "COMPONENT_START";
  const auto started = core.reducer->apply(start);
  // Both auxiliary streams got a freshness deadline; the incremental stream does not
  // use loop freshness.
  BOOST_CHECK_EQUAL(started.timers.size(), 2u);
  for (const auto &command : started.timers) {
    BOOST_CHECK(command.kind == TimerKind::auxiliary_freshness);
    BOOST_CHECK(command.arm);
    // Three times the manifest interval of one second.
    BOOST_CHECK_EQUAL(command.deadline.value_ns, 3'000'000'000);
  }
  BOOST_CHECK(core.reducer->validity() == c::Validity::invalid);
  BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::unsynchronized);

  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // Open an event, then stop: the partial event is discarded without an invented end.
  core.deliver(
      datagram(11, 50, {book_message(0x04, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  RunBarrier stop;
  stop.barrier = CommandId::generated(5, 2).value();
  stop.start = false;
  stop.reason = "COMPONENT_STOP";
  const auto stopped = core.reducer->apply(stop);
  BOOST_REQUIRE(!stopped.invalidations.empty());
  BOOST_CHECK(!stopped.invalidations.front().available);
  BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::failed);
  // New admission is refused after the stop.
  const auto after = core.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(after.commits.empty());
  BOOST_REQUIRE(!after.faults.empty());
}

// MR-06: an exhausted reorder window invalidates and recovers instead of growing.
BOOST_AUTO_TEST_CASE(reorder_bound_exhaustion) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // A tiny reorder bound is not configurable through the reducer, so fill the default
  // packet bound by delivering enough distinct future sequences.
  std::size_t buffered = 0;
  bool exhausted = false;
  for (std::uint32_t sequence = 12; sequence < 12 + 300 && !exhausted; ++sequence) {
    const auto output = core.deliver(
        datagram(
            sequence, 50,
            {book_message(0x84, {{mantissa(7000), 5, kWireM01, sequence - 10, {}, 1, 0, '0'}})}),
        kIncremental);
    if (!output.faults.empty() &&
        std::string(receiver_error_name(output.faults.front().error)) == "BOUND_EXCEEDED") {
      exhausted = true;
      BOOST_CHECK(!output.invalidations.empty());
      BOOST_CHECK(!output.requests.empty());
    } else if (!output.selections.empty() &&
               output.selections.front().classification == SelectionClass::future_buffered)
      ++buffered;
  }
  BOOST_CHECK(exhausted);
  // The window held exactly its admitted packet bound before refusing.
  BOOST_CHECK_EQUAL(buffered, 256u);
}

// --- Late definitions and discarded material rows (receiver definition-gap fix) ---
//
// Field defect: the simulator admitted a t=0 SELL 5@70.00 on CL:M03 and published its
// incremental packet before the receiver had verified M03's definition. The receiver
// discarded that event with DEFINITION_MISSING but requested no recovery, so a later
// event republished M03 VALID/LIVE with an empty book.
//
// Two rules of the specification now apply. §5: "at startup buffer incrementals within
// successor bounds while definitions are unresolved", so a FROM_PACKET_ONE receiver holds
// such rows and builds the t=0 book once the loop completes. §5/§6.4: any material event
// that is nevertheless discarded ("unknown updates invalidate the whole event and
// identifiable scope"; "known scoped failures use the conservative whole-group recovery
// baseline before subsequent event commits resume") leaves an unrecovered gap that keeps
// the owner unavailable until a recovery covering the discarded packet installs. The
// expected books below are written by hand from each scenario.

namespace {

// The LAB wire counter of CL:M03, the instrument whose definition arrives late.
constexpr std::int32_t kWireM03 = 3;

// Build one normalized snapshot level for a recovery candidate, in the test's terms.
BookOperation snapshot_level(const FakeCore &core, const char *instrument, Side side,
                             std::int64_t coefficient, std::int64_t quantity,
                             std::uint32_t report) {
  BookOperation level;
  level.instrument = id(instrument);
  level.domain = c::BookDomain::explicit_book;
  level.side = side;
  level.action = c::BookOperation::upsert_price;
  level.price = core.resolver->price(id(instrument), mantissa(coefficient)).value();
  level.quantity = quantity;
  level.sequence = InstrumentSeq::make(report).value();
  return level;
}

// Return whether `output` carries an INVALID withdrawal naming exactly `instruments` (an
// empty list means the whole channel) for `reason`.
bool invalidated(const ReducerOutput &output, const std::vector<InstrumentId> &instruments,
                 const std::string &reason) {
  return std::any_of(output.invalidations.begin(), output.invalidations.end(),
                     [&](const AvailabilityChange &change) {
                       return change.reason == reason && change.instruments == instruments &&
                              !change.available && change.validity == c::Validity::invalid;
                     });
}

// Compare one side's levels as (coefficient, quantity) pairs, ignoring tail knowledge,
// which depends on how the side was first established rather than on this fix.
void expect_prices(const BookSide &side, const std::vector<ExpectedLevel> &expected) {
  BOOST_REQUIRE_EQUAL(side.levels.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_EQUAL(side.levels[i].price.coefficient, expected[i].coefficient);
    BOOST_CHECK_EQUAL(side.levels[i].quantity, expected[i].quantity);
  }
}

} // namespace

// The field scenario under FROM_PACKET_ONE: the t=0 row for M03 arrives before any
// definition. It is held, not discarded, and applied once the definition loop completes,
// so the t=0 book is SELL 5 @ 70.00 and the owner becomes VALID/LIVE with it.
BOOST_AUTO_TEST_CASE(late_definition_rows_are_held_and_build_the_t0_book) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  const auto *m03 =
      core.resolver->resolve(ChannelId(kIncremental), InstrumentNamespace::lab, kWireM03);
  BOOST_REQUIRE(m03 != nullptr);
  BOOST_REQUIRE(m03->id == id(kM03));

  // Packet 1 (t=0): SELL 5 @ 70.00 on M03, a complete event, before any definition.
  const auto held = core.deliver(
      datagram(1, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM03, 1, {}, 1, 0, '1'}})}),
      kIncremental);
  BOOST_CHECK(held.commits.empty());
  BOOST_CHECK(held.invalidations.empty());
  BOOST_CHECK(held.requests.empty());
  BOOST_CHECK(held.faults.empty());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(!core.reducer->needs_recovery());
  BOOST_CHECK(!core.store->available());

  // The definition loop completes: the held event is applied as event 1 and the owner
  // becomes available in the same turn.
  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto loop = core.definition_loop_completed();
  BOOST_REQUIRE_EQUAL(loop.commits.size(), 1u);
  BOOST_CHECK(loop.requests.empty());
  BOOST_CHECK_EQUAL(loop.commits.front()->cut.packet.value(), 1u);
  BOOST_CHECK_EQUAL(loop.commits.front()->cut.event_ordinal, 1u);
  BOOST_CHECK(core.store->available());
  const auto *state = core.store->state(id(kM03));
  BOOST_CHECK(state->validity == c::Validity::valid);
  BOOST_CHECK(state->synchronization == c::SynchronizationState::live);
  expect_prices(core.side(kM03, c::BookDomain::explicit_book, Side::sell), {{7000, 5}});
  BOOST_CHECK_EQUAL(state->report_baseline->value(), 1u);

  // Later packets are processed on arrival.
  const auto later = core.deliver(
      datagram(2, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(later.commits.size(), 1u);
  BOOST_CHECK_EQUAL(later.commits.front()->cut.event_ordinal, 2u);
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});
  expect_prices(core.side(kM03, c::BookDomain::explicit_book, Side::sell), {{7000, 5}});
}

// When the startup buffer bound is reached before the definitions resolve, the oldest
// held rows (here the t=0 M03 row) are lost: the owner stays INVALID with a gap reason,
// not VALID with an empty M03 book, through a later definition loop. A candidate below
// the dropped position is refused with nothing changed; a covering one publishes the
// recovered M03 level and replays the retained successors.
BOOST_AUTO_TEST_CASE(startup_buffer_bound_holds_gap_until_covering_recovery) {
  ReceiverReducer::Limits limits;
  limits.successor_packets = 2;
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{},
                limits);
  // Packets 1 and 2 fill the bound: M03's t=0 ask, then an M01 bid.
  BOOST_CHECK(core.deliver(datagram(1, 50,
                                    {book_message(
                                        0x84, {{mantissa(7000), 5, kWireM03, 1, {}, 1, 0, '1'}})}),
                           kIncremental)
                  .invalidations.empty());
  BOOST_CHECK(core.deliver(datagram(2, 60,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .invalidations.empty());
  // Packet 3 exceeds it: the channel has an unrecovered gap from packet 1 and recovers.
  const auto overflow = core.deliver(
      datagram(3, 70, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(overflow.commits.empty());
  BOOST_CHECK(invalidated(overflow, {}, "DEFINITION_STARTUP_BOUND"));
  BOOST_REQUIRE_EQUAL(overflow.requests.size(), 1u);
  BOOST_CHECK_EQUAL(overflow.requests.front().reason, "DEFINITION_STARTUP_BOUND");
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_REQUIRE_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK(!core.reducer->unrecovered_gaps().front().instrument.has_value());
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 1u);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().reason, "DEFINITION_STARTUP_BOUND");
  // Packet 4 is retained as a recovery successor; the bound evicts packet 2 as well.
  BOOST_CHECK(core.deliver(datagram(4, 80,
                                    {book_message(
                                        0x84, {{mantissa(6997), 1, kWireM01, 3, {}, 3, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());

  // The definition loop completes; that must not make the owner or M03 available.
  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto loop = core.definition_loop_completed();
  BOOST_CHECK(loop.commits.empty());
  BOOST_CHECK(loop.availability_generations.empty());
  BOOST_CHECK(!core.store->available());
  const auto *gap = core.store->state(id(kM03));
  BOOST_CHECK(gap->validity == c::Validity::invalid);
  BOOST_CHECK(gap->synchronization == c::SynchronizationState::gap_detected);
  if (const auto published = core.store->current())
    BOOST_CHECK(!published->available);

  // A candidate at packet 1 is below the evicted packet 2: refused, nothing changes.
  const auto before = core.store->current();
  auto short_cut = core.try_anchor(1, 0, 1, 1, {{id(kM01), 0}, {id(kM02), 0}, {id(kM03), 1}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM03, Side::sell, 7000, 5, 1)});
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK(core.store->current() == before);
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);

  // A candidate at packet 2 covers every lost packet: M03's level is recovered and the
  // retained packets 3 and 4 replay on M01.
  auto covering = core.try_anchor(2, 0, 2, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 1}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 6999, 4, 1),
                                   snapshot_level(core, kM03, Side::sell, 7000, 5, 1)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 2u);
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(!core.reducer->needs_recovery());
  expect_levels(core.side(kM03, c::BookDomain::explicit_book, Side::sell), {{7000, 5}}, true);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6998, 2}, {6997, 1}}, true);
  BOOST_CHECK_EQUAL(core.store->current()->cut.packet.value(), 4u);
  BOOST_CHECK_EQUAL(core.store->current()->cut.event_ordinal, 4u);
  for (const char *instrument : {kM01, kM02, kM03}) {
    BOOST_CHECK(core.store->state(id(instrument))->validity == c::Validity::valid);
    BOOST_CHECK(core.store->state(id(instrument))->synchronization ==
                c::SynchronizationState::live);
  }
}

// Negative case: a definition that is merely late, with nothing discarded, is not a gap.
// The verified instrument's held packet is applied when the loop completes and the owner
// becomes available with no recovery requested.
BOOST_AUTO_TEST_CASE(late_definition_without_discarded_rows_is_not_a_gap) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one,
                std::vector<InstrumentId>{id(kM01), id(kM02)});
  const auto first = core.deliver(
      datagram(1, 50, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(first.commits.empty());
  BOOST_CHECK(first.invalidations.empty());
  BOOST_CHECK(first.requests.empty());
  BOOST_CHECK(!core.store->available());

  core.verify(id(kM03));
  const auto loop = core.definition_loop_completed();
  BOOST_CHECK_EQUAL(loop.commits.size(), 1u);
  BOOST_CHECK(loop.requests.empty());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(!core.reducer->needs_recovery());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});
  BOOST_CHECK(core.store->state(id(kM03))->validity == c::Validity::valid);
}

// A scoped discard on a live owner: M03's row is rejected (report zero), so M03 holds an
// unrecovered gap. The unrelated M01 book keeps its committed level and is not named; the
// next valid event is retained, a candidate below the discarded packet is refused, and a
// covering candidate restores availability with the recovered M03 level.
BOOST_AUTO_TEST_CASE(scoped_discard_holds_gap_and_spares_unrelated_book) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  BOOST_REQUIRE_EQUAL(
      core.deliver(
              datagram(11, 50,
                       {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
              kIncremental)
          .commits.size(),
      1u);
  BOOST_REQUIRE(core.store->available());

  const auto dropped = core.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(7000), 5, kWireM03, 0, {}, 1, 0, '1'}})}),
      kIncremental);
  BOOST_CHECK(dropped.commits.empty());
  BOOST_CHECK(invalidated(dropped, {id(kM03)}, "REPORT_ZERO"));
  BOOST_REQUIRE_EQUAL(dropped.requests.size(), 1u);
  BOOST_REQUIRE_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().front().instrument == id(kM03));
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 12u);
  BOOST_CHECK(!core.store->available());
  // The unrelated M01 row keeps its committed level and is not marked GAP_DETECTED.
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
  BOOST_CHECK(core.store->state(id(kM01))->synchronization !=
              c::SynchronizationState::gap_detected);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 1u);
  BOOST_CHECK(core.store->state(id(kM03))->validity == c::Validity::invalid);
  BOOST_CHECK(core.store->state(id(kM03))->synchronization ==
              c::SynchronizationState::gap_detected);

  // The next valid event is retained, not committed over the gap.
  const auto next = core.deliver(
      datagram(13, 70, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(next.commits.empty());
  BOOST_CHECK(!core.store->available());

  // A candidate at the last committed cut (packet 11) does not reach packet 12.
  const auto before = core.store->current();
  auto short_cut = core.try_anchor(11, 0, 8, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 6999, 4, 1)});
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK(core.store->current() == before);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);

  // A candidate at packet 12 covers it; packet 13 replays on M01.
  auto covering = core.try_anchor(12, 0, 9, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 1}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 6999, 4, 1),
                                   snapshot_level(core, kM03, Side::sell, 7000, 5, 1)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  expect_levels(core.side(kM03, c::BookDomain::explicit_book, Side::sell), {{7000, 5}}, true);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}, {6998, 2}},
                true);
  for (const char *instrument : {kM01, kM02, kM03})
    BOOST_CHECK(core.store->state(id(instrument))->validity == c::Validity::valid);
}

// Every other material discard inside an event follows the same rule: the next valid
// event must not restore availability over the lost rows; recovery is requested at the
// discarded packet.
BOOST_AUTO_TEST_CASE(discarded_material_rows_and_statuses_request_recovery) {
  struct Case {
    const char *reason;
    std::vector<std::uint8_t> bytes;
  };
  const std::vector<Case> cases{
      // An incremental report of zero is never valid.
      {"REPORT_ZERO", book_message(0x84, {{mantissa(7000), 5, kWireM01, 0, {}, 1, 0, '0'}})},
      // An undocumented status enum is a material error.
      {"STATUS_UNDOCUMENTED", status_message(0x80, kWireM01, 99)},
      // SecurityTradingEvent 5 (implied ON) is unsupported material.
      {"SECURITY_TRADING_EVENT",
       message(30, 30, status_body(100, "ENERGY", "CL", kWireM01, 0x80, 17, 0, 5))},
      // A row for a security outside the owner's map has no identifiable scope.
      {"BOOK_ROW_UNSUPPORTED", book_message(0x84, {{mantissa(7000), 5, 999, 1, {}, 1, 0, '0'}})},
      // A trade for a security outside the owner's map.
      {"TRADE_DEFINITION", trade_message(0x81, {{mantissa(7000), 1, 999, 1}})},
  };
  for (const auto &row : cases) {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    BOOST_REQUIRE(core.store->available());
    const auto rejected = core.deliver(datagram(11, 50, {row.bytes}), kIncremental);
    BOOST_CHECK_MESSAGE(rejected.commits.empty(), row.reason);
    BOOST_CHECK_MESSAGE(
        std::any_of(rejected.invalidations.begin(), rejected.invalidations.end(),
                    [&](const AvailabilityChange &change) { return change.reason == row.reason; }),
        row.reason);
    BOOST_REQUIRE_MESSAGE(rejected.requests.size() == 1u, row.reason);
    BOOST_CHECK_EQUAL(rejected.requests.front().reason, row.reason);
    BOOST_REQUIRE_MESSAGE(!core.reducer->unrecovered_gaps().empty(), row.reason);
    BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 11u);
    BOOST_CHECK(!core.store->available());
    // The next valid event is retained, not committed with availability restored.
    const auto next = core.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK_MESSAGE(next.commits.empty(), row.reason);
    BOOST_CHECK_MESSAGE(!core.store->available(), row.reason);
    BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  }
}

// --- Trade rows share the per-instrument report sequence (receiver blocker B1) ---
//
// §6.4: `RptSeq` is one per-instrument revision for trade and book rows; an event's report
// set for prior baseline r must be exactly r+1..r+n. The publisher numbers a fill's trade
// before the book rows it causes. The decoded first-trade packet 4 is TradeSummary RptSeq 2
// (indicator 0x01) then a book change RptSeq 3 (0x84) after baseline 1. Checking book rows
// alone refused that event as a gap. Expected books and baselines are written by hand.

// The field shape: trade r+1 then book r+2 in one event commits once, emits the trade and
// advances the baseline to r+2; a trade-only event then advances it by one with no depth
// change.
BOOST_AUTO_TEST_CASE(trade_then_book_reports_share_one_sequence) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // Baseline 1: the resting bid 4 @ 69.99.
  BOOST_REQUIRE_EQUAL(
      core.deliver(
              datagram(11, 50,
                       {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
              kIncremental)
          .commits.size(),
      1u);
  // Packet 12: a trade of 1 (RptSeq 2), then the bid changes to 3 (RptSeq 3).
  const auto fill = core.deliver(
      datagram(12, 60,
               {trade_message(0x01, {{mantissa(6999), 1, kWireM01, 2}}),
                book_message(0x84, {{mantissa(6999), 3, kWireM01, 3, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(fill.commits.size(), 1u);
  BOOST_CHECK(fill.invalidations.empty());
  BOOST_CHECK(fill.requests.empty());
  BOOST_REQUIRE_EQUAL(fill.trades.size(), 1u);
  BOOST_CHECK_EQUAL(fill.trades.front().native_quantity, 1);
  BOOST_CHECK_EQUAL(fill.trades.front().key.sequence.value(), 2u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 3u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 3}}, true);
  BOOST_CHECK(core.store->available());

  // A trade-only event (RptSeq 4) advances the baseline and leaves depth alone.
  const auto print = core.deliver(
      datagram(13, 70, {trade_message(0x81, {{mantissa(6999), 2, kWireM01, 4}})}), kIncremental);
  BOOST_REQUIRE_EQUAL(print.commits.size(), 1u);
  BOOST_CHECK_EQUAL(print.trades.size(), 1u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 4u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 3}}, true);

  // Two trades then a book row in one event: r+1, r+2, r+3 across categories.
  const auto sweep = core.deliver(
      datagram(14, 80,
               {trade_message(0x01,
                              {{mantissa(6999), 1, kWireM01, 5}, {mantissa(6999), 1, kWireM01, 6}}),
                book_message(0x84, {{mantissa(6999), 1, kWireM01, 7, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(sweep.commits.size(), 1u);
  BOOST_CHECK_EQUAL(sweep.trades.size(), 2u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 7u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 1}}, true);
}

// Fail-closed: a hole in the combined sequence is still a gap. Trade r+1 then book r+3,
// a trade-only jump to r+2, and a repeated trade number each refuse the event with
// REPORT_CONTINUITY, publish no trade or depth, leave the baseline and request recovery.
BOOST_AUTO_TEST_CASE(combined_report_sequence_gaps_are_refused) {
  struct Case {
    const char *name;
    std::vector<std::vector<std::uint8_t>> messages;
  };
  const std::vector<Case> cases{
      {"trade r+1, book r+3",
       {trade_message(0x01, {{mantissa(6999), 1, kWireM01, 2}}),
        book_message(0x84, {{mantissa(6999), 3, kWireM01, 4, {}, 1, 1, '0'}})}},
      {"trade-only r+2", {trade_message(0x81, {{mantissa(6999), 1, kWireM01, 3}})}},
      {"repeated trade r+1",
       {trade_message(0x01, {{mantissa(6999), 1, kWireM01, 2}, {mantissa(6999), 1, kWireM01, 2}}),
        book_message(0x84, {{mantissa(6999), 2, kWireM01, 3, {}, 1, 1, '0'}})}},
  };
  for (const auto &row : cases) {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    BOOST_REQUIRE_EQUAL(
        core.deliver(
                datagram(11, 50,
                         {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                kIncremental)
            .commits.size(),
        1u);
    const auto refused = core.deliver(datagram(12, 60, row.messages), kIncremental);
    BOOST_CHECK_MESSAGE(refused.commits.empty(), row.name);
    BOOST_CHECK_MESSAGE(refused.trades.empty(), row.name);
    BOOST_CHECK_MESSAGE(invalidated(refused, {id(kM01)}, "REPORT_CONTINUITY"), row.name);
    BOOST_CHECK_MESSAGE(refused.requests.size() == 1u, row.name);
    BOOST_CHECK_MESSAGE(!core.reducer->unrecovered_gaps().empty(), row.name);
    BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 1u);
    expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
    BOOST_CHECK(!core.store->available());
  }
}

// Recovery across trade rows: a midstream receiver retains the fill packet as a successor;
// a snapshot cut before it installs baseline 1 and the replay applies trade 2 and book 3
// (the trade is marked recovered); a later live trade-and-book event continues from 3.
BOOST_AUTO_TEST_CASE(recovery_replays_trade_rows_in_the_combined_sequence) {
  FakeCore core;
  // Packet 12 is the first observation: trade RptSeq 2 then book change RptSeq 3.
  const auto retained = core.deliver(
      datagram(12, 60,
               {trade_message(0x01, {{mantissa(6999), 1, kWireM01, 2}}),
                book_message(0x84, {{mantissa(6999), 3, kWireM01, 3, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_CHECK(retained.commits.empty());
  BOOST_CHECK(core.reducer->needs_recovery());

  // Snapshot at the end of packet 11: bid 4 @ 69.99 at baseline 1.
  auto installed = core.try_anchor(11, 0, 7, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 6999, 4, 1)});
  if (!installed)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(installed.error().error) +
               " " + installed.error().field);
  BOOST_CHECK_EQUAL(installed.value().replayed_events, 1u);
  BOOST_REQUIRE_EQUAL(core.installed.trades.size(), 1u);
  BOOST_CHECK(core.installed.trades.front().recovered);
  BOOST_CHECK_EQUAL(core.installed.trades.front().key.sequence.value(), 2u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 3u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 3}}, true);
  BOOST_CHECK(core.store->available());
  BOOST_CHECK_EQUAL(core.store->current()->cut.packet.value(), 12u);

  // Live processing continues in the same combined sequence.
  const auto next =
      core.deliver(datagram(13, 70,
                            {trade_message(0x01, {{mantissa(6999), 3, kWireM01, 4}}),
                             book_message(0x84, {{{}, {}, kWireM01, 5, {}, 1, 2, '0'}})}),
                   kIncremental);
  BOOST_REQUIRE_EQUAL(next.commits.size(), 1u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 5u);
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

  // A snapshot whose installed rows carried a trade would be history posing as state:
  // the store refuses such an installation outright.
  StagedEvent snapshot;
  snapshot.cut = core.store->current()->cut;
  snapshot.recovery_installation = true;
  snapshot.trade_reports.push_back({id(kM01), InstrumentSeq::make(5).value()});
  BOOST_CHECK(!core.store->stage(snapshot));
}
