// Engine-embedded receiver. See market_feed.hpp; the owner construction and turn order
// mirror market_data/src/main.cpp (the component runner), which is not a library.
// Ownership: engine host workstream; core thread except the receiver's own reactor.
#include <algorithm>
#include <atlas/engine/market_feed.hpp>
#include <chrono>

namespace atlas::engine {
namespace c = atlas::contracts;
namespace md = atlas::market_data;

// One selected owner's runtime and its registered ALRC endpoint.
struct MarketFeed::Owner {
  ChannelId incremental;
  std::unique_ptr<md::OwnerRuntime> runtime;
  std::optional<EndpointBinding> recovery_endpoint;
  std::vector<InstrumentId> allowlist;
};

// Engine-monotonic reading shared by the core and both reactors (steady_clock).
std::int64_t monotonic_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

namespace {
// Core clock stamp: the receiver's admitted local monotonic clock (id 3, epoch 1).
c::ClockStamp core_stamp(std::int64_t value_ns) {
  c::ClockStamp stamp;
  stamp.clock_id = 3;
  stamp.epoch = ClockEpoch::make(1).value();
  stamp.domain = c::ClockDomain::local_monotonic;
  stamp.value_ns = value_ns;
  return stamp;
}

// Every stream of every selected owner (incremental, definition, snapshot).
std::vector<md::DeliveryFlow> selected_flows(const md::ReceiverAdmission &admission) {
  std::vector<md::DeliveryFlow> flows;
  for (const auto owner : admission.binding.selected_incremental_channels)
    for (const auto &stream : admission.streams) {
      if (stream.incremental_channel_id != owner)
        continue;
      md::DeliveryFlow flow;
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

// Convert one ingress descriptor plus its retained bytes into a reducer input.
md::DatagramInput to_input(const md::IngressDescriptor &descriptor,
                           const std::vector<std::uint8_t> &payload, std::int64_t now) {
  md::DatagramInput input;
  input.observation = c::ObservationId::parse(id_hex(descriptor.observation)).value();
  input.raw_span = CommandId::parse(id_hex(descriptor.raw_span)).value();
  input.receive_ordinal = descriptor.receive_ordinal;
  input.channel = ChannelId(descriptor.channel);
  input.epoch = ChannelEpoch::make(descriptor.channel_epoch).value();
  input.path = descriptor.path == 1 ? c::ObservationPath::a : c::ObservationPath::b;
  input.socket_generation = descriptor.socket_generation;
  input.payload = payload;
  input.complete = descriptor.complete;
  input.ingress_loss_generation = descriptor.ingress_loss_generation;
  input.applied_at = core_stamp(now);
  return input;
}

// Dotted IPv4 of a reactor connection address; all zero means unknown loopback.
std::string dotted(const std::array<std::uint8_t, 4> &address) {
  if (address == std::array<std::uint8_t, 4>{})
    return "127.0.0.1";
  return std::to_string(address[0]) + '.' + std::to_string(address[1]) + '.' +
         std::to_string(address[2]) + '.' + std::to_string(address[3]);
}

// Journal reason code of one reactor transport reason (same table as the runner).
std::string transport_reason(std::uint8_t reason, md::TransportEvent event) {
  switch (reason) {
  case md::kTransportReasonConnectFailed:
    return "CONNECT_FAILED";
  case md::kTransportReasonWriteFailed:
    return "WRITE_FAILED";
  case md::kTransportReasonEof:
    return "PEER_CLOSED";
  case md::kTransportReasonReadError:
    return "READ_ERROR";
  case md::kTransportReasonFrameLength:
    return "FRAME_LENGTH_INVALID";
  case md::kTransportReasonAddress:
    return "ADDRESS_INVALID";
  case md::kTransportReasonDeadline:
    return "TRANSPORT_DEADLINE";
  case md::kTransportReasonShutdown:
    return "LOCAL_SHUTDOWN";
  default:
    return md::transport_event_name(event);
  }
}

// CME MDP3 binary packet header: MsgSeqNum u32 LE at 0, SendingTime u64 LE at 4.
void packet_header(const std::vector<std::uint8_t> &bytes, MarketLinkage &linkage) {
  if (bytes.size() < 12)
    return;
  std::uint32_t sequence = 0;
  std::uint64_t sending = 0;
  for (int i = 3; i >= 0; --i)
    sequence = (sequence << 8) | bytes[static_cast<std::size_t>(i)];
  for (int i = 11; i >= 4; --i)
    sending = (sending << 8) | bytes[static_cast<std::size_t>(i)];
  linkage.packet_sequence = sequence;
  linkage.sending_time_ns = sending;
}

} // namespace

// Build one selected owner's store, reducer, coordinator and runtime (mirrors the
// component runner's build_owner).
Result<std::unique_ptr<MarketFeed::Owner>, std::string>
MarketFeed::build_owner(const md::ReceiverAdmission &admission, ChannelId incremental) {
  using Failure = Result<std::unique_ptr<Owner>, std::string>;
  auto owner = std::make_unique<Owner>();
  const auto *allowlist = admission.resolver->allowlist(incremental);
  if (!allowlist)
    return Failure::failure("CHANNEL_SELECTION: owner has no admitted allowlist");
  const auto stream =
      std::find_if(admission.streams.begin(), admission.streams.end(), [&](const auto &row) {
        return row.channel_id == incremental && row.feed_kind == c::FeedKind::incremental;
      });
  if (stream == admission.streams.end())
    return Failure::failure("CHANNEL_SELECTION: owner stream unresolved");
  md::BookStore::Settings settings;
  settings.run = admission.binding.run;
  settings.config = admission.binding.config_epoch;
  settings.config_hash = admission.binding.market_configuration_sha256;
  settings.catalog = admission.resolver->catalog_ref();
  settings.channel = incremental;
  settings.epoch = stream->channel_epoch;
  settings.generations = admission.budget.publishable_generations;
  settings.leases = admission.budget.reader_leases;
  std::vector<md::BookStore::InstrumentAdmission> instruments;
  for (const auto &instrument : *allowlist) {
    const auto *specification = admission.resolver->catalog().find(instrument);
    if (!specification)
      return Failure::failure("UNKNOWN_INSTRUMENT: allowlist entry absent from the catalog");
    // The receiver follows the publisher's unclamped profile implied depth (GBI).
    instruments.push_back(
        {instrument, specification->definition_version, 10,
         admission.resolver->expected_implied_depth(instrument).value_or(std::uint16_t{0})});
    owner->allowlist.push_back(instrument);
  }
  auto store = md::BookStore::create(settings, instruments);
  if (!store)
    return Failure::failure(std::string("BOOK_STORE: ") + md::book_error_name(store.error().error));
  md::ReceiverReducer::OwnerStreams streams;
  streams.incremental = incremental;
  streams.epoch = stream->channel_epoch;
  for (const auto &row : admission.streams) {
    if (row.incremental_channel_id != incremental)
      continue;
    if (row.feed_kind == c::FeedKind::definition)
      streams.definition = row.channel_id;
    else if (row.feed_kind == c::FeedKind::snapshot)
      streams.snapshot = row.channel_id;
  }
  for (const auto &native : admission.source->configuration.v2->native)
    if (native.incremental == incremental) {
      streams.definition_interval_ns = native.definition_interval_ns;
      streams.snapshot_interval_ns = native.snapshot_interval_ns;
    }
  // Three disjoint offsets of the CORE producer prefix (reducer, coordinator, runtime
  // timers), exactly as the component runner assigns them.
  const auto core_prefix = admission.binding.producers.back().prefix;
  auto reducer = md::ReceiverReducer::create(
      admission.resolver, *store.value(), streams, admission.reducer_limits,
      admission.binding.startup_policy, admission.binding.run, core_prefix);
  if (!reducer)
    return Failure::failure(std::string("RECEIVER: ") +
                            md::receiver_error_name(reducer.error().error));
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
  const bool aggregate_available = recovery->mode == c::NativeRecoveryMode::lab_alrc_native_cut_v2;
  auto coordinator = md::RecoveryCoordinator::create(
      admission.resolver, incremental, stream->channel_epoch, admission.binding.run, recovery->mode,
      aggregate_available, context, admission.recovery_limits, core_prefix + 1000);
  if (!coordinator)
    return Failure::failure(std::string("RECOVERY: ") +
                            md::recovery_error_name(coordinator.error().error));
  owner->incremental = incremental;
  owner->runtime =
      std::make_unique<md::OwnerRuntime>(std::move(store.value()), std::move(reducer.value()),
                                         std::move(coordinator.value()), core_prefix + 2000);
  for (const auto &channel : admission.source->configuration.channels)
    if (channel.id == incremental)
      owner->recovery_endpoint = channel.recovery;
  return std::move(owner);
}

MarketFeed::~MarketFeed() {
  // A feed destroyed without stop() still stops its reactor before the owners go away.
  if (io_ && started_ && !stopped_)
    io_->request_stop();
}

// Admit the binding, build owners, the reactor and the journal adapter.
Result<std::unique_ptr<MarketFeed>, std::string>
MarketFeed::create(const std::filesystem::path &binding, const md::ReceiverCapabilities &caps,
                   const std::filesystem::path &journal) {
  using Failure = Result<std::unique_ptr<MarketFeed>, std::string>;
  auto admitted = md::admit_receiver(binding, caps);
  if (!admitted)
    return Failure::failure(std::string(md::receiver_config_error_name(admitted.error().error)) +
                            ":" + admitted.error().path + ": " + admitted.error().detail);
  return create(std::move(admitted.value()), journal);
}

// Build every selected owner, the reactor and the journal over an admitted companion;
// opens no socket (the journal file is opened only when `journal` is non-empty).
Result<std::unique_ptr<MarketFeed>, std::string>
MarketFeed::create(md::ReceiverAdmission admitted, const std::filesystem::path &journal) {
  using Failure = Result<std::unique_ptr<MarketFeed>, std::string>;
  std::unique_ptr<MarketFeed> feed(new MarketFeed());
  feed->admission_ = std::make_unique<md::ReceiverAdmission>(std::move(admitted));
  const auto &admission = *feed->admission_;
  for (const auto channel : admission.binding.selected_incremental_channels) {
    auto owner = build_owner(admission, channel);
    if (!owner)
      return Failure::failure("OWNER_UNAVAILABLE: " + owner.error());
    feed->owner_ids_.push_back(channel);
    feed->owners_.push_back(std::move(owner.value()));
  }
  md::NativeReceiverIo::Settings settings;
  settings.market_descriptors = admission.binding.limits.market_descriptors;
  settings.recovery_control_descriptors = admission.binding.limits.recovery_control_descriptors;
  settings.drain_timeout_ns = admission.binding.timers.drain_timeout_ns;
  settings.recovery_transport_deadline_ns = admission.binding.timers.recovery_attempt_ns;
  settings.peer_addresses = admission.binding.peer_addresses;
  settings.test_multicast = admission.binding.transport_mode == md::TransportMode::test_multicast;
  std::vector<md::NativeReceiverIo::MulticastFlow> multicast;
  for (const auto &row : admission.binding.multicast_bindings)
    multicast.push_back({row.channel,
                         static_cast<std::uint8_t>(row.path == c::ObservationPath::a ? 1 : 2),
                         row.group_address, row.interface_address, row.port});
  auto io = md::NativeReceiverIo::create(settings, selected_flows(admission), std::move(multicast),
                                         admission.binding.producers.front().prefix);
  if (!io)
    return Failure::failure(std::string(md::io_error_name(io.error().error)) + ": " +
                            io.error().detail);
  feed->io_ = std::move(io.value());
  md::ReceiverJournalIdentity identity;
  identity.run = admission.binding.run;
  identity.host = admission.binding.receiver_clock.host;
  identity.boot = admission.binding.receiver_clock.boot;
  identity.io_producer = admission.binding.producers.front().producer;
  identity.core_producer = admission.binding.producers.back().producer;
  identity.effective_hash = admission.binding.effective_hash;
  for (const auto &recovery : admission.binding.recoveries)
    identity.recovery_modes.emplace(recovery.channel.value(), recovery.mode);
  auto adapter = md::ReceiverTraceAdapter::create(identity);
  if (!adapter)
    return Failure::failure(std::string("TRACE: ") + md::trace_error_name(adapter.error().error));
  feed->adapter_ = std::move(adapter.value());
  if (!journal.empty()) {
    auto header = feed->adapter_->core_header();
    if (!header)
      return Failure::failure(std::string("TRACE_HEADER: ") +
                              md::trace_error_name(header.error().error));
    feed->journal_ = md::JournalSink(md::open_journal_file(journal.string()), header.value());
  }
  return feed;
}

// Read-only runtime of one owner.
const md::OwnerRuntime *MarketFeed::runtime(ChannelId owner) const noexcept {
  for (const auto &row : owners_)
    if (row->incremental == owner)
      return row->runtime.get();
  return nullptr;
}

// Allowlist of one owner (withdrawal scope of an empty instrument list).
std::span<const InstrumentId> MarketFeed::scope(ChannelId owner) const noexcept {
  for (const auto &row : owners_)
    if (row->incremental == owner)
      return row->allowlist;
  return {};
}

std::size_t MarketFeed::bound_sockets() const noexcept { return io_ ? io_->bound_sockets() : 0; }

// Journal one output's effects, count it, perform its recovery sends, then hand it on.
void MarketFeed::settle(Owner &owner, OwnerApplication &application, const Sink &sink) {
  const auto &output = application.output;
  if (journal_.active())
    journal_.append(adapter_->record_effects(output, owner.incremental));
  else
    (void)adapter_->record_effects(output, owner.incremental);
  evidence_.commits += output.reducer.commits.size();
  evidence_.invalidations += output.reducer.invalidations.size();
  evidence_.recovery_requests += output.attempts.size();
  for (const auto &result : output.results)
    ++(result.result == md::RecoveryResultKind::ok ? evidence_.recoveries_ok
                                                   : evidence_.recoveries_failed);
  // Live runs perform the ALRC sends the runtime asks for; replay never would.
  for (const auto &request : output.sends)
    if (owner.recovery_endpoint)
      io_->submit_recovery_request(owner.incremental, *owner.recovery_endpoint, request.attempt,
                                   request.request, request.frame);
  application.linkage.receiver_input_ordinal = adapter_->input_ordinal();
  sink(application);
}

// START barrier for every owner, then bind and start the reactor.
Result<bool, std::string> MarketFeed::start(const Sink &sink) {
  md::RunBarrier barrier;
  barrier.barrier = CommandId::generated(admission_->binding.producers.back().prefix, 1).value();
  barrier.start = true;
  barrier.reason = "ENGINE_START";
  const auto now = monotonic_ns();
  barrier.applied_at = core_stamp(now);
  // One run-wide input: recorded once, then applied to every owner.
  if (journal_.active())
    journal_.append(adapter_->record(barrier));
  else
    (void)adapter_->record(barrier);
  for (auto &owner : owners_) {
    OwnerApplication application{owner->incremental, {}, owner->runtime->apply(barrier)};
    application.linkage.kind = MarketLinkage::Kind::barrier;
    application.linkage.applied_ns = now;
    settle(*owner, application, sink);
  }
  auto started = io_->start();
  if (!started)
    return Result<bool, std::string>::failure(
        std::string(md::io_error_name(started.error().error)) + ": " + started.error().detail);
  started_ = true;
  return true;
}

// Reactor fault counts so far and the first `rows` rows, for evidence.
md::IoFaultSummary MarketFeed::io_faults(std::size_t rows) const {
  return io_ ? io_->fault_summary(rows) : md::IoFaultSummary{};
}

// Core release deferral counters so far, for evidence.
md::NativeReceiverIo::ReleaseStats MarketFeed::release_stats() const {
  return io_ ? io_->release_stats() : md::NativeReceiverIo::ReleaseStats{};
}

// Return one popped handle to the reactor. A release that meets lasting contention is
// deferred inside NativeReceiverIo (retried every turn and after the reactor is joined),
// so only a release the pool refused outright (RELEASE_REFUSED) returns false; that one
// is counted here so the status export shows it before the seal.
void MarketFeed::release_handle(const c::PoolHandle &handle) {
  if (!io_->release(handle))
    ++evidence_.unreleased;
}

// Apply a newly advanced ingress-loss latch as one run-wide IngressFault: recorded once,
// then applied to every owner (each owner's reducer applies its own scope rule).
bool MarketFeed::apply_latch(const Sink &sink) {
  const auto latch = io_->latch();
  if (latch.generation <= evidence_.acknowledged_loss_generation)
    return false;
  md::IngressFault fault;
  fault.all_selected = latch.all_selected;
  fault.channel = latch.channel;
  fault.epoch = latch.epoch; // the losing socket's own epoch, never assumed
  fault.loss_generation = latch.generation;
  fault.receive_ordinal = latch.receive_ordinal;
  fault.lost_observations = latch.lost_observations;
  fault.highest_header_observed = latch.highest_header_observed;
  fault.reason = latch.reason;
  fault.observed_at = core_stamp(latch.observed_at_ns);
  if (journal_.active())
    journal_.append(adapter_->record(fault));
  else
    (void)adapter_->record(fault);
  for (auto &owner : owners_) {
    OwnerApplication application{owner->incremental, {}, owner->runtime->apply(fault)};
    application.linkage.kind = MarketLinkage::Kind::ingress_fault;
    application.linkage.applied_ns = monotonic_ns();
    settle(*owner, application, sink);
  }
  evidence_.acknowledged_loss_generation = latch.generation;
  ++evidence_.ingress_faults;
  return true;
}

// One bounded turn in the runner's order: latches, market batch, recovery lane, timers.
bool MarketFeed::turn(std::uint32_t batch, const Sink &sink) {
  if (!started_ || stopped_)
    return false;
  // The loss latch is checked before anything else is published.
  bool progressed = apply_latch(sink);
  for (std::uint32_t drained = 0; drained < batch; ++drained) {
    md::IngressDescriptor descriptor;
    if (!io_->try_pop(descriptor))
      break;
    progressed = true;
    if (!io_->read(descriptor.payload, payload_)) {
      // `read` already retried contention within its bounds, so this observation is
      // genuinely lost to the core. It is latched as an ingress loss on its own stream
      // and applied at once, before any later datagram of this batch, exactly as a
      // reactor-side drop is applied: never a silent sequence gap.
      ++evidence_.unreadable;
      io_->report_unreadable(descriptor);
      release_handle(descriptor.payload);
      apply_latch(sink);
      continue;
    }
    bool applied = false;
    for (auto &owner : owners_) {
      bool owns = false;
      for (const auto &stream : admission_->streams)
        if (stream.channel_id == ChannelId(descriptor.channel) &&
            stream.incremental_channel_id == owner->incremental)
          owns = true;
      if (!owns)
        continue;
      const auto now = monotonic_ns();
      const auto input = to_input(descriptor, payload_, now);
      // Journaled before it is applied: the recorded order is the admission order.
      if (journal_.active())
        journal_.append(adapter_->record(input));
      else
        (void)adapter_->record(input);
      ++evidence_.datagrams;
      applied = true;
      OwnerApplication application{owner->incremental, {}, owner->runtime->apply(input)};
      auto &linkage = application.linkage;
      linkage.kind = MarketLinkage::Kind::datagram;
      linkage.channel = descriptor.channel;
      linkage.channel_epoch = descriptor.channel_epoch;
      linkage.path = descriptor.path;
      linkage.receive_ordinal = descriptor.receive_ordinal;
      linkage.observation = id_hex(descriptor.observation);
      linkage.first_byte_ns = descriptor.first_byte_ns;
      linkage.final_byte_ns = descriptor.final_byte_ns;
      linkage.applied_ns = now;
      packet_header(payload_, linkage);
      settle(*owner, application, sink);
    }
    if (!applied)
      ++evidence_.unowned;
    // Released only after the reducer copied what it retains.
    release_handle(descriptor.payload);
  }
  md::RecoveryFrameDescriptor frame;
  while (io_->try_pop(frame)) {
    progressed = true;
    payload_.clear();
    if (frame.length != 0 && !io_->read(frame.payload, payload_)) {
      // The bytes are genuinely lost after the bounded retry: recorded as a
      // HANDLE_UNREADABLE reactor fault and counted. A lost ALRC frame is dropped and its
      // attempt fails closed on its own (a missing chunk is a CHUNK_CONFLICT). A
      // transport outcome is still delivered, honestly without a range, so the attempt
      // sees SEND_COMPLETE/READ_FAILED/CLOSED now rather than failing at its deadline.
      ++evidence_.unreadable;
      ++evidence_.unreadable_recovery;
      io_->report_unreadable(frame);
      release_handle(frame.payload);
      payload_.clear();
      // Clears length, so the handle is not released a second time below.
      if (!md::strip_unreadable_payload(frame))
        continue;
    }
    md::RecoveryConnection connection;
    connection.incarnation = frame.incarnation;
    connection.local_address = dotted(frame.local_ipv4);
    connection.local_port = frame.local_port;
    connection.peer_port = frame.peer_port;
    const auto attempt = c::AttemptId::parse(id_hex(frame.attempt));
    const auto request = CommandId::parse(id_hex(frame.request));
    const auto epoch = ChannelEpoch::make(frame.channel_epoch);
    for (auto &owner : owners_) {
      if (owner->incremental.value() != frame.channel || !attempt || !request || !epoch)
        continue;
      const auto now = monotonic_ns();
      OwnerApplication application{owner->incremental, {}, {}};
      application.linkage.channel = frame.channel;
      application.linkage.channel_epoch = frame.channel_epoch;
      application.linkage.first_byte_ns = frame.first_byte_ns;
      application.linkage.final_byte_ns = frame.final_byte_ns;
      application.linkage.applied_ns = now;
      if (frame.transport_event == 0) {
        md::RecoveryFrameInput input;
        input.attempt = attempt.value();
        input.request = request.value();
        input.channel = owner->incremental;
        input.epoch = epoch.value();
        input.connection = connection;
        input.stream_begin = frame.stream_begin;
        input.stream_end = frame.stream_end;
        input.bytes = payload_;
        input.first_byte = core_stamp(frame.first_byte_ns);
        input.final_byte = core_stamp(frame.final_byte_ns);
        input.applied_at = core_stamp(now);
        if (journal_.active())
          journal_.append(adapter_->record(input));
        else
          (void)adapter_->record(input);
        ++evidence_.recovery_frames;
        application.linkage.kind = MarketLinkage::Kind::recovery_frame;
        application.output = owner->runtime->apply(input);
      } else {
        md::RecoveryTransportInput input;
        input.attempt = attempt.value();
        input.request = request.value();
        input.channel = owner->incremental;
        input.epoch = epoch.value();
        input.connection = connection;
        input.event = static_cast<md::TransportEvent>(frame.transport_event);
        input.observed_at = core_stamp(frame.final_byte_ns);
        input.reason = transport_reason(frame.transport_reason, input.event);
        if (frame.has_span) {
          input.span = std::make_pair(frame.stream_begin, frame.stream_end);
          input.bytes = payload_;
        }
        if (journal_.active())
          journal_.append(adapter_->record(input));
        else
          (void)adapter_->record(input);
        ++evidence_.transport_events;
        application.linkage.kind = MarketLinkage::Kind::recovery_transport;
        application.output = owner->runtime->apply(input);
      }
      settle(*owner, application, sink);
    }
    if (frame.length != 0)
      release_handle(frame.payload);
  }
  // Expired timers, owner by owner, journaled as ordered inputs before application.
  const auto turn_stamp = core_stamp(monotonic_ns());
  for (auto &owner : owners_)
    for (const auto &firing : owner->runtime->due(turn_stamp)) {
      progressed = true;
      if (journal_.active())
        journal_.append(adapter_->record(firing));
      else
        (void)adapter_->record(firing);
      ++evidence_.timers;
      OwnerApplication application{owner->incremental, {}, owner->runtime->apply(firing)};
      application.linkage.kind = MarketLinkage::Kind::timer;
      application.linkage.applied_ns = monotonic_ns();
      if (firing.channel)
        application.linkage.channel = firing.channel->value();
      settle(*owner, application, sink);
    }
  return progressed;
}

// STOP barrier, reactor stop, bounded drain of queued descriptors, seal.
MarketSeal MarketFeed::stop(const Sink &sink) {
  MarketSeal seal;
  if (!started_ || stopped_) {
    seal.evidence = evidence_;
    return seal;
  }
  io_->request_stop();
  // Drain what the reactor already admitted, bounded by the binding's drain timeout, so a
  // backlog near the stop is consumed by the core rather than abandoned by accident.
  const auto deadline =
      monotonic_ns() + static_cast<std::int64_t>(admission_->binding.timers.drain_timeout_ns);
  while (monotonic_ns() < deadline && turn(admission_->binding.limits.core_batch_descriptors, sink))
    ;
  md::RunBarrier barrier;
  barrier.barrier = CommandId::generated(admission_->binding.producers.back().prefix, 2).value();
  barrier.start = false;
  barrier.reason = "ENGINE_STOP";
  barrier.applied_at = core_stamp(monotonic_ns());
  if (journal_.active())
    journal_.append(adapter_->record(barrier));
  else
    (void)adapter_->record(barrier);
  for (auto &owner : owners_) {
    OwnerApplication application{owner->incremental, {}, owner->runtime->apply(barrier)};
    application.linkage.kind = MarketLinkage::Kind::barrier;
    application.linkage.applied_ns = monotonic_ns();
    settle(*owner, application, sink);
  }
  stopped_ = true;
  seal.io = io_->seal();
  bool loss = false;
  for (const auto &owner : owners_)
    loss = loss || owner->runtime->reducer().known_receipt_loss();
  const auto provisional = md::decide_seal(seal.io.packets, seal.io.success, seal.io.reason, loss,
                                           journal_.active(), journal_.failed());
  seal.verdict = md::seal_journal(journal_, adapter_.get(), provisional);
  seal.evidence = evidence_;
  // After io_->seal(), so a DRAIN_INCOMPLETE the seal recorded is counted too.
  seal.io_faults = io_->fault_summary(md::kRetainedIoFaults);
  seal.releases = io_->release_stats();
  return seal;
}

} // namespace atlas::engine
