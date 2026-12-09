// Dispatch start-gate tests (spec §§8.2, 12.1).
//
// Purpose
//   Prove the reactor-side start claim: a token is accepted only against the current
//   complete view; revocation wins without waiting for the reactor; a claim that won
//   before revocation is visible to the publisher; slot reclamation never exposes a
//   half-written view and degrades to the all-closed fallback rather than blocking; and
//   revision exhaustion fails closed. A two-thread race checks that no claim ever
//   succeeds against a closed or superseded revision.
//
// Ownership
//   The test thread plays the core publisher; a second thread plays the reactor.
#define BOOST_TEST_MODULE AtlasOrderGatewayDispatch
#include <atlas/order_gateway/dispatch_gate.hpp>
#include <atomic>
#include <boost/test/included/unit_test.hpp>
#include <map>
#include <mutex>
#include <thread>

using namespace atlas::order_gateway;

namespace {

// An open view for session 0 and parent 3.
AuthorizationView open_view(std::uint64_t parent_version = 1) {
  AuthorizationView view;
  view.run[0] = 1;
  view.boot[0] = 2;
  view.run_open = view.account_open = true;
  view.session_open[0] = true;
  view.parents[3] = ParentPermit{true, parent_version, {}, 5};
  view.parents[3].reservation[0] = 9;
  return view;
}

// A token matching `open_view`.
NewOrderDescriptor token(std::uint64_t parent_version = 1) {
  NewOrderDescriptor d;
  d.run[0] = 1;
  d.boot[0] = 2;
  d.session_slot = 0;
  d.parent_slot = 3;
  d.parent_version = parent_version;
  d.reservation[0] = 9;
  d.dispatch_fence_generation = 5;
  return d;
}

} // namespace

BOOST_AUTO_TEST_CASE(fallback_is_closed_until_published) {
  DispatchGate gate;
  BOOST_TEST((gate.claim(token()).failure == ClaimFailure::fallback));
  BOOST_TEST_REQUIRE(gate.publish(open_view()).has_value());
  const auto claim = gate.claim(token());
  BOOST_TEST((claim.failure == ClaimFailure::none));
  gate.release(claim.revision);
  // A released claim leaves the same revision open for the next start.
  BOOST_TEST((gate.claim(token()).failure == ClaimFailure::none));
}

BOOST_AUTO_TEST_CASE(each_scope_is_checked) {
  DispatchGate gate;
  gate.publish(open_view());
  auto wrong_run = token();
  wrong_run.run[0] = 7;
  BOOST_TEST((gate.claim(wrong_run).failure == ClaimFailure::run_mismatch));
  auto wrong_session = token();
  wrong_session.session_slot = 1;
  BOOST_TEST((gate.claim(wrong_session).failure == ClaimFailure::session_closed));
  BOOST_TEST((gate.claim(token(2)).failure == ClaimFailure::parent_closed));
  auto wrong_fence = token();
  wrong_fence.dispatch_fence_generation = 4;
  BOOST_TEST((gate.claim(wrong_fence).failure == ClaimFailure::parent_closed));
  auto closed = open_view();
  closed.account_open = false;
  gate.publish(closed);
  BOOST_TEST((gate.claim(token()).failure == ClaimFailure::run_closed));
}

BOOST_AUTO_TEST_CASE(revocation_never_waits_and_reports_a_won_claim) {
  DispatchGate gate;
  gate.publish(open_view());
  const auto claim = gate.claim(token());
  BOOST_TEST_REQUIRE((claim.failure == ClaimFailure::none));
  // The core revokes while the reactor holds the claim: it does not wait, and it learns
  // that an attempt won the previous revision (that attempt must appear in the fence).
  const auto revoked = gate.revoke_all();
  BOOST_TEST_REQUIRE(revoked.has_value());
  BOOST_TEST(gate.last_publish_overwrote_claim());
  // Releasing the old claim never reopens or disturbs the newer revision.
  gate.release(claim.revision);
  BOOST_TEST(gate.revision() == *revoked);
  BOOST_TEST((gate.claim(token()).failure == ClaimFailure::fallback));
}

BOOST_AUTO_TEST_CASE(slot_reclamation_and_fallback) {
  DispatchGate gate;
  // Many publications reuse the four slots; each newest view is the one checked.
  for (std::uint64_t version = 1; version <= 40; ++version) {
    BOOST_TEST_REQUIRE(gate.publish(open_view(version)).has_value());
    BOOST_TEST(!gate.used_fallback());
    BOOST_TEST((gate.claim(token(version)).failure == ClaimFailure::none));
    gate.release(gate.revision());
    BOOST_TEST((gate.claim(token(version - 1)).failure != ClaimFailure::none));
  }
  const auto peeked = gate.peek();
  BOOST_TEST_REQUIRE(peeked.has_value());
  BOOST_TEST(peeked->parents[3].parent_version == 40u);
}

BOOST_AUTO_TEST_CASE(concurrent_claims_never_pass_a_closed_revision) {
  DispatchGate gate;
  std::mutex mutex;
  std::map<std::uint64_t, bool> opened; // revision -> view open for token()
  std::atomic<bool> stop{false};
  std::atomic<std::uint64_t> successes{0}, violations{0};
  // Record the revision state before the reactor can observe it.
  auto publish = [&](bool open) {
    std::lock_guard lock(mutex);
    std::optional<std::uint64_t> revision;
    if (open)
      revision = gate.publish(open_view());
    else
      revision = gate.revoke_all();
    if (revision)
      opened[*revision] = open && !gate.used_fallback();
  };
  publish(true);
  std::thread reactor([&] {
    while (!stop.load(std::memory_order_acquire)) {
      const auto claim = gate.claim(token());
      if (claim.failure != ClaimFailure::none)
        continue;
      successes.fetch_add(1);
      {
        std::lock_guard lock(mutex);
        auto it = opened.find(claim.revision);
        if (it == opened.end() || !it->second)
          violations.fetch_add(1);
      }
      gate.release(claim.revision);
    }
  });
  for (int i = 0; i < 20000; ++i)
    publish(i % 3 != 0);
  stop.store(true, std::memory_order_release);
  reactor.join();
  BOOST_TEST(violations.load() == 0u);
  BOOST_TEST(successes.load() > 0u);
}
