// Session reducer tests: handshake validation, sequencing, reconciliation, recovery,
// integrity and core timers (spec §§7, 11, 12.2).
//
// Purpose
//   Drive the pure core-side reducer with frames encoded by the shared codec and check
//   its outputs: Ready identity/limit validation; ordered exactly-once delivery across
//   live frames and replay; sparse replay coverage; empty replay → snapshot; integrity
//   conflicts; the fixed recovery-episode deadline; resume only after explicit core
//   authorization; and child report deadlines that propose status (never resolve).
//
// Ownership
//   Settings come from admission of the committed shared bundle.
#define BOOST_TEST_MODULE AtlasOrderGatewaySession
#include "support.hpp"
#include <atlas/order_gateway/session.hpp>
#include <boost/test/included/unit_test.hpp>

using namespace atlas;
using namespace atlas::order_gateway;
using Lifecycle = wire::GatewayLifecycleCode;

namespace {

struct Fixture {
  ClientSettings client = test::admitted(test::binding({1}));
  const SessionSettings &session = client.sessions.at(0);
  SessionReducer reducer{session, client, 11};
  std::vector<SessionOutput> outputs;
  std::uint64_t incarnation = 1;

  // Deliver Ready for incarnation `incarnation`.
  void ready(std::uint64_t next_command, std::uint64_t latest_report, std::int64_t now = 0) {
    reducer.on_connected(incarnation, now);
    const auto bytes = test::frame(
        session, 1, 0, test::ready(session, client.deadlines, next_command, latest_report));
    reducer.on_ready(test::decode(bytes), incarnation, next_command - 1, now);
    collect();
  }
  // Deliver one positive frame.
  void frame(std::uint64_t sequence, wire::GatewayPayload payload, std::int64_t now = 0,
             std::uint32_t flags = 0) {
    const auto bytes = test::frame(session, 1, sequence, std::move(payload));
    reducer.on_frame(test::decode(bytes), bytes, incarnation, flags, now);
    collect();
  }
  void collect() {
    for (auto &out : reducer.drain())
      outputs.push_back(std::move(out));
  }
  std::vector<SessionOutput> take(OutputKind kind) {
    std::vector<SessionOutput> matched, rest;
    for (auto &out : outputs)
      (out.kind == kind ? matched : rest).push_back(std::move(out));
    outputs.swap(rest);
    return matched;
  }
  // Reports delivered so far, in order.
  std::vector<std::uint64_t> delivered() {
    std::vector<std::uint64_t> sequences;
    for (const auto &out : take(OutputKind::report))
      sequences.push_back(out.original_sequence);
    return sequences;
  }
  // Ready with nothing outstanding, authorized for new orders.
  void establish() {
    ready(1, 0);
    BOOST_TEST_REQUIRE(take(OutputKind::reconciliation_complete).size() == 1u);
    BOOST_TEST_REQUIRE(reducer.authorize_resume(0));
    BOOST_TEST_REQUIRE((reducer.state() == SessionState::ready_new));
  }
};

} // namespace

BOOST_AUTO_TEST_CASE(ready_validation_rejects_identity_and_limit_mismatch) {
  Fixture f;
  const auto &d = f.client.deadlines;
  const auto check = [&](wire::SessionReady r, std::uint64_t sequence = 0, std::uint64_t epoch = 1,
                         std::uint64_t frontier = 0) {
    return validate_ready(f.session, d, test::decode(test::frame(f.session, epoch, sequence, r)),
                          frontier);
  };
  const auto good = test::ready(f.session, d, 1, 0);
  BOOST_TEST((check(good) == Reason::none));
  // (A positive-sequence Ready cannot even be encoded or decoded by the shared codec.)
  BOOST_TEST((check(good, 0, 2) != Reason::none)); // epoch must equal the manifest's
  auto account = good;
  account.account_id = test::id(31337);
  BOOST_TEST((check(account) != Reason::none));
  auto capability = good;
  capability.capabilities_hash[0] ^= 1;
  BOOST_TEST((check(capability) != Reason::none));
  auto heartbeat = good;
  heartbeat.limits.missed_intervals = 4;
  BOOST_TEST((check(heartbeat) != Reason::none));
  // (max_frame_bytes outside 44..65536 is already refused by the shared codec.)
  auto interval = good;
  interval.limits.heartbeat_interval_ns += 1;
  BOOST_TEST((check(interval) != Reason::none));
  // next_command_seq beyond what this client ever assigned is impossible.
  auto ahead = good;
  ahead.next_command_seq = 11; // boundary: frontier + 1
  BOOST_TEST((check(ahead, 0, 1, 10) == Reason::none));
  BOOST_TEST((check(ahead, 0, 1, 5) != Reason::none));
}

BOOST_AUTO_TEST_CASE(fresh_session_requires_explicit_resume) {
  Fixture f;
  f.ready(1, 0);
  BOOST_TEST((f.reducer.state() == SessionState::reconciling));
  BOOST_TEST(!f.reducer.new_orders_permitted());
  BOOST_TEST(f.take(OutputKind::reconciliation_complete).size() == 1u);
  BOOST_TEST(f.reducer.authorize_resume(0));
  BOOST_TEST(f.reducer.new_orders_permitted());
  // A second authorization without a new episode is refused.
  BOOST_TEST(!f.reducer.authorize_resume(0));
}

BOOST_AUTO_TEST_CASE(in_order_reports_deliver_exactly_once) {
  Fixture f;
  f.establish();
  const auto child = test::id(50);
  f.frame(1, test::report(1, child, Lifecycle::accepted_value));
  f.frame(2, test::report(2, child, Lifecycle::terminal_value));
  BOOST_TEST((f.delivered() == std::vector<std::uint64_t>{1, 2}));
  // A physical duplicate with identical bytes is evidence only.
  f.frame(2, test::report(2, child, Lifecycle::terminal_value));
  BOOST_TEST(f.delivered().empty());
  BOOST_TEST(f.take(OutputKind::duplicate_observed).size() == 1u);
  BOOST_TEST(f.reducer.ack_applied(2));
  BOOST_TEST(f.reducer.core_applied() == 2u);
  BOOST_TEST(!f.reducer.ack_applied(3)); // cannot apply beyond delivered
}

BOOST_AUTO_TEST_CASE(gap_requests_replay_and_delivers_in_order) {
  Fixture f;
  f.establish();
  const auto child = test::id(60);
  f.frame(1, test::report(1, child, Lifecycle::accepted_value));
  // Sequence 2 is missing: 3 is buffered, new orders stop, replay of exactly [2,2].
  f.frame(3, test::report(3, child, Lifecycle::working_value));
  BOOST_TEST((f.delivered() == std::vector<std::uint64_t>{1}));
  BOOST_TEST(!f.reducer.new_orders_permitted());
  auto proposals = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(proposals.size() == 1u);
  BOOST_TEST((proposals[0].control == ControlKind::replay));
  BOOST_TEST(proposals[0].first == 2u);
  BOOST_TEST(proposals[0].last == 2u);
  // The replay batch carries the missing original exactly as first emitted.
  const auto original =
      test::frame(f.session, 1, 2, test::report(2, child, Lifecycle::working_value));
  wire::ReplayBatch batch;
  batch.request_id = proposals[0].request_id;
  batch.first_original_seq = 2;
  batch.last_original_seq = 2;
  batch.records.value.push_back(
      wire::OriginalReport{2, 9, {wire::Bytes(original.begin() + kHeaderBytes, original.end())}});
  batch.complete = true;
  f.frame(4, batch);
  BOOST_TEST((f.delivered() == std::vector<std::uint64_t>{2, 3}));
  // Reconciliation completes only after the core applied everything delivered.
  BOOST_TEST(f.take(OutputKind::reconciliation_complete).empty());
  BOOST_TEST(f.reducer.ack_applied(3));
  f.reducer.tick(1);
  f.frame(5, wire::Heartbeat{1, std::nullopt});
  BOOST_TEST(f.take(OutputKind::reconciliation_complete).size() == 1u);
  BOOST_TEST(f.reducer.authorize_resume(1));
}

BOOST_AUTO_TEST_CASE(empty_replay_rejection_requires_account_snapshot) {
  Fixture f;
  f.establish();
  f.frame(2, test::report(2, test::id(70), Lifecycle::accepted_value));
  auto proposals = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(proposals.size() == 1u);
  wire::Reject reject;
  reject.request_id = proposals[0].request_id;
  reject.reason = 1;
  f.frame(3, reject);
  // An empty replay proves nothing: the reducer asks for the account snapshot.
  auto snapshot = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(snapshot.size() == 1u);
  BOOST_TEST((snapshot[0].control == ControlKind::account_snapshot));
  BOOST_TEST(f.reducer.snapshot_active());
  BOOST_TEST(!f.reducer.new_orders_permitted());
}

BOOST_AUTO_TEST_CASE(conflicting_original_content_fails_the_session) {
  Fixture f;
  f.establish();
  const auto child = test::id(80);
  f.frame(1, test::report(1, child, Lifecycle::accepted_value));
  f.frame(1, test::report(1, child, Lifecycle::working_value));
  BOOST_TEST((f.reducer.state() == SessionState::failed));
  BOOST_TEST(!f.take(OutputKind::fault).empty());
}

BOOST_AUTO_TEST_CASE(recovery_episode_deadline_is_fixed) {
  Fixture f;
  f.establish();
  const auto episode = f.client.deadlines.recovery_episode_ns;
  f.frame(3, test::report(3, test::id(90), Lifecycle::accepted_value), 1000);
  BOOST_TEST(f.reducer.replay_active());
  // A reconnect does not renew the episode deadline.
  f.reducer.on_closed(Reason::peer_closed, true, false, false, f.incarnation, 2000);
  f.incarnation = 2;
  f.ready(1, 3, 3000);
  f.reducer.tick(1000 + episode - 1);
  f.collect();
  BOOST_TEST(f.take(OutputKind::deadline_fired).empty());
  f.reducer.tick(1000 + episode);
  f.collect();
  const auto fired = f.take(OutputKind::deadline_fired);
  BOOST_TEST_REQUIRE(fired.size() == 1u);
  BOOST_TEST((fired[0].reason == Reason::recovery_exhausted));
  BOOST_TEST((f.reducer.state() == SessionState::blocked_reconciliation));
}

BOOST_AUTO_TEST_CASE(report_deadlines_propose_status_without_resolving) {
  Fixture f;
  f.establish();
  const auto child = test::id(100);
  const auto first = f.client.deadlines.first_report_ns;
  f.reducer.on_submitted(child, 0);
  f.reducer.tick(first - 1);
  f.collect();
  BOOST_TEST(f.take(OutputKind::deadline_fired).empty());
  f.reducer.tick(first);
  f.collect();
  BOOST_TEST(f.take(OutputKind::deadline_fired).size() == 1u);
  auto status = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(status.size() == 1u);
  BOOST_TEST((status[0].control == ControlKind::status));
  BOOST_TEST((status[0].child_id == child));
  // A report applied before the submission outcome arrives never arms a deadline.
  const auto early = test::id(101);
  f.frame(1, test::report(1, early, Lifecycle::terminal_value));
  f.reducer.on_submitted(early, 10);
  f.reducer.tick(10 + first);
  f.collect();
  BOOST_TEST(f.take(OutputKind::deadline_fired).empty());
}

BOOST_AUTO_TEST_CASE(close_moves_to_backoff_or_failed) {
  Fixture f;
  f.establish();
  f.reducer.on_closed(Reason::peer_closed, true, false, false, f.incarnation, 0);
  BOOST_TEST((f.reducer.state() == SessionState::backoff));
  BOOST_TEST(!f.reducer.new_orders_permitted());
  // A close from an older incarnation never changes the current state.
  Fixture g;
  g.establish();
  g.reducer.on_closed(Reason::identity_mismatch, false, true, false, 99, 0);
  BOOST_TEST((g.reducer.state() == SessionState::ready_new));
  g.reducer.on_closed(Reason::identity_mismatch, false, true, false, g.incarnation, 0);
  BOOST_TEST((g.reducer.state() == SessionState::failed));
}

// ---------------------------------------------------------------------------------------
// Account snapshot staging and installation (spec §12.2, §12.3)
// ---------------------------------------------------------------------------------------

namespace {

// Drive a session into SNAPSHOT_PENDING: report 2 arrives with 1 missing, the replay is
// refused, so the reducer asks for the account snapshot. Returns the snapshot request.
wire::Id enter_snapshot(Fixture &f) {
  f.establish();
  f.frame(2, test::report(2, test::id(70), Lifecycle::accepted_value));
  auto replay = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(replay.size() == 1u);
  wire::Reject reject;
  reject.request_id = replay[0].request_id;
  reject.reason = 1;
  f.frame(3, reject);
  auto snapshot = f.take(OutputKind::propose_control);
  BOOST_TEST_REQUIRE(snapshot.size() == 1u);
  BOOST_TEST_REQUIRE((snapshot[0].control == ControlKind::account_snapshot));
  return snapshot[0].request_id;
}

// The cut a valid snapshot of the fixture's session names.
wire::RecoveryCut cut_for(const Fixture &f) {
  wire::RecoveryCut cut;
  cut.session_id = f.session.session_id;
  cut.session_epoch = 1;
  cut.applied_command_seq = 0;
  cut.included_report_seq = 2;
  cut.account_revision = 7;
  return cut;
}

// Stage a complete, valid snapshot candidate for `cut` at wire sequence `sequence`.
void stage(Fixture &f, const wire::Id &request, const wire::RecoveryCut &cut,
           std::uint64_t sequence) {
  const auto json = test::account_snapshot_json(f.client, f.session, cut);
  // Independent check of the fixture itself against the shared validator.
  const wire::Bytes bytes(json.begin(), json.end());
  BOOST_TEST_REQUIRE(bool(wire::validate_account_snapshot(bytes, f.client.run_id, cut)));
  f.frame(sequence, test::snapshot_chunk(request, test::id(5150), cut, json));
}

} // namespace

BOOST_AUTO_TEST_CASE(snapshot_install_requires_every_cut_field) {
  // Each field of the RecoveryCut is identity: a mismatch in any single one is refused
  // without changing state or discarding the staged candidate.
  using Mutate = void (*)(wire::RecoveryCut &);
  const std::pair<const char *, Mutate> fields[] = {
      {"session_id", [](wire::RecoveryCut &c) { c.session_id[0] ^= 0xff; }},
      {"session_epoch", [](wire::RecoveryCut &c) { ++c.session_epoch; }},
      {"applied_command_seq", [](wire::RecoveryCut &c) { ++c.applied_command_seq; }},
      {"included_report_seq", [](wire::RecoveryCut &c) { ++c.included_report_seq; }},
      {"account_revision", [](wire::RecoveryCut &c) { ++c.account_revision; }},
  };
  for (const auto &[name, mutate] : fields) {
    BOOST_TEST_CONTEXT("field " << name) {
      Fixture f;
      const auto request = enter_snapshot(f);
      const auto cut = cut_for(f);
      stage(f, request, cut, 4);
      const auto candidates = f.take(OutputKind::recovery_candidate);
      BOOST_TEST_REQUIRE(candidates.size() == 1u);
      BOOST_TEST_REQUIRE(f.reducer.staged_cut().has_value());
      auto wrong = cut;
      mutate(wrong);
      BOOST_TEST(!f.reducer.install_snapshot(wrong, 0));
      f.collect();
      // Nothing changed: still pending, same staged cut, nothing delivered.
      BOOST_TEST((f.reducer.state() == SessionState::snapshot_pending));
      BOOST_TEST_REQUIRE(f.reducer.staged_cut().has_value());
      BOOST_TEST(same_recovery_cut(*f.reducer.staged_cut(), cut));
      BOOST_TEST(f.delivered().empty());
      // The valid candidate is still installable with the exact cut.
      BOOST_TEST(f.reducer.install_snapshot(cut, 0));
      BOOST_TEST(!f.reducer.snapshot_active());
    }
  }
}

BOOST_AUTO_TEST_CASE(snapshot_install_applies_successors_once_and_drops_included) {
  Fixture f;
  const auto request = enter_snapshot(f);
  // A successor report arrives while the snapshot is pending: retained, not delivered.
  f.frame(4, test::report(5, test::id(71), Lifecycle::accepted_value));
  BOOST_TEST(f.delivered().empty());
  const auto cut = cut_for(f); // includes report 2
  stage(f, request, cut, 5);
  BOOST_TEST_REQUIRE(f.take(OutputKind::recovery_candidate).size() == 1u);
  BOOST_TEST(f.delivered().empty()); // nothing applies before the core installs
  BOOST_TEST_REQUIRE(f.reducer.install_snapshot(cut, 0));
  f.collect();
  // Report 2 is included in the cut (evidence only). The successors above it, the
  // replay Reject at 3 (itself an original report) and the report at 4, apply exactly
  // once in original order.
  const auto delivered = f.delivered();
  BOOST_TEST_REQUIRE(delivered.size() == 2u);
  BOOST_TEST(delivered[0] == 3u);
  BOOST_TEST(delivered[1] == 4u);
  BOOST_TEST(f.reducer.buffered_successors() == 0u);
  // A second installation of the same cut is refused (no staged candidate remains).
  BOOST_TEST(!f.reducer.install_snapshot(cut, 0));
  f.collect();
  BOOST_TEST(f.delivered().empty());
  // Reconciliation completes after the core applies the successor.
  BOOST_TEST(f.reducer.ack_applied(4));
  f.collect();
  BOOST_TEST(f.take(OutputKind::reconciliation_complete).size() == 1u);
  BOOST_TEST(f.reducer.resume_permitted());
}

BOOST_AUTO_TEST_CASE(snapshot_install_before_staging_is_refused) {
  Fixture f;
  enter_snapshot(f);
  BOOST_TEST(!f.reducer.install_snapshot(cut_for(f), 0));
  BOOST_TEST((f.reducer.state() == SessionState::snapshot_pending));
}

BOOST_AUTO_TEST_CASE(shared_account_never_requests_a_scalar_snapshot) {
  // Two sessions carrying one futures account: a scalar per-session snapshot cannot
  // atomically replace it, and no v3 vector profile exists, so recovery blocks.
  auto input = test::binding({1, 2});
  input.segments[1].expected_account = input.segments[0].expected_account;
  ClientSettings client = test::admitted(input);
  BOOST_TEST_REQUIRE(client.sessions.at(0).account_shared);
  BOOST_TEST_REQUIRE(!client.sessions.at(0).account_vector_recovery);
  const auto &session = client.sessions.at(0);
  SessionReducer reducer{session, client, 12};
  reducer.on_connected(1, 0);
  const auto ready_bytes = test::frame(session, 1, 0, test::ready(session, client.deadlines, 1, 0));
  reducer.on_ready(test::decode(ready_bytes), 1, 0, 0);
  reducer.request_snapshot(0);
  const auto outputs = reducer.drain();
  bool proposed_snapshot = false, faulted = false;
  for (const auto &out : outputs) {
    proposed_snapshot = proposed_snapshot || (out.kind == OutputKind::propose_control &&
                                              out.control == ControlKind::account_snapshot);
    faulted = faulted || (out.kind == OutputKind::fault &&
                          out.reason == Reason::shared_account_recovery_unavailable);
  }
  BOOST_TEST(!proposed_snapshot);
  BOOST_TEST(faulted);
  BOOST_TEST((reducer.state() == SessionState::blocked_reconciliation));
  BOOST_TEST((reducer.state_reason() == Reason::shared_account_recovery_unavailable));
  BOOST_TEST(!reducer.new_orders_permitted());
  // Separate accounts are not shared.
  BOOST_TEST(!test::admitted(test::binding({1, 2})).sessions.at(0).account_shared);
}

BOOST_AUTO_TEST_CASE(resume_precheck_never_changes_state) {
  Fixture f;
  f.ready(1, 0);
  BOOST_TEST_REQUIRE(f.take(OutputKind::reconciliation_complete).size() == 1u);
  BOOST_TEST(f.reducer.resume_permitted());
  BOOST_TEST(f.reducer.resume_permitted()); // idempotent, no transition
  BOOST_TEST((f.reducer.state() == SessionState::reconciling));
  BOOST_TEST(f.reducer.authorize_resume(0));
  BOOST_TEST(!f.reducer.resume_permitted());
}

BOOST_AUTO_TEST_CASE(undeliverable_recovery_control_blocks_reconciliation) {
  Fixture f;
  enter_snapshot(f);
  f.reducer.control_undeliverable(Reason::local_backpressure, 0);
  f.collect();
  BOOST_TEST(!f.reducer.snapshot_active());
  BOOST_TEST((f.reducer.state() == SessionState::blocked_reconciliation));
  BOOST_TEST(!f.reducer.resume_permitted());
  BOOST_TEST(!f.take(OutputKind::fault).empty());
}

// Review T7c F7: every delivered original and every verified duplicate names the child
// (and originating request) its payload carries, for all report types, so the host can
// attribute frames the core later classifies as stale (terminal OrderReport after a fill)
// and type-14 PublicationFence frames, which produce no core child event.
BOOST_AUTO_TEST_CASE(report_outputs_carry_payload_identity) {
  Fixture f;
  f.establish();
  const auto child = test::id(60);
  const auto request = test::id(61);
  auto terminal = test::report(1, child, Lifecycle::terminal_value);
  terminal.originating_request = request;
  wire::PublicationFence fence;
  fence.child_id = child;
  fence.terminal_report_seq = 1;
  fence.fence.fence_id = test::id(62);
  fence.fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  f.frame(1, terminal);
  f.frame(2, fence);
  const auto reports = f.take(OutputKind::report);
  BOOST_TEST_REQUIRE(reports.size() == 2u);
  BOOST_TEST((reports[0].child_id == child));
  BOOST_TEST((reports[0].request_id == request));
  BOOST_TEST(reports[0].has_child);
  BOOST_TEST((reports[1].child_id == child));
  BOOST_TEST((reports[1].request_id == wire::Id{})); // a fence names no request
  // A physical duplicate of the fence frame names the same child.
  f.frame(2, fence);
  const auto duplicates = f.take(OutputKind::duplicate_observed);
  BOOST_TEST_REQUIRE(duplicates.size() == 1u);
  BOOST_TEST((duplicates[0].child_id == child));
  // The free function covers the remaining alternatives.
  wire::Reject reject;
  reject.request_id = request;
  BOOST_TEST((report_identity(reject).request == request));
  BOOST_TEST((report_identity(reject).child == wire::Id{}));
  BOOST_TEST((report_identity(wire::Heartbeat{}).child == wire::Id{}));
}
