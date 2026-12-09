// core-receiver-bridge (ISOLATED: FakeFinance + RecordingGateway doubles; receiver
// outputs are constructed values, not a running receiver).
//
// Checks the receiver -> core translation: only VALID committed generations contribute
// public cuts, availability-only generations contribute none, withdrawals invalidate
// named instruments or the whole channel scope, outputs without either produce no core
// input, and the translated update drives the real core reducer (cut stored, dependent
// candidate removed, queued job superseded). Proves the bridge against the committed
// market_data types; it is not a live receiver/core run.
#define BOOST_TEST_MODULE core_receiver_bridge
#include <boost/test/included/unit_test.hpp>

#include "harness.hpp"
#include <atlas/execution/receiver_bridge.hpp>

using namespace atlas;
using namespace atlas::execution;
using namespace atlas::execution::test;
namespace c = atlas::contracts;
namespace md = atlas::market_data;

namespace {
// Committed generation at `packet` on channel 5 with the given validity.
std::shared_ptr<const md::MarketGeneration> generation(std::uint64_t packet, c::Validity validity) {
  auto g = std::make_shared<md::MarketGeneration>();
  g->cut = {ChannelId(5), must(ChannelEpoch::make(1)), must(PacketSeq::make(packet)), 0, packet};
  g->validity = validity;
  g->available = validity == c::Validity::valid;
  return g;
}
// Availability change over `instruments` (empty = whole channel).
md::AvailabilityChange change(bool available, std::vector<InstrumentId> instruments) {
  md::AvailabilityChange a;
  a.available = available;
  a.instruments = std::move(instruments);
  a.reason = available ? "RESTORED" : "GAP";
  return a;
}
} // namespace

// Only valid commits yield cuts; availability generations never do.
BOOST_AUTO_TEST_CASE(cuts_come_only_from_valid_commits) {
  md::RuntimeOutput out;
  out.reducer.commits = {generation(7, c::Validity::valid), generation(8, c::Validity::invalid)};
  out.reducer.availability_generations = {generation(9, c::Validity::valid)};
  auto update = market_update_from(out, {});
  BOOST_REQUIRE(update.has_value());
  BOOST_REQUIRE(update->committed_cuts.size() == 1u);
  BOOST_TEST(update->committed_cuts[0].packet.value() == 7u);
  BOOST_TEST(update->candidates.empty());
}

// Withdrawals invalidate named instruments or expand to the channel scope; a later
// restoration in the same output does not cancel the invalidation.
BOOST_AUTO_TEST_CASE(withdrawals_invalidate_scope) {
  Harness h;
  std::vector<InstrumentId> scope{h.instrument2, h.instrument};
  md::RuntimeOutput named;
  named.reducer.invalidations = {change(false, {h.instrument}), change(true, {h.instrument})};
  auto a = market_update_from(named, scope);
  BOOST_REQUIRE(a.has_value());
  BOOST_TEST(a->invalidated == std::vector<InstrumentId>{h.instrument},
             boost::test_tools::per_element());
  md::RuntimeOutput whole;
  whole.reducer.invalidations = {change(false, {})};
  auto b = market_update_from(whole, scope);
  BOOST_REQUIRE(b.has_value());
  auto expected = scope;
  std::sort(expected.begin(), expected.end());
  BOOST_TEST(b->invalidated == expected, boost::test_tools::per_element());
  md::RuntimeOutput quiet;
  quiet.reducer.invalidations = {change(true, {h.instrument})};
  BOOST_TEST(!market_update_from(quiet, scope).has_value());
}

// The translated input drives the real core reducer: the cut is stored, the withdrawn
// candidate removed and the dependent queued job superseded.
BOOST_AUTO_TEST_CASE(translated_update_drives_core) {
  Harness h;
  h.start();
  h.market({h.candidate()});
  auto pid = h.submit(h.spec(5));
  auto job = h.take_job();
  BOOST_REQUIRE(job.has_value());
  md::RuntimeOutput out;
  out.reducer.commits = {generation(11, c::Validity::valid)};
  out.reducer.invalidations = {change(false, {h.instrument})};
  std::vector<InstrumentId> scope{h.instrument};
  auto update = market_update_from(out, scope);
  BOOST_REQUIRE(update.has_value());
  h.apply(*update, Producer::market);
  const auto &state = h.state();
  BOOST_TEST(!state.candidates.contains(h.instrument));
  auto cut = state.public_cuts.find({5u, 1u});
  BOOST_REQUIRE(cut != state.public_cuts.end());
  BOOST_TEST(cut->second.packet.value() == 11u);
  BOOST_TEST(static_cast<int>(state.jobs.at(job->job.id)->state) ==
             static_cast<int>(c::JobState::superseded));
  (void)pid;
}
