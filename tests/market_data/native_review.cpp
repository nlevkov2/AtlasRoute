// Second-review regression tests for the receiver reducer and owner runtime.
//
// Purpose and responsibilities
//   One test (or a small group) per confirmed finding of the second receiver review,
//   each driven through the production `OwnerRuntime`, `ReceiverReducer` and
//   `BookStore`, exactly as the component runner and replay drive them:
//     3. the successor buffer drops an oversized first packet safely, evicts repeatedly
//        until both budgets admit a packet, and keeps the dropped-position evidence a
//        recovery candidate must cover;
//     4. a completed snapshot loop advertising an incremental position beyond the
//        contiguous cursor proves possible tail loss: availability is withdrawn, the A/B
//        repair window starts and an unrepaired tail expires into recovery, while
//        receipt evidence is untouched;
//     5. a recovery installation applies expired auxiliary freshness gates in the same
//        generation (no actionable generation is published), and genuinely fresh loops
//        restore availability afterwards;
//     6. a materially conflicting definition from the definition feed quarantines and
//        invalidates an already published instrument at once;
//     7. when held readers exhaust immutable retention, a withdrawal still takes effect
//        through the store's bounded availability fence, the refusal is propagated and
//        recovery is requested, through a gap, an integrity fault and shutdown;
//     8. stream-scoped ingress loss affects only the owner that owns the stream (two
//        owners), while unknown scope fences both;
//     9. only an installed snapshot's coverage grants the covered-late exemption; a
//        position reached by ordinary processing does not;
//    10. a journal failure during processing, at the seal write, at the final flush or
//        at close changes the reported verdict (INCOMPLETE traces, no success).
//
// Role in the architecture
//   The fake core owner. Inputs reach the runtime as the runner delivers them; timer
//   firings come from `OwnerRuntime::due`. The runner-level journal failure (a real
//   `--journal /dev/full` run) is in `tools/test_receiver_live.py`; the reactor findings
//   (1, 2) and binary identity (11) have their own tests, named in the evidence index.
//
// Ownership and assumptions
//   * Every expected book, state and classification is written by hand from the
//     specification; nothing expected is read back from the implementation.
//   * The finding 3-9 tests compile against the pre-fix tree as well (the finding 10
//     test needs the journal output interface the fix introduced): where a test needs an
//     API the fix introduced (`BookStore::available`, `ReceiverReducer::quarantined`), a helper
//     detects it and otherwise reads the pre-fix equivalent, so each regression can be
//     observed failing before the fix with the same assertions.
#define BOOST_TEST_MODULE AtlasMarketDataReview
#include <boost/test/included/unit_test.hpp>

#include "runtime_harness.hpp"

namespace {

// Return whether an owner is actionable, through the recheck the specification
// requires (`BookStore::available`, which includes the availability fence). Before that
// API existed the only check was the current generation's own flag.
template <class Store> bool owner_available(const Store &store) {
  if constexpr (requires { store.available(); })
    return store.available();
  else {
    const auto generation = store.current();
    return generation && generation->available;
  }
}

// Return whether `instrument` is quarantined, or false where no such query exists.
template <class Reducer> bool is_quarantined(const Reducer &reducer, InstrumentId instrument) {
  if constexpr (requires { reducer.quarantined(instrument); })
    return reducer.quarantined(instrument);
  else
    return false;
}

// Return whether any selection in `output` has `classification`.
bool has_selection(const RuntimeOutput &output, SelectionClass classification) {
  return std::any_of(
      output.reducer.selections.begin(), output.reducer.selections.end(),
      [&](const Selection &selection) { return selection.classification == classification; });
}

// Build an exact baseline candidate at incremental cut (`packet`, `message`, `event`)
// with every energy baseline NeverUpdated, as an ALRC installation would supply it.
BaselineCandidate candidate_at(RuntimeHarness &harness, std::uint32_t packet, std::uint32_t message,
                               std::uint64_t event, std::uint32_t message_count = 1) {
  BaselineCandidate candidate;
  candidate.source = SnapshotSource::alrc;
  candidate.attempt = c::AttemptId::generated(9, 950 + packet).value();
  candidate.snapshot = c::SnapshotId::generated(9, 950 + packet).value();
  candidate.snapshot_sha256 = sha256("review-candidate-" + std::to_string(packet));
  candidate.cut = RuntimeHarness::cut(packet, message, event);
  candidate.cut_packet_message_count = message_count;
  candidate.baselines = {{id(kM01), 0}, {id(kM02), 0}, {id(kM03), 0}};
  std::sort(candidate.baselines.begin(), candidate.baselines.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  candidate.loss_generation = harness.runtime->reducer().loss_generation();
  return candidate;
}

// One complete-event packet carrying a single CL:M02 bid at report 1 (a small packet).
std::vector<std::uint8_t> small_packet(std::uint32_t sequence) {
  return datagram(sequence, 40 + sequence,
                  {book_message(0x84, {{mantissa(6000), 1, kWireM02, 1, {}, 1, 0, '0'}})});
}

// One complete-event packet with four CL:M01 rows at reports 1..4 (a large packet):
// bids 7000x5 and 6999x3, asks 7002x4 and 7003x1.
std::vector<std::uint8_t> large_packet(std::uint32_t sequence) {
  return datagram(sequence, 40 + sequence,
                  {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'},
                                       {mantissa(7002), 4, kWireM01, 2, {}, 1, 0, '1'},
                                       {mantissa(6999), 3, kWireM01, 3, {}, 2, 0, '0'},
                                       {mantissa(7003), 1, kWireM01, 4, {}, 2, 0, '1'}})});
}

// Deliver one complete energy definition loop at delivery sequences `first`..`first+2`.
// `conflicting_day_for` names a loop index whose maturity day is shifted by one, a
// material disagreement with the immutable catalog; -1 means none.
RuntimeOutput definition_loop(RuntimeHarness &harness, std::uint32_t first,
                              int conflicting_day_for = -1) {
  RuntimeOutput merged;
  for (std::size_t index = 0; index < kLoopOrder.size(); ++index) {
    const auto &row = kLoopOrder.at(index);
    const auto day =
        static_cast<std::uint8_t>(row.day + (static_cast<int>(index) == conflicting_day_for));
    merge(merged,
          harness.deliver(datagram(first + static_cast<std::uint32_t>(index), 50,
                                   {definition_message(row.wire, row.symbol, row.year, row.month,
                                                       day, 3, index + 1 == kLoopOrder.size())}),
                          kDefinitions));
  }
  return merged;
}

// Deliver one complete snapshot loop at delivery sequences `first`..`first+2` whose
// every message advertises incremental position `last_processed`.
RuntimeOutput snapshot_loop(RuntimeHarness &harness, std::uint32_t first,
                            std::uint32_t last_processed) {
  RuntimeOutput merged;
  const std::uint32_t reports[] = {2, 2, 0};
  for (std::size_t index = 0; index < kLoopOrder.size(); ++index)
    merge(merged,
          harness.deliver(datagram(first + static_cast<std::uint32_t>(index), 50,
                                   {snapshot_message(last_processed, 3, kLoopOrder.at(index).wire,
                                                     reports[index], 5000, {})}),
                          kSnapshots));
  return merged;
}

// Build an ingress-loss input with an explicit scope.
IngressFault ingress_fault(std::optional<std::uint32_t> channel, std::uint64_t epoch,
                           std::uint64_t generation, bool all_selected, c::ClockStamp at) {
  IngressFault fault;
  fault.all_selected = all_selected;
  if (channel) {
    fault.channel = ChannelId(*channel);
    fault.epoch = ChannelEpoch::make(epoch).value();
  }
  fault.loss_generation = generation;
  fault.receive_ordinal = generation;
  fault.lost_observations = 1;
  fault.observed_at = at;
  fault.reason = "POOL_FULL";
  return fault;
}

// A second owner group: the committed equity scope (incremental 102, definitions 202,
// snapshots 302) built from the same production classes as the energy harness.
struct EquityOwner {
  static constexpr std::uint32_t kChannel = 102;
  std::vector<InstrumentId> allowlist{id("01000000000000001b00000000000000"),
                                      id("01000000000000001c00000000000000"),
                                      id("01000000000000001d00000000000000")};
  std::unique_ptr<OwnerRuntime> runtime;

  // Build the stack, verify its definitions and install an exact baseline at
  // (10,0,7), so the owner is VALID/LIVE before any fault.
  explicit EquityOwner(RecoveryHarness &energy) {
    std::sort(allowlist.begin(), allowlist.end());
    NativeReferenceResolver::OwnerBinding owner;
    owner.incremental = ChannelId(kChannel);
    owner.segment = publisher_catalog()->find(allowlist.front())->segment;
    owner.allowlist = allowlist;
    owner.explicit_depth = 10;
    owner.scenario_implied_depth = 1;
    auto resolver = NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {owner}, {});
    BOOST_REQUIRE_MESSAGE(bool(resolver), "equity resolver refused");
    BookStore::Settings settings;
    settings.run = energy.run;
    settings.channel = ChannelId(kChannel);
    settings.epoch = ChannelEpoch::make(1).value();
    std::vector<BookStore::InstrumentAdmission> admissions;
    for (const auto &instrument : allowlist)
      admissions.push_back(
          {instrument, resolver.value()->catalog().find(instrument)->definition_version, 10,
           resolver.value()->expected_implied_depth(instrument).value_or(std::uint16_t{0})});
    auto store = BookStore::create(settings, admissions);
    BOOST_REQUIRE(bool(store));
    ReceiverReducer::OwnerStreams streams;
    streams.incremental = ChannelId(kChannel);
    streams.definition = ChannelId(202);
    streams.snapshot = ChannelId(302);
    streams.epoch = ChannelEpoch::make(1).value();
    streams.definition_interval_ns = 1'000'000'000;
    streams.snapshot_interval_ns = 1'000'000'000;
    auto reducer =
        ReceiverReducer::create(resolver.value(), *store.value(), streams, {},
                                ReceiverReducer::StartupPolicy::midstream_snapshot, energy.run, 14);
    BOOST_REQUIRE(bool(reducer));
    for (const auto &instrument : allowlist) {
      VerifiedDefinition definition;
      definition.instrument = instrument;
      definition.definition_version =
          resolver.value()->catalog().find(instrument)->definition_version;
      definition.effective_policy = *resolver.value()->effective_policy(instrument);
      definition.explicit_depth = 10;
      BOOST_REQUIRE(bool(reducer.value()->record_definition(definition)));
    }
    auto coordinator = RecoveryCoordinator::create(
        resolver.value(), ChannelId(kChannel), ChannelEpoch::make(1).value(), energy.run,
        c::NativeRecoveryMode::lab_alrc_native_cut_v2, true, energy.context(),
        RecoveryCoordinator::Limits{}, 15);
    BOOST_REQUIRE(bool(coordinator));
    runtime = std::make_unique<OwnerRuntime>(std::move(store.value()), std::move(reducer.value()),
                                             std::move(coordinator.value()), 16);
    BaselineCandidate candidate;
    candidate.source = SnapshotSource::alrc;
    candidate.attempt = c::AttemptId::generated(9, 970).value();
    candidate.snapshot = c::SnapshotId::generated(9, 970).value();
    candidate.snapshot_sha256 = sha256("equity-prior-anchor");
    candidate.cut = {ChannelId(kChannel), ChannelEpoch::make(1).value(),
                     PacketSeq::make(10).value(), 0, 7};
    candidate.cut_packet_message_count = 1;
    for (const auto &instrument : allowlist)
      candidate.baselines.emplace_back(instrument, 0);
    candidate.loss_generation = runtime->reducer().loss_generation();
    ReducerOutput output;
    BOOST_REQUIRE_MESSAGE(bool(runtime->reducer().install(candidate, energy.stamp(), output)),
                          "equity anchor refused");
  }
};

} // namespace

// Finding 3: a positive byte budget smaller than one valid packet. The first successor
// cannot be retained by any eviction (the buffer is empty); it is dropped itself, the
// drop is reported, and a candidate below it cannot claim to cover it.
BOOST_AUTO_TEST_CASE(oversized_first_successor_is_dropped_with_coverage_evidence) {
  ReceiverReducer::Limits limits;
  limits.successor_bytes = 16; // below the 12-byte header plus any template-46 message
  RuntimeHarness harness(limits);
  const auto packet = small_packet(20);
  BOOST_REQUIRE_GT(packet.size(), limits.successor_bytes);
  // Midstream startup: packet 20 seeds the cursor and is a successor awaiting recovery.
  const auto delivered = harness.deliver(packet);
  BOOST_CHECK(has_fault(delivered, "BOUND_EXCEEDED"));
  BOOST_CHECK(harness.runtime->reducer().needs_recovery());
  ReducerOutput refused;
  const auto below = harness.runtime->reducer().install(candidate_at(harness, 19, 0, 5),
                                                        harness.parts.stamp(), refused);
  BOOST_REQUIRE(!below);
  BOOST_CHECK_EQUAL(below.error().field, "/install/successor_drop");
  BOOST_CHECK(refused.commits.empty());
  // A candidate at the dropped packet covers it.
  ReducerOutput installed;
  BOOST_CHECK(bool(harness.runtime->reducer().install(candidate_at(harness, 20, 0, 5),
                                                      harness.parts.stamp(), installed)));
}

// Finding 3: variable packet sizes. The byte budget B holds both small packets (2S <= B)
// and the large one alone (L <= B), but not the large one beside a small one
// (S + L > B). Admitting the large packet therefore needs both small ones evicted;
// evicting only the oldest would leave the buffer over its budget. The dropped position
// must then be 21, so a candidate at 20 is refused and a candidate at 21 replays the
// large packet 22.
BOOST_AUTO_TEST_CASE(variable_successor_sizes_evict_until_both_budgets_admit) {
  const auto first = small_packet(20), second = small_packet(21), large = large_packet(22);
  BOOST_REQUIRE_EQUAL(first.size(), second.size());
  ReceiverReducer::Limits limits;
  limits.successor_bytes = large.size() + first.size() / 2;
  BOOST_REQUIRE_LE(2 * first.size(), limits.successor_bytes);
  BOOST_REQUIRE_LE(large.size(), limits.successor_bytes);
  BOOST_REQUIRE_GT(first.size() + large.size(), limits.successor_bytes);
  RuntimeHarness harness(limits);
  BOOST_CHECK(!has_fault(harness.deliver(first), "BOUND_EXCEEDED"));
  BOOST_CHECK(!has_fault(harness.deliver(second), "BOUND_EXCEEDED"));
  BOOST_CHECK(has_fault(harness.deliver(large), "BOUND_EXCEEDED"));
  ReducerOutput refused;
  const auto at_twenty = harness.runtime->reducer().install(candidate_at(harness, 20, 0, 5),
                                                            harness.parts.stamp(), refused);
  BOOST_REQUIRE_MESSAGE(!at_twenty, "a candidate below the evicted packet 21 was accepted");
  BOOST_CHECK_EQUAL(at_twenty.error().field, "/install/successor_drop");
  ReducerOutput installed;
  const auto at_twenty_one = harness.runtime->reducer().install(candidate_at(harness, 21, 0, 6),
                                                                harness.parts.stamp(), installed);
  BOOST_REQUIRE_MESSAGE(bool(at_twenty_one),
                        "candidate at 21 refused: " +
                            (at_twenty_one ? std::string() : at_twenty_one.error().field));
  BOOST_REQUIRE_EQUAL(installed.commits.size(), 1u);
  BOOST_CHECK(installed.commits.front()->cut == RuntimeHarness::cut(22, 0, 7));
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{7000, 5}, {6999, 3}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::sell),
                {{7002, 4}, {7003, 1}});
}

// Finding 3: the count budget. Two retained successors at most: the third evicts the
// oldest, which a candidate must then cover.
BOOST_AUTO_TEST_CASE(successor_count_budget_records_the_dropped_position) {
  ReceiverReducer::Limits limits;
  limits.successor_packets = 2;
  RuntimeHarness harness(limits);
  harness.deliver(small_packet(20));
  harness.deliver(
      datagram(21, 61, {book_message(0x84, {{mantissa(6001), 1, kWireM03, 1, {}, 1, 0, '0'}})}));
  BOOST_CHECK(has_fault(harness.deliver(large_packet(22)), "BOUND_EXCEEDED"));
  ReducerOutput refused;
  const auto below = harness.runtime->reducer().install(candidate_at(harness, 19, 0, 4),
                                                        harness.parts.stamp(), refused);
  BOOST_REQUIRE(!below);
  BOOST_CHECK_EQUAL(below.error().field, "/install/successor_drop");
  ReducerOutput installed;
  BOOST_REQUIRE(bool(harness.runtime->reducer().install(candidate_at(harness, 20, 0, 5),
                                                        harness.parts.stamp(), installed)));
  // Packets 21 and 22 were replayed: CL:M03's bid from 21, CL:M01's four levels from 22.
  expect_levels(harness.side(kM03, c::BookDomain::explicit_book, Side::buy), {{6001, 1}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{7000, 5}, {6999, 3}});
}

// Finding 4: the last incremental packet (12) is lost on both paths and no later
// incremental packet arrives. Continuing snapshot loops advertise
// LastMsgSeqNumProcessed = 12, beyond the contiguous cursor (12 is next). That proves
// possible tail loss: availability is withdrawn now, the A/B repair window starts, and
// its expiry starts recovery that must cover 12. Receipt evidence is not touched.
BOOST_AUTO_TEST_CASE(snapshot_loop_beyond_cursor_exposes_lost_incremental_tail) {
  RuntimeHarness harness;
  harness.anchor();
  BOOST_REQUIRE_EQUAL(harness.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  BOOST_REQUIRE(owner_available(harness.runtime->store()));
  const auto before = *harness.runtime->reducer().cursors(ChannelId(kIncremental));

  const auto first = snapshot_loop(harness, 900, 12);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::stale);
  BOOST_CHECK(harness.published(kM01).synchronization == c::SynchronizationState::gap_detected);
  BOOST_CHECK(first.attempts.empty()); // the repair window comes first
  // Receipt and state coverage stay separate: nothing was received.
  const auto after = *harness.runtime->reducer().cursors(ChannelId(kIncremental));
  BOOST_CHECK(after.highest_received_sequence == before.highest_received_sequence);
  BOOST_CHECK_EQUAL(after.received_prefix, before.received_prefix);
  BOOST_CHECK(after.processing_next == std::optional<std::uint32_t>(12));

  // A continuing loop with the same position adds no second withdrawal.
  const auto again = snapshot_loop(harness, 903, 12);
  BOOST_CHECK(again.reducer.invalidations.empty());
  BOOST_CHECK(again.attempts.empty());

  // Nothing arrives within the window: the tail expires into recovery.
  auto [expired, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  BOOST_CHECK(firings.front().kind == TimerKind::ab_repair);
  BOOST_CHECK(has_fault(expired, "UNREPAIRED_GAP"));
  BOOST_REQUIRE_EQUAL(expired.attempts.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  // The candidate must cover the advertised position: a cut at 11 cannot.
  ReducerOutput refused;
  BOOST_CHECK(!harness.runtime->reducer().install(candidate_at(harness, 11, 0, 8),
                                                  harness.parts.stamp(), refused));
}

// Finding 4: the same tail evidence repaired in time. Packet 12 arrives on path B within
// the window; availability returns with its event and no recovery starts.
BOOST_AUTO_TEST_CASE(snapshot_tail_evidence_repaired_by_late_packet) {
  RuntimeHarness harness;
  harness.anchor();
  harness.deliver(prior_depth_packet());
  snapshot_loop(harness, 900, 12);
  BOOST_REQUIRE(!owner_available(harness.runtime->store()));
  const auto repaired = harness.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(7000), 6, kWireM01, 3, {}, 1, 1, '0'}})}),
      kIncremental, c::ObservationPath::b);
  BOOST_REQUIRE_EQUAL(repaired.reducer.commits.size(), 1u);
  BOOST_CHECK(owner_available(harness.runtime->store()));
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 6}});
  auto [later, firings] = harness.fire(2'000'001);
  BOOST_CHECK(firings.empty());
  BOOST_CHECK(later.attempts.empty());
}

// Finding 5: both auxiliary streams have expired when recovery installs. The coherent
// baseline is installed (books, cut and lineage), but no actionable generation is
// published: the installing generation is STALE/SNAPSHOT_PENDING. A fresh definition
// loop alone does not restore availability; the snapshot loop that follows does.
BOOST_AUTO_TEST_CASE(recovery_respects_expired_auxiliary_freshness) {
  RuntimeHarness harness({}, false);
  harness.barrier(true);
  BOOST_REQUIRE_EQUAL(definition_loop(harness, 400).reducer.definitions.size(), 3u);
  harness.anchor();
  BOOST_REQUIRE_EQUAL(harness.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  BOOST_REQUIRE(owner_available(harness.runtime->store()));
  // Past both 3 s freshness windows with no complete loop.
  auto [stale, expiries] = harness.fire(3'100'000'000);
  BOOST_REQUIRE_EQUAL(expiries.size(), 2u);
  BOOST_REQUIRE(!owner_available(harness.runtime->store()));
  // Lose packet 12; the hole expires into recovery.
  harness.deliver(successor_packet());
  auto [gap, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(gap.attempts.size(), 1u);
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto document =
      harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1,
                              {harness.parts.depth_row(kM01, 3, "EXPLICIT", "SELL", 7003, 6)});
  const auto installed = harness.reply(gap.attempts.front(), document, cut);
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_CHECK(installed.results.front().result == RecoveryResultKind::ok);
  // Installed, coherent and not actionable.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7001, 2}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7003, 6}});
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  for (const auto *instrument : {kM01, kM02, kM03}) {
    BOOST_CHECK(harness.published(instrument).validity == c::Validity::stale);
    BOOST_CHECK(harness.published(instrument).synchronization ==
                c::SynchronizationState::snapshot_pending);
  }
  for (const auto &generation : installed.reducer.commits)
    BOOST_CHECK(!generation->available);
  // One stream fresh again is not enough.
  definition_loop(harness, 403);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  // Both fresh: availability returns in one generation, books unchanged. The loop
  // advertises 12, already covered (the cursor is at 14), so it is no tail evidence.
  const auto restored = snapshot_loop(harness, 900, 12);
  BOOST_CHECK(owner_available(harness.runtime->store()));
  BOOST_CHECK_EQUAL(restored.reducer.availability_generations.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::valid);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7001, 2}});
}

// Finding 5: only the snapshot stream is still expired when recovery installs (the
// definition stream was refreshed after both expired). The installation is still not
// actionable; the snapshot loop restores it.
BOOST_AUTO_TEST_CASE(recovery_with_one_expired_auxiliary_stream) {
  RuntimeHarness harness({}, false);
  harness.barrier(true);
  definition_loop(harness, 400);
  harness.anchor();
  harness.deliver(prior_depth_packet());
  harness.fire(3'100'000'000);
  definition_loop(harness, 403); // definitions fresh again; snapshots still expired
  BOOST_REQUIRE(!owner_available(harness.runtime->store()));
  harness.deliver(successor_packet());
  auto [gap, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(gap.attempts.size(), 1u);
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto document = harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1, {});
  const auto installed = harness.reply(gap.attempts.front(), document, cut);
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_CHECK(installed.results.front().result == RecoveryResultKind::ok);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  BOOST_CHECK(harness.published(kM02).validity == c::Validity::stale);
  snapshot_loop(harness, 900, 12);
  BOOST_CHECK(owner_available(harness.runtime->store()));
  BOOST_CHECK(harness.published(kM02).validity == c::Validity::valid);
}

// Finding 6: CL:M02 is verified from the definition feed and published VALID. A later
// Add with a changed maturity day (a material field) fails reference verification. That
// is a definition conflict, not loop churn: CL:M02 is quarantined and its row withdrawn
// at once, other rows keep their own validity, and a later valid loop does not lift the
// quarantine.
BOOST_AUTO_TEST_CASE(conflicting_definition_quarantines_published_instrument) {
  RuntimeHarness harness({}, false);
  BOOST_REQUIRE_EQUAL(definition_loop(harness, 400).reducer.definitions.size(), 3u);
  harness.anchor();
  harness.deliver(prior_depth_packet());
  BOOST_REQUIRE(harness.published(kM02).validity == c::Validity::valid);
  BOOST_REQUIRE(owner_available(harness.runtime->store()));

  const auto conflict = definition_loop(harness, 403, 1);
  BOOST_CHECK(has_fault(conflict, "DEFINITION_CONFLICT"));
  BOOST_CHECK(is_quarantined(harness.runtime->reducer(), id(kM02)));
  BOOST_CHECK(harness.published(kM02).validity == c::Validity::invalid);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::valid);
  BOOST_CHECK(harness.published(kM03).validity == c::Validity::valid);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  // Last depth stays diagnostic, unavailable.
  expect_levels(harness.side(kM02, c::BookDomain::explicit_book, Side::buy), {{6900, 3}});

  const auto later = definition_loop(harness, 406);
  BOOST_CHECK(harness.published(kM02).validity == c::Validity::invalid);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  BOOST_CHECK(later.reducer.availability_generations.empty());
}

// Finding 7: retention of two generations, both held by readers. A gap's withdrawal
// cannot be published as a generation, yet the owner must become unavailable: the
// store's bounded fence takes effect, the held generations are untouched, the refusal
// is reported and recovery is requested. An integrity fault and shutdown while still
// exhausted keep the owner unavailable.
BOOST_AUTO_TEST_CASE(retention_exhaustion_still_withdraws_availability) {
  RuntimeHarness harness({}, true, 2);
  harness.anchor();
  const auto held_anchor = harness.runtime->store().current();
  BOOST_REQUIRE_EQUAL(harness.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  const auto held_event = harness.runtime->store().current();
  BOOST_REQUIRE(held_anchor != held_event);
  BOOST_REQUIRE(owner_available(harness.runtime->store()));

  // Gap: 13 arrives, 12 is missing.
  const auto gap = harness.deliver(successor_packet());
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  BOOST_CHECK(has_fault(gap, "BOUND_EXCEEDED"));
  BOOST_CHECK_EQUAL(gap.attempts.size(), 1u);
  BOOST_CHECK(gap.reducer.availability_generations.empty());
  // Held generations are immutable and still retained as they were.
  BOOST_CHECK(harness.runtime->store().current() == held_event);
  BOOST_CHECK(held_event->available);
  BOOST_CHECK(held_anchor->available);

  // Integrity fault: a different complete copy of the processed packet 11.
  const auto conflict = harness.deliver(
      datagram(11, 51, {book_message(0x84, {{mantissa(7000), 9, kWireM01, 1, {}, 1, 0, '0'}})}),
      kIncremental, c::ObservationPath::b);
  BOOST_CHECK(has_fault(conflict, "INTEGRITY_CONFLICT"));
  BOOST_CHECK(!owner_available(harness.runtime->store()));

  // Shutdown while exhausted.
  harness.barrier(false);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
}

// Finding 8: two owners, energy (101) and equity (102). The runner delivers every
// ingress fault to every owner. A stream-scoped loss on 102 must fence only equity:
// energy's books, loss generation and recovery attempts are untouched. Another epoch of
// energy's own stream is also not energy's loss. Unknown scope fences both.
BOOST_AUTO_TEST_CASE(stream_scoped_ingress_loss_affects_only_its_owner) {
  RuntimeHarness energy;
  energy.anchor();
  energy.deliver(prior_depth_packet());
  EquityOwner equity(energy.parts);
  BOOST_REQUIRE(owner_available(energy.runtime->store()));
  BOOST_REQUIRE(owner_available(equity.runtime->store()));
  const auto energy_generation = energy.runtime->store().current();

  const auto loss = ingress_fault(EquityOwner::kChannel, 1, 1, false, energy.parts.stamp());
  const auto on_energy = energy.runtime->apply(loss);
  const auto on_equity = equity.runtime->apply(loss);
  BOOST_CHECK(on_energy.reducer.invalidations.empty());
  BOOST_CHECK(on_energy.attempts.empty());
  BOOST_CHECK_EQUAL(energy.runtime->reducer().loss_generation(), 0u);
  BOOST_CHECK(!energy.runtime->reducer().needs_recovery());
  BOOST_CHECK(energy.runtime->store().current() == energy_generation);
  BOOST_CHECK(owner_available(energy.runtime->store()));
  BOOST_CHECK(!on_equity.reducer.invalidations.empty());
  BOOST_CHECK_EQUAL(on_equity.attempts.size(), 1u);
  BOOST_CHECK_EQUAL(equity.runtime->reducer().loss_generation(), 1u);
  BOOST_CHECK(!owner_available(equity.runtime->store()));

  // Energy's channel under another epoch: a different domain, not this owner's loss.
  const auto other_epoch = ingress_fault(kIncremental, 2, 2, false, energy.parts.stamp());
  BOOST_CHECK(energy.runtime->apply(other_epoch).reducer.invalidations.empty());
  BOOST_CHECK(owner_available(energy.runtime->store()));

  // Unknown scope fences every selected owner.
  const auto global = ingress_fault(std::nullopt, 1, 3, true, energy.parts.stamp());
  const auto energy_global = energy.runtime->apply(global);
  equity.runtime->apply(global);
  BOOST_CHECK(!energy_global.reducer.invalidations.empty());
  BOOST_CHECK_EQUAL(energy_global.attempts.size(), 1u);
  BOOST_CHECK_EQUAL(energy.runtime->reducer().loss_generation(), 3u);
  BOOST_CHECK(!owner_available(energy.runtime->store()));
  BOOST_CHECK_EQUAL(equity.runtime->reducer().loss_generation(), 3u);
}

// Finding 9: an installed snapshot covers through packet 10; packets 11..14 are then
// processed ordinarily and a two-packet cache keeps only 13 and 14. A late copy of 9 is
// inside snapshot coverage: COVERED_LATE_UNVERIFIABLE, no market effect. A late copy of
// 11 was reached only by ordinary processing and its bytes are gone: it is
// LATE_UNVERIFIABLE, availability is withdrawn and a new snapshot is required (§6.2).
BOOST_AUTO_TEST_CASE(ordinary_cut_is_not_snapshot_coverage) {
  ReceiverReducer::Limits limits;
  limits.duplicate_cache_packets = 2;
  RuntimeHarness harness(limits);
  harness.anchor();
  harness.deliver(prior_depth_packet());
  for (std::uint32_t sequence = 12; sequence <= 14; ++sequence)
    BOOST_REQUIRE_EQUAL(
        harness
            .deliver(datagram(sequence, 50 + sequence,
                              {book_message(0x84, {{mantissa(7000),
                                                    static_cast<std::int32_t>(sequence - 6),
                                                    kWireM01,
                                                    sequence - 9,
                                                    {},
                                                    1,
                                                    1,
                                                    '0'}})}))
            .reducer.commits.size(),
        1u);
  BOOST_REQUIRE(owner_available(harness.runtime->store()));
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 8}});

  const auto covered = harness.deliver(
      datagram(9, 40, {book_message(0x84, {{mantissa(1), 1, kWireM03, 1, {}, 1, 0, '0'}})}),
      kIncremental, c::ObservationPath::b);
  BOOST_CHECK(has_selection(covered, SelectionClass::covered_late_unverifiable));
  BOOST_CHECK(covered.reducer.invalidations.empty());
  BOOST_CHECK(covered.attempts.empty());
  BOOST_CHECK(owner_available(harness.runtime->store()));

  const auto late = harness.deliver(prior_depth_packet(), kIncremental, c::ObservationPath::b);
  BOOST_CHECK(has_selection(late, SelectionClass::late_unverifiable));
  BOOST_CHECK(!late.reducer.invalidations.empty());
  BOOST_CHECK_EQUAL(late.attempts.size(), 1u);
  BOOST_CHECK(!owner_available(harness.runtime->store()));
  // No market effect: the late copy is never applied.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 8}});
}

namespace {

// A journal destination that fails at a chosen point: the `fail_write`-th write (1 is
// the header), the flush, or the close. It records how many bytes it accepted.
class FailingOutput final : public JournalOutput {
public:
  // Configure the failure point; zero means that operation never fails.
  FailingOutput(std::size_t fail_write, bool fail_flush, bool fail_close)
      : fail_write_(fail_write), fail_flush_(fail_flush), fail_close_(fail_close) {}
  // Accept or refuse one write.
  bool write(const std::uint8_t *, std::size_t size) override {
    ++writes_;
    if (fail_write_ != 0 && writes_ >= fail_write_)
      return false;
    accepted_ += size;
    return true;
  }
  // Succeed unless configured to fail.
  bool flush() override { return !fail_flush_; }
  // Succeed unless configured to fail.
  bool close() override { return !fail_close_; }

private:
  std::size_t fail_write_ = 0, writes_ = 0, accepted_ = 0;
  bool fail_flush_ = false, fail_close_ = false;
};

// Build an adapter with the fixture identities the runtime journal test uses.
std::unique_ptr<ReceiverTraceAdapter> fixture_adapter() {
  ReceiverJournalIdentity identity;
  identity.run = RecoveryHarness().run;
  identity.host = HostId::parse(std::string(32, 'a')).value();
  identity.boot = BootId::parse(std::string(32, 'b')).value();
  identity.effective_hash = parse_hash(std::string(64, 'd')).value();
  identity.io_producer = ProducerId(4);
  identity.core_producer = ProducerId(5);
  identity.recovery_modes.emplace(kIncremental, c::NativeRecoveryMode::lab_alrc_native_cut_v2);
  auto adapter = ReceiverTraceAdapter::create(identity);
  BOOST_REQUIRE(bool(adapter));
  return std::move(adapter.value());
}

// Run a minimal journal (header, START barrier, seal) through `output` and return the
// verdict the runner would report, starting from a successful provisional verdict.
SealVerdict journal_run(std::unique_ptr<JournalOutput> output, bool *failed_before_seal) {
  auto adapter = fixture_adapter();
  auto header = adapter->core_header();
  BOOST_REQUIRE(bool(header));
  JournalSink sink(std::move(output), header.value());
  RunBarrier start;
  start.barrier = CommandId::generated(9, 1).value();
  start.start = true;
  start.reason = "COMPONENT_START";
  start.applied_at = RecoveryHarness().stamp();
  sink.append(adapter->record(start));
  *failed_before_seal = sink.failed();
  const auto provisional =
      decide_seal(c::Completeness::unknown, true, "DRAINED", false, sink.active(), sink.failed());
  return seal_journal(sink, adapter.get(), provisional);
}

} // namespace

// Finding 10: every point of journal failure changes the reported result. A whole
// journal reports COMPLETE traces and success; a failure during processing, while
// writing the seal, at the final flush or at close reports INCOMPLETE traces and no
// success, so the runner's exit status is nonzero.
BOOST_AUTO_TEST_CASE(journal_finalization_failures_are_reported) {
  bool before = false;
  const auto whole = journal_run(std::make_unique<FailingOutput>(0, false, false), &before);
  BOOST_CHECK(whole.traces == c::Completeness::complete);
  BOOST_CHECK(whole.success);

  // Write 2 is the START barrier: a failure during processing. Its verdict was already
  // unsuccessful before the seal, and it keeps its own reason.
  const auto processing = journal_run(std::make_unique<FailingOutput>(2, false, false), &before);
  BOOST_CHECK(before);
  BOOST_CHECK(processing.traces == c::Completeness::incomplete);
  BOOST_CHECK(!processing.success);

  // Write 3 is the seal itself.
  const auto seal = journal_run(std::make_unique<FailingOutput>(3, false, false), &before);
  BOOST_CHECK(!before);
  BOOST_CHECK(seal.traces == c::Completeness::incomplete);
  BOOST_CHECK(!seal.success);
  BOOST_CHECK_EQUAL(seal.reason, "JOURNAL_FINALIZATION_FAILED");

  const auto flush = journal_run(std::make_unique<FailingOutput>(0, true, false), &before);
  BOOST_CHECK(flush.traces == c::Completeness::incomplete);
  BOOST_CHECK(!flush.success);
  BOOST_CHECK_EQUAL(flush.reason, "JOURNAL_FINALIZATION_FAILED");

  const auto close = journal_run(std::make_unique<FailingOutput>(0, false, true), &before);
  BOOST_CHECK(close.traces == c::Completeness::incomplete);
  BOOST_CHECK(!close.success);
  BOOST_CHECK_EQUAL(close.reason, "JOURNAL_FINALIZATION_FAILED");

  // A journal that could not be opened is inactive and failed from the start.
  JournalSink unopened(nullptr, wire::Bytes{1});
  BOOST_CHECK(!unopened.active());
  BOOST_CHECK(unopened.failed());
  const auto verdict = decide_seal(c::Completeness::unknown, true, "DRAINED", false,
                                   unopened.active(), unopened.failed());
  BOOST_CHECK(verdict.traces == c::Completeness::incomplete);
  BOOST_CHECK(!verdict.success);
}
