// Receiver journal and trace adapter: evidence, replay inputs and replay assertions.
//
// Purpose and responsibilities
//   Translate the receiver's typed inputs and outcomes into the canonical version-two
//   journal payloads, and read them back as replay inputs. Writing produces the exact
//   bytes an exporter and a replay both consume; reading reconstructs the original core
//   input order and the recorded selections and outcomes.
//
// Role in the architecture
//   The evidence boundary between the reducers and the sealed journal. Timers, ingress
//   faults and transport outcomes are original replay inputs; recorded selections and
//   outcomes are deterministic assertions, never a substitute for executing the
//   reducers. Replay therefore re-executes the decoder, arbiter, reference resolver,
//   event and book reducers and the recovery coordinator, then compares.
//
// Ownership and assumptions
//   * `input_ordinal` is the core's own recorded input-admission order, beginning at
//     one and increasing by one per `ReceiverInput`. An assertion refers to an existing
//     ordinal and never allocates another.
//   * A trace or I/O producer file cannot introduce a second competing core input
//     order; only the core producer's file carries `input_id` and `applied_at`.
//   * The adapter writes canonical JSON: compact UTF-8, object keys sorted by unsigned
//     byte order, no trailing newline, large numbers as the specified decimal strings.
//     Replay reconstructs inputs from the JSON, so an inline and a raw-span
//     representation of the same bytes are equivalent inputs while remaining
//     distinguishable in the export.
//   * ALRC frames and recovery transport outcomes are inputs in the same single core
//     order as datagrams, timers, faults and barriers. `read` returns all of them, and
//     the recovery results, requests and auxiliary rebases they cause are recorded as
//     outcomes, so replay reconstructs the recovery exchange without any network send.
//   * Outcome rows take their `emitted_at` from the admission time of the input being
//     applied, so the logical record sequence is a deterministic function of the inputs
//     and replay can demand that it match exactly, record for record.
//   * `JournalSink`/`JournalOutput`/`seal_journal` own journal durability: every write,
//     the final flush and the close are checked, and any failure makes the run's
//     verdict unsuccessful with INCOMPLETE traces.
#pragma once
#include <atlas/market_data/owner_runtime.hpp>
#include <atlas/market_data/receiver.hpp>
#include <atlas/wire/receiver_journal.hpp>
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace atlas::market_data {

// Stable adapter fault codes, exported in evidence and journals.
enum class TraceError : std::uint16_t {
  none = 0,
  // An identity, producer or effective hash is missing or zero.
  identity = 1,
  // A payload could not be built, or it failed its own trusted schema.
  payload = 2,
  // The physical record envelope refused the logical record.
  framing = 3,
  // An input ordinal or owner sequence is exhausted.
  counter_exhausted = 4,
  // A replayed record's recorded assertion disagrees with the re-executed reducers.
  replay_mismatch = 5,
  // A journal scan ended incomplete, so replay cannot be complete either.
  incomplete = 6
};
// Return the stable spelling used in journals, evidence and tests.
const char *trace_error_name(TraceError error) noexcept;

// One adapter failure with the ordinal it concerns when one is known.
struct TraceFault {
  TraceError error = TraceError::none;
  std::string detail;
  std::uint64_t input_ordinal = 0;
};

// The identities every receiver journal record binds.
struct ReceiverJournalIdentity {
  RunId run;
  HostId host;
  BootId boot;
  // The registered IO and CORE producers from the effective binding.
  ProducerId io_producer, core_producer;
  // The receiver's effective binding hash. The source context is reached through it,
  // so it is deliberately not a publisher CONFIGURATION hash.
  ContentHash effective_hash;
  // The admitted native recovery mode of each selected owner channel. A recovery request
  // records the mode its own owner is actually bound to; writing a fixed mode would make
  // the journal claim a recovery contract the run was not using.
  std::map<std::uint32_t, contracts::NativeRecoveryMode> recovery_modes;
};

// One reconstructed replay input, in recorded core admission order.
//
// Exactly one member is present, matching the record's own `kind`.
struct ReplayInput {
  std::uint64_t input_ordinal = 0;
  std::optional<DatagramInput> datagram;
  std::optional<TimerFired> timer;
  std::optional<IngressFault> ingress;
  std::optional<RunBarrier> barrier;
  // Recovery exchange inputs, delivered to the owner's recovery orchestration.
  std::optional<RecoveryFrameInput> frame;
  std::optional<RecoveryTransportInput> transport;
};

// One recorded assertion read back from the journal.
//
// These are compared against the re-executed reducers' own output; they are never
// applied as state.
struct ReplayAssertion {
  std::uint64_t input_ordinal = 0;
  // A recorded selection, present for a ReceiverSelection record.
  std::optional<Selection> selection;
  // A recorded commit's state digest and core sequence, present for a COMMIT outcome.
  // The cut is present only when that generation established one: an invalidation
  // published before any complete event establishes none, and its row says so with its
  // own reason rather than naming a zero cut.
  std::optional<contracts::ChannelCut> commit_cut;
  std::optional<ContentHash> commit_state_digest;
  std::optional<std::uint64_t> commit_core_sequence;
};

// Everything one journal file replays to.
// One logical record exactly as written: its record type and its canonical payload.
struct LogicalRecord {
  wire::ReceiverRecordType type{};
  std::string payload;
};

struct ReplayProgram {
  ReceiverJournalIdentity identity;
  std::vector<ReplayInput> inputs;
  std::vector<ReplayAssertion> assertions;
  // COMPLETE only when the file ended cleanly with every fragment group closed.
  contracts::Completeness completeness = contracts::Completeness::unknown;
  std::size_t last_verified_offset = 0;
  // Every logical record in file order. Replay regenerates this sequence by executing
  // the inputs and requires it to match exactly, so a missing or extra effect anywhere
  // fails rather than a matching prefix passing.
  std::vector<LogicalRecord> records;
};

// The seal's completeness labels and verdict, decided from facts only.
struct SealVerdict {
  contracts::Completeness packets = contracts::Completeness::unknown;
  contracts::Completeness traces = contracts::Completeness::unknown;
  bool success = false;
  std::string reason;
};

// Decide the seal's labels.
//
// `io_packets`/`io_success`/`io_reason` are the reactor's own drain result, which is
// UNKNOWN for a clean application drain and INCOMPLETE for a known drop or backlog.
// `known_receipt_loss` is any owner's proven receipt hole, which makes packets
// INCOMPLETE even when recovery made the books valid (recovery repairs state, never
// history). Traces are COMPLETE only when a journal was written and every record was
// accepted; no journal at all is known trace loss and is INCOMPLETE, as is a refused or
// failed write. Nothing here can make packets COMPLETE: an application socket cannot
// observe kernel or network loss. The seal succeeds when the drain completed and a
// requested journal is whole; packet completeness UNKNOWN does not fail it.
SealVerdict decide_seal(contracts::Completeness io_packets, bool io_success,
                        const std::string &io_reason, bool known_receipt_loss, bool journal_active,
                        bool journal_failed);

// Compare a recorded logical record sequence (without its seal) with a regenerated one.
//
// Returns absent only for an exact match, record for record, in type and canonical
// payload. Otherwise returns a description naming the first differing index, or the
// first missing or extra record, so a replay can never pass on a matching prefix.
std::optional<std::string> first_record_mismatch(const std::vector<LogicalRecord> &recorded,
                                                 const std::vector<LogicalRecord> &produced);

class ReceiverTraceAdapter {
public:
  // Construct an adapter bound to one run's identities.
  static Result<std::unique_ptr<ReceiverTraceAdapter>, TraceFault>
  create(ReceiverJournalIdentity identity);

  // Return the exact 92-byte version-two header of the core producer's file.
  Result<wire::Bytes, TraceFault> core_header() const;
  // Return the exact header of the I/O producer's file, which retains physical
  // observations before core admission without inventing a core input ordinal.
  Result<wire::Bytes, TraceFault> io_header() const;

  // Record one datagram input and return its physical records.
  //
  // The input ordinal is allocated here, so the adapter is the single authority on core
  // admission order.
  Result<std::vector<wire::Bytes>, TraceFault> record(const DatagramInput &input);
  // Record one timer firing.
  Result<std::vector<wire::Bytes>, TraceFault> record(const TimerFired &input);
  // Record one ingress-loss latch publication.
  Result<std::vector<wire::Bytes>, TraceFault> record(const IngressFault &input);
  // Record one explicit run barrier.
  Result<std::vector<wire::Bytes>, TraceFault> record(const RunBarrier &input);
  // Record one canonical selection as a deterministic assertion about the current
  // input. A malformed or unkeyable observation has no selection at all.
  Result<std::vector<wire::Bytes>, TraceFault> record(const Selection &selection);
  // Record one availability change or invalidation.
  Result<std::vector<wire::Bytes>, TraceFault> record(const AvailabilityChange &change,
                                                      ChannelId channel);
  // Record one committed immutable generation.
  // `availability_only` marks a generation that changed availability at an unchanged
  // cut (withdrawal or restoration), which is recorded with reason AVAILABILITY_CHANGE
  // instead of COMPLETE_EVENT_COMMIT so the journal never claims an event it lacks.
  Result<std::vector<wire::Bytes>, TraceFault> record(const MarketGeneration &generation,
                                                      bool availability_only = false);
  // Record one recovery request.
  Result<std::vector<wire::Bytes>, TraceFault> record(const RecoveryRequest &request);
  // Record one complete received ALRC frame (an ALRC_FRAME input).
  Result<std::vector<wire::Bytes>, TraceFault> record(const RecoveryFrameInput &input);
  // Record one recovery transport outcome (a RECOVERY_TRANSPORT input).
  Result<std::vector<wire::Bytes>, TraceFault> record(const RecoveryTransportInput &input);
  // Record what became of one recovery attempt or candidate (a RECOVERY_RESULT outcome).
  Result<std::vector<wire::Bytes>, TraceFault> record(const RecoveryResult &result);
  // Record one auxiliary processing rebase (an AUX_REBASE outcome).
  Result<std::vector<wire::Bytes>, TraceFault> record(const AuxiliaryRebase &rebase);
  // Record every effect of one owner-runtime output in the fixed journal order:
  // selections, invalidations, event commits, availability-only generations, auxiliary
  // rebases, started attempts (the recovery requests that carry identities), then
  // recovery results. The live runner, replay and the tests all record through this one
  // function, so the order cannot drift between them. Returns every physical record, or
  // the first refusal.
  Result<std::vector<wire::Bytes>, TraceFault> record_effects(const RuntimeOutput &output,
                                                              ChannelId owner);
  // Also append every emitted logical record's type and payload to `sink`, which replay
  // uses to compare its regenerated record sequence with the recorded one. Passing
  // nullptr stops capturing.
  void capture(std::vector<LogicalRecord> *sink) noexcept { capture_ = sink; }
  // Record the seal, which is the file's final outcome row.
  Result<std::vector<wire::Bytes>, TraceFault> record_seal(contracts::Completeness packets,
                                                           contracts::Completeness traces,
                                                           bool success, const std::string &reason);

  // Return the current input ordinal, which is the ordinal an assertion refers to.
  std::uint64_t input_ordinal() const noexcept { return input_ordinal_; }
  // Return how many logical records this adapter has written, which is the highest
  // owner sequence it allocated. A fragmented record is several physical records under
  // one logical owner sequence, so this is not a count of physical records.
  std::uint64_t written_records() const noexcept { return owner_sequence_; }

  // Read one complete version-two journal file back as a replay program.
  //
  // Datagrams, timers, ingress faults and run barriers are returned as replay inputs in
  // their recorded admission order. A recorded ALRC frame or transport event is an
  // original input too, but it is delivered to the recovery coordinator rather than to
  // the reducers, so it is not part of this reducer input order. Timer firings are
  // recorded inputs, so no timeout is driven from replay wall-clock speed, and no
  // network send is performed.
  static Result<ReplayProgram, TraceFault> read(std::span<const std::uint8_t> bytes);

private:
  // Only `create` constructs a validated adapter.
  ReceiverTraceAdapter() = default;
  // Build and frame one logical record, allocating its owner sequence and identity.
  Result<std::vector<wire::Bytes>, TraceFault> emit(wire::ReceiverRecordType type,
                                                    const std::string &payload);

  ReceiverJournalIdentity identity_{};
  // The core admission time of the most recently recorded input. Every outcome's
  // `emitted_at` is this stamp, so outcomes are a deterministic function of the inputs
  // and a replay regenerates them byte for byte rather than with new host times.
  contracts::ClockStamp last_applied_{};
  std::vector<LogicalRecord> *capture_ = nullptr;
  std::uint64_t input_ordinal_ = 0, owner_sequence_ = 0;
};

// Where journal bytes go: a file in the runner, a controllable fake in tests.
//
// Each operation reports whether it succeeded. `close` must report a failed final flush:
// a buffered write that never reached the device is lost evidence, not success.
class JournalOutput {
public:
  virtual ~JournalOutput() = default;
  // Append bytes; false means they may not have been recorded.
  virtual bool write(const std::uint8_t *data, std::size_t size) = 0;
  // Push buffered bytes to the device; false means some may be lost.
  virtual bool flush() = 0;
  // Release the destination after a final flush; false if either failed.
  virtual bool close() = 0;
};

// Open `path` for a new journal, truncating it; nullptr if it cannot be opened.
std::unique_ptr<JournalOutput> open_journal_file(const std::string &path);

// Appends every physical journal record and tracks whether the journal is whole.
//
// Trace or journal failure marks the evidence incomplete; no record is silently sampled
// away. A refused record, a failed write, a failed flush and a failed close are all the
// same fact: the journal is not whole, so traces cannot be COMPLETE and the run cannot
// succeed. The caller follows the stop latch when `failed()` becomes true mid-run.
class JournalSink {
public:
  // An inactive sink: no journal was requested.
  JournalSink() = default;
  // An active sink over `output`, which receives `header` first. A null `output` means
  // a journal was requested and could not be opened: inactive and failed.
  JournalSink(std::unique_ptr<JournalOutput> output, const wire::Bytes &header);
  // Return whether a journal is being written at all.
  bool active() const noexcept { return output_ != nullptr; }
  // Return whether any part of the journal failed.
  bool failed() const noexcept { return failed_; }
  // Return how many physical records were accepted by the output.
  std::uint64_t records() const noexcept { return records_; }
  // Append one physical record's bytes.
  void write(const wire::Bytes &bytes);
  // Append every physical record of one logical record, or record the adapter's refusal.
  void append(Result<std::vector<wire::Bytes>, TraceFault> produced);
  // Flush and close exactly once. Returns false, and marks the sink failed, if either
  // fails; later writes are refused.
  bool finish();

private:
  std::unique_ptr<JournalOutput> output_;
  bool failed_ = false, finished_ = false;
  std::uint64_t records_ = 0;
};

// Write the seal and finish the journal, then return the verdict actually achieved.
//
// `provisional` is `decide_seal`'s verdict before finalization; it is what the seal
// record states. If the seal write, the flush or the close then fails, the journal is
// not whole: the returned verdict has INCOMPLETE traces and no success (reason
// JOURNAL_FINALIZATION_FAILED unless an earlier failure already names the cause), and
// that verdict, not the provisional one, must be reported and decide the exit status.
// Without an active journal `provisional` is returned unchanged.
SealVerdict seal_journal(JournalSink &sink, ReceiverTraceAdapter *adapter,
                         const SealVerdict &provisional);

} // namespace atlas::market_data
