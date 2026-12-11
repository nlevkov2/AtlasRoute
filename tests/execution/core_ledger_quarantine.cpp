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
//       revision unchanged.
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

  // Build the ledger's initial state and a fresh live runtime over it.
  LedgerHarness() : Harness(false) {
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
    runtime = std::make_unique<CoreRuntime>(binding(), ledger, gateway, permits.get(),
                                            journal.get(), RuntimeMode::live);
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
