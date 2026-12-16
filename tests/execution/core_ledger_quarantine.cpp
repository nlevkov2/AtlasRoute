// Core OMS quarantine decisions against the REAL ledger adapter (core-ledger-quarantine).
//
// Purpose
//   The OMS `apply_group` takes its finance-quarantine branch only when the financial port
//   reports `delta.quarantined`; the test-only FakeFinance never does, so the isolated core
//   suites cannot reach it. This suite binds a live CoreRuntime to the production
//   LedgerFinancialPort (core/src/execution/ledger_financial_port.cpp) over the committed
//   catalog-contract-v2 shared bundle, with the same binding shape as engine/src/assembly.cpp
//   (policy hashes = ledger binding, catalog futures cash and limits; the catalog and
//   profile hashes here are fixed placeholders, not the bundle's), and drives one LAB:CL:M01
//   BUY 1 child through the real codec:
//     * an ordinary first group posts (decision OK, no quarantine event);
//     * a repeated group above the original order (cumulative 2 of 1, the simulator's
//       LATE_GROUP shape) is rolled back by the ledger as EXECUTION_HISTORY_GAP. The core
//       must commit that input with decision code EXECUTION_QUARANTINED (T10q-2, never OK),
//       emit `execution.quarantined` with the ledger's reason as its detail (T10q-1), fence
//       the account (FINANCE_ACCOUNT_FENCE) and leave history, fees and the finance
//       revision unchanged;
//     * (T10r-2) the same quarantine followed, in ONE transaction, by a benign duplicate
//       frame (a buffered repeat of an applied PublicationFence drained after it) keeps
//       the decision EXECUTION_QUARANTINED instead of the later DUPLICATE_FENCE;
//     * (T10r-3) a port that quarantines without naming a reason (the real ledger behind
//       a decorator that clears FinancialDelta.quarantine_code) yields the fixed
//       `execution.quarantined` detail FINANCE_QUARANTINE, never an empty one;
//     * (T11f F2) the reverse order, an in-order duplicate fence then the drained
//       quarantining group, commits COMMITTED EXECUTION_QUARANTINED, never a
//       DUPLICATE-kind decision carrying the quarantine code;
//     * (T11f F7) a ReplayBatch whose second original is buffered (a gap inside the batch,
//       which the codec admits: originals only need strictly increasing numbers) keeps
//       the first original's EXECUTION_QUARANTINED instead of the later BUFFERED.
//   Expected values are derived from the ledger source (reservations.cpp observe_posted,
//   ledger_financial_port.cpp project) and the oms.cpp quarantined branch, never read back.
//
// Scope
//   Core + real ledger in one process with the test RecordingGateway (no sockets, no
//   simulator). Not labelled `isolated`: the financial authority is the production one.
#define BOOST_TEST_MODULE AtlasCoreLedgerQuarantine
#include "harness.hpp"
#include <atlas/execution/ledger_financial_port.hpp>
#include <boost/test/included/unit_test.hpp>

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;

namespace {
// The production ledger port except that it never names a quarantine reason: every
// prepared delta's quarantine_code is cleared, as a port that predates T10q (or another
// adapter) may leave it. Everything else forwards unchanged.
struct UnnamedQuarantinePort final : FinancialPort {
  const FinancialPort &inner;
  explicit UnnamedQuarantinePort(const FinancialPort &port) : inner(port) {}
  // Forward, then drop the reason from the proposed delta.
  Result<PreparedFinance, FinancialError> prepare(const FinanceStateHandle &base,
                                                  const FinancialTxnKey &key,
                                                  std::uint64_t expected_revision,
                                                  std::span<const FinanceOperation> ops,
                                                  const FinancialContext &context) const override {
    auto prepared = inner.prepare(base, key, expected_revision, ops, context);
    if (prepared)
      prepared.value().delta.quarantine_code.clear();
    return prepared;
  }
  // Forward unchanged (the digest covers the next state, not the delta).
  c::Check validate(const PreparedFinance &prepared,
                    const FinanceStateHandle &base) const override {
    return inner.validate(prepared, base);
  }
  // Forward unchanged.
  c::AccountRiskSnapshot snapshot(const FinanceStateHandle &base) const override {
    return inner.snapshot(base);
  }
  // Forward unchanged.
  Result<PreparedFinance, FinancialError>
  recover(const FinanceStateHandle &base,
          const ValidatedFinancialRecovery &recovery) const override {
    return inner.recover(base, recovery);
  }
  // Forward unchanged (the ledger returns the prepared delta itself).
  const FinancialDelta &describe(const PreparedFinance &prepared) const override {
    return inner.describe(prepared);
  }
};

// A one-channel publication fence for `child` (channel 5, epoch 1, packet 10).
wire::PublicationFence fence_frame(const ChildId &child) {
  wire::PublicationFence f;
  f.child_id = child.bytes();
  f.terminal_report_seq = 1;
  f.fence.fence_id = make_id<c::FenceId>(0xF1, 1).bytes();
  f.fence.watermarks.value.push_back({5, 1, 10, 0, 1});
  return f;
}

// Shared v2 bundle (catalog, run, account limits) loaded through the config contracts.
const SharedContractBundle &bundle() {
  static auto loaded =
      load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  if (!loaded)
    throw std::runtime_error(loaded.error().code);
  return *loaded.value();
}

// The fixture Harness rebound to the production ledger: run, epoch, the routed instrument
// (LAB:CL:M01 from the bundle catalog) and the three policy hashes the ledger binding
// checks on every prepare. Every other Harness helper (commands, market, worker results,
// frames) is reused unchanged.
struct LedgerHarness : Harness {
  LedgerFinancialPort ledger;
  UnnamedQuarantinePort unnamed{ledger};

  // Build the ledger's initial state and a fresh live runtime over it; with
  // `unnamed_quarantine` the runtime sees the ledger through UnnamedQuarantinePort.
  explicit LedgerHarness(bool unnamed_quarantine = false) : Harness(false) {
    const auto &manifest = bundle().configuration;
    instrument = must(InstrumentId::generated(1, 1)); // 0100..0001..: LAB:CL:M01
    const auto *spec = bundle().foundation->catalog->find(instrument);
    if (!spec)
      throw std::runtime_error("catalog has no LAB:CL:M01");
    policy.run = manifest.run;
    policy.epoch = manifest.epoch;
    policy.config_hash = bundle().root;
    policy.catalog_hash = sha256("catalog-hash");
    policy.profile_hash = sha256("profile-hash");
    session.run = policy.run;
    policy.routes.clear();
    policy.routes.push_back({instrument, session, QuantityDomain::contract,
                             c::AccountScope::futures, 1, spec->catalog_epoch.value(),
                             spec->definition_version});
    initial = must(LedgerFinancialPort::initial(
        manifest.run,
        LedgerPortBinding{policy.config_hash, policy.catalog_hash, policy.profile_hash},
        bundle().foundation->catalog, manifest.account_limits, manifest.authoritative.futures_cash,
        manifest.authoritative.broker_cash, {}, {}));
    journal =
        std::make_unique<MemoryJournal>(policy.run, policy.host, policy.boot, policy.config_hash);
    const FinancialPort &port = unnamed_quarantine ? static_cast<const FinancialPort &>(unnamed)
                                                   : static_cast<const FinancialPort &>(ledger);
    runtime = std::make_unique<CoreRuntime>(binding(), port, gateway, permits.get(), journal.get(),
                                            RuntimeMode::live);
  }

  // One CL BUY execution group at 70.00 with the catalog's cumulative fee (fee policy 1:
  // USD 1 per lot at money scale 8; allocation policy 2), as a single-fragment payload.
  wire::ExecutionFragment group(const ChildId &child, std::uint64_t execution,
                                std::uint64_t quantity, std::uint64_t cumulative) const {
    const auto price = must(Rational::make(70));
    wire::EconomicGroup g;
    g.execution_id = make_id<ExecutionId>(0x88, execution).bytes();
    g.child_id = child.bytes();
    g.group_version = 1;
    g.instrument_id = instrument.bytes();
    g.target_quantity = quantity;
    g.target_price = price;
    g.cumulative_target_quantity = cumulative;
    g.target_leaves = 0;
    g.postings.value.push_back({instrument.bytes(), static_cast<std::int64_t>(quantity), price, 2});
    g.cumulative_fees.value.push_back({1, static_cast<std::int64_t>(cumulative) * 100'000'000});
    auto bytes = must(wire::encode(g));
    wire::ExecutionFragment f;
    f.report_id = make_id<c::ReportId>(0x99, execution).bytes();
    f.child_id = child.bytes();
    f.execution_id = g.execution_id;
    f.group_version = 1;
    f.fragment_index = 0;
    f.fragment_count = 1;
    f.group_hash = sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()}).bytes;
    f.fragment.value = bytes;
    return f;
  }

  // One BUY 1 child of a fresh parent whose first group (1 lot) posted: the shape both
  // quarantine cases start from. Returns the child and the decision of that group.
  std::pair<ChildId, CoreDecision> filled_child() {
    start();
    market({candidate(10, 7000)});
    const auto parent = submit(spec(1));
    const auto child = authorize(parent, 1);
    report(order_report(child, 1, 0, 1));
    return {child, report(group(child, 1, 1, 1))};
  }

  // Committed public events named `kind`, as (child, detail) pairs.
  std::vector<std::pair<std::optional<ChildId>, std::string>> events(const std::string &kind) {
    std::vector<std::pair<std::optional<ChildId>, std::string>> out;
    for (const auto &event : state().events)
      if (event.kind == kind)
        out.emplace_back(event.child, event.detail);
    return out;
  }
};
} // namespace

// A repeated group above the child's original order: the real ledger quarantines it as
// EXECUTION_HISTORY_GAP, and the core commits a distinct EXECUTION_QUARANTINED decision
// whose execution.quarantined event names that reason.
BOOST_AUTO_TEST_CASE(overfill_group_commits_execution_quarantined_with_ledger_reason) {
  LedgerHarness h;
  h.start();
  h.market({h.candidate(10, 7000)});
  const auto parent = h.submit(h.spec(1));
  const auto child = h.authorize(parent, 1);
  BOOST_REQUIRE_EQUAL(h.child(child).original, 1);
  h.report(h.order_report(child, 1, 0, 1));
  const auto first = h.report(h.group(child, 1, 1, 1));
  BOOST_TEST(static_cast<int>(first.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(first.code == "OK");
  BOOST_REQUIRE_EQUAL(h.child(child).historical, 1);
  BOOST_TEST(h.events("execution.quarantined").empty());
  BOOST_REQUIRE(!h.state().account_fenced);
  const auto revision = first.finance_revision;

  // Cumulative 2 = 1 + 1 passes the accounting history step; posted 2 > original 1 is
  // refused by observe_posted and rolled back (no economics change).
  const auto late = h.report(h.group(child, 2, 1, 2));
  BOOST_TEST(static_cast<int>(late.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(late.code == "EXECUTION_QUARANTINED");
  BOOST_TEST(late.finance_revision == revision);
  const auto quarantined = h.events("execution.quarantined");
  BOOST_REQUIRE_EQUAL(quarantined.size(), 1U);
  BOOST_TEST((quarantined[0].first == std::optional<ChildId>{child}));
  BOOST_TEST(quarantined[0].second == "EXECUTION_HISTORY_GAP");
  BOOST_TEST(h.state().account_fenced);
  BOOST_TEST(h.state().account_fence_reasons.contains("FINANCE_ACCOUNT_FENCE"));
  BOOST_TEST(h.child(child).historical == 1); // the overfill posted nothing
  BOOST_TEST(h.events("wave.late_execution").empty());
}

// T10r-2: a buffered benign duplicate drained after the quarantining group in the same
// transaction does not relabel the commit. Report N+2 (a repeat of the child's applied
// PublicationFence, alone a DUPLICATE_FENCE) arrives first and is buffered; report N+1 (the
// overfill group) then applies in order (quarantine) and drains N+2. The one decision must
// stay COMMITTED EXECUTION_QUARANTINED; the quarantine and account fence are committed.
BOOST_AUTO_TEST_CASE(later_benign_frame_keeps_execution_quarantined_code) {
  LedgerHarness h;
  const auto [child, first] = h.filled_child();
  BOOST_REQUIRE(first.code == "OK");
  const auto fenced = h.report(fence_frame(child));
  BOOST_REQUIRE(static_cast<int>(fenced.kind) == static_cast<int>(DecisionKind::committed));
  const auto base = h.report_seq;
  const auto buffered = h.apply(h.gateway_input(base + 2, h.frame(base + 2, fence_frame(child))),
                                Producer::io_private);
  BOOST_REQUIRE(buffered.code == "BUFFERED");
  const auto both = h.apply(h.gateway_input(base + 1, h.frame(base + 1, h.group(child, 2, 1, 2))),
                            Producer::io_private);
  h.report_seq = base + 2;
  BOOST_TEST(static_cast<int>(both.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(both.code == "EXECUTION_QUARANTINED");
  BOOST_TEST(h.state().sessions.begin()->second->applied == base + 2); // N+2 was drained
  const auto quarantined = h.events("execution.quarantined");
  BOOST_REQUIRE_EQUAL(quarantined.size(), 1U);
  BOOST_TEST(quarantined[0].second == "EXECUTION_HISTORY_GAP");
  BOOST_TEST(h.state().account_fenced);
  // The same repeat alone is still the benign duplicate it was.
  BOOST_TEST(h.report(fence_frame(child)).code == "DUPLICATE_FENCE");
}

// T10r-3: a quarantining port that names no reason gets the fixed detail.
BOOST_AUTO_TEST_CASE(unnamed_quarantine_gets_fixed_detail) {
  LedgerHarness h(true);
  const auto [child, first] = h.filled_child();
  BOOST_REQUIRE(first.code == "OK");
  const auto late = h.report(h.group(child, 2, 1, 2));
  BOOST_TEST(late.code == "EXECUTION_QUARANTINED");
  const auto quarantined = h.events("execution.quarantined");
  BOOST_REQUIRE_EQUAL(quarantined.size(), 1U);
  BOOST_TEST(quarantined[0].second == "FINANCE_QUARANTINE");
  BOOST_TEST(h.state().account_fenced);
}

// T11f F2: reverse order of the T10r-2 case. Report N+2 (the overfill group) arrives first
// and is buffered; report N+1 (a repeat of the child's applied PublicationFence) then
// applies in order as a DUPLICATE_FENCE (kind duplicate) and drains N+2, which finance
// quarantines. The decision must be COMMITTED EXECUTION_QUARANTINED: the quarantine
// branch sets the kind as well as the code.
BOOST_AUTO_TEST_CASE(drained_quarantine_after_duplicate_fence_is_committed) {
  LedgerHarness h;
  const auto [child, first] = h.filled_child();
  BOOST_REQUIRE(first.code == "OK");
  BOOST_REQUIRE(static_cast<int>(h.report(fence_frame(child)).kind) ==
                static_cast<int>(DecisionKind::committed));
  const auto base = h.report_seq;
  const auto buffered = h.apply(
      h.gateway_input(base + 2, h.frame(base + 2, h.group(child, 2, 1, 2))), Producer::io_private);
  BOOST_REQUIRE(buffered.code == "BUFFERED");
  const auto both = h.apply(h.gateway_input(base + 1, h.frame(base + 1, fence_frame(child))),
                            Producer::io_private);
  h.report_seq = base + 2;
  BOOST_TEST(static_cast<int>(both.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(both.code == "EXECUTION_QUARANTINED");
  BOOST_TEST(h.state().sessions.begin()->second->applied == base + 2); // N+2 was drained
  BOOST_REQUIRE_EQUAL(h.events("execution.quarantined").size(), 1U);
  BOOST_TEST(h.state().account_fenced);
}

// T11f F7: the ReplayBatch-original path of keep_severest_outcome. One batch carries the
// overfill group as original N+1 (applies in order, quarantined) and a fence as original
// N+3 (N+2 missing, so it is buffered: code BUFFERED without any frame being applied, a
// path the in-order and drain guards never see). The batch's one decision must keep
// COMMITTED EXECUTION_QUARANTINED; N+1 is applied and N+3 waits in the window.
BOOST_AUTO_TEST_CASE(replay_batch_buffered_original_keeps_execution_quarantined_code) {
  LedgerHarness h;
  const auto [child, first] = h.filled_child();
  BOOST_REQUIRE(first.code == "OK");
  const auto base = h.report_seq;
  // An original record is the frame's type and body: the encoded frame minus its 44-byte
  // header (length 4, version 2, type 2, run 16, epoch 8, sequence 8, endpoint 4).
  const auto original = [&](std::uint64_t seq, wire::GatewayPayload payload) {
    const auto bytes = h.frame(seq, std::move(payload));
    wire::OriginalReport record;
    record.wire_sequence = seq;
    record.type = static_cast<std::uint16_t>(bytes[6] | (bytes[7] << 8));
    record.body.value.assign(bytes.begin() + 44, bytes.end());
    return record;
  };
  wire::ReplayBatch batch;
  batch.request_id = make_id<CommandId>(0xB7, 1).bytes();
  batch.first_original_seq = base + 1;
  batch.last_original_seq = base + 3;
  batch.records.value.push_back(original(base + 1, h.group(child, 2, 1, 2)));
  batch.records.value.push_back(original(base + 3, fence_frame(child)));
  batch.complete = true;
  const auto decision =
      h.apply(h.gateway_input(base + 1, h.frame(base + 1, batch)), Producer::io_private);
  BOOST_TEST(static_cast<int>(decision.kind) == static_cast<int>(DecisionKind::committed));
  BOOST_TEST(decision.code == "EXECUTION_QUARANTINED");
  const auto &session = *h.state().sessions.begin()->second;
  BOOST_TEST(session.applied == base + 1);
  BOOST_TEST(session.window.contains(base + 3));
  BOOST_REQUIRE_EQUAL(h.events("execution.quarantined").size(), 1U);
  BOOST_TEST(h.state().account_fenced);
}
