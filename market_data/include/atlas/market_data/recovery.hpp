// Core-owned definition loops, snapshot loops, ALRC staging and installation.
//
// Purpose and responsibilities
//   Own everything between "the receiver knows it needs a baseline" and "the receiver
//   has an exact baseline". That is three separate jobs:
//     * stage bounded definition loops on the definition stream and publish verified
//       definitions only when a provably complete loop arrives;
//     * stage bounded template-52 snapshot loops on the snapshot stream, and decide
//       whether such a loop has an exact complete-event anchor;
//     * run one ALRC attempt at a time: frame validation, chunk assembly, whole-hash
//       verification, trusted aggregate validation, and the all-or-nothing install
//       transition, under a fixed attempt deadline and a fixed retry policy.
//
// Role in the architecture
//   Pure core-owned reducer beside `ReceiverReducer`. It performs no transport: the
//   market I/O reactor hands it already-received ALRC application frames, and it
//   returns owned requests and candidates. The reducer owns delivery cursors and book
//   state; the coordinator owns recovery candidates and attempt lifecycle, and it
//   produces exactly the inputs `ReceiverReducer::install` consumes.
//
// Ownership and assumptions
//   * One installing attempt per owner. A native SBE candidate and an ALRC candidate
//     may be staged at the same time; exactly one wins at a core turn and the other is
//     cancelled and discarded, with both causal histories retained. Their rows are
//     never merged merely because prices agree.
//   * A loop is usable only when it is provably complete: starting mid-loop is not a
//     complete loop, and partial loops are never concatenated to reach a count.
//   * Nothing here advances receipt evidence. A snapshot establishes state coverage,
//     which is a different fact from having received bytes.
//   * `SnapshotComplete` is never sufficient on its own. Arrival order is not
//     completeness, so installation requires every chunk plus the matching whole hash.
//   * Mode V2 admission requires the aggregate schema to be bound; until the P0
//     producer and shared-contract work is supplied, a V2 attempt fails with
//     `RECOVERY_CONTRACT_UNAVAILABLE` rather than silently falling back to V1.
#pragma once
#include <atlas/contracts/native.hpp>
#include <atlas/market_data/book_store.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <atlas/market_data/reference_resolver.hpp>
#include <atlas/wire/codec.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable recovery fault codes, exported in evidence and journals.
enum class RecoveryError : std::uint16_t {
  none = 0,
  // A candidate loop is not provably complete: missing leading reports, a short count,
  // or a start that is not the first required instrument.
  loop_incomplete = 1,
  // The frozen loop metadata key changed before the candidate completed.
  loop_key_change = 2,
  // A duplicate instrument report with changed content, or a repeated report number.
  loop_duplicate = 3,
  // Reports did not arrive in the required serialized InstrumentId order.
  loop_order = 4,
  // `TotNumReports` disagrees with the required owner scope size, or changed.
  loop_count = 5,
  // A byte, instrument, chunk or candidate bound was reached.
  bound_exceeded = 6,
  // ALRC carrier framing, magic, version or declared length is invalid.
  framing = 7,
  // A conflicting duplicate chunk, count, snapshot identity, cut or hash.
  chunk_conflict = 8,
  // The assembled aggregate's SHA-256 differs from the declared whole hash.
  hash_mismatch = 9,
  // The aggregate failed the trusted schema or its semantic checks.
  aggregate_invalid = 10,
  // The aggregate's instrument scope is not exactly the full owner allowlist.
  scope_mismatch = 11,
  // The candidate cut does not cover the triggering loss or the last published cut, or
  // it sits behind an unfillable hole.
  cut_coverage = 12,
  // A template-52 loop has no exact complete-event anchor, so it is a nonactionable
  // staged state candidate that must trigger ALRC.
  unanchored = 13,
  // Native recovery mode V2 is bound but its aggregate contract is not available.
  mode_unavailable = 14,
  // The attempt's fixed total deadline expired.
  attempt_timeout = 15,
  // The episode's three attempts are exhausted; the owner must restart explicitly.
  attempts_exhausted = 16,
  // A reply from a previous attempt or connection incarnation arrived.
  stale_reply = 17,
  // An identity or generation counter is exhausted.
  counter_exhausted = 18,
  // A definition for a resolved allowlisted instrument materially disagrees with the
  // immutable catalog projection (§5). Unlike an incomplete loop, this is not repaired
  // by a later loop: the instrument is quarantined until a reference-owner barrier.
  definition_conflict = 19
};
// Return the stable spelling used in journals, evidence and tests.
const char *recovery_error_name(RecoveryError error) noexcept;

// One recovery failure with the narrowest scope known at refusal.
struct RecoveryFault {
  RecoveryError error = RecoveryError::none;
  std::string field;
  std::optional<contracts::AttemptId> attempt;
  std::optional<InstrumentId> instrument;
};

// Where a validated baseline candidate came from.
enum class SnapshotSource : std::uint8_t {
  // The hash-verified ALRC aggregate.
  alrc = 1,
  // A complete, anchored template-52 loop. SBE carries no wire snapshot identity or
  // hash, so the receiver generates a normalized candidate and hashes its own
  // canonical projection.
  native_sbe = 2
};
// Return the stable spelling used in journals, evidence and tests.
const char *snapshot_source_name(SnapshotSource value) noexcept;

// A validated baseline candidate, ready for the install transition.
//
// It carries exactly what `ReceiverReducer::install` needs plus the evidence a
// recovery outcome record must report. Holding one does not install it: the core owner
// still rechecks the ingress-loss generation and the definition and run bindings
// immediately before installation.
struct BaselineCandidate {
  SnapshotSource source{};
  contracts::AttemptId attempt;
  contracts::SnapshotId snapshot;
  // SHA-256 of the validated ALRC aggregate, or of the receiver's own canonical
  // projection for a native SBE candidate.
  ContentHash snapshot_sha256;
  contracts::ChannelCut cut;
  // Exact count of complete messages in the canonical cut packet, 1..44, strictly
  // greater than the cut's message ordinal.
  std::uint32_t cut_packet_message_count = 0;
  // Full owner scope's baselines with zero meaning NEVER_UPDATED, sorted by
  // serialized InstrumentId.
  std::vector<std::pair<InstrumentId, std::uint32_t>> baselines;
  // The snapshot's occupied levels only, already normalized. They carry no clear
  // operations: the installation transaction (`BookStore::begin_recovery`) first clears
  // all four sides of every instrument in the owner scope, then applies these rows, so a
  // side or instrument absent here is installed empty with its tail proven empty.
  std::vector<BookOperation> depth;
  // Per-instrument trading state at the cut.
  std::vector<StatusOperation> statuses;
  // The ingress-loss generation this attempt froze.
  std::uint64_t loss_generation = 0;
};

// One attempt's lifecycle state.
enum class AttemptState : std::uint8_t {
  // No attempt is in flight.
  idle = 1,
  // A request has been emitted and replies are being assembled.
  awaiting = 2,
  // A validated candidate is staged and awaiting the core turn that installs it.
  staged = 3,
  // The attempt failed; a retry may follow within the episode's policy.
  failed = 4,
  // The episode's attempts are exhausted and an explicit operator or core restart of
  // the synchronization episode is required. There is no unbounded reconnect loop.
  exhausted = 5
};
// Return the stable spelling used in journals, evidence and tests.
const char *attempt_state_name(AttemptState value) noexcept;

class RecoveryCoordinator {
public:
  // Bounded limits and fixed timers, materialized from the admitted receiver binding.
  struct Limits {
    std::uint64_t snapshot_bytes = 1048576;
    std::uint32_t snapshot_chunks = 32;
    std::uint64_t definition_bytes = 1048576;
    std::uint32_t definition_instruments = 128;
    // One attempt's total deadline: connect, framing, assembly and validation. Progress
    // and duplicates do not extend it.
    std::uint64_t recovery_attempt_ns = 2000000000;
    // Exactly two nondecreasing retry delays, for the first and second retry.
    std::array<std::uint64_t, 2> retry_backoff_ns{100000000, 200000000};
    // Changing the retry cardinality is a receiver-policy version change, so this is a
    // constant rather than a tunable.
    std::uint32_t recovery_attempts = 3;
  };

  // Construct a coordinator for one owning native group.
  //
  // `mode` is the admitted native recovery mode and `aggregate_schema_available` says
  // whether the mode's aggregate contract is actually present in this build. A V2 mode
  // without that contract fails admission rather than degrading to V1. `context` is the
  // receiver's own admitted source context: a returned aggregate must agree with it
  // exactly, and it is never read out of the aggregate's own JSON.
  static Result<std::unique_ptr<RecoveryCoordinator>, RecoveryFault>
  create(std::shared_ptr<const NativeReferenceResolver> resolver, ChannelId owner,
         ChannelEpoch epoch, RunId run, contracts::NativeRecoveryMode mode,
         bool aggregate_schema_available, wire::NativeSnapshotContext context, Limits limits,
         std::uint64_t id_prefix);

  // Offer one decoded definition message from the definition stream.
  //
  // Loops are staged by stream epoch, continuous delivery order, report count and the
  // final definition MatchEventIndicator bit 7. A candidate starts only at the first
  // required instrument in serialized InstrumentId order with a nonnull
  // `TotNumReports` equal to the required scope size; every other message while
  // seeking is skipped with its identity retained. On completion the verified
  // definitions of the whole loop are returned; otherwise the result is empty and the
  // candidate keeps accumulating. A failure discards the candidate, and a later
  // complete loop can replace it.
  Result<std::vector<VerifiedDefinition>, RecoveryFault>
  offer_definition(const NativeDefinition &definition, const MessageKey &source,
                   std::uint32_t delivery_sequence);

  // Abandon the current definition candidate after its repair window expired.
  //
  // This discards loop staging without touching receipt evidence or the last completed
  // loop's freshness, which keeps its own absolute deadline.
  void abandon_definition_loop();

  // Offer one decoded template-52 snapshot message from the snapshot stream.
  //
  // A loop is collected within a contiguous canonical snapshot processing segment,
  // keyed locally by owner epoch, frozen transaction time, incremental packet cut and
  // expected report count. A key change before completion discards the candidate and a
  // duplicate instrument with changed content fails it. On completion, the loop becomes
  // a baseline candidate only when `anchor` supplies the exact complete-event boundary
  // and ordinal that template 52 cannot carry; otherwise the loop is a nonactionable
  // staged state candidate and `unanchored` is returned so the caller triggers ALRC.
  struct IncrementalAnchor {
    // The exact event ordinal recorded by uninterrupted processing from an exact
    // anchor, or supplied by a hash-verified ALRC snapshot at the same cut.
    std::uint64_t event_ordinal = 0;
    // Message ordinal of the named end inside the cut packet.
    std::uint32_t message_ordinal = 0;
    // Exact number of complete messages in that cut packet.
    std::uint32_t cut_packet_message_count = 0;
  };
  Result<std::optional<BaselineCandidate>, RecoveryFault>
  offer_snapshot(const NativeSnapshotRefresh &refresh, const MessageKey &source,
                 std::uint32_t delivery_sequence, const std::optional<IncrementalAnchor> &anchor);

  // Abandon the current snapshot candidate after its repair window expired.
  void abandon_snapshot_loop();

  // Begin one recovery attempt and return the ALRC request bytes to send.
  //
  // `after_cut` is supplied only when a complete recognized cut exists. The attempt's
  // fixed total deadline starts at `now`. Exceeding the episode's attempt count returns
  // `attempts_exhausted` and leaves the coordinator in the exhausted state.
  struct Attempt {
    contracts::AttemptId attempt;
    CommandId request;
    std::vector<std::uint8_t> frame;
    contracts::ClockStamp deadline;
    std::uint32_t ordinal = 0;
  };
  Result<Attempt, RecoveryFault>
  begin_attempt(std::uint64_t loss_generation,
                const std::optional<contracts::ChannelCut> &after_cut,
                const contracts::ClockStamp &now);

  // Offer one complete received ALRC application frame.
  //
  // Framing is validated with the existing recovery codec, so every split and
  // concatenated frame is handled identically. A chunk is admitted only when its run,
  // request, owner, epoch, identity, count, index, content bound and whole hash all
  // agree with the attempt and with the chunks already held. `SnapshotComplete` must
  // match the same identity, cut and hash, and must accompany all chunks: arrival order
  // is not completeness. Returns a candidate only once the aggregate is fully
  // assembled, hash verified, schema validated and semantically checked.
  Result<std::optional<BaselineCandidate>, RecoveryFault>
  offer_recovery_frame(std::span<const std::uint8_t> frame, const contracts::ClockStamp &now);

  // Record that the attempt's fixed deadline expired, and return the retry delay.
  //
  // Returns an absent delay when the episode's attempts are exhausted, which requires
  // an explicit operator or core restart rather than another automatic reconnect.
  std::optional<std::uint64_t> expire_attempt();

  // Record a successful installation, which resets the episode counter.
  void installed();

  // Return the attempt lifecycle state.
  AttemptState state() const noexcept { return state_; }
  // Return how many attempts this episode has already consumed.
  std::uint32_t attempts_used() const noexcept { return attempts_used_; }
  // Return the attempt currently in flight, if any.
  std::optional<contracts::AttemptId> attempt() const noexcept { return attempt_; }
  // Return the admitted recovery mode.
  contracts::NativeRecoveryMode mode() const noexcept { return mode_; }
  // Return the owning incremental channel this coordinator recovers.
  ChannelId owner() const noexcept { return owner_; }
  // Return the full owner allowlist every request names, or nullptr if unresolved.
  const std::vector<InstrumentId> *scope_of() const noexcept;
  // Return the number of instruments the current definition candidate has collected,
  // for bounded-resource evidence.
  std::size_t definition_candidate_size() const noexcept { return definition_loop_.rows.size(); }
  // Return the number of instruments the current snapshot candidate has collected.
  std::size_t snapshot_candidate_size() const noexcept { return snapshot_loop_.rows.size(); }

private:
  // Only `create` constructs a validated coordinator.
  RecoveryCoordinator() = default;

  // One accumulating definition loop candidate.
  struct DefinitionLoop {
    bool seeking = true;
    std::uint32_t total_reports = 0;
    // Delivery sequence of the last admitted message, for continuity.
    std::optional<std::uint32_t> last_sequence;
    std::size_t bytes = 0;
    std::vector<VerifiedDefinition> rows;
  };
  // One accumulating template-52 snapshot loop candidate.
  struct SnapshotLoop {
    bool seeking = true;
    // Frozen loop metadata: transaction time, incremental packet cut and report count.
    std::uint64_t transact_time = 0;
    std::uint32_t last_msg_seq_num_processed = 0, total_reports = 0;
    std::optional<std::uint32_t> last_sequence;
    std::size_t bytes = 0;
    // Collected rows keyed by serialized instrument identity.
    std::map<std::array<std::uint8_t, 16>, NativeSnapshotRefresh> rows;
  };

  // Generate the next run-local identity from the coordinator's assigned prefix.
  template <class Id> Result<Id, RecoveryFault> next_id();
  // Return the required owner scope in serialized InstrumentId order.
  const std::vector<InstrumentId> &scope() const;
  // Turn one completed snapshot loop into a baseline candidate.
  Result<BaselineCandidate, RecoveryFault> build_sbe_candidate(const IncrementalAnchor &anchor);
  // Turn one validated ALRC aggregate into a baseline candidate.
  Result<BaselineCandidate, RecoveryFault> build_alrc_candidate(const std::string &canonical,
                                                                contracts::SnapshotId snapshot,
                                                                ContentHash whole_hash,
                                                                const contracts::ChannelCut &cut);

  std::shared_ptr<const NativeReferenceResolver> resolver_;
  ChannelId owner_;
  ChannelEpoch epoch_;
  RunId run_;
  contracts::NativeRecoveryMode mode_ = contracts::NativeRecoveryMode::lab_alrc_native_cut_v1;
  bool aggregate_schema_available_ = false;
  wire::NativeSnapshotContext context_{};
  Limits limits_{};
  std::uint64_t id_prefix_ = 0, id_counter_ = 0;
  DefinitionLoop definition_loop_;
  SnapshotLoop snapshot_loop_;
  AttemptState state_ = AttemptState::idle;
  std::uint32_t attempts_used_ = 0;
  std::optional<contracts::AttemptId> attempt_;
  std::optional<CommandId> request_;
  std::optional<contracts::ClockStamp> deadline_;
  std::uint64_t loss_generation_ = 0;
  // Bounded chunk staging for the in-flight attempt.
  std::unique_ptr<wire::ChunkAssembly> assembly_;
  std::optional<contracts::SnapshotId> staged_snapshot_;
  std::optional<contracts::ChannelCut> staged_cut_;
  std::optional<ContentHash> staged_hash_;
  std::uint16_t staged_count_ = 0;
  std::size_t staged_received_ = 0;
  bool complete_seen_ = false;
};

} // namespace atlas::market_data
