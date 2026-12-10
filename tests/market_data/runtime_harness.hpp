// Owner-runtime fake core shared by the runtime acceptance and review regression suites.
//
// Purpose and responsibilities
//   Wrap the energy owner stack from `recovery_harness.hpp` in an `OwnerRuntime` and
//   deliver inputs to it exactly as the component runner does: datagrams, ALRC frames,
//   recovery transport outcomes, ingress faults, barriers, and timer firings obtained
//   from `OwnerRuntime::due` (never invented). Optionally every input and effect is
//   journaled through a receiver trace adapter, for replay fixtures.
//
// Role in the architecture
//   `native_runtime.cpp` (the first review's findings) and `native_review.cpp` (the
//   second review's findings) both drive the production runtime through this harness,
//   so the two suites share inputs, packet builders and expectations about timing.
//
// Ownership and assumptions
//   * Included once per test executable, after Boost.Test and `recovery_harness.hpp`;
//     everything lives in an anonymous namespace, as in that harness.
//   * No socket and no wall clock: time advances only when a test says so.
//   * Nothing expected is read back from the implementation; the packet builders encode
//     hand-written events whose expected books are stated in each test.
#pragma once
#include "recovery_harness.hpp"
#include <atlas/market_data/owner_runtime.hpp>
#include <atlas/market_data/trace_adapter.hpp>

namespace {

// Append every effect of `from` to `into`, preserving order, so a test can inspect what
// a sequence of inputs produced as a whole.
void merge(RuntimeOutput &into, RuntimeOutput from) {
  auto &a = into.reducer;
  auto &b = from.reducer;
  a.selections.insert(a.selections.end(), b.selections.begin(), b.selections.end());
  a.invalidations.insert(a.invalidations.end(), b.invalidations.begin(), b.invalidations.end());
  a.commits.insert(a.commits.end(), b.commits.begin(), b.commits.end());
  a.availability_generations.insert(a.availability_generations.end(),
                                    b.availability_generations.begin(),
                                    b.availability_generations.end());
  a.trades.insert(a.trades.end(), b.trades.begin(), b.trades.end());
  a.requests.insert(a.requests.end(), b.requests.begin(), b.requests.end());
  a.timers.insert(a.timers.end(), b.timers.begin(), b.timers.end());
  a.faults.insert(a.faults.end(), b.faults.begin(), b.faults.end());
  a.rebases.insert(a.rebases.end(), b.rebases.begin(), b.rebases.end());
  a.definitions.insert(a.definitions.end(), b.definitions.begin(), b.definitions.end());
  into.attempts.insert(into.attempts.end(), from.attempts.begin(), from.attempts.end());
  into.sends.insert(into.sends.end(), from.sends.begin(), from.sends.end());
  into.results.insert(into.results.end(), from.results.begin(), from.results.end());
  into.stale_observations += from.stale_observations;
  into.coordinator_faults += from.coordinator_faults;
}

// Return whether `output` contains a reducer fault with the stable name `name`.
bool has_fault(const RuntimeOutput &output, const char *name) {
  return std::any_of(output.reducer.faults.begin(), output.reducer.faults.end(),
                     [&](const ReceiverFault &fault) {
                       return std::string(receiver_error_name(fault.error)) == name;
                     });
}

// One owner's runtime over the shared three-instrument energy harness.
struct RuntimeHarness {
  // The builders, resolver and clock; its store, reducer and coordinator are moved into
  // `runtime` at construction, so only the runtime's own accessors are used afterwards.
  RecoveryHarness parts;
  std::unique_ptr<OwnerRuntime> runtime;
  std::uint64_t observation_counter = 0;
  // Every input the harness delivered and every effect it produced, recorded through a
  // receiver journal adapter when `journal` is set (the replay fixture uses this).
  ReceiverTraceAdapter *journal = nullptr;
  std::vector<wire::Bytes> physical;

  // Build the owner stack and hand it to an `OwnerRuntime`. With `verified_definitions`
  // the already tested resolver output is recorded directly (no fingerprint); without it
  // definitions must arrive on the definition feed, as in the auxiliary-loop tests.
  // `generations` is passed to the store's retention budget (see `RecoveryHarness`).
  explicit RuntimeHarness(ReceiverReducer::Limits limits = {}, bool verified_definitions = true,
                          std::uint32_t generations = 8)
      : parts(c::NativeRecoveryMode::lab_alrc_native_cut_v2, true, limits, generations) {
    if (verified_definitions)
      parts.record_definitions();
    runtime = std::make_unique<OwnerRuntime>(std::move(parts.store), std::move(parts.reducer),
                                             std::move(parts.coordinator), 6);
  }

  // Return the current harness time as a stamp without advancing it.
  c::ClockStamp now() { return parts.stamp(0); }
  // Advance the harness clock by `ns`.
  void advance(std::int64_t ns) { parts.now_ns += ns; }

  // Journal one input (when a journal is attached) and keep its physical records.
  template <class Input> void journal_input(const Input &input) {
    if (!journal)
      return;
    auto recorded = journal->record(input);
    BOOST_REQUIRE_MESSAGE(bool(recorded), "journal refused an input");
    for (auto &record : recorded.value())
      physical.push_back(std::move(record));
  }
  // Journal every effect of one output (when a journal is attached).
  RuntimeOutput journal_effects(RuntimeOutput output) {
    if (journal) {
      auto recorded = journal->record_effects(output, ChannelId(kIncremental));
      BOOST_REQUIRE_MESSAGE(bool(recorded),
                            "journal refused an effect: " +
                                (recorded ? std::string() : recorded.error().detail));
      for (auto &record : recorded.value())
        physical.push_back(std::move(record));
    }
    return output;
  }

  // Build one datagram input on `channel` and `path`; `complete` false models an
  // operating-system truncation indication.
  DatagramInput datagram_input(const std::vector<std::uint8_t> &payload, std::uint32_t channel,
                               c::ObservationPath path, bool complete) {
    DatagramInput input;
    input.observation = c::ObservationId::generated(7, ++observation_counter).value();
    input.raw_span = CommandId::generated(8, observation_counter).value();
    input.receive_ordinal = observation_counter;
    input.channel = ChannelId(channel);
    input.epoch = ChannelEpoch::make(1).value();
    input.path = path;
    input.socket_generation = 1;
    input.payload = payload;
    input.complete = complete;
    input.applied_at = parts.stamp();
    return input;
  }

  // Deliver one datagram through the runtime, journaled first when a journal is set.
  RuntimeOutput deliver(const std::vector<std::uint8_t> &payload,
                        std::uint32_t channel = kIncremental,
                        c::ObservationPath path = c::ObservationPath::a, bool complete = true) {
    const auto input = datagram_input(payload, channel, path, complete);
    journal_input(input);
    return journal_effects(runtime->apply(input));
  }

  // Advance the clock by `ns`, then journal and apply every firing `due` reports, in its
  // order, exactly as the runner's timer service does. Returns the merged output and the
  // firings themselves.
  std::pair<RuntimeOutput, std::vector<TimerFired>> fire(std::int64_t ns) {
    advance(ns);
    RuntimeOutput merged;
    const auto firings = runtime->due(now());
    for (const auto &firing : firings) {
      journal_input(firing);
      merge(merged, journal_effects(runtime->apply(firing)));
    }
    return {std::move(merged), firings};
  }

  // Apply one ingress-loss latch publication.
  RuntimeOutput ingress(std::uint64_t generation) {
    IngressFault fault;
    fault.channel = ChannelId(kIncremental);
    fault.epoch = ChannelEpoch::make(1).value();
    fault.loss_generation = generation;
    fault.receive_ordinal = ++observation_counter;
    fault.lost_observations = 1;
    fault.observed_at = parts.stamp();
    fault.reason = "POOL_FULL";
    journal_input(fault);
    return journal_effects(runtime->apply(fault));
  }

  // Apply one run barrier at the current time.
  RuntimeOutput barrier(bool start) {
    RunBarrier input;
    input.barrier = CommandId::generated(9, ++observation_counter).value();
    input.start = start;
    input.reason = start ? "COMPONENT_START" : "COMPONENT_STOP";
    input.applied_at = parts.stamp();
    journal_input(input);
    return journal_effects(runtime->apply(input));
  }

  // Deliver a complete mode-V2 ALRC reply for `attempt` as RX frames on one connection.
  RuntimeOutput reply(const RecoveryRequest &attempt, const std::string &document,
                      const c::ChannelCut &cut) {
    RuntimeOutput merged;
    std::uint64_t offset = 0;
    for (const auto &bytes : alrc_reply(parts, attempt.request, document, cut)) {
      RecoveryFrameInput frame;
      frame.attempt = attempt.attempt;
      frame.request = attempt.request;
      frame.channel = ChannelId(kIncremental);
      frame.epoch = ChannelEpoch::make(1).value();
      frame.connection.incarnation = 1;
      frame.connection.local_port = 40001;
      frame.connection.peer_port = 15103;
      frame.stream_begin = offset;
      frame.stream_end = offset + bytes.size();
      offset = frame.stream_end;
      frame.bytes = bytes;
      frame.first_byte = parts.stamp(0);
      frame.final_byte = parts.stamp(0);
      frame.applied_at = parts.stamp();
      journal_input(frame);
      merge(merged, journal_effects(runtime->apply(frame)));
    }
    return merged;
  }

  // Apply one recovery transport outcome for `attempt`.
  RuntimeOutput transport(const RecoveryRequest &attempt, TransportEvent event,
                          std::vector<std::uint8_t> bytes = {}) {
    RecoveryTransportInput input;
    input.attempt = attempt.attempt;
    input.request = attempt.request;
    input.channel = ChannelId(kIncremental);
    input.epoch = ChannelEpoch::make(1).value();
    input.connection.incarnation = 1;
    input.connection.local_port = 40001;
    input.connection.peer_port = 15103;
    input.event = event;
    input.observed_at = parts.stamp();
    input.reason = transport_event_name(event);
    if (!bytes.empty()) {
      input.span = std::make_pair(std::uint64_t{0}, std::uint64_t{bytes.size()});
      input.bytes = std::move(bytes);
    }
    journal_input(input);
    return journal_effects(runtime->apply(input));
  }

  // Install a prior exact baseline at (10,0,7) with zero baselines through the reducer's
  // own transaction, as an earlier completed recovery would have left it.
  void anchor() {
    BaselineCandidate candidate;
    candidate.source = SnapshotSource::alrc;
    candidate.attempt = c::AttemptId::generated(9, 900).value();
    candidate.snapshot = c::SnapshotId::generated(9, 900).value();
    candidate.snapshot_sha256 = sha256("runtime-prior-anchor");
    candidate.cut = cut(10, 0, 7);
    candidate.cut_packet_message_count = 1;
    candidate.baselines = {{id(kM01), 0}, {id(kM02), 0}, {id(kM03), 0}};
    std::sort(candidate.baselines.begin(), candidate.baselines.end(),
              [](const auto &a, const auto &b) { return a.first < b.first; });
    candidate.loss_generation = runtime->reducer().loss_generation();
    ReducerOutput output;
    auto installed = runtime->reducer().install(candidate, parts.stamp(), output);
    BOOST_REQUIRE_MESSAGE(bool(installed), "prior anchor refused");
  }

  // Build one owner cut on the incremental channel.
  static c::ChannelCut cut(std::uint32_t packet, std::uint32_t message, std::uint64_t event) {
    return {ChannelId(kIncremental), ChannelEpoch::make(1).value(), PacketSeq::make(packet).value(),
            message, event};
  }

  // Return one instrument's currently published row, from the immutable generation a
  // reader would lease rather than from the store's working table.
  const InstrumentState &published(const char *instrument) const {
    const auto generation = runtime->store().current();
    BOOST_REQUIRE(generation != nullptr);
    for (const auto &row : generation->instruments)
      if (row.instrument == id(instrument))
        return row;
    BOOST_FAIL("instrument absent from the published generation");
    return generation->instruments.front();
  }
  // Return one published side.
  const BookSide &side(const char *instrument, c::BookDomain domain, Side which) const {
    return published(instrument).sides[side_index(domain, which)];
  }
};

// The packet that builds the prior depth: event 8 at packet 11, CL:M01 bid 7000x5 and
// ask 7002x4 (reports 1, 2), CL:M02 bid 6900x3 and ask 6905x2 (reports 1, 2).
std::vector<std::uint8_t> prior_depth_packet() {
  return datagram(11, 50,
                  {book_message(0x84, {{mantissa(7000), 5, kWireM01, 1, {}, 1, 0, '0'},
                                       {mantissa(7002), 4, kWireM01, 2, {}, 1, 0, '1'},
                                       {mantissa(6900), 3, kWireM02, 1, {}, 1, 0, '0'},
                                       {mantissa(6905), 2, kWireM02, 2, {}, 1, 0, '1'}})});
}

// Packet 13: event 10, CL:M01 report 4 inserts bid 7001x2 at rank 1.
std::vector<std::uint8_t> successor_packet() {
  return datagram(13, 70, {book_message(0x84, {{mantissa(7001), 2, kWireM01, 4, {}, 1, 0, '0'}})});
}

// Anchor at (10,0,7), build the prior depth at event 8, lose packet 12, buffer packet 13
// and let the A/B repair window expire through the runtime's own timer schedule, so a
// recovery attempt starts. Returns the started attempt.
[[maybe_unused]] RecoveryRequest lose_packet_twelve(RuntimeHarness &harness) {
  harness.anchor();
  const auto built = harness.deliver(prior_depth_packet());
  BOOST_REQUIRE_EQUAL(built.reducer.commits.size(), 1u);
  BOOST_REQUIRE_EQUAL(built.reducer.commits.front()->cut.event_ordinal, 8u);
  const auto buffered = harness.deliver(successor_packet());
  BOOST_REQUIRE_EQUAL(buffered.reducer.selections.size(), 1u);
  BOOST_REQUIRE(buffered.reducer.selections.front().classification ==
                SelectionClass::future_buffered);
  // The repair deadline is the admitted 2 ms window; just before it nothing is due.
  BOOST_REQUIRE(harness.runtime->due(harness.now()).empty());
  auto [expired, firings] = harness.fire(2'000'001);
  BOOST_REQUIRE_EQUAL(firings.size(), 1u);
  BOOST_REQUIRE(firings.front().kind == TimerKind::ab_repair);
  BOOST_REQUIRE_EQUAL(expired.attempts.size(), 1u);
  BOOST_REQUIRE_EQUAL(expired.sends.size(), 1u);
  return expired.attempts.front();
}

} // namespace
