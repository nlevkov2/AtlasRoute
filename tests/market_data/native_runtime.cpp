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
//     8. completeness labels are honest.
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
