// Reducer-level fake core shared by the receiver state and gap acceptance suites.
//
// Purpose and responsibilities
//   Build one owner's reducer stack (resolver over the committed publisher catalog,
//   book store and `ReceiverReducer`) for the three-instrument energy scope, and provide
//   the deterministic clock, datagram delivery, recovery installation and hand-written
//   level comparisons those suites share. It also carries the literal message builders
//   (template 46 book, 48 trade and 30 status) at the transact time and scale the
//   expected books in both suites are written against.
//
// Role in the architecture
//   `native_state.cpp` (R2 arbitration, events, books and status) and `native_gaps.cpp`
//   (startup buffering, discard reasons and unrecovered gaps) drive the reducer through
//   its real entry points in an explicit application order, exactly as the component
//   runner and the engine core do. Moving the fake core here, unchanged, keeps the two
//   suites' inputs and expectations identical instead of duplicating it.
//   `native_publisher_bytes.cpp` reuses the same fake core to feed it bytes emitted by
//   the real publisher; helpers a suite does not call are marked `[[maybe_unused]]`.
//
// Ownership and assumptions
//   * Included by exactly one translation unit per test executable, after Boost.Test;
//     everything here lives in an anonymous namespace, as in `recovery_harness.hpp`.
//   * No socket, no wall clock and no simulator process: clock stamps come from the
//     harness, so timer behavior is deterministic.
//   * Nothing expected is read back from the implementation. Input bytes come from the
//     shared literal encoder, a second implementation of the wire layout, and expected
//     books are written by hand in each test.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/market_data/receiver.hpp>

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

// Committed catalog identities used by every vector in the suites sharing this harness.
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
[[maybe_unused]] void expect_levels(const BookSide &side,
                                    const std::vector<ExpectedLevel> &expected,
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
[[maybe_unused]] std::vector<std::uint8_t> book_message(std::uint8_t indicator,
                                                        const std::vector<BookRow> &rows) {
  return message(11, 46, book_body(100, indicator, rows));
}

// Build one template 48 trade message carrying the supplied rows.
[[maybe_unused]] std::vector<std::uint8_t> trade_message(std::uint8_t indicator,
                                                         const std::vector<TradeRow> &rows) {
  return message(11, 48, trade_body(100, indicator, rows));
}

// Build one template 30 status message.
[[maybe_unused]] std::vector<std::uint8_t>
status_message(std::uint8_t indicator, std::optional<std::int32_t> security, std::uint8_t status) {
  return message(30, 30, status_body(100, "ENERGY", "CL", security, indicator, status));
}

// The LAB wire counter of CL:M03, the instrument whose definition arrives late.
constexpr std::int32_t kWireM03 = 3;

// Build one normalized snapshot level for a recovery candidate, in the test's terms.
[[maybe_unused]] BookOperation snapshot_level(const FakeCore &core, const char *instrument,
                                              Side side, std::int64_t coefficient,
                                              std::int64_t quantity, std::uint32_t report) {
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
// empty list means the whole channel) for `reason`. Not every includer uses it.
[[maybe_unused]] bool invalidated(const ReducerOutput &output,
                                  const std::vector<InstrumentId> &instruments,
                                  const std::string &reason) {
  return std::any_of(output.invalidations.begin(), output.invalidations.end(),
                     [&](const AvailabilityChange &change) {
                       return change.reason == reason && change.instruments == instruments &&
                              !change.available && change.validity == c::Validity::invalid;
                     });
}

// Compare one side's levels as (coefficient, quantity) pairs, ignoring tail knowledge,
// which depends on how the side was first established. Not every includer uses it.
[[maybe_unused]] void expect_prices(const BookSide &side,
                                    const std::vector<ExpectedLevel> &expected) {
  BOOST_REQUIRE_EQUAL(side.levels.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_EQUAL(side.levels[i].price.coefficient, expected[i].coefficient);
    BOOST_CHECK_EQUAL(side.levels[i].quantity, expected[i].quantity);
  }
}

} // namespace
