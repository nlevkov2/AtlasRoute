// Packet arbitration, delivery cursors, complete-event assembly and commit.
//
// Purpose and responsibilities
//   Implement `ReceiverReducer`. The file is organized in the order a datagram flows:
//   stream resolution and cursor seeding, canonical arbitration and classification,
//   per-template normalization, complete-event closing with report continuity, and
//   the invalidation and recovery paths.
//
// Role in the architecture
//   Pure core-owned reducer. Every entry point takes an owned input and returns an
//   owned `ReducerOutput`; nothing here touches a socket, a clock or the catalog
//   directly. That is what lets replay drive the identical state machine.
//
// Ownership and assumptions
//   * Invalidations are appended to the output before any commit of the same call, so
//     the core owner publishes withdrawal before refresh.
//   * The comparison region is the entire UDP payload. Byte equality is always
//     checked against retained bytes; the SHA-256 only indexes the cache.
//   * Receipt evidence (`highest_received_sequence`, `received_prefix`, receipt
//     segments, per-path counts) is written only by `record_receipt`, which is called
//     only when bytes actually arrived and verified. No other path may touch it.
//   * Staging is discarded wholesale on any failure. `staging_` is cleared before the
//     invalidation is published so a later input cannot resume half an event.
#include <algorithm>
#include <atlas/core/config.hpp>
#include <atlas/market_data/receiver.hpp>
#include <set>
#include <utility>

namespace atlas::market_data {
namespace {

// Incremental MatchEventIndicator bits this publisher subset admits: bit 0 final
// trade, bit 2 final explicit quote, bit 4 final implied quote, bit 7 event end.
constexpr std::uint8_t kFinalTradeBit = 1U << 0;
constexpr std::uint8_t kFinalExplicitBit = 1U << 2;
constexpr std::uint8_t kFinalImpliedBit = 1U << 4;
constexpr std::uint8_t kEventEndBit = 1U << 7;
constexpr std::uint8_t kAllowedIncrementalMask =
    kFinalTradeBit | kFinalExplicitBit | kFinalImpliedBit | kEventEndBit;

// Build a receiver fault with its narrowest known scope.
ReceiverFault fault(ReceiverError error, std::string field,
                    std::optional<ChannelId> channel = std::nullopt,
                    std::vector<InstrumentId> instruments = {}) {
  return {error, std::move(field), channel, std::move(instruments), 0};
}

// Add a nanosecond duration to a core clock stamp, or return absent on overflow.
//
// Every receiver deadline goes through here: the duration must fit the signed clock and
// the sum must not pass INT64_MAX. An overflow is reported by the caller as an explicit
// failure; it never wraps into a deadline in the past that would fire immediately.
std::optional<contracts::ClockStamp> checked_deadline(const contracts::ClockStamp &from,
                                                      std::uint64_t duration_ns) {
  if (duration_ns > static_cast<std::uint64_t>(INT64_MAX))
    return std::nullopt;
  const auto duration = static_cast<std::int64_t>(duration_ns);
  if (from.value_ns > INT64_MAX - duration)
    return std::nullopt;
  auto deadline = from;
  deadline.value_ns += duration;
  return deadline;
}

// Maintain the known receipt holes for one verified arrival at `sequence`.
//
// An arrival above the highest previously received sequence opens the interval between
// them as missing; an arrival inside a missing interval removes exactly that sequence,
// splitting the interval if needed. The highest-received cursor is read before this
// arrival updates it, which `record_receipt` guarantees by passing the old value.
void update_missing(StreamCursors &cursors, std::uint32_t sequence,
                    std::optional<std::uint32_t> previous_highest) {
  if (previous_highest && sequence > *previous_highest + 1ULL) {
    cursors.missing_ranges[*previous_highest + 1] = sequence - 1;
    return;
  }
  // Find the interval that could contain `sequence`: the last one starting at or below.
  auto found = cursors.missing_ranges.upper_bound(sequence);
  if (found == cursors.missing_ranges.begin())
    return;
  --found;
  const auto begin = found->first, end = found->second;
  if (sequence < begin || sequence > end)
    return;
  cursors.missing_ranges.erase(found);
  if (begin < sequence)
    cursors.missing_ranges[begin] = sequence - 1;
  if (sequence < end)
    cursors.missing_ranges[sequence + 1] = end;
}

// Map a native MDEntryType to its book domain and side.
//
// '0'/'1' are the explicit buy/sell books and 'E'/'F' the exchange-disseminated
// implied buy/sell books. No native row populates the local-derived domain.
std::optional<std::pair<contracts::BookDomain, Side>> entry_domain(char type) noexcept {
  switch (type) {
  case '0':
    return std::make_pair(contracts::BookDomain::explicit_book, Side::buy);
  case '1':
    return std::make_pair(contracts::BookDomain::explicit_book, Side::sell);
  case 'E':
    return std::make_pair(contracts::BookDomain::disseminated_implied, Side::buy);
  case 'F':
    return std::make_pair(contracts::BookDomain::disseminated_implied, Side::sell);
  default:
    return std::nullopt;
  }
}

// Map a native MDUpdateAction to its normalized book operation.
//
// Only 0/1/2 exist in this subset. Actions outside them reject the event rather than
// being reinterpreted as one of the receiver's internal normalized operations.
std::optional<contracts::BookOperation> entry_action(std::uint8_t action) noexcept {
  switch (action) {
  case 0:
    return contracts::BookOperation::insert_rank;
  case 1:
    return contracts::BookOperation::change_rank;
  case 2:
    return contracts::BookOperation::delete_rank;
  default:
    return std::nullopt;
  }
}

// How one source status code normalizes.
struct NormalizedStatus {
  TradingState state = TradingState::unknown;
  // True when the code retains the instrument's prior trading state (NoChange 103).
  bool retain_prior = false;
  // True when the code is undocumented, which is a material error rather than a
  // conservative normalization.
  bool material_error = false;
  std::string reason;
};

// Normalize one native SecurityTradingStatus code.
//
// The 18 to EXPIRED mapping is the current LAB publisher convention, not a universal
// interpretation of CME's NotAvailableForTrading value. Documented codes outside the
// publisher's modeled states normalize conservatively to UNKNOWN with a reason and
// disabled permissions; undocumented values are material errors.
NormalizedStatus normalize_status(std::optional<std::uint8_t> code) noexcept {
  if (!code)
    return {TradingState::unknown, false, false, "STATUS_ABSENT"};
  switch (*code) {
  case 4:
    return {TradingState::closed, false, false, ""};
  case 21:
    return {TradingState::preopen, false, false, ""};
  case 17:
    return {TradingState::open, false, false, ""};
  case 2:
    return {TradingState::halted, false, false, ""};
  case 18:
    return {TradingState::expired, false, false, "LAB_EXPIRED_CONVENTION"};
  case 20:
    return {TradingState::unknown, false, false, "STATUS_UNKNOWN_SOURCE"};
  case 103:
    // NoChange retains the prior trading state rather than normalizing to a new one.
    return {TradingState::unknown, true, false, "STATUS_NO_CHANGE"};
  case 15:
  case 24:
  case 25:
  case 26:
    return {TradingState::unknown, false, false, "STATUS_DOCUMENTED_UNMODELED"};
  case 201:
  case 202:
    return {TradingState::unknown, false, false, "STATUS_DOCUMENTED_UNMODELED"};
  default:
    return {TradingState::unknown, false, true, "STATUS_UNDOCUMENTED"};
  }
}

// Return the SHA-256 of a retained payload, used only to index the comparison cache.
ContentHash payload_hash(const std::vector<std::uint8_t> &payload) {
  return sha256(std::string_view(reinterpret_cast<const char *>(payload.data()), payload.size()));
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *receiver_error_name(ReceiverError error) noexcept {
  switch (error) {
  case ReceiverError::none:
    return "NONE";
  case ReceiverError::unbound_flow:
    return "UNBOUND_FLOW";
  case ReceiverError::integrity_conflict:
    return "INTEGRITY_CONFLICT";
  case ReceiverError::unrepaired_gap:
    return "UNREPAIRED_GAP";
  case ReceiverError::bound_exceeded:
    return "BOUND_EXCEEDED";
  case ReceiverError::event_indicator:
    return "EVENT_INDICATOR";
  case ReceiverError::event_bounds:
    return "EVENT_BOUNDS";
  case ReceiverError::report_continuity:
    return "REPORT_CONTINUITY";
  case ReceiverError::definition_missing:
    return "DEFINITION_MISSING";
  case ReceiverError::definition_conflict:
    return "DEFINITION_CONFLICT";
  case ReceiverError::unsupported_material:
    return "UNSUPPORTED_MATERIAL";
  case ReceiverError::ingress_loss:
    return "INGRESS_LOSS";
  case ReceiverError::counter_exhausted:
    return "COUNTER_EXHAUSTED";
  case ReceiverError::unanchored_state:
    return "UNANCHORED_STATE";
  case ReceiverError::early_timer:
    return "EARLY_TIMER";
  case ReceiverError::status_scope:
    return "STATUS_SCOPE";
  case ReceiverError::recovery_coverage:
    return "RECOVERY_COVERAGE";
  case ReceiverError::malformed_observation:
    return "MALFORMED_OBSERVATION";
  }
  return "RECEIVER_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *selection_class_name(SelectionClass value) noexcept {
  switch (value) {
  case SelectionClass::selected:
    return "SELECTED";
  case SelectionClass::equivalent:
    return "EQUIVALENT";
  case SelectionClass::conflict:
    return "CONFLICT";
  case SelectionClass::future_buffered:
    return "FUTURE_BUFFERED";
  case SelectionClass::late_unverifiable:
    return "LATE_UNVERIFIABLE";
  case SelectionClass::covered_late_equivalent:
    return "COVERED_LATE_EQUIVALENT";
  case SelectionClass::covered_late_unverifiable:
    return "COVERED_LATE_UNVERIFIABLE";
  case SelectionClass::aux_discarded_late:
    return "AUX_DISCARDED_LATE";
  }
  return "SELECTION_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *comparison_class_name(ComparisonClass value) noexcept {
  switch (value) {
  case ComparisonClass::exact_equal:
    return "EXACT_EQUAL";
  case ComparisonClass::different:
    return "DIFFERENT";
  case ComparisonClass::unavailable:
    return "UNAVAILABLE";
  case ComparisonClass::not_applicable:
    return "NOT_APPLICABLE";
  }
  return "COMPARISON_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *timer_kind_name(TimerKind value) noexcept {
  switch (value) {
  case TimerKind::ab_repair:
    return "AB_REPAIR";
  case TimerKind::event_timeout:
    return "EVENT_TIMEOUT";
  case TimerKind::auxiliary_freshness:
    return "AUX_FRESHNESS";
  case TimerKind::recovery_attempt:
    return "RECOVERY_ATTEMPT";
  case TimerKind::retry_backoff:
    return "RETRY_BACKOFF";
  case TimerKind::drain:
    return "DRAIN";
  }
  return "TIMER_UNKNOWN";
}

// Generate the next run-local identity from the reducer's assigned prefix.
template <class Id> Result<Id, ReceiverFault> ReceiverReducer::next_id() {
  // Counter exhaustion requests a stop rather than reusing an identity.
  if (id_counter_ == UINT64_MAX)
    return Result<Id, ReceiverFault>::failure(
        fault(ReceiverError::counter_exhausted, "/producer/counter"));
  ++id_counter_;
  auto id = Id::generated(id_prefix_, id_counter_);
  if (!id)
    return Result<Id, ReceiverFault>::failure(
        fault(ReceiverError::counter_exhausted, "/producer/prefix"));
  return id.value();
}

// Construct a reducer for one owning native group; see the header contract.
Result<std::unique_ptr<ReceiverReducer>, ReceiverFault>
ReceiverReducer::create(std::shared_ptr<const NativeReferenceResolver> resolver, BookStore &store,
                        OwnerStreams streams, Limits limits, StartupPolicy policy, RunId run,
                        std::uint64_t id_prefix) {
  using Failure = Result<std::unique_ptr<ReceiverReducer>, ReceiverFault>;
  if (!resolver || id_prefix == 0 || !run.valid())
    return Failure::failure(fault(ReceiverError::unbound_flow, "/binding"));
  // Selecting an incremental stream implies receiving its definition and snapshot
  // streams, and the three delivery identities must be distinct.
  if (streams.incremental.value() == 0 || streams.definition.value() == 0 ||
      streams.snapshot.value() == 0 || streams.incremental == streams.definition ||
      streams.incremental == streams.snapshot || streams.definition == streams.snapshot)
    return Failure::failure(fault(ReceiverError::unbound_flow, "/streams"));
  if (!resolver->allowlist(streams.incremental))
    return Failure::failure(fault(ReceiverError::unbound_flow, "/streams/incremental"));
  // Zero cannot disable an integrity, event or loop deadline.
  if (limits.ab_repair_ns == 0 || limits.event_timeout_ns == 0 ||
      limits.loop_freshness_multiplier == 0 || limits.loop_freshness_multiplier > 10)
    return Failure::failure(fault(ReceiverError::bound_exceeded, "/timers"));
  if (limits.successor_packets == 0 || limits.successor_packets > 256 ||
      limits.successor_bytes == 0 || limits.successor_bytes > 1048576)
    return Failure::failure(fault(ReceiverError::bound_exceeded, "/limits/successor"));
  if (limits.reorder_packets == 0 || limits.reorder_packets > 256 ||
      limits.duplicate_cache_packets == 0 || limits.duplicate_cache_packets > 4096 ||
      limits.event_records == 0 || limits.event_bytes == 0)
    return Failure::failure(fault(ReceiverError::bound_exceeded, "/limits"));

  auto reducer = std::unique_ptr<ReceiverReducer>(new ReceiverReducer());
  reducer->resolver_ = std::move(resolver);
  reducer->store_ = &store;
  reducer->streams_ = streams;
  reducer->limits_ = limits;
  reducer->policy_ = policy;
  reducer->run_ = run;
  reducer->id_prefix_ = id_prefix;
  // A midstream receiver starts inside its first recovery episode: incremental packets
  // are successors until an exact baseline is installed. FROM_PACKET_ONE starts outside
  // it and falls back into one if packet 1 is not the first verified packet.
  reducer->needs_recovery_ = policy == StartupPolicy::midstream_snapshot;
  // All three delivery streams get independent cursors and windows.
  const std::array<std::pair<ChannelId, contracts::FeedKind>, 3> registry{
      {{streams.incremental, contracts::FeedKind::incremental},
       {streams.definition, contracts::FeedKind::definition},
       {streams.snapshot, contracts::FeedKind::snapshot}}};
  for (const auto &[channel, feed] : registry) {
    Stream target;
    target.cursors.channel = channel;
    target.cursors.epoch = streams.epoch;
    target.cursors.feed = feed;
    reducer->by_channel_.emplace(channel.value(), std::move(target));
  }
  return reducer;
}

// Resolve one stream by delivery channel.
ReceiverReducer::Stream *ReceiverReducer::stream(ChannelId channel) noexcept {
  const auto found = by_channel_.find(channel.value());
  return found == by_channel_.end() ? nullptr : &found->second;
}

// Return one stream's delivery and receipt evidence.
const StreamCursors *ReceiverReducer::cursors(ChannelId channel) const noexcept {
  const auto found = by_channel_.find(channel.value());
  return found == by_channel_.end() ? nullptr : &found->second.cursors;
}

// Return whether any owned stream recorded a receipt hole that is still missing.
bool ReceiverReducer::known_receipt_loss() const noexcept {
  for (const auto &[channel, target] : by_channel_) {
    (void)channel;
    if (!target.cursors.missing_ranges.empty())
      return true;
  }
  return false;
}

// Return the owner's committed complete-event cut.
std::optional<contracts::ChannelCut> ReceiverReducer::committed_cut() const noexcept {
  return committed_cut_;
}

// Return the next native event ordinal, or absent while unanchored.
std::optional<std::uint64_t> ReceiverReducer::next_event_ordinal() const noexcept {
  return next_event_ordinal_;
}

// Seed a stream's cursors from its first verified datagram.
//
// On the first verified datagram at sequence S the processing cursor is set to S and
// the unknown receipt prefix [1, S-1] is recorded. The receipt prefix stays zero: a
// midstream start never seeds it to S-1, because no packet below S was received.
void ReceiverReducer::seed_stream(Stream &target, std::uint32_t sequence) {
  target.cursors.processing_next = sequence;
  if (sequence > 1)
    target.cursors.unknown_ranges.emplace_back(1, sequence - 1);
  target.cursors.receipt_segment_start = sequence;
  target.cursors.receipt_segment_end = sequence;
}

// Record actual receipt evidence for one verified datagram.
//
// This is the only function that writes receipt fields. They change only when bytes
// actually arrive, so neither rebasing a cursor nor installing a snapshot can advance
// them or promote packet completeness.
void ReceiverReducer::record_receipt(Stream &target, std::uint32_t sequence,
                                     contracts::ObservationPath path) {
  const auto previous_highest = target.cursors.highest_received_sequence;
  if (!target.cursors.highest_received_sequence ||
      sequence > *target.cursors.highest_received_sequence)
    target.cursors.highest_received_sequence = sequence;
  // The contiguous receipt prefix advances only through actually received packets.
  if (sequence == target.cursors.received_prefix + 1) {
    target.cursors.received_prefix = sequence;
    // Draining the reorder window may extend the prefix further.
    while (target.reorder.contains(target.cursors.received_prefix + 1))
      ++target.cursors.received_prefix;
  }
  if (!target.cursors.receipt_segment_start) {
    target.cursors.receipt_segment_start = sequence;
    target.cursors.receipt_segment_end = sequence;
  } else if (sequence == *target.cursors.receipt_segment_end + 1)
    target.cursors.receipt_segment_end = sequence;
  else if (sequence > *target.cursors.receipt_segment_end) {
    // A gap starts a new observation segment; the skipped interval stays archival
    // evidence rather than being silently closed.
    target.cursors.unknown_ranges.emplace_back(*target.cursors.receipt_segment_end + 1,
                                               sequence - 1);
    target.cursors.receipt_segment_start = sequence;
    target.cursors.receipt_segment_end = sequence;
  }
  update_missing(target.cursors, sequence, previous_highest);
  if (path == contracts::ObservationPath::a)
    ++target.cursors.path_a_receipts;
  else if (path == contracts::ObservationPath::b)
    ++target.cursors.path_b_receipts;
}

// Push one canonical packet into the bounded comparison cache.
//
// The cache retains a fixed number of canonical payloads per stream. Evicting the
// oldest raises the cache floor, below which late comparison becomes unavailable
// rather than being asserted equivalent.
void ReceiverReducer::cache_packet(Stream &target, CachedPacket packet) {
  target.cache_bytes += packet.payload.size();
  target.cache.push_back(std::move(packet));
  while (target.cache.size() > limits_.duplicate_cache_packets) {
    target.cache_bytes -= target.cache.front().payload.size();
    target.cache.pop_front();
  }
  if (!target.cache.empty())
    target.cursors.cache_floor = target.cache.front().sequence;
}

// Find a cached packet by sequence, or nullptr when it is below the cache floor.
const ReceiverReducer::CachedPacket *
ReceiverReducer::cached(const Stream &target, std::uint32_t sequence) const noexcept {
  for (const auto &entry : target.cache)
    if (entry.sequence == sequence)
      return &entry;
  return nullptr;
}

// Find a retained canonical packet by sequence in the cache or the reorder window.
const ReceiverReducer::CachedPacket *
ReceiverReducer::retained(const Stream &target, std::uint32_t sequence) const noexcept {
  if (const auto *processed = cached(target, sequence))
    return processed;
  const auto buffered = target.reorder.find(sequence);
  return buffered == target.reorder.end() ? nullptr : &buffered->second;
}

// Return the incremental stream's processing generation.
std::uint64_t ReceiverReducer::processing_generation() const noexcept {
  const auto *incremental = cursors(streams_.incremental);
  return incremental ? incremental->processing_generation : 1;
}

// Return whether every owner-level availability gate currently passes.
//
// These are the §7.3/§9.2 conditions under which a committed generation may be
// VALID/LIVE: verified definitions, an exact anchor, no pending recovery, no unresolved
// hole or malformed observation on any of the owner's streams, current auxiliary
// freshness, no integrity failure or stop, and an owner that is not FAILED.
bool ReceiverReducer::availability_gates_pass() const noexcept {
  // A discarded material event is lost data until a covering recovery installs; it is
  // checked separately from `needs_recovery_` so the loss alone keeps the owner closed.
  if (stopped_ || integrity_failed_ || needs_recovery_ || !next_event_ordinal_ ||
      !definitions_ready() || !unrecovered_gaps_.empty())
    return false;
  // FAILED is closed on its own terms (§7.3, §8.5: only an explicit restart leaves it),
  // not merely because a recovery is still pending: a FAILED owner whose hole is later
  // repaired, or whose events keep committing, must not be republished as available.
  // `install` checks `post_install_gates_pass` instead and is never entered FAILED.
  if (synchronization_ == contracts::SynchronizationState::failed)
    return false;
  for (const auto &[channel, target] : by_channel_) {
    (void)channel;
    // Every stream's freshness gates readiness (§7.3: complete auxiliary loops missing
    // past their deadline make the owner STALE).
    if (target.freshness_expired)
      return false;
    // Holes and malformed evidence gate book availability only on the incremental
    // stream. An auxiliary hole is repaired or rebased on its own schedule and, per
    // §6.3, a rebase neither refreshes readiness nor changes owner state.
    if (target.cursors.feed == contracts::FeedKind::incremental &&
        (target.repair_deadline || !target.malformed.empty() || target.unkeyed_pending ||
         tail_pending(target)))
      return false;
  }
  return true;
}

// Return whether the gates an installation cannot satisfy itself pass; see the header.
bool ReceiverReducer::post_install_gates_pass() const noexcept {
  if (stopped_ || integrity_failed_ || !definitions_ready())
    return false;
  for (const auto &[channel, target] : by_channel_) {
    (void)channel;
    if (target.freshness_expired)
      return false;
  }
  return true;
}

// Return whether auxiliary tail evidence is still above the stream's cursor.
bool ReceiverReducer::tail_pending(const Stream &target) const noexcept {
  if (!target.tail_evidence || target.cursors.processing_exhausted)
    return false;
  return !target.cursors.processing_next ||
         *target.cursors.processing_next <= *target.tail_evidence;
}

// Return the quarantined instruments in serialized order.
std::vector<InstrumentId> ReceiverReducer::quarantined_scope() const {
  std::vector<InstrumentId> scope;
  for (const auto &[key, instrument] : quarantined_) {
    (void)key;
    scope.push_back(instrument);
  }
  return scope;
}

// Return whether `instrument` is quarantined.
bool ReceiverReducer::quarantined(InstrumentId instrument) const noexcept {
  return quarantined_.contains(instrument.bytes());
}

// Quarantine one instrument after a material definition conflict; see the header.
void ReceiverReducer::quarantine_definition(InstrumentId instrument, std::string reason,
                                            const contracts::ClockStamp &stamp,
                                            ReducerOutput &output) {
  const bool already = quarantined(instrument);
  quarantined_.insert_or_assign(instrument.bytes(), instrument);
  output.faults.push_back(
      fault(ReceiverError::definition_conflict, "/definition", streams_.incremental, {instrument}));
  if (already)
    return;
  // The instrument's row is withdrawn now, in its own scope. Staging is discarded by
  // `invalidate`, so an open event touching the instrument cannot commit with it.
  invalidate({instrument}, contracts::Validity::invalid,
             contracts::SynchronizationState::unsynchronized, std::move(reason), stamp, output);
}

// Take an auxiliary loop's advertised incremental position into account; see the header.
void ReceiverReducer::auxiliary_cut_evidence(std::uint32_t last_processed,
                                             const contracts::ClockStamp &stamp,
                                             ReducerOutput &output) {
  if (stopped_ || last_processed == 0)
    return;
  auto *incremental = stream(streams_.incremental);
  if (!incremental || incremental->cursors.processing_exhausted)
    return;
  // Without any incremental receipt there is no cursor to be behind; startup already
  // awaits recovery and has nothing to withdraw.
  if (!incremental->cursors.processing_next)
    return;
  // Stale or lower cuts are discarded without rollback (§8.3).
  if (last_processed < *incremental->cursors.processing_next)
    return;
  if (incremental->tail_evidence && last_processed <= *incremental->tail_evidence)
    return;
  incremental->tail_evidence = last_processed;
  // The advertised position is part of the replay target W: a recovery candidate must
  // be followed by a complete successor path through it, or cover it.
  known_position_ = std::max(known_position_.value_or(0), last_processed);
  withdraw_for_gap(*incremental, stamp, "AUXILIARY_TAIL_EVIDENCE", output);
}

// Withdraw availability for an unresolved hole and arm the repair deadline.
void ReceiverReducer::withdraw_for_gap(Stream &target, const contracts::ClockStamp &stamp,
                                       const char *reason, ReducerOutput &output) {
  if (!target.repair_deadline) {
    // The deadline is fixed at the first evidence of the missing sequence and is never
    // extended by later fragments or duplicates. Checked arithmetic: a deadline that
    // would overflow the clock fails explicitly rather than wrapping into the past.
    const auto deadline = checked_deadline(stamp, limits_.ab_repair_ns);
    if (!deadline) {
      output.faults.push_back(
          fault(ReceiverError::counter_exhausted, "/timers/ab_repair_ns", target.cursors.channel));
      invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
                 "TIMER_OVERFLOW", stamp, output);
      request_recovery("TIMER_OVERFLOW", stamp, output);
      return;
    }
    target.repair_deadline = *deadline;
    auto timer = next_id<TraceId>();
    if (timer) {
      target.repair_timer = timer.value();
      output.timers.push_back({timer.value(), TimerKind::ab_repair, true, target.cursors.channel,
                               target.cursors.epoch, target.cursors.processing_generation,
                               *deadline, std::nullopt});
    }
  }
  // Only an incremental hole withdraws book availability (§7.3 "first unresolved packet
  // hole"). An auxiliary hole affects that stream's loops alone: it is repaired or
  // rebased at the deadline armed above, and auxiliary loss reaches readiness only
  // through the freshness deadline.
  if (target.cursors.feed != contracts::FeedKind::incremental)
    return;
  // Availability is withdrawn immediately and published to the store, so a reader that
  // rechecks the current generation sees the withdrawal before any repair. Staging is
  // kept: packets before the hole are still contiguous, and a repaired hole resumes the
  // open event rather than discarding it. An owner already INVALID stays INVALID.
  if (validity_ != contracts::Validity::valid)
    return;
  validity_ = contracts::Validity::stale;
  synchronization_ = contracts::SynchronizationState::gap_detected;
  publish_withdrawal(contracts::Validity::stale, contracts::SynchronizationState::gap_detected,
                     reason, stamp, output);
}

// Release the repair deadline when nothing is missing any more on `target`.
void ReceiverReducer::settle_repair(Stream &target, const DatagramInput &input,
                                    ReducerOutput &output) {
  // Truncated evidence below the processing cursor was repaired by a valid copy that is
  // now canonical, so it no longer holds availability.
  for (auto entry = target.malformed.begin(); entry != target.malformed.end();) {
    const bool below =
        target.cursors.processing_exhausted ||
        (target.cursors.processing_next && entry->first < *target.cursors.processing_next);
    if (below && !target.malformed_complete[entry->first]) {
      target.malformed_complete.erase(entry->first);
      entry = target.malformed.erase(entry);
    } else
      ++entry;
  }
  // The hole is closed once nothing is buffered ahead of the cursor and no malformed or
  // unkeyed observation is outstanding.
  if (!target.reorder.empty() || !target.malformed.empty() || target.unkeyed_pending ||
      tail_pending(target) || !target.repair_deadline)
    return;
  target.tail_evidence.reset();
  if (target.repair_timer)
    output.timers.push_back({*target.repair_timer,
                             TimerKind::ab_repair,
                             false,
                             input.channel,
                             input.epoch,
                             target.cursors.processing_generation,
                             {},
                             std::nullopt});
  target.repair_deadline.reset();
  target.repair_timer.reset();
}

// Publish an integrity conflict and fail the owner closed.
void ReceiverReducer::integrity_conflict(Stream &target, const DatagramInput &input,
                                         const CanonicalPacketKey *packet,
                                         std::optional<contracts::ObservationId> compared,
                                         ReducerOutput &output) {
  (void)target;
  if (packet) {
    Selection selection;
    selection.observation = input.observation;
    selection.packet = *packet;
    selection.payload_sha256 = payload_hash(input.payload);
    selection.classification = SelectionClass::conflict;
    selection.comparison = ComparisonClass::different;
    selection.compared = compared;
    selection.processing_generation = target.cursors.processing_generation;
    output.selections.push_back(selection);
  }
  // The group's provenance is disputed. Integrity conflicts fail closed (§8.5): the
  // owner stays FAILED, earlier generations remain in history but unavailable, and no
  // automatic recovery selects a favorable path; an explicit barrier is required.
  integrity_failed_ = true;
  invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::failed,
             "INTEGRITY_CONFLICT", input.applied_at, output);
  output.faults.push_back(fault(ReceiverError::integrity_conflict, "/payload", input.channel));
}

// Handle one observation that cannot become canonical.
//
// The bytes are retained as evidence only. A readable sequence keys the evidence so a
// later copy can be compared against it; availability is withdrawn and the repair
// window starts, because the observation may be the only copy of a needed packet.
// Unsupported material is treated as material corruption of the owning group and goes
// straight to recovery, since waiting for an identical second copy cannot help.
void ReceiverReducer::reject_observation(Stream &target, const DatagramInput &input, bool complete,
                                         std::optional<NativeError> decode_error,
                                         const char *reason, ReducerOutput &output) {
  output.faults.push_back(fault(ReceiverError::malformed_observation, reason, input.channel));
  // The packet sequence is the first four little-endian bytes of the twelve-byte packet
  // header. It is "safely readable" only when the whole header is present and the
  // value is nonzero; anything shorter is unkeyable, and zero is never a sequence.
  std::optional<std::uint32_t> header;
  if (input.payload.size() >= kPacketHeaderBytes) {
    std::uint32_t value = 0;
    for (std::size_t i = 0; i < 4; ++i)
      value |= static_cast<std::uint32_t>(input.payload[i]) << (8 * i);
    if (value != 0)
      header = value;
  }
  if (!header) {
    // The missing packet's identity is unknown, so the whole owner is withdrawn and the
    // repair window decides: if no verified sequence is missing when it passes, the
    // valid path delivered whatever this was.
    target.unkeyed_pending = true;
    withdraw_for_gap(target, input.applied_at, "UNKEYABLE_OBSERVATION", output);
    return;
  }
  const auto sequence = *header;
  // A readable but unverified header is separately recorded and is never a receipt.
  if (!target.cursors.highest_header_observed || sequence > *target.cursors.highest_header_observed)
    target.cursors.highest_header_observed = sequence;

  if (const auto *existing = retained(target, sequence)) {
    // A complete payload whose same safely readable key names an already retained valid
    // packet differs from it (otherwise it would have decoded), so it is a conflict. A
    // truncated copy of a verified packet is only evidence.
    const bool equal =
        existing->payload.size() == input.payload.size() &&
        std::equal(existing->payload.begin(), existing->payload.end(), input.payload.begin());
    if (complete && !equal)
      integrity_conflict(target, input, nullptr, existing->chosen, output);
    return;
  }
  if (const auto prior = target.malformed.find(sequence); prior != target.malformed.end()) {
    // Two complete different payloads under one key are a conflict however many of them
    // decode; an identical second copy adds evidence only.
    const bool prior_complete = target.malformed_complete[sequence];
    const bool equal = prior->second.payload == input.payload;
    if (complete && prior_complete && !equal) {
      integrity_conflict(target, input, nullptr, prior->second.observation, output);
      return;
    }
    if (complete && !prior_complete) {
      // A complete copy supersedes truncated evidence of the same key.
      prior->second.payload = input.payload;
      prior->second.observation = input.observation;
      target.malformed_complete[sequence] = true;
    }
    return;
  }
  const bool below = target.cursors.processing_exhausted ||
                     (target.cursors.processing_next && sequence < *target.cursors.processing_next);
  if (below)
    // A sequence the cursor already passed without a retained comparison copy: there is
    // nothing to repair and nothing to compare, so it is evidence only.
    return;
  if (target.malformed.size() >= limits_.reorder_packets) {
    output.faults.push_back(fault(ReceiverError::bound_exceeded, "/malformed", input.channel));
    invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
               "MALFORMED_BOUND", input.applied_at, output);
    request_recovery("MALFORMED_BOUND", input.applied_at, output, sequence);
    return;
  }
  RetainedObservation evidence;
  evidence.observation = input.observation;
  evidence.path = input.path;
  evidence.payload = input.payload;
  evidence.payload_sha256 = payload_hash(input.payload);
  target.malformed.emplace(sequence, std::move(evidence));
  target.malformed_complete[sequence] = complete;
  if (complete && decode_error == NativeError::unsupported_material) {
    // Structurally framed but semantically unsupported material: the owning group's
    // state can no longer be maintained from this stream, so recovery begins now.
    invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
               "UNSUPPORTED_MATERIAL", input.applied_at, output);
    if (target.cursors.feed == contracts::FeedKind::incremental)
      request_recovery("UNSUPPORTED_MATERIAL", input.applied_at, output, sequence);
    withdraw_for_gap(target, input.applied_at, "UNSUPPORTED_MATERIAL", output);
    return;
  }
  withdraw_for_gap(target, input.applied_at, "MALFORMED_OBSERVATION", output);
}

// Hand one selected canonical datagram to its consumer.
void ReceiverReducer::consume(Stream &target, const NativeDatagram &datagram,
                              const CachedPacket &packet, const DatagramInput &input,
                              ReducerOutput &output) {
  if (target.cursors.feed != contracts::FeedKind::incremental) {
    // An auxiliary datagram's messages are emitted for loop staging, in canonical
    // message order, with the delivery sequence their own continuity check needs.
    emit_auxiliary(datagram, target.cursors.channel, target.cursors.feed, output);
    return;
  }
  // FROM_PACKET_ONE anchors only on actual evidence: the first verified incremental
  // packet is sequence 1 and every later one is processed without interruption.
  if (!next_event_ordinal_ && !needs_recovery_ && policy_ == StartupPolicy::from_packet_one &&
      !anchored_once_) {
    anchored_once_ = true;
    if (datagram.packet_sequence == 1)
      next_event_ordinal_ = 1;
    else
      request_recovery("FROM_PACKET_ONE_UNAVAILABLE", input.applied_at, output);
  }
  // A FROM_PACKET_ONE owner holds its incrementals until the startup definitions are
  // verified, rather than discarding rows it cannot scale yet (§5). The definition loop
  // is a separate stream with no ordering against this one, so a row may legitimately
  // arrive first. A midstream owner is already in recovery and retains successors below.
  if (!needs_recovery_ && policy_ == StartupPolicy::from_packet_one &&
      !startup_definitions_resolved_) {
    if (definitions_ready())
      // Normally the completed loop drained the buffer already; this covers definitions
      // recorded without a loop notification, keeping sequence order.
      drain_startup_buffer(input.applied_at, output);
    else if (hold_for_startup_definitions(packet, input, output))
      return;
  }
  if (needs_recovery_) {
    // While recovery is pending, a selected successor is retained rather than applied.
    // The first one of a midstream episode also asks for the baseline.
    if (!recovery_requested_)
      request_recovery("STARTUP_SNAPSHOT", input.applied_at, output);
    // A dropped successor is remembered as the highest dropped position: a later
    // candidate must cover it, because a retained suffix is never asserted contiguous
    // after a drop. Retained successors at or below that position are covered by any
    // acceptable candidate anyway, so they are released too.
    const auto drop_through = [this](std::uint32_t sequence) {
      successors_dropped_through_ = std::max(successors_dropped_through_.value_or(0), sequence);
      while (!successors_.empty() && successors_.begin()->first <= *successors_dropped_through_) {
        successor_bytes_ -= successors_.begin()->second.payload.size();
        successors_.erase(successors_.begin());
      }
    };
    const auto size = packet.payload.size();
    if (successors_.contains(packet.sequence))
      // Already retained: arbitration selected this key once, so nothing more is kept.
      return;
    if (successors_dropped_through_ && packet.sequence <= *successors_dropped_through_)
      // Below the dropped position: covered by any acceptable candidate.
      return;
    if (size > limits_.successor_bytes) {
      // No eviction can make room for a packet larger than the whole byte budget, so
      // it is dropped itself (and the container may well be empty).
      drop_through(packet.sequence);
      output.faults.push_back(fault(ReceiverError::bound_exceeded, "/successors", input.channel));
      return;
    }
    // Evict oldest first until both the count and the byte budget admit this packet; one
    // eviction is not always enough when packet sizes vary.
    bool evicted = false;
    while (!successors_.empty() && (successors_.size() >= limits_.successor_packets ||
                                    successor_bytes_ + size > limits_.successor_bytes)) {
      drop_through(successors_.begin()->first);
      evicted = true;
    }
    if (evicted)
      output.faults.push_back(fault(ReceiverError::bound_exceeded, "/successors", input.channel));
    // Successors arrive in cursor order, so this holds; it is checked rather than
    // assumed because a packet at or below a dropped position must not be retained.
    if (successors_dropped_through_ && packet.sequence <= *successors_dropped_through_)
      return;
    successor_bytes_ += size;
    successors_.emplace(packet.sequence, packet);
    return;
  }
  process_incremental(datagram, input, output);
}

// Record one verified definition, so rows for that instrument may be applied.
Result<bool, ReceiverFault>
ReceiverReducer::record_definition(const VerifiedDefinition &definition) {
  const auto key = definition.instrument.bytes();
  const auto existing = verified_.find(key);
  if (existing != verified_.end()) {
    // A repeated equivalent Add refreshes delivery provenance without creating a new
    // economic version. A changed fingerprint under the same identity and version is
    // a conflict, quarantined until the reference owner resolves it.
    if (existing->second.native_fingerprint != definition.native_fingerprint ||
        existing->second.definition_version != definition.definition_version) {
      quarantined_.insert_or_assign(key, definition.instrument);
      return Result<bool, ReceiverFault>::failure(
          fault(ReceiverError::definition_conflict, "/definition/fingerprint", streams_.incremental,
                {definition.instrument}));
    }
    existing->second.source = definition.source;
    existing->second.last_update_time = definition.last_update_time;
    return true;
  }
  verified_.emplace(key, definition);
  return true;
}

// Return whether every required native definition has been verified.
bool ReceiverReducer::definitions_ready() const noexcept {
  const auto *allowlist = resolver_->allowlist(streams_.incremental);
  if (!allowlist)
    return false;
  for (const auto &instrument : *allowlist) {
    if (!verified_.contains(instrument.bytes()))
      return false;
    if (quarantined_.contains(instrument.bytes()))
      return false;
  }
  return true;
}

// Hold one packet for the startup definitions, or fall back to recovery; see the header.
bool ReceiverReducer::hold_for_startup_definitions(const CachedPacket &packet,
                                                   const DatagramInput &input,
                                                   ReducerOutput &output) {
  const auto size = packet.payload.size();
  if (successors_.size() < limits_.successor_packets &&
      successor_bytes_ + size <= limits_.successor_bytes) {
    successor_bytes_ += size;
    successors_.emplace(packet.sequence, packet);
    return true;
  }
  // The bound is reached before the definitions resolved. Holding more would be
  // unbounded, and evicting the oldest held packet loses rows nobody applied, so this is
  // a discard of material data: a channel-wide gap whose floor is the oldest packet not
  // yet applied. The recovery successor path below performs the eviction and records the
  // dropped position, which a candidate must cover as well.
  const auto floor = successors_.empty() ? packet.sequence : successors_.begin()->first;
  unrecovered_gaps_.push_back({std::nullopt, floor, "DEFINITION_STARTUP_BOUND"});
  invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
             "DEFINITION_STARTUP_BOUND", input.applied_at, output);
  output.faults.push_back(
      fault(ReceiverError::bound_exceeded, "/startup_successors", input.channel));
  request_recovery("DEFINITION_STARTUP_BOUND", input.applied_at, output, floor);
  return false;
}

// Apply the packets held for startup definitions; see the header.
void ReceiverReducer::drain_startup_buffer(const contracts::ClockStamp &stamp,
                                           ReducerOutput &output) {
  if (needs_recovery_ || stopped_ || startup_definitions_resolved_ || !definitions_ready())
    return;
  startup_definitions_resolved_ = true;
  // Held packets were selected in contiguous cursor order and are applied in that order,
  // exactly as if they had been processed on arrival with the definitions known.
  while (!successors_.empty() && !needs_recovery_ && !stopped_) {
    auto held = successors_.extract(successors_.begin());
    successor_bytes_ -= held.mapped().payload.size();
    DatagramInput synthetic;
    synthetic.observation = held.mapped().chosen;
    synthetic.channel = streams_.incremental;
    synthetic.epoch = streams_.epoch;
    synthetic.applied_at = stamp;
    auto decoded = decode_native_datagram(held.mapped().payload, contracts::FeedKind::incremental);
    if (!decoded) {
      // The bytes decoded when they were selected; failing now means the retained copy
      // is not what was selected, so the channel recovers from that position.
      current_packet_ = held.key();
      discard_material(std::nullopt, ReceiverError::malformed_observation, "/startup_successors",
                       "STARTUP_SUCCESSOR_DECODE", synthetic, output);
      return;
    }
    process_incremental(*decoded.datagram, synthetic, output);
  }
}

// Keep a FAILED owner's published state INVALID/FAILED; see the header.
void ReceiverReducer::hold_failed(contracts::Validity &validity,
                                  contracts::SynchronizationState &synchronization) const noexcept {
  // §7.3 reaches FAILED only through retry exhaustion or an integrity conflict, and §8.5
  // then requires an explicit restart (or review/barrier) of the synchronization episode.
  // Evidence that would ordinarily mean GAP_DETECTED or SNAPSHOT_PENDING describes a
  // state the owner has already gone beyond, so it cannot step the state machine back.
  if (synchronization_ != contracts::SynchronizationState::failed)
    return;
  validity = contracts::Validity::invalid;
  synchronization = contracts::SynchronizationState::failed;
}

// Publish one availability withdrawal to the store without touching staging.
void ReceiverReducer::publish_withdrawal(contracts::Validity validity,
                                         contracts::SynchronizationState synchronization,
                                         std::string reason, const contracts::ClockStamp &stamp,
                                         ReducerOutput &output) {
  // FAILED needs no hold here: every caller withdraws a VALID/LIVE owner (a FAILED one
  // is INVALID) or is STOP, which publishes FAILED itself.
  ++availability_generation_;
  AvailabilityChange change;
  change.generation = availability_generation_;
  change.validity = validity;
  change.synchronization = synchronization;
  change.available = false;
  change.last_cut = committed_cut_;
  change.reason = std::move(reason);
  output.invalidations.push_back(change);
  // The store withdraws availability for the whole owner; its generation records the
  // prior diagnostic cut rather than establishing a new one. The core sequence is the
  // availability generation, a domain separate from event ordinals.
  auto core = CoreSeq::make(availability_generation_);
  if (!core) {
    store_->fence(validity, synchronization);
    output.faults.push_back(
        fault(ReceiverError::counter_exhausted, "/availability_generation", streams_.incremental));
    return;
  }
  auto published = store_->invalidate({}, validity, synchronization, core.value(), stamp);
  if (published)
    output.availability_generations.push_back(published.value());
  else
    publication_refused(published.error(), stamp, output);
}

// Discard all staging and publish one scoped invalidation.
//
// A FAILED owner stays FAILED: the change is still published, with its own reason, so
// the new evidence is recorded, but as INVALID/FAILED (see `hold_failed`).
void ReceiverReducer::invalidate(const std::vector<InstrumentId> &scope,
                                 contracts::Validity validity,
                                 contracts::SynchronizationState synchronization,
                                 std::string reason, const contracts::ClockStamp &stamp,
                                 ReducerOutput &output) {
  hold_failed(validity, synchronization);
  if (installing_) {
    // Inside a recovery installation nothing may be published: the first failure is
    // recorded and the transaction is rolled back by `install`, which then publishes
    // nothing beyond what the owner already shows.
    if (!install_failure_)
      install_failure_ = fault(ReceiverError::recovery_coverage, reason, streams_.incremental);
    return;
  }
  // Staging is cleared before the invalidation is published so a later input cannot
  // resume half an event, and so no mutation of the rejected event survives.
  staging_ = StagingEvent{};
  validity_ = validity;
  synchronization_ = synchronization;
  ++availability_generation_;
  AvailabilityChange change;
  change.generation = availability_generation_;
  change.validity = validity;
  change.synchronization = synchronization;
  change.available = false;
  change.instruments = scope;
  change.last_cut = committed_cut_;
  change.reason = std::move(reason);
  output.invalidations.push_back(change);
  // The store withdraws availability for the same scope; its own commit records the
  // prior diagnostic cut rather than establishing a new one.
  auto core = CoreSeq::make(availability_generation_);
  if (!core) {
    store_->fence(validity, synchronization);
    output.faults.push_back(
        fault(ReceiverError::counter_exhausted, "/availability_generation", streams_.incremental));
    return;
  }
  auto published = store_->invalidate(scope, validity, synchronization, core.value(), stamp);
  if (published)
    output.availability_generations.push_back(published.value());
  else
    publication_refused(published.error(), stamp, output);
}

// Follow the stop/recovery policy after a refused publication; see the header.
void ReceiverReducer::publication_refused(const BookFault &failure,
                                          const contracts::ClockStamp &stamp,
                                          ReducerOutput &output) {
  // The store has latched its fence, so the owner is already unavailable to every
  // reader that rechecks. The refusal is propagated as a fault and, because the
  // published state can no longer follow the feed, the owner recovers (§3.3: exhausted
  // retention latches invalidation and requests stop/recovery). Held generations are
  // never evicted to make room.
  output.faults.push_back(fault(ReceiverError::bound_exceeded,
                                std::string("/store/") + book_error_name(failure.error),
                                streams_.incremental));
  if (!stopped_)
    request_recovery("PUBLICATION_REFUSED", stamp, output);
}

// Discard the open event over a material row or status it cannot apply; see the header.
void ReceiverReducer::discard_material(const std::optional<InstrumentId> &offender,
                                       ReceiverError error, const char *field, const char *reason,
                                       const DatagramInput &input, ReducerOutput &output) {
  // The scope is collected before `invalidate` clears staging: every instrument whose
  // rows or statuses were already staged in this event loses them with the event. An
  // unidentifiable offender leaves the lost scope unknown, so the whole channel (empty
  // scope) is invalidated instead.
  std::vector<InstrumentId> scope;
  if (offender) {
    const auto add = [&scope](InstrumentId instrument) {
      if (std::find(scope.begin(), scope.end(), instrument) == scope.end())
        scope.push_back(instrument);
    };
    add(*offender);
    for (const auto &operation : staging_.operations)
      add(operation.instrument);
    for (const auto &trade : staging_.trades)
      add(trade.instrument);
    for (const auto &status : staging_.statuses)
      for (const auto &instrument : status.scope)
        add(instrument);
    std::sort(scope.begin(), scope.end());
  }
  invalidate(scope, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
             reason, input.applied_at, output);
  output.faults.push_back(fault(error, field, input.channel, scope));
  // Inside a recovery installation `invalidate` only recorded the failure and the whole
  // transaction rolls back, so no gap or new episode belongs to it.
  if (installing_)
    return;
  const auto packet = current_packet_.value_or(0);
  // One entry per affected instrument (or one for the channel), keeping the earliest
  // discard: processing stops once recovery is pending, so the list stays bounded by the
  // owner scope.
  const auto record = [&](std::optional<InstrumentId> instrument) {
    const bool known =
        std::any_of(unrecovered_gaps_.begin(), unrecovered_gaps_.end(),
                    [&](const UnrecoveredGap &gap) { return gap.instrument == instrument; });
    if (!known)
      unrecovered_gaps_.push_back({instrument, packet, reason});
  };
  if (scope.empty())
    record(std::nullopt);
  for (const auto &instrument : scope)
    record(instrument);
  // The discarded packet is the floor: a candidate must cover it, or replay it from the
  // retained bytes now that its rows can be applied.
  request_recovery(reason, input.applied_at, output);
}

// Enter (or stay in) the owner's recovery episode and signal the core owner.
//
// `floor` is the triggering failed or known-lost incremental position; the lowest one
// of the episode is kept, because a candidate must cover the first loss to be usable.
void ReceiverReducer::request_recovery(std::string reason, const contracts::ClockStamp &stamp,
                                       ReducerOutput &output, std::optional<std::uint32_t> floor) {
  (void)stamp;
  if (installing_)
    return;
  const auto *allowlist = resolver_->allowlist(streams_.incremental);
  if (!allowlist)
    return;
  if (!floor)
    floor = current_packet_;
  if (floor && (!recovery_floor_ || *floor < *recovery_floor_))
    recovery_floor_ = *floor;
  needs_recovery_ = true;
  recovery_requested_ = true;
  if (synchronization_ != contracts::SynchronizationState::failed)
    synchronization_ = contracts::SynchronizationState::snapshot_pending;
  RecoveryRequest recovery;
  recovery.channel = streams_.incremental;
  recovery.epoch = streams_.epoch;
  // The recovery unit is the full owning allowlist, never a subset, because recovery
  // establishes one coherent channel baseline.
  recovery.scope = *allowlist;
  // An after_cut is supplied only when a complete recognized cut exists; a midstream
  // receiver requests without one.
  recovery.after_cut = committed_cut_;
  recovery.loss_generation = loss_generation_;
  recovery.reason = std::move(reason);
  // This is a signal to the core owner, not a sent request: the owner's recovery
  // orchestration assigns the actual attempt and request identities when it starts an
  // attempt, and journals those, so an unsent request never appears with invented IDs.
  output.requests.push_back(std::move(recovery));
}

// Install one validated recovery candidate as a single core transaction; see the header.
Result<ReceiverReducer::InstallOutcome, ReceiverFault>
ReceiverReducer::install(const BaselineCandidate &candidate, const contracts::ClockStamp &now,
                         ReducerOutput &output) {
  using Failure = Result<InstallOutcome, ReceiverFault>;
  const auto refuse = [this](ReceiverError error, const char *field) {
    return Failure::failure(fault(error, field, streams_.incremental));
  };
  const auto &cut = candidate.cut;
  const std::uint32_t k = candidate.cut_packet_message_count;
  if (stopped_)
    return refuse(ReceiverError::unbound_flow, "/install/stopped");
  // Integrity conflicts fail closed; no candidate may paper over disputed provenance.
  if (integrity_failed_)
    return refuse(ReceiverError::integrity_conflict, "/install/integrity");
  // An exhausted episode is FAILED until an explicit operator/core restart (§8.5); no
  // candidate, however valid, restores it inside the run. (The owner runtime does not
  // offer one; this keeps the reducer closed for any other caller.)
  if (synchronization_ == contracts::SynchronizationState::failed)
    return refuse(ReceiverError::recovery_coverage, "/install/failed");
  // The candidate's *frozen* loss generation, not the current one, is what is checked:
  // a newer ingress fault after the attempt froze its generation aborts installation.
  if (candidate.loss_generation != loss_generation_)
    return refuse(ReceiverError::ingress_loss, "/install/loss_generation");
  if (cut.channel != streams_.incremental || cut.epoch != streams_.epoch)
    return refuse(ReceiverError::unbound_flow, "/install/cut");
  // The cut's message ordinal must be strictly inside the cut packet's message count.
  if (k == 0 || k > kMaxMessagesPerDatagram || cut.message_ordinal >= k)
    return refuse(ReceiverError::unsupported_material, "/install/cut_packet_message_count");
  if (cut.event_ordinal == 0 || cut.event_ordinal == UINT64_MAX)
    return refuse(ReceiverError::counter_exhausted, "/install/event_ordinal");
  // Definitions are prerequisites: the snapshot binds to verified matching definition
  // fingerprints and never pretends a missing definition loop was received.
  if (!definitions_ready())
    return refuse(ReceiverError::definition_missing, "/install/definitions");

  const auto q = static_cast<std::uint32_t>(cut.packet.value());
  const auto m = cut.message_ordinal;
  // Cut ordering against the last published cut, compared on (packet, message) with a
  // consistent event ordinal. Identical positions with different ordinals are an
  // integrity failure; a lower position is stale and is discarded without rollback.
  bool identical_cut = false;
  if (committed_cut_) {
    const auto cq = static_cast<std::uint32_t>(committed_cut_->packet.value());
    const auto cm = committed_cut_->message_ordinal;
    const auto position = std::make_pair(q, m);
    const auto published = std::make_pair(cq, cm);
    if (position == published) {
      if (cut.event_ordinal != committed_cut_->event_ordinal)
        return refuse(ReceiverError::integrity_conflict, "/install/event_ordinal");
      identical_cut = true;
    } else if (position < published)
      return refuse(ReceiverError::recovery_coverage, "/install/stale_cut");
    else if (cut.event_ordinal <= committed_cut_->event_ordinal)
      return refuse(ReceiverError::integrity_conflict, "/install/event_order");
  }
  // The cut must reach the first failed or known-lost position of this episode, and any
  // successor the bound dropped: retained suffixes are never asserted contiguous after
  // an unrecorded drop.
  if (recovery_floor_ && q < *recovery_floor_)
    return refuse(ReceiverError::recovery_coverage, "/install/known_loss");
  if (successors_dropped_through_ && q < *successors_dropped_through_)
    return refuse(ReceiverError::recovery_coverage, "/install/successor_drop");

  auto *incremental = stream(streams_.incremental);
  if (!incremental)
    return refuse(ReceiverError::unbound_flow, "/install/stream");
  // Fix the replay target W before replay: the highest already admitted incremental
  // position (selected, buffered or retained as a successor), every known-lost or
  // header-observed position of this episode, and the snapshot's own cut packet. W is
  // never chosen below a known later hole just to make replay pass.
  std::uint32_t target = q;
  const auto raise = [&target](std::uint32_t value) { target = std::max(target, value); };
  if (incremental->cursors.processing_next && *incremental->cursors.processing_next > 1)
    raise(*incremental->cursors.processing_next - 1);
  // An exhausted cursor has admitted the domain's last packet, u32 max, and has no
  // `processing_next` to say so. Without this a lower cut would leave W below packets
  // already admitted, and installation would reopen the exhausted domain behind them.
  if (incremental->cursors.processing_exhausted)
    raise(UINT32_MAX);
  if (!incremental->reorder.empty())
    raise(incremental->reorder.rbegin()->first);
  if (!successors_.empty())
    raise(successors_.rbegin()->first);
  if (!incremental->malformed.empty())
    raise(incremental->malformed.rbegin()->first);
  if (known_position_)
    raise(*known_position_);
  if (incremental->cursors.highest_header_observed)
    raise(*incremental->cursors.highest_header_observed);
  // Every discarded material event is covered by the cut or re-applied by the replay
  // through W without a separate check: an unrecovered gap's packet is one this stream
  // already selected (applied or held for startup definitions), so it is at most
  // processing_next - 1, or u32 max on an exhausted cursor, and W reaches both.

  // Locate the retained bytes for one packet: a selected successor, a buffered future
  // packet or, for an interior cut packet already processed before the failure, the
  // comparison cache. A malformed-only slot has no usable bytes.
  const auto bytes_of = [&](std::uint32_t sequence) -> const CachedPacket * {
    if (const auto found = successors_.find(sequence); found != successors_.end())
      return &found->second;
    if (const auto found = incremental->reorder.find(sequence); found != incremental->reorder.end())
      return &found->second;
    return cached(*incremental, sequence);
  };
  const bool interior = k > m + 1;
  if (interior && !bytes_of(q))
    // A missing interior-cut packet cannot be skipped: its uncovered suffix must be
    // applied, so installation waits for a later candidate instead.
    return refuse(ReceiverError::recovery_coverage, "/install/cut_packet_absent");
  // A complete received successor path strictly after the cut through W is required.
  // A later hole must be filled or covered by a newer snapshot. `resume` is 64-bit: a
  // full cut at the domain's last packet (q = u32 max, not interior) resumes past the
  // domain, so no successor exists or is needed and the cursor stays exhausted (§6.3)
  // instead of wrapping to packet 0. W is itself a u32, so it can never lie beyond such
  // a cut; there is nothing to refuse there.
  const std::uint64_t resume = interior ? std::uint64_t{q} : std::uint64_t{q} + 1;
  for (std::uint64_t sequence = resume; sequence <= target; ++sequence)
    if (!bytes_of(static_cast<std::uint32_t>(sequence)))
      return refuse(ReceiverError::recovery_coverage, "/install/successor_hole");
  if (incremental->cursors.processing_generation == UINT64_MAX)
    return refuse(ReceiverError::counter_exhausted, "/install/processing_generation");

  // Everything this transaction may change on the reducer side is saved, so a refusal
  // during staging or replay restores the exact pre-install state. Auxiliary streams,
  // verified definitions and receipt evidence are never changed by installation.
  struct Saved {
    Stream incremental;
    StagingEvent staging;
    std::optional<std::uint64_t> next_event_ordinal;
    std::optional<contracts::ChannelCut> committed_cut;
    contracts::Validity validity;
    contracts::SynchronizationState synchronization;
    bool needs_recovery;
    std::uint64_t acknowledged_loss_generation;
  } saved{*incremental, staging_,         next_event_ordinal_, committed_cut_,
          validity_,    synchronization_, needs_recovery_,     acknowledged_loss_generation_};
  const auto copies = [&] {
    std::vector<std::pair<std::uint32_t, CachedPacket>> out;
    for (std::uint64_t sequence = resume; sequence <= target; ++sequence)
      out.emplace_back(static_cast<std::uint32_t>(sequence),
                       *bytes_of(static_cast<std::uint32_t>(sequence)));
    return out;
  }();
  const auto rollback = [&](ReceiverFault failure) {
    store_->abort_recovery();
    *incremental = std::move(saved.incremental);
    staging_ = std::move(saved.staging);
    next_event_ordinal_ = saved.next_event_ordinal;
    committed_cut_ = saved.committed_cut;
    validity_ = saved.validity;
    synchronization_ = saved.synchronization;
    needs_recovery_ = saved.needs_recovery;
    acknowledged_loss_generation_ = saved.acknowledged_loss_generation;
    installing_ = false;
    install_failure_.reset();
    current_packet_.reset();
    return Failure::failure(std::move(failure));
  };

  // Stage the snapshot itself: full-scope replacement of sides, statuses and baselines.
  StagedEvent snapshot;
  snapshot.cut = cut;
  snapshot.statuses = candidate.statuses;
  snapshot.operations = candidate.depth;
  snapshot.recovery_installation = true;
  auto begun = store_->begin_recovery(snapshot, candidate.baselines);
  if (!begun)
    return Failure::failure(fault(
        begun.error().error == BookError::report_continuity ? ReceiverError::report_continuity
                                                            : ReceiverError::unsupported_material,
        "/install/" + begun.error().field, streams_.incremental,
        begun.error().instrument ? std::vector<InstrumentId>{*begun.error().instrument}
                                 : std::vector<InstrumentId>{}));
  if (identical_cut) {
    // A snapshot at an already known identical cut must reproduce the same state and
    // report baselines rather than rewrite history.
    const auto published = store_->current();
    bool same = published != nullptr;
    if (same)
      for (const auto &before : published->instruments) {
        const auto *after = store_->state(before.instrument);
        if (!after || after->report_baseline != before.report_baseline ||
            after->trading_state != before.trading_state)
          same = false;
        else
          for (std::size_t i = 0; i < kSidesPerInstrument && same; ++i)
            if (!std::ranges::equal(after->sides[i].levels.values(),
                                    before.sides[i].levels.values()))
              same = false;
      }
    if (!same)
      return rollback(
          fault(ReceiverError::integrity_conflict, "/install/identical_cut", streams_.incremental));
  }

  // Cursor and ordinal transition at C, then replay the retained successors through W
  // in the store's private copy. Staging from before C is discarded wholesale.
  staging_ = StagingEvent{};
  next_event_ordinal_ = cut.event_ordinal + 1;
  committed_cut_ = cut;
  needs_recovery_ = false;
  ++incremental->cursors.processing_generation;
  incremental->cursors.cut_packet_suffix_next.reset();
  // Past u32 max the domain has no next packet: the exhausted state, never a wrap.
  incremental->cursors.processing_exhausted = resume > UINT32_MAX;
  if (incremental->cursors.processing_exhausted)
    incremental->cursors.processing_next.reset();
  else
    incremental->cursors.processing_next = static_cast<std::uint32_t>(resume);
  installing_ = true;
  install_failure_.reset();
  ReducerOutput replay;
  std::size_t replayed_events = 0;
  for (const auto &[sequence, packet] : copies) {
    auto decoded = decode_native_datagram(packet.payload, contracts::FeedKind::incremental);
    if (!decoded)
      return rollback(fault(ReceiverError::malformed_observation, "/install/successor_decode",
                            streams_.incremental));
    DatagramInput synthetic;
    synthetic.observation = packet.chosen;
    synthetic.channel = streams_.incremental;
    synthetic.epoch = streams_.epoch;
    synthetic.applied_at = now;
    const auto before = committed_cut_;
    // An interior cut's packet applies only messages m+1..k-1; later packets apply all.
    process_incremental(*decoded.datagram, synthetic, replay,
                        interior && sequence == q ? m + 1 : 0);
    if (install_failure_)
      return rollback(*install_failure_);
    if (committed_cut_ != before)
      ++replayed_events;
    if (sequence == UINT32_MAX) {
      incremental->cursors.processing_exhausted = true;
      incremental->cursors.processing_next.reset();
    } else
      incremental->cursors.processing_next = sequence + 1;
  }
  // After replay there must be no known uncovered hole through W; the loop above has
  // already proved every position present, so only a trailing open event may remain.
  installing_ = false;

  // Publish exactly once, after every check: the snapshot plus replayed complete events
  // under a new lineage. Installing a coherent baseline and making it available are
  // separate decisions: the installation resolves the incremental hole, but gates it
  // cannot satisfy (an expired auxiliary freshness deadline, a quarantined definition)
  // are applied in this same generation, so nothing actionable is published even
  // briefly. A later complete loop restores availability through `restore_if_ready`.
  const bool available = post_install_gates_pass();
  auto core = CoreSeq::make(committed_cut_->event_ordinal);
  if (!core)
    return rollback(
        fault(ReceiverError::counter_exhausted, "/install/core_sequence", streams_.incremental));
  auto generation =
      store_->finish_recovery(*committed_cut_, core.value(), now, available, quarantined_scope());
  if (!generation)
    return rollback(fault(ReceiverError::bound_exceeded, "/install/" + generation.error().field,
                          streams_.incremental));

  // From here the installation is committed. Semantic work at or below the cut is
  // dropped while raw evidence keeps its ordinary bounds: covered buffered packets move
  // into the comparison cache marked state-covered, and replayed ones are cached too.
  for (auto entry = incremental->reorder.begin(); entry != incremental->reorder.end();) {
    if (entry->first <= target) {
      incremental->reorder_bytes -= entry->second.payload.size();
      auto moved = entry->second;
      moved.state_covered = entry->first <= q;
      if (!cached(*incremental, moved.sequence))
        cache_packet(*incremental, moved);
      entry = incremental->reorder.erase(entry);
    } else
      ++entry;
  }
  for (auto &entry : incremental->cache)
    if (entry.sequence <= q)
      entry.state_covered = true;
  for (auto entry = incremental->malformed.begin(); entry != incremental->malformed.end();) {
    if (entry->first <= target) {
      incremental->malformed_complete.erase(entry->first);
      entry = incremental->malformed.erase(entry);
    } else
      ++entry;
  }
  incremental->unkeyed_pending = false;
  // The hole that started this episode is covered, so its repair deadline is obsolete;
  // the cancellation is explicit and the generation bump makes any in-flight firing
  // stale as well.
  if (incremental->repair_timer)
    output.timers.push_back({*incremental->repair_timer,
                             TimerKind::ab_repair,
                             false,
                             streams_.incremental,
                             streams_.epoch,
                             incremental->cursors.processing_generation,
                             {},
                             std::nullopt});
  incremental->repair_deadline.reset();
  incremental->repair_timer.reset();
  successors_.clear();
  successor_bytes_ = 0;
  successors_dropped_through_.reset();
  recovery_floor_.reset();
  known_position_.reset();
  // The cut reached the episode floor and replay re-applied everything after it, so
  // every discarded material event of the episode is now covered.
  unrecovered_gaps_.clear();
  // Installation required verified definitions, so startup buffering is over.
  startup_definitions_resolved_ = true;
  recovery_requested_ = false;
  current_packet_.reset();
  // Acknowledge exactly the loss generation this attempt froze.
  acknowledged_loss_generation_ = candidate.loss_generation;
  incremental->tail_evidence.reset();
  // Snapshot coverage is the cut packet itself only when the cut is its last message;
  // an interior cut leaves an uncovered suffix, so coverage ends at the packet before.
  {
    const auto q_full = interior ? (q > 1 ? std::optional<std::uint32_t>(q - 1) : std::nullopt)
                                 : std::optional<std::uint32_t>(q);
    if (q_full)
      snapshot_covered_through_ = std::max(snapshot_covered_through_.value_or(0), *q_full);
  }
  validity_ = available ? contracts::Validity::valid : contracts::Validity::stale;
  synchronization_ = available ? contracts::SynchronizationState::live
                               : contracts::SynchronizationState::snapshot_pending;

  output.commits.push_back(generation.value());
  for (auto &trade : replay.trades) {
    trade.recovered = true;
    output.trades.push_back(std::move(trade));
  }
  for (auto &timer : replay.timers)
    output.timers.push_back(std::move(timer));
  for (auto &auxiliary : replay.auxiliary)
    output.auxiliary.push_back(std::move(auxiliary));

  InstallOutcome outcome;
  outcome.final_cut = *committed_cut_;
  outcome.processing_generation = incremental->cursors.processing_generation;
  outcome.generation = generation.value();
  outcome.replayed_events = replayed_events;
  return outcome;
}

// Apply one verified incremental datagram's messages to the staging event.
void ReceiverReducer::process_incremental(const NativeDatagram &datagram,
                                          const DatagramInput &input, ReducerOutput &output,
                                          std::uint32_t first_ordinal) {
  auto *incremental = stream(streams_.incremental);
  const auto packet = PacketSeq::make(datagram.packet_sequence);
  if (!packet) {
    output.faults.push_back(fault(ReceiverError::unbound_flow, "/packet_sequence", input.channel));
    return;
  }
  // The packet being applied is the failed position if any message below fails, which
  // is what a recovery candidate will have to cover.
  current_packet_ = datagram.packet_sequence;
  for (const auto &message : datagram.messages) {
    if (message.ordinal < first_ordinal)
      // Covered prefix of the cut packet: compared and preflighted, never reapplied.
      continue;
    const MessageKey key{{run_, streams_.incremental, streams_.epoch, packet.value()},
                         message.ordinal};
    const auto indicator = [&]() -> std::uint8_t {
      if (const auto *status = std::get_if<NativeSecurityStatus>(&message.body))
        return status->match_event_indicator;
      if (const auto *book = std::get_if<NativeIncrementalBook>(&message.body))
        return book->match_event_indicator;
      if (const auto *trade = std::get_if<NativeTradeSummary>(&message.body))
        return trade->match_event_indicator;
      return 0;
    }();
    // Reject unsupported indicator bits: volume, statistics, recovery and the reserved
    // bit have semantics this receiver does not implement.
    // The rejected event is discarded with unknown instrument scope, so the whole channel
    // holds an unrecovered gap.
    // A status message permits only its end bit (§6.4): a category-final bit there names
    // no category the status belongs to, so it is refused the same way.
    const bool status_message = std::holds_alternative<NativeSecurityStatus>(message.body);
    if ((indicator & ~kAllowedIncrementalMask) != 0 ||
        (status_message && (indicator & ~kEventEndBit) != 0)) {
      discard_material(std::nullopt, ReceiverError::event_indicator, "/MatchEventIndicator",
                       "EVENT_INDICATOR", input, output);
      return;
    }

    if (!staging_.open) {
      staging_.open = true;
      staging_.first = key;
      // The event's deadline begins with its first admitted message and is not
      // extended by fragments or duplicates.
      const auto deadline = checked_deadline(input.applied_at, limits_.event_timeout_ns);
      if (!deadline) {
        discard_material(std::nullopt, ReceiverError::counter_exhausted, "/timers/event_timeout_ns",
                         "TIMER_OVERFLOW", input, output);
        return;
      }
      staging_.deadline = *deadline;
      auto timer = next_id<TraceId>();
      if (timer) {
        staging_.timeout_timer = timer.value();
        output.timers.push_back(
            {timer.value(), TimerKind::event_timeout, true, streams_.incremental, streams_.epoch,
             incremental->cursors.processing_generation, *deadline, std::nullopt});
      }
    }
    staging_.last = key;
    staging_.observations.push_back(input.observation);
    ++staging_.records;
    staging_.encoded_bytes += message.end - message.begin;
    // The first reached event bound fails the event; neither bound may be exceeded.
    if (staging_.records > limits_.event_records || staging_.encoded_bytes > limits_.event_bytes) {
      discard_material(std::nullopt, ReceiverError::event_bounds, "/event", "EVENT_BOUNDS", input,
                       output);
      return;
    }

    if (const auto *status = std::get_if<NativeSecurityStatus>(&message.body)) {
      // Only SecurityTradingEvent 0 is the supported publisher case. Independent
      // implied ON/OFF and other documented values are material unsupported behavior:
      // silently discarding a permission transition that template 52 could not
      // reconstruct is not acceptable.
      // Every discard below loses a material status, so it holds an unrecovered gap and
      // requests recovery rather than letting a later event restore availability. Status
      // failures keep the whole-channel scope they always had.
      if (status->trading_event != 0) {
        discard_material(std::nullopt, ReceiverError::unsupported_material, "/SecurityTradingEvent",
                         "SECURITY_TRADING_EVENT", input, output);
        return;
      }
      const auto normalized = normalize_status(status->trading_status);
      if (normalized.material_error) {
        discard_material(std::nullopt, ReceiverError::status_scope, "/SecurityTradingStatus",
                         "STATUS_UNDOCUMENTED", input, output);
        return;
      }
      // Resolve the scope exactly: a present SecurityID names one instrument, an absent
      // one names the registered group/asset scope. Zero is a value, not the null.
      std::vector<InstrumentId> scope;
      if (status->security_id) {
        const auto *spec = resolver_->resolve(streams_.incremental, InstrumentNamespace::lab,
                                              *status->security_id);
        if (!spec) {
          discard_material(std::nullopt, ReceiverError::status_scope, "/SecurityID", "STATUS_SCOPE",
                           input, output);
          return;
        }
        scope.push_back(spec->id);
      } else {
        scope = resolver_->resolve_group_scope(streams_.incremental, status->security_group,
                                               status->asset);
      }
      if (scope.empty()) {
        // Unknown scope fences the owning group rather than applying to nothing.
        discard_material(std::nullopt, ReceiverError::status_scope, "/SecurityGroup",
                         "STATUS_SCOPE_UNKNOWN", input, output);
        return;
      }
      StatusOperation operation;
      operation.scope = scope;
      operation.raw_state = status->trading_status ? *status->trading_status : 0;
      operation.halt_reason = status->halt_reason;
      if (normalized.retain_prior) {
        // NoChange keeps each instrument's prior state, so the operation is expanded
        // per instrument from the current scratch state.
        for (const auto &instrument : scope) {
          const auto *current = store_->state(instrument);
          StatusOperation retained = operation;
          retained.scope = {instrument};
          retained.normalized = current ? current->trading_state : TradingState::unknown;
          retained.order_permission = current && current->order_permission;
          retained.implication_permission = current && current->implication_permission;
          staging_.statuses.push_back(std::move(retained));
        }
      } else {
        operation.normalized = normalized.state;
        // OPEN enables permissions only when the catalog also permits them; every
        // other state disables both.
        const bool open = normalized.state == TradingState::open;
        for (const auto &instrument : scope) {
          const auto *spec = resolver_->catalog().find(instrument);
          StatusOperation scoped = operation;
          scoped.scope = {instrument};
          scoped.order_permission = open && spec != nullptr;
          scoped.implication_permission = open && spec != nullptr && spec->lab_implied_eligibility;
          staging_.statuses.push_back(std::move(scoped));
        }
      }
      // A status allocates no report number and leaves report baselines unchanged. It
      // still has to reach the event-end check below, because a status-only event is a
      // complete event that advances the channel cut.
    }

    if (const auto *book = std::get_if<NativeIncrementalBook>(&message.body)) {
      for (const auto &row : book->entries) {
        const auto domain = entry_domain(row.entry_type);
        const auto action = entry_action(row.update_action);
        // §6.4: a quote category may not continue after its own final marker inside one
        // event. The markers are recorded after each message's rows, so rows sharing the
        // marker's message are allowed and only a later message's rows are refused.
        if (domain &&
            (domain->first == contracts::BookDomain::explicit_book ? staging_.final_explicit
                                                                   : staging_.final_implied)) {
          discard_material(std::nullopt, ReceiverError::event_indicator, "/MatchEventIndicator",
                           "CATEGORY_AFTER_FINAL", input, output);
          return;
        }
        const auto *spec =
            resolver_->resolve(streams_.incremental, InstrumentNamespace::lab, row.security_id);
        // Each discard below drops a material row: `discard_material` invalidates its
        // scope, holds an unrecovered gap and requests recovery, so no later event can
        // republish the instrument VALID with that row missing.
        if (!domain || !action || !spec) {
          discard_material(spec ? std::optional<InstrumentId>(spec->id) : std::nullopt,
                           ReceiverError::unsupported_material, "/NoMDEntries",
                           "BOOK_ROW_UNSUPPORTED", input, output);
          return;
        }
        // Never publish a decoded price using a guessed scale: a row for an instrument
        // without a verified definition cannot be applied. This is the startup case of a
        // FROM_PACKET_ONE receiver whose definition loop has not completed yet.
        if (!verified_.contains(spec->id.bytes())) {
          discard_material(spec->id, ReceiverError::definition_missing, "/NoMDEntries",
                           "DEFINITION_MISSING", input, output);
          return;
        }
        auto sequence = InstrumentSeq::make(row.report_sequence);
        if (!sequence) {
          // An incremental report of zero is always invalid: zero is only a baseline.
          discard_material(spec->id, ReceiverError::report_continuity, "/RptSeq", "REPORT_ZERO",
                           input, output);
          return;
        }
        BookOperation operation;
        operation.instrument = spec->id;
        operation.domain = domain->first;
        operation.side = domain->second;
        operation.action = *action;
        operation.rank = row.price_level;
        operation.sequence = sequence.value();
        if (row.price_mantissa) {
          auto price = resolver_->price(spec->id, *row.price_mantissa);
          if (!price) {
            discard_material(spec->id, ReceiverError::unsupported_material, "/MDEntryPx",
                             "PRICE_REPRESENTATION", input, output);
            return;
          }
          // Book depth must satisfy the instrument's tick and domain; a public print
          // need not, which is why `require_tick` differs between the two paths.
          const bool require_tick = *action != contracts::BookOperation::delete_rank;
          auto domain_check = resolver_->check_price_domain(spec->id, price.value(), require_tick);
          if (!domain_check) {
            discard_material(spec->id, ReceiverError::unsupported_material, "/MDEntryPx",
                             "PRICE_DOMAIN", input, output);
            return;
          }
          operation.price = price.value();
        }
        if (row.size) {
          auto quantity = resolver_->quantity(spec->id, *row.size);
          if (!quantity) {
            discard_material(spec->id, ReceiverError::unsupported_material, "/MDEntrySize",
                             "QUANTITY_DOMAIN", input, output);
            return;
          }
          operation.quantity = quantity.value().value();
        }
        // Delete semantics control deletion even when the source retains an old
        // positive size, so a delete's price and quantity are normalized away and the
        // raw fields stay in the event's provenance.
        if (*action == contracts::BookOperation::delete_rank) {
          operation.price.reset();
          operation.quantity.reset();
        }
        staging_.operations.push_back(std::move(operation));
        auto &final_report = staging_.final_reports[spec->id.bytes()];
        final_report = std::max<std::uint64_t>(final_report, row.report_sequence);
      }
    }

    if (const auto *trade = std::get_if<NativeTradeSummary>(&message.body)) {
      // §6.4: trade rows may not continue after the event's final-trade marker.
      if (staging_.final_trade && !trade->entries.empty()) {
        discard_material(std::nullopt, ReceiverError::event_indicator, "/MatchEventIndicator",
                         "CATEGORY_AFTER_FINAL", input, output);
        return;
      }
      for (const auto &row : trade->entries) {
        const auto *spec =
            resolver_->resolve(streams_.incremental, InstrumentNamespace::lab, row.security_id);
        // A discarded trade row also consumed a report number, so the instrument's
        // report continuity is broken until recovery: the same gap rule applies.
        if (!spec || !verified_.contains(spec->id.bytes())) {
          discard_material(spec ? std::optional<InstrumentId>(spec->id) : std::nullopt,
                           ReceiverError::definition_missing, "/NoMDEntries", "TRADE_DEFINITION",
                           input, output);
          return;
        }
        auto sequence = InstrumentSeq::make(row.report_sequence);
        auto price = resolver_->price(spec->id, row.price_mantissa);
        auto quantity = resolver_->quantity(spec->id, row.size);
        if (!sequence || !price || !quantity) {
          discard_material(spec->id, ReceiverError::unsupported_material, "/NoMDEntries",
                           "TRADE_REPRESENTATION", input, output);
          return;
        }
        // A public print must be exactly representable in its scale and domain, but it
        // is not forced onto the order-entry grid: an allowed public strategy price can
        // legitimately be off that grid.
        auto domain_check = resolver_->check_price_domain(spec->id, price.value(), false);
        if (!domain_check) {
          discard_material(spec->id, ReceiverError::unsupported_material, "/MDEntryPx",
                           "TRADE_PRICE_DOMAIN", input, output);
          return;
        }
        CanonicalTrade canonical;
        canonical.key = {key, spec->id, sequence.value(), row.entry_ordinal};
        canonical.instrument = spec->id;
        canonical.price = price.value();
        canonical.native_quantity = quantity.value().value();
        canonical.unit = QuantityDomain::contract;
        canonical.aggressor_side = row.aggressor_side;
        canonical.native_trade_entry_id = row.trade_entry_id;
        canonical.number_of_orders = row.number_of_orders == 0
                                         ? std::nullopt
                                         : std::optional<std::int32_t>(row.number_of_orders);
        canonical.source_transact_time = trade->transact_time;
        staging_.trades.push_back(std::move(canonical));
        auto &final_report = staging_.final_reports[spec->id.bytes()];
        final_report = std::max<std::uint64_t>(final_report, row.report_sequence);
      }
    }

    // Category-final markers, recorded after this message's rows from whichever book or
    // trade message carries them: §6.4 names the marker, not the template, so a trade
    // message's bit 2 ends the explicit category exactly as a book message's would. Later
    // rows of a finished category are refused above as CATEGORY_AFTER_FINAL.
    if ((indicator & kFinalTradeBit) != 0)
      staging_.final_trade = true;
    if ((indicator & kFinalExplicitBit) != 0)
      staging_.final_explicit = true;
    if ((indicator & kFinalImpliedBit) != 0)
      staging_.final_implied = true;

    // Only bit 7 closes a matching event. The category-final bits are boundaries and
    // none of them permits publication.
    if ((indicator & kEventEndBit) != 0) {
      close_event(input, output);
      if (!staging_.open && validity_ == contracts::Validity::invalid)
        // The event was rejected; do not continue applying later messages of this
        // datagram to a discarded transaction.
        return;
    }
  }
}

// Emit one auxiliary datagram's messages for loop staging.
//
// Nothing is interpreted here: the message bodies are already decoded and the packet is
// already the canonical selected copy, so the coordinator sees each message exactly once
// in delivery and message order.
void ReceiverReducer::emit_auxiliary(const NativeDatagram &datagram, ChannelId channel,
                                     contracts::FeedKind feed, ReducerOutput &output) {
  const auto packet = PacketSeq::make(datagram.packet_sequence);
  if (!packet)
    return;
  for (const auto &message : datagram.messages) {
    AuxiliaryMessage auxiliary;
    auxiliary.channel = channel;
    auxiliary.feed = feed;
    auxiliary.key = MessageKey{{run_, channel, streams_.epoch, packet.value()}, message.ordinal};
    auxiliary.delivery_sequence = datagram.packet_sequence;
    auxiliary.body = message.body;
    output.auxiliary.push_back(std::move(auxiliary));
  }
}

// Commit the open staging event, or discard it with an invalidation.
void ReceiverReducer::close_event(const DatagramInput &input, ReducerOutput &output) {
  // A midstream receiver cannot invent event ordinal one at its first observed end: it
  // must buffer until it obtains an exact anchor.
  if (!next_event_ordinal_) {
    staging_ = StagingEvent{};
    output.faults.push_back(
        fault(ReceiverError::unanchored_state, "/event_ordinal", input.channel));
    request_recovery("UNANCHORED_STATE", input.applied_at, output);
    return;
  }
  StagedEvent event;
  event.cut.channel = streams_.incremental;
  event.cut.epoch = streams_.epoch;
  event.cut.packet = staging_.last.packet.sequence;
  event.cut.message_ordinal = staging_.last.ordinal;
  event.cut.event_ordinal = *next_event_ordinal_;
  event.statuses = staging_.statuses;
  // Normalize instrument rows into deterministic InstrumentId then report order. The
  // publisher assigns reports before category packing, so this stable per-instrument
  // sort restores the logical report order without rejecting a valid contiguous set
  // that arrived out of numeric order across categories.
  event.operations = staging_.operations;
  // Trade rows consume report numbers in the same per-instrument domain as book rows,
  // so the store checks continuity over both; they change no depth.
  for (const auto &trade : staging_.trades)
    event.trade_reports.push_back({trade.instrument, trade.key.sequence});
  std::stable_sort(event.operations.begin(), event.operations.end(),
                   [](const BookOperation &a, const BookOperation &b) {
                     if (a.instrument != b.instrument)
                       return a.instrument < b.instrument;
                     return a.sequence.value() < b.sequence.value();
                   });
  // Instruments with report rows get their final positive sequence; status-only
  // instruments are absent and are never assigned a fake revision.
  for (const auto &[key, final_report] : staging_.final_reports) {
    auto instrument = InstrumentId::parse(id_hex(key));
    auto sequence = InstrumentSeq::make(final_report);
    if (!instrument || !sequence) {
      staging_ = StagingEvent{};
      output.faults.push_back(
          fault(ReceiverError::report_continuity, "/instrument_cuts", input.channel));
      return;
    }
    event.instrument_cuts.push_back({instrument.value(), sequence.value()});
  }
  std::sort(event.instrument_cuts.begin(), event.instrument_cuts.end(),
            [](const auto &a, const auto &b) { return a.instrument < b.instrument; });

  auto transaction = store_->stage(event);
  if (!transaction && installing_) {
    // A replayed successor that fails validation refuses the whole installation.
    install_failure_ = fault(transaction.error().error == BookError::report_continuity
                                 ? ReceiverError::report_continuity
                                 : ReceiverError::unsupported_material,
                             "/install/replay" + transaction.error().field, input.channel);
    staging_ = StagingEvent{};
    return;
  }
  if (!transaction) {
    // Any row, report set or staged book check failure discards the entire
    // transaction, keeps the previous diagnostic generation and publishes only an
    // invalidation. Known scoped failures still use the conservative whole-group
    // recovery baseline before commits resume.
    // The discarded event's rows are lost data like any other material discard, so the
    // same unrecovered-gap rule applies.
    const auto book_fault = transaction.error();
    discard_material(book_fault.instrument,
                     book_fault.error == BookError::report_continuity
                         ? ReceiverError::report_continuity
                         : ReceiverError::unsupported_material,
                     book_fault.field.c_str(), book_error_name(book_fault.error), input, output);
    return;
  }
  if (installing_) {
    // Successor replay: the event is applied to the store's private recovery copy and
    // becomes visible only with the installing generation. Its cut and ordinal advance
    // exactly as a live commit would, so the final installed cut is the last replayed
    // complete event.
    auto applied = store_->apply_scratch(std::move(transaction.value()));
    if (!applied || *next_event_ordinal_ == UINT64_MAX) {
      install_failure_ = fault(ReceiverError::bound_exceeded, "/install/replay", input.channel);
      staging_ = StagingEvent{};
      return;
    }
    committed_cut_ = event.cut;
    next_event_ordinal_ = *next_event_ordinal_ + 1;
    for (auto &trade : staging_.trades) {
      trade.cut = event.cut;
      output.trades.push_back(trade);
    }
    if (staging_.timeout_timer)
      output.timers.push_back({*staging_.timeout_timer,
                               TimerKind::event_timeout,
                               false,
                               streams_.incremental,
                               streams_.epoch,
                               processing_generation(),
                               {},
                               std::nullopt});
    staging_ = StagingEvent{};
    return;
  }
  // Each committed matching event has its own core sequence; the core adapter assigns
  // it from the application order, which here is the event ordinal.
  auto core = CoreSeq::make(*next_event_ordinal_);
  if (!core) {
    staging_ = StagingEvent{};
    output.faults.push_back(
        fault(ReceiverError::counter_exhausted, "/core_sequence", input.channel));
    return;
  }
  // Availability returns inside this same generation only when every owner gate passes;
  // otherwise the event commits and the owner stays unavailable with its own reason.
  const bool restore = availability_gates_pass();
  auto generation =
      store_->commit(std::move(transaction.value()), core.value(), input.applied_at, restore);
  if (!generation) {
    // The event was not published, so published state no longer follows the feed:
    // withdraw (fenced in place if that cannot publish either) and recover.
    invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
               book_error_name(generation.error().error), input.applied_at, output);
    output.faults.push_back(
        fault(ReceiverError::bound_exceeded, generation.error().field, input.channel));
    request_recovery("PUBLICATION_REFUSED", input.applied_at, output);
    return;
  }
  // The channel's committed cut advances for every accepted native event, including
  // status-only and trade-only events.
  committed_cut_ = event.cut;
  if (*next_event_ordinal_ == UINT64_MAX) {
    staging_ = StagingEvent{};
    output.faults.push_back(
        fault(ReceiverError::counter_exhausted, "/event_ordinal", input.channel));
    return;
  }
  next_event_ordinal_ = *next_event_ordinal_ + 1;
  for (auto &trade : staging_.trades) {
    trade.cut = event.cut;
    output.trades.push_back(trade);
  }
  output.commits.push_back(generation.value());
  // Cancel the event's own timeout: the event no longer exists.
  if (staging_.timeout_timer)
    output.timers.push_back({*staging_.timeout_timer,
                             TimerKind::event_timeout,
                             false,
                             streams_.incremental,
                             streams_.epoch,
                             processing_generation(),
                             {},
                             std::nullopt});
  staging_ = StagingEvent{};
  // Availability resumes only after a complete event validated and no other gate
  // remains; a missing definition, an open hole or a pending recovery keeps the owner
  // unavailable with its own reason. The store already restored the same state.
  if (restore) {
    validity_ = contracts::Validity::valid;
    synchronization_ = contracts::SynchronizationState::live;
  }
}

// Admit one datagram into the total application order.
ReducerOutput ReceiverReducer::apply(const DatagramInput &input) {
  ReducerOutput output;
  if (stopped_) {
    output.faults.push_back(fault(ReceiverError::unbound_flow, "/stopped", input.channel));
    return output;
  }
  auto *target = stream(input.channel);
  // An unbound or ambiguous local flow fails before any canonical identity is
  // generated; there is no fallback by template, segment or source LAB channel.
  if (!target || input.epoch != streams_.epoch) {
    output.faults.push_back(fault(ReceiverError::unbound_flow, "/flow", input.channel));
    return output;
  }
  // An ingress-loss generation newer than the acknowledged one means this stream's
  // scope is already fenced; the bytes stay evidence but cannot be applied.
  if (input.ingress_loss_generation > acknowledged_loss_generation_ &&
      input.ingress_loss_generation != 0 && loss_generation_ != 0 &&
      input.ingress_loss_generation < loss_generation_) {
    output.faults.push_back(
        fault(ReceiverError::ingress_loss, "/ingress_loss_generation", input.channel));
    return output;
  }

  const auto hash = payload_hash(input.payload);
  // A truncated or excess observation never qualifies as canonical: the retained
  // prefix is evidence only, but it still withdraws availability and can only be
  // resolved by a valid copy on the other path or by recovery.
  if (!input.complete) {
    reject_observation(*target, input, false, std::nullopt, "TRUNCATED_OBSERVATION", output);
    return output;
  }
  auto decoded = decode_native_datagram(input.payload, target->cursors.feed);
  if (!decoded) {
    // Malformed bytes do not qualify as canonical either. The decoder's own error code
    // is kept as the fault field so the evidence names the exact structural failure.
    reject_observation(*target, input, true, decoded.fault.error,
                       native_error_name(decoded.fault.error), output);
    return output;
  }
  const auto sequence = decoded.datagram->packet_sequence;
  auto packet_seq = PacketSeq::make(sequence);
  if (!packet_seq) {
    output.faults.push_back(fault(ReceiverError::unbound_flow, "/packet_sequence", input.channel));
    return output;
  }
  const CanonicalPacketKey packet_key{run_, input.channel, input.epoch, packet_seq.value()};

  Selection selection;
  selection.observation = input.observation;
  selection.packet = packet_key;
  selection.payload_sha256 = hash;
  selection.processing_generation = target->cursors.processing_generation;

  // An already selected *or still buffered* sequence: compare the entire retained
  // payload before accepting another observation. Looking only at the processed cache
  // would let a second, different copy of a buffered future packet reach the reorder
  // window unchecked; looking at both is what makes equal-key/different-bytes fatal
  // regardless of whether the first copy has been applied yet.
  if (const auto *existing = retained(*target, sequence)) {
    const bool equal =
        existing->payload.size() == input.payload.size() &&
        std::equal(existing->payload.begin(), existing->payload.end(), input.payload.begin());
    record_receipt(*target, sequence, input.path);
    if (!equal) {
      // Equal key with different bytes is an integrity fault, even after publication
      // and even when the state was already covered. It takes precedence over every
      // late or discarded classification.
      integrity_conflict(*target, input, &packet_key, existing->chosen, output);
      return output;
    }
    selection.classification = existing->state_covered ? SelectionClass::covered_late_equivalent
                                                       : SelectionClass::equivalent;
    selection.comparison = ComparisonClass::exact_equal;
    selection.compared = existing->chosen;
    selection.chosen = existing->chosen;
    // Another observation of an already selected or buffered packet has no second
    // decode effect, event, report, trade volume or cut, consumes no reorder slot or
    // byte budget, and never replaces the chosen observation.
    output.selections.push_back(selection);
    return output;
  }

  // A complete undecodable payload already retained under this key cannot be called
  // equivalent to this valid one: their bytes necessarily differ, so the pair is an
  // integrity conflict even though only one of them decodes. A truncated retained copy
  // is different: it is simply repaired by this valid copy.
  if (const auto bad = target->malformed.find(sequence); bad != target->malformed.end()) {
    if (target->malformed_complete[sequence]) {
      record_receipt(*target, sequence, input.path);
      integrity_conflict(*target, input, &packet_key, bad->second.observation, output);
      return output;
    }
    target->malformed.erase(bad);
    target->malformed_complete.erase(sequence);
  }

  // Seed the cursor from the first verified datagram of this stream.
  if (!target->cursors.processing_next && !target->cursors.processing_exhausted)
    seed_stream(*target, sequence);

  // Below the abandoned floor of an auxiliary segment: discarded late.
  if (target->abandoned_floor && sequence <= *target->abandoned_floor) {
    record_receipt(*target, sequence, input.path);
    selection.classification = SelectionClass::aux_discarded_late;
    selection.comparison = ComparisonClass::unavailable;
    output.selections.push_back(selection);
    return output;
  }

  const auto expected = target->cursors.processing_next;
  if ((expected && sequence < *expected) || target->cursors.processing_exhausted) {
    record_receipt(*target, sequence, input.path);
    // Older than the cache floor: a two-path or current-state integrity guarantee
    // beyond retention is unavailable. Snapshot-covered sequences are classified as
    // covered rather than unverifiable, so an already superseded late packet does not
    // trigger repeated recovery.
    // Only an installed recovery snapshot's coverage grants the covered exemption
    // (§6.3). A position reached by ordinary event processing is not snapshot
    // coverage: once its bytes leave the cache, a late copy cannot be compared and is
    // LATE_UNVERIFIABLE.
    const bool covered = snapshot_covered_through_ && input.channel == streams_.incremental &&
                         sequence <= *snapshot_covered_through_;
    selection.classification =
        covered ? SelectionClass::covered_late_unverifiable : SelectionClass::late_unverifiable;
    selection.comparison = ComparisonClass::unavailable;
    output.selections.push_back(selection);
    if (!covered && input.channel == streams_.incremental) {
      // Default trading availability is withdrawn and a new snapshot is required.
      invalidate({}, contracts::Validity::stale, contracts::SynchronizationState::gap_detected,
                 "LATE_UNVERIFIABLE", input.applied_at, output);
      request_recovery("LATE_UNVERIFIABLE", input.applied_at, output, sequence);
    }
    return output;
  }

  CachedPacket entry;
  entry.sequence = sequence;
  entry.payload = input.payload;
  entry.payload_sha256 = hash;
  entry.chosen = input.observation;

  if (expected && sequence > *expected) {
    // A future packet is buffered in bounded sequence order, the affected views are
    // marked STALE immediately, and a nonextending repair deadline starts at the first
    // evidence of the missing sequence.
    if (target->reorder.size() >= limits_.reorder_packets ||
        target->reorder_bytes + input.payload.size() > limits_.reorder_bytes) {
      record_receipt(*target, sequence, input.path);
      output.faults.push_back(fault(ReceiverError::bound_exceeded, "/reorder", input.channel));
      invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
                 "REORDER_BOUND", input.applied_at, output);
      request_recovery("REORDER_BOUND", input.applied_at, output, *expected);
      return output;
    }
    record_receipt(*target, sequence, input.path);
    target->reorder_bytes += input.payload.size();
    target->reorder.emplace(sequence, entry);
    selection.classification = SelectionClass::future_buffered;
    selection.comparison = ComparisonClass::not_applicable;
    selection.chosen = input.observation;
    output.selections.push_back(selection);
    withdraw_for_gap(*target, input.applied_at, "GAP_DETECTED", output);
    return output;
  }

  // The expected next packet on either path: preflight the whole datagram, select it
  // once and advance the contiguous delivery cursor without waiting for both copies.
  record_receipt(*target, sequence, input.path);
  selection.classification = SelectionClass::selected;
  selection.comparison = ComparisonClass::not_applicable;
  selection.chosen = input.observation;
  output.selections.push_back(selection);
  cache_packet(*target, entry);
  if (sequence == UINT32_MAX) {
    // A maximum packet can be consumed if otherwise valid, but another packet in that
    // domain cannot be admitted without a new explicit domain.
    target->cursors.processing_exhausted = true;
    target->cursors.processing_next.reset();
  } else
    target->cursors.processing_next = sequence + 1;
  consume(*target, *decoded.datagram, entry, input, output);

  // Drain contiguous buffered packets: a repaired hole causes no snapshot and resumes
  // availability only after a complete event validated. A drained packet is never
  // decoded twice into state: it leaves the reorder window as it enters the cache.
  while (!stopped_ && target->cursors.processing_next &&
         target->reorder.contains(*target->cursors.processing_next)) {
    const auto next = *target->cursors.processing_next;
    auto buffered = target->reorder.at(next);
    target->reorder_bytes -= buffered.payload.size();
    target->reorder.erase(next);
    cache_packet(*target, buffered);
    if (next == UINT32_MAX) {
      target->cursors.processing_exhausted = true;
      target->cursors.processing_next.reset();
    } else
      target->cursors.processing_next = next + 1;
    auto drained = decode_native_datagram(buffered.payload, target->cursors.feed);
    if (drained)
      consume(*target, *drained.datagram, buffered, input, output);
  }
  settle_repair(*target, input, output);
  // A repair that closed the last outstanding hole may have committed its events while
  // the hole still held availability (the commit happens before the hole is settled).
  // Re-check the gates now, so a repaired STALE owner is published VALID/LIVE again in
  // this same input instead of waiting for the next event.
  if (validity_ != contracts::Validity::valid)
    restore_if_ready(input.applied_at, output);
  return output;
}

// Admit one timer firing.
ReducerOutput ReceiverReducer::apply(const TimerFired &input) {
  ReducerOutput output;
  // A current timer that fired before its scheduled deadline is rejected as an early
  // timer without satisfying a gap or resetting its still-armed deadline.
  if (input.fired.value_ns < input.scheduled.value_ns) {
    output.faults.push_back(
        fault(ReceiverError::early_timer, timer_kind_name(input.kind), input.channel));
    return output;
  }
  if (stopped_)
    // After a STOP barrier every timer is stale; shutdown never synthesizes an outcome.
    return output;
  switch (input.kind) {
  case TimerKind::ab_repair: {
    if (!input.channel)
      break;
    auto *target = stream(*input.channel);
    // A stale timer (another generation, a released deadline or a different timer id)
    // is recorded by the caller and has no effect here.
    if (!target || !target->repair_deadline || !target->repair_timer ||
        *target->repair_timer != input.timer ||
        input.processing_generation != target->cursors.processing_generation)
      break;
    target->repair_deadline.reset();
    target->repair_timer.reset();
    const bool hole =
        !target->reorder.empty() || !target->malformed.empty() || tail_pending(*target);
    if (!hole) {
      // Only an unkeyed observation was outstanding and no verified sequence is
      // missing now, so whatever it was has been delivered by the valid path.
      // Availability returns with the next validated complete event.
      target->unkeyed_pending = false;
      break;
    }
    if (target->cursors.feed != contracts::FeedKind::incremental) {
      // An auxiliary hole never invalidates incremental state: its partial loop is
      // abandoned and processing rebases to the next buffered verified packet.
      rebase_auxiliary(*target, input.fired, output);
      break;
    }
    // The deadline expired: invalidate the owning incremental group and begin snapshot
    // recovery, because a packet hole has unknown instrument scope. The missing
    // sequence is the episode's known-lost position a candidate must cover.
    target->unkeyed_pending = false;
    const auto missing = target->cursors.processing_next;
    invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
               "UNREPAIRED_GAP", input.fired, output);
    output.faults.push_back(fault(ReceiverError::unrepaired_gap, "/ab_repair", input.channel));
    request_recovery("UNREPAIRED_GAP", input.fired, output, missing);
    break;
  }
  case TimerKind::event_timeout: {
    if (!staging_.open || !staging_.timeout_timer || *staging_.timeout_timer != input.timer)
      // There is no timer for a nonexistent event; a stale firing has no effect.
      break;
    const auto failed = static_cast<std::uint32_t>(staging_.first.packet.sequence.value());
    invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
               "EVENT_TIMEOUT", input.fired, output);
    output.faults.push_back(fault(ReceiverError::event_bounds, "/event_timeout", input.channel));
    request_recovery("EVENT_TIMEOUT", input.fired, output, failed);
    break;
  }
  case TimerKind::auxiliary_freshness: {
    if (!input.channel)
      break;
    auto *target = stream(*input.channel);
    if (!target || !target->freshness_timer || *target->freshness_timer != input.timer ||
        input.processing_generation != target->cursors.processing_generation)
      break;
    target->freshness_timer.reset();
    target->freshness_expired = true;
    // Complete loops are missing past the freshness deadline: the owner's live feed
    // readiness is false. Definitions stay immutable cached facts, staging is kept and
    // the incremental state is not declared wrong, so this withdraws availability
    // (STALE / SNAPSHOT_PENDING) without discarding an open event.
    if (validity_ == contracts::Validity::valid ||
        synchronization_ == contracts::SynchronizationState::live) {
      validity_ = contracts::Validity::stale;
      synchronization_ = contracts::SynchronizationState::snapshot_pending;
      publish_withdrawal(contracts::Validity::stale,
                         contracts::SynchronizationState::snapshot_pending, "AUX_FRESHNESS",
                         input.fired, output);
    } else {
      // Already unavailable: the expiry is still published so the reason is recorded.
      ++availability_generation_;
      AvailabilityChange change;
      change.generation = availability_generation_;
      change.validity = validity_;
      change.synchronization = synchronization_;
      change.available = false;
      change.last_cut = committed_cut_;
      change.reason = "AUX_FRESHNESS";
      output.invalidations.push_back(change);
    }
    break;
  }
  case TimerKind::recovery_attempt:
  case TimerKind::retry_backoff:
  case TimerKind::drain:
    // These belong to the owner's recovery orchestration and the shutdown path, which
    // act on them; the reducer has no state of its own to change for them.
    break;
  }
  return output;
}

// Abandon an auxiliary stream's partial loop at an expired hole and rebase it.
//
// §6.3: record the missing interval, increment the processing generation, set
// processing_next to the lowest buffered verified sequence above the hole and drain
// from there in SEEK_LOOP_START. The abandoned packets are no longer awaited, receipt
// evidence is untouched and freshness is rearmed at the same absolute deadline.
void ReceiverReducer::rebase_auxiliary(Stream &target, const contracts::ClockStamp &stamp,
                                       ReducerOutput &output) {
  if (target.cursors.processing_generation == UINT64_MAX) {
    output.faults.push_back(
        fault(ReceiverError::counter_exhausted, "/processing_generation", target.cursors.channel));
    return;
  }
  AuxiliaryRebase rebase;
  rebase.channel = target.cursors.channel;
  rebase.epoch = target.cursors.epoch;
  const std::uint32_t begin = target.cursors.processing_next.value_or(1);
  std::optional<std::uint32_t> lowest;
  if (!target.reorder.empty())
    lowest = target.reorder.begin()->first;
  // Malformed evidence inside the abandoned interval is part of what is given up; it
  // can no longer hold availability for a loop nobody is waiting for.
  const std::uint32_t end =
      lowest ? *lowest - 1 : (target.malformed.empty() ? begin : target.malformed.rbegin()->first);
  for (auto entry = target.malformed.begin(); entry != target.malformed.end();) {
    if (entry->first <= end) {
      target.malformed_complete.erase(entry->first);
      entry = target.malformed.erase(entry);
    } else
      ++entry;
  }
  target.unkeyed_pending = false;
  rebase.abandoned_begin = begin;
  rebase.abandoned_end = std::max(begin, end);
  target.abandoned_floor = rebase.abandoned_end;
  ++target.cursors.processing_generation;
  rebase.processing_generation = target.cursors.processing_generation;
  if (lowest) {
    target.cursors.processing_next = *lowest;
    rebase.processing_next = *lowest;
  } else
    // Nothing is buffered: the cursor is reseeded from the next verified packet.
    target.cursors.processing_next.reset();
  output.rebases.push_back(rebase);
  // Freshness is rearmed under the new generation at the *same* absolute deadline: a
  // rebase alone never refreshes readiness.
  if (target.freshness_deadline) {
    auto timer = next_id<TraceId>();
    if (timer) {
      if (target.freshness_timer)
        output.timers.push_back({*target.freshness_timer,
                                 TimerKind::auxiliary_freshness,
                                 false,
                                 target.cursors.channel,
                                 target.cursors.epoch,
                                 target.cursors.processing_generation - 1,
                                 {},
                                 std::nullopt});
      target.freshness_timer = timer.value();
      output.timers.push_back({timer.value(), TimerKind::auxiliary_freshness, true,
                               target.cursors.channel, target.cursors.epoch,
                               target.cursors.processing_generation, *target.freshness_deadline,
                               std::nullopt});
    }
  }
  // Drain whatever is now contiguous from the rebased cursor, exactly as a repaired
  // hole would, so loop processing continues without waiting for another packet.
  DatagramInput synthetic;
  synthetic.channel = target.cursors.channel;
  synthetic.epoch = target.cursors.epoch;
  synthetic.applied_at = stamp;
  while (target.cursors.processing_next &&
         target.reorder.contains(*target.cursors.processing_next)) {
    const auto next = *target.cursors.processing_next;
    auto buffered = target.reorder.at(next);
    target.reorder_bytes -= buffered.payload.size();
    target.reorder.erase(next);
    cache_packet(target, buffered);
    synthetic.observation = buffered.chosen;
    if (next == UINT32_MAX) {
      target.cursors.processing_exhausted = true;
      target.cursors.processing_next.reset();
    } else
      target.cursors.processing_next = next + 1;
    auto drained = decode_native_datagram(buffered.payload, target.cursors.feed);
    if (drained)
      consume(target, *drained.datagram, buffered, synthetic, output);
  }
  // Another hole further on starts its own nonextending repair window.
  if (!target.reorder.empty())
    withdraw_for_gap(target, stamp, "GAP_DETECTED", output);
}

// Fail the owner's recovery episode closed; see the header.
void ReceiverReducer::fail_recovery(std::string reason, const contracts::ClockStamp &stamp,
                                    ReducerOutput &output) {
  // From here `invalidate` holds INVALID/FAILED for every later piece of evidence, the
  // availability gates refuse the FAILED owner and `install` refuses it too, so nothing
  // in the run leaves this state (see the header). `needs_recovery_` is deliberately not
  // forced here: it means "awaiting an installation", which can no longer come, and
  // setting it on an owner that was not recovering would make the next incremental
  // packet signal a STARTUP_SNAPSHOT recovery request that nothing will act on.
  invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::failed,
             std::move(reason), stamp, output);
}

// Record that a complete auxiliary loop was accepted on `channel`; see the header.
void ReceiverReducer::loop_completed(ChannelId channel, const contracts::ClockStamp &stamp,
                                     ReducerOutput &output) {
  auto *target = stream(channel);
  if (!target || target->cursors.feed == contracts::FeedKind::incremental || stopped_)
    return;
  // A completed definition loop is what resolves a FROM_PACKET_ONE owner's startup
  // definitions: the incrementals held for them are applied now, before availability is
  // reconsidered below.
  if (target->cursors.feed == contracts::FeedKind::definition)
    drain_startup_buffer(stamp, output);
  const auto interval = target->cursors.feed == contracts::FeedKind::definition
                            ? streams_.definition_interval_ns
                            : streams_.snapshot_interval_ns;
  const auto window = freshness_window(interval);
  if (!window) {
    output.faults.push_back(fault(ReceiverError::bound_exceeded, "/loop_freshness", channel));
    return;
  }
  const auto deadline = checked_deadline(stamp, *window);
  if (!deadline) {
    output.faults.push_back(fault(ReceiverError::counter_exhausted, "/loop_freshness", channel));
    return;
  }
  auto timer = next_id<TraceId>();
  if (!timer)
    return;
  if (target->freshness_timer)
    output.timers.push_back({*target->freshness_timer,
                             TimerKind::auxiliary_freshness,
                             false,
                             channel,
                             target->cursors.epoch,
                             target->cursors.processing_generation,
                             {},
                             std::nullopt});
  target->freshness_timer = timer.value();
  target->freshness_deadline = *deadline;
  target->freshness_expired = false;
  output.timers.push_back({timer.value(), TimerKind::auxiliary_freshness, true, channel,
                           target->cursors.epoch, target->cursors.processing_generation, *deadline,
                           std::nullopt});
  restore_if_ready(stamp, output);
}

// Republish the current state as available if every gate passes and it is not already.
void ReceiverReducer::restore_if_ready(const contracts::ClockStamp &stamp, ReducerOutput &output) {
  if (installing_ || !committed_cut_ || !availability_gates_pass())
    return;
  // `available()` includes the fence: a fenced owner whose gates pass again publishes
  // a fresh generation, which is what releases the fence.
  if (store_->available())
    return;
  // An empty transaction at the unchanged committed cut: the generation advances only
  // the validity and view versions, never the cut, so no event is invented.
  StagedEvent empty;
  empty.cut = *committed_cut_;
  auto transaction = store_->stage(empty);
  auto core = CoreSeq::make(committed_cut_->event_ordinal);
  if (!transaction || !core)
    return;
  auto generation = store_->commit(std::move(transaction.value()), core.value(), stamp, true);
  if (!generation)
    return;
  validity_ = contracts::Validity::valid;
  synchronization_ = contracts::SynchronizationState::live;
  output.availability_generations.push_back(generation.value());
}

// Return the freshness window of one loop interval, or absent on overflow.
std::optional<std::uint64_t> ReceiverReducer::freshness_window(std::uint64_t interval) const {
  const auto multiplier = std::max<std::uint32_t>(limits_.loop_freshness_multiplier, 1);
  // Checked multiplication: an overflowing deadline fails rather than wrapping, and the
  // product must still fit the signed clock domain.
  if (interval == 0 || interval > UINT64_MAX / multiplier)
    return std::nullopt;
  const auto window = interval * multiplier;
  if (window > static_cast<std::uint64_t>(INT64_MAX))
    return std::nullopt;
  return window;
}

// Admit one ingress-loss latch publication.
ReducerOutput ReceiverReducer::apply(const IngressFault &input) {
  ReducerOutput output;
  if (stopped_)
    return output;
  // Scope first (§3.3, INGRESS_FAULT): a STREAM fault naming a delivery stream this owner
  // does not own, or another epoch of one it does, concerns some other owner group and
  // changes nothing here, not even the loss generation, so an unrelated loss cannot
  // abort this owner's recovery. ALL_SELECTED, or a STREAM fault whose stream is
  // unknown, has unknown scope and fences every selected group.
  if (!input.all_selected && input.channel) {
    if (!by_channel_.contains(input.channel->value()))
      return output;
    if (input.epoch && *input.epoch != streams_.epoch)
      return output;
  }
  // The latch is monotone: a newer loss generation always supersedes an older one and
  // prevents installation of an attempt frozen at the older one.
  if (input.loss_generation > loss_generation_)
    loss_generation_ = input.loss_generation;
  if (input.channel) {
    auto *target = stream(*input.channel);
    if (target && input.highest_header_observed &&
        (!target->cursors.highest_header_observed ||
         *input.highest_header_observed > *target->cursors.highest_header_observed))
      // A header observed but never verified is recorded separately; it is not a
      // receipt and does not advance the received prefix.
      target->cursors.highest_header_observed = input.highest_header_observed;
    if (target && target->cursors.feed == contracts::FeedKind::incremental &&
        input.highest_header_observed)
      // The lost packet's position is part of the replay target: a candidate must be
      // followed by a complete successor path through it.
      known_position_ = std::max(known_position_.value_or(0), *input.highest_header_observed);
  }
  // Unknown loss scope fences all selected native groups; a stream-scoped loss still
  // fences the owning incremental group because a packet hole has unknown instrument
  // scope.
  invalidate({}, contracts::Validity::invalid, contracts::SynchronizationState::gap_detected,
             input.all_selected ? "INGRESS_LOSS_ALL" : "INGRESS_LOSS_STREAM", input.observed_at,
             output);
  auto reported = fault(ReceiverError::ingress_loss, "/ingress", input.channel);
  reported.loss_generation = input.loss_generation;
  output.faults.push_back(reported);
  request_recovery("INGRESS_LOSS", input.observed_at, output,
                   known_position_ ? known_position_
                                   : cursors(streams_.incremental)->processing_next);
  return output;
}

// Admit one explicit run barrier.
ReducerOutput ReceiverReducer::apply(const RunBarrier &input) {
  ReducerOutput output;
  if (input.start) {
    // A START barrier arms each required auxiliary stream's first freshness deadline,
    // measured from the barrier's own core admission time, even if no packet ever
    // arrives, so a silent feed still expires.
    for (auto &[channel, target] : by_channel_) {
      if (target.cursors.feed == contracts::FeedKind::incremental)
        continue;
      const auto interval = target.cursors.feed == contracts::FeedKind::definition
                                ? streams_.definition_interval_ns
                                : streams_.snapshot_interval_ns;
      const auto window = freshness_window(interval);
      const auto deadline = window ? checked_deadline(input.applied_at, *window) : std::nullopt;
      if (!deadline) {
        output.faults.push_back(
            fault(ReceiverError::bound_exceeded, "/loop_freshness", ChannelId(channel)));
        continue;
      }
      auto timer = next_id<TraceId>();
      if (!timer)
        continue;
      target.freshness_timer = timer.value();
      target.freshness_deadline = *deadline;
      target.freshness_expired = false;
      output.timers.push_back({timer.value(), TimerKind::auxiliary_freshness, true,
                               ChannelId(channel), target.cursors.epoch,
                               target.cursors.processing_generation, *deadline, std::nullopt});
    }
    // Startup is INVALID and UNSYNCHRONIZED with no actionable view until definitions
    // and an exact baseline exist.
    validity_ = contracts::Validity::invalid;
    synchronization_ = contracts::SynchronizationState::unsynchronized;
    // FROM_PACKET_ONE only anchors when the first actual incremental sequence is one
    // and processing from there is uninterrupted; it is not asserted at the barrier.
    next_event_ordinal_.reset();
  } else {
    // A STOP barrier stops new admission and availability. A partial event is never
    // given a synthesized end marker, and every armed timer is cancelled so shutdown
    // cannot fire a stale repair, event or freshness outcome afterwards.
    for (auto &[channel, target] : by_channel_) {
      if (target.repair_timer)
        output.timers.push_back({*target.repair_timer,
                                 TimerKind::ab_repair,
                                 false,
                                 ChannelId(channel),
                                 target.cursors.epoch,
                                 target.cursors.processing_generation,
                                 {},
                                 std::nullopt});
      if (target.freshness_timer)
        output.timers.push_back({*target.freshness_timer,
                                 TimerKind::auxiliary_freshness,
                                 false,
                                 ChannelId(channel),
                                 target.cursors.epoch,
                                 target.cursors.processing_generation,
                                 {},
                                 std::nullopt});
      target.repair_timer.reset();
      target.repair_deadline.reset();
      target.freshness_timer.reset();
    }
    if (staging_.timeout_timer)
      output.timers.push_back({*staging_.timeout_timer,
                               TimerKind::event_timeout,
                               false,
                               streams_.incremental,
                               streams_.epoch,
                               processing_generation(),
                               {},
                               std::nullopt});
    staging_ = StagingEvent{};
    validity_ = contracts::Validity::invalid;
    synchronization_ = contracts::SynchronizationState::failed;
    // The withdrawal reaches the published generation too, so a reader that rechecks
    // after shutdown sees an unavailable table rather than the last live one. An open
    // recovery copy is discarded first; nothing from it was ever published.
    store_->abort_recovery();
    publish_withdrawal(validity_, synchronization_,
                       input.reason.empty() ? "RUN_BARRIER_STOP" : input.reason, input.applied_at,
                       output);
    stopped_ = true;
  }
  return output;
}

} // namespace atlas::market_data
