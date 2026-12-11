// One owning native group's core-side runtime: timer schedule and recovery orchestration.
//
// Purpose and responsibilities
//   Implement `OwnerRuntime`. The file follows an input from arrival to effect: each
//   entry point calls the reducer or coordinator, `absorb` folds the reducer's output in
//   (scheduling timers, staging auxiliary loops, discarding abandoned loops, and
//   starting recovery when signalled), and the recovery helpers carry an attempt from
//   start through installation, failure, backoff or exhaustion.
//
// Role in the architecture
//   Shared by the live runner, the journal replay and the integration tests. Because it
//   reads no clock and performs no I/O, a replay that feeds the recorded inputs in their
//   recorded order reproduces exactly the same attempts, timers, installations and
//   outcomes as the live run, with the sends simply not performed.
//
// Ownership and assumptions
//   * The schedule is keyed by timer identity. Arming an identity twice replaces the
//     first; cancelling an unknown identity is a no-op. A firing is removed when it is
//     applied, whether or not the reducer considered it current.
//   * Recovery deadlines use checked arithmetic. A backoff that would overflow the clock
//     exhausts the episode explicitly rather than firing in the past.
//   * Phase transitions: idle -> awaiting (attempt started) -> idle (installed) or
//     backoff (failed with retries left) or exhausted (third failure). backoff -> idle
//     when its timer fires, then a new attempt starts if recovery is still needed.
//     exhausted is terminal until an explicit restart; STOP is terminal for the run.
#include <algorithm>
#include <atlas/market_data/owner_runtime.hpp>

namespace atlas::market_data {
namespace {

// Add a duration to a stamp with the same checked rules the reducer uses.
std::optional<contracts::ClockStamp> after(const contracts::ClockStamp &from,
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

// Return whether a coordinator refusal ends the in-flight attempt.
//
// A stale reply (another attempt, request or incarnation) is only an observation. Every
// other refusal of a reply that did name the current attempt — framing, a conflicting
// chunk, a hash mismatch, an invalid aggregate, a scope mismatch, a timeout, an explicit
// reject or an unavailable mode — abandons the attempt, as §8.3 requires.
bool ends_attempt(RecoveryError error) noexcept { return error != RecoveryError::stale_reply; }

} // namespace

// Return the journal spelling of one transport event.
const char *transport_event_name(TransportEvent event) noexcept {
  switch (event) {
  case TransportEvent::connected:
    return "CONNECTED";
  case TransportEvent::send_complete:
    return "SEND_COMPLETE";
  case TransportEvent::send_failed:
    return "SEND_FAILED";
  case TransportEvent::read_failed:
    return "READ_FAILED";
  case TransportEvent::closed:
    return "CLOSED";
  }
  return "TRANSPORT_UNKNOWN";
}

// Return the journal spelling of one result kind.
const char *recovery_result_name(RecoveryResultKind kind) noexcept {
  switch (kind) {
  case RecoveryResultKind::ok:
    return "OK";
  case RecoveryResultKind::rejected:
    return "REJECTED";
  case RecoveryResultKind::failed:
    return "FAILED";
  case RecoveryResultKind::canceled:
    return "CANCELED";
  }
  return "RESULT_UNKNOWN";
}

// Assemble one owner's runtime from already validated components.
OwnerRuntime::OwnerRuntime(std::unique_ptr<BookStore> store,
                           std::unique_ptr<ReceiverReducer> reducer,
                           std::unique_ptr<RecoveryCoordinator> coordinator,
                           std::uint64_t id_prefix)
    : store_(std::move(store)), reducer_(std::move(reducer)), coordinator_(std::move(coordinator)),
      id_prefix_(id_prefix) {
  // The coordinator is bound to exactly one owning incremental channel, which is the
  // owner identity every recovery request, timer and result carries.
  incremental_ = coordinator_->owner();
}

// Generate one timer identity from this runtime's prefix.
std::optional<TraceId> OwnerRuntime::next_timer() {
  if (id_counter_ == UINT64_MAX)
    return std::nullopt;
  ++id_counter_;
  auto id = TraceId::generated(id_prefix_, id_counter_);
  if (!id)
    return std::nullopt;
  return id.value();
}

// Arm or cancel one timer in the schedule.
void OwnerRuntime::schedule(const TimerCommand &command) {
  if (!command.arm) {
    armed_.erase(command.timer.bytes());
    return;
  }
  // Arm order is a monotone counter so two timers with the same deadline always fire in
  // the order they were armed, in the live run and in replay alike.
  armed_[command.timer.bytes()] = Armed{command, ++arm_counter_};
}

// Return the earliest armed deadline.
std::optional<contracts::ClockStamp> OwnerRuntime::next_deadline() const {
  std::optional<contracts::ClockStamp> earliest;
  for (const auto &[key, armed] : armed_) {
    (void)key;
    if (!earliest || armed.command.deadline.value_ns < earliest->value_ns)
      earliest = armed.command.deadline;
  }
  return earliest;
}

// Return every armed timer due at `now`, in (deadline, arm order).
std::vector<TimerFired> OwnerRuntime::due(const contracts::ClockStamp &now) const {
  std::vector<const Armed *> expired;
  for (const auto &[key, armed] : armed_) {
    (void)key;
    if (armed.command.deadline.value_ns <= now.value_ns)
      expired.push_back(&armed);
  }
  std::sort(expired.begin(), expired.end(), [](const Armed *a, const Armed *b) {
    if (a->command.deadline.value_ns != b->command.deadline.value_ns)
      return a->command.deadline.value_ns < b->command.deadline.value_ns;
    return a->order < b->order;
  });
  std::vector<TimerFired> fired;
  for (const auto *armed : expired) {
    TimerFired firing;
    firing.timer = armed->command.timer;
    firing.kind = armed->command.kind;
    firing.channel = armed->command.channel;
    firing.epoch = armed->command.epoch;
    firing.processing_generation = armed->command.processing_generation;
    firing.scheduled = armed->command.deadline;
    // The firing time is the core's own observation time, in the deadline's clock
    // domain; it is never earlier than the deadline because only expired timers are due.
    firing.fired = armed->command.deadline;
    firing.fired.value_ns = now.value_ns;
    firing.attempt = armed->command.attempt;
    fired.push_back(firing);
  }
  return fired;
}

// Merge one reducer output into `out` and act on what it asks for.
void OwnerRuntime::absorb(ReducerOutput produced, const contracts::ClockStamp &now,
                          RuntimeOutput &out) {
  for (const auto &timer : produced.timers)
    schedule(timer);
  // Abandoned auxiliary loops are discarded before any newly drained message is staged,
  // so a suffix of the abandoned loop can never be combined with the next loop.
  for (const auto &rebase : produced.rebases) {
    const auto *cursors = reducer_->cursors(rebase.channel);
    if (cursors && cursors->feed == contracts::FeedKind::definition)
      coordinator_->abandon_definition_loop();
    else if (cursors && cursors->feed == contracts::FeedKind::snapshot)
      coordinator_->abandon_snapshot_loop();
  }
  const bool signalled = !produced.requests.empty();
  const auto reason = signalled ? produced.requests.front().reason : std::string("RECOVERY");
  const auto auxiliary = std::move(produced.auxiliary);
  produced.auxiliary.clear();
  auto &merged = out.reducer;
  for (auto &value : produced.selections)
    merged.selections.push_back(std::move(value));
  for (auto &value : produced.invalidations)
    merged.invalidations.push_back(std::move(value));
  for (auto &value : produced.commits)
    merged.commits.push_back(std::move(value));
  for (auto &value : produced.availability_generations)
    merged.availability_generations.push_back(std::move(value));
  for (auto &value : produced.trades)
    merged.trades.push_back(std::move(value));
  for (auto &value : produced.requests)
    merged.requests.push_back(std::move(value));
  for (auto &value : produced.timers)
    merged.timers.push_back(std::move(value));
  for (auto &value : produced.faults)
    merged.faults.push_back(std::move(value));
  for (auto &value : produced.definitions)
    merged.definitions.push_back(std::move(value));
  for (auto &value : produced.rebases)
    merged.rebases.push_back(std::move(value));
  for (const auto &message : auxiliary) {
    merged.auxiliary.push_back(message);
    stage_auxiliary(message, now, out);
  }
  if (signalled)
    maybe_start(now, reason, out);
}

// Offer one auxiliary message to loop staging.
//
// A definition loop publishes its verified definitions only when it is provably
// complete; that completion is what refreshes definition freshness. A snapshot loop
// becomes a native SBE candidate only with an exact complete-event anchor, which this
// runner derives from uninterrupted processing (the committed cut at the snapshot's
// LastMsgSeqNumProcessed). An unanchored loop stays nonactionable and ALRC is used.
// After the episode is exhausted an anchored loop still refreshes freshness and records
// tail evidence, but its candidate is not offered for installation (§8.5).
void OwnerRuntime::stage_auxiliary(const AuxiliaryMessage &message,
                                   const contracts::ClockStamp &now, RuntimeOutput &out) {
  if (message.feed == contracts::FeedKind::definition) {
    const auto *definition = std::get_if<NativeDefinition>(&message.body);
    if (!definition)
      return;
    auto offered =
        coordinator_->offer_definition(*definition, message.key, message.delivery_sequence);
    if (!offered) {
      ++out.coordinator_faults;
      // A material conflict about an identified instrument is not loop churn: that
      // instrument becomes unavailable now and stays quarantined (§5), whether or not
      // it was verified and published before.
      if (offered.error().error == RecoveryError::definition_conflict &&
          offered.error().instrument) {
        ReducerOutput quarantined;
        reducer_->quarantine_definition(*offered.error().instrument, "DEFINITION_CONFLICT", now,
                                        quarantined);
        absorb(std::move(quarantined), now, out);
      }
      // Any other discarded candidate is not a fault of the run: a later complete loop
      // can replace it. It is counted so the evidence shows the churn.
      return;
    }
    if (offered.value().empty())
      return;
    for (const auto &verified : offered.value()) {
      if (reducer_->record_definition(verified)) {
        out.reducer.definitions.push_back(verified);
        continue;
      }
      // Changed economics under the same identity and version: the reducer has marked
      // the instrument quarantined; its published row is withdrawn here.
      ++out.coordinator_faults;
      ReducerOutput quarantined;
      reducer_->quarantine_definition(verified.instrument, "DEFINITION_CONFLICT", now, quarantined);
      absorb(std::move(quarantined), now, out);
    }
    ReducerOutput refreshed;
    reducer_->loop_completed(message.channel, now, refreshed);
    absorb(std::move(refreshed), now, out);
    return;
  }
  if (message.feed != contracts::FeedKind::snapshot)
    return;
  const auto *refresh = std::get_if<NativeSnapshotRefresh>(&message.body);
  if (!refresh)
    return;
  std::optional<RecoveryCoordinator::IncrementalAnchor> anchor;
  const auto committed = reducer_->committed_cut();
  if (committed && committed->packet.value() == refresh->last_msg_seq_num_processed)
    anchor = RecoveryCoordinator::IncrementalAnchor{
        committed->event_ordinal, committed->message_ordinal, committed->message_ordinal + 1};
  auto offered =
      coordinator_->offer_snapshot(*refresh, message.key, message.delivery_sequence, anchor);
  if (!offered) {
    // An UNANCHORED complete loop still proves the snapshot stream is alive, but only a
    // loop that completed is fresh; other refusals discard a partial loop.
    if (offered.error().error == RecoveryError::unanchored) {
      // The completed loop's advertised position is checked before freshness is
      // refreshed: a loop beyond the contiguous incremental cursor proves possible
      // tail loss (§8.3), so the refresh cannot restore availability over it.
      ReducerOutput refreshed;
      reducer_->auxiliary_cut_evidence(refresh->last_msg_seq_num_processed, now, refreshed);
      reducer_->loop_completed(message.channel, now, refreshed);
      absorb(std::move(refreshed), now, out);
    } else
      ++out.coordinator_faults;
    return;
  }
  if (!offered.value())
    return;
  ReducerOutput refreshed;
  reducer_->auxiliary_cut_evidence(refresh->last_msg_seq_num_processed, now, refreshed);
  reducer_->loop_completed(message.channel, now, refreshed);
  absorb(std::move(refreshed), now, out);
  // The loop's evidence and freshness are taken above in every phase. Its candidate is
  // offered only while an episode is open: between retries an anchored loop may still
  // win (§8.1), but an exhausted episode is FAILED until an explicit operator/core
  // restart (§8.5), so it is not attempted at all and no RECOVERY_RESULT is reported.
  if (phase_ != Phase::exhausted && reducer_->needs_recovery() && !reducer_->integrity_failed()) {
    auto candidate = *offered.value();
    // The SBE candidate freezes the loss generation current when its loop completed.
    candidate.loss_generation = reducer_->loss_generation();
    install(std::move(candidate), now, out);
  }
}

// Start an attempt if recovery is needed and nothing is in flight or backing off.
void OwnerRuntime::maybe_start(const contracts::ClockStamp &now, const std::string &reason,
                               RuntimeOutput &out) {
  if (stopped_ || phase_ != Phase::idle || !reducer_->needs_recovery() ||
      reducer_->integrity_failed())
    return;
  auto begun =
      coordinator_->begin_attempt(reducer_->loss_generation(), reducer_->committed_cut(), now);
  if (!begun) {
    if (begun.error().error == RecoveryError::attempts_exhausted) {
      phase_ = Phase::exhausted;
      ReducerOutput failed;
      reducer_->fail_recovery("RECOVERY_EXHAUSTED", now, failed);
      absorb(std::move(failed), now, out);
    } else
      ++out.coordinator_faults;
    return;
  }
  const auto &attempt = begun.value();
  attempt_ = attempt.attempt;
  request_ = attempt.request;
  phase_ = Phase::awaiting;
  RecoveryRequest started;
  started.attempt = attempt.attempt;
  started.request = attempt.request;
  started.channel = incremental_;
  started.epoch = reducer_->cursors(incremental_)->epoch;
  if (const auto *scope = coordinator_->scope_of())
    started.scope = *scope;
  started.after_cut = reducer_->committed_cut();
  started.loss_generation = reducer_->loss_generation();
  started.reason = reason;
  out.attempts.push_back(started);
  out.sends.push_back({attempt.attempt, attempt.request, incremental_, attempt.frame});
  // The attempt's fixed total deadline, computed by the coordinator from the same
  // admission time, becomes an ordinary scheduled timer.
  if (auto timer = next_timer()) {
    attempt_timer_ = *timer;
    schedule({*timer, TimerKind::recovery_attempt, true, incremental_, started.epoch,
              reducer_->processing_generation(), attempt.deadline, attempt.attempt});
  }
}

// Install one validated candidate and report the result.
bool OwnerRuntime::install(BaselineCandidate candidate, const contracts::ClockStamp &now,
                           RuntimeOutput &out) {
  RecoveryResult result;
  result.channel = incremental_;
  result.emitted_at = now;
  // An ALRC candidate belongs to the in-flight attempt and reports its identities. An
  // SBE candidate has no request on the wire, so its request identity is generated
  // here, never an invented zero. Its attempt identity is the coordinator's: while an
  // ALRC attempt is in flight that is the in-flight attempt's identity (recovery.cpp
  // `build_sbe_candidate`), so an SBE result can share its attempt with the ALRC
  // attempt it cancels, and only the request identities differ. That ALRC attempt still
  // reports its own CANCELED result under its own request.
  const bool alrc = candidate.source == SnapshotSource::alrc && attempt_ && request_;
  result.attempt = alrc ? *attempt_ : candidate.attempt;
  // With no ALRC attempt in flight (between retries) the SBE candidate has no attempt
  // identity, and a zero one cannot be journaled, so the runtime generates one here
  // from its own deterministic counter (T9f).
  if (!alrc && !result.attempt.valid() && id_counter_ != UINT64_MAX) {
    auto generated = contracts::AttemptId::generated(id_prefix_, ++id_counter_);
    if (generated)
      result.attempt = generated.value();
  }
  if (alrc)
    result.request = *request_;
  else if (id_counter_ != UINT64_MAX) {
    auto generated = CommandId::generated(id_prefix_, ++id_counter_);
    if (generated)
      result.request = generated.value();
  }
  ReducerOutput produced;
  auto installed = reducer_->install(candidate, now, produced);
  result.processing_generation = reducer_->processing_generation();
  if (!installed) {
    const auto reason =
        std::string(receiver_error_name(installed.error().error)) + ":" + installed.error().field;
    if (candidate.source == SnapshotSource::alrc && phase_ == Phase::awaiting) {
      // A refused ALRC installation ends its attempt; the one result names why.
      fail_attempt(RecoveryResultKind::rejected, reason, now, out);
      return false;
    }
    result.result = RecoveryResultKind::rejected;
    result.reason = reason;
    out.results.push_back(result);
    return false;
  }
  const auto &outcome = installed.value();
  // One winner per core turn: an SBE installation cancels the in-flight ALRC attempt
  // (its result is CANCELED with its own identities) before the winner is reported.
  if (!alrc && phase_ == Phase::awaiting)
    cancel_attempt("SBE_CANDIDATE_INSTALLED", now, out);
  result.result = RecoveryResultKind::ok;
  result.reason = "INSTALLED";
  result.source = candidate.source;
  result.snapshot = candidate.snapshot;
  result.snapshot_sha256 = candidate.snapshot_sha256;
  result.snapshot_cut = candidate.cut;
  result.cut_packet_message_count = candidate.cut_packet_message_count;
  result.final_cut = outcome.final_cut;
  result.lineage_epoch = outcome.generation->lineage_epoch;
  result.core_sequence = outcome.generation->core_sequence.value();
  result.state_sha256 = outcome.generation->state_digest;
  out.results.push_back(result);
  // A successful installation resets the episode; an in-flight ALRC attempt that lost
  // to an SBE candidate is cancelled, its deadline timer with it.
  if (attempt_timer_)
    schedule({*attempt_timer_,
              TimerKind::recovery_attempt,
              false,
              incremental_,
              std::nullopt,
              0,
              {},
              attempt_});
  attempt_timer_.reset();
  // An installation during the backoff ends the episode too, so its pending retry is
  // withdrawn instead of being left armed as a stale firing (T9g).
  if (backoff_timer_)
    armed_.erase(backoff_timer_->bytes());
  backoff_timer_.reset();
  backoff_attempt_.reset();
  coordinator_->installed();
  attempt_.reset();
  request_.reset();
  phase_ = Phase::idle;
  absorb(std::move(produced), now, out);
  return true;
}

// End the current attempt as failed, then arm the backoff or exhaust the episode.
void OwnerRuntime::fail_attempt(RecoveryResultKind kind, const std::string &reason,
                                const contracts::ClockStamp &now, RuntimeOutput &out) {
  if (phase_ != Phase::awaiting)
    return;
  RecoveryResult result;
  result.attempt = *attempt_;
  result.request = *request_;
  result.channel = incremental_;
  result.processing_generation = reducer_->processing_generation();
  result.result = kind;
  result.reason = reason;
  result.emitted_at = now;
  out.results.push_back(result);
  if (attempt_timer_)
    schedule({*attempt_timer_,
              TimerKind::recovery_attempt,
              false,
              incremental_,
              std::nullopt,
              0,
              {},
              attempt_});
  attempt_timer_.reset();
  const auto failed_attempt = *attempt_;
  attempt_.reset();
  request_.reset();
  // The coordinator owns the retry policy: it returns the delay for the next attempt,
  // or nothing once the configured number of attempts has failed.
  const auto delay = coordinator_->expire_attempt();
  const auto deadline = delay ? after(now, *delay) : std::nullopt;
  if (!deadline) {
    // Exhausted (or a backoff that cannot be represented): FAILED, diagnostics kept,
    // and no automatic reconnect loop. An explicit restart is required.
    phase_ = Phase::exhausted;
    ReducerOutput failed;
    reducer_->fail_recovery(delay ? "RECOVERY_BACKOFF_OVERFLOW" : "RECOVERY_EXHAUSTED", now,
                            failed);
    absorb(std::move(failed), now, out);
    return;
  }
  phase_ = Phase::backoff;
  backoff_attempt_ = failed_attempt;
  if (auto timer = next_timer()) {
    backoff_timer_ = *timer;
    schedule({*timer, TimerKind::retry_backoff, true, incremental_,
              reducer_->cursors(incremental_)->epoch, reducer_->processing_generation(), *deadline,
              failed_attempt});
  }
}

// Cancel the in-flight attempt because another candidate won or the run stopped.
void OwnerRuntime::cancel_attempt(const std::string &reason, const contracts::ClockStamp &now,
                                  RuntimeOutput &out) {
  if (phase_ == Phase::awaiting && attempt_ && request_) {
    RecoveryResult result;
    result.attempt = *attempt_;
    result.request = *request_;
    result.channel = incremental_;
    result.processing_generation = reducer_->processing_generation();
    result.result = RecoveryResultKind::canceled;
    result.reason = reason;
    result.emitted_at = now;
    out.results.push_back(result);
  }
  attempt_.reset();
  request_.reset();
  // The cancelled attempt's deadline and any pending backoff leave the schedule too, so
  // nothing belonging to it can fire later.
  if (attempt_timer_)
    armed_.erase(attempt_timer_->bytes());
  if (backoff_timer_)
    armed_.erase(backoff_timer_->bytes());
  attempt_timer_.reset();
  backoff_timer_.reset();
  backoff_attempt_.reset();
  if (phase_ == Phase::awaiting || phase_ == Phase::backoff)
    phase_ = Phase::idle;
}

// Apply one datagram.
RuntimeOutput OwnerRuntime::apply(const DatagramInput &input) {
  RuntimeOutput out;
  absorb(reducer_->apply(input), input.applied_at, out);
  return out;
}

// Apply one timer firing.
RuntimeOutput OwnerRuntime::apply(const TimerFired &input) {
  RuntimeOutput out;
  // The firing leaves the schedule whether or not it turns out to be current: a stale
  // timer is recorded with no effect, never re-fired.
  armed_.erase(input.timer.bytes());
  if (input.fired.value_ns < input.scheduled.value_ns) {
    // Early firings are the reducer's to reject, with its own fault.
    absorb(reducer_->apply(input), input.fired, out);
    return out;
  }
  switch (input.kind) {
  case TimerKind::recovery_attempt:
    if (phase_ == Phase::awaiting && attempt_timer_ && *attempt_timer_ == input.timer) {
      attempt_timer_.reset();
      fail_attempt(RecoveryResultKind::failed, "ATTEMPT_TIMEOUT", input.fired, out);
    }
    return out;
  case TimerKind::retry_backoff:
    if (phase_ == Phase::backoff && backoff_timer_ && *backoff_timer_ == input.timer) {
      backoff_timer_.reset();
      backoff_attempt_.reset();
      phase_ = Phase::idle;
      maybe_start(input.fired, "RETRY", out);
    }
    return out;
  default:
    absorb(reducer_->apply(input), input.fired, out);
    return out;
  }
}

// Apply one ingress-loss latch publication.
RuntimeOutput OwnerRuntime::apply(const IngressFault &input) {
  RuntimeOutput out;
  absorb(reducer_->apply(input), input.observed_at, out);
  return out;
}

// Apply one run barrier.
RuntimeOutput OwnerRuntime::apply(const RunBarrier &input) {
  RuntimeOutput out;
  if (!input.start) {
    // Shutdown cancels the in-flight attempt and every armed timer: nothing may fire
    // after STOP, and no partial event is completed by synthesis.
    cancel_attempt("RUN_BARRIER_STOP", input.applied_at, out);
    stopped_ = true;
    phase_ = Phase::exhausted;
  }
  absorb(reducer_->apply(input), input.applied_at, out);
  if (!input.start)
    armed_.clear();
  return out;
}

// Apply one complete received ALRC frame.
RuntimeOutput OwnerRuntime::apply(const RecoveryFrameInput &input) {
  RuntimeOutput out;
  // A frame from another attempt, request or owner is an observation only: it can never
  // mix into the current attempt.
  if (stopped_ || phase_ != Phase::awaiting || !attempt_ || !request_ ||
      input.attempt != *attempt_ || input.request != *request_ || input.channel != incremental_) {
    ++out.stale_observations;
    return out;
  }
  auto offered = coordinator_->offer_recovery_frame(input.bytes, input.applied_at);
  if (!offered) {
    if (ends_attempt(offered.error().error))
      fail_attempt(RecoveryResultKind::failed,
                   std::string(recovery_error_name(offered.error().error)), input.applied_at, out);
    else
      ++out.stale_observations;
    return out;
  }
  if (!offered.value())
    return out;
  install(*offered.value(), input.applied_at, out);
  return out;
}

// Apply one recovery transport outcome.
RuntimeOutput OwnerRuntime::apply(const RecoveryTransportInput &input) {
  RuntimeOutput out;
  if (stopped_ || phase_ != Phase::awaiting || !attempt_ || !request_ ||
      input.attempt != *attempt_ || input.request != *request_) {
    ++out.stale_observations;
    return out;
  }
  switch (input.event) {
  case TransportEvent::connected:
  case TransportEvent::send_complete:
    // Progress never extends the fixed attempt deadline.
    break;
  case TransportEvent::send_failed:
    // A partial send is not a successful submission.
    fail_attempt(RecoveryResultKind::failed, "SEND_FAILED", input.observed_at, out);
    break;
  case TransportEvent::read_failed:
    fail_attempt(RecoveryResultKind::failed, "READ_FAILED", input.observed_at, out);
    break;
  case TransportEvent::closed:
    // An EOF before a complete installable reply is a failed attempt; arrival order is
    // not completeness, so a close after partial chunks is no better than none.
    fail_attempt(RecoveryResultKind::failed, "CLOSED_BEFORE_COMPLETE", input.observed_at, out);
    break;
  }
  return out;
}

} // namespace atlas::market_data
