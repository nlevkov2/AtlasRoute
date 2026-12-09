// core-cow-sources-bounds (ISOLATED: FakeFinance + RecordingGateway doubles).
//
// Regression suite for four review findings:
//   1. Copy-on-write staging: parent, child and session rows mutated by a transaction
//      are fresh transaction-owned objects; older published roots keep their exact row
//      objects and values, untouched rows stay structurally shared, and an abandoned or
//      refused transaction installs nothing.
//   2. Whole-wave primitive-source admission: capacity is checked on the SUM of every
//      selected action plus existing unreconciled holds, with checked arithmetic and the
//      opaque-origin exclusion rules; a failing proposal is refused atomically before
//      any finance preparation.
//   3. Bounded decision retention: the in-memory window never exceeds its policy bound
//      under sustained input, keeps application order, supports explicit draining, and
//      the journal still replays every decision deterministically.
//   4. Seam corrections: ReserveWave carries tif and remaining grant authority, final
//      possibly-sent transport facts latch finance, revisioned/provisional gateway
//      outcomes never release a commitment early.
// Passing proves core behavior against the interfaces, not integrated ledger/gateway
// behavior.
#define BOOST_TEST_MODULE core_cow_sources_bounds
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
// Underlying value of an enum for printable Boost comparisons.
template <class E> int as_int(E value) { return static_cast<int>(value); }
// Internal admin input used to open a transaction directly against a root.
CoreInput probe_input(const Harness &h) {
  CoreInput input;
  input.id = make_id<CommandId>(0xFE, 1);
  input.producer = Producer::admin;
  input.owner_sequence = 1;
  input.admitted_ns = input.first_byte_ns = input.final_byte_ns = h.now;
  input.body = AdminInput{AdminKind::ready, {}, 0, ""};
  return input;
}
// Two-instrument parent with one dispatched job over both candidates.
struct TwoActions {
  Harness h;
  ParentId parent;
  PlanningJobEffect job;
  // Publish both views, submit the parent and capture its job.
  TwoActions(c::CandidateView a, c::CandidateView b, std::int64_t target = 10) {
    h.start();
    h.market({std::move(a), std::move(b)});
    auto s = h.spec(target);
    s.allowed_instruments = {h.instrument, h.instrument2};
    parent = h.submit(s);
    auto taken = h.take_job();
    if (!taken || taken->job.actions.size() != 2)
      throw std::runtime_error("expected one job over two actions");
    job = *taken;
  }
  // Apply a worker result selecting `a` bundles of action 0 and `b` of action 1.
  CoreDecision propose(std::int64_t a, std::int64_t b) {
    auto env = h.result(job, a);
    if (a == 0)
      env.result.selected.clear();
    if (b > 0)
      env.result.selected.push_back({1, must(BundleCount::make(b))});
    return h.apply(env, Producer::worker);
  }
};
// Number of ReserveWave operations the finance double has been asked to prepare.
std::size_t reserve_prepares(const FakeFinance &finance) {
  return static_cast<std::size_t>(
      std::count_if(finance.seen.begin(), finance.seen.end(), [](const FinanceOperation &op) {
        return std::holds_alternative<ReserveWave>(op);
      }));
}
// Total held lots of one resource across unreconciled waves of a root.
std::int64_t held(const CoreState &state, const c::PrimitiveResourceKey &key) {
  std::int64_t total = 0;
  for (const auto &[id, wave] : state.waves)
    if (wave->state != c::WaveReconciliation::reconciled)
      for (const auto &hold : wave->holds)
        if (hold.resource == key)
          total += c::native_steps(hold.quantity);
  return total;
}
} // namespace

// ------------------------------------------------------------- 1. copy-on-write

// Parent, child and session updates stage fresh rows; the older snapshot keeps the very
// same row objects with unchanged values, untouched rows stay shared, a second touch
// reuses the staged copy, and commit publishes the staged values.
BOOST_AUTO_TEST_CASE(staged_rows_never_mutate_older_snapshots) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto cid = h.authorize(pid, 2);
  auto other = h.submit(h.spec(3)); // untouched by the probe transaction
  auto base = h.runtime->root();
  const auto *base_parent = base->parents.at(pid).get();
  const auto *base_child = base->children.at(cid).get();
  const auto *base_session = base->sessions.at(h.session).get();
  const auto *base_other = base->parents.at(other).get();
  auto parent_version = base_parent->decision_version;
  auto child_attempts = base_child->status_attempts;
  auto session_attempts = base_session->replay_attempts;

  auto input = probe_input(h);
  CoreTransaction txn(base, h.policy, h.finance, input, base->last_core_seq + 1, h.now);
  auto &p = txn.parent(pid);
  p.control_reason = "STAGED";
  ++p.decision_version;
  BOOST_TEST(&txn.parent(pid) == &p); // cloned once per transaction
  txn.child(cid).status_attempts = child_attempts + 7;
  txn.session(h.session).replay_attempts = session_attempts + 3;
  SessionKey fresh_key = h.session;
  fresh_key.session = SessionId{9};
  txn.session(fresh_key).ready = true; // new row created inside the transaction

  // The base root still points at the original objects, whose values are unchanged.
  BOOST_TEST(base->parents.at(pid).get() == base_parent);
  BOOST_TEST(base->children.at(cid).get() == base_child);
  BOOST_TEST(base->sessions.at(h.session).get() == base_session);
  BOOST_TEST(base_parent->decision_version == parent_version);
  BOOST_TEST(base_parent->control_reason.empty());
  BOOST_TEST(base_child->status_attempts == child_attempts);
  BOOST_TEST(base_session->replay_attempts == session_attempts);
  BOOST_TEST(!base->sessions.contains(fresh_key));
  // The staged root aliases fresh objects for touched rows and shares untouched ones.
  BOOST_TEST(txn.next().parents.at(pid).get() != base_parent);
  BOOST_TEST(txn.next().children.at(cid).get() != base_child);
  BOOST_TEST(txn.next().sessions.at(h.session).get() != base_session);
  BOOST_TEST(txn.next().parents.at(other).get() == base_other);
  for (const auto &[id, wave] : base->waves)
    BOOST_TEST(txn.next().waves.at(id).get() == wave.get());

  auto committed = txn.commit();
  BOOST_TEST(committed->parents.at(pid)->control_reason == "STAGED");
  BOOST_TEST(committed->parents.at(pid)->decision_version == parent_version + 1);
  BOOST_TEST(committed->children.at(cid)->status_attempts == child_attempts + 7);
  BOOST_TEST(committed->sessions.at(h.session)->replay_attempts == session_attempts + 3);
  BOOST_TEST(committed->sessions.at(fresh_key)->ready);
  BOOST_TEST(committed->parents.at(other).get() == base_other);
  // The older snapshot is still intact after the newer root was published.
  BOOST_TEST(base_parent->decision_version == parent_version);
  BOOST_TEST(base_child->status_attempts == child_attempts);
  BOOST_TEST(base_session->replay_attempts == session_attempts);
}

// A transaction chained on a committed root does not disturb that root either, and an
// abandoned transaction (the refusal path) leaves nothing behind.
BOOST_AUTO_TEST_CASE(abandoned_and_chained_transactions_are_isolated) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto base = h.runtime->root();
  auto input = probe_input(h);
  std::shared_ptr<const CoreState> first;
  {
    CoreTransaction txn(base, h.policy, h.finance, input, base->last_core_seq + 1, h.now);
    txn.parent(pid).control_reason = "FIRST";
    first = txn.commit();
  }
  {
    CoreTransaction txn(first, h.policy, h.finance, input, first->last_core_seq + 1, h.now);
    txn.parent(pid).control_reason = "ABANDONED";
    txn.session(h.session).frozen = true;
    // Dropped without commit, exactly like a Refusal unwinding the reducer.
  }
  BOOST_TEST(first->parents.at(pid)->control_reason == "FIRST");
  BOOST_TEST(!first->sessions.at(h.session)->frozen);
  BOOST_TEST(base->parents.at(pid)->control_reason.empty());
}

// A refused command installs no partial financial or row state: the finance handle
// object is the very one committed before, and no parent row was added.
BOOST_AUTO_TEST_CASE(refused_input_installs_no_partial_state) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto before = h.runtime->root();
  h.finance.refuse_next[FinanceOpKind::bind_parent] = 1;
  auto s = h.spec(4);
  h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, s)});
  auto after = h.runtime->root();
  BOOST_TEST(after->finance.get() == before->finance.get());
  BOOST_TEST(after->parents.size() == before->parents.size());
  BOOST_TEST(!after->instructions.contains({s.client, s.client_instruction_id}));
  // The earlier snapshot still holds its own rows with their committed values.
  BOOST_TEST(before->parents.at(pid)->id == pid);
}

// ------------------------------------------------------- 2. whole-wave sources

// Two distinct actions sharing one remaining lot: each fits alone, together they do
// not. The whole proposal is refused before finance and nothing is authorized.
BOOST_AUTO_TEST_CASE(distinct_actions_cannot_double_reserve_one_lot) {
  TwoActions t(Harness{}.candidate(1), Harness{}.candidate2(1));
  auto decision = t.propose(1, 1);
  BOOST_TEST(decision.code == "SOURCE_CAPACITY_EXCEEDED");
  BOOST_TEST(reserve_prepares(t.h.finance) == 0u);
  BOOST_TEST(t.h.state().waves.empty());
  BOOST_TEST(t.h.parent(t.parent).children.empty());
  BOOST_TEST(t.h.gateway.activations.empty());
}

// A valid shared combination (1 + 2 lots of a 3-lot level) authorizes both children
// in one wave and holds exactly the aggregate.
BOOST_AUTO_TEST_CASE(valid_shared_combination_is_authorized) {
  Harness probe;
  TwoActions t(probe.candidate(3), probe.candidate2(3));
  auto decision = t.propose(1, 2);
  BOOST_TEST(decision.code == "AUTHORIZED");
  BOOST_TEST(t.h.parent(t.parent).children.size() == 2u);
  BOOST_TEST(held(t.h.state(), probe.candidate().consumption[0].key) == 3);
  BOOST_TEST(t.h.state().waves.size() == 1u);
}

// Existing unreconciled holds count against the same level for a later wave.
BOOST_AUTO_TEST_CASE(existing_holds_are_included) {
  Harness h;
  h.start();
  h.market({h.candidate(2), h.candidate2(2)});
  auto first = h.submit(h.spec(5));
  h.authorize(first, 1); // holds 1 lot of the shared 2-lot level, wave stays open
  auto s = h.spec(5);
  s.allowed_instruments = {h.instrument2};
  auto second = h.submit(s);
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_TEST(h.plan(*job, 2).code == "SOURCE_CAPACITY_EXCEEDED");
  // The refused grant retries; a proposal that fits the remaining lot succeeds.
  h.now += 2'000'000;
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
  h.market({h.candidate(2), h.candidate2(2)}); // any input runs derived maintenance
  auto retry = h.take_job();
  BOOST_REQUIRE(retry.has_value());
  BOOST_TEST(h.plan(*retry, 1).code == "AUTHORIZED");
  BOOST_TEST(held(h.state(), h.candidate().consumption[0].key) == 2);
  (void)second;
}

// Aggregate consumption that overflows int64 is refused, never wrapped.
BOOST_AUTO_TEST_CASE(aggregate_overflow_is_refused) {
  Harness probe;
  auto a = probe.candidate(1);
  auto b = probe.candidate2(1);
  const std::int64_t huge = std::int64_t{1} << 62;
  a.consumption[0].lots_per_bundle = must(ContractQty::make(huge));
  b.consumption[0].lots_per_bundle = must(ContractQty::make(huge));
  TwoActions t(a, b);
  BOOST_TEST(t.propose(1, 1).code == "RESOURCE_ARITHMETIC");
  BOOST_TEST(reserve_prepares(t.h.finance) == 0u);
  BOOST_TEST(t.h.state().waves.empty());
}

// One resource consumed in two native quantity domains is refused.
BOOST_AUTO_TEST_CASE(mixed_domains_on_one_resource_are_refused) {
  Harness probe;
  auto b = probe.candidate2(3);
  b.consumption[0].lots_per_bundle = must(ShareQty::make(1));
  TwoActions t(probe.candidate(3), b);
  BOOST_TEST(t.propose(1, 1).code == "RESOURCE_DOMAIN_MISMATCH");
  BOOST_TEST(t.h.state().waves.empty());
}

// Opaque and transparent actions on one resource, or two actions inside one opaque
// component, are incompatible source modes.
BOOST_AUTO_TEST_CASE(incompatible_source_modes_are_refused) {
  Harness probe;
  {
    auto a = probe.candidate(3);
    a.opaque_origins = true;
    TwoActions t(a, probe.candidate2(3));
    BOOST_TEST(t.propose(1, 1).code == "OPAQUE_SOURCE_CONFLICT");
    BOOST_TEST(t.h.state().waves.empty());
  }
  {
    auto a = probe.candidate(3);
    auto b = probe.candidate2(3);
    a.opaque_origins = b.opaque_origins = true;
    b.conflict = a.conflict;                      // one opaque component
    b.consumption[0].key.price = {101, b.target}; // distinct primitive resources
    TwoActions t(a, b);
    BOOST_TEST(t.propose(1, 1).code == "OPAQUE_SOURCE_CONFLICT");
  }
  {
    // A lone opaque action is accepted; its hold then makes the level unavailable.
    auto a = probe.candidate(3);
    a.opaque_origins = true;
    TwoActions t(a, probe.candidate2(3));
    BOOST_TEST(t.propose(1, 0).code == "AUTHORIZED");
    auto s = t.h.spec(5);
    s.allowed_instruments = {t.h.instrument2};
    t.h.submit(s);
    auto job = t.h.take_job();
    BOOST_REQUIRE(job.has_value());
    BOOST_TEST(t.h.plan(*job, 1).code == "OPAQUE_SOURCE_HELD");
  }
}

// ------------------------------------------------------- 3. decision retention

// Sustained input keeps the window bounded and ordered; draining hands decisions over
// in order; the journal replays every decision (retained, drained and evicted).
BOOST_AUTO_TEST_CASE(decision_window_is_bounded_and_replayable) {
  Harness h;
  h.policy.decision_retention = 64;
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            h.journal.get(), RuntimeMode::live);
  h.start();
  auto before = h.runtime->decisions_total();
  const std::size_t inputs = 3000;
  for (std::size_t i = 0; i < inputs; ++i) {
    h.now += 1000;
    h.market({h.candidate(static_cast<std::int64_t>(1 + i % 7))});
    BOOST_REQUIRE(h.runtime->decisions().size() <= 64u);
  }
  const auto &window = h.runtime->decisions();
  BOOST_TEST(window.size() == 64u);
  BOOST_TEST(h.runtime->decisions_total() == before + inputs);
  BOOST_TEST(h.runtime->decisions_evicted() == h.runtime->decisions_total() - 64);
  for (std::size_t i = 1; i < window.size(); ++i)
    BOOST_TEST(window[i].admission > window[i - 1].admission);
  auto last = window.back().admission;
  auto drained = h.runtime->take_decisions();
  BOOST_TEST(drained.size() == 64u);
  BOOST_TEST(drained.back().admission == last);
  BOOST_TEST(h.runtime->decisions().empty());
  h.market({h.candidate()});
  BOOST_TEST(h.runtime->decisions().size() == 1u);
  BOOST_TEST(h.runtime->decisions().front().admission > last);

  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.applied == h.runtime->decisions_total());
  BOOST_TEST(report.final_digest == digest(h.state()));
}

// Retention 0 keeps nothing in memory but still journals every decision.
BOOST_AUTO_TEST_CASE(zero_retention_keeps_journal_only) {
  Harness h;
  h.policy.decision_retention = 0;
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            h.journal.get(), RuntimeMode::live);
  h.start();
  h.market({h.candidate()});
  BOOST_TEST(h.runtime->decisions().empty());
  BOOST_TEST(h.runtime->decisions_evicted() == h.runtime->decisions_total());
  auto read = read_journal(h.journal->bytes());
  BOOST_TEST(read.entries.size() == h.runtime->decisions_total());
}

// ------------------------------------------------------- 4. seam corrections

// ReserveWave carries each child's tif and the parent's remaining grant authority.
BOOST_AUTO_TEST_CASE(reserve_wave_carries_tif_and_remaining_grants) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(10));
  h.authorize(pid, 4);
  const ReserveWave *reserve = nullptr;
  for (const auto &op : h.finance.seen)
    if (const auto *r = std::get_if<ReserveWave>(&op))
      reserve = r;
  BOOST_REQUIRE(reserve != nullptr);
  BOOST_TEST(reserve->maximum_progress == q(4));
  BOOST_TEST(reserve->unspent_grants_after == q(6));
  BOOST_REQUIRE(reserve->children.size() == 1u);
  BOOST_TEST(static_cast<int>(reserve->children[0].tif) == static_cast<int>(TimeInForce::ioc));
}

namespace {
// Transport observation of the child's single activation attempt.
TransportObserved observed(Harness &h, const ChildId &cid, c::TransportOutcomeKind kind,
                           std::uint32_t revision, bool provisional) {
  const auto &child = h.child(cid);
  TransportObserved t;
  t.activation = child.activation;
  t.attempt.id = make_id<c::AttemptId>(0xA1, 1);
  t.attempt.child = cid;
  t.attempt.session = child.session;
  t.attempt.connection = must(ConnectionIncarnation::make(1));
  t.attempt.intended_begin = 0;
  t.attempt.intended_end = 100;
  t.outcome.attempt = t.attempt.id;
  t.outcome.kind = kind;
  // The byte cursor must equal the end of the successful range (contract validator).
  if (kind == c::TransportOutcomeKind::partial_possibly_sent)
    t.outcome.successful_range = std::pair<std::uint64_t, std::uint64_t>{0, 40};
  if (kind == c::TransportOutcomeKind::frame_submitted)
    t.outcome.successful_range = std::pair<std::uint64_t, std::uint64_t>{0, 100};
  if (t.outcome.successful_range)
    t.outcome.byte_cursor = t.outcome.successful_range->second;
  t.outcome_revision = revision;
  t.provisional = provisional;
  return t;
}
} // namespace

// Gateway model: provisional UNKNOWN then final ZERO releases only on the final
// revision; a late provisional after the final is stale and changes nothing.
BOOST_AUTO_TEST_CASE(revisioned_outcomes_release_only_on_final) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto cid = h.authorize(pid, 2);
  using K = c::TransportOutcomeKind;
  // A provisional zero is never proof of zero bytes.
  h.apply(observed(h, cid, K::zero_bytes_sent, 1, true), Producer::io_safety);
  BOOST_TEST(as_int(h.child(cid).lifecycle) != as_int(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(h.child(cid).certainty) ==
             static_cast<int>(c::ExecutionCertainty::unknown));
  h.apply(observed(h, cid, K::transport_failed_unknown, 2, true), Producer::io_safety);
  BOOST_TEST(as_int(h.child(cid).lifecycle) != as_int(c::ChildLifecycle::terminal));
  auto final_zero = h.apply(observed(h, cid, K::zero_bytes_sent, 3, false), Producer::io_safety);
  BOOST_TEST(as_int(final_zero.kind) == as_int(DecisionKind::committed));
  BOOST_TEST(as_int(h.child(cid).lifecycle) == as_int(c::ChildLifecycle::terminal));
  BOOST_TEST(static_cast<int>(h.child(cid).certainty) ==
             static_cast<int>(c::ExecutionCertainty::not_sent));
  auto late = h.apply(observed(h, cid, K::transport_failed_unknown, 2, true), Producer::io_safety);
  BOOST_TEST(late.code == "STALE_TRANSPORT_REVISION");
  BOOST_TEST(as_int(h.child(cid).lifecycle) == as_int(c::ChildLifecycle::terminal));
}

// A final possibly-sent outcome latches finance in the same commit; finance then
// independently refuses a never-sent withdrawal of that child.
BOOST_AUTO_TEST_CASE(final_possibly_sent_latches_finance) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto cid = h.authorize(pid, 2);
  using K = c::TransportOutcomeKind;
  auto revision = h.state().finance->revision();
  h.apply(observed(h, cid, K::partial_possibly_sent, 1, false), Producer::io_safety);
  bool latched =
      std::any_of(h.finance.seen.begin(), h.finance.seen.end(), [&](const FinanceOperation &op) {
        const auto *t = std::get_if<ApplyTransport>(&op);
        return t && t->child == cid && t->kind == K::partial_possibly_sent;
      });
  BOOST_TEST(latched);
  BOOST_TEST(h.state().finance->revision() == revision + 1);
  const auto &fake = static_cast<const FakeFinanceState &>(*h.state().finance);
  BOOST_TEST(fake.possibly_sent.contains(cid));
  // A contradicting later zero-bytes claim cannot release: the core still treats the
  // child as possibly started (no release) and finance would refuse the withdrawal.
  auto contradicted = h.apply(observed(h, cid, K::zero_bytes_sent, 2, false), Producer::io_safety);
  BOOST_TEST(as_int(h.child(cid).lifecycle) != as_int(c::ChildLifecycle::terminal));
  BOOST_TEST(as_int(contradicted.kind) == as_int(DecisionKind::fault));
}

// Finance-fenced parents (ledger FinancialDelta.fenced_parents) lose their job and
// grant in the same commit and receive no new grant afterwards.
BOOST_AUTO_TEST_CASE(finance_fenced_parent_loses_uncommitted_authority) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto first = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  BOOST_REQUIRE(h.parent(first).live_grant.has_value());
  h.finance.fence_parent_next = first;
  h.submit(h.spec(3)); // its BindParentMapping prepare reports the fence
  const auto &p = h.parent(first);
  BOOST_TEST(p.deficit);
  BOOST_TEST(!p.live_job.has_value());
  BOOST_TEST(!p.live_grant.has_value());
  BOOST_TEST(as_int(h.state().jobs.at(job->job.id)->state) == as_int(c::JobState::superseded));
  h.now += 10'000'000;
  h.market({h.candidate()});
  BOOST_TEST(!h.parent(first).live_grant.has_value());
}
