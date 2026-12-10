// `atlas-md-receiver`: the market-data receiver component runner.
//
// Purpose and responsibilities
//   Drive the receiver as a standalone component: admit a companion binding, build the
//   immutable reference resolver, the book store, the receiver reducer and the recovery
//   coordinator, own the core turn loop beside the market I/O reactor, and seal with
//   honest evidence. It exposes the immutable output and the evidence; it submits no
//   child order, serves no HTTP API and claims no full-engine readiness.
//
// Role in the architecture
//   This is the "small component runner and fake core" the receiver must be usable by
//   before the full engine exists. The core owner loop here is the same loop the engine
//   core will supply: it dequeues one input into its total application order, drains a
//   bounded batch per turn, checks the stop and ingress-loss latches before publishing,
//   and yields to control and timer scheduling.
//
// Ownership and assumptions
//   * The runner always reports full engine trading unavailable. Receiver component
//     readiness is reported separately, and only from facts it actually has.
//   * Every status line is a stable code. The runner never promotes a capability, and
//     it distinguishes admitted/living from receiver ready from engine trading ready.
//   * Shutdown stops new admission first, then seals. A drain deadline produces a
//     failed and incomplete result rather than a successful seal.
//   * Each selected owner is one `OwnerRuntime` (store, reducer, recovery coordinator
//     and timer schedule). The runner only supplies clocks, sockets and the journal:
//     every datagram, ALRC frame, recovery transport outcome, ingress fault, barrier and
//     expired timer is journaled first and then applied to the runtime; sends the
//     runtime asks for are performed here and never in replay.
//   * Replay drives fresh runtimes from the journal alone and requires the regenerated
//     logical record sequence to equal the recorded one exactly up to the seal.
//   * Completeness is decided by `decide_seal`: packet completeness is UNKNOWN unless a
//     known loss makes it INCOMPLETE (never COMPLETE from an application socket), and
//     trace completeness is COMPLETE only with a whole journal. A journal failure while
//     running follows the stop latch; the seal write, flush and close are checked by
//     `seal_journal`, and the verdict actually achieved (not the provisional one the
//     seal states) is reported and decides the exit status.
//   * The binary measures its own identity (SHA-256 of its image via /proc/self/exe)
//     and its build identity (SHA-256 of the compiled-in build descriptor); `--identity`
//     prints both. Admission and replay accept only a binding naming exactly these, so
//     the committed fixture identities are refused here and stay fixture-only evidence.
#include <atlas/market_data/config.hpp>
#include <atlas/market_data/io.hpp>
#include <atlas/market_data/owner_runtime.hpp>
#include <atlas/market_data/receiver.hpp>
#include <atlas/market_data/recovery.hpp>
#include <atlas/market_data/trace_adapter.hpp>
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <receiver_build_info.hpp>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace atlas;
using namespace atlas::market_data;
namespace c = atlas::contracts;

// Print one stable code/path/detail failure and return a script-visible status.
int failure(const char *code, const std::string &path, const std::string &detail) {
  std::cerr << code << ':' << path << ':' << detail << '\n';
  return 1;
}

// Render a JSON string. Quote and backslash are escaped, and so is every control
// character (as \u00XX), since I/O fault details carry operating-system error text.
std::string quote(std::string_view value) {
  std::string out = "\"";
  for (const char character : value) {
    if (character == '"' || character == '\\') {
      out += '\\';
      out += character;
    } else if (static_cast<unsigned char>(character) < 0x20) {
      static constexpr char kHex[] = "0123456789abcdef";
      out += "\\u00";
      out += kHex[(static_cast<unsigned char>(character) >> 4) & 0xF];
      out += kHex[static_cast<unsigned char>(character) & 0xF];
    } else {
      out += character;
    }
  }
  out += '"';
  return out;
}

// How many I/O fault rows the evidence line shows, the same bound as the engine host's
// `status` and `receiver_seal` (kExportedIoFaults).
constexpr std::size_t kEvidenceIoFaults = 16;

// The evidence line's receiver I/O fault fields, in the engine host's shape (leading
// comma included): `io_fault_count` (exact total), `io_fault_counts` (exact count per
// error name, every error but NONE present, NONE only if nonzero, summing to the total)
// and `io_faults` (the first kEvidenceIoFaults rows, `{error, detail, channel | null,
// loss_generation}`), so a DRAIN_INCOMPLETE's causes are visible in standalone runs too.
std::string io_fault_fields(const IoFaultSummary &faults) {
  std::string counts = "{";
  for (std::size_t index = 0; index < faults.counts.size(); ++index) {
    const auto error = static_cast<IoError>(index);
    if (error == IoError::none && faults.counts[index] == 0)
      continue;
    if (counts.size() > 1)
      counts += ',';
    counts += quote(io_error_name(error)) + ':' + std::to_string(faults.counts[index]);
  }
  counts += '}';
  std::string rows = "[";
  for (std::size_t index = 0; index < faults.first.size() && index < kEvidenceIoFaults; ++index) {
    const auto &fault = faults.first[index];
    if (rows.size() > 1)
      rows += ',';
    rows += "{\"error\":" + quote(io_error_name(fault.error)) +
            ",\"detail\":" + quote(fault.detail) + ",\"channel\":" +
            (fault.channel ? std::to_string(fault.channel->value()) : std::string("null")) +
            ",\"loss_generation\":" + std::to_string(fault.loss_generation) + '}';
  }
  rows += ']';
  return ",\"io_fault_count\":" + std::to_string(faults.total) + ",\"io_fault_counts\":" + counts +
         ",\"io_faults\":" + rows;
}

// Render the three readiness outcomes and the admitted resource envelope.
//
// The outcomes are named separately and never conflated: definition arrival, a private
// terminal report or a SnapshotComplete establishes none of them.
std::string readiness_json(const ReceiverAdmission &admission) {
  std::string reasons = "[";
  for (std::size_t i = 0; i < admission.readiness.unready_reasons.size(); ++i) {
    if (i != 0)
      reasons += ',';
    reasons += quote(admission.readiness.unready_reasons[i]);
  }
  reasons += ']';
  std::string out = "{";
  out += "\"receiver_admitted\":";
  out += admission.readiness.admitted ? "true" : "false";
  out += ",\"receiver_component_ready\":false";
  out += ",\"receiver_component_ready_possible\":";
  out += admission.readiness.component_ready_possible ? "true" : "false";
  // The component runner can never report full engine trading available: that outcome
  // is the core's conjunction of sessions, OMS, risk, ledger, publication fences,
  // correction recovery and explicit resume, implemented by their own owners.
  out += ",\"engine_trading_ready\":false";
  out += ",\"unready_reasons\":" + reasons;
  out += ",\"effective_hash\":" + quote(hash_hex(admission.binding.effective_hash));
  out += ",\"budget_bytes\":" + std::to_string(admission.budget.total);
  out += ",\"pool_ceiling_bytes\":" + std::to_string(admission.binding.limits.pool_bytes);
  out += ",\"publishable_generations\":" + std::to_string(admission.budget.publishable_generations);
  out += ",\"reader_leases\":" + std::to_string(admission.budget.reader_leases);
  out += '}';
  return out;
}

// Build the delivery flows of every selected owner.
//
// Selecting an incremental stream implies receiving its definition and snapshot
// streams, so all three are returned for each selected owner and all six sockets get
// bound.
std::vector<DeliveryFlow> selected_flows(const ReceiverAdmission &admission) {
  std::vector<DeliveryFlow> flows;
  for (const auto owner : admission.binding.selected_incremental_channels)
    for (const auto &stream : admission.streams) {
      if (stream.incremental_channel_id != owner)
        continue;
      DeliveryFlow flow;
      flow.channel = stream.channel_id;
      flow.epoch = stream.channel_epoch;
      flow.feed = stream.feed_kind;
      flow.incremental = stream.incremental_channel_id;
      flow.path_a = stream.path_a;
      flow.path_b = stream.path_b;
      flows.push_back(std::move(flow));
    }
  return flows;
}

// One owning native group's complete runtime stack.
//
// The store, reducer and coordinator live inside one `OwnerRuntime`, which is the same
// class the replay tool and the integration tests drive. The runner adds only clocks,
// sockets and the journal around it.
struct Owner {
  ChannelId incremental;
  std::unique_ptr<OwnerRuntime> runtime;
  // The owner's registered ALRC endpoint, for live sends. Never the source LAB recovery
  // port and never an auxiliary stream.
  std::optional<EndpointBinding> recovery_endpoint;
};

// Build the stack of one selected owner.
Result<Owner, std::string> build_owner(const ReceiverAdmission &admission, ChannelId incremental) {
  using Failure = Result<Owner, std::string>;
  const auto *allowlist = admission.resolver->allowlist(incremental);
  if (!allowlist)
    return Failure::failure("CHANNEL_SELECTION: owner has no admitted allowlist");
  const auto stream =
      std::find_if(admission.streams.begin(), admission.streams.end(), [&](const auto &candidate) {
        return candidate.channel_id == incremental &&
               candidate.feed_kind == c::FeedKind::incremental;
      });
  if (stream == admission.streams.end())
    return Failure::failure("CHANNEL_SELECTION: owner stream unresolved");

  BookStore::Settings settings;
  settings.run = admission.binding.run;
  settings.config = admission.binding.config_epoch;
  settings.config_hash = admission.binding.market_configuration_sha256;
  settings.catalog = admission.resolver->catalog_ref();
  settings.channel = incremental;
  settings.epoch = stream->channel_epoch;
  settings.generations = admission.budget.publishable_generations;
  settings.leases = admission.budget.reader_leases;
  std::vector<BookStore::InstrumentAdmission> instruments;
  for (const auto &instrument : *allowlist) {
    const auto *specification = admission.resolver->catalog().find(instrument);
    if (!specification)
      return Failure::failure("UNKNOWN_INSTRUMENT: allowlist entry absent from the catalog");
    instruments.push_back(
        {instrument, specification->definition_version, 10,
         admission.resolver->expected_implied_depth(instrument).value_or(std::uint16_t{0})});
  }
  auto store = BookStore::create(settings, instruments);
  if (!store)
    return Failure::failure(std::string("BOOK_STORE: ") + book_error_name(store.error().error));

  ReceiverReducer::OwnerStreams streams;
  streams.incremental = incremental;
  streams.epoch = stream->channel_epoch;
  for (const auto &candidate : admission.streams) {
    if (candidate.incremental_channel_id != incremental)
      continue;
    if (candidate.feed_kind == c::FeedKind::definition)
      streams.definition = candidate.channel_id;
    else if (candidate.feed_kind == c::FeedKind::snapshot)
      streams.snapshot = candidate.channel_id;
  }
  for (const auto &native : admission.source->configuration.v2->native)
    if (native.incremental == incremental) {
      streams.definition_interval_ns = native.definition_interval_ns;
      streams.snapshot_interval_ns = native.snapshot_interval_ns;
    }

  // The CORE producer's prefix generates every core-owned identity; the IO producer's
  // prefix is the reactor's. The reducer, the coordinator and the runtime's own timers
  // use three disjoint offsets of it so no two of them can mint the same identity.
  const auto core_prefix = admission.binding.producers.back().prefix;
  auto reducer =
      ReceiverReducer::create(admission.resolver, *store.value(), streams, admission.reducer_limits,
                              admission.binding.startup_policy, admission.binding.run, core_prefix);
  if (!reducer)
    return Failure::failure(std::string("RECEIVER: ") + receiver_error_name(reducer.error().error));

  const auto recovery =
      std::find_if(admission.binding.recoveries.begin(), admission.binding.recoveries.end(),
                   [&](const auto &row) { return row.channel == incremental; });
  if (recovery == admission.binding.recoveries.end())
    return Failure::failure("RECOVERY_MODE_MISMATCH: owner has no recovery binding");
  wire::NativeSnapshotContext context;
  context.run_id = admission.binding.run.bytes();
  context.config_hash = admission.binding.market_configuration_sha256.bytes;
  context.catalog_hash = admission.binding.catalog_sha256.bytes;
  context.run_manifest_sha256 = admission.binding.source_run_manifest.hash.bytes;
  context.shared_bundle_root = admission.binding.shared_bundle_root.bytes;
  context.native_layout_sha256 = admission.binding.native_layout_sha256.bytes;
  // Mode V2 requires its aggregate contract to be compiled in; a V1 binding runs the
  // legacy path and cannot install a full-scope aggregate until B1 is resolved.
  const bool aggregate_available = recovery->mode == c::NativeRecoveryMode::lab_alrc_native_cut_v2;
  auto coordinator = RecoveryCoordinator::create(
      admission.resolver, incremental, stream->channel_epoch, admission.binding.run, recovery->mode,
      aggregate_available, context, admission.recovery_limits, core_prefix + 1000);
  if (!coordinator)
    return Failure::failure(std::string("RECOVERY: ") +
                            recovery_error_name(coordinator.error().error));

  Owner owner;
  owner.incremental = incremental;
  owner.runtime =
      std::make_unique<OwnerRuntime>(std::move(store.value()), std::move(reducer.value()),
                                     std::move(coordinator.value()), core_prefix + 2000);
  for (const auto &channel : admission.source->configuration.channels)
    if (channel.id == incremental)
      owner.recovery_endpoint = channel.recovery;
  return owner;
}

// Return the core's own clock reading on its monotonic clock instance.
//
// Every core input is stamped with this when it is admitted, and timer deadlines are
// measured against it; the reactor's queue delay is kept separately, never folded in.
c::ClockStamp core_now() {
  c::ClockStamp stamp;
  stamp.clock_id = 3;
  stamp.epoch = ClockEpoch::make(1).value();
  stamp.domain = c::ClockDomain::local_monotonic;
  stamp.value_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch())
                       .count();
  return stamp;
}

// Re-express one reactor monotonic reading as a core-clock stamp. The reactor and the
// core read the same steady clock instance, so only the identity fields are attached.
c::ClockStamp reactor_stamp(std::int64_t value_ns) {
  auto stamp = core_now();
  stamp.value_ns = value_ns;
  return stamp;
}

// Convert one ingress descriptor plus its retained bytes into a reducer input.
DatagramInput to_input(const IngressDescriptor &descriptor, std::vector<std::uint8_t> payload) {
  DatagramInput input;
  // The reactor's generated identities are already canonical 16-byte values.
  input.observation = c::ObservationId::parse(id_hex(descriptor.observation)).value();
  input.raw_span = CommandId::parse(id_hex(descriptor.raw_span)).value();
  input.receive_ordinal = descriptor.receive_ordinal;
  input.channel = ChannelId(descriptor.channel);
  input.epoch = ChannelEpoch::make(descriptor.channel_epoch).value();
  input.path = descriptor.path == 1 ? c::ObservationPath::a : c::ObservationPath::b;
  input.socket_generation = descriptor.socket_generation;
  input.payload = std::move(payload);
  input.complete = descriptor.complete;
  input.ingress_loss_generation = descriptor.ingress_loss_generation;
  input.applied_at = core_now();
  return input;
}

// Render a four-byte IPv4 address in dotted-quad form; all zero means unknown.
std::string dotted(const std::array<std::uint8_t, 4> &address) {
  if (address == std::array<std::uint8_t, 4>{})
    return "127.0.0.1";
  return std::to_string(address[0]) + '.' + std::to_string(address[1]) + '.' +
         std::to_string(address[2]) + '.' + std::to_string(address[3]);
}

// Return the journal reason code for one reactor transport reason.
std::string transport_reason(std::uint8_t reason, TransportEvent event) {
  switch (reason) {
  case kTransportReasonConnectFailed:
    return "CONNECT_FAILED";
  case kTransportReasonWriteFailed:
    return "WRITE_FAILED";
  case kTransportReasonEof:
    return "PEER_CLOSED";
  case kTransportReasonReadError:
    return "READ_ERROR";
  case kTransportReasonFrameLength:
    return "FRAME_LENGTH_INVALID";
  case kTransportReasonAddress:
    return "ADDRESS_INVALID";
  case kTransportReasonDeadline:
    return "TRANSPORT_DEADLINE";
  case kTransportReasonShutdown:
    return "LOCAL_SHUTDOWN";
  default:
    return transport_event_name(event);
  }
}

// Accumulated runtime evidence this runner reports at seal.
struct RunEvidence {
  // `inputs` counts admitted datagrams: the ones an owner's reducer actually applied,
  // which is exactly the set the journal records as NATIVE_DATAGRAM. The two counters
  // below account for every other dequeued descriptor, so no observation disappears
  // between the reactor's received count and this one.
  std::uint64_t inputs = 0, commits = 0, invalidations = 0, trades = 0, faults = 0;
  std::uint64_t recovery_requests = 0, selections = 0, availability_generations = 0;
  std::uint64_t definition_loops = 0, verified_definitions = 0;
  std::uint64_t acknowledged_loss_generation = 0;
  // Recovery exchange accounting: frames and transport outcomes admitted, timers fired
  // and recovery results by kind.
  std::uint64_t recovery_frames = 0, transport_events = 0, timers_fired = 0, rebases = 0;
  std::uint64_t recoveries_ok = 0, recoveries_failed = 0, stale_observations = 0;
  // A descriptor whose channel belongs to no selected owner. It is released rather than
  // applied; the reactor's admission filter makes this rare, not impossible.
  std::uint64_t unowned_descriptors = 0;
  // A descriptor whose pool handle was stale or mismatched. The observation is lost and
  // the reactor has already recorded the fault.
  std::uint64_t unreadable_handles = 0;
  // Releases the pool refused outright (RELEASE_REFUSED faults), the same meaning as
  // the engine's `unreleased`. A contended release is deferred inside the reactor, not
  // counted here (see `releases_deferred` in the evidence line).
  std::uint64_t unreleased_handles = 0;
};

// `JournalSink` and its file output live in the trace adapter library, so the finalization
// failure paths are tested with a controllable output (see `seal_journal`).

// Record one runtime output's effects as deterministic outcome rows.
//
// Outcomes are assertions about the input just recorded; they allocate no new ordinal.
// The order is fixed by `ReceiverTraceAdapter::record_effects`, which replay and the
// tests use too. With no adapter nothing is recorded; with no journal (replay) the
// adapter's capture is the only destination.
void record_outputs(const RuntimeOutput &output, ChannelId owner, ReceiverTraceAdapter *adapter,
                    JournalSink *journal) {
  if (!adapter)
    return;
  auto produced = adapter->record_effects(output, owner);
  if (journal)
    journal->append(std::move(produced));
}

// Fold one runtime output into the evidence counters.
void count(const RuntimeOutput &output, RunEvidence &evidence) {
  evidence.selections += output.reducer.selections.size();
  evidence.invalidations += output.reducer.invalidations.size();
  evidence.commits += output.reducer.commits.size();
  evidence.availability_generations += output.reducer.availability_generations.size();
  evidence.trades += output.reducer.trades.size();
  evidence.faults += output.reducer.faults.size() + output.coordinator_faults;
  evidence.rebases += output.reducer.rebases.size();
  evidence.recovery_requests += output.attempts.size();
  evidence.stale_observations += output.stale_observations;
  if (!output.reducer.definitions.empty()) {
    ++evidence.definition_loops;
    evidence.verified_definitions += output.reducer.definitions.size();
  }
  for (const auto &result : output.results)
    if (result.result == RecoveryResultKind::ok)
      ++evidence.recoveries_ok;
    else
      ++evidence.recoveries_failed;
}

// Return whether `channel` is one of the streams `owner` owns.
bool owns(const ReceiverAdmission &admission, const Owner &owner, ChannelId channel) {
  for (const auto &stream : admission.streams)
    if (stream.channel_id == channel && stream.incremental_channel_id == owner.incremental)
      return true;
  return false;
}

// Return whether `owner` should apply `timer`. A channel-scoped firing belongs to the
// owner of that stream; a firing with no channel (drain) is run-wide.
bool owns(const ReceiverAdmission &admission, const Owner &owner, const TimerFired &timer) {
  return !timer.channel || owns(admission, owner, *timer.channel);
}

// Return whether any selected owner proved a receipt hole on any of its streams.
bool known_receipt_loss(const std::vector<Owner> &owners) {
  for (const auto &owner : owners)
    if (owner.runtime->reducer().known_receipt_loss())
      return true;
  return false;
}

// Run the core turn loop beside the reactor until the deadline or a stop.
//
// At every turn the stop and ingress-loss latches are inspected before anything is
// published or made available downstream; the loss latch is applied again right after
// an unreadable datagram is reported, as MarketFeed::turn does. At most the admitted
// batch of market descriptors is drained per turn, then the loop services the recovery
// lane and every expired timer, so a market backlog can never starve control or timer
// work. Every
// input — datagram, ALRC frame, transport outcome, timer firing, ingress fault — is
// journaled before it is applied, and only through `OwnerRuntime`.
RunEvidence run_core(std::vector<Owner> &owners, NativeReceiverIo &io,
                     const ReceiverAdmission &admission, std::int64_t deadline_ns,
                     ReceiverTraceAdapter *adapter, JournalSink *journal) {
  RunEvidence evidence;
  std::vector<std::uint8_t> payload;
  const auto now = [] { return core_now().value_ns; };
  // Perform the sends a runtime output asks for. Live runs send; replay never calls this.
  const auto send = [&](const RuntimeOutput &output, const Owner &owner) {
    for (const auto &request : output.sends)
      if (owner.recovery_endpoint)
        io.submit_recovery_request(owner.incremental, *owner.recovery_endpoint, request.attempt,
                                   request.request, request.frame);
  };
  // Return one popped handle, exactly as MarketFeed::release_handle does: a contended
  // release is deferred and retried by the reactor itself (every try_pop, then after
  // the reactor is joined), so only an outright refusal is counted here.
  const auto release = [&](const c::PoolHandle &handle) {
    if (!io.release(handle))
      ++evidence.unreleased_handles;
  };
  // Journal, apply and account one input for one owner.
  const auto settle = [&](const RuntimeOutput &output, const Owner &owner) {
    record_outputs(output, owner.incremental, adapter, journal);
    count(output, evidence);
    send(output, owner);
  };
  // Apply a newly advanced ingress-loss latch to every owner as one IngressFault, the
  // same as MarketFeed::apply_latch. Called at the top of every turn and immediately
  // after an unreadable datagram is reported.
  const auto apply_latch = [&] {
    const auto latch = io.latch();
    if (latch.generation <= evidence.acknowledged_loss_generation)
      return;
    IngressFault fault;
    fault.all_selected = latch.all_selected;
    fault.channel = latch.channel;
    // The losing socket's own epoch, never an assumed one: the reducer ignores a
    // STREAM fault from another epoch, so a guessed epoch would silently drop a real
    // loss on any channel not at that epoch.
    fault.epoch = latch.epoch;
    fault.loss_generation = latch.generation;
    fault.receive_ordinal = latch.receive_ordinal;
    fault.lost_observations = latch.lost_observations;
    fault.highest_header_observed = latch.highest_header_observed;
    fault.reason = latch.reason;
    // The reactor's own observation time is carried through rather than re-read here,
    // so the recorded time is when the loss was noticed, not when the core got round
    // to reading the latch.
    fault.observed_at = reactor_stamp(latch.observed_at_ns);
    // One latch publication is one run-wide input, recorded once before any reducer
    // sees it and then applied to every owner.
    if (adapter && journal)
      journal->append(adapter->record(fault));
    for (auto &owner : owners)
      settle(owner.runtime->apply(fault), owner);
    evidence.acknowledged_loss_generation = latch.generation;
  };
  // The run has two phases. While `admitting` is true the reactor is still accepting
  // datagrams and the loop runs to its deadline. After that the reactor is stopped and
  // the loop keeps consuming until both lanes are empty, bounded by the admitted drain
  // timeout. Without that second phase a backlog built up near the deadline could never
  // drain, because the core is the only thread that consumes it, and the run would seal
  // DRAIN_INCOMPLETE on a timing accident rather than on a real fault.
  bool admitting = true;
  auto drain_deadline = deadline_ns;
  while (true) {
    if (admitting && now() >= deadline_ns) {
      admitting = false;
      io.request_stop();
      drain_deadline = now() + static_cast<std::int64_t>(admission.binding.timers.drain_timeout_ns);
      continue;
    }
    if (!admitting && now() >= drain_deadline)
      // The drain budget is spent. Whatever is still queued is reported by the seal as
      // an incomplete drain rather than silently discarded.
      break;
    // The stop latch and the loss latch are both checked before any publication.
    if (io.stopping() && admitting)
      break;
    // Journal failure follows the stop latch (§3.3): evidence can no longer be whole, so
    // admission stops and the bounded drain begins; the seal then reports the loss.
    if (admitting && journal && journal->failed()) {
      admitting = false;
      io.request_stop();
      drain_deadline = now() + static_cast<std::int64_t>(admission.binding.timers.drain_timeout_ns);
      continue;
    }
    apply_latch();

    bool progressed = false;
    // Drain at most the admitted batch of market descriptors, then yield.
    for (std::uint32_t drained = 0; drained < admission.binding.limits.core_batch_descriptors;
         ++drained) {
      IngressDescriptor descriptor;
      if (!io.try_pop(descriptor))
        break;
      progressed = true;
      if (!io.read(descriptor.payload, payload)) {
        // `read` already retried contention within its bounds, so this observation is
        // genuinely lost to the core. It is reported as an ingress loss on its own stream
        // (INGRESS_HANDLE_UNREADABLE), its handle is released and the latch is applied
        // at once, before any later datagram of this batch, exactly as the engine's
        // MarketFeed::turn does: the loss is an IngressFault and never a silent
        // sequence gap.
        ++evidence.unreadable_handles;
        io.report_unreadable(descriptor);
        release(descriptor.payload);
        apply_latch();
        continue;
      }
      bool applied = false;
      for (auto &owner : owners) {
        if (!owns(admission, owner, ChannelId(descriptor.channel)))
          continue;
        const auto input = to_input(descriptor, payload);
        // The input is journaled before it is applied, so the recorded order is the
        // core's own admission order rather than a post hoc reconstruction.
        if (adapter && journal)
          journal->append(adapter->record(input));
        ++evidence.inputs;
        applied = true;
        settle(owner.runtime->apply(input), owner);
      }
      // A descriptor no owner claimed is counted, not silently dropped: the received
      // count and the admitted count must reconcile exactly.
      if (!applied)
        ++evidence.unowned_descriptors;
      // The core releases ownership only after its retained canonical and replay
      // references are safe, which for this runner is after the reducer has copied
      // what it needs out of the payload.
      release(descriptor.payload);
    }

    // Then service the recovery lane: complete ALRC frames and transport outcomes, in
    // exactly the order the reactor observed them.
    RecoveryFrameDescriptor frame;
    while (io.try_pop(frame)) {
      progressed = true;
      payload.clear();
      if (frame.length != 0 && !io.read(frame.payload, payload)) {
        // Bytes lost to the core are recorded as a HANDLE_UNREADABLE fault and counted as
        // dropped, so the seal cannot claim a clean capture. A lost ALRC frame is dropped
        // and its attempt fails closed on its own (a missing chunk is a CHUNK_CONFLICT); a
        // transport outcome is still delivered without a range, exactly as the engine's
        // MarketFeed does, so the attempt sees it now rather than at its deadline.
        io.report_unreadable(frame);
        release(frame.payload);
        ++evidence.unreadable_handles;
        payload.clear();
        // Clears length, so the handle is not released a second time below.
        if (!strip_unreadable_payload(frame))
          continue;
      }
      RecoveryConnection connection;
      connection.incarnation = frame.incarnation;
      connection.local_address = dotted(frame.local_ipv4);
      connection.local_port = frame.local_port;
      connection.peer_port = frame.peer_port;
      const auto attempt = c::AttemptId::parse(id_hex(frame.attempt));
      const auto request = CommandId::parse(id_hex(frame.request));
      const auto epoch = ChannelEpoch::make(frame.channel_epoch);
      for (auto &owner : owners) {
        if (owner.incremental.value() != frame.channel || !attempt || !request || !epoch)
          continue;
        if (frame.transport_event == 0) {
          RecoveryFrameInput input;
          input.attempt = attempt.value();
          input.request = request.value();
          input.channel = owner.incremental;
          input.epoch = epoch.value();
          input.connection = connection;
          input.stream_begin = frame.stream_begin;
          input.stream_end = frame.stream_end;
          input.bytes = payload;
          input.first_byte = reactor_stamp(frame.first_byte_ns);
          input.final_byte = reactor_stamp(frame.final_byte_ns);
          input.applied_at = core_now();
          if (adapter && journal)
            journal->append(adapter->record(input));
          ++evidence.recovery_frames;
          settle(owner.runtime->apply(input), owner);
        } else {
          RecoveryTransportInput input;
          input.attempt = attempt.value();
          input.request = request.value();
          input.channel = owner.incremental;
          input.epoch = epoch.value();
          input.connection = connection;
          input.event = static_cast<TransportEvent>(frame.transport_event);
          input.observed_at = reactor_stamp(frame.final_byte_ns);
          input.reason = transport_reason(frame.transport_reason, input.event);
          if (frame.has_span) {
            input.span = std::make_pair(frame.stream_begin, frame.stream_end);
            input.bytes = payload;
          }
          if (adapter && journal)
            journal->append(adapter->record(input));
          ++evidence.transport_events;
          settle(owner.runtime->apply(input), owner);
        }
      }
      if (frame.length != 0)
        release(frame.payload);
    }

    // Then every expired timer, owner by owner in (deadline, arm order). Each firing is
    // journaled as an ordered input before it is applied, so a silent feed still
    // expires and replay sees exactly the same firings at the same core times.
    const auto turn = core_now();
    for (auto &owner : owners)
      for (const auto &firing : owner.runtime->due(turn)) {
        progressed = true;
        if (adapter && journal)
          journal->append(adapter->record(firing));
        ++evidence.timers_fired;
        settle(owner.runtime->apply(firing), owner);
      }

    if (!progressed)
      // Yield rather than spin: a quiet market must not burn the core.
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    // During the drain phase the reactor adds nothing, so one idle turn with both lanes
    // quiet means the backlog is gone and the run can seal cleanly.
    if (!admitting && !progressed)
      break;
  }
  return evidence;
}

// Replay one recorded journal through the same owner runtimes with sockets disabled.
//
// Replay re-executes the decoder, arbiter, reference resolver, event and book reducers
// and the recovery orchestration through `OwnerRuntime`, exactly as the live runner
// does. ALRC frames, transport outcomes and timer firings are original inputs, so no
// timeout depends on replay speed and no request is ever sent: the recorded replies are
// the inputs. Every input and every outcome is re-recorded through a fresh adapter, and
// the regenerated logical record sequence must equal the recorded one exactly, record
// for record, up to the seal. A missing, extra, reordered or differing effect anywhere
// fails replay; a matching prefix is not enough.
int replay(const std::string &journal_path, const std::string &binding_path,
           const ReceiverCapabilities &capabilities) {
  std::ifstream file(journal_path, std::ios::binary);
  if (!file)
    return failure("FILE_IO", "/journal", "journal unreadable");
  const wire::Bytes bytes{std::istreambuf_iterator<char>(file), {}};
  auto program = ReceiverTraceAdapter::read(bytes);
  if (!program)
    return failure(trace_error_name(program.error().error), "/journal", program.error().detail);
  auto admission = admit_receiver(binding_path, capabilities);
  if (!admission)
    return failure(receiver_config_error_name(admission.error().error), admission.error().path,
                   admission.error().detail);
  // Replay binds the exact binary, configuration, catalog, layout and receiver-policy
  // identity the journal was written under; a different effective binding is refused
  // rather than replayed against.
  if (program.value().identity.effective_hash != admission.value().binding.effective_hash)
    return failure("HASH_MISMATCH", "/journal/config_hash",
                   "journal was written under a different receiver effective binding");
  if (program.value().identity.run != admission.value().binding.run)
    return failure("HASH_MISMATCH", "/journal/run_id", "journal names a different run");
  // A journal must end with exactly one seal, and only there.
  const auto &recorded = program.value().records;
  if (recorded.empty() || recorded.back().type != wire::ReceiverRecordType::receiver_outcome ||
      recorded.back().payload.find("\"kind\":\"SEAL\"") == std::string::npos)
    return failure("REPLAY_MISMATCH", "/journal", "journal does not end with its seal");

  std::vector<Owner> owners;
  for (const auto channel : admission.value().binding.selected_incremental_channels) {
    auto owner = build_owner(admission.value(), channel);
    if (!owner)
      return failure("OWNER_UNAVAILABLE", "/selected_incremental_channels", owner.error());
    owners.push_back(std::move(owner.value()));
  }

  // The re-recorder carries the journal's own identities plus the admitted recovery
  // modes (which the matching effective hash already binds), and captures every logical
  // record it would have written instead of writing a file.
  auto identity = program.value().identity;
  // The core file's header names only the CORE producer; it must be the admitted one,
  // and the IO producer comes from the same admitted binding.
  if (identity.core_producer != admission.value().binding.producers.back().producer)
    return failure("HASH_MISMATCH", "/journal/producer_id",
                   "journal was written by a different core producer");
  identity.io_producer = admission.value().binding.producers.front().producer;
  for (const auto &recovery : admission.value().binding.recoveries)
    identity.recovery_modes.emplace(recovery.channel.value(), recovery.mode);
  auto rerecorder = ReceiverTraceAdapter::create(identity);
  if (!rerecorder)
    return failure(trace_error_name(rerecorder.error().error), "/journal",
                   rerecorder.error().detail);
  std::vector<LogicalRecord> produced;
  rerecorder.value()->capture(&produced);
  auto *adapter = rerecorder.value().get();
  // A refusal to re-record is itself a replay failure, so every result is checked.
  bool refused = false;
  const auto rerecord = [&](Result<std::vector<wire::Bytes>, TraceFault> result) {
    if (!result)
      refused = true;
  };

  RunEvidence evidence;
  for (const auto &input : program.value().inputs) {
    // Each input is re-recorded first, exactly as the live runner journals it before
    // applying it, and must receive the same input ordinal it was recorded with.
    if (input.datagram)
      rerecord(adapter->record(*input.datagram));
    else if (input.timer)
      rerecord(adapter->record(*input.timer));
    else if (input.ingress)
      rerecord(adapter->record(*input.ingress));
    else if (input.barrier)
      rerecord(adapter->record(*input.barrier));
    else if (input.frame)
      rerecord(adapter->record(*input.frame));
    else if (input.transport)
      rerecord(adapter->record(*input.transport));
    if (adapter->input_ordinal() != input.input_ordinal)
      return failure("REPLAY_MISMATCH", "/inputs", "input ordinal sequence differs");
    for (auto &owner : owners) {
      RuntimeOutput output;
      if (input.datagram) {
        if (!owns(admission.value(), owner, input.datagram->channel))
          continue;
        ++evidence.inputs;
        output = owner.runtime->apply(*input.datagram);
      } else if (input.timer) {
        if (!owns(admission.value(), owner, *input.timer))
          continue;
        ++evidence.timers_fired;
        output = owner.runtime->apply(*input.timer);
      } else if (input.ingress)
        output = owner.runtime->apply(*input.ingress);
      else if (input.barrier)
        output = owner.runtime->apply(*input.barrier);
      else if (input.frame) {
        if (owner.incremental != input.frame->channel)
          continue;
        ++evidence.recovery_frames;
        output = owner.runtime->apply(*input.frame);
      } else if (input.transport) {
        if (owner.incremental != input.transport->channel)
          continue;
        ++evidence.transport_events;
        output = owner.runtime->apply(*input.transport);
      } else
        continue;
      // Sends are never performed: `output.sends` is discarded by design.
      rerecord(adapter->record_effects(output, owner.incremental));
      count(output, evidence);
    }
  }
  if (refused)
    return failure("REPLAY_MISMATCH", "/journal", "a replayed effect could not be re-recorded");

  // Exact comparison of every logical record before the seal. The seal itself depends on
  // the reactor's drain accounting, which replay does not re-execute.
  const std::vector<LogicalRecord> expected_records(recorded.begin(), recorded.end() - 1);
  if (const auto mismatch = first_record_mismatch(expected_records, produced))
    return failure("REPLAY_MISMATCH", "/records", *mismatch);
  const auto expected = expected_records.size();

  std::cout << "{\"replayed_inputs\":" << evidence.inputs
            << ",\"journal_inputs\":" << program.value().inputs.size()
            << ",\"compared_records\":" << expected
            << ",\"compared_selections\":" << evidence.selections
            << ",\"compared_commits\":" << evidence.commits
            << ",\"replayed_recovery_frames\":" << evidence.recovery_frames
            << ",\"replayed_transport_events\":" << evidence.transport_events
            << ",\"replayed_timers\":" << evidence.timers_fired
            << ",\"replayed_recovery_requests\":" << evidence.recovery_requests
            << ",\"replayed_recoveries_ok\":" << evidence.recoveries_ok
            << ",\"verified_definitions\":" << evidence.verified_definitions
            << ",\"network_sends\":0"
            // The replayed journal was itself complete, and every record was reproduced.
            << ",\"trace_completeness\":\"COMPLETE\""
            << ",\"receiver_component_ready\":false"
            << ",\"engine_trading_ready\":false}" << '\n';
  return 0;
}

// The executing binary's identity: SHA-256 of its own image, read through
// /proc/self/exe so a renamed or replaced path cannot redirect it, falling back to the
// invocation path where /proc is absent. Absent if neither can be read; then admission
// is refused rather than granted under an unmeasured identity.
std::optional<ContentHash> measure_binary(const char *invoked) {
  for (const char *path : {"/proc/self/exe", invoked}) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
      continue;
    std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    if (!file.bad() && !bytes.empty())
      return sha256(bytes);
  }
  return std::nullopt;
}

// The build identity: SHA-256 of the build descriptor compiled into this binary
// (compiler identity and version, build type, sanitizer and flags, from CMake). The
// binary hash already covers the code itself; this names the configuration that
// produced it, so two builds of the same source under different settings differ.
ContentHash measure_build() {
#ifdef ATLAS_RECEIVER_BUILD_DESCRIPTOR
  return sha256(std::string("atlas-md-receiver build/1\n") + ATLAS_RECEIVER_BUILD_DESCRIPTOR +
                "\n" + __VERSION__);
#else
  return sha256(std::string("atlas-md-receiver build/1\nunconfigured\n") + __VERSION__);
#endif
}

// Print the usage of every supported subcommand.
int usage() {
  std::cerr << "usage: atlas-md-receiver --identity\n"
            << "       atlas-md-receiver --admit <receiver-binding.json>\n"
            << "       atlas-md-receiver --run <receiver-binding.json> [--duration-ns N]"
            << " [--journal FILE]\n"
            << "       atlas-md-receiver --replay <journal> --binding <receiver-binding.json>\n";
  return 2;
}

} // namespace

// Dispatch the component runner's subcommands. No subcommand submits an order, serves
// an API or claims full-engine readiness.
int main(int argc, char **argv) {
  std::vector<std::string> arguments(argv + 1, argv + argc);
  // The binary measures its own identity before anything else; a binding is admitted
  // only if it names exactly this binary and build (§9.4). Fixture identities exist only
  // in the library tests, never here.
  const auto binary = measure_binary(argv[0]);
  if (!binary)
    return failure("CAPABILITY_UNAVAILABLE", "/receiver_binary_sha256",
                   "the executing binary could not be measured");
  if (arguments.size() == 1 && arguments.at(0) == "--identity") {
    // Provenance for a deployment (or a test) to bind: no file is read, no socket opened.
    std::cout << "{\"receiver_binary_sha256\":" << quote(hash_hex(*binary))
              << ",\"receiver_build_sha256\":" << quote(hash_hex(measure_build())) << "}\n";
    return 0;
  }
  if (arguments.size() < 2)
    return usage();
  const auto &mode = arguments.at(0);
  const std::string subject = arguments.at(1);
  std::int64_t duration_ns = 1'000'000'000;
  std::string journal_path, replay_binding;
  for (std::size_t i = 2; i + 1 < arguments.size(); i += 2)
    if (arguments.at(i) == "--duration-ns")
      duration_ns = std::stoll(arguments.at(i + 1));
    else if (arguments.at(i) == "--journal")
      journal_path = arguments.at(i + 1);
    else if (arguments.at(i) == "--binding")
      replay_binding = arguments.at(i + 1);
    else
      return usage();
  if (mode != "--admit" && mode != "--run" && mode != "--replay")
    return usage();
  if ((mode == "--replay") == replay_binding.empty())
    return usage();

  // The binary owns its capability facts. This runner reports the decoder feature as
  // implemented and not tested: the acceptance evidence that could make it tested is
  // produced by the test suite, never asserted by the runtime.
  ReceiverCapabilities capabilities;
  capabilities.engine_native_decoder_tested = false;
  capabilities.supported_incremental = {ChannelId(101), ChannelId(102), ChannelId(103)};
  // Measured, never declared: admission rejects a binding (and replay a journal) whose
  // binary or build identity differs from this executing binary's.
  capabilities.binary = *binary;
  capabilities.build = measure_build();

  if (mode == "--replay")
    // Replay drives the same reducers with sockets disabled, so it is dispatched before
    // any admission that could open one.
    return replay(subject, replay_binding, capabilities);

  auto admission = admit_receiver(subject, capabilities);
  if (!admission)
    return failure(receiver_config_error_name(admission.error().error), admission.error().path,
                   admission.error().detail);
  std::cout << readiness_json(admission.value()) << '\n';
  if (mode == "--admit")
    // A contract-only probe opens zero sockets.
    return 0;

  std::vector<Owner> owners;
  for (const auto channel : admission.value().binding.selected_incremental_channels) {
    auto owner = build_owner(admission.value(), channel);
    if (!owner)
      return failure("OWNER_UNAVAILABLE", "/selected_incremental_channels", owner.error());
    owners.push_back(std::move(owner.value()));
  }

  NativeReceiverIo::Settings settings;
  settings.market_descriptors = admission.value().binding.limits.market_descriptors;
  settings.recovery_control_descriptors =
      admission.value().binding.limits.recovery_control_descriptors;
  settings.drain_timeout_ns = admission.value().binding.timers.drain_timeout_ns;
  // One fixed transport deadline per ALRC attempt: the attempt deadline itself.
  settings.recovery_transport_deadline_ns = admission.value().binding.timers.recovery_attempt_ns;
  settings.peer_addresses = admission.value().binding.peer_addresses;
  settings.test_multicast =
      admission.value().binding.transport_mode == TransportMode::test_multicast;
  std::vector<NativeReceiverIo::MulticastFlow> multicast;
  for (const auto &row : admission.value().binding.multicast_bindings)
    multicast.push_back({row.channel,
                         static_cast<std::uint8_t>(row.path == c::ObservationPath::a ? 1 : 2),
                         row.group_address, row.interface_address, row.port});
  auto io =
      NativeReceiverIo::create(settings, selected_flows(admission.value()), std::move(multicast),
                               admission.value().binding.producers.front().prefix);
  if (!io)
    return failure(io_error_name(io.error().error), "/transport", io.error().detail);

  // The journal is the sole replay order, so the adapter exists before the first input
  // and every input is recorded before it is applied.
  ReceiverJournalIdentity identity;
  identity.run = admission.value().binding.run;
  identity.host = admission.value().binding.receiver_clock.host;
  identity.boot = admission.value().binding.receiver_clock.boot;
  identity.io_producer = admission.value().binding.producers.front().producer;
  identity.core_producer = admission.value().binding.producers.back().producer;
  identity.effective_hash = admission.value().binding.effective_hash;
  // Each selected owner's admitted recovery mode, so a recorded recovery request names
  // the recovery contract that owner is actually bound to.
  for (const auto &recovery : admission.value().binding.recoveries)
    identity.recovery_modes.emplace(recovery.channel.value(), recovery.mode);
  auto adapter = ReceiverTraceAdapter::create(identity);
  if (!adapter)
    return failure(trace_error_name(adapter.error().error), "/journal", adapter.error().detail);
  auto header = adapter.value()->core_header();
  if (!header)
    return failure(trace_error_name(header.error().error), "/journal", header.error().detail);
  JournalSink journal = journal_path.empty()
                            ? JournalSink()
                            : JournalSink(open_journal_file(journal_path), header.value());
  auto *sink = journal.active() ? &journal : nullptr;
  auto *writer = journal.active() ? adapter.value().get() : nullptr;

  // A START barrier arms every required auxiliary freshness deadline before the first
  // packet, so a silent feed still expires.
  RunBarrier start;
  start.barrier =
      CommandId::generated(admission.value().binding.producers.back().prefix, 1).value();
  start.start = true;
  start.reason = "COMPONENT_START";
  // Freshness deadlines are measured from the barrier's own admission time, which is
  // recorded with it so replay arms them identically.
  start.applied_at = core_now();
  // The barrier is one run-wide input, so it is recorded once and then applied to every
  // owner. Recording it per owner would invent an input ordinal per owner for what is a
  // single admission.
  if (writer && sink)
    sink->append(writer->record(start));
  for (auto &owner : owners)
    record_outputs(owner.runtime->apply(start), owner.incremental, writer, sink);
  auto started = io.value()->start();
  if (!started)
    return failure(io_error_name(started.error().error), "/transport", started.error().detail);

  const auto begin = std::chrono::duration_cast<std::chrono::nanoseconds>(
                         std::chrono::steady_clock::now().time_since_epoch())
                         .count();
  const auto evidence =
      run_core(owners, *io.value(), admission.value(), begin + duration_ns, writer, sink);

  // Stop new admission and availability before sealing, and never synthesize an end
  // marker for a partial event.
  RunBarrier stop;
  stop.barrier = CommandId::generated(admission.value().binding.producers.back().prefix, 2).value();
  stop.start = false;
  stop.reason = "COMPONENT_STOP";
  stop.applied_at = core_now();
  if (writer && sink)
    sink->append(writer->record(stop));
  for (auto &owner : owners)
    record_outputs(owner.runtime->apply(stop), owner.incremental, writer, sink);
  const auto seal = io.value()->seal();

  // Completeness is reported from facts, separately from delivery accounting; the rules
  // live in `decide_seal` so the tests check exactly what the runner reports.
  const auto provisional =
      decide_seal(seal.packets, seal.success, seal.reason, known_receipt_loss(owners),
                  journal.active(), journal.failed());
  // The seal record states the provisional verdict; writing it, flushing and closing
  // can still fail, and then the achieved verdict (INCOMPLETE traces, no success) is
  // what is reported and what decides the exit status.
  const auto verdict = seal_journal(journal, writer, provisional);
  const auto packets = verdict.packets;
  const auto traces = verdict.traces;
  const auto &seal_reason = verdict.reason;
  const bool sealed = verdict.success;
  const auto completeness = [](c::Completeness value) {
    return value == c::Completeness::complete
               ? "COMPLETE"
               : (value == c::Completeness::incomplete ? "INCOMPLETE" : "UNKNOWN");
  };
  // Each owner's final published state, so a caller can check books and states from the
  // receiver's own immutable output rather than from its counters.
  std::string books = "[";
  for (std::size_t index = 0; index < owners.size(); ++index) {
    const auto published = owners[index].runtime->store().current();
    if (index != 0)
      books += ',';
    books += "{\"channel_id\":" + std::to_string(owners[index].incremental.value());
    if (published) {
      const auto &generation = *published;
      std::size_t valid = 0;
      for (const auto &instrument : generation.instruments)
        if (instrument.validity == c::Validity::valid &&
            instrument.synchronization == c::SynchronizationState::live)
          ++valid;
      books += ",\"core_sequence\":" + std::to_string(generation.core_sequence.value()) +
               ",\"instruments\":" + std::to_string(generation.instruments.size()) +
               ",\"valid_live\":" + std::to_string(valid) +
               // The owner-level recheck, including any availability fence.
               ",\"available\":" + (owners[index].runtime->store().available() ? "true" : "false") +
               ",\"state_sha256\":" + quote(hash_hex(generation.state_digest));
    }
    // Discarded material events no installed recovery has covered: the availability
    // reason when the configured recovery mode cannot recover (for example a row
    // dropped with DEFINITION_MISSING under legacy mode V1). A null instrument means the
    // whole channel.
    std::string gaps = "[";
    for (const auto &gap : owners[index].runtime->reducer().unrecovered_gaps()) {
      if (gaps.size() > 1)
        gaps += ',';
      gaps += "{\"instrument_id\":" + (gap.instrument ? quote(gap.instrument->hex()) : "null") +
              ",\"packet\":" + std::to_string(gap.packet) + ",\"reason\":" + quote(gap.reason) +
              '}';
    }
    books += ",\"unrecovered_gaps\":" + gaps + ']';
    books += '}';
  }
  books += ']';

  std::cout << "{\"inputs\":" << evidence.inputs
            << ",\"unowned_descriptors\":" << evidence.unowned_descriptors
            << ",\"unreadable_handles\":" << evidence.unreadable_handles
            << ",\"selections\":" << evidence.selections << ",\"commits\":" << evidence.commits
            << ",\"invalidations\":" << evidence.invalidations
            << ",\"availability_generations\":" << evidence.availability_generations
            << ",\"trades\":" << evidence.trades << ",\"faults\":" << evidence.faults
            << ",\"recovery_requests\":" << evidence.recovery_requests
            << ",\"recovery_frames\":" << evidence.recovery_frames
            << ",\"transport_events\":" << evidence.transport_events
            << ",\"timers_fired\":" << evidence.timers_fired
            << ",\"aux_rebases\":" << evidence.rebases
            << ",\"recoveries_ok\":" << evidence.recoveries_ok
            << ",\"recoveries_failed\":" << evidence.recoveries_failed
            << ",\"stale_recovery_observations\":" << evidence.stale_observations
            << ",\"definition_loops\":" << evidence.definition_loops
            << ",\"verified_definitions\":" << evidence.verified_definitions
            << ",\"received_observations\":" << seal.received_observations
            << ",\"dropped_observations\":" << seal.dropped_observations
            << ",\"queue_high_water\":" << seal.queue_high_water
            << ",\"pool_high_water\":" << seal.pool_high_water
            << ",\"outstanding_inputs\":" << seal.outstanding_inputs
            << ",\"outstanding_handles\":" << seal.outstanding_handles
            << ",\"unreleased_handles\":" << evidence.unreleased_handles
            << ",\"releases_deferred\":"
            << io.value()->release_stats().deferred
            // Taken after the seal, so its DRAIN_INCOMPLETE (and any deferred release
            // it had to record as SLOT_LEAKED) is counted.
            << io_fault_fields(io.value()->fault_summary(kEvidenceIoFaults))
            << ",\"bound_sockets\":" << io.value()->bound_sockets()
            << ",\"application_drained\":" << (seal.application_drained ? "true" : "false")
            << ",\"packet_completeness\":" << quote(completeness(packets))
            << ",\"seal_success\":" << (sealed ? "true" : "false") << ",\"seal_reason\":"
            << quote(seal_reason)
            // Physical records include the file header and every fragment of a large
            // payload (an ALRC frame record can exceed the direct form); logical records
            // are what replay compares.
            << ",\"journal_records\":" << journal.records()
            << ",\"journal_failed\":" << (journal.failed() ? "true" : "false")
            << ",\"journal_logical_records\":" << (writer ? writer->written_records() : 0)
            << ",\"trace_completeness\":" << quote(completeness(traces)) << ",\"books\":"
            << books
            // Receiver component readiness is a runtime fact; it stays false until an
            // exact baseline and LIVE/VALID views exist with no unresolved fault.
            << ",\"receiver_component_ready\":false"
            << ",\"engine_trading_ready\":false}" << '\n';
  // A failed or incomplete seal is a failed run, not a successful one with a note, and a
  // dropped journal record is itself evidence loss rather than a cosmetic problem.
  return sealed ? 0 : 1;
}
