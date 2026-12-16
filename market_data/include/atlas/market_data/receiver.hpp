// Core-owned receiver reducer: canonical arbitration, cursors and complete events.
//
// Purpose and responsibilities
//   Own the receiver's entire application-order state machine. For each registered
//   delivery stream it maintains independent delivery cursors, a bounded reorder
//   window and a bounded duplicate-comparison cache; for each owning incremental
//   channel it assembles complete matching events, validates report continuity,
//   normalizes statuses and rows, and asks the book store to stage and commit.
//
// Role in the architecture
//   Third core-owned stage. It is a pure reducer: every input is an owned record and
//   every output is an owned outcome. It opens no socket, reads no clock and performs
//   no I/O, so live reception, recorded replay and fuzzing drive exactly the same code
//   through the same entry points. The market I/O reactor supplies `DatagramInput`,
//   the recovery coordinator supplies `RecoveryFrameInput`, and the core owner
//   supplies timer firings, ingress faults and explicit run barriers.
//
// Ownership and assumptions
//   * Delivery sequences, report revisions, event ordinals and core sequences are
//     separate domains and never convert into each other. There is no modular
//     sequence arithmetic anywhere: a counter at its maximum enters an explicit
//     exhausted state instead of wrapping.
//   * A canonical native packet's comparison region is the entire UDP payload,
//     including SendingTime, because the publisher constructs identical bytes once for
//     the A and B paths. Hashes may index the cache but never substitute for byte
//     equality while the bytes are retained.
//   * Receipt evidence changes only when bytes actually arrive. Rebasing a cursor or
//     installing a snapshot never fills a missing receipt interval, advances the
//     highest received sequence or creates a physical observation.
//   * No half-event state is observable: if any row, report set, definition, end
//     marker or staged book check fails, the whole transaction is discarded and only
//     an invalidation is published.
//   * Timer deadlines belong to the active core clock at the first relevant core
//     admission. A firing is an ordered core input compared against its recorded
//     deadline, never against replay wall time.
//   * While the owner needs recovery, selected incremental packets are kept as bounded
//     successors rather than applied. `install` is the one recovery transaction: it
//     checks the candidate's frozen loss generation, cut ordering, coverage of every
//     known-lost position and a complete successor path through the fixed replay
//     target, replays the successors over the snapshot in the store's private copy,
//     and publishes only after every check passed. A refused candidate leaves cursors,
//     baselines, staging and published state exactly as they were.
//   * A malformed or truncated observation never becomes canonical. Its bytes stay as
//     evidence keyed by its safely readable sequence, availability is withdrawn and a
//     bounded A/B repair window starts. A truncated copy can be repaired by the valid
//     path; a complete payload with the same key and different bytes is an integrity
//     conflict even when only one of the two decodes.
#pragma once
#include <atlas/contracts/market.hpp>
#include <atlas/contracts/observability.hpp>
#include <atlas/market_data/book_store.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <atlas/market_data/recovery.hpp>
#include <atlas/market_data/reference_resolver.hpp>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable receiver fault codes, exported in evidence and journals. They name the
// receiver's own refusals; decoder, reference and book faults keep their own codes.
enum class ReceiverError : std::uint16_t {
  none = 0,
  // The delivery flow is not bound, or its socket generation is stale.
  unbound_flow = 1,
  // Equal canonical key with different retained bytes: the group's provenance is
  // disputed and the owner must recover from an authoritative source.
  integrity_conflict = 2,
  // A delivery hole was not repaired within its fixed window.
  unrepaired_gap = 3,
  // The reorder window, duplicate cache or successor store reached a bound.
  bound_exceeded = 4,
  // An unsupported MatchEventIndicator bit, a category-final bit on a status message
  // (which permits only its end bit), or a category continuing after its own final
  // marker inside one event. A category's final marker counts from whichever book or
  // trade message carries it.
  event_indicator = 5,
  // The event exceeded its record/byte bounds or its deadline.
  event_bounds = 6,
  // Report numbers are not exactly baseline+1..baseline+n for some instrument.
  report_continuity = 7,
  // A referenced instrument has no verified native definition yet.
  definition_missing = 8,
  // A definition under the same identity and version carries changed economics.
  definition_conflict = 9,
  // Material input outside the admitted subset reached the reducer.
  unsupported_material = 10,
  // An ingress latch reported dropped observations for this stream or all streams.
  ingress_loss = 11,
  // A delivery, report, event, view or receive counter is exhausted.
  counter_exhausted = 12,
  // A midstream receiver has no exact event-ordinal anchor yet.
  unanchored_state = 13,
  // A timer fired before its scheduled deadline.
  early_timer = 14,
  // A status code, scope or trading-event value is outside the admitted subset.
  status_scope = 15,
  // A recovery candidate does not cover a known-lost position, the last published
  // cut, or a complete successor path through its fixed replay target.
  recovery_coverage = 16,
  // An observation could not be admitted as canonical: it was truncated, unkeyable or
  // structurally malformed. Its bytes remain evidence only.
  malformed_observation = 17
};
// Return the stable spelling used in journals, evidence and tests.
const char *receiver_error_name(ReceiverError error) noexcept;

// How one physical observation was classified against the canonical stream.
enum class SelectionClass : std::uint8_t {
  // First structurally valid, identity-consistent copy of the next expected sequence.
  selected = 1,
  // Another observation of an already selected packet with identical retained bytes.
  equivalent = 2,
  // Equal key, different retained bytes: an integrity fault for the owning group.
  conflict = 3,
  // A future sequence held in the bounded reorder window.
  future_buffered = 4,
  // Older than the comparison cache floor and outside installed snapshot coverage.
  late_unverifiable = 5,
  // Covered by an installed snapshot, with cached equal bytes.
  covered_late_equivalent = 6,
  // Covered by an installed snapshot, with no cached comparison bytes.
  covered_late_unverifiable = 7,
  // Below the floor of an explicitly abandoned auxiliary segment.
  aux_discarded_late = 8
};
// Return the stable spelling used in journals, evidence and tests.
const char *selection_class_name(SelectionClass value) noexcept;

// What byte comparison was actually possible for a classified observation.
enum class ComparisonClass : std::uint8_t {
  exact_equal = 1,
  different = 2,
  unavailable = 3,
  not_applicable = 4
};
// Return the stable spelling used in journals, evidence and tests.
const char *comparison_class_name(ComparisonClass value) noexcept;

// Which receiver timer a firing belongs to.
enum class TimerKind : std::uint8_t {
  ab_repair = 1,
  event_timeout = 2,
  auxiliary_freshness = 3,
  recovery_attempt = 4,
  retry_backoff = 5,
  drain = 6
};
// Return the stable spelling used in journals, evidence and tests.
const char *timer_kind_name(TimerKind value) noexcept;

// One received datagram handed over by the market I/O reactor.
//
// The payload is the admitted application bytes, already copied into receiver-owned
// storage. `complete` is false when the operating system indicated truncation or
// excess beyond the receive sentinel, in which case the prefix is retained as evidence
// and never decoded as a full packet.
struct DatagramInput {
  contracts::ObservationId observation;
  // Reference to the retained raw bytes, kept separate from capture identity.
  CommandId raw_span;
  std::uint64_t receive_ordinal = 0;
  ChannelId channel;
  ChannelEpoch epoch;
  contracts::ObservationPath path{};
  std::uint64_t socket_generation = 0;
  std::vector<std::uint8_t> payload;
  bool complete = true;
  // The ingress-loss generation in force when these bytes were admitted.
  std::uint64_t ingress_loss_generation = 0;
  // Core admission time; receiver timers are measured from this, not from I/O time.
  contracts::ClockStamp applied_at;
};

// One timer firing, delivered as an ordered core input.
struct TimerFired {
  TraceId timer;
  TimerKind kind{};
  // Absent for the drain timer, which is not scoped to a stream.
  std::optional<ChannelId> channel;
  std::optional<ChannelEpoch> epoch;
  std::uint64_t processing_generation = 0;
  contracts::ClockStamp scheduled, fired;
  // The recovery attempt a RECOVERY_ATTEMPT or RETRY_BACKOFF timer belongs to; absent
  // for every other kind.
  std::optional<contracts::AttemptId> attempt;
};

// One ingress-loss latch publication. It reaches the core even when no descriptor
// could be enqueued, which is why it carries its own counters.
struct IngressFault {
  // STREAM scope names one delivery stream; ALL_SELECTED fences every selected owner
  // because the loss scope is unknown.
  bool all_selected = false;
  std::optional<ChannelId> channel;
  std::optional<ChannelEpoch> epoch;
  std::uint64_t loss_generation = 0;
  std::uint64_t receive_ordinal = 0;
  std::uint64_t lost_observations = 0;
  // Highest readable packet header seen on that stream, if any. A header that could
  // not be verified is never a receipt.
  std::optional<std::uint32_t> highest_header_observed;
  contracts::ClockStamp observed_at;
  std::string reason;
};

// An explicit run barrier. A new binding or epoch starts a new file and a new barrier;
// it cannot silently change the current effective hash midstream.
struct RunBarrier {
  CommandId barrier;
  bool start = true;
  std::string reason;
  // Core admission time of the barrier. A START barrier measures each auxiliary
  // stream's first freshness deadline from here.
  contracts::ClockStamp applied_at;
};

// One classified physical observation.
struct Selection {
  contracts::ObservationId observation;
  CanonicalPacketKey packet;
  ContentHash payload_sha256;
  SelectionClass classification{};
  ComparisonClass comparison{};
  // Required exactly for EXACT_EQUAL and DIFFERENT: the other retained observation.
  std::optional<contracts::ObservationId> compared;
  // Present only when a canonical selected observation is actually known.
  std::optional<contracts::ObservationId> chosen;
  std::uint64_t processing_generation = 0;
};

// One availability or invalidation publication.
struct AvailabilityChange {
  std::uint64_t generation = 0;
  contracts::Validity validity{};
  contracts::SynchronizationState synchronization{};
  bool available = false;
  // Empty means the whole owning channel scope.
  std::vector<InstrumentId> instruments;
  std::optional<contracts::ChannelCut> last_cut;
  std::string reason;
};

// One recovery request the reducer asks the coordinator to perform.
struct RecoveryRequest {
  contracts::AttemptId attempt;
  CommandId request;
  ChannelId channel;
  ChannelEpoch epoch;
  // Full owner allowlist: recovery establishes one coherent channel baseline rather
  // than stitching instrument snapshots from different times.
  std::vector<InstrumentId> scope;
  // Supplied only when a complete recognized cut exists.
  std::optional<contracts::ChannelCut> after_cut;
  // The ingress-loss generation this attempt freezes.
  std::uint64_t loss_generation = 0;
  std::string reason;
};

// One timer the reducer asks the core owner to arm or cancel.
struct TimerCommand {
  TraceId timer;
  TimerKind kind{};
  bool arm = true;
  std::optional<ChannelId> channel;
  std::optional<ChannelEpoch> epoch;
  std::uint64_t processing_generation = 0;
  // Absolute deadline in the active core clock domain.
  contracts::ClockStamp deadline;
  // The owning recovery attempt for attempt and backoff timers.
  std::optional<contracts::AttemptId> attempt;
};

// One canonical trade entry for the benchmark consumer.
//
// Exactly one is emitted per accepted native entry key, with exact native units and
// the event provenance. Recovery emits no synthetic trade history.
struct CanonicalTrade {
  contracts::CanonicalEntryKey key;
  InstrumentId instrument;
  Price price;
  std::int64_t native_quantity = 0;
  QuantityDomain unit{};
  // Retained source metadata: absent aggressor side and absent published id stay
  // absent rather than being inferred.
  std::optional<std::uint8_t> aggressor_side;
  std::optional<std::uint32_t> native_trade_entry_id;
  std::optional<std::int32_t> number_of_orders;
  std::uint64_t source_transact_time = 0;
  contracts::ChannelCut cut;
  // True for a trade replayed from retained successors during a recovery installation.
  // It is exported once as a recovered observation, not as an ordinary live callback,
  // so a consumer can keep benchmark coverage honest about the unavailable interval.
  bool recovered = false;
};

// One reducer fault with its narrowest known scope.
struct ReceiverFault {
  ReceiverError error = ReceiverError::none;
  std::string field;
  std::optional<ChannelId> channel;
  // Empty means the scope could not be identified, so the owning group is fenced.
  std::vector<InstrumentId> instruments;
  std::uint64_t loss_generation = 0;
};

// One decoded auxiliary-stream message, handed on for loop staging.
//
// The reducer owns the definition and snapshot streams' delivery cursors, windows and
// comparison caches, but loop staging belongs to the recovery coordinator. Emitting the
// already decoded and arbitrated message keeps one decode per canonical packet and
// leaves the coordinator free of transport concerns.
struct AuxiliaryMessage {
  ChannelId channel;
  contracts::FeedKind feed{};
  MessageKey key;
  // The canonical delivery sequence of the packet that carried it, which the loop's own
  // continuity check needs.
  std::uint32_t delivery_sequence = 0;
  NativeMessageBody body;
};

// Everything one reducer call produced, in the order the core owner must act on it.
//
// Invalidations are published before any commit or derived refresh, so a dependent
// consumer can never act on a view that this turn invalidated.
// One auxiliary processing rebase after an expired delivery hole (§6.3). It records
// what was abandoned and where processing resumed; it never changes receipt evidence.
struct AuxiliaryRebase {
  ChannelId channel;
  ChannelEpoch epoch;
  std::uint64_t processing_generation = 0;
  std::uint32_t abandoned_begin = 0, abandoned_end = 0;
  // Absent when nothing above the hole was buffered and the cursor will reseed.
  std::optional<std::uint32_t> processing_next;
};

struct ReducerOutput {
  std::vector<Selection> selections;
  std::vector<AvailabilityChange> invalidations;
  // Generations that committed a complete native event or a recovery installation.
  std::vector<std::shared_ptr<const MarketGeneration>> commits;
  // Generations published only to change availability at an unchanged cut: a
  // withdrawal (invalidation, gap, stop) or a restoration once every gate passes again.
  // They are real published generations with their own state digest and are journaled
  // like commits, but they commit no event, so they are kept apart from `commits`.
  std::vector<std::shared_ptr<const MarketGeneration>> availability_generations;
  std::vector<CanonicalTrade> trades;
  std::vector<RecoveryRequest> requests;
  std::vector<TimerCommand> timers;
  std::vector<ReceiverFault> faults;
  // Definitions verified by this call, for the reference manager port.
  std::vector<VerifiedDefinition> definitions;
  // Decoded auxiliary-stream messages, in canonical delivery and message order.
  std::vector<AuxiliaryMessage> auxiliary;
  // Auxiliary loops abandoned by an expired hole; their staging must be discarded.
  std::vector<AuxiliaryRebase> rebases;
};

// Per-stream delivery and receipt evidence, exported separately from state coverage.
//
// All of these are runtime cursors; none of them is a change to `MessageKey` or
// `ChannelCut`.
struct StreamCursors {
  ChannelId channel;
  ChannelEpoch epoch;
  contracts::FeedKind feed{};
  // Maximum nonzero sequence of an actually received, structurally verified datagram.
  std::optional<std::uint32_t> highest_received_sequence;
  // Highest readable but unverified header; never a verified receipt.
  std::optional<std::uint32_t> highest_header_observed;
  // Highest sequence for which every packet 1..value was actually received and
  // verified. A midstream start never seeds this to first_sequence - 1.
  std::uint32_t received_prefix = 0;
  // Actual contiguous receipt interval of the current observation segment.
  std::optional<std::uint32_t> receipt_segment_start, receipt_segment_end;
  // Next packet the canonical processing segment needs. Absent before seeding. This is
  // not an assertion that lower packets were received.
  std::optional<std::uint32_t> processing_next;
  // True once the delivery domain is exhausted at u32 max, instead of wrapping.
  bool processing_exhausted = false;
  // Positive, initially one; increments on auxiliary rebase or recovery installation.
  std::uint64_t processing_generation = 1;
  // Zero-based ordinal in a retained cut packet that still has uncovered messages.
  std::optional<std::uint32_t> cut_packet_suffix_next;
  // Per-path physical receipt counts, for A/B population evidence.
  std::uint64_t path_a_receipts = 0, path_b_receipts = 0;
  // Lowest sequence still in the comparison cache; below it, comparison is
  // unavailable rather than equivalent.
  std::optional<std::uint32_t> cache_floor;
  // Missing or unknown ranges retained as archival evidence. Live hole tracking is
  // bounded by the reorder window, but this evidence is not evicted with it.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> unknown_ranges;
  // Known receipt holes: inclusive [begin, end] intervals of sequences above the first
  // verified receipt and below the highest one that have not (yet) actually arrived.
  // A late arrival removes its sequence. Unlike the unknown startup prefix these are
  // proven losses while they remain, which is what makes packet evidence INCOMPLETE.
  std::map<std::uint32_t, std::uint32_t> missing_ranges;
};

class ReceiverReducer {
public:
  // Bounded limits and timers, materialized from the admitted receiver binding.
  struct Limits {
    std::uint32_t reorder_packets = 256;
    std::uint64_t reorder_bytes = 1048576;
    std::uint32_t duplicate_cache_packets = 512;
    std::uint32_t event_records = 16384;
    std::uint64_t event_bytes = 1048576;
    std::uint64_t ab_repair_ns = 2000000;
    std::uint64_t event_timeout_ns = 100000000;
    // Multiplier applied to each auxiliary stream's manifest loop interval.
    std::uint32_t loop_freshness_multiplier = 3;
    // Bounded successor store: recovery successors while the owner awaits recovery, and
    // the incrementals a FROM_PACKET_ONE owner holds while its startup definitions are
    // unresolved (§5). Both uses share this one packet and byte budget.
    std::uint32_t successor_packets = 256;
    std::uint64_t successor_bytes = 1048576;
  };

  // What one successful recovery installation published.
  struct InstallOutcome {
    // The last replayed complete event's cut, or the snapshot cut when none completed.
    contracts::ChannelCut final_cut;
    // The owner processing generation the installation established.
    std::uint64_t processing_generation = 0;
    // The one generation that exposes the installed state.
    std::shared_ptr<const MarketGeneration> generation;
    // Complete successor events replayed after the snapshot cut.
    std::size_t replayed_events = 0;
  };

  // Identity of one owning incremental channel and its two auxiliary streams.
  struct OwnerStreams {
    ChannelId incremental, definition, snapshot;
    ChannelEpoch epoch;
    std::uint64_t definition_interval_ns = 0, snapshot_interval_ns = 0;
  };

  // How the receiver may anchor native event counting.
  enum class StartupPolicy : std::uint8_t {
    // Keep state and event ordinals unanchored, buffer bounded raw incrementals and
    // request recovery without an after_cut.
    midstream_snapshot = 1,
    // Anchor from ordinal one only when the first verified incremental sequence is 1
    // and processing from there is uninterrupted; otherwise fall back to snapshot
    // synchronization.
    from_packet_one = 2
  };

  // Construct a reducer for one owning native group.
  //
  // `resolver` supplies immutable identity and economics; `store` owns book state.
  // Both outlive the reducer, which holds the resolver by shared_ptr and the store by
  // reference because the core owner owns the store's lifetime.
  static Result<std::unique_ptr<ReceiverReducer>, ReceiverFault>
  create(std::shared_ptr<const NativeReferenceResolver> resolver, BookStore &store,
         OwnerStreams streams, Limits limits, StartupPolicy policy, RunId run,
         std::uint64_t id_prefix);

  // Admit one datagram into the total application order.
  //
  // A raw observation can cause no commit or several commits: two complete events in
  // one datagram produce two separate transactions, each with its own core sequence.
  ReducerOutput apply(const DatagramInput &input);
  // Admit one timer firing.
  ReducerOutput apply(const TimerFired &input);
  // Admit one ingress-loss latch publication.
  ReducerOutput apply(const IngressFault &input);
  // Admit one explicit run barrier.
  ReducerOutput apply(const RunBarrier &input);

  // Return one stream's delivery and receipt evidence.
  const StreamCursors *cursors(ChannelId channel) const noexcept;
  // Return whether any owned stream holds a proven receipt hole: a sequence above its
  // first verified receipt and below its highest one that never arrived. Recovery never
  // fills such a hole, so it stays known packet loss after books are valid again.
  bool known_receipt_loss() const noexcept;
  // Return the owner's committed complete-event cut, or absent before any commit.
  std::optional<contracts::ChannelCut> committed_cut() const noexcept;
  // Return the next native event ordinal, or absent while unanchored.
  std::optional<std::uint64_t> next_event_ordinal() const noexcept;
  // Return the owner's current validity and synchronization state.
  contracts::Validity validity() const noexcept { return validity_; }
  contracts::SynchronizationState synchronization() const noexcept { return synchronization_; }
  // Return the owner's current ingress-loss generation.
  std::uint64_t loss_generation() const noexcept { return loss_generation_; }
  // Return whether the owner is waiting for a recovery installation.
  bool needs_recovery() const noexcept { return needs_recovery_; }
  // Return whether an integrity conflict has failed the owner closed.
  bool integrity_failed() const noexcept { return integrity_failed_; }
  // Return the incremental processing generation, used to scope recovery timers.
  std::uint64_t processing_generation() const noexcept;

  // Install one validated recovery candidate as a single core transaction (§8.1).
  //
  // The candidate's frozen ingress-loss generation must equal the current one; its cut
  // must be on this owner and epoch, at or beyond the last published cut and every
  // known-lost position, and consistent in event-ordinal order; every required
  // definition must be verified; and a complete retained successor path must exist
  // strictly after the cut through the fixed replay target W. The snapshot is then
  // installed in the store's private copy, the buffered successors through W are
  // replayed in it (an interior cut applies only its packet's uncovered suffix), and
  // one recovery generation is published VALID/LIVE under a new lineage. An incomplete
  // trailing event stays staged and invisible.
  //
  // On success the published generation, replayed trades (marked recovered) and timer
  // commands are appended to `output`. On refusal nothing is appended and every cursor,
  // baseline, staging buffer and published generation is exactly as before.
  Result<InstallOutcome, ReceiverFault> install(const BaselineCandidate &candidate,
                                                const contracts::ClockStamp &now,
                                                ReducerOutput &output);
  // Fail the owner's recovery episode closed: retries are exhausted (or cannot be
  // scheduled), so the owner becomes INVALID/FAILED with diagnostics kept and no further
  // automatic attempt. Only an explicit restart can begin a new episode.
  //
  // FAILED is sticky (§7.3, §8.5). Later hole or loss evidence (an unrepaired gap, a
  // late unverifiable copy, a reorder or malformed bound, ingress loss, unsupported
  // material) is still recorded: its fault, its recovery floor and replay-target
  // evidence, and one INVALID/FAILED availability change carrying its own reason. A
  // definition quarantine records its fault and an INVALID/FAILED change for its
  // instrument (it has no floor or replay-target position). None of them moves the
  // owner back to GAP_DETECTED, SNAPSHOT_PENDING or UNSYNCHRONIZED, the availability
  // gates refuse a FAILED owner whatever else is repaired, and the exhausted runtime
  // starts no attempt. There is no exit within the run: `install` refuses a FAILED
  // owner, the exhausted runtime sends no ALRC request and offers no anchored native
  // snapshot loop for installation (it still takes the loop's freshness and tail
  // evidence). The only exit §8.5 allows is an explicit operator/core restart of the
  // synchronization episode, which is not implemented, so FAILED lasts until STOP,
  // which keeps FAILED and is terminal; a new run starts from a new owner. An integrity
  // conflict is FAILED the same way (§8.5 "explicit review/barrier").
  void fail_recovery(std::string reason, const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Record that a provably complete auxiliary loop was accepted on `channel` at `stamp`.
  //
  // This is the only thing that refreshes auxiliary freshness: the stream's freshness
  // timer is rearmed at stamp + interval x multiplier (checked), an expired freshness
  // gate is cleared, and availability is republished if every other gate passes. A
  // rebase or a partial loop never calls this.
  void loop_completed(ChannelId channel, const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Record one verified definition, so rows for that instrument may be applied.
  Result<bool, ReceiverFault> record_definition(const VerifiedDefinition &definition);
  // Quarantine `instrument` after a materially conflicting definition (§5): it stays
  // INVALID until a reference-owner barrier, staging is discarded, and the instrument's
  // published row is withdrawn now. Readiness stays false while any instrument is
  // quarantined, so no later recovery or loop can promote the owner to LIVE.
  void quarantine_definition(InstrumentId instrument, std::string reason,
                             const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Return whether `instrument` is quarantined.
  bool quarantined(InstrumentId instrument) const noexcept;
  // Take an auxiliary loop's advertised incremental position into account (§8.3).
  //
  // A completed snapshot loop names the last incremental packet its state includes. If
  // that position is at or beyond the contiguous incremental cursor, the packets up to
  // it may have been lost on both paths with no later packet to expose the hole. The
  // position becomes tail evidence: availability is withdrawn, the A/B repair window
  // starts, and an unrepaired tail expires into recovery that must cover it. Receipt
  // evidence is not touched: an advertised position is not a received packet.
  void auxiliary_cut_evidence(std::uint32_t last_processed, const contracts::ClockStamp &stamp,
                              ReducerOutput &output);
  // Return the highest incremental packet fully covered by an installed recovery
  // snapshot, or absent before any installation. Ordinary event processing never
  // extends it.
  std::optional<std::uint32_t> snapshot_covered_through() const noexcept {
    return snapshot_covered_through_;
  }
  // Return whether every required native definition has been verified.
  bool definitions_ready() const noexcept;

  // One discarded material incremental event that no installed recovery has covered yet.
  //
  // A row or status the receiver cannot apply (for example a book row for an instrument
  // whose definition is not yet verified, §5 "unknown updates invalidate the whole event
  // and identifiable scope") discards the whole event (§6.4). The data it carried is
  // lost, so the named scope has an unrecovered gap: an empty book there is not a proven
  // empty book. The gap is held until a recovery installation whose cut and replayed
  // successors reach `packet` is published; nothing else (a later definition loop, a
  // later valid event, freshness refresh) can make the owner VALID/LIVE meanwhile.
  struct UnrecoveredGap {
    // The affected instrument, or absent when the discarded scope is the whole channel.
    std::optional<InstrumentId> instrument;
    // Incremental packet whose event was discarded; a recovery must cover it.
    std::uint32_t packet = 0;
    // Stable reason code, the same one the invalidation and recovery request carry.
    std::string reason;
  };
  // Return the unrecovered gaps of the current recovery episode, in discard order. Empty
  // once a covering recovery installs; readiness reporting uses it as the availability
  // reason when the configured recovery mode cannot recover.
  const std::vector<UnrecoveredGap> &unrecovered_gaps() const noexcept { return unrecovered_gaps_; }

private:
  // Only `create` constructs a validated reducer.
  ReceiverReducer() = default;

  // One retained physical observation of a canonical packet.
  struct RetainedObservation {
    contracts::ObservationId observation;
    contracts::ObservationPath path{};
    std::vector<std::uint8_t> payload;
    ContentHash payload_sha256;
  };
  // One canonical packet's retained comparison entry.
  struct CachedPacket {
    std::uint32_t sequence = 0;
    std::vector<std::uint8_t> payload;
    ContentHash payload_sha256;
    contracts::ObservationId chosen;
    bool state_covered = false;
  };
  // One stream's mutable runtime state.
  struct Stream {
    StreamCursors cursors;
    // Bounded reorder window of verified future packets, ordered by sequence.
    std::map<std::uint32_t, CachedPacket> reorder;
    std::uint64_t reorder_bytes = 0;
    // Bounded duplicate-comparison history, oldest first.
    std::deque<CachedPacket> cache;
    std::uint64_t cache_bytes = 0;
    // Floor of an explicitly abandoned auxiliary segment, if any.
    std::optional<std::uint32_t> abandoned_floor;
    // The repair deadline armed at first evidence of a missing sequence.
    std::optional<contracts::ClockStamp> repair_deadline;
    std::optional<TraceId> repair_timer;
    // Undecodable observations retained as evidence by safely readable sequence. A
    // truncated entry can be repaired by a valid copy; a complete entry cannot, because
    // a complete payload with the same key and different bytes is a conflict.
    std::map<std::uint32_t, RetainedObservation> malformed;
    std::map<std::uint32_t, bool> malformed_complete;
    // An observation whose sequence could not be read is outstanding. It is resolved
    // when the repair deadline passes with no verified sequence missing.
    bool unkeyed_pending = false;
    // Auxiliary freshness: the armed timer, its absolute deadline (kept across a rebase
    // so the rearmed timer uses the same deadline), and whether it has expired.
    std::optional<TraceId> freshness_timer;
    std::optional<contracts::ClockStamp> freshness_deadline;
    bool freshness_expired = false;
    // Highest incremental position an auxiliary loop proved to exist beyond the
    // contiguous cursor; the stream has a hole until processing passes it.
    std::optional<std::uint32_t> tail_evidence;
  };
  // One event being assembled across datagrams.
  struct StagingEvent {
    bool open = false;
    std::uint64_t ordinal = 0;
    MessageKey first{}, last{};
    // Category-final markers already seen inside this event.
    bool final_trade = false, final_explicit = false, final_implied = false;
    std::size_t records = 0, encoded_bytes = 0;
    std::vector<StatusOperation> statuses;
    std::vector<BookOperation> operations;
    std::vector<CanonicalTrade> trades;
    std::map<std::array<std::uint8_t, 16>, std::uint64_t> final_reports;
    std::vector<contracts::ObservationId> observations;
    std::optional<contracts::ClockStamp> deadline;
    std::optional<TraceId> timeout_timer;
  };

  // Generate the next run-local identity from the reducer's assigned prefix.
  template <class Id> Result<Id, ReceiverFault> next_id();
  // Resolve one stream by delivery channel.
  Stream *stream(ChannelId channel) noexcept;
  // Seed a stream's cursors from its first verified datagram.
  void seed_stream(Stream &target, std::uint32_t sequence);
  // Record actual receipt evidence for one verified datagram.
  void record_receipt(Stream &target, std::uint32_t sequence, contracts::ObservationPath path);
  // Push one canonical packet into the bounded comparison cache.
  void cache_packet(Stream &target, CachedPacket packet);
  // Find a cached packet by sequence, or nullptr when it is below the cache floor.
  const CachedPacket *cached(const Stream &target, std::uint32_t sequence) const noexcept;
  // Find a retained canonical packet by sequence, whether already processed (cache) or
  // still buffered ahead of the cursor (reorder window).
  const CachedPacket *retained(const Stream &target, std::uint32_t sequence) const noexcept;
  // Handle one observation that cannot become canonical; see the header contract.
  void reject_observation(Stream &target, const DatagramInput &input, bool complete,
                          std::optional<NativeError> decode_error, const char *reason,
                          ReducerOutput &output);
  // Publish an integrity conflict for `sequence` and fail the owner closed.
  void integrity_conflict(Stream &target, const DatagramInput &input,
                          const CanonicalPacketKey *packet,
                          std::optional<contracts::ObservationId> compared, ReducerOutput &output);
  // Withdraw availability for an unresolved hole and arm the nonextending repair
  // deadline if none is armed yet. Staging is kept: a repaired hole resumes it.
  void withdraw_for_gap(Stream &target, const contracts::ClockStamp &stamp, const char *reason,
                        ReducerOutput &output);
  // Hand one selected canonical datagram to its consumer: the event assembler, the
  // successor store while recovery is pending, or auxiliary loop staging.
  void consume(Stream &target, const NativeDatagram &datagram, const CachedPacket &packet,
               const DatagramInput &input, ReducerOutput &output);
  // Release the repair deadline when nothing is missing any more on `target`.
  void settle_repair(Stream &target, const DatagramInput &input, ReducerOutput &output);
  // Return whether every owner-level availability gate currently passes.
  bool availability_gates_pass() const noexcept;
  // Return whether the gates that a recovery installation cannot itself satisfy pass:
  // not stopped, no integrity failure, definitions ready and no expired freshness.
  bool post_install_gates_pass() const noexcept;
  // Return whether `target` still has auxiliary tail evidence above its cursor.
  bool tail_pending(const Stream &target) const noexcept;
  // Return the quarantined instruments, in serialized order.
  std::vector<InstrumentId> quarantined_scope() const;
  // Follow the stop/recovery policy after a publication the store refused: the store
  // has already latched its availability fence, so record the fault and recover.
  void publication_refused(const BookFault &failure, const contracts::ClockStamp &stamp,
                           ReducerOutput &output);
  // Apply one verified incremental datagram's messages to the staging event, starting
  // at message ordinal `first_ordinal` (nonzero only for an interior cut's suffix).
  void process_incremental(const NativeDatagram &datagram, const DatagramInput &input,
                           ReducerOutput &output, std::uint32_t first_ordinal = 0);
  // Emit one verified auxiliary datagram's messages for loop staging.
  void emit_auxiliary(const NativeDatagram &datagram, ChannelId channel, contracts::FeedKind feed,
                      ReducerOutput &output);
  // Commit the open staging event, or discard it with an invalidation.
  void close_event(const DatagramInput &input, ReducerOutput &output);
  // Discard all staging and publish one scoped invalidation.
  void invalidate(const std::vector<InstrumentId> &scope, contracts::Validity validity,
                  contracts::SynchronizationState synchronization, std::string reason,
                  const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Replace a requested invalidation state by INVALID/FAILED while the owner is FAILED,
  // so new evidence is published under its own reason without leaving FAILED (see
  // `fail_recovery`). Leaves both values unchanged for an owner that is not FAILED.
  void hold_failed(contracts::Validity &validity,
                   contracts::SynchronizationState &synchronization) const noexcept;
  // Publish a whole-owner availability withdrawal without discarding staging.
  void publish_withdrawal(contracts::Validity validity,
                          contracts::SynchronizationState synchronization, std::string reason,
                          const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Discard the open event because one of its material rows or statuses cannot be
  // applied, and keep the loss fail-closed: the identifiable scope (the offending
  // instrument plus every instrument the discarded event had already staged; the whole
  // channel when the offender is unidentifiable) is invalidated with `reason`, an
  // `UnrecoveredGap` is recorded for it at the current packet, and whole-owner recovery
  // is requested with that packet as the floor a candidate must cover (§6.4, §7.3).
  void discard_material(const std::optional<InstrumentId> &offender, ReceiverError error,
                        const char *field, const char *reason, const DatagramInput &input,
                        ReducerOutput &output);
  // Hold one selected incremental packet while a FROM_PACKET_ONE owner's startup
  // definitions are unresolved (§5 "at startup buffer incrementals within successor
  // bounds while definitions are unresolved"). Returns true when the packet is held. When
  // the successor bound is reached, the oldest held packets can no longer all be kept, so
  // the owner records a channel-wide unrecovered gap (`DEFINITION_STARTUP_BOUND`) and
  // falls back to recovery; the held packets then become ordinary recovery successors and
  // false is returned so the caller retains this packet the same way.
  bool hold_for_startup_definitions(const CachedPacket &packet, const DatagramInput &input,
                                    ReducerOutput &output);
  // Apply the packets held for startup definitions, in sequence order, once every required
  // definition is verified. Stops early if an applied event enters recovery: the rest stay
  // retained as recovery successors. The held packets are admitted to the core now, so
  // their events are stamped with `stamp` (the completed loop's or the triggering packet's
  // admission): commit stamps and event deadlines start there, not at arrival. This is
  // deliberate (T9f review): `applied_at` is core admission time, the event is staged and
  // published only now (§10.1 "never timestamp staging as publication"), and an arrival
  // stamp would start the event deadline in the past. Receipt time is not lost: each held
  // packet keeps its chosen observation, whose journaled input carries the original
  // receive ordinal and admission, so the definition wait stays visible (§10.1).
  void drain_startup_buffer(const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Enter the owner's recovery episode; `floor` is the triggering failed or known-lost
  // incremental packet, defaulting to the packet currently being applied.
  void request_recovery(std::string reason, const contracts::ClockStamp &stamp,
                        ReducerOutput &output, std::optional<std::uint32_t> floor = std::nullopt);
  // Abandon an auxiliary stream's partial loop at an expired hole and rebase it.
  void rebase_auxiliary(Stream &target, const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Republish the current state as available when every gate passes and it is not.
  void restore_if_ready(const contracts::ClockStamp &stamp, ReducerOutput &output);
  // Return interval x loop_freshness_multiplier, or absent on overflow.
  std::optional<std::uint64_t> freshness_window(std::uint64_t interval) const;

  std::shared_ptr<const NativeReferenceResolver> resolver_;
  BookStore *store_ = nullptr;
  OwnerStreams streams_{};
  Limits limits_{};
  StartupPolicy policy_ = StartupPolicy::midstream_snapshot;
  RunId run_;
  std::uint64_t id_prefix_ = 0, id_counter_ = 0;
  std::map<std::uint32_t, Stream> by_channel_;
  StagingEvent staging_;
  // Absent while unanchored: a midstream receiver cannot invent event ordinal one.
  std::optional<std::uint64_t> next_event_ordinal_;
  std::optional<contracts::ChannelCut> committed_cut_;
  contracts::Validity validity_ = contracts::Validity::invalid;
  contracts::SynchronizationState synchronization_ =
      contracts::SynchronizationState::unsynchronized;
  std::uint64_t loss_generation_ = 0, acknowledged_loss_generation_ = 0;
  std::uint64_t availability_generation_ = 0;
  bool stopped_ = false;
  // The owner awaits a recovery installation; incremental packets are successors.
  bool needs_recovery_ = false;
  // An integrity conflict failed the owner closed until an explicit barrier.
  bool integrity_failed_ = false;
  // Lowest known-lost or failed incremental packet of the current recovery episode. A
  // candidate whose cut is below it cannot cover the loss.
  std::optional<std::uint32_t> recovery_floor_;
  // Highest packet position known to exist in this episode without having been
  // admitted (an unverified header or a loss latch); part of the replay target W.
  std::optional<std::uint32_t> known_position_;
  // Selected incremental packets retained while recovery is pending, or, before
  // `startup_definitions_resolved_`, held for a FROM_PACKET_ONE owner's startup
  // definitions. One bounded container serves both, so a startup buffer that falls back to
  // recovery keeps every held packet as a successor.
  std::map<std::uint32_t, CachedPacket> successors_;
  std::uint64_t successor_bytes_ = 0;
  // Highest successor dropped by the bound; a candidate must cover it.
  std::optional<std::uint32_t> successors_dropped_through_;
  // Highest incremental packet fully covered by an installed recovery snapshot.
  std::optional<std::uint32_t> snapshot_covered_through_;
  // Set only inside `install`: events stage into the store's private copy and any
  // failure is recorded here instead of being published.
  bool installing_ = false;
  std::optional<ReceiverFault> install_failure_;
  // The recovery signal for the current episode was already emitted.
  bool recovery_requested_ = false;
  // FROM_PACKET_ONE inspected its first incremental packet already.
  bool anchored_once_ = false;
  // Every required definition has been verified at least once (or a recovery installed),
  // so startup buffering is over for the receiver lifetime. A later quarantine makes
  // `definitions_ready()` false again but must not restart buffering: it is handled by
  // the quarantine path instead.
  bool startup_definitions_resolved_ = false;
  // Incremental packet currently being applied, the default failed position.
  std::optional<std::uint32_t> current_packet_;
  // Verified definitions by instrument, with the fingerprint that was accepted.
  std::map<std::array<std::uint8_t, 16>, VerifiedDefinition> verified_;
  // Instruments quarantined by a conflicting definition until a reference barrier,
  // keyed by canonical bytes; presence means quarantined.
  std::map<std::array<std::uint8_t, 16>, InstrumentId> quarantined_;
  // Discarded material events not yet covered by an installed recovery; nonempty means
  // no availability gate can pass.
  std::vector<UnrecoveredGap> unrecovered_gaps_;
};

} // namespace atlas::market_data
