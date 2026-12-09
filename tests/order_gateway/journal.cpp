// Gateway journal recorder tests (proposed GatewayJournalInput/1, spec §15.3).
//
// Purpose
//   Record a real loopback round trip (scripted peer) and check that the journal holds
//   gap-free sequences, every received frame's exact bytes and SHA-256, the order's
//   transport outcome with its exact range, the report and the readiness transitions;
//   that core decisions (authorization, fence request, snapshot install) are recorded;
//   that hash-only policy redacts raw bytes; and that a full ring drops and latches
//   instead of blocking. Registry/file-kind registration is out of scope (external).
#define BOOST_TEST_MODULE AtlasOrderGatewayJournal
#include <boost/test/included/unit_test.hpp>
// The included Boost.Test implementation comes first; the harness uses its macros.
#include "harness.hpp"
#include <atlas/order_gateway/journal.hpp>

using namespace atlas;
using namespace atlas::order_gateway;
using test::Harness;
using test::Millis;
using test::now_ns;
using Lifecycle = wire::GatewayLifecycleCode;

BOOST_AUTO_TEST_CASE(round_trip_is_journaled_with_exact_raw_evidence) {
  Harness h;
  JournalRecorder journal(*h.settings);
  h.establish();
  journal.on_authorization(1, h.view(), now_ns());
  auto request = h.request();
  BOOST_TEST_REQUIRE((h.client->try_submit(request, now_ns()) == EnqueueResult::accepted_to_lane));
  BOOST_TEST_REQUIRE(h.read_command().has_value());
  BOOST_TEST_REQUIRE(h.wait_for([](const ClientEvent &e) {
                        return e.kind == ClientEventKind::transport_outcome &&
                               (e.flags & kFlagFinal);
                      }).has_value());
  h.send(test::report(1, request.order.child_id, Lifecycle::accepted_value));
  BOOST_TEST_REQUIRE(h.wait_kind(ClientEventKind::report).has_value());
  for (const auto &e : h.events)
    journal.on_event(e, now_ns());
  std::vector<JournalRecord> records;
  journal.drain(records, 100000);
  BOOST_TEST_REQUIRE(!records.empty());
  for (std::size_t k = 0; k < records.size(); ++k)
    BOOST_TEST(records[k].sequence == k + 1); // gap-free
  bool raw_ready = false, outcome = false, report = false, ready_new = false, authorization = false;
  for (const auto &r : records) {
    if (r.kind == JournalKind::raw_frame) {
      BOOST_TEST(r.raw.size() == r.payload_length);
      BOOST_TEST(
          (r.payload_hash ==
           sha256(std::string_view(reinterpret_cast<const char *>(r.raw.data()), r.raw.size()))));
      raw_ready = raw_ready || test::decode(r.raw).wire_sequence == 0;
    }
    if (r.kind == JournalKind::outcome && r.attempt == request.attempt.bytes()) {
      outcome = r.outcome_kind ==
                    static_cast<std::uint8_t>(contracts::TransportOutcomeKind::frame_submitted) &&
                r.stream_end > r.stream_begin;
    }
    report = report || (r.kind == JournalKind::report && r.sequence_number == 1u);
    ready_new =
        ready_new || (r.kind == JournalKind::readiness && r.state == SessionState::ready_new);
    authorization = authorization || r.kind == JournalKind::authorization;
    BOOST_TEST((r.run == h.settings->run_id));
  }
  BOOST_TEST(raw_ready);
  BOOST_TEST(outcome);
  BOOST_TEST(report);
  BOOST_TEST(ready_new);
  BOOST_TEST(authorization);
  // The diagnostic line is canonical JSON naming the proposed schema.
  const auto line = JournalRecorder::to_json_line(records.front());
  BOOST_TEST(line.find("\"schema\":\"atlas-gateway-journal-input/1\"") != std::string::npos);
  BOOST_TEST(line.find(' ') == std::string::npos);
  BOOST_TEST(h.stop().retired);
}

BOOST_AUTO_TEST_CASE(hash_only_policy_redacts_raw_bytes) {
  const auto settings = test::admitted(test::binding({1}));
  JournalRecorder journal(settings, 16, JournalRecorder::RawPolicy::hash_only);
  ClientEvent e;
  e.kind = ClientEventKind::frame_observed;
  e.raw = wire::Bytes{1, 2, 3, 4};
  journal.on_event(e, 5);
  std::vector<JournalRecord> records;
  BOOST_TEST_REQUIRE(journal.drain(records, 10) == 1u);
  BOOST_TEST(records[0].raw.empty());
  BOOST_TEST(records[0].raw_redacted);
  BOOST_TEST(records[0].payload_length == 4u);
  BOOST_TEST((records[0].payload_hash == sha256(std::string_view("\x01\x02\x03\x04", 4))));
}

BOOST_AUTO_TEST_CASE(full_ring_drops_and_latches_without_blocking) {
  const auto settings = test::admitted(test::binding({1}));
  JournalRecorder journal(settings, 3);
  for (int k = 0; k < 5; ++k)
    journal.on_fence_request(static_cast<std::uint64_t>(k + 1), FenceScope{true, 0, 0}, k);
  BOOST_TEST(journal.size() == 3u);
  BOOST_TEST(journal.dropped() == 2u);
  BOOST_TEST(journal.overflowed());
  wire::RecoveryCut cut;
  cut.included_report_seq = 9;
  std::vector<JournalRecord> records;
  journal.drain(records, 10);
  journal.on_snapshot_install(0, cut, false, 6);
  journal.drain(records, 10);
  BOOST_TEST_REQUIRE(records.size() == 4u);
  BOOST_TEST((records.back().kind == JournalKind::snapshot_install));
  BOOST_TEST((records.back().reason == Reason::identity_mismatch));
  BOOST_TEST(records.back().sequence == 4u); // dropped records never consumed a sequence
}
