// Owner-runtime acceptance tests: recovery, timers, malformed input, journal and replay.
//
// Purpose and responsibilities
//   Regression tests for the eight receiver review findings, driven through
//   `OwnerRuntime`, the single class the component runner, the replay tool and these
//   tests all use to turn ordered core inputs into effects:
//     1. full-scope snapshot replacement of every side, including empty ones;
//     2. atomic restoration of published VALID/LIVE after a successful recovery, with
//        trading permission kept separate;
//     3. malformed or truncated packets withdraw availability, start A/B repair and
//        recovery, and differing complete bytes are an integrity conflict;
//     4. buffered and processed copies are compared before another observation is
//        accepted, and equivalent copies take no allocation;
//     5. timers armed by the runtime fire through `due`, in order, with checked
//        deadlines, backoff, exhaustion, stale-timer and shutdown handling;
//     6. installation is one transaction with successor replay and full rollback;
//     7. ALRC frames and transport outcomes are journaled and replay exactly;
//     8. completeness labels are honest;
//     9. (T9f/T9g) FAILED is sticky: after exhaustion new hole evidence is recorded as
//        INVALID/FAILED changes with their own reasons and starts nothing, and even a
//        matching anchored native snapshot loop is not installed (§8.5 requires an
//        explicit restart); between retries such a loop still installs and resets the
//        episode; and a journal holding these
//        transitions replays exactly.
//
// Role in the architecture
//   These tests are the fake core owner. Inputs reach the runtime exactly as the runner
//   delivers them: datagrams, ALRC frames, transport outcomes, ingress faults, barriers,
//   and timer firings obtained from `OwnerRuntime::due` (never invented by the test).
//   The real-socket and real-runner timer evidence (a silent feed beyond its freshness
//   deadline) is in `tools/test_receiver_live.py`.
//
// Ownership and assumptions
//   * No socket and no wall clock: the harness clock advances only when a test says so.
//   * Expected books, baselines, cuts and states are written by hand from the
//     specification; aggregates are authored by `recovery_harness.hpp` from the
//     committed catalog. Nothing expected is read back from the implementation.
#define BOOST_TEST_MODULE AtlasMarketDataOwnerRuntime
#include <boost/test/included/unit_test.hpp>

#include "runtime_harness.hpp"
#include <array>

// Finding 1, 2 and 6 through the coordinator and the installation path (ALRC).
//
// The snapshot at cut (12,0,9) supersedes the lost packet 12. CL:M01's bid side becomes
// empty while its ask side changes; CL:M02 becomes entirely empty although it keeps a
// positive baseline; CL:M03 stays never-updated. Packet 13, already buffered, is
// replayed from its original bytes inside the same transaction, and VALID/LIVE is
// published only with the complete result.
BOOST_AUTO_TEST_CASE(alrc_full_scope_replacement_restores_valid_live) {
  RuntimeHarness harness;
  const auto attempt = lose_packet_twelve(harness);
  // Before installation the published generation is withdrawn: INVALID, not live.
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  const auto before = harness.runtime->store().current();
  const auto lineage_before = before->lineage_epoch;
  const auto explicit_before = harness.published(kM01).explicit_version;

  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto document =
      harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1,
                              {harness.parts.depth_row(kM01, 3, "EXPLICIT", "SELL", 7003, 6)});
  const auto installed = harness.reply(attempt, document, cut);

  // One OK result naming the installed snapshot, and exactly one published commit: the
  // replayed event 10 at packet 13, carrying the snapshot and the successor together.
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_CHECK(installed.results.front().result == RecoveryResultKind::ok);
  BOOST_REQUIRE(installed.results.front().final_cut.has_value());
  BOOST_CHECK(*installed.results.front().final_cut == RuntimeHarness::cut(13, 0, 10));
  BOOST_REQUIRE_EQUAL(installed.reducer.commits.size(), 1u);
  BOOST_CHECK(installed.reducer.commits.front()->cut == RuntimeHarness::cut(13, 0, 10));

  // Finding 1: all four sides of every instrument were replaced.
  // CL:M01: bid emptied by the snapshot, then the replayed report 4 inserted 7001x2;
  // ask replaced by the snapshot's single level 7003x6, proven complete within depth.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7001, 2}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7003, 6}});
  BOOST_CHECK(harness.side(kM01, c::BookDomain::explicit_book, Side::sell).tail_known_empty);
  BOOST_CHECK_EQUAL(harness.published(kM01).report_baseline->value(), 4u);
  // CL:M02: the whole instrument is empty, every side proven empty, baseline kept at 2.
  for (const auto domain : {c::BookDomain::explicit_book, c::BookDomain::disseminated_implied})
    for (const auto which : {Side::buy, Side::sell}) {
      BOOST_CHECK_EQUAL(harness.side(kM02, domain, which).levels.size(), 0u);
      BOOST_CHECK(harness.side(kM02, domain, which).tail_known_empty);
    }
  BOOST_CHECK_EQUAL(harness.published(kM02).report_baseline->value(), 2u);
  // CL:M03: baseline zero is NEVER_UPDATED, never a stored InstrumentSeq(0).
  BOOST_CHECK(!harness.published(kM03).report_baseline.has_value());

  // Finding 2: the published generation is VALID/LIVE again for every instrument, with
  // fresh view versions and a new lineage, atomically with the books above.
  const auto after = harness.runtime->store().current();
  BOOST_CHECK(after->validity == c::Validity::valid);
  BOOST_CHECK(after->synchronization == c::SynchronizationState::live);
  BOOST_CHECK_GT(after->lineage_epoch, lineage_before);
  for (const auto *instrument : {kM01, kM02, kM03}) {
    BOOST_CHECK(harness.published(instrument).validity == c::Validity::valid);
    BOOST_CHECK(harness.published(instrument).synchronization == c::SynchronizationState::live);
  }
  BOOST_CHECK_GT(harness.published(kM01).explicit_version, explicit_before);
  BOOST_CHECK(harness.runtime->reducer().validity() == c::Validity::valid);
  BOOST_CHECK(!harness.runtime->reducer().needs_recovery());
  // Finding 6: no resend was needed; processing resumes after W=13 and every timer of
  // the episode (repair, attempt) is gone.
  BOOST_CHECK_EQUAL(*harness.runtime->reducer().cursors(ChannelId(kIncremental))->processing_next,
                    14u);
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 0u);
  // Recovery repaired state, not history: packet 12 never arrived.
  BOOST_CHECK(harness.runtime->reducer().known_receipt_loss());

  // Live continuation: event 11 at packet 14 deletes CL:M01's bid rank 1 (report 5).
  const auto live = harness.deliver(datagram(
      14, 90, {book_message(0x84, {{std::nullopt, std::nullopt, kWireM01, 5, {}, 1, 2, '0'}})}));
  BOOST_REQUIRE_EQUAL(live.reducer.commits.size(), 1u);
  BOOST_CHECK_EQUAL(live.reducer.commits.front()->cut.event_ordinal, 11u);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {});
}

// Finding 2: trading permission stays separate from feed validity. A recovery snapshot
// that says CL:M02 is HALTED restores VALID/LIVE for it while it stays nontradable.
BOOST_AUTO_TEST_CASE(recovery_restores_validity_but_not_trading_permission) {
  RuntimeHarness harness;
  const auto attempt = lose_packet_twelve(harness);
  harness.parts.trading_states[kM02] = "HALTED";
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto installed = harness.reply(
      attempt, harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1), cut);
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_REQUIRE(installed.results.front().result == RecoveryResultKind::ok);
  BOOST_CHECK(harness.published(kM02).validity == c::Validity::valid);
  BOOST_CHECK(harness.published(kM02).synchronization == c::SynchronizationState::live);
  BOOST_CHECK(harness.published(kM02).trading_state == TradingState::halted);
  BOOST_CHECK(!harness.published(kM02).order_permission);
  BOOST_CHECK(harness.published(kM01).trading_state == TradingState::open);
  BOOST_CHECK(harness.published(kM01).order_permission);
}

// Finding 1 and 6: a rejected recovery leaves the published state unchanged. An
// ingress fault after the attempt froze its loss generation forbids installation of
// its otherwise valid reply.
BOOST_AUTO_TEST_CASE(rejected_recovery_leaves_state_unchanged) {
  RuntimeHarness harness;
  const auto attempt = lose_packet_twelve(harness);
  harness.ingress(1);
  const auto before = harness.runtime->store().current();
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto refused = harness.reply(
      attempt,
      harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1,
                              {harness.parts.depth_row(kM01, 3, "EXPLICIT", "SELL", 7003, 6)}),
      cut);
  BOOST_REQUIRE_EQUAL(refused.results.size(), 1u);
  BOOST_CHECK(refused.results.front().result != RecoveryResultKind::ok);
  BOOST_CHECK(refused.reducer.commits.empty());
  // The very same immutable generation is still published, with the prior books.
  BOOST_CHECK(harness.runtime->store().current() == before);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7002, 4}});
  expect_levels(harness.side(kM02, c::BookDomain::explicit_book, Side::buy), {{6900, 3}});
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  BOOST_CHECK(harness.runtime->reducer().needs_recovery());
}

// Finding 1 and 6 with a native SBE candidate through the coordinator and the
// installation transaction.
//
// After a gap, template 52 alone cannot name the missing event ordinal (§8.3: "a
// midstream/gap snapshot without either anchor remains a nonactionable staged state
// candidate"), so the anchor for cut (12,0,9) is supplied explicitly, as an ALRC
// snapshot at the same cut would supply it. The loop itself is offered to the owner's
// real coordinator and the candidate is installed by the reducer's single transaction,
// which replaces every side and replays the buffered packet 13.
BOOST_AUTO_TEST_CASE(sbe_full_scope_replacement) {
  RuntimeHarness harness;
  lose_packet_twelve(harness);
  // One complete loop at last processed packet 12: CL:M01's bid empties while its ask
  // becomes 7004x2 (report 3); CL:M02 is empty (report 2); CL:M03 is never updated.
  const RecoveryCoordinator::IncrementalAnchor anchor{9, 0, 1};
  std::optional<BaselineCandidate> candidate;
  const auto offer = [&](std::size_t index, std::uint32_t sequence, std::uint32_t report,
                         const std::vector<SnapshotRow> &rows) {
    const auto &row = kLoopOrder.at(index);
    const auto bytes =
        datagram(sequence, 50, {snapshot_message(12, 3, row.wire, report, 5000, rows)});
    const auto decoded = decode_native_datagram(bytes, c::FeedKind::snapshot);
    BOOST_REQUIRE(bool(decoded));
    const MessageKey key{{harness.parts.run, ChannelId(kSnapshots), ChannelEpoch::make(1).value(),
                          PacketSeq::make(sequence).value()},
                         0};
    auto offered = harness.runtime->coordinator().offer_snapshot(
        std::get<NativeSnapshotRefresh>(decoded.datagram->messages.at(0).body), key, sequence,
        anchor);
    BOOST_REQUIRE_MESSAGE(bool(offered), "snapshot loop refused");
    if (offered.value())
      candidate = *offered.value();
  };
  offer(0, 900, 3, {{mantissa(7004), 2, 1, '1'}});
  offer(1, 901, 2, {});
  offer(2, 902, 0, {});
  BOOST_REQUIRE(candidate.has_value());
  BOOST_CHECK(candidate->source == SnapshotSource::native_sbe);
  candidate->loss_generation = harness.runtime->reducer().loss_generation();
  ReducerOutput installed;
  auto outcome = harness.runtime->reducer().install(*candidate, harness.parts.stamp(), installed);
  BOOST_REQUIRE_MESSAGE(bool(outcome), "SBE installation refused");
  BOOST_REQUIRE_EQUAL(installed.commits.size(), 1u);
  BOOST_CHECK(installed.commits.front()->cut == RuntimeHarness::cut(13, 0, 10));
  // CL:M01: the snapshot emptied the bid and the replayed report 4 inserted 7001x2; the
  // ask is the snapshot's single level. CL:M02: every side empty, baseline 2.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7001, 2}});
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::sell), {{7004, 2}});
  for (const auto domain : {c::BookDomain::explicit_book, c::BookDomain::disseminated_implied})
    for (const auto which : {Side::buy, Side::sell})
      BOOST_CHECK_EQUAL(harness.side(kM02, domain, which).levels.size(), 0u);
  BOOST_CHECK_EQUAL(harness.published(kM02).report_baseline->value(), 2u);
  BOOST_CHECK(!harness.published(kM03).report_baseline.has_value());
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::valid);
  BOOST_CHECK(harness.published(kM01).synchronization == c::SynchronizationState::live);
}

// Finding 1 and 6: a snapshot at the committed cut cannot cover a loss of unknown
// position after it, so the owner runtime refuses that SBE candidate and the published
// state stays exactly as it was.
BOOST_AUTO_TEST_CASE(sbe_candidate_behind_unknown_loss_is_refused) {
  RuntimeHarness harness;
  harness.anchor();
  BOOST_REQUIRE_EQUAL(harness.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  const auto fenced = harness.ingress(1);
  BOOST_REQUIRE_EQUAL(fenced.attempts.size(), 1u);
  const auto before = harness.runtime->store().current();
  const auto offer = [&](std::size_t index, std::uint32_t sequence, std::uint32_t report) {
    const auto &row = kLoopOrder.at(index);
    return harness.deliver(
        datagram(sequence, 50, {snapshot_message(11, 3, row.wire, report, 5000, {})}), kSnapshots);
  };
  RuntimeOutput loop;
  merge(loop, offer(0, 900, 2));
  merge(loop, offer(1, 901, 2));
  merge(loop, offer(2, 902, 0));
  BOOST_REQUIRE_EQUAL(loop.results.size(), 1u);
  BOOST_CHECK(loop.results.front().result == RecoveryResultKind::rejected);
  BOOST_CHECK(loop.reducer.commits.empty());
  BOOST_CHECK(harness.runtime->store().current() == before);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}});
  // The in-flight ALRC attempt is untouched by the refused native candidate.
  BOOST_CHECK(harness.runtime->reducer().needs_recovery());
  BOOST_CHECK_GT(harness.runtime->armed_timers(), 0u);
}

// Finding 3: a truncated observation withdraws availability at once and starts the A/B
// repair window; the other path's complete copy repairs it and availability returns.
BOOST_AUTO_TEST_CASE(truncated_packet_repaired_by_other_path) {
  RuntimeHarness harness;
  harness.anchor();
  auto bytes = prior_depth_packet();
  const std::vector<std::uint8_t> prefix(bytes.begin(), bytes.begin() + 40);
  const auto truncated = harness.deliver(prefix, kIncremental, c::ObservationPath::a, false);
  BOOST_CHECK(truncated.reducer.commits.empty());
  BOOST_REQUIRE(!truncated.reducer.invalidations.empty());
  BOOST_CHECK(truncated.reducer.invalidations.front().validity == c::Validity::stale);
  BOOST_CHECK(!truncated.reducer.invalidations.front().available);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::stale);
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 1u);
  // The repair: path B's complete copy commits event 8 and publishes VALID/LIVE again.
  const auto repaired = harness.deliver(bytes, kIncremental, c::ObservationPath::b);
  BOOST_REQUIRE_EQUAL(repaired.reducer.commits.size(), 1u);
  BOOST_CHECK_EQUAL(repaired.reducer.commits.front()->cut.event_ordinal, 8u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::valid);
  BOOST_CHECK(harness.published(kM01).synchronization == c::SynchronizationState::live);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}});
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 0u);
  BOOST_CHECK(harness.runtime->due(harness.now()).empty());
}

// Finding 3: an unrepaired truncation expires through the runtime's timer and starts
// recovery; the owner becomes INVALID.
BOOST_AUTO_TEST_CASE(truncated_packet_unrepaired_expires_into_recovery) {
  RuntimeHarness harness;
  harness.anchor();
  const auto bytes = prior_depth_packet();
  harness.deliver({bytes.begin(), bytes.begin() + 40}, kIncremental, c::ObservationPath::a, false);
  auto [expired, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  BOOST_CHECK(firings.front().kind == TimerKind::ab_repair);
  BOOST_CHECK_EQUAL(expired.attempts.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  BOOST_CHECK(harness.runtime->reducer().needs_recovery());
}

// Finding 3: a complete datagram whose trailing message is malformed withdraws
// availability; a different complete payload under the same key is an integrity
// conflict, not a repair, and the owner fails closed.
BOOST_AUTO_TEST_CASE(malformed_trailing_message_and_conflicting_copy) {
  RuntimeHarness harness;
  harness.anchor();
  const auto good = prior_depth_packet();
  // The trailing message declares 40 bytes but only its two-byte size prefix and two
  // bytes of header follow.
  auto malformed = good;
  malformed.insert(malformed.end(), {40, 0, 11, 0});
  const auto rejected = harness.deliver(malformed);
  BOOST_CHECK(rejected.reducer.commits.empty());
  BOOST_REQUIRE(!rejected.reducer.invalidations.empty());
  BOOST_CHECK(!rejected.reducer.invalidations.front().available);
  BOOST_CHECK(harness.published(kM01).validity != c::Validity::valid);
  // Path B's well-formed but different bytes for packet 11 are a conflict.
  const auto conflict = harness.deliver(good, kIncremental, c::ObservationPath::b);
  BOOST_CHECK(conflict.reducer.commits.empty());
  BOOST_CHECK(has_fault(conflict, "INTEGRITY_CONFLICT"));
  BOOST_CHECK(harness.runtime->reducer().integrity_failed());
  BOOST_CHECK(harness.runtime->reducer().synchronization() == c::SynchronizationState::failed);
  // Fail closed: no automatic recovery attempt papers over disputed provenance.
  BOOST_CHECK(conflict.attempts.empty());
}

// Finding 3: a malformed complete datagram nobody repairs expires into recovery.
BOOST_AUTO_TEST_CASE(malformed_packet_unrepaired_expires_into_recovery) {
  RuntimeHarness harness;
  harness.anchor();
  auto malformed = prior_depth_packet();
  malformed.insert(malformed.end(), {40, 0, 11, 0});
  harness.deliver(malformed);
  auto [expired, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  BOOST_CHECK_EQUAL(expired.attempts.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
}

// Finding 3: unsupported material (an unknown template) invalidates the owning group
// at once and requests recovery; it is not waited out as a repairable hole.
BOOST_AUTO_TEST_CASE(unsupported_material_invalidates_and_recovers) {
  RuntimeHarness harness;
  harness.anchor();
  const auto unsupported =
      harness.deliver(datagram(11, 50, {message(11, 99, book_body(100, 0x84, {}))}));
  BOOST_REQUIRE(!unsupported.reducer.invalidations.empty());
  BOOST_CHECK(unsupported.reducer.invalidations.front().validity == c::Validity::invalid);
  BOOST_CHECK_EQUAL(unsupported.attempts.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
}

// Finding 4: copies of a still-buffered packet are compared before acceptance. Equal
// copies on either path, in either order and repeated on one path, are EQUIVALENT and
// take no reorder slot; the hole's repair then applies each event exactly once.
BOOST_AUTO_TEST_CASE(buffered_copies_compared_without_allocation) {
  for (const auto first : {c::ObservationPath::a, c::ObservationPath::b}) {
    ReceiverReducer::Limits limits;
    // A two-packet reorder window: if a duplicate took a slot, packet 14 below would be
    // the third buffered packet and could not be held.
    limits.reorder_packets = 2;
    RuntimeHarness harness(limits);
    harness.anchor();
    const auto other =
        first == c::ObservationPath::a ? c::ObservationPath::b : c::ObservationPath::a;
    const auto twelve =
        datagram(12, 60, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 2, {}, 1, 0, '0'}})});
    const auto buffered = harness.deliver(twelve, kIncremental, first);
    BOOST_REQUIRE(buffered.reducer.selections.front().classification ==
                  SelectionClass::future_buffered);
    for (const auto path : {other, first, other, first}) {
      const auto copy = harness.deliver(twelve, kIncremental, path);
      BOOST_REQUIRE_EQUAL(copy.reducer.selections.size(), 1u);
      BOOST_CHECK(copy.reducer.selections.front().classification == SelectionClass::equivalent);
      BOOST_CHECK(copy.reducer.selections.front().comparison == ComparisonClass::exact_equal);
      BOOST_CHECK(copy.reducer.commits.empty());
    }
    // Packet 13 still fits: the four duplicates consumed no allocation.
    const auto thirteen = harness.deliver(
        datagram(13, 70, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 3, {}, 2, 0, '0'}})}));
    BOOST_CHECK(thirteen.reducer.selections.front().classification ==
                SelectionClass::future_buffered);
    // The hole is repaired: events 8, 9 and 10 commit once each, in order.
    const auto eleven = harness.deliver(
        datagram(11, 50, {book_message(0x84, {{mantissa(6998), 1, kWireM01, 1, {}, 1, 0, '0'}})}));
    BOOST_REQUIRE_EQUAL(eleven.reducer.commits.size(), 3u);
    BOOST_CHECK_EQUAL(eleven.reducer.commits.back()->cut.event_ordinal, 10u);
    BOOST_CHECK_EQUAL(harness.published(kM01).report_baseline->value(), 3u);
    expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                  {{7000, 5}, {6999, 4}, {6998, 1}});
    // A copy of an already processed packet is still compared against the cache.
    const auto late = harness.deliver(twelve, kIncremental, other);
    BOOST_CHECK(late.reducer.selections.front().classification == SelectionClass::equivalent);
    BOOST_CHECK(late.reducer.commits.empty());
  }
}

// Finding 4: a buffered packet's copy with different bytes is an integrity conflict in
// either path order, before anything is applied.
BOOST_AUTO_TEST_CASE(buffered_copy_with_different_bytes_conflicts) {
  for (const auto first : {c::ObservationPath::a, c::ObservationPath::b}) {
    RuntimeHarness harness;
    harness.anchor();
    const auto other =
        first == c::ObservationPath::a ? c::ObservationPath::b : c::ObservationPath::a;
    harness.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 2, {}, 1, 0, '0'}})}),
        kIncremental, first);
    const auto conflict = harness.deliver(
        datagram(12, 60, {book_message(0x84, {{mantissa(7000), 6, kWireM01, 2, {}, 1, 0, '0'}})}),
        kIncremental, other);
    BOOST_REQUIRE_EQUAL(conflict.reducer.selections.size(), 1u);
    BOOST_CHECK(conflict.reducer.selections.front().classification == SelectionClass::conflict);
    BOOST_CHECK(conflict.reducer.selections.front().comparison == ComparisonClass::different);
    BOOST_CHECK(has_fault(conflict, "INTEGRITY_CONFLICT"));
    BOOST_CHECK(harness.runtime->reducer().synchronization() == c::SynchronizationState::failed);
    BOOST_CHECK(conflict.attempts.empty());
  }
}

// Finding 5: recovery attempt timeout, fixed backoff, retry and exhaustion, all through
// the runtime's own timers with exact deadlines.
BOOST_AUTO_TEST_CASE(attempt_timeout_backoff_and_exhaustion) {
  RuntimeHarness harness;
  const auto first = lose_packet_twelve(harness);
  const auto started = harness.now().value_ns;
  // The attempt deadline is exactly 2 s after the attempt began (checked addition).
  BOOST_REQUIRE(harness.runtime->next_deadline().has_value());
  BOOST_CHECK_EQUAL(harness.runtime->next_deadline()->value_ns, started + 2'000'000'000);
  // Just before the deadline nothing fires.
  auto [early, none] = harness.fire(1'999'999'999);
  BOOST_CHECK(none.empty());
  // At the deadline the attempt fails and the 100 ms backoff is armed.
  auto [timeout1, fired1] = harness.fire(1);
  BOOST_REQUIRE_EQUAL(fired1.size(), 1u);
  BOOST_CHECK(fired1.front().kind == TimerKind::recovery_attempt);
  BOOST_REQUIRE(fired1.front().attempt.has_value());
  BOOST_CHECK(*fired1.front().attempt == first.attempt);
  BOOST_REQUIRE_EQUAL(timeout1.results.size(), 1u);
  BOOST_CHECK(timeout1.results.front().result == RecoveryResultKind::failed);
  BOOST_CHECK_EQUAL(harness.runtime->next_deadline()->value_ns,
                    harness.now().value_ns + 100'000'000);
  // The backoff fires and the second attempt starts with fresh identities.
  auto [retry1, fired2] = harness.fire(100'000'000);
  BOOST_REQUIRE_EQUAL(fired2.size(), 1u);
  BOOST_CHECK(fired2.front().kind == TimerKind::retry_backoff);
  BOOST_REQUIRE_EQUAL(retry1.attempts.size(), 1u);
  BOOST_CHECK(retry1.attempts.front().attempt != first.attempt);
  BOOST_CHECK_EQUAL(retry1.sends.size(), 1u);
  // Second timeout, then the 200 ms backoff and the third attempt.
  auto [timeout2, fired3] = harness.fire(2'000'000'000);
  BOOST_REQUIRE_EQUAL(timeout2.results.size(), 1u);
  BOOST_CHECK_EQUAL(harness.runtime->next_deadline()->value_ns,
                    harness.now().value_ns + 200'000'000);
  auto [retry2, fired4] = harness.fire(200'000'000);
  BOOST_REQUIRE_EQUAL(retry2.attempts.size(), 1u);
  // The third timeout exhausts the episode: FAILED, nothing armed, no reconnect loop.
  auto [timeout3, fired5] = harness.fire(2'000'000'000);
  BOOST_REQUIRE_EQUAL(timeout3.results.size(), 1u);
  BOOST_CHECK(timeout3.attempts.empty());
  BOOST_CHECK(harness.runtime->reducer().synchronization() == c::SynchronizationState::failed);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 0u);
  auto [after, nothing] = harness.fire(10'000'000'000);
  BOOST_CHECK(nothing.empty());
  BOOST_CHECK(after.attempts.empty());
}

// Finding 5: a transport failure ends the attempt at once and arms the backoff; an
// outcome naming another attempt is an observation only.
BOOST_AUTO_TEST_CASE(transport_failure_and_stale_outcome) {
  RuntimeHarness harness;
  const auto attempt = lose_packet_twelve(harness);
  RecoveryRequest stranger = attempt;
  stranger.attempt = c::AttemptId::generated(77, 1).value();
  const auto stale = harness.transport(stranger, TransportEvent::closed);
  BOOST_CHECK_EQUAL(stale.stale_observations, 1u);
  BOOST_CHECK(stale.results.empty());
  // A complete send is progress, not a failure.
  BOOST_CHECK(harness.transport(attempt, TransportEvent::send_complete, {1, 2, 3}).results.empty());
  // The close is observed at `closed_at`; the 100 ms backoff is measured from it.
  const auto closed_at = harness.now().value_ns;
  const auto closed = harness.transport(attempt, TransportEvent::closed);
  BOOST_REQUIRE_EQUAL(closed.results.size(), 1u);
  BOOST_CHECK(closed.results.front().result == RecoveryResultKind::failed);
  BOOST_CHECK_EQUAL(harness.runtime->next_deadline()->value_ns, closed_at + 100'000'000);
  auto [retry, fired] = harness.fire(100'000'000);
  BOOST_CHECK_EQUAL(retry.attempts.size(), 1u);
}

// Finding 5: an open event with no end marker expires into recovery through the
// runtime's event timer.
BOOST_AUTO_TEST_CASE(event_timeout_through_runtime_timer) {
  RuntimeHarness harness;
  harness.anchor();
  const auto open = harness.deliver(
      datagram(11, 50, {book_message(0x04, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}));
  BOOST_CHECK(open.reducer.commits.empty());
  // The event opened at the delivery stamp; the harness clock is now 1 us past it, so
  // 99.998 ms more is still before the 100 ms deadline and 1 ms more is past it.
  auto [none, early] = harness.fire(99'998'000);
  BOOST_CHECK(early.empty());
  auto [expired, fired] = harness.fire(1'000'000);
  BOOST_REQUIRE_EQUAL(fired.size(), 1u);
  BOOST_CHECK(fired.front().kind == TimerKind::event_timeout);
  BOOST_CHECK_EQUAL(expired.attempts.size(), 1u);
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::invalid);
  // No partial event survived: the bid is still empty.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {});
}

// Finding 5: an auxiliary gap that is not repaired rebases the stream at the repair
// deadline, and the loop keeps processing later packets: a complete later loop verifies
// every definition even though packet 401 never arrived.
BOOST_AUTO_TEST_CASE(auxiliary_gap_rebase_continues_processing) {
  RuntimeHarness harness({}, false);
  const auto definition = [&](std::size_t index, std::uint32_t sequence, bool final_marker) {
    const auto &row = kLoopOrder.at(index);
    return harness.deliver(datagram(sequence, 50,
                                    {definition_message(row.wire, row.symbol, row.year, row.month,
                                                        row.day, 3, final_marker)}),
                           kDefinitions);
  };
  definition(0, 400, false);
  // 401 is lost; 402 is buffered behind the hole. An auxiliary hole withdraws nothing.
  const auto held = definition(2, 402, true);
  BOOST_CHECK(held.reducer.invalidations.empty());
  BOOST_CHECK(held.reducer.definitions.empty());
  auto [rebased, fired] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(fired.size(), 1u);
  BOOST_CHECK(fired.front().kind == TimerKind::ab_repair);
  BOOST_REQUIRE_EQUAL(rebased.reducer.rebases.size(), 1u);
  const auto &rebase = rebased.reducer.rebases.front();
  BOOST_CHECK_EQUAL(rebase.abandoned_begin, 401u);
  BOOST_CHECK_EQUAL(rebase.abandoned_end, 401u);
  // §6.3: the rebase neither changes owner state nor starts recovery, and the suffix of
  // the abandoned loop (402) publishes nothing.
  BOOST_CHECK(rebased.reducer.invalidations.empty());
  BOOST_CHECK(rebased.attempts.empty());
  BOOST_CHECK(rebased.reducer.definitions.empty());
  BOOST_CHECK_EQUAL(*harness.runtime->reducer().cursors(ChannelId(kDefinitions))->processing_next,
                    403u);
  // Processing continued: the complete new loop 403..405 verifies all three definitions.
  RuntimeOutput loop;
  merge(loop, definition(0, 403, false));
  merge(loop, definition(1, 404, false));
  merge(loop, definition(2, 405, true));
  BOOST_CHECK_EQUAL(loop.reducer.definitions.size(), 3u);
  BOOST_CHECK(harness.runtime->reducer().definitions_ready());
  // The permanent hole remains evidence: definition packet 401 never arrived.
  BOOST_CHECK(harness.runtime->reducer().known_receipt_loss());
}

// Finding 5: a timer cancelled before it is applied is stale and has no effect.
BOOST_AUTO_TEST_CASE(cancelled_timer_is_stale) {
  RuntimeHarness harness;
  harness.anchor();
  harness.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}));
  harness.advance(2'000'001);
  const auto firings = harness.runtime->due(harness.now());
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  // The hole is repaired before the firing is applied, which cancels the timer.
  const auto repaired = harness.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}));
  BOOST_CHECK_EQUAL(repaired.reducer.commits.size(), 2u);
  const auto stale = harness.runtime->apply(firings.front());
  BOOST_CHECK(stale.reducer.invalidations.empty());
  BOOST_CHECK(stale.attempts.empty());
  BOOST_CHECK(harness.published(kM01).validity == c::Validity::valid);
}

// Finding 5: START arms freshness for every auxiliary stream; a silent feed expires each
// through the runtime's timers. STOP cancels every armed timer and the attempt.
BOOST_AUTO_TEST_CASE(freshness_expiry_and_shutdown) {
  RuntimeHarness harness;
  harness.barrier(true);
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 2u);
  // The freshness window is the 1 s loop interval times the multiplier of three.
  auto [early, none] = harness.fire(2'999'000'000);
  BOOST_CHECK(none.empty());
  auto [expired, fired] = harness.fire(1'000'000);
  BOOST_REQUIRE_EQUAL(fired.size(), 2u);
  for (const auto &firing : fired)
    BOOST_CHECK(firing.kind == TimerKind::auxiliary_freshness);

  // Shutdown with an in-flight attempt: every timer is cancelled and the attempt ends.
  RuntimeHarness running;
  const auto attempt = lose_packet_twelve(running);
  BOOST_REQUIRE_GT(running.runtime->armed_timers(), 0u);
  const auto stopped = running.barrier(false);
  BOOST_CHECK_EQUAL(running.runtime->armed_timers(), 0u);
  BOOST_REQUIRE_EQUAL(stopped.results.size(), 1u);
  BOOST_CHECK(stopped.results.front().result == RecoveryResultKind::canceled);
  auto [after, nothing] = running.fire(10'000'000'000);
  BOOST_CHECK(nothing.empty());
  // A late reply after STOP is an observation only and installs nothing.
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto late = running.reply(
      attempt, running.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1), cut);
  BOOST_CHECK(late.results.empty());
  BOOST_CHECK_GT(late.stale_observations, 0u);
  BOOST_CHECK(running.published(kM01).validity != c::Validity::valid);
}

// Finding 7: a V2 recovery episode — truncated packet, loss, timer expiry, attempt,
// transport outcomes, ALRC frames, installation with successor replay — is journaled
// and replays exactly through a fresh runtime with no network, record for record.
BOOST_AUTO_TEST_CASE(recovery_journal_replays_exactly) {
  ReceiverJournalIdentity identity;
  identity.run = RecoveryHarness().run;
  identity.host = HostId::parse(std::string(32, 'a')).value();
  identity.boot = BootId::parse(std::string(32, 'b')).value();
  identity.effective_hash = parse_hash(std::string(64, 'd')).value();
  identity.io_producer = ProducerId(4);
  identity.core_producer = ProducerId(5);
  identity.recovery_modes.emplace(kIncremental, c::NativeRecoveryMode::lab_alrc_native_cut_v2);

  // The live run, journaled before every apply.
  auto writer = ReceiverTraceAdapter::create(identity);
  BOOST_REQUIRE(bool(writer));
  RuntimeHarness live;
  live.journal = writer.value().get();
  // START begins the run (and, by design, leaves the owner unanchored). The prior anchor
  // then stands for an earlier completed recovery: it is part of the fixture, not of
  // this journal, so the replay below installs the identical anchor at the same point,
  // right after it applies the recorded START.
  live.barrier(true);
  live.anchor();
  BOOST_REQUIRE_EQUAL(live.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  const auto tail = successor_packet();
  live.deliver({tail.begin(), tail.begin() + 30}, kIncremental, c::ObservationPath::a, false);
  live.deliver(tail, kIncremental, c::ObservationPath::b);
  auto [expired, fired] = live.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(expired.attempts.size(), 1u);
  const auto attempt = expired.attempts.front();
  live.transport(attempt, TransportEvent::connected);
  live.transport(attempt, TransportEvent::send_complete, expired.sends.front().frame);
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  const auto installed =
      live.reply(attempt,
                 live.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1,
                                      {live.parts.depth_row(kM01, 3, "EXPLICIT", "SELL", 7003, 6)}),
                 cut);
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_REQUIRE(installed.results.front().result == RecoveryResultKind::ok);
  live.transport(attempt, TransportEvent::closed);
  live.barrier(false);
  const auto live_digest = live.runtime->store().current()->state_digest;

  // Assemble the file exactly as the runner writes it.
  auto header = writer.value()->core_header();
  BOOST_REQUIRE(bool(header));
  wire::Bytes file = header.value();
  for (const auto &record : live.physical)
    file.insert(file.end(), record.begin(), record.end());
  auto program = ReceiverTraceAdapter::read(file);
  BOOST_REQUIRE_MESSAGE(bool(program), "the recovery journal must read back");
  std::size_t frames = 0, transports = 0, timers = 0;
  for (const auto &input : program.value().inputs) {
    frames += input.frame ? 1 : 0;
    transports += input.transport ? 1 : 0;
    timers += input.timer ? 1 : 0;
  }
  BOOST_CHECK_GE(frames, 2u);
  BOOST_CHECK_EQUAL(transports, 3u);
  BOOST_CHECK_EQUAL(timers, 1u);

  // Replay: a fresh runtime, a capturing re-recorder, the same dispatch as the runner.
  auto rerecorder = ReceiverTraceAdapter::create(identity);
  BOOST_REQUIRE(bool(rerecorder));
  std::vector<LogicalRecord> produced;
  rerecorder.value()->capture(&produced);
  RuntimeHarness replayed;
  std::size_t sends = 0;
  for (const auto &input : program.value().inputs) {
    RuntimeOutput output;
    auto *adapter = rerecorder.value().get();
    if (input.datagram) {
      BOOST_REQUIRE(bool(adapter->record(*input.datagram)));
      output = replayed.runtime->apply(*input.datagram);
    } else if (input.timer) {
      BOOST_REQUIRE(bool(adapter->record(*input.timer)));
      output = replayed.runtime->apply(*input.timer);
    } else if (input.ingress) {
      BOOST_REQUIRE(bool(adapter->record(*input.ingress)));
      output = replayed.runtime->apply(*input.ingress);
    } else if (input.barrier) {
      BOOST_REQUIRE(bool(adapter->record(*input.barrier)));
      output = replayed.runtime->apply(*input.barrier);
    } else if (input.frame) {
      BOOST_REQUIRE(bool(adapter->record(*input.frame)));
      output = replayed.runtime->apply(*input.frame);
    } else if (input.transport) {
      BOOST_REQUIRE(bool(adapter->record(*input.transport)));
      output = replayed.runtime->apply(*input.transport);
    }
    BOOST_REQUIRE_EQUAL(adapter->input_ordinal(), input.input_ordinal);
    // A replay computes the request it would send but never sends it.
    sends += output.sends.size();
    BOOST_REQUIRE(bool(adapter->record_effects(output, ChannelId(kIncremental))));
    // The fixture's prior anchor, installed exactly where the live harness installed it.
    if (input.barrier && input.barrier->start)
      replayed.anchor();
  }
  // The replay computed exactly the one request the live run sent, and sent nothing.
  BOOST_CHECK_EQUAL(sends, 1u);
  const auto mismatch = first_record_mismatch(program.value().records, produced);
  BOOST_CHECK_MESSAGE(!mismatch, mismatch.value_or(""));
  BOOST_CHECK(replayed.runtime->store().current()->state_digest == live_digest);

  // Missing, extra or altered effects are each detected.
  auto missing = produced;
  missing.pop_back();
  BOOST_CHECK(first_record_mismatch(program.value().records, missing).has_value());
  auto extra = produced;
  extra.push_back(produced.back());
  BOOST_CHECK(first_record_mismatch(program.value().records, extra).has_value());
  auto altered = produced;
  altered[altered.size() / 2].payload += " ";
  BOOST_CHECK(first_record_mismatch(program.value().records, altered).has_value());
}

// Finding 8: completeness labels are decided from facts and never claim COMPLETE
// packets; traces are COMPLETE only with a whole journal.
BOOST_AUTO_TEST_CASE(seal_completeness_is_honest) {
  using C = c::Completeness;
  // Zero input, clean drain, whole journal: packets UNKNOWN, traces COMPLETE, success.
  auto zero =
      decide_seal(C::unknown, true, "CAPTURE_COMPLETENESS_UNESTABLISHED", false, true, false);
  BOOST_CHECK(zero.packets == C::unknown);
  BOOST_CHECK(zero.traces == C::complete);
  BOOST_CHECK(zero.success);
  // No journal at all is known trace loss.
  auto bare =
      decide_seal(C::unknown, true, "CAPTURE_COMPLETENESS_UNESTABLISHED", false, false, false);
  BOOST_CHECK(bare.traces == C::incomplete);
  BOOST_CHECK(bare.packets == C::unknown);
  // A known ingress drop is INCOMPLETE and fails the seal.
  auto dropped = decide_seal(C::incomplete, false, "INGRESS_LOSS", false, true, false);
  BOOST_CHECK(dropped.packets == C::incomplete);
  BOOST_CHECK(!dropped.success);
  BOOST_CHECK_EQUAL(dropped.reason, "INGRESS_LOSS");
  // A journal write failure makes traces INCOMPLETE and fails the seal.
  auto failed =
      decide_seal(C::unknown, true, "CAPTURE_COMPLETENESS_UNESTABLISHED", false, true, true);
  BOOST_CHECK(failed.traces == C::incomplete);
  BOOST_CHECK(!failed.success);
  // A reactor that claimed COMPLETE is demoted: an application socket cannot know that.
  BOOST_CHECK(decide_seal(C::complete, true, "X", false, true, false).packets == C::unknown);

  // Recovered state with missing history, from an actual runtime: books are VALID again
  // but packet 12 never arrived, so packet evidence is INCOMPLETE.
  RuntimeHarness harness;
  const auto attempt = lose_packet_twelve(harness);
  const auto cut = RuntimeHarness::cut(12, 0, 9);
  harness.reply(attempt, harness.parts.aggregate({{kM01, 3}, {kM02, 2}, {kM03, 0}}, cut, 1), cut);
  BOOST_REQUIRE(harness.published(kM01).validity == c::Validity::valid);
  BOOST_REQUIRE(harness.runtime->reducer().known_receipt_loss());
  auto recovered = decide_seal(C::unknown, true, "CAPTURE_COMPLETENESS_UNESTABLISHED",
                               harness.runtime->reducer().known_receipt_loss(), true, false);
  BOOST_CHECK(recovered.packets == C::incomplete);
  BOOST_CHECK_EQUAL(recovered.reason, "KNOWN_RECEIPT_GAP");
  BOOST_CHECK(recovered.success);

  // A hole above the first verified receipt is known loss until a late copy fills it.
  // (Sequences below the first receipt are the unknown startup prefix, not known loss.)
  RuntimeHarness repaired;
  repaired.anchor();
  repaired.deliver(
      datagram(11, 50, {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'}})}));
  BOOST_CHECK(!repaired.runtime->reducer().known_receipt_loss());
  repaired.deliver(
      datagram(13, 70, {book_message(0x84, {{mantissa(6998), 1, kWireM01, 3, {}, 2, 0, '0'}})}));
  BOOST_CHECK(repaired.runtime->reducer().known_receipt_loss());
  repaired.deliver(
      datagram(12, 60, {book_message(0x84, {{mantissa(6999), 4, kWireM01, 2, {}, 2, 0, '0'}})}));
  BOOST_CHECK(!repaired.runtime->reducer().known_receipt_loss());
}

// ---------------------------------------------------------------------------------------
// Finding 9 (T9f): FAILED is sticky. Spec §7.3 "retry exhaustion or persistent integrity
// conflict -> FAILED"; §8.5 "after the third failure, transition FAILED, keep diagnostics
// and require explicit operator/core restart of the synchronization episode".
// ---------------------------------------------------------------------------------------
namespace {

// Let the in-flight attempt and both retries time out through the runtime's own timers
// (2 s attempt deadline, then 100 ms and 200 ms backoff), so the episode is exhausted.
// Returns the merged output of the five firings.
RuntimeOutput exhaust_episode(RuntimeHarness &harness) {
  RuntimeOutput merged;
  for (const std::int64_t step :
       {2'000'000'000LL, 100'000'000LL, 2'000'000'000LL, 200'000'000LL, 2'000'000'000LL})
    merge(merged, harness.fire(step).first);
  return merged;
}

// Require that `exhausted` ended the episode: three FAILED results, two RETRY attempts,
// and a last INVALID/FAILED change named RECOVERY_EXHAUSTED, with nothing left armed.
void require_exhausted(const RuntimeHarness &harness, const RuntimeOutput &exhausted) {
  BOOST_REQUIRE_EQUAL(exhausted.results.size(), 3u);
  for (const auto &result : exhausted.results)
    BOOST_REQUIRE(result.result == RecoveryResultKind::failed);
  BOOST_REQUIRE_EQUAL(exhausted.attempts.size(), 2u);
  BOOST_REQUIRE(!exhausted.reducer.invalidations.empty());
  const auto &last = exhausted.reducer.invalidations.back();
  BOOST_REQUIRE_EQUAL(last.reason, "RECOVERY_EXHAUSTED");
  BOOST_REQUIRE(last.synchronization == c::SynchronizationState::failed);
  BOOST_REQUIRE(harness.runtime->reducer().synchronization() == c::SynchronizationState::failed);
  BOOST_REQUIRE_EQUAL(harness.runtime->armed_timers(), 0u);
}

// Require that the owner is FAILED everywhere a reader or exporter looks: the reducer,
// the current immutable generation (which the engine host exports as the owner's live
// `synchronization_state`), every published row, and the store's availability recheck.
void require_failed(const RuntimeHarness &harness) {
  BOOST_CHECK(harness.runtime->reducer().synchronization() == c::SynchronizationState::failed);
  BOOST_CHECK(harness.runtime->reducer().validity() == c::Validity::invalid);
  BOOST_CHECK(harness.runtime->reducer().needs_recovery());
  const auto generation = harness.runtime->store().current();
  BOOST_REQUIRE(generation != nullptr);
  BOOST_CHECK(generation->synchronization == c::SynchronizationState::failed);
  BOOST_CHECK(generation->validity == c::Validity::invalid);
  BOOST_CHECK(!generation->available);
  BOOST_CHECK(!harness.runtime->store().available());
  for (const auto *instrument : {kM01, kM02, kM03}) {
    BOOST_CHECK(harness.published(instrument).synchronization == c::SynchronizationState::failed);
    BOOST_CHECK(harness.published(instrument).validity == c::Validity::invalid);
  }
}

// Require exactly one availability change in `output`, INVALID/FAILED and unavailable,
// with `reason`: new evidence recorded under its own reason without leaving FAILED. No
// recovery attempt, request frame or result follows, because the episode is exhausted.
void require_held_failed(const RuntimeOutput &output, const char *reason) {
  BOOST_REQUIRE_EQUAL(output.reducer.invalidations.size(), 1u);
  const auto &change = output.reducer.invalidations.front();
  BOOST_CHECK_EQUAL(change.reason, reason);
  BOOST_CHECK(change.synchronization == c::SynchronizationState::failed);
  BOOST_CHECK(change.validity == c::Validity::invalid);
  BOOST_CHECK(!change.available);
  BOOST_CHECK(output.attempts.empty());
  BOOST_CHECK(output.sends.empty());
  BOOST_CHECK(output.results.empty());
}

// Install a prior exact baseline at (10,0,7) like `RuntimeHarness::anchor`, but with every
// instrument OPEN, which is what a native snapshot loop (status 17) reports. A snapshot at
// an already committed cut must reproduce the published state exactly (§8.1), trading
// state included, so the anchored-loop tests need OPEN published rows.
void anchor_open(RuntimeHarness &harness) {
  BaselineCandidate candidate;
  candidate.source = SnapshotSource::alrc;
  candidate.attempt = c::AttemptId::generated(9, 901).value();
  candidate.snapshot = c::SnapshotId::generated(9, 901).value();
  candidate.snapshot_sha256 = sha256("runtime-open-anchor");
  candidate.cut = RuntimeHarness::cut(10, 0, 7);
  candidate.cut_packet_message_count = 1;
  candidate.baselines = {{id(kM01), 0}, {id(kM02), 0}, {id(kM03), 0}};
  std::sort(candidate.baselines.begin(), candidate.baselines.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  StatusOperation open;
  open.scope = {id(kM01), id(kM02), id(kM03)};
  std::sort(open.scope.begin(), open.scope.end());
  open.normalized = TradingState::open;
  open.raw_state = 17;
  open.order_permission = true;
  open.implication_permission = true;
  candidate.statuses = {open};
  candidate.loss_generation = harness.runtime->reducer().loss_generation();
  ReducerOutput output;
  auto installed = harness.runtime->reducer().install(candidate, harness.parts.stamp(), output);
  BOOST_REQUIRE_MESSAGE(bool(installed), "open anchor refused");
  BOOST_REQUIRE(harness.published(kM01).trading_state == TradingState::open);
}

// Packet 12: event 9, CL:M01 report 3 changes its bid rank 1 to 7000x6.
std::vector<std::uint8_t> change_packet() {
  return datagram(12, 60, {book_message(0x84, {{mantissa(7000), 6, kWireM01, 3, {}, 1, 1, '0'}})});
}

// Packet 14: event 11, CL:M01 report 5 deletes its bid rank 1.
std::vector<std::uint8_t> delete_packet() {
  return datagram(14, 90,
                  {book_message(0x84, {{std::nullopt, std::nullopt, kWireM01, 5, {}, 1, 2, '0'}})});
}

// Start a recovery episode whose floor is at or below the committed cut, so that a native
// snapshot loop anchored at that cut can cover it. The owner is built with
// `one_packet_cache` and `anchor_open`:
//   * packet 11 (event 8, the prior depth) and packet 12 (event 9) commit; with a
//     one-packet comparison cache, packet 11's bytes have left the cache;
//   * a late copy of packet 11 cannot be compared and is not snapshot-covered (the anchor
//     covers only through 10): LATE_UNVERIFIABLE withdraws the owner and starts recovery
//     with floor 11 (§6.3). Returns the first attempt, now in flight.
// Published afterwards: committed cut (12,0,9); CL:M01 bid 7000x6 ask 7002x4 report 3;
// CL:M02 bid 6900x3 ask 6905x2 report 2; CL:M03 empty, never updated.
RecoveryRequest start_behind_committed_cut(RuntimeHarness &harness) {
  BOOST_REQUIRE_EQUAL(harness.deliver(prior_depth_packet()).reducer.commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(harness.deliver(change_packet()).reducer.commits.size(), 1u);
  const auto late = harness.deliver(prior_depth_packet(), kIncremental, c::ObservationPath::b);
  BOOST_REQUIRE_EQUAL(late.reducer.selections.size(), 1u);
  BOOST_REQUIRE(late.reducer.selections.front().classification ==
                SelectionClass::late_unverifiable);
  BOOST_REQUIRE_EQUAL(late.reducer.invalidations.size(), 1u);
  BOOST_REQUIRE_EQUAL(late.reducer.invalidations.front().reason, "LATE_UNVERIFIABLE");
  BOOST_REQUIRE_EQUAL(late.attempts.size(), 1u);
  BOOST_REQUIRE(*harness.runtime->reducer().committed_cut() == RuntimeHarness::cut(12, 0, 9));
  return late.attempts.front();
}

// Start the episode of `start_behind_committed_cut` and let all three attempts time out:
// RECOVERY_EXHAUSTED, FAILED, with the published state that helper describes.
void fail_behind_committed_cut(RuntimeHarness &harness) {
  start_behind_committed_cut(harness);
  require_exhausted(harness, exhaust_episode(harness));
}

// The rows `start_behind_committed_cut` leaves published, as native snapshot rows.
const std::vector<SnapshotRow> kM01Rows{{mantissa(7000), 6, 1, '0'}, {mantissa(7002), 4, 1, '1'}};
const std::vector<SnapshotRow> kM02Rows{{mantissa(6900), 3, 1, '0'}, {mantissa(6905), 2, 1, '1'}};

// Deliver one complete native snapshot loop (template 52, status OPEN) on the snapshot
// stream at delivery sequences first..first+2. Every message advertises `last_processed`
// and the same `transact` time (the loop key), in catalog order: CL:M01 (report 3, rows
// `m01`), CL:M02 (report 2, `kM02Rows`), CL:M03 (report 0, no rows).
RuntimeOutput snapshot_loop(RuntimeHarness &harness, std::uint32_t first,
                            std::uint32_t last_processed, std::uint64_t transact,
                            const std::vector<SnapshotRow> &m01) {
  const std::array<std::pair<std::uint32_t, std::vector<SnapshotRow>>, 3> rows{
      {{3, m01}, {2, kM02Rows}, {0, {}}}};
  RuntimeOutput loop;
  for (std::size_t i = 0; i < rows.size(); ++i)
    merge(loop,
          harness.deliver(datagram(first + static_cast<std::uint32_t>(i), 50,
                                   {snapshot_message(last_processed, 3, kLoopOrder.at(i).wire,
                                                     rows[i].first, transact, rows[i].second)}),
                          kSnapshots));
  return loop;
}

// Return reducer limits whose comparison cache keeps only the latest packet.
ReceiverReducer::Limits one_packet_cache() {
  ReceiverReducer::Limits limits;
  limits.duplicate_cache_packets = 1;
  return limits;
}

} // namespace

// After exhaustion, new hole evidence is recorded but cannot move the owner out of
// FAILED. Packet 12 is lost and the episode exhausts; then packet 15 opens a second hole
// (14 never arrives). Its repair window expires into UNREPAIRED_GAP, and an ingress-loss
// latch follows: each publishes one INVALID/FAILED change with its own reason and fault,
// the owner stays unavailable, no attempt starts and nothing stays armed. Before T9f
// each of them published GAP_DETECTED after FAILED.
BOOST_AUTO_TEST_CASE(failed_owner_stays_failed_on_new_hole_evidence) {
  RuntimeHarness harness;
  lose_packet_twelve(harness);
  require_exhausted(harness, exhaust_episode(harness));
  require_failed(harness);

  const auto buffered = harness.deliver(
      datagram(15, 80, {book_message(0x84, {{mantissa(6998), 1, kWireM01, 6, {}, 2, 0, '0'}})}));
  BOOST_REQUIRE_EQUAL(buffered.reducer.selections.size(), 1u);
  BOOST_CHECK(buffered.reducer.selections.front().classification ==
              SelectionClass::future_buffered);
  // The owner is already INVALID, so the hole withdraws nothing more; it arms the
  // nonextending A/B repair window, the only timer.
  BOOST_CHECK(buffered.reducer.invalidations.empty());
  BOOST_CHECK(buffered.attempts.empty());
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 1u);
  require_failed(harness);

  auto [expired, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  BOOST_CHECK(firings.front().kind == TimerKind::ab_repair);
  require_held_failed(expired, "UNREPAIRED_GAP");
  BOOST_CHECK(has_fault(expired, "UNREPAIRED_GAP"));
  // The reducer still signals that recovery is needed (the floor and replay target keep
  // the new loss as evidence a later candidate must cover); the exhausted runtime starts
  // nothing for it.
  BOOST_CHECK_EQUAL(expired.reducer.requests.size(), 1u);
  require_failed(harness);
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 0u);

  const auto loss = harness.ingress(1);
  require_held_failed(loss, "INGRESS_LOSS_STREAM");
  BOOST_CHECK(has_fault(loss, "INGRESS_LOSS"));
  BOOST_CHECK_EQUAL(harness.runtime->reducer().loss_generation(), 1u);
  require_failed(harness);

  // Much later nothing fires and nothing restarts; the last depth stays diagnostic.
  auto [later, none] = harness.fire(10'000'000'000);
  BOOST_CHECK(none.empty());
  BOOST_CHECK(later.attempts.empty());
  require_failed(harness);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 5}});
  expect_levels(harness.side(kM02, c::BookDomain::explicit_book, Side::buy), {{6900, 3}});
}

// After exhaustion even a matching anchored native snapshot loop leaves the owner FAILED
// (T9g, strict §8.5: "require explicit operator/core restart of the synchronization
// episode"). The loop at the committed cut (12,0,9) reproduces the published state and
// covers the floor 11, so before exhaustion it would install (see
// `anchored_snapshot_loop_installs_between_retries`). Here the exhausted runtime takes
// its freshness and tail evidence but offers no candidate: no RECOVERY_RESULT, no commit,
// no attempt, owner still FAILED and unavailable. The reducer refuses a direct
// installation of a FAILED owner as well (`/install/failed`).
BOOST_AUTO_TEST_CASE(anchored_snapshot_loop_does_not_restore_an_exhausted_owner) {
  RuntimeHarness harness(one_packet_cache());
  anchor_open(harness);
  fail_behind_committed_cut(harness);
  require_failed(harness);
  const auto before = harness.runtime->store().current();

  const auto loop = snapshot_loop(harness, 900, 12, 5000, kM01Rows);
  BOOST_CHECK(loop.results.empty());
  BOOST_CHECK(loop.reducer.commits.empty());
  BOOST_CHECK(loop.reducer.invalidations.empty());
  BOOST_CHECK(loop.attempts.empty());
  BOOST_CHECK(loop.sends.empty());
  BOOST_CHECK_EQUAL(loop.coordinator_faults, 0u);
  BOOST_CHECK(harness.runtime->store().current() == before);
  require_failed(harness);
  // The loop's freshness deadline is armed: the snapshot stream is alive, which is all
  // an exhausted owner takes from it.
  BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 1u);

  // The reducer refuses an otherwise valid candidate at the identical cut directly.
  BaselineCandidate candidate;
  candidate.source = SnapshotSource::alrc;
  candidate.attempt = c::AttemptId::generated(9, 902).value();
  candidate.snapshot = c::SnapshotId::generated(9, 902).value();
  candidate.snapshot_sha256 = sha256("runtime-failed-direct");
  candidate.cut = RuntimeHarness::cut(12, 0, 9);
  candidate.cut_packet_message_count = 1;
  candidate.loss_generation = harness.runtime->reducer().loss_generation();
  ReducerOutput output;
  const auto direct = harness.runtime->reducer().install(candidate, harness.parts.stamp(), output);
  BOOST_REQUIRE(!direct);
  BOOST_CHECK_EQUAL(direct.error().field, "/install/failed");
  BOOST_CHECK(output.commits.empty());
  require_failed(harness);
}

// Before exhaustion an anchored native snapshot loop still wins (§8.1, §8.2 (a)) and the
// successful installation resets the episode (§8.5).
//   * During the backoff (no ALRC attempt in flight): one OK result whose attempt
//     identity the runtime generated (never zero), LIVE again with the same books, the
//     pending retry withdrawn, and a later hole starting a fresh episode (GAP_DETECTED,
//     one attempt sent).
//   * With the ALRC attempt in flight: that attempt is CANCELED under its own request,
//     then the SBE result is OK under the same attempt identity (the coordinator names
//     the candidate after the attempt in flight) and a different request identity.
BOOST_AUTO_TEST_CASE(anchored_snapshot_loop_installs_between_retries) {
  {
    RuntimeHarness harness(one_packet_cache());
    anchor_open(harness);
    start_behind_committed_cut(harness);
    auto [timeout, fired] = harness.fire(2'000'000'000);
    BOOST_REQUIRE_EQUAL(timeout.results.size(), 1u);
    BOOST_REQUIRE(timeout.results.front().result == RecoveryResultKind::failed);
    // Only the 100 ms backoff is armed.
    BOOST_REQUIRE_EQUAL(harness.runtime->armed_timers(), 1u);

    const auto installed = snapshot_loop(harness, 900, 12, 5000, kM01Rows);
    BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
    const auto &result = installed.results.front();
    BOOST_REQUIRE_MESSAGE(result.result == RecoveryResultKind::ok, result.reason);
    BOOST_CHECK(result.source == SnapshotSource::native_sbe);
    BOOST_CHECK(result.attempt.valid());
    BOOST_REQUIRE(result.final_cut.has_value());
    BOOST_CHECK(*result.final_cut == RuntimeHarness::cut(12, 0, 9));
    BOOST_CHECK(installed.attempts.empty());
    BOOST_CHECK(harness.runtime->store().available());
    BOOST_CHECK(harness.runtime->store().current()->synchronization ==
                c::SynchronizationState::live);
    BOOST_CHECK(harness.runtime->reducer().synchronization() == c::SynchronizationState::live);
    expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{7000, 6}});
    // The backoff is withdrawn; only the loop's freshness deadline remains.
    BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 1u);
    auto [quiet, none] = harness.fire(200'000'000);
    BOOST_CHECK(none.empty());
    BOOST_CHECK(quiet.attempts.empty());

    // A later hole (13 lost, 14 buffered) starts a fresh episode.
    harness.deliver(delete_packet());
    auto [expired, firings] = harness.fire(2'000'001);
    BOOST_REQUIRE_EQUAL(firings.size(), 1u);
    BOOST_CHECK_EQUAL(expired.attempts.size(), 1u);
    BOOST_CHECK_EQUAL(expired.sends.size(), 1u);
    BOOST_REQUIRE_EQUAL(expired.reducer.invalidations.size(), 1u);
    BOOST_CHECK(expired.reducer.invalidations.front().synchronization ==
                c::SynchronizationState::gap_detected);
  }
  {
    RuntimeHarness harness(one_packet_cache());
    anchor_open(harness);
    const auto attempt = start_behind_committed_cut(harness);
    const auto installed = snapshot_loop(harness, 900, 12, 5000, kM01Rows);
    BOOST_REQUIRE_EQUAL(installed.results.size(), 2u);
    BOOST_CHECK(installed.results[0].result == RecoveryResultKind::canceled);
    BOOST_CHECK(installed.results[0].attempt == attempt.attempt);
    BOOST_CHECK(installed.results[0].request == attempt.request);
    BOOST_REQUIRE_MESSAGE(installed.results[1].result == RecoveryResultKind::ok,
                          installed.results[1].reason);
    BOOST_CHECK(installed.results[1].source == SnapshotSource::native_sbe);
    BOOST_CHECK(installed.results[1].attempt == attempt.attempt);
    BOOST_CHECK(installed.results[1].request != attempt.request);
    BOOST_CHECK(harness.runtime->store().available());
    // The attempt's deadline is gone with it; only the loop's freshness remains.
    BOOST_CHECK_EQUAL(harness.runtime->armed_timers(), 1u);
  }
}

// A journal holding these transitions replays exactly. The live run:
//   * starts an episode (LATE_UNVERIFIABLE, floor 11), lets the first attempt time out
//     and, during the backoff, installs an anchored native snapshot loop at (12,0,9): an
//     SBE RECOVERY_RESULT with a runtime-generated attempt identity;
//   * loses packet 13 (14 buffered), so a fresh episode starts and exhausts: FAILED (the
//     loop's freshness deadline also expires on the way, AUX_FRESHNESS);
//   * records new hole evidence held at FAILED (16 buffered behind the still-missing 13
//     and 15: UNREPAIRED_GAP);
//   * receives a matching anchored loop at (12,0,9) that is not offered for installation,
//     the late packet 13 (13 and 14 retained as successors), and a second such loop;
//   * stops.
// A fresh runtime replays the journal record for record, computes the same four requests
// (none after exhaustion) and reaches the same final state digest.
BOOST_AUTO_TEST_CASE(failed_owner_journal_replays_exactly) {
  ReceiverJournalIdentity identity;
  identity.run = RecoveryHarness().run;
  identity.host = HostId::parse(std::string(32, 'a')).value();
  identity.boot = BootId::parse(std::string(32, 'b')).value();
  identity.effective_hash = parse_hash(std::string(64, 'd')).value();
  identity.io_producer = ProducerId(4);
  identity.core_producer = ProducerId(5);
  identity.recovery_modes.emplace(kIncremental, c::NativeRecoveryMode::lab_alrc_native_cut_v2);

  auto writer = ReceiverTraceAdapter::create(identity);
  BOOST_REQUIRE(bool(writer));
  RuntimeHarness live(one_packet_cache());
  // The open anchor stands for an earlier completed recovery: it is fixture, not journal,
  // and the replay installs the identical anchor before its first input.
  anchor_open(live);
  live.journal = writer.value().get();

  start_behind_committed_cut(live);
  auto [timeout, timed_out] = live.fire(2'000'000'000);
  BOOST_REQUIRE_EQUAL(timeout.results.size(), 1u);
  const auto installed = snapshot_loop(live, 900, 12, 5000, kM01Rows);
  BOOST_REQUIRE_EQUAL(installed.results.size(), 1u);
  BOOST_REQUIRE_MESSAGE(installed.results.front().result == RecoveryResultKind::ok,
                        installed.results.front().reason);
  BOOST_REQUIRE(live.runtime->store().available());

  BOOST_REQUIRE_EQUAL(live.deliver(delete_packet()).reducer.invalidations.size(), 1u);
  auto [gap, gap_firings] = live.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(gap.attempts.size(), 1u);
  require_exhausted(live, exhaust_episode(live));
  require_failed(live);

  BOOST_REQUIRE(
      live
          .deliver(datagram(
              16, 95, {book_message(0x84, {{mantissa(6998), 1, kWireM01, 7, {}, 2, 0, '0'}})}))
          .reducer.invalidations.empty());
  auto [held, held_firings] = live.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(held_firings.size(), 1u);
  require_held_failed(held, "UNREPAIRED_GAP");
  require_failed(live);

  const auto ignored = snapshot_loop(live, 903, 12, 5001, kM01Rows);
  BOOST_CHECK(ignored.results.empty());
  BOOST_CHECK(ignored.reducer.commits.empty());
  require_failed(live);
  const auto filled = live.deliver(successor_packet());
  BOOST_CHECK(filled.reducer.commits.empty());
  BOOST_CHECK(filled.reducer.invalidations.empty());
  const auto again = snapshot_loop(live, 906, 12, 5002, kM01Rows);
  BOOST_CHECK(again.results.empty());
  BOOST_CHECK(again.reducer.commits.empty());
  require_failed(live);
  live.barrier(false);
  const auto live_digest = live.runtime->store().current()->state_digest;

  auto header = writer.value()->core_header();
  BOOST_REQUIRE(bool(header));
  wire::Bytes file = header.value();
  for (const auto &record : live.physical)
    file.insert(file.end(), record.begin(), record.end());
  auto program = ReceiverTraceAdapter::read(file);
  BOOST_REQUIRE_MESSAGE(bool(program), "the FAILED journal must read back");
  std::size_t timers = 0;
  for (const auto &input : program.value().inputs)
    timers += input.timer ? 1 : 0;
  // The first attempt's timeout, the 13-hole repair window, the exhausted episode's five
  // recovery timers, the first loop's freshness expiry and the 15-hole repair window.
  BOOST_CHECK_EQUAL(timers, 9u);

  auto rerecorder = ReceiverTraceAdapter::create(identity);
  BOOST_REQUIRE(bool(rerecorder));
  std::vector<LogicalRecord> produced;
  rerecorder.value()->capture(&produced);
  RuntimeHarness replayed(one_packet_cache());
  anchor_open(replayed);
  std::size_t sends = 0;
  for (const auto &input : program.value().inputs) {
    RuntimeOutput output;
    auto *adapter = rerecorder.value().get();
    if (input.datagram) {
      BOOST_REQUIRE(bool(adapter->record(*input.datagram)));
      output = replayed.runtime->apply(*input.datagram);
    } else if (input.timer) {
      BOOST_REQUIRE(bool(adapter->record(*input.timer)));
      output = replayed.runtime->apply(*input.timer);
    } else if (input.ingress) {
      BOOST_REQUIRE(bool(adapter->record(*input.ingress)));
      output = replayed.runtime->apply(*input.ingress);
    } else if (input.barrier) {
      BOOST_REQUIRE(bool(adapter->record(*input.barrier)));
      output = replayed.runtime->apply(*input.barrier);
    } else if (input.frame) {
      BOOST_REQUIRE(bool(adapter->record(*input.frame)));
      output = replayed.runtime->apply(*input.frame);
    } else if (input.transport) {
      BOOST_REQUIRE(bool(adapter->record(*input.transport)));
      output = replayed.runtime->apply(*input.transport);
    }
    BOOST_REQUIRE_EQUAL(adapter->input_ordinal(), input.input_ordinal);
    sends += output.sends.size();
    BOOST_REQUIRE(bool(adapter->record_effects(output, ChannelId(kIncremental))));
  }
  // The first episode's one request and the exhausted episode's three; none after.
  BOOST_CHECK_EQUAL(sends, 4u);
  const auto mismatch = first_record_mismatch(program.value().records, produced);
  BOOST_CHECK_MESSAGE(!mismatch, mismatch.value_or(""));
  BOOST_CHECK(replayed.runtime->store().current()->state_digest == live_digest);
}
