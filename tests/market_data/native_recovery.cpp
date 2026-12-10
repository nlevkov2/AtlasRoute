// R3 acceptance tests for definition loops, snapshot loops and ALRC recovery.
//
// Purpose and responsibilities
//   Cover MR-11 (SBE snapshots), MR-13 (recovery transaction and failure matrix) and
//   MR-23 (snapshot cursor installation and continued live), plus the loop-resumption
//   parts of MR-22 and the mode gate of MR-12.
//
// Role in the architecture
//   These tests are the fake core owner for the recovery path. They drive
//   `RecoveryCoordinator` through its real entry points, then apply an accepted
//   candidate through the reducer's single installation transaction
//   (`ReceiverReducer::install`, which also replays retained successors) and continue
//   feeding live incrementals, exactly as the component runner does. The shared harness
//   and input builders live in `recovery_harness.hpp`.
//
// Ownership and assumptions
//   * No socket and no simulator process. ALRC frames are assembled with the existing
//     recovery codec, which is an input builder here; the expected outcomes are written
//     by hand from the specification's §8.1.1 transition table and §8.1.2 vectors.
//   * The aggregate JSON in this file is authored here from the committed catalog and
//     the §8.4.1 field table. No expected state is read back from the implementation.
#define BOOST_TEST_MODULE AtlasMarketDataNativeRecovery
#include <atlas/core/config.hpp>
#include <atlas/market_data/receiver.hpp>
#include <atlas/market_data/recovery.hpp>
#include <boost/test/included/unit_test.hpp>

#include "recovery_harness.hpp"
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

// MR-22: a definition loop is usable only when it is provably complete, and a partial
// loop never qualifies.
BOOST_AUTO_TEST_CASE(definition_loop_completeness) {
  RecoveryHarness harness;
  // Offer the loop out of its required start: a suffix is skipped while seeking, not
  // accumulated, so nothing is published.
  const auto offer = [&](std::size_t index, bool final_marker, std::uint32_t sequence,
                         std::uint32_t total = 3) {
    const auto &row = kLoopOrder.at(index);
    const auto bytes = datagram(sequence, 50,
                                {definition_message(row.wire, row.symbol, row.year, row.month,
                                                    row.day, total, final_marker)});
    const auto decoded = decode_native_datagram(bytes, c::FeedKind::definition);
    BOOST_REQUIRE(bool(decoded));
    const MessageKey key{{harness.run, ChannelId(kDefinitions), ChannelEpoch::make(1).value(),
                          PacketSeq::make(sequence).value()},
                         0};
    return harness.coordinator->offer_definition(
        std::get<NativeDefinition>(decoded.datagram->messages.at(0).body), key, sequence);
  };

  // Starting mid-loop is not a complete loop: the second instrument while seeking is
  // skipped and publishes nothing.
  auto skipped = offer(1, false, 400);
  BOOST_REQUIRE(bool(skipped));
  BOOST_CHECK(skipped.value().empty());
  // A complete in-order loop with the final marker only on the last report publishes
  // every verified definition at once.
  BOOST_CHECK(offer(0, false, 401).value().empty());
  BOOST_CHECK(offer(1, false, 402).value().empty());
  auto completed = offer(2, true, 403);
  BOOST_REQUIRE(bool(completed));
  BOOST_CHECK_EQUAL(completed.value().size(), 3u);

  // An out-of-order report discards the candidate.
  BOOST_CHECK(offer(0, false, 404).value().empty());
  auto out_of_order = offer(2, false, 405);
  BOOST_REQUIRE(!out_of_order);
  BOOST_CHECK_EQUAL(recovery_error_name(out_of_order.error().error), "LOOP_ORDER");
  // A changed report count inside a candidate discards it.
  BOOST_CHECK(offer(0, false, 406).value().empty());
  auto changed_count = offer(1, false, 407, 4);
  BOOST_REQUIRE(!changed_count);
  BOOST_CHECK_EQUAL(recovery_error_name(changed_count.error().error), "LOOP_COUNT");
  // A delivery gap inside a candidate discards it.
  BOOST_CHECK(offer(0, false, 408).value().empty());
  auto gap = offer(1, false, 410);
  BOOST_REQUIRE(!gap);
  BOOST_CHECK_EQUAL(recovery_error_name(gap.error().error), "LOOP_INCOMPLETE");
  // The final marker may not appear before the last required report.
  BOOST_CHECK(offer(0, false, 411).value().empty());
  auto early_marker = offer(1, true, 412);
  BOOST_REQUIRE(!early_marker);
  BOOST_CHECK_EQUAL(recovery_error_name(early_marker.error().error), "LOOP_INCOMPLETE");
  // A later complete loop still succeeds after every discard.
  BOOST_CHECK(offer(0, false, 413).value().empty());
  BOOST_CHECK(offer(1, false, 414).value().empty());
  BOOST_CHECK_EQUAL(offer(2, true, 415).value().size(), 3u);
  // Abandoning the candidate leaves no staged rows behind.
  BOOST_CHECK(offer(0, false, 416).value().empty());
  BOOST_CHECK_EQUAL(harness.coordinator->definition_candidate_size(), 1u);
  harness.coordinator->abandon_definition_loop();
  BOOST_CHECK_EQUAL(harness.coordinator->definition_candidate_size(), 0u);
}

// MR-11: a complete anchored template-52 loop reconstructs independent state at the
// named cut; an unanchored loop never installs.
BOOST_AUTO_TEST_CASE(snapshot_loop_and_anchor) {
  RecoveryHarness harness;
  harness.record_definitions();
  // One snapshot loop over the three instruments, where only CL:M01 has depth.
  const auto offer = [&](std::size_t index, std::uint32_t sequence, std::uint32_t report,
                         const std::vector<SnapshotRow> &rows,
                         const std::optional<RecoveryCoordinator::IncrementalAnchor> &anchor,
                         std::uint32_t total = 3, std::uint32_t last_processed = 802,
                         std::uint64_t transact = 5000) {
    const auto &row = kLoopOrder.at(index);
    const auto bytes = datagram(
        sequence, 50, {snapshot_message(last_processed, total, row.wire, report, transact, rows)});
    const auto decoded = decode_native_datagram(bytes, c::FeedKind::snapshot);
    BOOST_REQUIRE(bool(decoded));
    const MessageKey key{{harness.run, ChannelId(kSnapshots), ChannelEpoch::make(1).value(),
                          PacketSeq::make(sequence).value()},
                         0};
    return harness.coordinator->offer_snapshot(
        std::get<NativeSnapshotRefresh>(decoded.datagram->messages.at(0).body), key, sequence,
        anchor);
  };

  const RecoveryCoordinator::IncrementalAnchor anchor{70, 0, 1};
  // A complete anchored loop: CL:M01 has report 5 with one bid, the others are
  // never-updated with no rows.
  BOOST_CHECK(offer(0, 900, 5, {{mantissa(6999), 4, 1, '0'}}, anchor).value() == std::nullopt);
  BOOST_CHECK(offer(1, 901, 0, {}, anchor).value() == std::nullopt);
  auto completed = offer(2, 902, 2, {}, anchor);
  BOOST_REQUIRE_MESSAGE(bool(completed), "anchored loop refused");
  BOOST_REQUIRE(completed.value().has_value());
  const auto candidate = *completed.value();
  // The candidate is a native SBE candidate with the anchored cut.
  BOOST_CHECK_EQUAL(snapshot_source_name(candidate.source), "NATIVE_SBE");
  BOOST_CHECK_EQUAL(candidate.cut.packet.value(), 802u);
  BOOST_CHECK_EQUAL(candidate.cut.event_ordinal, 70u);
  BOOST_CHECK_EQUAL(candidate.cut_packet_message_count, 1u);
  // Baselines cover the whole scope with zero meaning NEVER_UPDATED.
  BOOST_REQUIRE_EQUAL(candidate.baselines.size(), 3u);
  std::map<std::string, std::uint32_t> baselines;
  for (const auto &[instrument, value] : candidate.baselines)
    baselines.emplace(instrument.hex(), value);
  BOOST_CHECK_EQUAL(baselines.at(kM01), 5u);
  BOOST_CHECK_EQUAL(baselines.at(kM02), 0u);
  BOOST_CHECK_EQUAL(baselines.at(kM03), 2u);

  // Installing it reconstructs the independently expected state at that cut.
  harness.install(candidate);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy), {{6999, 4}});
  BOOST_CHECK_EQUAL(harness.store->state(id(kM01))->report_baseline->value(), 5u);
  BOOST_CHECK(!harness.store->state(id(kM02))->report_baseline.has_value());
  BOOST_CHECK_EQUAL(*harness.reducer->next_event_ordinal(), 71u);
  // Snapshot delivery ordinals are never incremental event ordinals.
  BOOST_CHECK_EQUAL(*harness.reducer->cursors(ChannelId(kIncremental))->processing_next, 803u);

  // An unanchored complete loop is a nonactionable staged candidate: it never installs.
  RecoveryHarness unanchored;
  unanchored.record_definitions();
  const auto offer_unanchored = [&](std::size_t index, std::uint32_t sequence,
                                    std::uint32_t report) {
    const auto &row = kLoopOrder.at(index);
    const auto bytes =
        datagram(sequence, 50, {snapshot_message(802, 3, row.wire, report, 5000, {})});
    const auto decoded = decode_native_datagram(bytes, c::FeedKind::snapshot);
    BOOST_REQUIRE(bool(decoded));
    const MessageKey key{{unanchored.run, ChannelId(kSnapshots), ChannelEpoch::make(1).value(),
                          PacketSeq::make(sequence).value()},
                         0};
    return unanchored.coordinator->offer_snapshot(
        std::get<NativeSnapshotRefresh>(decoded.datagram->messages.at(0).body), key, sequence,
        std::nullopt);
  };
  BOOST_CHECK(offer_unanchored(0, 900, 1).value() == std::nullopt);
  BOOST_CHECK(offer_unanchored(1, 901, 0).value() == std::nullopt);
  auto refused = offer_unanchored(2, 902, 0);
  BOOST_REQUIRE(!refused);
  BOOST_CHECK_EQUAL(recovery_error_name(refused.error().error), "UNANCHORED");
}

// MR-11: missing leading reports, a key change, a duplicate instrument, a report count
// mismatch and a report-zero instrument with positive depth never install.
BOOST_AUTO_TEST_CASE(snapshot_loop_negative_vectors) {
  const auto offer = [](RecoveryHarness &harness, std::size_t index, std::uint32_t sequence,
                        std::uint32_t report, const std::vector<SnapshotRow> &rows,
                        std::uint32_t total, std::uint32_t last_processed, std::uint64_t transact) {
    const auto &row = kLoopOrder.at(index);
    const auto bytes = datagram(
        sequence, 50, {snapshot_message(last_processed, total, row.wire, report, transact, rows)});
    const auto decoded = decode_native_datagram(bytes, c::FeedKind::snapshot);
    BOOST_REQUIRE(bool(decoded));
    const MessageKey key{{harness.run, ChannelId(kSnapshots), ChannelEpoch::make(1).value(),
                          PacketSeq::make(sequence).value()},
                         0};
    const RecoveryCoordinator::IncrementalAnchor anchor{70, 0, 1};
    return harness.coordinator->offer_snapshot(
        std::get<NativeSnapshotRefresh>(decoded.datagram->messages.at(0).body), key, sequence,
        anchor);
  };
  {
    // A missing leading report means the loop never starts, so the later reports are
    // skipped while seeking and nothing installs.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 1, 900, 1, {}, 3, 802, 5000).value() == std::nullopt);
    BOOST_CHECK(offer(harness, 2, 901, 1, {}, 3, 802, 5000).value() == std::nullopt);
    BOOST_CHECK_EQUAL(harness.coordinator->snapshot_candidate_size(), 0u);
  }
  {
    // A frozen key change before completion discards the candidate.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 0, 900, 1, {}, 3, 802, 5000).value() == std::nullopt);
    auto changed = offer(harness, 1, 901, 1, {}, 3, 802, 6000);
    BOOST_REQUIRE(!changed);
    BOOST_CHECK_EQUAL(recovery_error_name(changed.error().error), "LOOP_KEY_CHANGE");
  }
  {
    // A changed incremental packet cut is also a key change.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 0, 900, 1, {}, 3, 802, 5000).value() == std::nullopt);
    auto changed = offer(harness, 1, 901, 1, {}, 3, 803, 5000);
    BOOST_REQUIRE(!changed);
    BOOST_CHECK_EQUAL(recovery_error_name(changed.error().error), "LOOP_KEY_CHANGE");
  }
  {
    // A duplicate instrument is refused as an order violation before it can replace a
    // retained row.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 0, 900, 1, {}, 3, 802, 5000).value() == std::nullopt);
    auto duplicate = offer(harness, 0, 901, 2, {}, 3, 802, 5000);
    BOOST_REQUIRE(!duplicate);
    BOOST_CHECK_EQUAL(recovery_error_name(duplicate.error().error), "LOOP_ORDER");
  }
  {
    // A report count that disagrees with the required scope never starts a loop.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 0, 900, 1, {}, 2, 802, 5000).value() == std::nullopt);
    BOOST_CHECK_EQUAL(harness.coordinator->snapshot_candidate_size(), 0u);
  }
  {
    // A never-updated instrument carrying positive depth is refused: zero is a
    // baseline, so it cannot own a level.
    RecoveryHarness harness;
    BOOST_CHECK(offer(harness, 0, 900, 0, {{mantissa(6999), 4, 1, '0'}}, 3, 802, 5000).value() ==
                std::nullopt);
    BOOST_CHECK(offer(harness, 1, 901, 0, {}, 3, 802, 5000).value() == std::nullopt);
    auto refused = offer(harness, 2, 902, 0, {}, 3, 802, 5000);
    BOOST_REQUIRE(!refused);
    BOOST_CHECK_EQUAL(recovery_error_name(refused.error().error), "AGGREGATE_INVALID");
  }
}

// MR-13/MR-23: a validated ALRC aggregate installs once, and the specification's
// §8.1.2 "snapshot covers incremental loss" vector continues live afterwards.
BOOST_AUTO_TEST_CASE(alrc_install_and_continued_live) {
  RecoveryHarness harness;
  harness.record_definitions();
  // Establish the prior installed cut (10,0,7) with CL:M01 at report 20.
  const c::ChannelCut prior{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                            PacketSeq::make(10).value(), 0, 7};
  harness.anchor(prior, 1, {{id(kM01), 20}, {id(kM02), 0}, {id(kM03), 0}});
  // Packet 11 is missing; verified 12 and 13 are buffered. Packet 12 holds the two
  // messages of event 9 (reports 21 and 22), which the snapshot cut (12,1,9) covers in
  // full; packet 13 holds event 10 (report 23), which the snapshot does not cover. Only
  // the explicit category's last message carries its final bit (§6.4).
  const auto twelve = harness.deliver(
      datagram(12, 60,
               {book_message(0x00, {{mantissa(7000), 1, kWireM01, 21, {}, 1, 0, '0'}}),
                book_message(0x84, {{mantissa(6999), 4, kWireM01, 22, {}, 1, 1, '0'}})}),
      kIncremental);
  BOOST_CHECK(twelve.commits.empty());
  BOOST_REQUIRE_EQUAL(twelve.selections.size(), 1u);
  BOOST_CHECK(twelve.selections.front().classification == SelectionClass::future_buffered);
  const auto thirteen = harness.deliver(
      datagram(13, 70, {book_message(0x84, {{mantissa(6997), 1, kWireM01, 23, {}, 2, 0, '0'}})}),
      kIncremental);
  BOOST_CHECK(thirteen.commits.empty());

  // An authoritative aggregate at cut (12,1,9) with k=2 and CL:M01 at report 22.
  const c::ChannelCut cut{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                          PacketSeq::make(12).value(), 1, 9};
  auto attempt = harness.coordinator->begin_attempt(0, prior, harness.stamp());
  if (!attempt)
    BOOST_FAIL(std::string("attempt refused: ") + recovery_error_name(attempt.error().error));
  BOOST_CHECK_EQUAL(attempt_state_name(harness.coordinator->state()), "AWAITING");
  const std::map<std::string, std::uint32_t> baselines{{kM01, 22}, {kM02, 0}, {kM03, 0}};
  const auto document = harness.aggregate(
      baselines, cut, 2, {harness.depth_row(kM01, 22, "EXPLICIT", "BUY", 6999, 4)});
  std::optional<BaselineCandidate> candidate;
  for (const auto &reply : alrc_reply(harness, attempt.value().request, document, cut)) {
    auto offered = harness.coordinator->offer_recovery_frame(reply, harness.stamp());
    if (!offered)
      BOOST_FAIL(std::string("frame refused: ") + recovery_error_name(offered.error().error) + " " +
                 offered.error().field);
    if (offered.value())
      candidate = offered.value();
  }
  BOOST_REQUIRE(candidate.has_value());
  BOOST_CHECK_EQUAL(snapshot_source_name(candidate->source), "ALRC");
  BOOST_CHECK_EQUAL(candidate->cut_packet_message_count, 2u);
  BOOST_CHECK_EQUAL(attempt_state_name(harness.coordinator->state()), "STAGED");

  // The installation transaction replays the already buffered packet 13 itself, from
  // its original retained bytes: nothing is resent. The snapshot generation and the
  // replayed event 10 publish together as one generation after every check passed.
  const auto installed = harness.install(*candidate);
  BOOST_REQUIRE_EQUAL(installed.commits.size(), 1u);
  BOOST_CHECK_EQUAL(installed.commits.front()->cut.packet.value(), 13u);
  BOOST_CHECK_EQUAL(installed.commits.front()->cut.event_ordinal, 10u);
  // The whole owner scope's baselines were replaced, with no max(old, new) merge, and
  // the replayed successor then advanced CL:M01 from 22 to 23.
  BOOST_CHECK_EQUAL(harness.store->state(id(kM01))->report_baseline->value(), 23u);
  BOOST_CHECK(!harness.store->state(id(kM02))->report_baseline.has_value());
  // W was packet 13, so processing resumes at 14 with next event 11.
  BOOST_CHECK_EQUAL(*harness.reducer->cursors(ChannelId(kIncremental))->processing_next, 14u);
  BOOST_CHECK_EQUAL(*harness.reducer->next_event_ordinal(), 11u);
  // Receipt evidence is untouched: no receipt for packet 11 is invented.
  BOOST_CHECK_EQUAL(harness.reducer->cursors(ChannelId(kIncremental))->received_prefix, 0u);
  // Depth is the aggregate's full replacement plus the replayed rank-2 insert.
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6997, 1}});
  // A successful installation resets the episode counter.
  BOOST_CHECK_EQUAL(harness.coordinator->attempts_used(), 0u);

  // Live packet 14 commits event 11 with report 24 exactly once.
  const auto fourteen = harness.deliver(
      datagram(14, 90, {book_message(0x84, {{mantissa(6996), 1, kWireM01, 24, {}, 3, 0, '0'}})}),
      kIncremental);
  BOOST_REQUIRE_EQUAL(fourteen.commits.size(), 1u);
  BOOST_CHECK_EQUAL(fourteen.commits.front()->cut.event_ordinal, 11u);
  BOOST_CHECK_EQUAL(harness.store->state(id(kM01))->report_baseline->value(), 24u);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6999, 4}, {6997, 1}, {6996, 1}});
  // The state cut reached packet 14 while the received prefix remains broken.
  BOOST_CHECK_EQUAL(harness.reducer->committed_cut()->packet.value(), 14u);
  BOOST_CHECK_EQUAL(harness.reducer->cursors(ChannelId(kIncremental))->received_prefix, 0u);
}

// MR-13: the ALRC failure matrix. Every malformed or inconsistent reply refuses and no
// rejected candidate publishes any state.
BOOST_AUTO_TEST_CASE(alrc_failure_matrix) {
  const c::ChannelCut cut{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                          PacketSeq::make(802).value(), 0, 70};
  const std::map<std::string, std::uint32_t> baselines{{kM01, 0}, {kM02, 0}, {kM03, 0}};

  // A Complete that arrives before a missing chunk does not install: arrival order is
  // not completeness.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate(baselines, cut, 1);
    const w::ChannelCut wire_cut{kIncremental, 1, 802, 0, 70};
    const auto hash = sha256(document).bytes;
    const auto snapshot = InstrumentId::generated(1, 55).value().bytes();
    // Declare two chunks but send only the first, then Complete.
    const auto half = document.substr(0, document.size() / 2);
    auto first = harness.coordinator->offer_recovery_frame(
        harness.frame(
            attempt.value().request,
            w::SnapshotChunk{snapshot, wire_cut, 0, 2, hash, {{half.begin(), half.end()}}}),
        harness.stamp());
    BOOST_REQUIRE(bool(first));
    BOOST_CHECK(!first.value().has_value());
    auto complete = harness.coordinator->offer_recovery_frame(
        harness.frame(attempt.value().request, w::SnapshotComplete{snapshot, wire_cut, hash}),
        harness.stamp());
    BOOST_REQUIRE(!complete);
    // Nothing installed and the store is still unanchored.
    BOOST_CHECK(!harness.reducer->next_event_ordinal().has_value());
  }
  // A conflicting duplicate chunk aborts the attempt.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate(baselines, cut, 1);
    const w::ChannelCut wire_cut{kIncremental, 1, 802, 0, 70};
    const auto hash = sha256(document).bytes;
    const auto snapshot = InstrumentId::generated(1, 55).value().bytes();
    BOOST_REQUIRE(bool(harness.coordinator->offer_recovery_frame(
        harness.frame(
            attempt.value().request,
            w::SnapshotChunk{
                snapshot, wire_cut, 0, 2, hash, {{document.begin(), document.begin() + 10}}}),
        harness.stamp())));
    auto conflicting = harness.coordinator->offer_recovery_frame(
        harness.frame(
            attempt.value().request,
            w::SnapshotChunk{
                snapshot, wire_cut, 0, 2, hash, {{document.begin() + 1, document.begin() + 11}}}),
        harness.stamp());
    BOOST_REQUIRE(!conflicting);
    BOOST_CHECK_EQUAL(recovery_error_name(conflicting.error().error), "CHUNK_CONFLICT");
  }
  // A wrong whole hash fails on assembly, never on arrival.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate(baselines, cut, 1);
    const w::ChannelCut wire_cut{kIncremental, 1, 802, 0, 70};
    const auto wrong = sha256(document + "x").bytes;
    const auto snapshot = InstrumentId::generated(1, 55).value().bytes();
    BOOST_REQUIRE(bool(harness.coordinator->offer_recovery_frame(
        harness.frame(attempt.value().request,
                      w::SnapshotChunk{
                          snapshot, wire_cut, 0, 1, wrong, {{document.begin(), document.end()}}}),
        harness.stamp())));
    auto complete = harness.coordinator->offer_recovery_frame(
        harness.frame(attempt.value().request, w::SnapshotComplete{snapshot, wire_cut, wrong}),
        harness.stamp());
    BOOST_REQUIRE(!complete);
    BOOST_CHECK_EQUAL(recovery_error_name(complete.error().error), "HASH_MISMATCH");
  }
  // A reply naming another request identity is a stale observation.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate(baselines, cut, 1);
    const w::ChannelCut wire_cut{kIncremental, 1, 802, 0, 70};
    const auto hash = sha256(document).bytes;
    const auto snapshot = InstrumentId::generated(1, 55).value().bytes();
    auto stale = harness.coordinator->offer_recovery_frame(
        harness.frame(
            CommandId::generated(3, 99).value(),
            w::SnapshotChunk{snapshot, wire_cut, 0, 1, hash, {{document.begin(), document.end()}}}),
        harness.stamp());
    BOOST_REQUIRE(!stale);
    BOOST_CHECK_EQUAL(recovery_error_name(stale.error().error), "STALE_REPLY");
  }
  // An aggregate whose scope is not the full owner allowlist is refused.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    auto document = harness.aggregate(baselines, cut, 1);
    // Drop the last baseline row, leaving two of three instruments in scope.
    const auto marker = document.find("\"native_report_baselines\":[");
    BOOST_REQUIRE(marker != std::string::npos);
    const auto last = document.rfind("},{", document.size());
    BOOST_REQUIRE(last != std::string::npos && last > marker);
    const auto close = document.find(']', last);
    document.erase(last + 1, close - last - 1);
    std::optional<BaselineCandidate> candidate;
    bool refused = false;
    for (const auto &reply : alrc_reply(harness, attempt.value().request, document, cut)) {
      auto offered = harness.coordinator->offer_recovery_frame(reply, harness.stamp());
      if (!offered) {
        refused = true;
        break;
      }
      if (offered.value())
        candidate = offered.value();
    }
    BOOST_CHECK(refused);
    BOOST_CHECK(!candidate.has_value());
  }
  // A wrong admitted context hash is refused by the trusted validator.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document =
        harness.aggregate(baselines, cut, 1, {}, {}, {{"catalog_hash", quoted(hash_text('9'))}});
    bool refused = false;
    for (const auto &reply : alrc_reply(harness, attempt.value().request, document, cut))
      if (!harness.coordinator->offer_recovery_frame(reply, harness.stamp())) {
        refused = true;
        break;
      }
    BOOST_CHECK(refused);
  }
  // A cut whose message ordinal is not inside its message count is refused.
  {
    RecoveryHarness harness;
    const c::ChannelCut interior{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                                 PacketSeq::make(802).value(), 1, 70};
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate(baselines, interior, 1);
    bool refused = false;
    for (const auto &reply : alrc_reply(harness, attempt.value().request, document, interior))
      if (!harness.coordinator->offer_recovery_frame(reply, harness.stamp())) {
        refused = true;
        break;
      }
    BOOST_CHECK(refused);
  }
  // Malformed carrier bytes are a framing failure before anything is allocated.
  {
    RecoveryHarness harness;
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const std::vector<std::uint8_t> garbage(80, 0x5a);
    auto refused = harness.coordinator->offer_recovery_frame(garbage, harness.stamp());
    BOOST_REQUIRE(!refused);
    BOOST_CHECK_EQUAL(recovery_error_name(refused.error().error), "FRAMING");
  }
}

// MR-13: the fixed attempt deadline, the two retry delays and the explicit FAILED state
// after exhaustion occur exactly as specified.
BOOST_AUTO_TEST_CASE(attempt_deadline_and_retry_policy) {
  RecoveryHarness harness;
  const auto limits = RecoveryCoordinator::Limits{};
  // Attempt one: the deadline is the fixed total, measured from the attempt's start.
  auto first = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
  BOOST_REQUIRE(bool(first));
  BOOST_CHECK_EQUAL(first.value().deadline.value_ns,
                    harness.now_ns - 1000 + static_cast<std::int64_t>(limits.recovery_attempt_ns));
  // Only one installing attempt per owner is active.
  auto concurrent = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
  BOOST_REQUIRE(!concurrent);
  BOOST_CHECK_EQUAL(recovery_error_name(concurrent.error().error), "STALE_REPLY");
  // Progress does not extend the deadline: a frame after it fails the attempt.
  const c::ChannelCut cut{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                          PacketSeq::make(802).value(), 0, 70};
  auto late = harness.stamp();
  late.value_ns = first.value().deadline.value_ns + 1;
  const auto document = harness.aggregate({{kM01, 0}, {kM02, 0}, {kM03, 0}}, cut, 1);
  auto expired = harness.coordinator->offer_recovery_frame(
      alrc_reply(harness, first.value().request, document, cut).front(), late);
  BOOST_REQUIRE(!expired);
  BOOST_CHECK_EQUAL(recovery_error_name(expired.error().error), "ATTEMPT_TIMEOUT");

  // The first retry uses the first delay, the second uses the second, and the third
  // failure exhausts the episode.
  const auto first_delay = harness.coordinator->expire_attempt();
  BOOST_REQUIRE(first_delay.has_value());
  BOOST_CHECK_EQUAL(*first_delay, limits.retry_backoff_ns[0]);
  auto second = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
  BOOST_REQUIRE(bool(second));
  const auto second_delay = harness.coordinator->expire_attempt();
  BOOST_REQUIRE(second_delay.has_value());
  BOOST_CHECK_EQUAL(*second_delay, limits.retry_backoff_ns[1]);
  auto third = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
  BOOST_REQUIRE(bool(third));
  BOOST_CHECK_EQUAL(harness.coordinator->attempts_used(), 3u);
  // After the third failure the episode is exhausted: there is no fourth automatic
  // attempt and the owner must restart the synchronization episode explicitly.
  BOOST_CHECK(!harness.coordinator->expire_attempt().has_value());
  BOOST_CHECK_EQUAL(attempt_state_name(harness.coordinator->state()), "EXHAUSTED");
  auto fourth = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
  BOOST_REQUIRE(!fourth);
  BOOST_CHECK_EQUAL(recovery_error_name(fourth.error().error), "ATTEMPTS_EXHAUSTED");
}

// MR-12: mode V1 cannot install an ALRC aggregate, and mode V2 without its aggregate
// contract fails admission rather than degrading to V1.
BOOST_AUTO_TEST_CASE(recovery_mode_gate) {
  // Mode V2 with no aggregate contract available refuses at construction.
  {
    auto resolver_owner = NativeReferenceResolver::OwnerBinding{};
    resolver_owner.incremental = ChannelId(kIncremental);
    resolver_owner.segment = SegmentId(1);
    resolver_owner.allowlist = {id(kM01)};
    auto resolver =
        NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {resolver_owner}, {});
    BOOST_REQUIRE(bool(resolver));
    auto refused = RecoveryCoordinator::create(
        resolver.value(), ChannelId(kIncremental), ChannelEpoch::make(1).value(),
        RunId::generated(9, 1).value(), c::NativeRecoveryMode::lab_alrc_native_cut_v2, false,
        w::NativeSnapshotContext{}, RecoveryCoordinator::Limits{}, 5);
    BOOST_REQUIRE(!refused);
    BOOST_CHECK_EQUAL(recovery_error_name(refused.error().error), "RECOVERY_CONTRACT_UNAVAILABLE");
  }
  // Mode V1 assembles the reply but refuses to install it, because the legacy aggregate
  // cannot represent a never-updated instrument. That is the B1 gate, not a bypass.
  {
    RecoveryHarness harness(c::NativeRecoveryMode::lab_alrc_native_cut_v1, true);
    const c::ChannelCut cut{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                            PacketSeq::make(802).value(), 0, 70};
    auto attempt = harness.coordinator->begin_attempt(0, std::nullopt, harness.stamp());
    BOOST_REQUIRE(bool(attempt));
    const auto document = harness.aggregate({{kM01, 0}, {kM02, 0}, {kM03, 0}}, cut, 1);
    bool refused = false;
    for (const auto &reply : alrc_reply(harness, attempt.value().request, document, cut)) {
      auto offered = harness.coordinator->offer_recovery_frame(reply, harness.stamp());
      if (!offered) {
        BOOST_CHECK_EQUAL(recovery_error_name(offered.error().error),
                          "RECOVERY_CONTRACT_UNAVAILABLE");
        refused = true;
        break;
      }
    }
    BOOST_CHECK(refused);
    BOOST_CHECK(!harness.reducer->next_event_ordinal().has_value());
  }
}

// MR-23/§8.1: the interior-cut vector. Cut (10,1,7) with k=3 keeps packet 10 and applies
// only its uncovered suffix, from the bytes already retained before installation.
BOOST_AUTO_TEST_CASE(interior_cut_installation) {
  RecoveryHarness harness;
  harness.record_definitions();
  // Packet 10 carries three messages: ordinals 0 and 1 are covered by the snapshot and
  // only ordinal 2 opens event 8 with CL:M01 report 21; packet 11 completes event 8.
  // Both arrive before any baseline exists, so they are retained as successors. Only each
  // event's last explicit message carries the category's final bit (§6.4).
  const auto retained =
      datagram(10, 50,
               {book_message(0x00, {{mantissa(7000), 9, kWireM01, 18, {}, 1, 0, '0'}}),
                book_message(0x84, {{mantissa(6999), 9, kWireM01, 19, {}, 2, 0, '0'}}),
                book_message(0x00, {{mantissa(6998), 3, kWireM01, 21, {}, 1, 0, '0'}})});
  BOOST_CHECK(harness.deliver(retained, kIncremental).commits.empty());
  BOOST_CHECK(harness
                  .deliver(datagram(11, 60,
                                    {book_message(
                                        0x84, {{mantissa(6997), 1, kWireM01, 22, {}, 2, 0, '0'}})}),
                           kIncremental)
                  .commits.empty());

  const c::ChannelCut interior{ChannelId(kIncremental), ChannelEpoch::make(1).value(),
                               PacketSeq::make(10).value(), 1, 7};
  BaselineCandidate candidate;
  candidate.source = SnapshotSource::alrc;
  candidate.attempt = c::AttemptId::generated(9, 501).value();
  candidate.snapshot = c::SnapshotId::generated(9, 501).value();
  candidate.snapshot_sha256 = sha256("interior-cut");
  candidate.cut = interior;
  // k = 3 is strictly greater than m + 1, so only ordinal 2 of packet 10 may be applied.
  candidate.cut_packet_message_count = 3;
  candidate.baselines = {{id(kM01), 20}, {id(kM02), 0}, {id(kM03), 0}};
  std::sort(candidate.baselines.begin(), candidate.baselines.end(),
            [](const auto &a, const auto &b) { return a.first < b.first; });
  const auto installed = harness.install(candidate);
  // The suffix of packet 10 and packet 11 replayed inside the transaction: event 8
  // published together with the snapshot, and nothing was resent.
  BOOST_REQUIRE_EQUAL(installed.commits.size(), 1u);
  BOOST_CHECK_EQUAL(installed.commits.front()->cut.event_ordinal, 8u);
  BOOST_CHECK_EQUAL(installed.commits.front()->cut.packet.value(), 11u);
  const auto *cursors = harness.reducer->cursors(ChannelId(kIncremental));
  BOOST_REQUIRE(cursors != nullptr);
  BOOST_CHECK_EQUAL(*cursors->processing_next, 12u);
  BOOST_CHECK(!cursors->cut_packet_suffix_next.has_value());
  BOOST_CHECK_EQUAL(*harness.reducer->next_event_ordinal(), 9u);
  // Exactly the suffix rows applied: reports 21 and 22 over the baseline of 20. The
  // covered rows (reports 18 and 19, levels 7000 and 6999) never appear.
  BOOST_CHECK_EQUAL(harness.store->state(id(kM01))->report_baseline->value(), 22u);
  expect_levels(harness.side(kM01, c::BookDomain::explicit_book, Side::buy),
                {{6998, 3}, {6997, 1}});
}
