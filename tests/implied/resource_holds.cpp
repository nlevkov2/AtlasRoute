// T5 resource identity, hold, component-lock, opaque-mode and release-proof tests
// (ticker-plant spec §§7.1, 7.2, 9, 15.1 V11–V13).
//
// Purpose
//   Show that holds reduce published residual capacity without being subtracted twice,
//   that a wave lock blocks its whole component (including PRIVATE_RESOLVED_PUBLIC_PENDING),
//   that rank/version/lineage transitions never replenish unresolved liquidity, that
//   known-origin and opaque actions never combine on one component, and that only a
//   qualifying public proof (same channel/epoch watermark, or causal-after installed
//   snapshot) permits release, and that an overlay repeating the installed revision is
//   accepted only as an identical retry. Hold overlays and wave proofs are doubles of the agreed
//   risk/gateway contracts; the plant never releases or mutates a reservation.
#define BOOST_TEST_MODULE AtlasTickerHolds
#include <boost/test/included/unit_test.hpp>

#include "ticker_harness.hpp"

using namespace ticker_test;

namespace {
c::SourceHold hold(const Harness &h, InstrumentId id, Side resting, std::int64_t price,
                   std::int64_t lots) {
  c::SourceHold out;
  out.resource = h.key(id, resting, price);
  out.quantity = ContractQty::make(lots).value();
  out.conflict = h.owner_conflict();
  return out;
}
ComponentLock lock(const Harness &h, c::WaveReconciliation phase) {
  ComponentLock out;
  out.conflict = h.owner_conflict();
  out.topology_revision = 1;
  out.wave = WaveId::generated(5, 1).value();
  out.phase = phase;
  return out;
}
std::optional<std::int64_t> lookup(const void *p, const c::PrimitiveResourceKey &k) {
  return static_cast<const TickerPlant *>(p)->raw_quantity(k);
}
c::ChannelCut cut(std::uint32_t packet, std::uint32_t message, std::uint64_t event,
                  std::uint32_t epoch = 1) {
  c::ChannelCut out;
  out.channel = ChannelId(kChannel);
  out.epoch = ChannelEpoch::make(epoch).value();
  out.packet = seq<PacketSeq>(packet);
  out.message_ordinal = message;
  out.event_ordinal = event;
  return out;
}
} // namespace

BOOST_AUTO_TEST_CASE(holds_reduce_residual_once) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}}, {B, Side::buy, {{9820, 8}}}});
  h.settle();
  BOOST_REQUIRE(local(h.plant->current(), 1)[0].maximum_bundles == 8);
  // Reserve 4 A: residual 6 A, so recipe 1 capacity becomes min(6, 8) = 6.
  const auto e = h.holds(1, {hold(h, A, Side::sell, 10000, 4)});
  BOOST_TEST(e.withdrawn_recipes >= 1u);
  // Withdrawal is immediate: the old 8-bundle row is not actionable before refresh.
  BOOST_TEST(!local(h.plant->current(), 1)[0].eligible);
  h.settle();
  const auto row = local(h.plant->current(), 1)[0];
  BOOST_TEST(row.maximum_bundles == 6);
  BOOST_TEST(row.eligible);
  // Direct A ask: 10 - 4 = 6.
  BOOST_TEST(
      rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[0].maximum_bundles == 6);
  // Portfolio check uses raw B and total H once: 6 bundles fit, 7 do not.
  std::vector<PortfolioEntry> six{{&row, 6}}, seven{{&row, 7}};
  BOOST_TEST((check_portfolio(six, h.plant->holds(), lookup, h.plant.get()) == Reason::none));
  BOOST_TEST(
      (check_portfolio(seven, h.plant->holds(), lookup, h.plant.get()) == Reason::illegal_quantum));
  auto widened = row;
  widened.maximum_bundles = 10;
  std::vector<PortfolioEntry> wide{{&widened, 7}};
  BOOST_TEST((check_portfolio(wide, h.plant->holds(), lookup, h.plant.get()) ==
              Reason::insufficient_source));
}

BOOST_AUTO_TEST_CASE(depletion_deficit_is_flagged_not_repaired) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}}, {B, Side::buy, {{9820, 8}}}});
  h.holds(1, {hold(h, A, Side::sell, 10000, 4)});
  // Public depletion arrives first: A shows 3 while 4 are still held (B < H).
  h.event({}, {{A, Side::sell, {{10000, 3}}}});
  h.settle();
  const auto direct = rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy);
  BOOST_REQUIRE(direct.size() == 1u);
  BOOST_TEST(direct[0].maximum_bundles == 0);
  BOOST_TEST(direct[0].depletion_deficit);
  BOOST_TEST(!direct[0].eligible);
  // H is not reduced by the plant.
  BOOST_TEST(h.plant->holds().held(h.key(A, Side::sell, 10000)) == 4);
}

BOOST_AUTO_TEST_CASE(overlay_validation) {
  Harness h;
  h.open_all();
  // Wrong run.
  HoldOverlay wrong;
  wrong.run = RunId::generated(41, 77).value();
  wrong.catalog = h.universe->catalog_ref.catalog;
  wrong.revision = 1;
  BOOST_TEST((h.plant->on_holds(h.next_core(), wrong).reason == Reason::wrong_run));
  // An opaque component hold is never a fabricated primitive key.
  auto opaque = hold(h, A, Side::sell, 10000, 1);
  opaque.opaque_component = true;
  BOOST_TEST((h.holds(1, {opaque}).reason == Reason::opaque_mode_conflict));
  BOOST_TEST(h.plant->holds().revision() == 0u);
  // Accept revision 2; an identical duplicate is idempotent; regression is refused.
  BOOST_TEST((h.holds(2, {hold(h, A, Side::sell, 10000, 1)}).reason == Reason::none));
  const auto pubs = h.plant->counters().publications;
  BOOST_TEST((h.holds(2, {hold(h, A, Side::sell, 10000, 1)}).reason == Reason::none));
  BOOST_TEST(h.plant->counters().publications == pubs);
  BOOST_TEST((h.holds(1, {}).reason == Reason::stale_revision));
  // Changed lock payload under the same revision is contradictory.
  BOOST_TEST((h.holds(2, {}, {lock(h, c::WaveReconciliation::open)}).reason ==
              Reason::hold_revision_conflict));
}

// Regression: an overlay repeating the installed revision used to be accepted whenever
// its lock/bridge counts matched, so a same-sized but different payload was silently
// treated as a duplicate. Identical (including reordered) retries are idempotent; any
// different quantity, key, lock or bridge is HOLD_REVISION_CONFLICT and the installed
// overlay, its derived capacity and the publication revision stay exactly as they were.
BOOST_AUTO_TEST_CASE(same_revision_overlay_must_match_completely) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}, {10010, 10}}}, {B, Side::buy, {{9820, 8}}}});
  h.settle();
  const LineageBridge bridge{ChannelId(kChannel), 1, h.owner_conflict(),
                             WaveId::generated(5, 2).value()};
  const auto a0 = hold(h, A, Side::sell, 10000, 2);
  const auto a1 = hold(h, A, Side::sell, 10010, 1);
  const auto open = lock(h, c::WaveReconciliation::open);
  BOOST_REQUIRE((h.holds(3, {a0, a1}, {open}, {bridge}).reason == Reason::none));
  const auto revision = h.plant->current().publication_revision;
  const auto refusals = h.plant->counters().hold_refusals;
  const auto installed = [&] {
    BOOST_TEST(h.plant->holds().revision() == 3u);
    BOOST_TEST(h.plant->holds().held(h.key(A, Side::sell, 10000)) == 2);
    BOOST_TEST(h.plant->holds().held(h.key(A, Side::sell, 10010)) == 1);
    BOOST_TEST(h.plant->holds().held(h.key(A, Side::sell, 10020)) == 0);
    BOOST_TEST(h.plant->holds().locked(h.owner_conflict()));
    BOOST_TEST(h.plant->holds().bridged(ChannelId(kChannel)));
    BOOST_TEST(h.plant->current().publication_revision == revision);
  };
  // Identical retry, and the same payload in a different row order: idempotent no-ops.
  BOOST_TEST((h.holds(3, {a0, a1}, {open}, {bridge}).reason == Reason::none));
  BOOST_TEST((h.holds(3, {a1, a0}, {open}, {bridge}).reason == Reason::none));
  installed();
  BOOST_TEST(h.plant->counters().hold_refusals == refusals);

  // Same sizes, different payloads: each is refused explicitly.
  auto more = a0;
  more.quantity = ContractQty::make(3).value();
  auto moved = a1;
  moved.resource = h.key(A, Side::sell, 10020);
  auto resolved = open;
  resolved.phase = c::WaveReconciliation::reconciled;
  auto other_wave = open;
  other_wave.wave = WaveId::generated(5, 9).value();
  auto retired = bridge;
  retired.retired_lineage = 2;
  const std::vector<std::pair<const char *, HoldOverlay>> conflicting = [&] {
    std::vector<std::pair<const char *, HoldOverlay>> out;
    const auto make = [&](std::vector<c::SourceHold> rows, std::vector<ComponentLock> locks,
                          std::vector<LineageBridge> bridges) {
      HoldOverlay overlay;
      overlay.run = h.universe->settings.run;
      overlay.catalog = h.universe->catalog_ref.catalog;
      overlay.revision = 3;
      overlay.holds = std::move(rows);
      overlay.locks = std::move(locks);
      overlay.bridges = std::move(bridges);
      return overlay;
    };
    out.push_back({"quantity", make({more, a1}, {open}, {bridge})});
    out.push_back({"key", make({a0, moved}, {open}, {bridge})});
    out.push_back({"lock phase", make({a0, a1}, {resolved}, {bridge})});
    out.push_back({"lock wave", make({a0, a1}, {other_wave}, {bridge})});
    out.push_back({"bridge", make({a0, a1}, {open}, {retired})});
    out.push_back({"duplicate row", make({a0, a0}, {open}, {bridge})});
    return out;
  }();
  for (const auto &[name, overlay] : conflicting) {
    BOOST_TEST_CONTEXT(name) {
      const auto effects = h.plant->on_holds(h.next_core(), overlay);
      BOOST_TEST((effects.reason == Reason::hold_revision_conflict));
      BOOST_TEST(!effects.published);
      installed();
    }
  }
  BOOST_TEST(h.plant->counters().hold_refusals == refusals + conflicting.size());
  // A malformed payload under the installed revision is a conflict too, not a fault that
  // could be mistaken for a fresh-revision validation failure.
  auto opaque = a0;
  opaque.opaque_component = true;
  BOOST_TEST((h.holds(3, {opaque, a1}, {open}, {bridge}).reason == Reason::hold_revision_conflict));
  installed();
  // The next revision is still accepted normally.
  BOOST_TEST((h.holds(4, {a0}).reason == Reason::none));
  BOOST_TEST(h.plant->holds().revision() == 4u);
  BOOST_TEST(h.plant->holds().held(h.key(A, Side::sell, 10010)) == 0);
  BOOST_TEST(!h.plant->holds().locked(h.owner_conflict()));
}

BOOST_AUTO_TEST_CASE(component_lock_blocks_second_wave) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 10}}}, {B, Side::buy, {{9820, 8}}}});
  h.settle();
  // §9.4: W reserves 4 of 10 and locks the component; private fill before depletion.
  h.holds(1, {hold(h, A, Side::sell, 10000, 4)},
          {lock(h, c::WaveReconciliation::private_resolved_public_pending)});
  h.settle();
  const auto &s = h.plant->current();
  // Diagnostic residual is at most 6, and no second wave is admitted on the component.
  const auto direct = rows(s, c::OpportunityKind::direct, A, Side::buy);
  BOOST_TEST(direct[0].maximum_bundles == 6);
  BOOST_TEST(!direct[0].eligible);
  BOOST_TEST((direct[0].reason == Reason::component_busy));
  const auto sp = local(s, 1);
  BOOST_TEST(!sp[0].eligible);
  BOOST_TEST((sp[0].reason == Reason::component_busy));
  BOOST_TEST((check_portfolio(std::vector<PortfolioEntry>{{&sp[0], 1}}, h.plant->holds(), lookup,
                              h.plant.get()) == Reason::component_busy));
  // A new generation showing 12 does not release W: still blocked, still held.
  h.event({}, {{A, Side::sell, {{10000, 12}}}});
  h.settle();
  BOOST_TEST(!rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[0].eligible);
  BOOST_TEST(
      rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[0].maximum_bundles == 8);
  // Risk reconciles and removes the hold once: the then-current book quantity applies.
  h.holds(2, {}, {});
  h.settle();
  const auto after = rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy);
  BOOST_TEST(after[0].eligible);
  BOOST_TEST(after[0].maximum_bundles == 12);
}

BOOST_AUTO_TEST_CASE(v11_resource_identity_across_transitions) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}}});
  const auto key = h.key(A, Side::sell, 10000);
  h.holds(1, {hold(h, A, Side::sell, 10000, 2)});
  // Rank shift (a better level inserted ahead), quantity update and delete/recreate at
  // the same price keep the same key in one lineage; the hold keeps applying.
  h.event({}, {{A, Side::sell, {{9999, 1}, {10000, 5}}}});
  BOOST_TEST(
      rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[1].consumption[0].key ==
      key);
  BOOST_TEST(
      rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[1].maximum_bundles == 3);
  h.event({}, {{A, Side::sell, {{10000, 7}}}});
  BOOST_TEST(
      rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy)[0].maximum_bundles == 5);
  h.event({}, {{A, Side::sell, {}}});
  h.event({}, {{A, Side::sell, {{10000, 4}}}});
  const auto recreated = rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy);
  BOOST_TEST(recreated[0].consumption[0].key == key);
  BOOST_TEST(recreated[0].maximum_bundles == 2); // hold not released by recreation
  // Recovery: new lineage gives a new key; the retained old-lineage bridge still blocks.
  BOOST_REQUIRE(bool(h.store->advance_lineage()));
  h.holds(2, {hold(h, A, Side::sell, 10000, 2)}, {},
          {LineageBridge{ChannelId(kChannel), key.lineage_epoch, h.owner_conflict(),
                         WaveId::generated(5, 1).value()}});
  h.event({}, {{A, Side::sell, {{10000, 4}}}});
  const auto rekeyed = rows(h.plant->current(), c::OpportunityKind::direct, A, Side::buy);
  BOOST_REQUIRE(rekeyed.size() == 1u);
  BOOST_TEST(!(rekeyed[0].consumption[0].key == key));
  BOOST_TEST(!rekeyed[0].eligible);
  BOOST_TEST((rekeyed[0].reason == Reason::public_reconciliation_required));
}

BOOST_AUTO_TEST_CASE(v13_opaque_or_known_never_sum) {
  Harness h;
  h.open_all();
  h.event({}, {{A, Side::sell, {{10000, 5}}},
               {A, Side::sell, {{10000, 5}}, c::BookDomain::disseminated_implied}});
  const auto &s = h.plant->current();
  const auto direct = rows(s, c::OpportunityKind::direct, A, Side::buy);
  const auto opaque = rows(s, c::OpportunityKind::disseminated_implied, A, Side::buy);
  BOOST_REQUIRE(direct.size() == 1u);
  BOOST_REQUIRE(opaque.size() == 1u);
  // Both share the owner component (ORIGIN_SCOPE_OWNER_FALLBACK).
  BOOST_TEST(direct[0].conflict == opaque[0].conflict);
  BOOST_TEST((check_portfolio(std::vector<PortfolioEntry>{{&direct[0], 5}}, h.plant->holds(),
                              lookup, h.plant.get()) == Reason::none));
  BOOST_TEST((check_portfolio(std::vector<PortfolioEntry>{{&opaque[0], 5}}, h.plant->holds(),
                              lookup, h.plant.get()) == Reason::none));
  BOOST_TEST(
      (check_portfolio(std::vector<PortfolioEntry>{{&direct[0], 1}, {&opaque[0], 1}},
                       h.plant->holds(), lookup, h.plant.get()) == Reason::opaque_mode_conflict));
  BOOST_TEST(
      (check_portfolio(std::vector<PortfolioEntry>{{&opaque[0], 1}, {&opaque[0], 1}},
                       h.plant->holds(), lookup, h.plant.get()) == Reason::opaque_mode_conflict));
}

BOOST_AUTO_TEST_CASE(v12_release_requires_qualifying_public_proof) {
  CommittedCut committed;
  committed.owner = ChannelId(kChannel);
  committed.epoch = ChannelEpoch::make(1).value();
  committed.committed = cut(200, 1, 79);
  committed.lineage = 1;
  committed.coherent = true;
  WaveProof proof;
  proof.wave = WaveId::generated(5, 1).value();
  proof.all_children_certain = true;
  proof.accounting_final = true;
  proof.any_economic_fill = true;
  // Missing fence: no release.
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  proof.fence = c::PublicationFence{};
  proof.fence->watermarks.push_back(cut(200, 3, 80));
  // Packet-equal, message-earlier commit (200,1,79) does not cover (200,3,80).
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  committed.committed = cut(200, 3, 80);
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) == Reason::none));
  // Private uncertainty or pending correction blocks even with coverage.
  proof.all_children_certain = false;
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  proof.all_children_certain = true;
  proof.correction_pending = true;
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  proof.correction_pending = false;
  // Wrong epoch: never compared numerically across a reset.
  committed.epoch = ChannelEpoch::make(2).value();
  committed.committed = cut(900, 9, 900, 2);
  BOOST_TEST(
      (check_release_proof(proof, std::span(&committed, 1)) == Reason::fence_epoch_mismatch));
  // Causal-after installed snapshot of the same owner qualifies; an ordinary commit at
  // the same cut is never treated as an installation.
  committed.epoch = ChannelEpoch::make(1).value();
  committed.committed = cut(150, 1, 50);
  SnapshotProof snap;
  snap.snapshot = c::SnapshotId::generated(8, 1).value();
  snap.owner = ChannelId(kChannel);
  snap.epoch = ChannelEpoch::make(1).value();
  snap.installed = cut(201, 1, 81);
  snap.lineage = 1;
  snap.causal_after_wave = true;
  proof.snapshots.push_back(snap);
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  committed.snapshot_installed = snap.installed;
  committed.snapshot = snap.snapshot;
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) == Reason::none));
  proof.snapshots[0].causal_after_wave = false;
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
  // Terminal zero-fill with proven zero effect needs no public fence.
  WaveProof zero;
  zero.all_children_certain = true;
  zero.accounting_final = true;
  zero.zero_effect_proven = true;
  BOOST_TEST((check_release_proof(zero, {}) == Reason::none));
  // Multi-channel vector: an unknown second channel is not covered.
  proof.snapshots.clear();
  committed.committed = cut(300, 1, 100);
  auto other = cut(10, 1, 10);
  other.channel = ChannelId(2);
  proof.fence->watermarks.push_back(other);
  BOOST_TEST((check_release_proof(proof, std::span(&committed, 1)) ==
              Reason::public_reconciliation_required));
}

BOOST_AUTO_TEST_CASE(adapter_records_snapshot_installation_separately) {
  Harness h;
  h.open_all();
  const auto committed = h.plant->adapter().committed(0);
  BOOST_TEST(committed.coherent);
  // Ordinary commits are never recorded as snapshot installations.
  BOOST_TEST(!committed.snapshot_installed.has_value());
  BOOST_TEST(committed.committed.packet.value() == h.packet);
}
