// Startup buffering, report continuity and unrecovered-gap acceptance tests (review T7b).
//
// Purpose and responsibilities
//   Cover the receiver paths review T7b found SAFE but untested:
//   * §5 startup buffering under FROM_PACKET_ONE: a drain that stops partway on a
//     defective held event, delivery holes while events are held (repaired, still open
//     when definitions resolve, and expiring), the drain triggered by the next selected
//     packet rather than by a definition loop, and the stamp drained events carry;
//   * §6.4 RptSeq continuity as one per-instrument revision across trade and book rows
//     in a multi-instrument event, and a never-updated (baseline zero) instrument whose
//     first report is a trade;
//   * every reachable reason that goes through `discard_material` (the discards that
//     record an unrecovered gap), each asserted to fail closed precisely: the scoped
//     INVALID/GAP_DETECTED invalidation with its reason, the receiver fault, the
//     whole-owner recovery request, the `unrecovered_gaps()` entries (instrument or
//     channel, packet, reason) and the store's unavailability, and then that only a
//     recovery whose cut reaches the discarded packet restores VALID/LIVE while a lower
//     candidate is refused with nothing changed. EVENT_TIMEOUT also discards staged rows
//     but records no gap entry; it fails closed through the recovery floor alone, which
//     a separate test pins down;
//   * the contents and keying of `unrecovered_gaps()`: one entry per affected instrument
//     in InstrumentId order (or one channel entry), the earliest discard kept while
//     later packets are retained, and the list cleared only by a covering installation;
//   * the real publisher's event shape (cme_publisher.cpp finish()): trades, explicit and
//     implied quotes each chunked into several messages with the category-final bit only
//     on the last chunk, packed across several packets, committing exactly once; and the
//     §6.4 category-final rule in its multi-packet, cross-template, status and recovery
//     replay forms;
//   * (T9f) the replay target W of an exhausted u32 delivery domain reaching its last
//     admitted packet, so an installation below it cannot reopen the domain, and (T9g) a
//     full cut at that last packet installing without wrapping;
//   * (T9g) a FAILED owner staying unavailable when its open hole is later repaired.
//
// Role in the architecture
//   Like `native_state.cpp`, these tests are the fake core owner (`state_harness.hpp`):
//   they drive the production reducer through its real entry points (datagrams, timer
//   firings, definition-loop completion and recovery installation) in an explicit
//   application order. Input bytes come from the shared literal encoder.
//
// Ownership and assumptions
//   * No socket, no wall clock and no simulator process; clock stamps are supplied by the
//     harness, so timer deadlines and commit stamps are exact.
//   * Every expected book, baseline, scope and reason here was written by hand from the
//     specification (§5, §6.4, §7.3, §8.1) and the committed catalog (CL:M01..M03, scale
//     2, tick 0.01, price bounds -100..101, whole contracts); nothing is read back from
//     the reducer under test.
//   * Reasons that cannot be reached through the reducer's public inputs are listed in
//     the support exclusions of the T9c report rather than forced here by fault
//     injection: STARTUP_SUCCESSOR_DECODE (held bytes were decoded at selection and are
//     private), DEFINITION_MISSING and TRADE_DEFINITION for an allowlisted but unverified
//     instrument (startup holds those rows and installation requires every definition),
//     and the counter-exhaustion paths at UINT64_MAX.
#define BOOST_TEST_MODULE AtlasMarketDataNativeGaps
#include <boost/test/included/unit_test.hpp>

#include "state_harness.hpp"

namespace {

// The LAB wire counter of CL:M02; M01 and M03 come from the shared harness.
constexpr std::int32_t kWireM02 = 2;
// A LAB security outside the owner's allowlist: it resolves to no instrument.
constexpr std::int32_t kWireUnknown = 999;

// Build one committed cut on the owner channel, in the test's own terms.
c::ChannelCut cut(std::uint32_t packet, std::uint32_t message_ordinal,
                  std::uint64_t event_ordinal) {
  c::ChannelCut value;
  value.channel = ChannelId(kIncremental);
  value.epoch = ChannelEpoch::make(1).value();
  value.packet = PacketSeq::make(packet).value();
  value.message_ordinal = message_ordinal;
  value.event_ordinal = event_ordinal;
  return value;
}

// Return the owner allowlist in serialized InstrumentId order (M01 < M02 < M03).
std::vector<InstrumentId> all_instruments() { return {id(kM01), id(kM02), id(kM03)}; }

// Return one instrument's report baseline, 0 meaning NeverUpdated.
std::uint64_t baseline(const FakeCore &core, const char *instrument) {
  const auto *state = core.store->state(id(instrument));
  BOOST_REQUIRE(state != nullptr);
  return state->report_baseline ? state->report_baseline->value() : 0;
}

// Return whether `output` carries a receiver fault named `error` over exactly `scope`.
bool has_fault(const ReducerOutput &output, const std::string &error,
               const std::vector<InstrumentId> &scope) {
  return std::any_of(output.faults.begin(), output.faults.end(), [&](const ReceiverFault &f) {
    return receiver_error_name(f.error) == error && f.instruments == scope &&
           f.channel == ChannelId(kIncremental);
  });
}

// One fail-closed discard, written by hand per case.
struct ExpectedDiscard {
  // The invalidated scope: empty means the whole channel (unidentifiable offender).
  std::vector<InstrumentId> scope;
  // Stable reason carried by the invalidation, the gap and the recovery request.
  std::string reason;
  // Stable `ReceiverError` name of the published fault.
  std::string error;
  // Incremental packet whose event was discarded: the floor a candidate must cover.
  std::uint32_t packet = 0;
  // The last committed cut the withdrawal and the request must name.
  std::optional<c::ChannelCut> last_cut;
};

// Check that one reducer output is exactly the fail-closed discard `expected` describes.
//
// §6.4 "Discarded material is an unrecovered gap": the identifiable scope is INVALID /
// GAP_DETECTED with the discard reason, one gap per affected instrument (or one for the
// channel) is recorded at the discarded packet, whole-owner recovery is requested with
// the full allowlist, and the owner is unavailable. Instruments outside a scoped discard
// keep their state and are not marked GAP_DETECTED.
void expect_fail_closed(const FakeCore &core, const ReducerOutput &output,
                        const ExpectedDiscard &expected) {
  BOOST_TEST_CONTEXT("discard " << expected.reason) {
    BOOST_CHECK(output.commits.empty());
    BOOST_CHECK(output.trades.empty());
    BOOST_REQUIRE_EQUAL(output.invalidations.size(), 1u);
    const auto &change = output.invalidations.front();
    BOOST_CHECK(change.validity == c::Validity::invalid);
    BOOST_CHECK(change.synchronization == c::SynchronizationState::gap_detected);
    BOOST_CHECK(!change.available);
    BOOST_CHECK(change.instruments == expected.scope);
    BOOST_CHECK_EQUAL(change.reason, expected.reason);
    BOOST_CHECK(change.last_cut == expected.last_cut);
    BOOST_CHECK(has_fault(output, expected.error, expected.scope));

    BOOST_REQUIRE_EQUAL(output.requests.size(), 1u);
    const auto &request = output.requests.front();
    BOOST_CHECK_EQUAL(request.reason, expected.reason);
    BOOST_CHECK(request.channel == ChannelId(kIncremental));
    BOOST_CHECK(request.scope == all_instruments());
    BOOST_CHECK(request.after_cut == expected.last_cut);

    BOOST_CHECK(core.reducer->needs_recovery());
    BOOST_CHECK(core.reducer->validity() == c::Validity::invalid);
    BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::snapshot_pending);

    const auto &gaps = core.reducer->unrecovered_gaps();
    const std::size_t entries = expected.scope.empty() ? 1 : expected.scope.size();
    BOOST_REQUIRE_EQUAL(gaps.size(), entries);
    for (std::size_t i = 0; i < entries; ++i) {
      if (expected.scope.empty())
        BOOST_CHECK(!gaps[i].instrument.has_value());
      else
        BOOST_CHECK(gaps[i].instrument == expected.scope[i]);
      BOOST_CHECK_EQUAL(gaps[i].packet, expected.packet);
      BOOST_CHECK_EQUAL(gaps[i].reason, expected.reason);
    }

    BOOST_CHECK(!core.store->available());
    BOOST_REQUIRE(core.store->current() != nullptr);
    BOOST_CHECK(!core.store->current()->available);
    for (const auto &instrument : all_instruments()) {
      const bool named = expected.scope.empty() ||
                         std::find(expected.scope.begin(), expected.scope.end(), instrument) !=
                             expected.scope.end();
      const auto *state = core.store->state(instrument);
      BOOST_REQUIRE(state != nullptr);
      if (named) {
        BOOST_CHECK(state->validity == c::Validity::invalid);
        BOOST_CHECK(state->synchronization == c::SynchronizationState::gap_detected);
      } else
        BOOST_CHECK(state->synchronization != c::SynchronizationState::gap_detected);
    }
  }
}

// Exercise the recovery requirement after a discard at packet 11 on an owner anchored at
// (packet 10, message 0, event 7) with every baseline zero and nothing committed since.
//
// The next valid event (packet 12, M01 bid 4 @ 69.99, RptSeq 1) is retained rather than
// committed; a candidate at the last committed cut is refused RECOVERY_COVERAGE with the
// published generation, the gaps and the recovery state unchanged; and a candidate at the
// discarded packet installs, replays packet 12 and restores every instrument VALID/LIVE.
// `messages` is packet 11's message count, so the covering cut names its last message.
void expect_only_covering_recovery_restores(FakeCore &core, const std::string &reason,
                                            std::uint32_t messages = 1) {
  BOOST_TEST_CONTEXT("recovery after " << reason) {
    const auto gaps_before = core.reducer->unrecovered_gaps().size();
    const auto next = core.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
        kIncremental);
    BOOST_CHECK(next.commits.empty());
    BOOST_CHECK(next.invalidations.empty());
    BOOST_CHECK(next.requests.empty());
    BOOST_CHECK(!core.store->available());
    BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), gaps_before);
    BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

    const auto before = core.store->current();
    auto short_cut =
        core.try_anchor(10, 0, 7, 1, core.zero_baselines(), core.reducer->loss_generation());
    BOOST_REQUIRE(!short_cut);
    BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
    BOOST_CHECK_EQUAL(short_cut.error().field, "/install/known_loss");
    BOOST_CHECK(core.store->current() == before);
    BOOST_CHECK(core.installed.commits.empty());
    BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), gaps_before);
    BOOST_CHECK(core.reducer->needs_recovery());
    BOOST_CHECK(!core.store->available());

    auto covering = core.try_anchor(11, messages - 1, 8, messages, core.zero_baselines(),
                                    core.reducer->loss_generation());
    if (!covering)
      BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
                 " " + covering.error().field);
    BOOST_CHECK_EQUAL(covering.value().replayed_events, 1u);
    BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
    BOOST_CHECK(!core.reducer->needs_recovery());
    BOOST_CHECK(core.store->available());
    BOOST_CHECK(core.store->current()->cut == cut(12, 0, 9));
    expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
    for (const auto &instrument : all_instruments()) {
      BOOST_CHECK(core.store->state(instrument)->validity == c::Validity::valid);
      BOOST_CHECK(core.store->state(instrument)->synchronization == c::SynchronizationState::live);
    }
  }
}

// One discard case delivered as packet 11 to a freshly anchored owner.
struct DiscardCase {
  const char *name;
  std::vector<std::vector<std::uint8_t>> messages;
  ExpectedDiscard expected;
};

// Build a scoped M01 expectation at packet 11 after the (10, 0, 7) anchor.
ExpectedDiscard m01(const char *reason, const char *error) {
  return {{id(kM01)}, reason, error, 11, cut(10, 0, 7)};
}

// Build a channel-wide expectation at packet 11 after the (10, 0, 7) anchor.
ExpectedDiscard channel(const char *reason, const char *error) {
  return {{}, reason, error, 11, cut(10, 0, 7)};
}

// Return the first timer command of `kind` that arms (`arm`) or cancels it, if any.
std::optional<TimerCommand> timer(const ReducerOutput &output, TimerKind kind, bool arm) {
  for (const auto &command : output.timers)
    if (command.kind == kind && command.arm == arm)
      return command;
  return std::nullopt;
}

} // namespace

// --- Every reachable discard reason fails closed until a covering recovery ---
//
// Each case is a whole event in packet 11 on an owner anchored at (10, 0, 7). The reducer
// must publish exactly one INVALID/GAP_DETECTED invalidation for the identifiable scope,
// record the gap, request whole-owner recovery and keep the owner unavailable until a
// candidate covering packet 11 installs. Scoped cases name only CL:M01; cases whose
// offender cannot be identified name the whole channel.
BOOST_AUTO_TEST_CASE(every_discard_reason_holds_a_gap_until_covering_recovery) {
  const std::vector<DiscardCase> cases{
      // MatchEventIndicator bit 1 (volume) is outside the admitted 0x95 mask.
      {"indicator bit",
       {book_message(0x82, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})},
       channel("EVENT_INDICATOR", "EVENT_INDICATOR")},
      // A status naming a SecurityID the owner does not map.
      {"status security",
       {status_message(0x80, kWireUnknown, 17)},
       channel("STATUS_SCOPE", "STATUS_SCOPE")},
      // A group-scoped status whose group/asset names no allowlisted instrument.
      {"status group",
       {message(30, 30, status_body(100, "METALS", "GC", std::nullopt, 0x80, 17))},
       channel("STATUS_SCOPE_UNKNOWN", "STATUS_SCOPE")},
      // Undocumented status code and unsupported trading event (existing reasons, now
      // asserted precisely).
      {"status undocumented",
       {status_message(0x80, kWireM01, 99)},
       channel("STATUS_UNDOCUMENTED", "STATUS_SCOPE")},
      {"trading event",
       {message(30, 30, status_body(100, "ENERGY", "CL", kWireM01, 0x80, 17, 0, 5))},
       channel("SECURITY_TRADING_EVENT", "UNSUPPORTED_MATERIAL")},
      // Book and trade rows for a security outside the map have no identifiable scope.
      {"book unknown security",
       {book_message(0x84, {{mantissa(7000), 5, kWireUnknown, 1, {}, 1, 0, '0'}})},
       channel("BOOK_ROW_UNSUPPORTED", "UNSUPPORTED_MATERIAL")},
      {"trade unknown security",
       {trade_message(0x81, {{mantissa(7000), 1, kWireUnknown, 1}})},
       channel("TRADE_DEFINITION", "DEFINITION_MISSING")},
      // §6.4: a category may not continue after its own final marker inside one event.
      {"trade after final trade",
       {trade_message(0x01, {{mantissa(7000), 1, kWireM01, 1}}),
        trade_message(0x81, {{mantissa(7000), 1, kWireM01, 2}})},
       channel("CATEGORY_AFTER_FINAL", "EVENT_INDICATOR")},
      {"explicit after final explicit",
       {book_message(0x04, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}}),
        book_message(0x84, {{mantissa(7001), 4, kWireM01, 2, {}, 1, 0, '1'}})},
       channel("CATEGORY_AFTER_FINAL", "EVENT_INDICATOR")},
      {"implied after final implied",
       {book_message(0x10, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, 'E'}}),
        book_message(0x90, {{mantissa(7001), 4, kWireM01, 2, {}, 1, 0, 'F'}})},
       channel("CATEGORY_AFTER_FINAL", "EVENT_INDICATOR")},
      // A final marker counts from whichever message carries it: a trade message's bit 2
      // ends the explicit category, and a book message's bit 0 ends the trade category.
      {"explicit after a trade message's explicit-final bit",
       {trade_message(0x05, {{mantissa(7000), 1, kWireM01, 1}}),
        book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 1, 0, '0'}})},
       channel("CATEGORY_AFTER_FINAL", "EVENT_INDICATOR")},
      {"trade after a book message's trade-final bit",
       {book_message(0x05, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}}),
        trade_message(0x81, {{mantissa(7000), 1, kWireM01, 2}})},
       channel("CATEGORY_AFTER_FINAL", "EVENT_INDICATOR")},
      // A status message permits only its end bit.
      {"status with a category-final bit",
       {status_message(0x84, kWireM01, 17)},
       channel("EVENT_INDICATOR", "EVENT_INDICATOR")},
      // Rows for the known instrument M01 that the reducer cannot normalize.
      {"entry type",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, 'J'}})},
       m01("BOOK_ROW_UNSUPPORTED", "UNSUPPORTED_MATERIAL")},
      {"update action",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 7, '0'}})},
       m01("BOOK_ROW_UNSUPPORTED", "UNSUPPORTED_MATERIAL")},
      {"report zero",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 0, {}, 1, 0, '0'}})},
       m01("REPORT_ZERO", "REPORT_CONTINUITY")},
      // 70.00 plus one native nano-unit is not exact at scale 2.
      {"price representation",
       {book_message(0x84, {{mantissa(7000) + 1, 5, kWireM01, 1, {}, 1, 0, '0'}})},
       m01("PRICE_REPRESENTATION", "UNSUPPORTED_MATERIAL")},
      // 102.00 is above the catalog's 101 upper price bound.
      {"price domain",
       {book_message(0x84, {{mantissa(10200), 5, kWireM01, 1, {}, 1, 0, '0'}})},
       m01("PRICE_DOMAIN", "UNSUPPORTED_MATERIAL")},
      {"quantity domain",
       {book_message(0x84, {{mantissa(7000), -5, kWireM01, 1, {}, 1, 0, '0'}})},
       m01("QUANTITY_DOMAIN", "UNSUPPORTED_MATERIAL")},
      {"trade report zero",
       {trade_message(0x81, {{mantissa(7000), 1, kWireM01, 0}})},
       m01("TRADE_REPRESENTATION", "UNSUPPORTED_MATERIAL")},
      {"trade price representation",
       {trade_message(0x81, {{mantissa(7000) + 1, 1, kWireM01, 1}})},
       m01("TRADE_REPRESENTATION", "UNSUPPORTED_MATERIAL")},
      {"trade price domain",
       {trade_message(0x81, {{mantissa(10200), 1, kWireM01, 1}})},
       m01("TRADE_PRICE_DOMAIN", "UNSUPPORTED_MATERIAL")},
      // Staged book checks the store refuses; the reason is the book error's name.
      {"rank hole",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 3, 0, '0'}})},
       m01("RANK_HOLE", "UNSUPPORTED_MATERIAL")},
      {"rank absent",
       {book_message(0x84, {{std::nullopt, std::nullopt, kWireM01, 1, {}, 1, 2, '0'}})},
       m01("RANK_ABSENT", "UNSUPPORTED_MATERIAL")},
      {"rank beyond depth",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 11, 0, '0'}})},
       m01("DEPTH", "UNSUPPORTED_MATERIAL")},
      {"zero size insert",
       {book_message(0x84, {{mantissa(7000), 0, kWireM01, 1, {}, 1, 0, '0'}})},
       m01("NONPOSITIVE_SIZE", "UNSUPPORTED_MATERIAL")},
      {"insert without price",
       {book_message(0x84, {{std::nullopt, 5, kWireM01, 1, {}, 1, 0, '0'}})},
       m01("UNSUPPORTED_OPERATION", "UNSUPPORTED_MATERIAL")},
      {"side order",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'},
                            {mantissa(7001), 5, kWireM01, 2, {}, 2, 0, '0'}})},
       m01("SIDE_ORDER", "UNSUPPORTED_MATERIAL")},
      {"price move at rank",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'},
                            {mantissa(6999), 5, kWireM01, 2, {}, 1, 1, '0'}})},
       m01("PRICE_MOVE_AT_RANK", "UNSUPPORTED_MATERIAL")},
      // A report hole across the event (RptSeq 2 at baseline zero).
      {"report hole",
       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 2, {}, 1, 0, '0'}})},
       m01("REPORT_CONTINUITY", "REPORT_CONTINUITY")},
  };
  for (const auto &row : cases) {
    BOOST_TEST_CONTEXT("case " << row.name) {
      FakeCore core;
      core.anchor(10, 0, 7, 1, core.zero_baselines());
      BOOST_REQUIRE(core.store->available());
      const auto rejected = core.deliver(datagram(11, 50, row.messages), kIncremental);
      expect_fail_closed(core, rejected, row.expected);
      // No partial row of the discarded event survives in any book.
      for (const char *instrument : {kM01, kM02, kM03}) {
        BOOST_CHECK_EQUAL(baseline(core, instrument), 0u);
        for (const auto domain :
             {c::BookDomain::explicit_book, c::BookDomain::disseminated_implied})
          for (const auto which : {Side::buy, Side::sell})
            BOOST_CHECK_EQUAL(core.side(instrument, domain, which).levels.size(), 0u);
      }
      // A later definition-loop completion is not recovery and restores nothing.
      const auto loop = core.definition_loop_completed();
      BOOST_CHECK(loop.commits.empty());
      BOOST_CHECK(loop.availability_generations.empty());
      BOOST_CHECK(!core.store->available());
      expect_only_covering_recovery_restores(core, row.expected.reason,
                                             static_cast<std::uint32_t>(row.messages.size()));
    }
  }
}

// EVENT_BOUNDS: an event with more records than the configured bound is discarded as a
// whole with channel scope (the bound says nothing about which instrument lost rows), and
// the owner stays closed until a covering recovery.
BOOST_AUTO_TEST_CASE(event_record_bound_discard_holds_a_channel_gap) {
  ReceiverReducer::Limits limits;
  limits.event_records = 2;
  FakeCore core({}, ReceiverReducer::StartupPolicy::midstream_snapshot, std::nullopt, limits);
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto rejected = core.deliver(
      datagram(11, 50,
               {book_message(0x00, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}}),
                book_message(0x00, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}}),
                book_message(0x84, {{mantissa(6998), 3, kWireM01, 3, {}, 3, 0, '0'}})}),
      kIncremental);
  expect_fail_closed(core, rejected, channel("EVENT_BOUNDS", "EVENT_BOUNDS"));
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
  expect_only_covering_recovery_restores(core, "EVENT_BOUNDS", 3);
}

// TIMER_OVERFLOW: an event whose timeout deadline would pass INT64_MAX is discarded with
// channel scope instead of arming a wrapped deadline that would fire immediately.
BOOST_AUTO_TEST_CASE(event_deadline_overflow_discard_holds_a_channel_gap) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  // The next admission is 10 us below the clock's end; the 100 ms timeout cannot fit.
  core.now_ns = INT64_MAX - 10'000;
  const auto rejected = core.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  expect_fail_closed(core, rejected, channel("TIMER_OVERFLOW", "COUNTER_EXHAUSTED"));
  BOOST_CHECK(!timer(rejected, TimerKind::event_timeout, true).has_value());
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);
}

// --- unrecovered_gaps(): contents, keying and clearing ---

// The earliest discard is the gap: once recovery is pending, later packets (even
// defective ones) are retained as successors and add no entry, invalidation or request.
// A candidate at the gap packet must still replay the retained defective successor, so it
// is refused with everything unchanged; only a cut covering both packets installs.
BOOST_AUTO_TEST_CASE(earliest_discard_is_kept_and_defective_successors_must_be_covered) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto first = core.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 0, {}, 1, 0, '0'}})}),
      kIncremental);
  expect_fail_closed(core, first, m01("REPORT_ZERO", "REPORT_CONTINUITY"));

  // Packet 12 carries a price-domain defect for M01 and a row for M02; it is retained.
  const auto second = core.deliver(
      datagram(12, 60,
               {book_message(0x84, {{mantissa(7005), 2, kWireM02, 1, {}, 1, 0, '1'},
                                    {mantissa(10200), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(second.commits.empty());
  BOOST_CHECK(second.invalidations.empty());
  BOOST_CHECK(second.requests.empty());
  BOOST_CHECK(second.faults.empty());
  BOOST_REQUIRE_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().front().instrument == id(kM01));
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 11u);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().reason, "REPORT_ZERO");

  // Cut 11 covers the gap, but replaying packet 12 fails inside the transaction.
  const auto before = core.store->current();
  auto replay_fails =
      core.try_anchor(11, 0, 8, 1, core.zero_baselines(), core.reducer->loss_generation());
  BOOST_REQUIRE(!replay_fails);
  BOOST_CHECK_EQUAL(receiver_error_name(replay_fails.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK_EQUAL(replay_fails.error().field, "PRICE_DOMAIN");
  BOOST_CHECK(core.store->current() == before);
  BOOST_CHECK(core.installed.commits.empty());
  BOOST_CHECK(core.installed.invalidations.empty());
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK(core.reducer->committed_cut() == cut(10, 0, 7));

  // Cut 12 covers both: M02's snapshot level is installed and nothing is replayed.
  auto covering = core.try_anchor(12, 0, 9, 1, {{id(kM01), 0}, {id(kM02), 1}, {id(kM03), 0}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM02, Side::sell, 7005, 2, 1)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 0u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
  expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::sell), {{7005, 2}}, true);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 1u);
}

// --- §6.4: one RptSeq per instrument across trade and book rows ---

// A multi-instrument event mixing trades and book rows commits once when each
// instrument's combined report set is exactly r+1..r+n: M01 (baseline 1) trade 2 and
// book change 3, M02 (baseline 0) trade 1 and book insert 2, M03 (baseline 0) book insert
// 1. Trades are emitted in wire order with the event cut. A later event whose numbers
// arrive out of order across categories (book 4 before trade 3) is restored by the
// per-instrument sort and also commits.
BOOST_AUTO_TEST_CASE(multi_instrument_trade_and_book_reports_share_each_sequence) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  BOOST_REQUIRE_EQUAL(
      core.deliver(
              datagram(11, 50,
                       {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
              kIncremental)
          .commits.size(),
      1u);

  const auto mixed = core.deliver(
      datagram(12, 60,
               {trade_message(0x01,
                              {{mantissa(6999), 1, kWireM01, 2}, {mantissa(7005), 2, kWireM02, 1}}),
                book_message(0x84, {{mantissa(7005), 3, kWireM02, 2, {}, 1, 0, '1'},
                                    {mantissa(6999), 3, kWireM01, 3, {}, 1, 1, '0'},
                                    {mantissa(6990), 1, kWireM03, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(mixed.commits.size(), 1u);
  BOOST_CHECK(mixed.invalidations.empty());
  BOOST_CHECK(mixed.requests.empty());
  BOOST_CHECK(mixed.commits.front()->cut == cut(12, 1, 9));
  BOOST_REQUIRE_EQUAL(mixed.trades.size(), 2u);
  BOOST_CHECK(mixed.trades[0].instrument == id(kM01));
  BOOST_CHECK_EQUAL(mixed.trades[0].key.sequence.value(), 2u);
  BOOST_CHECK_EQUAL(mixed.trades[0].native_quantity, 1);
  BOOST_CHECK_EQUAL(mixed.trades[0].price.coefficient, 6999);
  BOOST_CHECK(mixed.trades[1].instrument == id(kM02));
  BOOST_CHECK_EQUAL(mixed.trades[1].key.sequence.value(), 1u);
  BOOST_CHECK_EQUAL(mixed.trades[1].native_quantity, 2);
  BOOST_CHECK_EQUAL(mixed.trades[1].price.coefficient, 7005);
  for (const auto &trade : mixed.trades) {
    BOOST_CHECK(trade.cut == cut(12, 1, 9));
    BOOST_CHECK(!trade.recovered);
  }
  BOOST_CHECK_EQUAL(baseline(core, kM01), 3u);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 2u);
  BOOST_CHECK_EQUAL(baseline(core, kM03), 1u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 3}}, true);
  expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::sell), {{7005, 3}}, true);
  expect_levels(core.side(kM03, c::BookDomain::explicit_book, Side::buy), {{6990, 1}}, true);
  BOOST_CHECK(core.store->available());

  // Book RptSeq 4 (explicit, final) precedes trade RptSeq 3 for M02 in wire order.
  const auto reordered =
      core.deliver(datagram(13, 70,
                            {book_message(0x04, {{mantissa(7005), 1, kWireM02, 4, {}, 1, 1, '1'}}),
                             trade_message(0x81, {{mantissa(7005), 2, kWireM02, 3}})}),
                   kIncremental);
  BOOST_REQUIRE_EQUAL(reordered.commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(reordered.trades.size(), 1u);
  BOOST_CHECK_EQUAL(reordered.trades.front().key.sequence.value(), 3u);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 4u);
  expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::sell), {{7005, 1}}, true);
  BOOST_CHECK(core.store->available());
}

// Fail-closed half: the same mixed event with a hole in M02's combined set (trade 1, book
// 3) discards the whole event. The scope is every instrument the event staged, so the gap
// list holds M01, M02 and M03 in InstrumentId order at packet 12 with REPORT_CONTINUITY;
// no trade, row or baseline of any of them survives. A candidate at the last committed
// cut is refused; one at packet 12 installs and replays the retained packet 13.
BOOST_AUTO_TEST_CASE(multi_instrument_report_hole_gaps_every_staged_instrument) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  BOOST_REQUIRE_EQUAL(
      core.deliver(
              datagram(11, 50,
                       {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
              kIncremental)
          .commits.size(),
      1u);

  const auto refused = core.deliver(
      datagram(12, 60,
               {trade_message(0x01,
                              {{mantissa(6999), 1, kWireM01, 2}, {mantissa(7005), 2, kWireM02, 1}}),
                book_message(0x84, {{mantissa(7005), 3, kWireM02, 3, {}, 1, 0, '1'},
                                    {mantissa(6999), 3, kWireM01, 3, {}, 1, 1, '0'},
                                    {mantissa(6990), 1, kWireM03, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  expect_fail_closed(
      core, refused,
      {all_instruments(), "REPORT_CONTINUITY", "REPORT_CONTINUITY", 12, cut(11, 0, 8)});
  BOOST_CHECK_EQUAL(baseline(core, kM01), 1u);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 0u);
  BOOST_CHECK_EQUAL(baseline(core, kM03), 0u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
  BOOST_CHECK_EQUAL(core.side(kM02, c::BookDomain::explicit_book, Side::sell).levels.size(), 0u);
  BOOST_CHECK_EQUAL(core.side(kM03, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

  // Packet 13 (M03 change to 2, RptSeq 2 after the snapshot's 1) is retained.
  const auto next = core.deliver(
      datagram(13, 70, {book_message(0x84, {{mantissa(6990), 2, kWireM03, 2, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_CHECK(next.commits.empty());
  BOOST_CHECK(!core.store->available());

  const auto before = core.store->current();
  auto short_cut = core.try_anchor(11, 0, 8, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 6999, 4, 1)});
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK(core.store->current() == before);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().size(), 3u);

  auto covering = core.try_anchor(12, 1, 9, 2, {{id(kM01), 3}, {id(kM02), 3}, {id(kM03), 1}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 6999, 3, 3),
                                   snapshot_level(core, kM02, Side::sell, 7005, 3, 3),
                                   snapshot_level(core, kM03, Side::buy, 6990, 1, 1)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 1u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.store->current()->cut == cut(13, 0, 10));
  expect_levels(core.side(kM03, c::BookDomain::explicit_book, Side::buy), {{6990, 2}}, true);
  BOOST_CHECK_EQUAL(baseline(core, kM03), 2u);
  for (const auto &instrument : all_instruments())
    BOOST_CHECK(core.store->state(instrument)->validity == c::Validity::valid);
}

// A never-updated instrument (baseline zero, NeverUpdated) whose first report is a trade:
// trade-only RptSeq 1 commits, emits one trade with exact units, advances the baseline to
// 1 and changes no depth; the next book row continues at 2. RptSeq 2 instead is a report
// hole that fails closed on M02 alone.
BOOST_AUTO_TEST_CASE(baseline_zero_instrument_accepts_a_first_trade_only_report) {
  {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    BOOST_CHECK(!core.store->state(id(kM02))->report_baseline.has_value());
    const auto print = core.deliver(
        datagram(11, 50, {trade_message(0x81, {{mantissa(7005), 2, kWireM02, 1}})}), kIncremental);
    BOOST_REQUIRE_EQUAL(print.commits.size(), 1u);
    BOOST_CHECK(print.invalidations.empty());
    BOOST_CHECK(print.commits.front()->cut == cut(11, 0, 8));
    BOOST_REQUIRE_EQUAL(print.trades.size(), 1u);
    const auto &trade = print.trades.front();
    BOOST_CHECK(trade.instrument == id(kM02));
    BOOST_CHECK_EQUAL(trade.key.sequence.value(), 1u);
    BOOST_CHECK_EQUAL(trade.price.coefficient, 7005);
    BOOST_CHECK_EQUAL(trade.native_quantity, 2);
    BOOST_CHECK(trade.unit == QuantityDomain::contract);
    BOOST_CHECK(trade.cut == cut(11, 0, 8));
    BOOST_CHECK(!trade.aggressor_side.has_value());
    BOOST_CHECK(!trade.native_trade_entry_id.has_value());
    BOOST_CHECK_EQUAL(baseline(core, kM02), 1u);
    BOOST_CHECK_EQUAL(baseline(core, kM01), 0u);
    BOOST_CHECK_EQUAL(baseline(core, kM03), 0u);
    for (const auto domain : {c::BookDomain::explicit_book, c::BookDomain::disseminated_implied})
      for (const auto which : {Side::buy, Side::sell})
        BOOST_CHECK_EQUAL(core.side(kM02, domain, which).levels.size(), 0u);
    BOOST_CHECK(core.store->available());

    const auto quote = core.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(7006), 1, kWireM02, 2, {}, 1, 0, '1'}})}),
        kIncremental);
    BOOST_REQUIRE_EQUAL(quote.commits.size(), 1u);
    BOOST_CHECK_EQUAL(baseline(core, kM02), 2u);
    expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::sell), {{7006, 1}}, true);
  }
  {
    FakeCore core;
    core.anchor(10, 0, 7, 1, core.zero_baselines());
    const auto hole = core.deliver(
        datagram(11, 50, {trade_message(0x81, {{mantissa(7005), 2, kWireM02, 2}})}), kIncremental);
    expect_fail_closed(core, hole,
                       {{id(kM02)}, "REPORT_CONTINUITY", "REPORT_CONTINUITY", 11, cut(10, 0, 7)});
    BOOST_CHECK(!core.store->state(id(kM02))->report_baseline.has_value());
    expect_only_covering_recovery_restores(core, "trade-only report hole");
  }
}

// Recovery across a baseline-zero trade: a midstream owner retains the trade-only packet;
// a snapshot naming M02 NeverUpdated (0) installs, and the replayed trade is RptSeq 1,
// marked recovered, and advances M02 to 1.
BOOST_AUTO_TEST_CASE(recovery_replays_a_first_trade_on_a_baseline_zero_instrument) {
  FakeCore core;
  const auto retained = core.deliver(
      datagram(12, 60, {trade_message(0x81, {{mantissa(7005), 2, kWireM02, 1}})}), kIncremental);
  BOOST_CHECK(retained.commits.empty());
  BOOST_CHECK(retained.trades.empty());
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());

  auto installed =
      core.try_anchor(11, 0, 7, 1, core.zero_baselines(), core.reducer->loss_generation());
  if (!installed)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(installed.error().error) +
               " " + installed.error().field);
  BOOST_CHECK_EQUAL(installed.value().replayed_events, 1u);
  BOOST_REQUIRE_EQUAL(core.installed.trades.size(), 1u);
  BOOST_CHECK(core.installed.trades.front().recovered);
  BOOST_CHECK(core.installed.trades.front().instrument == id(kM02));
  BOOST_CHECK_EQUAL(core.installed.trades.front().key.sequence.value(), 1u);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 1u);
  BOOST_CHECK_EQUAL(core.side(kM02, c::BookDomain::explicit_book, Side::sell).levels.size(), 0u);
  BOOST_CHECK(core.store->current()->cut == cut(12, 0, 8));
  BOOST_CHECK(core.store->available());
}

// --- §5 startup buffering under FROM_PACKET_ONE ---
//
// A FROM_PACKET_ONE book is built from packet 1 without an installed snapshot, so its
// tail knowledge is not part of these expectations: levels are compared with
// `expect_prices` until a recovery installs, and with `expect_levels` afterwards.

// A drain that stops partway: packets 1..3 are held before any definition. When the loop
// completes, packet 1 commits as event 1 at the drain stamp; packet 2 (an M01 row priced
// above the catalog bound) is discarded, so M01 holds a PRICE_DOMAIN gap at packet 2 and
// recovery is requested after cut (1, 0, 1); packet 3 is not applied but stays retained
// as a recovery successor. A candidate at cut 1 is refused; one at cut 2 replays packet 3.
BOOST_AUTO_TEST_CASE(startup_drain_stops_at_a_defective_held_event) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  const std::vector<std::vector<std::uint8_t>> packets{
      datagram(1, 50, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
      datagram(2, 60, {book_message(0x84, {{mantissa(10200), 1, kWireM01, 2, {}, 2, 0, '0'}})}),
      datagram(3, 70, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 3, {}, 2, 0, '0'}})})};
  for (const auto &packet : packets) {
    const auto held = core.deliver(packet, kIncremental);
    BOOST_CHECK(held.commits.empty());
    BOOST_CHECK(held.invalidations.empty());
    BOOST_CHECK(held.requests.empty());
    BOOST_CHECK(held.faults.empty());
  }
  BOOST_CHECK(!core.store->available());

  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto drain_ns = core.now_ns;
  const auto loop = core.definition_loop_completed();
  BOOST_REQUIRE_EQUAL(loop.commits.size(), 1u);
  BOOST_CHECK(loop.commits.front()->cut == cut(1, 0, 1));
  // Drained events are applied by the core now, so they carry the drain stamp.
  BOOST_CHECK_EQUAL(loop.commits.front()->commit_stamp.value_ns, drain_ns);
  BOOST_REQUIRE_EQUAL(loop.invalidations.size(), 1u);
  BOOST_CHECK(loop.invalidations.front().instruments == std::vector<InstrumentId>{id(kM01)});
  BOOST_CHECK_EQUAL(loop.invalidations.front().reason, "PRICE_DOMAIN");
  BOOST_CHECK(loop.invalidations.front().validity == c::Validity::invalid);
  BOOST_CHECK(loop.invalidations.front().synchronization == c::SynchronizationState::gap_detected);
  BOOST_CHECK(loop.invalidations.front().last_cut == cut(1, 0, 1));
  BOOST_CHECK(has_fault(loop, "UNSUPPORTED_MATERIAL", {id(kM01)}));
  BOOST_REQUIRE_EQUAL(loop.requests.size(), 1u);
  BOOST_CHECK_EQUAL(loop.requests.front().reason, "PRICE_DOMAIN");
  BOOST_CHECK(loop.requests.front().after_cut == cut(1, 0, 1));
  BOOST_REQUIRE_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().front().instrument == id(kM01));
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 2u);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().reason, "PRICE_DOMAIN");
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK(core.store->state(id(kM01))->validity == c::Validity::invalid);
  BOOST_CHECK(core.store->state(id(kM01))->synchronization ==
              c::SynchronizationState::gap_detected);
  // Packet 1's committed row is the last diagnostic state; packet 3 was not applied.
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});
  BOOST_CHECK_EQUAL(baseline(core, kM01), 1u);
  BOOST_CHECK(core.reducer->committed_cut() == cut(1, 0, 1));

  // A later packet is a recovery successor, not a commit.
  const auto later = core.deliver(
      datagram(4, 80, {book_message(0x84, {{mantissa(6997), 1, kWireM01, 4, {}, 3, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(later.commits.empty());

  const auto before = core.store->current();
  auto short_cut = core.try_anchor(1, 0, 1, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 6999, 4, 1)});
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK_EQUAL(short_cut.error().field, "/install/known_loss");
  BOOST_CHECK(core.store->current() == before);

  // The snapshot after packet 2 shows M01 bid 4 @ 69.99 at report 2; packets 3 and 4
  // (still retained) replay on top of it.
  auto covering = core.try_anchor(2, 0, 2, 1, {{id(kM01), 2}, {id(kM02), 0}, {id(kM03), 0}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 6999, 4, 2)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 2u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.store->current()->cut == cut(4, 0, 4));
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6998, 2}, {6997, 1}}, true);
  BOOST_CHECK_EQUAL(baseline(core, kM01), 4u);
}

// The drain can also be triggered by the next selected packet: definitions are recorded
// without a loop notification, so packet 2's arrival first applies held packet 1 and then
// packet 2 itself, in sequence order, both stamped with packet 2's core admission. A loop
// completion afterwards drains nothing again.
BOOST_AUTO_TEST_CASE(next_packet_drains_held_events_when_definitions_are_ready) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  const auto held = core.deliver(
      datagram(1, 50, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(held.commits.empty());
  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));

  const auto arrival_ns = core.now_ns;
  const auto both = core.deliver(
      datagram(2, 60, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(both.commits.size(), 2u);
  BOOST_CHECK(both.commits[0]->cut == cut(1, 0, 1));
  BOOST_CHECK(both.commits[1]->cut == cut(2, 0, 2));
  BOOST_CHECK_EQUAL(both.commits[0]->commit_stamp.value_ns, arrival_ns);
  BOOST_CHECK_EQUAL(both.commits[1]->commit_stamp.value_ns, arrival_ns);
  BOOST_CHECK(both.invalidations.empty());
  BOOST_CHECK(both.requests.empty());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}, {6998, 2}});

  const auto loop = core.definition_loop_completed();
  BOOST_CHECK(loop.commits.empty());
  BOOST_CHECK(loop.invalidations.empty());
  BOOST_CHECK(core.store->available());
}

// Drained events are core admissions at the drain: an event held open across packets 1
// and 2 (no end bit until packet 2) arms its timeout from the drain stamp, then commits
// at that stamp and cancels the same timer. Arrival stamps are not reused.
BOOST_AUTO_TEST_CASE(drained_events_are_stamped_and_timed_at_the_drain) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  BOOST_CHECK(core.deliver(datagram(1, 50,
                                    {book_message(
                                        0x00, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  BOOST_CHECK(core.deliver(datagram(2, 60,
                                    {book_message(
                                        0x84, {{mantissa(7001), 3, kWireM01, 2, {}, 1, 0, '1'}})}),
                           kIncremental)
                  .commits.empty());
  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  // Let time pass so arrival and drain stamps are clearly distinct.
  core.now_ns += 5'000'000;
  const auto drain_ns = core.now_ns;
  const auto loop = core.definition_loop_completed();
  BOOST_REQUIRE_EQUAL(loop.commits.size(), 1u);
  BOOST_CHECK(loop.commits.front()->cut == cut(2, 0, 1));
  BOOST_CHECK_EQUAL(loop.commits.front()->commit_stamp.value_ns, drain_ns);
  const auto armed = timer(loop, TimerKind::event_timeout, true);
  const auto cancelled = timer(loop, TimerKind::event_timeout, false);
  BOOST_REQUIRE(armed.has_value());
  BOOST_REQUIRE(cancelled.has_value());
  BOOST_CHECK(armed->timer == cancelled->timer);
  BOOST_CHECK_EQUAL(armed->deadline.value_ns,
                    drain_ns +
                        static_cast<std::int64_t>(ReceiverReducer::Limits{}.event_timeout_ns));
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7001, 3}});
  BOOST_CHECK(core.store->available());
}

// A delivery hole while events are held, repaired before the definitions resolve: packet
// 3 is buffered (repair window armed, nothing published because the owner was never
// available), packet 2 fills the hole and both are held in order; the loop then commits
// events 1..3 in sequence order and the owner becomes available with no recovery.
BOOST_AUTO_TEST_CASE(hole_repaired_while_events_are_held) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  BOOST_CHECK(core.deliver(datagram(1, 50,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  const auto ahead = core.deliver(
      datagram(3, 70, {book_message(0x84, {{mantissa(6997), 1, kWireM01, 3, {}, 3, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(ahead.selections.size(), 1u);
  BOOST_CHECK(ahead.selections.front().classification == SelectionClass::future_buffered);
  BOOST_CHECK(timer(ahead, TimerKind::ab_repair, true).has_value());
  BOOST_CHECK(ahead.invalidations.empty());
  BOOST_CHECK(ahead.requests.empty());

  const auto filled = core.deliver(
      datagram(2, 60, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(filled.commits.empty());
  BOOST_CHECK(filled.requests.empty());
  BOOST_CHECK(timer(filled, TimerKind::ab_repair, false).has_value());
  BOOST_CHECK(!core.reducer->needs_recovery());

  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto loop = core.definition_loop_completed();
  BOOST_REQUIRE_EQUAL(loop.commits.size(), 3u);
  for (std::uint32_t i = 0; i < 3; ++i)
    BOOST_CHECK(loop.commits[i]->cut == cut(i + 1, 0, i + 1));
  BOOST_CHECK(loop.requests.empty());
  BOOST_CHECK(core.store->available());
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6998, 2}, {6997, 1}});
}

// The definitions resolve while a hole is still open: held packet 1 is applied, but the
// owner stays unavailable because the incremental hole gates availability (§7.3). Packet
// 2 then repairs the hole, packets 2 and 3 commit, and availability is restored in the
// same turn.
BOOST_AUTO_TEST_CASE(definitions_resolve_while_a_hole_is_open) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  BOOST_CHECK(core.deliver(datagram(1, 50,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  BOOST_CHECK(core.deliver(datagram(3, 70,
                                    {book_message(
                                        0x84, {{mantissa(6997), 1, kWireM01, 3, {}, 3, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());

  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto loop = core.definition_loop_completed();
  BOOST_REQUIRE_EQUAL(loop.commits.size(), 1u);
  BOOST_CHECK(loop.commits.front()->cut == cut(1, 0, 1));
  BOOST_CHECK(!loop.commits.front()->available);
  BOOST_CHECK(loop.requests.empty());
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK(core.reducer->validity() != c::Validity::valid);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});

  const auto repaired = core.deliver(
      datagram(2, 60, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(repaired.commits.size(), 2u);
  BOOST_CHECK(repaired.commits[0]->cut == cut(2, 0, 2));
  BOOST_CHECK(repaired.commits[1]->cut == cut(3, 0, 3));
  BOOST_REQUIRE_EQUAL(repaired.availability_generations.size(), 1u);
  BOOST_CHECK(repaired.availability_generations.front()->available);
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.reducer->validity() == c::Validity::valid);
  BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::live);
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6998, 2}, {6997, 1}});
}

// A hole that expires while events are held: the repair deadline fires before packet 2
// arrives, so the channel is invalidated UNREPAIRED_GAP and recovery is requested with
// the missing packet 2 as its floor and no after_cut (nothing was ever committed). An
// unrepaired hole is not a discarded material event, so `unrecovered_gaps()` stays empty
// and needs_recovery holds the owner closed. The completed definition loop then drains
// nothing; a candidate at cut 1 is refused and one at cut 2 replays the buffered packet 3.
BOOST_AUTO_TEST_CASE(hole_expiring_while_events_are_held_requires_recovery) {
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one, std::vector<InstrumentId>{});
  BOOST_CHECK(core.deliver(datagram(1, 50,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  const auto ahead = core.deliver(
      datagram(3, 70, {book_message(0x84, {{mantissa(6997), 1, kWireM01, 3, {}, 3, 0, '0'}})}),
      kIncremental);
  const auto armed = timer(ahead, TimerKind::ab_repair, true);
  BOOST_REQUIRE(armed.has_value());

  TimerFired fired;
  fired.timer = armed->timer;
  fired.kind = TimerKind::ab_repair;
  fired.channel = ChannelId(kIncremental);
  fired.epoch = ChannelEpoch::make(1).value();
  fired.processing_generation = armed->processing_generation;
  fired.scheduled = armed->deadline;
  fired.fired = armed->deadline;
  const auto expired = core.reducer->apply(fired);
  BOOST_REQUIRE_EQUAL(expired.invalidations.size(), 1u);
  BOOST_CHECK(expired.invalidations.front().instruments.empty());
  BOOST_CHECK_EQUAL(expired.invalidations.front().reason, "UNREPAIRED_GAP");
  BOOST_CHECK(expired.invalidations.front().validity == c::Validity::invalid);
  BOOST_CHECK(expired.invalidations.front().synchronization ==
              c::SynchronizationState::gap_detected);
  BOOST_CHECK(has_fault(expired, "UNREPAIRED_GAP", {}));
  BOOST_REQUIRE_EQUAL(expired.requests.size(), 1u);
  BOOST_CHECK_EQUAL(expired.requests.front().reason, "UNREPAIRED_GAP");
  BOOST_CHECK(!expired.requests.front().after_cut.has_value());
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());

  for (const char *instrument : {kM01, kM02, kM03})
    core.verify(id(instrument));
  const auto loop = core.definition_loop_completed();
  BOOST_CHECK(loop.commits.empty());
  BOOST_CHECK(loop.availability_generations.empty());
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

  auto short_cut = core.try_anchor(1, 0, 1, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 6999, 4, 1)});
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(receiver_error_name(short_cut.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK_EQUAL(short_cut.error().field, "/install/known_loss");
  BOOST_CHECK(!core.store->available());

  auto covering = core.try_anchor(2, 0, 2, 1, {{id(kM01), 2}, {id(kM02), 0}, {id(kM03), 0}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 6999, 4, 2),
                                   snapshot_level(core, kM01, Side::buy, 6998, 2, 2)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 1u);
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.store->current()->cut == cut(3, 0, 3));
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6998, 2}, {6997, 1}}, true);
}

// --- §6.4 category-final markers: multi-packet, recovery replay and other categories ---

// The multi-packet form: the final-trade marker arrives in packet 11 and trade rows of the
// same event continue in packet 12. The event is discarded at packet 12 with channel
// scope; packet 11's rows are lost with it, and a candidate must reach packet 12.
BOOST_AUTO_TEST_CASE(category_after_final_across_packets_is_discarded) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto opened = core.deliver(
      datagram(11, 50, {trade_message(0x01, {{mantissa(7000), 1, kWireM01, 1}})}), kIncremental);
  BOOST_CHECK(opened.commits.empty());
  BOOST_CHECK(opened.invalidations.empty());
  BOOST_CHECK(opened.faults.empty());
  const auto continued = core.deliver(
      datagram(12, 60, {trade_message(0x81, {{mantissa(7000), 1, kWireM01, 2}})}), kIncremental);
  expect_fail_closed(core, continued,
                     {{}, "CATEGORY_AFTER_FINAL", "EVENT_INDICATOR", 12, cut(10, 0, 7)});
  BOOST_CHECK_EQUAL(baseline(core, kM01), 0u);

  // The next valid event (packet 13) is retained; cut 10 is refused, cut 12 installs it.
  BOOST_CHECK(core.deliver(datagram(13, 70,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  const auto before = core.store->current();
  auto short_cut =
      core.try_anchor(10, 0, 7, 1, core.zero_baselines(), core.reducer->loss_generation());
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(short_cut.error().field, "/install/known_loss");
  BOOST_CHECK(core.store->current() == before);
  auto covering =
      core.try_anchor(12, 0, 8, 1, core.zero_baselines(), core.reducer->loss_generation());
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 1u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
}

// A retained successor that continues a category after its final marker makes the
// installation replay fail: the candidate at the gap packet is refused RECOVERY_COVERAGE
// with the published generation, gaps, cut and recovery state unchanged, and a cut
// covering the defective successor installs.
BOOST_AUTO_TEST_CASE(category_after_final_successor_fails_installation_replay) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto first = core.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 0, {}, 1, 0, '0'}})}),
      kIncremental);
  expect_fail_closed(core, first, m01("REPORT_ZERO", "REPORT_CONTINUITY"));
  // Packet 12: one event of two explicit messages, both carrying the explicit-final bit.
  const auto defective = core.deliver(
      datagram(12, 60,
               {book_message(0x04, {{mantissa(6999), 4, kWireM01, 1, {}, 1, 0, '0'}}),
                book_message(0x84, {{mantissa(7001), 3, kWireM01, 2, {}, 1, 0, '1'}})}),
      kIncremental);
  BOOST_CHECK(defective.commits.empty());
  BOOST_CHECK(defective.invalidations.empty());
  BOOST_CHECK(defective.faults.empty());

  const auto before = core.store->current();
  auto replay_fails =
      core.try_anchor(11, 0, 8, 1, core.zero_baselines(), core.reducer->loss_generation());
  BOOST_REQUIRE(!replay_fails);
  BOOST_CHECK_EQUAL(receiver_error_name(replay_fails.error().error), "RECOVERY_COVERAGE");
  BOOST_CHECK_EQUAL(replay_fails.error().field, "CATEGORY_AFTER_FINAL");
  BOOST_CHECK(core.store->current() == before);
  BOOST_CHECK(core.installed.commits.empty());
  BOOST_CHECK(core.reducer->committed_cut() == cut(10, 0, 7));
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_REQUIRE_EQUAL(core.reducer->unrecovered_gaps().size(), 1u);
  BOOST_CHECK_EQUAL(core.reducer->unrecovered_gaps().front().packet, 11u);
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

  // The snapshot at the end of packet 12 (two messages) covers both defective packets.
  auto covering =
      core.try_anchor(12, 1, 9, 2, core.zero_baselines(), core.reducer->loss_generation());
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK_EQUAL(covering.value().replayed_events, 0u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK(core.store->current()->cut == cut(12, 1, 9));
}

// Positive half of the uniform rule: a final marker ends only its own category. Explicit
// rows after the trade-final bit, implied rows after the explicit-final bit, and explicit
// rows after a trade message carrying the implied-final bit all commit.
BOOST_AUTO_TEST_CASE(final_markers_end_only_their_own_category) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto mixed = core.deliver(
      datagram(11, 50,
               {trade_message(0x01, {{mantissa(7000), 1, kWireM01, 1}}),
                book_message(0x04, {{mantissa(6999), 4, kWireM01, 2, {}, 1, 0, '0'}}),
                book_message(0x90, {{mantissa(6998), 2, kWireM01, 3, {}, 1, 0, 'E'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(mixed.commits.size(), 1u);
  BOOST_CHECK(mixed.faults.empty());
  BOOST_CHECK_EQUAL(baseline(core, kM01), 3u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}}, true);
  expect_prices(core.side(kM01, c::BookDomain::disseminated_implied, Side::buy), {{6998, 2}});

  const auto implied_marker_on_trade = core.deliver(
      datagram(12, 60,
               {trade_message(0x11, {{mantissa(6999), 1, kWireM01, 4}}),
                book_message(0x84, {{mantissa(6999), 3, kWireM01, 5, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(implied_marker_on_trade.commits.size(), 1u);
  BOOST_CHECK(implied_marker_on_trade.faults.empty());
  BOOST_CHECK_EQUAL(baseline(core, kM01), 5u);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 3}}, true);
  BOOST_CHECK(core.store->available());
}

// --- EVENT_TIMEOUT: fails closed through the recovery floor, without a gap entry ---

// An event whose end never arrives is discarded when its timeout fires. Unlike the
// discard_material reasons it records no `unrecovered_gaps()` entry, but it still fails
// closed: the channel is INVALID/GAP_DETECTED with EVENT_TIMEOUT, recovery is requested
// with the event's first packet as the floor, a late end is retained rather than applied,
// a candidate at the last committed cut is refused and only one covering the event
// installs.
BOOST_AUTO_TEST_CASE(event_timeout_fails_closed_through_the_recovery_floor) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  const auto opened = core.deliver(
      datagram(11, 50, {book_message(0x04, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  const auto armed = timer(opened, TimerKind::event_timeout, true);
  BOOST_REQUIRE(armed.has_value());
  TimerFired fired;
  fired.timer = armed->timer;
  fired.kind = TimerKind::event_timeout;
  fired.channel = ChannelId(kIncremental);
  fired.epoch = ChannelEpoch::make(1).value();
  fired.processing_generation = armed->processing_generation;
  fired.scheduled = armed->deadline;
  fired.fired = armed->deadline;
  const auto expired = core.reducer->apply(fired);
  BOOST_REQUIRE_EQUAL(expired.invalidations.size(), 1u);
  BOOST_CHECK(expired.invalidations.front().instruments.empty());
  BOOST_CHECK_EQUAL(expired.invalidations.front().reason, "EVENT_TIMEOUT");
  BOOST_CHECK(expired.invalidations.front().validity == c::Validity::invalid);
  BOOST_CHECK(expired.invalidations.front().synchronization ==
              c::SynchronizationState::gap_detected);
  BOOST_CHECK(has_fault(expired, "EVENT_BOUNDS", {}));
  BOOST_REQUIRE_EQUAL(expired.requests.size(), 1u);
  BOOST_CHECK_EQUAL(expired.requests.front().reason, "EVENT_TIMEOUT");
  BOOST_CHECK(expired.requests.front().after_cut == cut(10, 0, 7));
  BOOST_CHECK(core.reducer->needs_recovery());
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK_EQUAL(core.side(kM01, c::BookDomain::explicit_book, Side::buy).levels.size(), 0u);

  // A late end for the discarded event does not revive it: packet 12 is retained.
  BOOST_CHECK(core.deliver(datagram(12, 60,
                                    {book_message(
                                        0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  BOOST_CHECK(!core.store->available());

  const auto before = core.store->current();
  auto short_cut =
      core.try_anchor(10, 0, 7, 1, core.zero_baselines(), core.reducer->loss_generation());
  BOOST_REQUIRE(!short_cut);
  BOOST_CHECK_EQUAL(short_cut.error().field, "/install/known_loss");
  BOOST_CHECK(core.store->current() == before);

  // The snapshot after the completed event (its end is in packet 12) installs.
  auto covering = core.try_anchor(12, 0, 8, 1, {{id(kM01), 2}, {id(kM02), 0}, {id(kM03), 0}},
                                  core.reducer->loss_generation(),
                                  {snapshot_level(core, kM01, Side::buy, 7000, 5, 2),
                                   snapshot_level(core, kM01, Side::buy, 6999, 4, 2)});
  if (!covering)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(covering.error().error) +
               " " + covering.error().field);
  BOOST_CHECK(core.store->available());
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}, {6999, 4}},
                true);
}

// The replay target W of an exhausted delivery domain (T9f). §6.3: "at u32 max, use an
// explicit exhausted state rather than wrapping next"; §8.1: W covers "the highest already
// admitted incremental packet". Anchor at (MAX-2,0,7); packet MAX-1 opens event 8 (M01
// report 1, no end) and packet MAX continues it (M01 report 2, no end), exhausting the
// cursor. The event times out with floor MAX-1. A candidate at (MAX-1,0,8) reaches that
// floor, but packet MAX was already admitted, so W is MAX: installation replays MAX from
// its retained bytes (report 2 continues the snapshot's baseline 1 as a trailing open
// event, invisible) and the cursor stays exhausted. Before T9f, W stopped at MAX-1 and the
// installation reopened the exhausted domain at processing_next = MAX.
BOOST_AUTO_TEST_CASE(exhausted_domain_replay_target_reaches_the_last_packet) {
  constexpr std::uint32_t kMax = UINT32_MAX;
  FakeCore core;
  core.anchor(kMax - 2, 0, 7, 1, core.zero_baselines());
  // No category-final bit yet: the book category continues in packet MAX (§6.4).
  const auto opened = core.deliver(
      datagram(kMax - 1, 50,
               {book_message(0x00, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(opened.commits.empty());
  const auto armed = timer(opened, TimerKind::event_timeout, true);
  BOOST_REQUIRE(armed.has_value());
  BOOST_CHECK(core.deliver(datagram(kMax, 60,
                                    {book_message(
                                        0x04, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  BOOST_REQUIRE(core.reducer->cursors(ChannelId(kIncremental))->processing_exhausted);

  TimerFired fired;
  fired.timer = armed->timer;
  fired.kind = TimerKind::event_timeout;
  fired.channel = ChannelId(kIncremental);
  fired.epoch = ChannelEpoch::make(1).value();
  fired.processing_generation = armed->processing_generation;
  fired.scheduled = armed->deadline;
  fired.fired = armed->deadline;
  const auto expired = core.reducer->apply(fired);
  BOOST_REQUIRE_EQUAL(expired.requests.size(), 1u);
  BOOST_CHECK_EQUAL(expired.requests.front().reason, "EVENT_TIMEOUT");
  BOOST_CHECK(!core.store->available());

  auto installed = core.try_anchor(kMax - 1, 0, 8, 1, {{id(kM01), 1}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 7000, 5, 1)});
  if (!installed)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(installed.error().error) +
               " " + installed.error().field);
  BOOST_CHECK(installed.value().final_cut == cut(kMax - 1, 0, 8));
  BOOST_CHECK_EQUAL(installed.value().replayed_events, 0u);
  const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
  BOOST_CHECK(cursors->processing_exhausted);
  BOOST_CHECK(!cursors->processing_next.has_value());
  BOOST_CHECK(core.store->available());
  // The trailing event's report 2 stays staged: only the snapshot's level is published.
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}}, true);
  BOOST_CHECK_EQUAL(baseline(core, kM01), 1u);
}

// A full cut at the last packet of an exhausted domain (T9g). Same start as above, but
// the candidate's cut is (MAX,0,8) with k = 1: event 8 ended in packet MAX, so the cut
// covers every admitted packet and no successor exists or is needed. The installation
// succeeds, publishes the snapshot's books and leaves the cursor exhausted. Before T9g
// the resume position q + 1 wrapped to packet 0, so the candidate was refused with
// `/install/successor_hole` (and would otherwise have set processing_next to 0).
BOOST_AUTO_TEST_CASE(full_cut_at_the_last_packet_of_an_exhausted_domain_installs) {
  constexpr std::uint32_t kMax = UINT32_MAX;
  FakeCore core;
  core.anchor(kMax - 2, 0, 7, 1, core.zero_baselines());
  const auto opened = core.deliver(
      datagram(kMax - 1, 50,
               {book_message(0x00, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental);
  const auto armed = timer(opened, TimerKind::event_timeout, true);
  BOOST_REQUIRE(armed.has_value());
  BOOST_CHECK(core.deliver(datagram(kMax, 60,
                                    {book_message(
                                        0x04, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());
  BOOST_REQUIRE(core.reducer->cursors(ChannelId(kIncremental))->processing_exhausted);
  TimerFired fired;
  fired.timer = armed->timer;
  fired.kind = TimerKind::event_timeout;
  fired.channel = ChannelId(kIncremental);
  fired.epoch = ChannelEpoch::make(1).value();
  fired.processing_generation = armed->processing_generation;
  fired.scheduled = armed->deadline;
  fired.fired = armed->deadline;
  BOOST_REQUIRE_EQUAL(core.reducer->apply(fired).requests.size(), 1u);

  auto installed = core.try_anchor(kMax, 0, 8, 1, {{id(kM01), 2}, {id(kM02), 0}, {id(kM03), 0}},
                                   core.reducer->loss_generation(),
                                   {snapshot_level(core, kM01, Side::buy, 7000, 5, 2),
                                    snapshot_level(core, kM01, Side::buy, 6999, 4, 2)});
  if (!installed)
    BOOST_FAIL(std::string("install refused: ") + receiver_error_name(installed.error().error) +
               " " + installed.error().field);
  BOOST_CHECK(installed.value().final_cut == cut(kMax, 0, 8));
  BOOST_CHECK_EQUAL(installed.value().replayed_events, 0u);
  const auto *cursors = core.reducer->cursors(ChannelId(kIncremental));
  BOOST_CHECK(cursors->processing_exhausted);
  BOOST_CHECK(!cursors->processing_next.has_value());
  BOOST_CHECK(core.store->available());
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}, {6999, 4}},
                true);
  BOOST_CHECK_EQUAL(baseline(core, kM01), 2u);
  // Nothing can follow in the exhausted domain: a later copy of packet MAX is only
  // compared against its cached bytes and changes nothing.
  const auto duplicate = core.deliver(
      datagram(kMax, 60, {book_message(0x04, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental, c::ObservationPath::b);
  BOOST_CHECK(duplicate.commits.empty());
  BOOST_CHECK(duplicate.invalidations.empty());
  BOOST_CHECK(core.store->available());
}

// FAILED does not depend on a pending recovery (T9g; review T7s finding 3). The owner
// commits packet 11, then packet 13 arrives with 12 missing: GAP_DETECTED with the A/B
// repair window armed and, as §7.3 allows, no recovery request yet. Recovery is then
// failed explicitly (FAILED, as an exhausted episode leaves it) while `needs_recovery()`
// is still false. When packet 12 repairs the hole, packets 12 and 13 still commit their
// events, but the owner must stay INVALID/FAILED and unavailable: the availability gates
// refuse a FAILED owner on their own. Before T9g the repaired hole restored VALID/LIVE.
BOOST_AUTO_TEST_CASE(failed_owner_stays_unavailable_when_its_hole_is_repaired) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  BOOST_REQUIRE_EQUAL(
      core.deliver(
              datagram(11, 50,
                       {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}),
              kIncremental)
          .commits.size(),
      1u);
  BOOST_REQUIRE(core.store->available());
  const auto gap = core.deliver(
      datagram(13, 70, {book_message(0x84, {{mantissa(6998), 2, kWireM01, 3, {}, 3, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(gap.invalidations.size(), 1u);
  BOOST_CHECK(gap.invalidations.front().synchronization == c::SynchronizationState::gap_detected);
  BOOST_CHECK(gap.requests.empty());
  BOOST_REQUIRE(!core.reducer->needs_recovery());

  ReducerOutput failed;
  core.reducer->fail_recovery("RECOVERY_EXHAUSTED", core.stamp(), failed);
  BOOST_REQUIRE_EQUAL(failed.invalidations.size(), 1u);
  BOOST_REQUIRE(core.reducer->synchronization() == c::SynchronizationState::failed);
  BOOST_REQUIRE(!core.reducer->needs_recovery());

  const auto repaired = core.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK_EQUAL(repaired.commits.size(), 2u);
  BOOST_CHECK(repaired.availability_generations.empty());
  BOOST_CHECK(repaired.requests.empty());
  for (const auto &commit : repaired.commits) {
    BOOST_CHECK(!commit->available);
    BOOST_CHECK(commit->synchronization == c::SynchronizationState::failed);
  }
  BOOST_CHECK(core.reducer->synchronization() == c::SynchronizationState::failed);
  BOOST_CHECK(core.reducer->validity() == c::Validity::invalid);
  BOOST_CHECK(!core.store->available());
  BOOST_CHECK(core.store->current()->synchronization == c::SynchronizationState::failed);
  // The books keep following the feed diagnostically (reports 2 and 3 applied).
  BOOST_CHECK_EQUAL(baseline(core, kM01), 3u);
}

// --- The real publisher's event shape (cme_publisher.cpp finish(), lines 324-396) ---

namespace {

// Rows per publisher message: (kMaxPacket 1420 - packet header 12 - message header 10 -
// root 11 - dimension 3 - empty order group 8) / entry 32, transcribed from finish().
constexpr std::size_t kPublisherFit = 43;
// The publisher's largest packet, header included (CmePublisher::kMaxPacket).
constexpr std::size_t kPublisherPacket = 1420;

// Chunk one category's rows into messages of at most kPublisherFit rows, as finish()
// does: only the last chunk carries `last_bit`, plus the event end when `ends_event`.
template <class Row, class Build>
void chunk(std::vector<std::vector<std::uint8_t>> &messages, const std::vector<Row> &rows,
           std::uint8_t last_bit, bool ends_event, Build build) {
  for (std::size_t from = 0; from < rows.size(); from += kPublisherFit) {
    const auto count = std::min(kPublisherFit, rows.size() - from);
    const bool last = from + count == rows.size();
    const auto indicator = static_cast<std::uint8_t>(last ? last_bit | (ends_event ? 0x80 : 0) : 0);
    const auto begin = rows.begin() + static_cast<std::ptrdiff_t>(from);
    messages.push_back(
        build(indicator, std::vector<Row>(begin, begin + static_cast<std::ptrdiff_t>(count))));
  }
}

// Pack messages into datagrams as pack() does: a new packet starts when the next message
// would push the current one past kPublisherPacket bytes, header included.
std::vector<std::vector<std::uint8_t>> pack(const std::vector<std::vector<std::uint8_t>> &messages,
                                            std::uint32_t first_sequence) {
  std::vector<std::vector<std::vector<std::uint8_t>>> grouped;
  std::size_t size = 0;
  for (const auto &m : messages) {
    if (grouped.empty() || size + m.size() > kPublisherPacket) {
      grouped.emplace_back();
      size = 12;
    }
    grouped.back().push_back(m);
    size += m.size();
  }
  std::vector<std::vector<std::uint8_t>> packets;
  for (std::size_t i = 0; i < grouped.size(); ++i)
    packets.push_back(datagram(first_sequence + static_cast<std::uint32_t>(i), 50, grouped[i]));
  return packets;
}

} // namespace

// One event shaped exactly as the publisher emits it: 45 trades (two messages, bit 0 on the
// second), 44 explicit rows (two messages, bit 2 on the second) and 45 implied rows (two
// messages, bits 4 and 7 on the second), packed into six packets 11..16:
//   P11 trades 1-43 (1420 bytes), P12 trades 44-45, P13 explicit 1-43, P14 explicit 44,
//   P15 implied 1-43, P16 implied 44-45.
// Reports are numbered per instrument in source order before category packing, as the
// publisher does, so M01's explicit rows (1-20) precede its implied rows (21-65) and M02's
// trades (1-45) precede its quotes (46-65). Nothing commits before packet 16; then exactly
// one generation commits with the books, trades and baselines written below, no fault,
// no recovery request and no unrecovered gap.
BOOST_AUTO_TEST_CASE(publisher_shaped_multi_packet_event_commits_exactly) {
  FakeCore core;
  core.anchor(10, 0, 7, 1, core.zero_baselines());
  std::vector<TradeRow> trades;
  for (std::uint32_t k = 0; k < 45; ++k)
    trades.push_back({mantissa(6950), 1, kWireM02, k + 1});
  // One side of `count` explicit levels, best first, quantities 1..count, inserted at the
  // next rank each time and numbered from `first_report`.
  std::vector<BookRow> quotes;
  const auto side = [&quotes](std::int64_t best, std::int64_t step, std::int32_t security,
                              std::uint32_t first_report, std::uint32_t count, char type) {
    for (std::uint32_t k = 0; k < count; ++k)
      quotes.push_back({mantissa(best + step * static_cast<std::int64_t>(k)),
                        static_cast<std::int32_t>(k + 1),
                        security,
                        first_report + k,
                        {},
                        static_cast<std::uint8_t>(k + 1),
                        0,
                        type});
  };
  side(7000, -1, kWireM01, 1, 10, '0');
  side(7001, 1, kWireM01, 11, 10, '1');
  side(6950, -1, kWireM02, 46, 10, '0');
  side(6951, 1, kWireM02, 56, 10, '1');
  side(6800, -1, kWireM03, 1, 4, '0');
  // M01's implied bid: one insert and 43 same-rank quantity changes, then an implied ask.
  std::vector<BookRow> implied;
  implied.push_back({mantissa(6998), 1, kWireM01, 21, {}, 1, 0, 'E'});
  for (std::uint32_t k = 0; k < 43; ++k)
    implied.push_back(
        {mantissa(6998), static_cast<std::int32_t>(k + 2), kWireM01, 22 + k, {}, 1, 1, 'E'});
  implied.push_back({mantissa(7003), 1, kWireM01, 65, {}, 1, 0, 'F'});
  BOOST_REQUIRE_EQUAL(quotes.size(), 44u);
  BOOST_REQUIRE_EQUAL(implied.size(), 45u);

  std::vector<std::vector<std::uint8_t>> messages;
  chunk(messages, trades, 0x01, false, trade_message);
  chunk(messages, quotes, 0x04, false, book_message);
  chunk(messages, implied, 0x10, true, book_message);
  BOOST_REQUIRE_EQUAL(messages.size(), 6u);
  const auto packets = pack(messages, 11);
  BOOST_REQUIRE_EQUAL(packets.size(), 6u);
  BOOST_CHECK_EQUAL(packets.front().size(), kPublisherPacket);

  ReducerOutput last;
  for (std::size_t i = 0; i < packets.size(); ++i) {
    auto output = core.deliver(packets[i], kIncremental);
    BOOST_CHECK(output.faults.empty());
    BOOST_CHECK(output.invalidations.empty());
    BOOST_CHECK(output.requests.empty());
    if (i + 1 < packets.size())
      BOOST_CHECK(output.commits.empty());
    else
      last = std::move(output);
  }
  BOOST_REQUIRE_EQUAL(last.commits.size(), 1u);
  BOOST_CHECK(last.commits.front()->cut == cut(16, 0, 8));
  BOOST_CHECK(last.commits.front()->available);
  BOOST_REQUIRE_EQUAL(last.trades.size(), 45u);
  for (std::uint32_t k = 0; k < 45; ++k) {
    BOOST_CHECK(last.trades[k].instrument == id(kM02));
    BOOST_CHECK_EQUAL(last.trades[k].key.sequence.value(), k + 1);
    BOOST_CHECK_EQUAL(last.trades[k].price.coefficient, 6950);
    BOOST_CHECK_EQUAL(last.trades[k].native_quantity, 1);
    BOOST_CHECK(last.trades[k].cut == cut(16, 0, 8));
  }
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(!core.reducer->needs_recovery());
  BOOST_CHECK(core.store->available());
  BOOST_CHECK_EQUAL(baseline(core, kM01), 65u);
  BOOST_CHECK_EQUAL(baseline(core, kM02), 65u);
  BOOST_CHECK_EQUAL(baseline(core, kM03), 4u);
  std::vector<ExpectedLevel> m01_bids, m01_asks, m02_bids, m02_asks, m03_bids;
  for (std::int64_t k = 0; k < 10; ++k) {
    m01_bids.push_back({7000 - k, k + 1});
    m01_asks.push_back({7001 + k, k + 1});
    m02_bids.push_back({6950 - k, k + 1});
    m02_asks.push_back({6951 + k, k + 1});
  }
  for (std::int64_t k = 0; k < 4; ++k)
    m03_bids.push_back({6800 - k, k + 1});
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::buy), m01_bids, true);
  expect_levels(core.side(kM01, c::BookDomain::explicit_book, Side::sell), m01_asks, true);
  expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::buy), m02_bids, true);
  expect_levels(core.side(kM02, c::BookDomain::explicit_book, Side::sell), m02_asks, true);
  expect_levels(core.side(kM03, c::BookDomain::explicit_book, Side::buy), m03_bids, true);
  expect_prices(core.side(kM01, c::BookDomain::disseminated_implied, Side::buy), {{6998, 44}});
  expect_prices(core.side(kM01, c::BookDomain::disseminated_implied, Side::sell), {{7003, 1}});
}
