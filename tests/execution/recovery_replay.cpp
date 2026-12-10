// core-recovery-replay: proposed atlas-core-journal/1 round trip and integrity
// (truncation, CRC corruption, unsupported version, fragmented records), deterministic
// send-disabled replay, private report gaps/window bounds, ReplayBatch expansion by
// original numbers, restart barrier, shutdown/drain/seal, journal loss and snapshot
// coherence (core-oms spec §3.3, §8.1, §10, §11.2, §12), plus the gateway coverage
// contract (GatewayInputV1.previous_report_seq) and the session resume effect.
// Test-only doubles.
#define BOOST_TEST_MODULE core_recovery_replay
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
wire::Fence fence_at(std::uint64_t packet) {
  wire::Fence f;
  f.fence_id = make_id<c::FenceId>(0xF0, packet).bytes();
  f.watermarks.value.push_back({5, 1, packet, 0, 1});
  return f;
}
c::ChannelCut cut_at(std::uint64_t packet) {
  return {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(packet)), 0, 1};
}
// A representative live run: admission, authorization, delivery receipts, reports,
// fills, a refused command, timers and public reconciliation.
ParentId scenario(Harness &h) {
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.order_report(child, 5, 0, 1));
  h.report(h.fill(child, 1, 2, 2, 3));
  h.control(c::CoreOperation::resume_parent, id); // refused: not paused
  h.report(h.fill(child, 2, 3, 5, 0, fence_at(10)));
  h.market({h.candidate()}, {cut_at(10)});
  h.now += 1'000'000'000;
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
  return id;
}
// Body bytes and type of a gateway frame (header is 44 bytes).
wire::OriginalReport original(const wire::Bytes &frame, std::uint64_t seq) {
  wire::OriginalReport r;
  r.wire_sequence = seq;
  r.type = static_cast<std::uint16_t>(frame[6] | (frame[7] << 8));
  r.body.value.assign(frame.begin() + 44, frame.end());
  return r;
}
// A sink that reports material loss after `good` records.
struct LossyJournal final : JournalSink {
  std::size_t good, written = 0;
  explicit LossyJournal(std::size_t g) : good(g) {}
  bool input(std::uint64_t, const CoreInput &) override { return ++written <= good; }
  bool decision(const CoreDecision &) override { return ++written <= good; }
};
} // namespace

// Every admitted input and decision round-trips exactly through the journal.
BOOST_AUTO_TEST_CASE(journal_round_trip) {
  Harness h;
  scenario(h);
  auto read = read_journal(h.journal->bytes());
  BOOST_TEST(static_cast<int>(read.status) == static_cast<int>(JournalStatus::complete));
  BOOST_TEST(read.reason.empty());
  BOOST_TEST(read.run == h.policy.run);
  BOOST_TEST(read.config == h.policy.config_hash);
  const auto &decisions = h.runtime->decisions();
  BOOST_REQUIRE(read.entries.size() == decisions.size());
  for (std::size_t i = 0; i < decisions.size(); ++i) {
    BOOST_REQUIRE(read.entries[i].decision.has_value());
    const auto &r = *read.entries[i].decision;
    BOOST_TEST(r.admission == decisions[i].admission);
    BOOST_TEST(r.commit == decisions[i].commit);
    BOOST_TEST(r.code == decisions[i].code);
    BOOST_TEST(r.state_digest == decisions[i].state_digest);
    BOOST_TEST(r.effects == decisions[i].effects, boost::test_tools::per_element());
  }
  // Re-encoding a decoded input reproduces identical canonical bytes.
  for (const auto &entry : read.entries) {
    auto bytes = encode_input(entry.input).value();
    auto again = decode_input(bytes).value();
    BOOST_TEST(encode_input(again).value() == bytes, boost::test_tools::per_element());
  }
}

// Replay reproduces every decision, CoreSeq, effect list, finance revision and digest
// without sending, and records the activations live mode handed to transport.
BOOST_AUTO_TEST_CASE(replay_is_deterministic) {
  Harness h;
  scenario(h);
  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  for (const auto &m : report.mismatches)
    BOOST_TEST_MESSAGE("mismatch at " << m.admission << " " << m.field << ": " << m.recorded
                                      << " vs " << m.replayed);
  BOOST_TEST(report.mismatches.empty());
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.applied == h.runtime->decisions().size());
  BOOST_TEST(report.final_digest == digest(h.state()));
  BOOST_TEST(report.would_send.activations.size() == h.gateway.activations.size());
}

// A different finance outcome during replay is detected as a mismatch.
BOOST_AUTO_TEST_CASE(replay_detects_divergence) {
  Harness h;
  scenario(h);
  FakeFinance finance;
  finance.refuse_next[FinanceOpKind::reserve_wave] = 1;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  BOOST_TEST(!report.deterministic());
  BOOST_TEST(!report.mismatches.empty());
}

// Truncation anywhere yields INCOMPLETE at the last whole verified record.
BOOST_AUTO_TEST_CASE(journal_truncation_and_corruption) {
  Harness h;
  scenario(h);
  const auto &bytes = h.journal->bytes();
  auto full = read_journal(bytes);
  // A cut inside the header cannot even bind the run: incomplete, never replayable.
  auto header_cut = read_journal(std::span(bytes).first(50));
  BOOST_TEST(static_cast<int>(header_cut.status) == static_cast<int>(JournalStatus::incomplete));
  BOOST_TEST(header_cut.entries.empty());
  // Exactly the header is a valid empty journal (a reader cannot see a missing future).
  BOOST_TEST(static_cast<int>(read_journal(std::span(bytes).first(92)).status) ==
             static_cast<int>(JournalStatus::complete));
  // Cuts inside records stop at the last whole verified record.
  for (std::size_t cut : {bytes.size() / 3 + 1, bytes.size() / 2 + 3, bytes.size() - 1}) {
    auto read = read_journal(std::span(bytes).first(cut));
    BOOST_TEST(static_cast<int>(read.status) == static_cast<int>(JournalStatus::incomplete));
    BOOST_TEST(read.last_verified_offset < cut);
    BOOST_TEST(read.entries.size() <= full.entries.size());
    FakeFinance finance;
    auto report = replay_journal(std::span(bytes).first(cut), h.binding(), finance);
    BOOST_TEST(!report.deterministic());
    BOOST_TEST(report.mismatches.empty()); // the verified prefix still replays exactly
    BOOST_TEST(report.applied < h.runtime->decisions().size());
  }
  auto corrupt = bytes;
  corrupt[bytes.size() / 2] ^= 0x5A;
  auto read = read_journal(corrupt);
  BOOST_TEST(static_cast<int>(read.status) == static_cast<int>(JournalStatus::incomplete));
  BOOST_TEST(read.entries.size() < full.entries.size());
  auto versioned = bytes;
  versioned[4] = 2; // ATJR v2 header: refused, never reinterpreted
  BOOST_TEST(static_cast<int>(read_journal(versioned).status) ==
             static_cast<int>(JournalStatus::unsupported));
}

// Logical records above the physical ceiling are fragmented and reassembled exactly.
BOOST_AUTO_TEST_CASE(journal_fragments_large_records) {
  Harness h;
  h.apply(AdminInput{AdminKind::prior_child_resolved, {}, 0, std::string(150000, 'x')},
          Producer::admin);
  auto read = read_journal(h.journal->bytes());
  BOOST_TEST(static_cast<int>(read.status) == static_cast<int>(JournalStatus::complete));
  BOOST_REQUIRE(read.entries.size() == 1u);
  BOOST_TEST(std::get<AdminInput>(read.entries[0].input.body).reason.size() == 150000u);
  // Dropping the last fragment leaves an incomplete group, never a partial record.
  auto bytes = h.journal->bytes();
  auto shortened = std::span(bytes).first(bytes.size() - 200);
  auto partial = read_journal(shortened);
  BOOST_TEST(static_cast<int>(partial.status) == static_cast<int>(JournalStatus::incomplete));
  BOOST_TEST(partial.entries.empty());
}

// T10b item 2: the composed-chain payload fields round-trip exactly through the
// journal codec (CandidateView.composed_recipes inside MarketUpdate.candidates and
// CandidateKey.composed inside MarketUpdate.withdrawn), and a run that uses them plus
// per-child fence coverage (fenced_through, terminal_reported) replays to identical
// digests. Journals of every previous file version are refused explicitly: v3
// (pre-chain), v4 (digest layout 2) and v5 (digest layout 3).
BOOST_AUTO_TEST_CASE(journal_v6_carries_chain_and_refuses_older) {
  Harness h;
  auto composed = h.candidate(10, 98);
  composed.kind = c::OpportunityKind::local_derived;
  composed.recipe = RecipeId(7);
  composed.recipe_version = 1;
  composed.composition_depth = 2;
  composed.composed_recipes = {RecipeId(7), RecipeId(47)};
  composed.conflict = make_id<ConflictId>(0x66, 8);
  CoreInput input;
  input.id = make_id<CommandId>(0xE7, 1);
  input.producer = Producer::market;
  input.owner_sequence = 1;
  input.body = MarketUpdate{{composed}, {}, {}, {candidate_key(composed)}};
  auto bytes = encode_input(input).value();
  auto decoded = decode_input(bytes).value();
  const auto &update = std::get<MarketUpdate>(decoded.body);
  BOOST_REQUIRE(update.candidates.size() == 1u);
  BOOST_TEST(update.candidates[0].composed_recipes.size() == 2u);
  BOOST_TEST(update.candidates[0].composed_recipes[1].value() == 47u);
  BOOST_REQUIRE(update.withdrawn.size() == 1u);
  BOOST_TEST((update.withdrawn[0].composed == std::vector<std::uint32_t>{7, 47}));
  BOOST_TEST((update.withdrawn[0] == candidate_key(composed)));

  // A live run over the composed row with a fenced fill and a terminal confirmation.
  h.start();
  h.market({composed});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 2);
  h.report(h.fill(child, 1, 2, 2, 0));
  h.report(h.order_report(child, 2, 2, 3));
  wire::PublicationFence fence;
  fence.child_id = child.bytes();
  fence.terminal_report_seq = 2;
  fence.fence = fence_at(10);
  h.report(fence);
  h.market({composed}, {cut_at(10)});
  BOOST_TEST((h.child(child).fenced_through == std::optional<std::int64_t>{2}));
  BOOST_TEST(h.child(child).terminal_reported);
  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  BOOST_TEST(report.mismatches.empty());
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.final_digest == digest(h.state()));

  // Previous file versions are refused, never decoded with the new layout or compared
  // against digests of another layout.
  BOOST_REQUIRE(h.journal->bytes()[4] == kCoreJournalVersion && kCoreJournalVersion == 6);
  for (std::uint8_t old : {std::uint8_t{3}, std::uint8_t{4}, std::uint8_t{5}}) {
    auto journal = h.journal->bytes();
    journal[4] = old;
    auto refused = read_journal(journal);
    BOOST_TEST(static_cast<int>(refused.status) == static_cast<int>(JournalStatus::unsupported));
    BOOST_TEST(refused.reason == "UNSUPPORTED_VERSION");
    BOOST_TEST(refused.entries.empty());
  }
}

// T10c item 3: each listed field, absent from the digest before layout 3, changes the
// digest when a copy of a live state is mutated there (so a replay diverging only in it
// is no longer reported deterministic). The test proves exactly the listed fields; the
// layout-4 content fields are covered by digest_layout4_hashes_view_hash_effect_outcome.
BOOST_AUTO_TEST_CASE(digest_changes_with_each_layout3_field) {
  Harness h;
  scenario(h);
  BOOST_REQUIRE(kStateDigestLayout == 4);
  const CoreState base = h.state();
  const auto reference = digest(base);
  BOOST_TEST(digest(CoreState(base)) == reference); // copies hash identically
  const auto changes = [&](const char *what, auto mutate) {
    CoreState copy = base;
    mutate(copy);
    BOOST_TEST(digest(copy) != reference, what);
  };
  changes("market_generation", [](CoreState &s) { ++s.market_generation; });
  changes("public_cuts", [](CoreState &s) { s.public_cuts[{9, 1}] = cut_at(3); });
  changes("public_cut value", [](CoreState &s) {
    BOOST_REQUIRE(!s.public_cuts.empty());
    s.public_cuts.begin()->second = cut_at(99);
  });
  changes("fragments", [](CoreState &s) {
    FragmentState f;
    f.child = s.children.begin()->first;
    f.version = 1;
    f.parts.resize(2);
    s.fragments.emplace(make_id<ExecutionId>(0x88, 77), f);
  });
  changes("quarantine", [](CoreState &s) { s.quarantine.push_back({1, "X", {}}); });
  changes("fence_generation", [](CoreState &s) { ++s.fence_generation; });
  changes("instructions",
          [&](CoreState &s) { s.instructions[{h.client, "extra"}] = s.parents.begin()->first; });
  changes("safety_keys_used", [](CoreState &s) { ++s.safety_keys_used; });
  changes("timer counter", [](CoreState &s) { ++s.ids.timer; });
  changes("prior_run_unresolved",
          [](CoreState &s) { s.prior_run_unresolved.insert(s.children.begin()->first); });
  changes("drain_deadline", [](CoreState &s) { s.drain_deadline_ns = 42; });
  changes("session window", [&](CoreState &s) {
    auto row = std::make_shared<SessionRow>(*s.sessions.at(h.session));
    row->window[99] = PendingReport{sha256("frame"), {}, 98};
    s.sessions[h.session] = row;
  });
  changes("session failed report", [&](CoreState &s) {
    auto row = std::make_shared<SessionRow>(*s.sessions.at(h.session));
    row->failed_report = 7;
    s.sessions[h.session] = row;
  });
  changes("wave blocked reason", [](CoreState &s) {
    auto row = std::make_shared<WaveRow>(*s.waves.begin()->second);
    row->blocked_reason = "FENCE_MISSING";
    s.waves[row->id] = row;
  });
}

// T10d item 1: state digest layout 4 hashes by content what layout 3 hashed only by key,
// id or status, or not at all: current candidate views (prices, quantities, capacity;
// they decide gate outcomes and planning snapshots), each session's applied report
// hashes (they decide DUPLICATE_REPORT versus a conflicting report), committed outbox
// effect bodies of every kind, and the full recorded idempotent outcome. Each mutation
// keeps every key, id and HTTP status unchanged, so only content can move the digest;
// the same mutation applied to two fresh copies hashes identically (determinism).
BOOST_AUTO_TEST_CASE(digest_layout4_hashes_view_hash_effect_outcome) {
  Harness h;
  scenario(h);
  BOOST_REQUIRE(kStateDigestLayout == 4);
  const CoreState base = h.state();
  BOOST_REQUIRE(!base.candidates.empty());
  BOOST_REQUIRE(!base.idempotency.empty());
  BOOST_REQUIRE(!base.sessions.at(h.session)->applied_hashes.empty());
  const auto reference = digest(base);
  // `mutate` on a copy of `from` must change its digest; the same mutation of a second
  // copy must give the same digest.
  const auto changes = [](const char *what, const CoreState &from, auto mutate) {
    CoreState copy = from, again = from;
    mutate(copy);
    mutate(again);
    BOOST_TEST(digest(copy) != digest(from), what);
    BOOST_TEST(digest(copy) == digest(again), what);
  };
  // Replace the view of the first key with a modified copy under the same key.
  const auto view_change = [&](const char *what, auto edit) {
    changes(what, base, [&](CoreState &s) {
      auto view = *s.candidates.begin()->second;
      edit(view);
      BOOST_REQUIRE(candidate_key(view) == s.candidates.begin()->first);
      s.candidates.begin()->second = std::make_shared<const c::CandidateView>(view);
    });
  };
  view_change("view limit price", [](c::CandidateView &v) { v.limit.coefficient += 1; });
  view_change("view maximum bundles",
              [](c::CandidateView &v) { v.maximum_bundles = must(BundleCount::make(11)); });
  view_change("view consumed capacity", [](c::CandidateView &v) {
    v.consumption.at(0).lots_per_bundle = must(ContractQty::make(2));
  });
  view_change("view consumed price level",
              [](c::CandidateView &v) { v.consumption.at(0).key.price.coefficient += 1; });
  view_change("view conflict",
              [](c::CandidateView &v) { v.conflict = make_id<ConflictId>(0x66, 99); });
  changes("view removed", base, [](CoreState &s) { s.candidates.erase(s.candidates.begin()); });
  changes("applied report hash", base, [&](CoreState &s) {
    auto row = std::make_shared<SessionRow>(*s.sessions.at(h.session));
    row->applied_hashes.begin()->second = sha256("other content");
    s.sessions[h.session] = row;
  });
  changes("applied report position", base, [&](CoreState &s) {
    auto row = std::make_shared<SessionRow>(*s.sessions.at(h.session));
    row->applied_hashes.emplace(row->applied_hashes.rbegin()->first + 1, sha256("next"));
    s.sessions[h.session] = row;
  });
  changes("idempotent outcome code", base,
          [](CoreState &s) { s.idempotency.begin()->second.outcome.code += "-DIFFERENT"; });
  changes("idempotent outcome command", base, [](CoreState &s) {
    s.idempotency.begin()->second.outcome.command = make_id<CommandId>(0xC2, 1);
  });
  // The last entry re-keyed under another (greater) client: same key string, outcome and
  // table position, so only the key's client component differs.
  changes("idempotency key client", base, [](CoreState &s) {
    auto node = s.idempotency.extract(std::prev(s.idempotency.end()));
    node.key().client = make_id<ClientId>(0x22, 99);
    BOOST_REQUIRE(s.idempotency.empty() || s.idempotency.rbegin()->first < node.key());
    s.idempotency.insert(std::move(node));
  });
  // One pending effect of each kind under a fixed id, commit and ordinal; only its body
  // content differs between the two hashed states.
  const auto effect_change = [&](const char *what, EffectBody body, auto edit) {
    CoreState with = base;
    with.outbox.push_back(Effect{999, 77, 0, body});
    BOOST_TEST(digest(with) != reference, what);
    changes(what, with, [&](CoreState &s) {
      std::visit(
          [&](auto &value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_invocable_v<decltype(edit) &, T &>)
              edit(value);
          },
          s.outbox.back().body);
    });
  };
  effect_change("control child",
                ControlIntent{ControlKind::cancel, make_id<CommandId>(0xC1, 1), h.session,
                              base.children.begin()->first, 0, 0},
                [](ControlIntent &v) { v.child = make_id<ChildId>(0x7A, 4242); });
  ActivationEnvelopeV1 activation;
  activation.order.quantity = 1;
  effect_change("activation order quantity", activation,
                [](ActivationEnvelopeV1 &v) { v.order.quantity = 2; });
  effect_change("activation order limit", activation,
                [](ActivationEnvelopeV1 &v) { v.order.limit_price = 7; });
  PlanningJobEffect job;
  job.job.actions.push_back(h.candidate());
  effect_change("planning job action", job,
                [](PlanningJobEffect &v) { v.job.actions.at(0).limit.coefficient += 1; });
  effect_change("supersede lease", SupersedeJobEffect{},
                [](SupersedeJobEffect &v) { v.lease_generation = 5; });
  ApiOutcomeEffect outcome;
  outcome.outcome.http_status = 200;
  effect_change("api outcome code", outcome, [](ApiOutcomeEffect &v) { v.outcome.code = "OTHER"; });
  // Two fresh timers armed in opposite orders: same keys, generations and deadlines,
  // so only their ids and arm ordinals (the firing order at an equal deadline) differ.
  const TimerKey first{TimerKind::grant_retry, make_id<GrantId>(0xA1, 1).bytes()};
  const TimerKey second{TimerKind::grant_retry, make_id<GrantId>(0xA1, 2).bytes()};
  CoreState forward = base, backward = base;
  BOOST_REQUIRE(forward.timers.arm(first, h.now + 7, 0x7A, 1024));
  BOOST_REQUIRE(forward.timers.arm(second, h.now + 7, 0x7A, 1024));
  BOOST_REQUIRE(backward.timers.arm(second, h.now + 7, 0x7A, 1024));
  BOOST_REQUIRE(backward.timers.arm(first, h.now + 7, 0x7A, 1024));
  BOOST_TEST(digest(forward) != digest(backward), "timer arm order");
}

// T10c item 5 (demo-mirrored replay): the Release demo's per-wave sequence on the
// harness. Wave 1: acknowledgement, a fill group with no fence, the terminal report,
// then the venue's separate type-14 fence after terminal and a covering public cut.
// Wave 2 of the same parent: its fence never arrives, so lifetime expiry BLOCKS it
// (FENCE_MISSING); the late fence and a covering cut reconcile it and the parent
// fills. Replay of the whole journal reproduces every decision digest (state digest layout 4).
BOOST_AUTO_TEST_CASE(demo_mirrored_journal_replays_deterministically) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto first = h.authorize(id, 2);
  h.report(h.order_report(first, 2, 0, 1));
  h.report(h.fill(first, 1, 2, 2, 0));
  h.report(h.order_report(first, 2, 2, 3));
  wire::PublicationFence fence;
  fence.child_id = first.bytes();
  fence.terminal_report_seq = 3;
  fence.fence = fence_at(10);
  h.report(fence);
  h.market({h.candidate()}, {cut_at(10)});
  BOOST_REQUIRE(!h.parent(id).open_wave.has_value());
  auto second = h.authorize(id, 3);
  auto wave = *h.parent(id).open_wave;
  h.report(h.order_report(second, 3, 0, 1));
  h.report(h.fill(second, 2, 3, 3, 0));
  h.report(h.order_report(second, 3, 3, 3));
  h.now += h.policy.wave_lifetime_ns;
  for (const auto &fired : h.runtime->due_timers(h.now, 64))
    h.apply(fired, Producer::timer);
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::blocked));
  BOOST_TEST(h.state().waves.at(wave)->blocked_reason == "FENCE_MISSING");
  fence.child_id = second.bytes();
  fence.fence = fence_at(12);
  h.report(fence);
  h.market({h.candidate()}, {cut_at(12)});
  BOOST_TEST(static_cast<int>(h.state().waves.at(wave)->state) ==
             static_cast<int>(c::WaveReconciliation::reconciled));
  BOOST_TEST(static_cast<int>(h.parent(id).lifecycle) ==
             static_cast<int>(c::ParentLifecycle::terminal));
  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  BOOST_TEST(report.mismatches.empty());
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.applied == h.runtime->decisions().size());
  BOOST_TEST(report.final_digest == digest(h.state()));
}

// T10g item 2: record and replay of the T10e escalation paths. The journal holds a
// status-attempt exhaustion, the child_status re-arm by a late report that clears it,
// lifetime cancels each rejected by a Reject frame (each arming child_status) up to
// kLifetimeCancelCeiling, lifetimes past the ceiling that issue nothing, a cancel
// rejection carried by an OrderReport, and the terminal report that reconciles the
// wave. Replay reproduces every decision and state digest (layout 4).
BOOST_AUTO_TEST_CASE(cancel_reject_escalation_replays_deterministically) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  auto wave = *h.parent(id).open_wave;
  const auto fire = [&h] {
    for (const auto &fired : h.runtime->due_timers(h.now, 64))
      h.apply(fired, Producer::timer);
  };
  const auto cancels = [&h, &child] {
    return std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(), [&](const auto &c) {
      return c.kind == ControlKind::cancel && c.child == std::optional<ChildId>{child};
    });
  };
  const auto reject_cancel = [&h, &child] {
    wire::Reject reject;
    reject.request_id = h.child(child).cancel_request->bytes();
    reject.child_id = child.bytes();
    reject.reason = 9;
    h.report(reject);
  };
  const TimerKey status_key{TimerKind::child_status, child.bytes()};
  h.report(h.order_report(child, 4, 0, 1));
  for (std::uint32_t i = 0; i <= h.policy.status_attempts; ++i) {
    h.now += h.policy.status_interval_ns;
    fire();
  }
  BOOST_REQUIRE(h.child(child).status_attempts == h.policy.status_attempts);
  BOOST_REQUIRE(!h.state().timers.find(status_key).has_value());
  h.report(h.order_report(child, 4, 0, 1)); // re-arms the exhausted escalation
  BOOST_REQUIRE(h.state().timers.find(status_key).has_value());
  const auto authorized = h.child(child).authorized_ns;
  for (std::size_t issued = 1; issued <= kLifetimeCancelCeiling; ++issued) {
    // The wave-lifetime timer fires at each multiple of the lifetime after authorization.
    h.now = authorized + static_cast<std::int64_t>(issued) * h.policy.wave_lifetime_ns;
    fire();
    BOOST_REQUIRE(cancels() == static_cast<long>(issued));
    if (issued == 2) {
      h.report(h.order_report(child, 4, 0, 1, 5)); // rejection carried by a report
    } else {
      reject_cancel();
    }
    BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                  static_cast<int>(c::Cancellation::rejected));
    BOOST_REQUIRE(h.state().timers.find(status_key).has_value());
  }
  for (int lifetime = 0; lifetime < 3; ++lifetime) {
    h.now += h.policy.wave_lifetime_ns;
    fire();
  }
  BOOST_REQUIRE(cancels() == static_cast<long>(kLifetimeCancelCeiling));
  BOOST_REQUIRE(h.parent(id).blockers.contains(Blocker::cancel_rejected));
  h.report(h.order_report(child, 4, 0, 3, 5));
  BOOST_REQUIRE(static_cast<int>(h.state().waves.at(wave)->state) ==
                static_cast<int>(c::WaveReconciliation::reconciled));
  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  for (const auto &m : report.mismatches)
    BOOST_TEST_MESSAGE("mismatch at " << m.admission << " " << m.field << ": " << m.recorded
                                      << " vs " << m.replayed);
  BOOST_TEST(report.mismatches.empty());
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.applied == h.runtime->decisions().size());
  BOOST_TEST(report.final_digest == digest(h.state()));
}

// T10m: record/replay over the paths T10m touched, on one child: a Reject-frame cancel
// rejection, a report-carried rejection naming the RETIRED cancel (superseded, the
// current cancel stays REQUESTED), an untied rejection carried by the status answer
// (applied to the current cancel), the "already terminal" race (venue terminal report
// with its group missing, then the reject of the last cancel, which still queries
// status), the group completing the child and a late reject of the same cancel
// (CANCEL_REJECT_AFTER_TERMINAL, no query). Replay must match every decision digest
// and the final state digest; the recorded outcomes are also checked here so the
// journal provably covers each path.
BOOST_AUTO_TEST_CASE(t10m_cancel_reject_paths_replay_deterministically) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 4);
  const auto fire = [&h] {
    for (const auto &fired : h.runtime->due_timers(h.now, 64))
      h.apply(fired, Producer::timer);
  };
  const auto controls = [&h, &child](ControlKind kind) {
    return std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(), [&](const auto &c) {
      return c.kind == kind && c.child == std::optional<ChildId>{child};
    });
  };
  const auto reject_cancel = [&h, &child] {
    wire::Reject reject;
    reject.request_id = h.child(child).cancel_request->bytes();
    reject.child_id = child.bytes();
    reject.reason = 9;
    return h.report(reject);
  };
  const auto superseded = [&h] {
    const auto &events = h.state().events;
    return std::count_if(events.begin(), events.end(), [](const auto &e) {
      return e.kind == "child.report" && e.detail == "CANCEL_REJECT_SUPERSEDED";
    });
  };
  const auto authorized = h.child(child).authorized_ns;
  const auto lifetime = [&](std::int64_t n) {
    h.now = authorized + n * h.policy.wave_lifetime_ns;
    fire();
  };
  h.report(h.order_report(child, 4, 0, 1));
  lifetime(1);
  const auto first = *h.child(child).cancel_request;
  reject_cancel();
  const auto status = *h.child(child).status_request;
  lifetime(2);
  BOOST_REQUIRE(controls(ControlKind::cancel) == 2);
  auto stale = h.order_report(child, 4, 0, 1, 5);
  stale.originating_request = first.bytes();
  h.report(stale);
  BOOST_REQUIRE(superseded() == 1);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::requested));
  auto untied = h.order_report(child, 4, 0, 1, 5);
  untied.originating_request = status.bytes();
  h.report(untied);
  BOOST_REQUIRE(static_cast<int>(h.child(child).cancellation) ==
                static_cast<int>(c::Cancellation::rejected));
  lifetime(3);
  BOOST_REQUIRE(controls(ControlKind::cancel) == static_cast<long>(kLifetimeCancelCeiling));
  h.report(h.order_report(child, 4, 2, 3)); // venue terminal, 2-lot group missing
  const auto statuses = controls(ControlKind::status);
  reject_cancel();
  BOOST_REQUIRE(controls(ControlKind::status) == statuses + 1);
  BOOST_REQUIRE(project_parent(h.state(), h.policy, h.parent(id)).reason == "AWAITING_FILL_GROUP");
  h.report(h.fill(child, 1, 2, 2, 2));
  BOOST_REQUIRE(static_cast<int>(h.child(child).lifecycle) ==
                static_cast<int>(c::ChildLifecycle::terminal));
  BOOST_REQUIRE(reject_cancel().code == "CANCEL_REJECT_AFTER_TERMINAL");
  BOOST_REQUIRE(controls(ControlKind::status) == statuses + 1);
  FakeFinance finance;
  auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
  for (const auto &m : report.mismatches)
    BOOST_TEST_MESSAGE("mismatch at " << m.admission << " " << m.field << ": " << m.recorded
                                      << " vs " << m.replayed);
  BOOST_TEST(report.mismatches.empty());
  BOOST_TEST(report.deterministic());
  BOOST_TEST(report.applied == h.runtime->decisions().size());
  BOOST_TEST(report.final_digest == digest(h.state()));
}

// T10n-5: record/replay of both native-terminal contradiction paths, each in its own
// journal (the first contradiction freezes the session): a report stating more than the
// venue's terminal cumulative (NATIVE_TERMINAL_HISTORY_CONFLICT) and a group beyond it
// (posted, then LATE_GROUP_AFTER_NATIVE_TERMINAL with deficit and account fence). Each
// journal also holds the compatible restating and older reports before it. Replay must
// match every decision digest and the final state digest.
BOOST_AUTO_TEST_CASE(t10n_native_terminal_conflicts_replay_deterministically) {
  for (const bool by_group : {false, true}) {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 4);
    h.report(h.order_report(child, 4, 0, 1));
    h.report(h.order_report(child, 4, 2, 3)); // terminal at the venue, group missing
    h.report(h.order_report(child, 4, 2, 3)); // restates it
    h.report(h.order_report(child, 4, 1, 1)); // older working report
    const auto decision =
        by_group ? h.report(h.fill(child, 1, 3, 3, 1)) : h.report(h.order_report(child, 4, 3, 1));
    BOOST_REQUIRE(decision.code == (by_group ? "LATE_GROUP_AFTER_NATIVE_TERMINAL"
                                             : "NATIVE_TERMINAL_HISTORY_CONFLICT"));
    BOOST_REQUIRE(h.child(child).integrity_fault);
    BOOST_REQUIRE(h.parent(id).deficit == by_group);
    // A timer pass over the faulted child: status escalation and lifetime still run.
    h.now += h.policy.wave_lifetime_ns;
    for (const auto &fired : h.runtime->due_timers(h.now, 64))
      h.apply(fired, Producer::timer);
    FakeFinance finance;
    auto report = replay_journal(h.journal->bytes(), h.binding(), finance);
    for (const auto &m : report.mismatches)
      BOOST_TEST_MESSAGE("mismatch at " << m.admission << " " << m.field << ": " << m.recorded
                                        << " vs " << m.replayed);
    BOOST_TEST(report.mismatches.empty());
    BOOST_TEST(report.deterministic());
    BOOST_TEST(report.applied == h.runtime->decisions().size());
    BOOST_TEST(report.final_digest == digest(h.state()));
  }
}

// A gap buffers later reports, fences the session and requests replay; the missing
// report drains the buffer in original order.
BOOST_AUTO_TEST_CASE(report_gap_buffers_and_drains) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  auto first = h.frame(1, h.order_report(child, 5, 0, 1));
  auto second = h.frame(2, h.fill(child, 1, 2, 2, 3));
  auto third = h.frame(3, h.fill(child, 2, 1, 3, 2));
  BOOST_TEST(h.apply(h.gateway_input(3, third), Producer::io_private).code == "BUFFERED");
  BOOST_TEST(h.apply(h.gateway_input(2, second), Producer::io_private).code == "BUFFERED");
  BOOST_TEST(h.state().sessions.at(h.session)->gap);
  BOOST_TEST(h.parent(id).confirmed == q(0));
  auto replay = std::find_if(h.gateway.controls.begin(), h.gateway.controls.end(),
                             [](const ControlIntent &c) { return c.kind == ControlKind::replay; });
  BOOST_REQUIRE(replay != h.gateway.controls.end());
  BOOST_TEST(replay->first_report == 1u);
  BOOST_TEST(replay->last_report == 2u);
  h.apply(h.gateway_input(1, first), Producer::io_private);
  const auto &session = *h.state().sessions.at(h.session);
  BOOST_TEST(session.applied == 3u);
  BOOST_TEST(!session.gap);
  BOOST_TEST(session.window.empty());
  BOOST_TEST(h.parent(id).confirmed == q(3));
}

// The out-of-order window is bounded: exhaustion freezes the session and fences.
BOOST_AUTO_TEST_CASE(report_window_exhaustion) {
  Harness h;
  h.policy.report_window_frames = 2;
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            nullptr, RuntimeMode::live);
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  for (std::uint64_t seq = 2; seq <= 3; ++seq)
    h.apply(h.gateway_input(seq, h.frame(seq, h.order_report(child, 5, 0, 1))),
            Producer::io_private);
  auto d =
      h.apply(h.gateway_input(4, h.frame(4, h.order_report(child, 5, 0, 1))), Producer::io_private);
  BOOST_TEST(d.code == "REPORT_WINDOW_EXHAUSTED");
  BOOST_TEST(h.state().sessions.at(h.session)->frozen);
  BOOST_TEST(h.state().account_fenced);
}

// A replay batch applies records by their ORIGINAL numbers: already-applied originals
// are observations and old fills never become new activity.
BOOST_AUTO_TEST_CASE(replay_batch_uses_original_numbers) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  auto f1 = h.frame(1, h.order_report(child, 5, 0, 1));
  auto f2 = h.frame(2, h.fill(child, 1, 2, 2, 3));
  auto f3 = h.frame(3, h.fill(child, 2, 1, 3, 2));
  h.apply(h.gateway_input(1, f1), Producer::io_private);
  h.apply(h.gateway_input(2, f2), Producer::io_private);
  wire::ReplayBatch batch;
  batch.request_id = make_id<CommandId>(0xBB, 1).bytes();
  batch.first_original_seq = 2;
  batch.last_original_seq = 3;
  batch.records.value = {original(f2, 2), original(f3, 3)};
  batch.complete = true;
  h.apply(h.gateway_input(4, h.frame(4, batch)), Producer::io_private);
  BOOST_TEST(h.parent(id).confirmed == q(3));
  BOOST_TEST(h.child(child).historical == 3);
  BOOST_TEST(h.state().sessions.at(h.session)->applied == 3u);
}

// Stop-and-reconcile restart: READY waits for prior-run children and the barrier.
BOOST_AUTO_TEST_CASE(restart_barrier) {
  Harness h;
  auto prior = make_id<ChildId>(0x7F, 9);
  auto binding = h.binding();
  binding.prior_run_unresolved = {prior};
  binding.new_run_barrier = false;
  h.runtime = std::make_unique<CoreRuntime>(binding, h.finance, h.gateway, h.permits.get(), nullptr,
                                            RuntimeMode::live);
  BOOST_TEST(h.apply(AdminInput{AdminKind::ready, {}, 0, ""}, Producer::admin).code == "NOT_READY");
  BOOST_TEST(h.apply(AdminInput{AdminKind::new_run_barrier, {}, 0, ""}, Producer::admin).code ==
             "PRIOR_RUN_UNRESOLVED");
  h.apply(AdminInput{AdminKind::prior_child_resolved, {prior.bytes()}, 0, ""}, Producer::admin);
  h.apply(AdminInput{AdminKind::new_run_barrier, {}, 0, ""}, Producer::admin);
  h.apply(AdminInput{AdminKind::ready, {}, 0, ""}, Producer::admin);
  BOOST_TEST(static_cast<int>(h.state().lifecycle) == static_cast<int>(RunLifecycle::ready));
}

// Shutdown revokes authority, cancels live orders, drains only on resolution, and
// seals only on confirmation; timeout fails with unresolved state visible.
BOOST_AUTO_TEST_CASE(shutdown_drain_and_seal) {
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.report(h.order_report(child, 5, 0, 1));
    h.apply(AdminInput{AdminKind::shutdown, {}, 0, "operator"}, Producer::admin);
    BOOST_TEST(static_cast<int>(h.state().lifecycle) == static_cast<int>(RunLifecycle::stopping));
    BOOST_TEST(static_cast<int>(h.child(child).cancellation) ==
               static_cast<int>(c::Cancellation::requested));
    BOOST_TEST(h.apply(AdminInput{AdminKind::seal_confirmed, {}, 0, ""}, Producer::admin).code ==
               "NOT_DRAINED");
    h.report(h.order_report(child, 5, 0, 3, 4)); // cancel confirmed, nothing filled
    // Stop latched fences were ACKed? The run fence covered a delivered activation.
    for (const auto &[generation, row] : h.state().fences)
      if (row.state == FenceState::requested) {
        FenceAckV1 a;
        a.base.run = row.request.run;
        a.base.boot = row.request.boot;
        a.base.generation = generation;
        for (const auto &aid : row.request.affected)
          a.dispositions.push_back({aid, SendDisposition::full});
        h.apply(a, Producer::io_safety);
      }
    BOOST_TEST(static_cast<int>(h.state().lifecycle) == static_cast<int>(RunLifecycle::draining));
    h.apply(AdminInput{AdminKind::seal_confirmed, {}, 0, ""}, Producer::admin);
    BOOST_TEST(static_cast<int>(h.state().lifecycle) == static_cast<int>(RunLifecycle::sealed));
  }
  {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.report(h.order_report(child, 5, 0, 1));
    h.apply(AdminInput{AdminKind::shutdown, {}, h.now + 5, "operator"}, Producer::admin);
    h.now += 5;
    for (const auto &fired : h.runtime->due_timers(h.now, 64))
      h.apply(fired, Producer::timer);
    BOOST_TEST(static_cast<int>(h.state().lifecycle) == static_cast<int>(RunLifecycle::failed));
    BOOST_TEST(h.child(child).unresolved == 5); // nothing force-released
  }
}

// Material journal loss fences new admission/dispatch on the next input.
BOOST_AUTO_TEST_CASE(journal_loss_fences_account) {
  Harness h;
  LossyJournal lossy(4);
  h.runtime = std::make_unique<CoreRuntime>(h.binding(), h.finance, h.gateway, h.permits.get(),
                                            &lossy, RuntimeMode::live);
  h.start();
  h.market({h.candidate()});
  BOOST_TEST(h.state().account_fenced);
  BOOST_TEST(h.state().account_fence_reasons.contains("JOURNAL_LOSS"));
  BOOST_TEST(
      h.apply(ApiCommandInput{h.command(c::CoreOperation::submit_parent, std::nullopt, h.spec(5))})
          .code == "ACCOUNT_FENCED");
}

// A snapshot is one coherent cut: rows, finance revision and cut come from one root.
BOOST_AUTO_TEST_CASE(snapshot_is_coherent) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.report(h.fill(child, 1, 2, 2, 3));
  auto snap = h.runtime->snapshot();
  BOOST_TEST(snap.cut == h.state().last_core_seq);
  BOOST_TEST(snap.finance_revision == h.state().finance->revision());
  BOOST_TEST(snap.account.revision == snap.finance_revision);
  BOOST_REQUIRE(snap.parents.size() == 1u);
  const auto &p = snap.parents[0];
  BOOST_TEST(p.confirmed.amount == q(2));
  BOOST_TEST(p.maximum_still_fillable.amount == q(3));
  BOOST_TEST(p.residual.amount == q(3));
  BOOST_REQUIRE(snap.unresolved_children.size() == 1u);
  BOOST_TEST(snap.unresolved_children[0].historical_filled == 2);
  BOOST_TEST(snap.unresolved_children[0].maximum_still_fillable == 3);
  BOOST_TEST(snap.waves.size() == 1u);
  // Rows satisfy the shared v2 projection validators.
  auto checked_parent = c::validate(p);
  BOOST_TEST(bool(checked_parent), (checked_parent ? "" : checked_parent.error().code));
  auto checked_child = c::validate(snap.unresolved_children[0]);
  BOOST_TEST(bool(checked_child), (checked_child ? "" : checked_child.error().code));
}

// ---------------------------------------------------------------------------------------
// Gateway coverage contract and resume (runtime_types.hpp GatewayInputV1 / ControlKind)
// ---------------------------------------------------------------------------------------
namespace {
// A frame at `seq` carrying the gateway's coverage proof `previous`.
GatewayInputV1 proven(const Harness &h, std::uint64_t seq, wire::GatewayPayload payload,
                      std::optional<std::uint64_t> previous) {
  auto input = h.gateway_input(seq, h.frame(seq, std::move(payload)));
  input.previous_report_seq = previous;
  return input;
}
// Number of resume controls the core has emitted.
std::size_t resumes(const Harness &h) {
  return static_cast<std::size_t>(
      std::count_if(h.gateway.controls.begin(), h.gateway.controls.end(),
                    [](const ControlIntent &c) { return c.kind == ControlKind::resume; }));
}
} // namespace

// A heartbeat at position 2 is never forwarded; report 3 arrives with the proof that
// (1, 3) is non-material and applies in order without renumbering or a replay request.
BOOST_AUTO_TEST_CASE(coverage_proof_spans_nonmaterial_positions) {
  Harness h;
  h.start();
  BOOST_TEST(resumes(h) == 1u); // ready at cut 0 with nothing pending: resume at once
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  BOOST_TEST(h.apply(proven(h, 1, h.order_report(child, 5, 0, 1), 0), Producer::io_private).code !=
             "BUFFERED");
  h.apply(proven(h, 3, h.fill(child, 1, 2, 2, 3), 1), Producer::io_private);
  const auto &session = *h.state().sessions.at(h.session);
  BOOST_TEST(session.applied == 3u);
  BOOST_TEST(!session.gap);
  BOOST_TEST(session.window.empty());
  BOOST_TEST(h.child(child).historical == 2);
  BOOST_TEST(std::none_of(h.gateway.controls.begin(), h.gateway.controls.end(),
                          [](const ControlIntent &c) { return c.kind == ControlKind::replay; }));
}

// Without a proof the strict rule holds: report 3 after 1 is a gap, buffered and fenced.
BOOST_AUTO_TEST_CASE(unproven_sparse_report_is_a_gap) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.apply(proven(h, 1, h.order_report(child, 5, 0, 1), std::nullopt), Producer::io_private);
  BOOST_TEST(
      h.apply(proven(h, 3, h.fill(child, 1, 2, 2, 3), std::nullopt), Producer::io_private).code ==
      "BUFFERED");
  BOOST_TEST(h.state().sessions.at(h.session)->gap);
  BOOST_TEST(h.child(child).historical == 0);
}

// A proof that starts beyond the applied cursor cannot establish coverage: the frame is
// buffered and the interval requested; nothing economic applies
// until a frame chains from the cursor, after which the buffer drains in order.
BOOST_AUTO_TEST_CASE(unestablished_coverage_buffers_and_chains) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto id = h.submit(h.spec(5));
  auto child = h.authorize(id, 5);
  h.apply(proven(h, 1, h.order_report(child, 5, 0, 1), 0), Producer::io_private);
  BOOST_TEST(h.apply(proven(h, 6, h.fill(child, 2, 1, 3, 2), 4), Producer::io_private).code ==
             "BUFFERED");
  BOOST_TEST(h.state().sessions.at(h.session)->gap);
  BOOST_TEST(h.child(child).historical == 0);
  // The uncovered interval is requested (a session fence is emitted only while delivered
  // activations remain; this child's activation retired with its accepted report).
  auto replay = std::find_if(h.gateway.controls.begin(), h.gateway.controls.end(),
                             [](const ControlIntent &c) { return c.kind == ControlKind::replay; });
  BOOST_REQUIRE(replay != h.gateway.controls.end());
  BOOST_TEST(replay->first_report == 2u);
  BOOST_TEST(replay->last_report == 5u);
  BOOST_TEST(resumes(h) == 1u); // the gap never earns a resume of its own
  h.apply(proven(h, 4, h.fill(child, 1, 2, 2, 3), 1), Producer::io_private);
  const auto &session = *h.state().sessions.at(h.session);
  BOOST_TEST(session.applied == 6u);
  BOOST_TEST(session.window.empty());
  BOOST_TEST(!session.gap);
  BOOST_TEST(h.child(child).historical == 3);
}

// A proof that contradicts applied history, or names no earlier position, freezes.
BOOST_AUTO_TEST_CASE(contradicting_or_invalid_proof_freezes) {
  for (const auto &[previous, code] : std::vector<std::pair<std::uint64_t, std::string>>{
           {1, "COVERAGE_CONTRADICTION"}, {5, "COVERAGE_PROOF_INVALID"}}) {
    Harness h;
    h.start();
    h.market({h.candidate()});
    auto id = h.submit(h.spec(5));
    auto child = h.authorize(id, 5);
    h.apply(proven(h, 1, h.order_report(child, 5, 0, 1), 0), Producer::io_private);
    h.apply(proven(h, 3, h.fill(child, 1, 2, 2, 3), 1), Producer::io_private);
    h.apply(proven(h, 5, h.fill(child, 2, 1, 3, 2), previous), Producer::io_private);
    const auto &session = *h.state().sessions.at(h.session);
    BOOST_TEST(session.frozen, code);
    BOOST_TEST(session.applied == 3u);
    BOOST_TEST(h.child(child).historical == 2);
  }
}

// Resume is owed by a ready fact and emitted only when the applied cursor covers the
// gateway's cut; a disconnect cancels the debt and a new ready fact earns a new resume.
BOOST_AUTO_TEST_CASE(resume_waits_for_coverage_and_is_per_ready_fact) {
  Harness h;
  h.apply(AdminInput{AdminKind::ready, {}, 0, ""}, Producer::admin);
  h.apply(AdminInput{AdminKind::start_running, {}, 0, ""}, Producer::admin);
  auto incarnation = must(ConnectionIncarnation::make(1));
  h.apply(SessionFactV1{h.session, incarnation, SessionFactKind::ready, 2}, Producer::io_safety);
  BOOST_TEST(resumes(h) == 0u); // the gateway delivered through 2; the core applied 0
  BOOST_TEST(h.state().sessions.at(h.session)->resume_owed);
  h.apply(proven(h, 2, wire::Heartbeat{}, 0), Producer::io_private);
  BOOST_TEST(h.state().sessions.at(h.session)->applied == 2u);
  BOOST_TEST(resumes(h) == 1u);
  BOOST_TEST(h.gateway.controls.back().first_report == 2u);
  h.apply(SessionFactV1{h.session, incarnation, SessionFactKind::disconnect, 2},
          Producer::io_safety);
  BOOST_TEST(!h.state().sessions.at(h.session)->resume_owed);
  h.apply(SessionFactV1{h.session, must(ConnectionIncarnation::make(2)), SessionFactKind::ready, 2},
          Producer::io_safety);
  BOOST_TEST(resumes(h) == 2u);
}
