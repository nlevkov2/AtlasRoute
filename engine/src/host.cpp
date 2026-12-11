// AtlasRoute engine host. See host.hpp for the composition, readiness and clock rules.
// Ownership: engine host workstream. Core thread for every method below.
#include <algorithm>
#include <atlas/contracts/scenario.hpp>
#include <atlas/engine/host.hpp>
#include <atlas/execution/receiver_bridge.hpp>
#include <atlas/implied/basic_valuation.hpp>
#include <atlas/wire/codec.hpp>
#include <ctime>
#include <fstream>

namespace atlas::engine {
namespace c = atlas::contracts;
namespace ex = atlas::execution;
namespace gw = atlas::order_gateway;
namespace cp = atlas::order_gateway::core_port;
namespace md = atlas::market_data;
namespace im = atlas::implied;
using nlohmann::json;

namespace {
// Bounds of the host's own buffers (bytes).
constexpr std::size_t kJournalQueueBytes = 256u << 20;
constexpr std::size_t kExportQueueBytes = 256u << 20;
// Work per turn on each lane before the next lane is serviced.
constexpr std::size_t kGatewayEventsPerTurn = 256;
constexpr std::size_t kTimersPerTurn = 64;
constexpr std::size_t kWorkerOutputsPerTurn = 16;
// Planner decisions retained for the projection (the export keeps every one).
constexpr std::size_t kRetainedPlannerDecisions = 64;
// Parents whose frozen Pref the projection keeps after they go terminal.
constexpr std::size_t kRetainedParentReferences = 256;
constexpr std::uint32_t kRefreshSlicesPerTurn = 64;
// The plant's lifecycle clock advances at most this often.
constexpr std::int64_t kLifecycleIntervalNs = 100'000'000;
// Receiver batches drained per turn (the readiness cadence is ReadinessDriver's).
constexpr std::uint32_t kMarketRoundsPerTurn = 16;
// Event pumping around the gateway IO host's stop at shutdown.
constexpr std::int64_t kGatewayGraceNs = 500'000'000;

// Channel numbers of a plant's owners, for the export.
json owner_list(const std::vector<ChannelId> &owners) {
  json out = json::array();
  for (const auto &owner : owners)
    out.push_back(owner.value());
  return out;
}

// The run's matcher composition depth: the bound scenario's `native_depth`, loaded and
// validated through the same contracts loader (and support) the simulator uses.
Result<unsigned, std::string> scenario_matching_depth(const std::filesystem::path &bundle_path,
                                                      const SharedContractBundle &shared) {
  using R = Result<unsigned, std::string>;
  const auto &run = shared.configuration;
  if (!run.v2)
    return R::failure("SCENARIO_BINDING: v2 configuration required");
  const auto ref = std::find_if(run.artifacts.begin(), run.artifacts.end(),
                                [](const auto &a) { return a.role == "SCENARIO"; });
  if (ref == run.artifacts.end())
    return R::failure("SCENARIO_BINDING: no bound scenario");
  const auto &catalog = *shared.foundation->catalog;
  contracts::ScenarioSupport support;
  support.metadata_only = true; // topology only: the engine executes no scenario event
  support.instruments = run.v2->instruments;
  for (const auto &stream : run.v2->channels)
    if (std::find(run.v2->publication_channels.begin(), run.v2->publication_channels.end(),
                  stream.channel_id) != run.v2->publication_channels.end())
      support.streams.push_back(stream);
  std::set<EndpointId> endpoints;
  for (const auto &id : run.v2->instruments)
    endpoints.insert(catalog.find(id)->endpoint);
  for (const auto &segment : run.segments)
    if (endpoints.contains(segment.id))
      support.endpoints.push_back(segment.id);
  support.endpoints.push_back(run.broker.id);
  auto loaded = contracts::load_scenario_artifact(bundle_path.parent_path() / ref->path, catalog,
                                                  run, support);
  if (!loaded)
    return R::failure("SCENARIO_BINDING: " + loaded.error().code + " " + loaded.error().path + " " +
                      loaded.error().detail);
  return loaded.value()->native_depth;
}

// Lowercase hex identities of a list of instruments, for the export.
json hex_list(const std::vector<InstrumentId> &ids) {
  json out = json::array();
  for (const auto &id : ids)
    out.push_back(id.hex());
  return out;
}

// Composition chain of a construction for the export, outer recipe first: empty at
// composition depth one or less, one recipe per level from depth two.
json composed_json(const std::vector<std::uint32_t> &chain) { return json(chain); }
json composed_json(const std::vector<RecipeId> &chain) {
  json out = json::array();
  for (const auto &recipe : chain)
    out.push_back(recipe.value());
  return out;
}

// Host CLOCK_REALTIME reading in UTC nanoseconds (the plant's lifecycle clock source).
std::int64_t realtime_ns() {
  timespec ts{};
  clock_gettime(CLOCK_REALTIME, &ts);
  return static_cast<std::int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

const char *run_lifecycle_name(ex::RunLifecycle lifecycle) {
  switch (lifecycle) {
  case ex::RunLifecycle::configured:
    return "CONFIGURED";
  case ex::RunLifecycle::synchronizing:
    return "SYNCHRONIZING";
  case ex::RunLifecycle::ready:
    return "READY";
  case ex::RunLifecycle::running:
    return "RUNNING";
  case ex::RunLifecycle::stopping:
    return "STOPPING";
  case ex::RunLifecycle::draining:
    return "DRAINING";
  case ex::RunLifecycle::sealed:
    return "SEALED";
  case ex::RunLifecycle::failed:
    return "FAILED";
  }
  return "UNKNOWN";
}

const char *parent_lifecycle_name(c::ParentLifecycle lifecycle) {
  switch (lifecycle) {
  case c::ParentLifecycle::active:
    return "ACTIVE";
  case c::ParentLifecycle::pause_requested:
    return "PAUSE_REQUESTED";
  case c::ParentLifecycle::paused:
    return "PAUSED";
  case c::ParentLifecycle::cancel_requested:
    return "CANCEL_REQUESTED";
  case c::ParentLifecycle::terminal:
    return "TERMINAL";
  }
  return "UNKNOWN";
}

const char *outcome_name(c::TerminalOutcome outcome) {
  switch (outcome) {
  case c::TerminalOutcome::filled:
    return "FILLED";
  case c::TerminalOutcome::cancelled_with_residual:
    return "CANCELLED_WITH_RESIDUAL";
  case c::TerminalOutcome::failed_with_residual:
    return "FAILED_WITH_RESIDUAL";
  }
  return "UNKNOWN";
}

const char *child_lifecycle_name(c::ChildLifecycle lifecycle) {
  switch (lifecycle) {
  case c::ChildLifecycle::authorized:
    return "AUTHORIZED";
  case c::ChildLifecycle::queued:
    return "QUEUED";
  case c::ChildLifecycle::submitted:
    return "SUBMITTED";
  case c::ChildLifecycle::working:
    return "WORKING";
  case c::ChildLifecycle::terminal:
    return "TERMINAL";
  }
  return "UNKNOWN";
}

const char *side_name(Side side) { return side == Side::buy ? "BUY" : "SELL"; }

std::string hex(const ContentHash &hash) { return hash_hex(hash); }

// Money as its exact integer coefficient with the currency key (scale is per currency).
json money(const Money &value) {
  return {{"coefficient", value.coefficient}, {"currency", value.unit.value()}};
}

json cut_json(const c::ChannelCut &cut) {
  return {{"channel", cut.channel.value()},
          {"epoch", cut.epoch.value()},
          {"packet", cut.packet.value()},
          {"message", cut.message_ordinal},
          {"event", cut.event_ordinal}};
}

// Engine clock stamp (steady clock, id 3, epoch 1) for schedule fields.
c::ClockStamp stamp(const HostId &host, const BootId &boot, std::int64_t value_ns) {
  c::ClockStamp s;
  s.host = host;
  s.boot = boot;
  s.clock_id = 3;
  s.epoch = ClockEpoch::make(1).value();
  s.domain = c::ClockDomain::local_monotonic;
  s.value_ns = value_ns;
  return s;
}

} // namespace

EngineHost::EngineHost(Options options) : options_(std::move(options)) {}

EngineHost::~EngineHost() {
  // Stop components that own threads even after an aborted run; never seals anything.
  if (worker_)
    worker_->stop();
  if (client_ && io_host_ && started_ && !stopped_) {
    client_->request_shutdown(monotonic_ns());
    io_host_->request_stop();
    (void)io_host_->join(std::chrono::seconds(5));
  }
}

const ex::CoreState &EngineHost::state() const {
  held_root_ = core_->root();
  return *held_root_;
}

// Assemble every component from configuration; any refusal is returned, nothing starts.
Result<std::unique_ptr<EngineHost>, std::string> EngineHost::create(Options options) {
  using Failure = Result<std::unique_ptr<EngineHost>, std::string>;
  std::unique_ptr<EngineHost> host(new EngineHost(std::move(options)));
  auto &self = *host;
  const auto &config = self.options_.config;

  // Bundle, receiver and gateway admission, core policy and initial ledger state: the
  // one derivation journal replay also uses (assembly.hpp), so the two cannot drift.
  auto assembled = assemble_core(config, self.options_.invoked);
  if (!assembled)
    return Failure::failure(assembled.error());
  auto &core = assembled.value();
  self.bundle_ = core.bundle;
  self.catalog_ = core.catalog;
  self.settings_ = core.settings;
  self.policy_ = core.policy;
  self.schedule_ = core.schedule;
  const auto &manifest = self.bundle_->configuration;
  const auto &policy = self.policy_;

  // Only a configuration whose bundle, receiver, gateway, policy and ledger were admitted
  // creates the run directory and its journals. Later refusals below (gateway client,
  // scenario depth, ticker config, Pref) still happen after the journals are opened.
  std::error_code ec;
  std::filesystem::create_directories(self.options_.run_dir, ec);
  if (ec)
    return Failure::failure("RUN_DIR: " + ec.message());
  auto feed =
      MarketFeed::create(std::move(*core.receiver), self.options_.run_dir / "receiver.atjr");
  if (!feed)
    return Failure::failure("RECEIVER: " + feed.error());
  self.feed_ = std::move(feed.value());
  const auto &binding = self.feed_->admission().binding;

  // Gateway client over the shared reactor, permits claimed from the core's table.
  self.permits_ = std::make_unique<ex::PermitTable>();
  self.claimer_ = std::make_unique<gw::integration::CorePermitClaimer>(*self.permits_);
  self.io_host_ = std::make_unique<engine_io::EngineIoHost>();
  auto client = gw::Client::create(self.settings_, *self.io_host_, config.gateway_id_prefix + 1,
                                   self.claimer_.get());
  if (!client)
    return Failure::failure("GATEWAY_CLIENT: " + std::string(gw::reason_name(client.error())));
  self.client_ = std::move(client.value());
  // One clock domain: the adapter compares activation deadlines with the core's clock.
  self.adapter_ = std::make_unique<cp::CorePortAdapter>(*self.client_, *self.settings_,
                                                        [] { return monotonic_ns(); });
  self.port_ = std::make_unique<gw::integration::CoreGatewayPort>(*self.adapter_);
  self.acked_.assign(self.settings_->sessions.size(), 0);

  self.journal_ = std::make_unique<FileCoreJournal>(self.options_.run_dir / "core.atjr", policy.run,
                                                    policy.host, policy.boot, policy.config_hash,
                                                    kJournalQueueBytes);
  // The binding takes a copy of the shared, immutable initial ledger handle.
  ex::RuntimeBinding runtime{policy, core.initial_finance, {}, true};
  self.core_ = std::make_unique<ex::CoreRuntime>(std::move(runtime), self.finance_, *self.port_,
                                                 self.permits_.get(), self.journal_.get(),
                                                 ex::RuntimeMode::live);

  // Ticker plants over the receiver owners' admitted allowlists.
  TickerRunIdentity identity{manifest.run,
                             policy.boot,
                             manifest.config,
                             policy.config_hash,
                             binding.producers.back().producer,
                             self.feed_->admission().resolver->catalog_ref()};
  // The run's matcher composition depth comes from the bound scenario; a configured
  // depth must agree with it, so depth-two rows are never executable against a matcher
  // that does not compose at depth two.
  auto scenario_depth = scenario_matching_depth(config.shared_bundle, *self.bundle_);
  if (!scenario_depth)
    return Failure::failure(scenario_depth.error());
  std::set<std::uint32_t> served;
  for (const auto &ticker : config.tickers) {
    if (ticker.matching_depth && *ticker.matching_depth != scenario_depth.value())
      return Failure::failure(
          "TICKER_CONFIG: matching_depth " + std::to_string(*ticker.matching_depth) +
          " differs from the scenario native_depth " + std::to_string(scenario_depth.value()));
    std::vector<TickerOwnerScope> scopes;
    for (const auto &owner : ticker.owners) {
      const auto scope = self.feed_->scope(ChannelId(owner.owner_channel));
      if (scope.empty())
        return Failure::failure("TICKER_CONFIG: owner " + std::to_string(owner.owner_channel) +
                                " is not a selected receiver owner");
      // One plant per owner: two plants ingesting one owner would hold two copies.
      if (!served.insert(owner.owner_channel).second)
        return Failure::failure("TICKER_CONFIG: owner " + std::to_string(owner.owner_channel) +
                                " is bound to two plants");
      // The layout channel this owner publishes comes from the receiver's admitted
      // native binding; a configured layout_channel is only a cross-check of it.
      const ChannelId channel(owner.owner_channel);
      const auto layout = native_layout_channel(*self.feed_->admission().source, channel);
      const auto effective = layout.value_or(channel).value();
      if (owner.layout_channel != 0 && owner.layout_channel != effective)
        return Failure::failure("TICKER_CONFIG: owner " + std::to_string(owner.owner_channel) +
                                " publishes layout channel " + std::to_string(effective) +
                                ", configured " + std::to_string(owner.layout_channel));
      scopes.push_back({channel, layout, std::vector<InstrumentId>(scope.begin(), scope.end())});
    }
    auto service =
        TickerService::create(self.catalog_, identity, ticker, scopes, scenario_depth.value());
    if (!service)
      return Failure::failure(service.error());
    self.tickers_.push_back(std::move(service.value()));
  }
  // Pref: the catalog admission reference anchor of every instrument the plants compile;
  // an instrument without one refuses startup (no candidate could be priced for it).
  std::vector<TickerService *> plants;
  for (auto &ticker : self.tickers_)
    plants.push_back(ticker.get());
  auto references =
      admission_references(self.catalog_->definitions(), compiled_instruments(plants));
  if (!references)
    return Failure::failure(references.error());
  self.publisher_ = std::make_unique<CandidatePublisher>(config.command_id_prefix + 1,
                                                         std::move(references.value()));
  // An injected factory (tests) wins; otherwise the configured planner.
  PlannerFactory factory = self.options_.planner;
  if (!factory && config.planner == "denomination") {
    auto made = denomination_planner_factory(self.catalog_->definitions());
    if (!made)
      return Failure::failure(made.error());
    factory = std::move(made.value());
  }
  // The planner actually running, exported at run start (an injected one is "injected").
  self.planner_name_ = self.options_.planner ? "injected" : config.planner;
  self.worker_ = std::make_unique<PlannerWorker>(factory ? factory : direct_planner_factory(),
                                                 config.job_lane, config.result_lane);
  self.export_ = std::make_unique<Exporter>(self.options_.run_dir / "events.jsonl",
                                            kExportQueueBytes, config.host_id, config.boot_id);
  return host;
}

// Start the worker, the receiver (sockets bound before the publisher starts) and reactor.
Result<bool, std::string> EngineHost::start() {
  using R = Result<bool, std::string>;
  if (started_)
    return true;
  started_ns_ = monotonic_ns();
  const auto &binding = feed_->admission().binding;
  export_->emit("run.start", started_ns_,
                {{"run", policy_.run.hex()},
                 {"epoch", policy_.epoch.value()},
                 {"config_hash", hex(policy_.config_hash)},
                 {"catalog_hash", hex(policy_.catalog_hash)},
                 {"receiver_effective_hash", hex(binding.effective_hash)},
                 {"startup_policy", static_cast<int>(binding.startup_policy)},
                 {"routes", policy_.routes.size()},
                 {"planner", planner_name_},
                 {"public_channels",
                  [&] {
                    json rows = json::array();
                    for (const auto &channel : policy_.public_channels)
                      rows.push_back(channel.value());
                    return rows;
                  }()},
                 {"sessions", settings_->sessions.size()},
                 {"tickers", tickers_.size()},
                 {"lifecycle_clock", "HOST_CLOCK_REALTIME_UTC"}});
  worker_->start();
  auto started = feed_->start([this](const OwnerApplication &a) { on_market(a); });
  if (!started)
    return R::failure("RECEIVER_START: " + started.error());
  if (!io_host_->start())
    return R::failure("ENGINE_IO_START");
  readiness_hooks_ = readiness_hooks();
  started_ = true;
  return true;
}

bool EngineHost::connect() {
  if (connected_ || !started_)
    return connected_;
  connected_ = client_->start_sessions(monotonic_ns());
  export_->emit("gateway.connect", monotonic_ns(), {{"accepted", connected_}});
  return connected_;
}

// Apply one input at the shared monotonic clock, then the post-commit duties.
ex::CoreDecision EngineHost::apply(ex::CoreInputBody body, ex::Producer producer,
                                   std::int64_t first_byte_ns, std::int64_t final_byte_ns) {
  ex::CoreInput input;
  input.id = CommandId::generated(options_.config.command_id_prefix, ++input_counter_).value();
  input.producer = producer;
  input.owner_sequence = ++owner_sequences_[producer];
  input.admitted_ns = monotonic_ns();
  input.first_byte_ns = first_byte_ns ? first_byte_ns : input.admitted_ns;
  input.final_byte_ns = final_byte_ns ? final_byte_ns : input.admitted_ns;
  input.body = std::move(body);
  auto decision = core_->apply(input);
  after_commit(input, decision);
  return decision;
}

// Gateway ack after every commit, jobs/supersessions to the worker, export.
void EngineHost::after_commit(const ex::CoreInput &input, const ex::CoreDecision &decision) {
  const auto &root = state();
  // Hand every session's applied cursor back to the gateway (reconciliation requires it).
  for (std::size_t slot = 0; slot < settings_->sessions.size(); ++slot) {
    auto row = root.sessions.find(settings_->sessions[slot].key);
    if (row == root.sessions.end())
      continue;
    const auto applied = row->second->applied;
    if (applied > acked_[slot] && client_->ack_applied(static_cast<std::uint8_t>(slot), applied))
      acked_[slot] = applied;
  }
  for (auto &supersession : core_->take_supersessions()) {
    // A job still waiting in the host queue is dropped; the core already moved on.
    std::erase_if(pending_jobs_,
                  [&](const ex::PlanningJobEffect &job) { return job.job.id == supersession.job; });
    (void)worker_->supersede(supersession);
    export_->emit("job.superseded", input.admitted_ns, {{"job", supersession.job.hex()}});
  }
  for (auto &job : core_->take_jobs()) {
    export_->emit("job.dispatched", input.admitted_ns,
                  {{"job", job.job.id.hex()},
                   {"parent", job.job.parent.hex()},
                   {"grant", job.job.grant.id.hex()},
                   {"grant_amount", exact(job.job.grant.amount.amount)},
                   {"actions", job.job.actions.size()},
                   {"action_rows", dispatched_actions(job.job)},
                   {"lease", job.context.lease_generation}});
    pending_jobs_.push_back(std::move(job));
  }
  while (!pending_jobs_.empty() && worker_->submit(pending_jobs_.front()))
    pending_jobs_.pop_front();
  for (auto &outcome : core_->take_outcomes())
    outcomes_.push_back(std::move(outcome));
  const char *producer = "";
  switch (input.producer) {
  case ex::Producer::api:
    producer = "API";
    break;
  case ex::Producer::io_private:
    producer = "IO_PRIVATE";
    break;
  case ex::Producer::io_safety:
    producer = "IO_SAFETY";
    break;
  case ex::Producer::worker:
    producer = "WORKER";
    break;
  case ex::Producer::core_internal:
    producer = "CORE_INTERNAL";
    break;
  case ex::Producer::timer:
    producer = "TIMER";
    break;
  case ex::Producer::market:
    producer = "MARKET";
    break;
  case ex::Producer::admin:
    producer = "ADMIN";
    break;
  }
  // Market inputs that change nothing are frequent; only material decisions are exported.
  if (input.producer != ex::Producer::market || decision.kind != ex::DecisionKind::committed ||
      !decision.effects.empty() || std::holds_alternative<ex::MarketUpdate>(input.body)) {
    json body = {{"input", input.id.hex()},
                 {"producer", producer},
                 {"owner_sequence", input.owner_sequence},
                 {"first_byte_ns", input.first_byte_ns},
                 {"final_byte_ns", input.final_byte_ns},
                 {"admission", decision.admission},
                 {"commit", decision.commit},
                 {"decision", ex::decision_name(decision.kind)},
                 {"code", decision.code},
                 {"finance_revision", decision.finance_revision},
                 {"state_digest", hex(decision.state_digest)},
                 {"effects", decision.effects.size()}};
    if (const auto *update = std::get_if<ex::MarketUpdate>(&input.body)) {
      json cuts = json::array(), candidates = json::array(), invalidated = json::array();
      for (const auto &cut : update->committed_cuts)
        cuts.push_back(cut_json(cut));
      for (const auto &view : update->candidates)
        candidates.push_back({{"target", view.target.hex()},
                              {"side", side_name(view.side)},
                              {"limit", view.limit.coefficient},
                              {"quantum", c::native_steps(view.target_quantum)},
                              {"maximum_bundles", view.maximum_bundles.value()},
                              {"progress", exact(view.delivered_progress.amount)},
                              {"friction", money(view.predicted_friction)},
                              {"conflict", view.conflict.hex()},
                              {"kind", static_cast<int>(view.kind)},
                              {"recipe", view.recipe ? view.recipe->value() : 0u},
                              {"composition_depth", view.composition_depth},
                              {"composed", composed_json(view.composed_recipes)}});
      for (const auto &target : update->invalidated)
        invalidated.push_back(target.hex());
      json withdrawn = json::array();
      for (const auto &key : update->withdrawn)
        withdrawn.push_back({{"target", key.target.hex()},
                             {"side", side_name(key.side)},
                             {"kind", static_cast<int>(key.kind)},
                             {"recipe", key.recipe},
                             {"composition_depth", key.composition_depth},
                             {"composed", composed_json(key.composed)}});
      body["market"] = {{"cuts", cuts},
                        {"candidates", candidates},
                        {"invalidated", invalidated},
                        {"withdrawn", withdrawn}};
      if (cuts.empty() && candidates.empty() && invalidated.empty() && withdrawn.empty())
        body.erase("market");
      // Pure cut updates are exported as part of the market event; skip the decision line.
      if (candidates.empty() && invalidated.empty() && withdrawn.empty() &&
          decision.effects.empty() && decision.kind == ex::DecisionKind::committed)
        goto events;
    }
    export_->emit("core.decision", input.admitted_ns, std::move(body));
  }
events:
  // Public core events (parent/child/wave/grant lifecycle) in core order.
  // Only events newer than the last exported one, found from the back (bounded deque).
  auto first = root.events.end();
  while (first != root.events.begin() && std::prev(first)->sequence > exported_events_)
    --first;
  for (auto it = first; it != root.events.end(); ++it) {
    const auto &event = *it;
    exported_events_ = event.sequence;
    json body = {{"sequence", event.sequence},
                 {"cut", event.cut},
                 {"event", event.kind},
                 {"detail", event.detail},
                 {"input", input.id.hex()}};
    if (event.parent)
      body["parent"] = event.parent->hex();
    if (event.child)
      body["child"] = event.child->hex();
    export_->emit("core.event", input.admitted_ns, std::move(body));
  }
  candidates_dirty_ = true;
  holds_dirty_ = true;
  // A failed durable writer is a material evidence loss: the core fences dispatch.
  if ((journal_->failed() || export_->failed()) && !state().writer_failed)
    apply(ex::AdminInput{ex::AdminKind::writer_failure, {}, 0, "ENGINE_WRITER_FAILURE"},
          ex::Producer::admin);
}

// One committed receiver application: plant first (withdrawal before publication), then
// the core's public cut/withdrawal input, then the export line. The owner's retained
// withdrawal (gates/books `withdrawal`) is updated before any of them.
void EngineHost::on_market(const OwnerApplication &application) {
  const auto *runtime = feed_->runtime(application.owner);
  // Retain why the owner is unavailable after this application (read-only; see
  // update_owner_unavailability). The receiver has already applied the input, so its
  // store shows the final availability; recording first means nothing below (core
  // inputs, exports) can observe a record that lags the store.
  update_owner_unavailability(
      unavailable_, application.owner, application.output.reducer.invalidations,
      application.linkage.applied_ns, owner_gate_holds(runtime ? &runtime->store() : nullptr));
  for (auto &ticker : tickers_)
    if (ticker->serves(application.owner) && runtime) {
      (void)ticker->on_receiver(CoreSeq::make(++plant_sequence_).value(), application,
                                runtime->store());
      plants_dirty_ = true;
    }
  const auto &output = application.output;
  // Instrument-scoped withdrawals lose book state that only a recovery restores; an
  // owner-wide withdrawal is already handled by owner availability. A successful
  // recovery result is applied first, since it may precede new withdrawals in one input.
  for (const auto &result : output.results)
    if (result.result == md::RecoveryResultKind::ok)
      publisher_->release_owner(application.owner);
  for (const auto &change : output.reducer.invalidations)
    if (!change.instruments.empty()) {
      publisher_->quarantine(application.owner, change.instruments);
      export_->emit("candidate.quarantine", monotonic_ns(),
                    {{"owner", application.owner.value()},
                     {"reason", change.reason},
                     {"instruments", hex_list(change.instruments)}});
    }
  if (auto update = ex::market_update_from(output, feed_->scope(application.owner))) {
    publisher_->forget(update->invalidated);
    apply(std::move(*update), ex::Producer::market, application.linkage.first_byte_ns,
          application.linkage.final_byte_ns);
  }
  if (output.reducer.commits.empty() && output.reducer.invalidations.empty() &&
      output.reducer.availability_generations.empty())
    return;
  const auto &linkage = application.linkage;
  json body = {{"owner", application.owner.value()},
               {"linkage_kind", static_cast<int>(linkage.kind)},
               {"channel", linkage.channel},
               {"channel_epoch", linkage.channel_epoch},
               {"path", linkage.path},
               {"receive_ordinal", linkage.receive_ordinal},
               {"observation", linkage.observation},
               {"receiver_input_ordinal", linkage.receiver_input_ordinal},
               {"first_byte_ns", linkage.first_byte_ns},
               {"final_byte_ns", linkage.final_byte_ns},
               {"commits", output.reducer.commits.size()},
               {"invalidations", output.reducer.invalidations.size()}};
  if (linkage.packet_sequence)
    body["packet_sequence"] = *linkage.packet_sequence;
  // Publisher SendingTime: a source-clock label, never compared with engine time.
  if (linkage.sending_time_ns)
    body["source_sending_time"] = {{"clock", "PUBLISHER_SENDING_TIME"},
                                   {"value_ns", *linkage.sending_time_ns}};
  if (!output.reducer.commits.empty()) {
    const auto &generation = *output.reducer.commits.back();
    body["cut"] = cut_json(generation.cut);
    body["lineage"] = generation.lineage_epoch;
    body["available"] = generation.available;
    body["changed_views"] = generation.changed_views.size();
  }
  for (const auto &change : output.reducer.invalidations)
    body["withdrawal_reason"] = change.reason;
  // The receiver's unrecovered gaps after this application (empty when healthy): why a
  // withdrawn book stays unavailable after the withdrawal line itself. Read-only.
  body["unrecovered_gaps"] =
      runtime ? unrecovered_gaps_json(runtime->reducer().unrecovered_gaps()) : json::array();
  export_->emit("market.commit", linkage.applied_ns, std::move(body));
}

// Export one planner explanation and retain it (bounded) for the projection: the chosen
// plan, every retained alternative in objective order with exact progress (rational in
// the parent basis) and exact Money friction, each action's note and the deferred inputs.
void EngineHost::on_planner_decision(const PlannerDecision &decision) {
  const auto selected = [](const std::vector<c::SelectedAction> &actions) {
    json out = json::array();
    for (const auto &action : actions)
      out.push_back({{"ordinal", action.action_ordinal}, {"bundles", action.bundles.value()}});
    return out;
  };
  const auto &diagnostics = decision.diagnostics;
  json alternatives = json::array();
  for (std::size_t rank = 0; rank < diagnostics.alternatives.size(); ++rank) {
    const auto &alternative = diagnostics.alternatives[rank];
    alternatives.push_back({{"rank", rank},
                            {"selected", selected(alternative.selected)},
                            {"progress", exact(alternative.progress)},
                            {"friction", money(alternative.friction)}});
  }
  json notes = json::array();
  for (const auto &note : diagnostics.actions)
    notes.push_back(
        {{"ordinal", note.ordinal}, {"code", note.code}, {"upper_bundles", note.upper_bundles}});
  json body = {{"job", decision.job.hex()},
               {"lease_generation", decision.lease_generation},
               {"status", static_cast<int>(diagnostics.result.status)},
               {"selected", selected(diagnostics.result.selected)},
               {"progress", exact(diagnostics.result.predicted_progress.amount)},
               {"friction", money(diagnostics.result.predicted_friction)},
               {"alternatives", alternatives},
               {"actions", notes},
               {"deferred", diagnostics.deferred}};
  planner_decisions_.push_back(body);
  if (planner_decisions_.size() > kRetainedPlannerDecisions)
    planner_decisions_.pop_front();
  export_->emit("planner.decision", monotonic_ns(), std::move(body));
}

// Project parents through the plants; withdrawals and installations as separate inputs.
void EngineHost::publish_candidates() {
  std::vector<TickerService *> plants;
  for (auto &ticker : tickers_)
    plants.push_back(ticker.get());
  for (auto &update : publisher_->update(plants, state()))
    apply(std::move(update), ex::Producer::market);
  // Pref of every newly projected parent: exported once and kept in the projection after
  // the parent goes terminal (bounded, oldest dropped).
  for (const auto &parent : publisher_->take_frozen()) {
    const auto *prices = publisher_->references(parent);
    if (!prices)
      continue;
    json rows = json::array();
    for (const auto &price : *prices)
      rows.push_back({{"instrument", price.instrument.hex()}, {"quote", exact(price.quote_units)}});
    json body = {
        {"parent", parent.hex()}, {"source", "CATALOG_ADMISSION_REFERENCE"}, {"references", rows}};
    parent_references_.push_back(body);
    if (parent_references_.size() > kRetainedParentReferences)
      parent_references_.pop_front();
    export_->emit("parent.references", monotonic_ns(), std::move(body));
  }
}

// Committed source holds of every unreconciled wave, installed when they change.
void EngineHost::publish_holds() {
  const auto &root = state();
  std::string signature;
  implied::HoldOverlay overlay;
  overlay.run = policy_.run;
  overlay.catalog = catalog_->definitions().epoch;
  for (const auto &[id, wave] : root.waves) {
    if (wave->state == c::WaveReconciliation::reconciled)
      continue;
    signature += id.hex() + ":" + std::to_string(static_cast<int>(wave->state)) + ";";
    overlay.holds.insert(overlay.holds.end(), wave->holds.begin(), wave->holds.end());
  }
  if (signature == hold_signature_)
    return;
  hold_signature_ = signature;
  overlay.revision = ++hold_revision_;
  for (auto &ticker : tickers_) {
    const auto effects = ticker->on_holds(CoreSeq::make(++plant_sequence_).value(), overlay);
    export_->emit("ticker.holds", monotonic_ns(),
                  {{"owners", owner_list(ticker->owners())},
                   {"revision", overlay.revision},
                   {"holds", overlay.holds.size()},
                   {"reason", static_cast<int>(effects.reason)}});
  }
  candidates_dirty_ = true;
}

// Every readiness gate's structured input at this moment (see GateInputs). Read-only.
GateInputs EngineHost::gate_inputs() const {
  const auto &root = state();
  GateInputs inputs;
  for (const auto owner : feed_->owners()) {
    const auto *runtime = feed_->runtime(owner);
    inputs.owners.push_back({owner, owner_gate_holds(runtime ? &runtime->store() : nullptr)});
  }
  for (const auto &ticker : tickers_)
    inputs.plants_published.push_back(ticker->plant().current().publication_revision != 0);
  for (std::size_t slot = 0; slot < settings_->sessions.size(); ++slot) {
    GateInputs::Session session;
    session.slot = slot;
    auto row = root.sessions.find(settings_->sessions[slot].key);
    if (row != root.sessions.end()) {
      session.known = true;
      session.core_ready = row->second->ready;
      session.frozen = row->second->frozen;
      session.gap = row->second->gap;
    }
    session.gateway_ready_new =
        client_->session_state(static_cast<std::uint8_t>(slot)) == gw::SessionState::ready_new;
    inputs.sessions.push_back(session);
  }
  inputs.account_fenced = root.account_fenced;
  inputs.journal_ok = !journal_->failed();
  inputs.export_ok = !export_->failed();
  inputs.lifecycle = root.lifecycle;
  return inputs;
}

// Every gate's current state: one `markets` row per receiver owner (market_gate_row, with
// its retained unavailability record), plants, sessions (with the core's `frozen`/`gap`),
// writers, lifecycle and the readiness summary (compose_gates). Read-only.
json EngineHost::gates() const {
  const auto &root = state();
  json markets = json::array(), plants = json::array(), sessions = json::array();
  for (const auto owner : feed_->owners()) {
    const auto *runtime = feed_->runtime(owner);
    markets.push_back(market_gate_row(owner, runtime ? &runtime->store() : nullptr,
                                      runtime ? &runtime->reducer() : nullptr,
                                      unavailability(owner)));
  }
  for (const auto &ticker : tickers_)
    plants.push_back({{"owners", owner_list(ticker->owners())},
                      {"selection", ticker->selection()},
                      {"matching_depth", ticker->matching_depth()},
                      {"publication_revision", ticker->plant().current().publication_revision},
                      {"direct_rows", ticker->plant().current().direct.size()}});
  for (std::size_t slot = 0; slot < settings_->sessions.size(); ++slot) {
    const auto &session = settings_->sessions[slot];
    auto row = root.sessions.find(session.key);
    sessions.push_back({{"slot", slot},
                        {"endpoint", session.endpoint},
                        {"gateway", gw::session_state_name(
                                        client_->session_state(static_cast<std::uint8_t>(slot)))},
                        {"core_ready", row != root.sessions.end() && row->second->ready},
                        // The core's own session gate parts (startup readiness reads them).
                        {"frozen", row != root.sessions.end() && row->second->frozen},
                        {"gap", row != root.sessions.end() && row->second->gap},
                        {"applied", row != root.sessions.end() ? row->second->applied : 0},
                        {"acked", acked_[slot]}});
  }
  return compose_gates(std::move(markets), std::move(plants), std::move(sessions), gate_inputs(),
                       readiness_.reached_running());
}

// Live readiness of this host (live_trading_ready over the current gate inputs).
bool EngineHost::trading_ready() const {
  // Short-circuit before RUNNING: gate_inputs walks every owner and session.
  return readiness_.reached_running() && live_trading_ready(true, gate_inputs());
}

// The driver's view of this host: gates, gate inputs, the core's READY/RUNNING inputs
// (never forced: the core decides) and the two readiness export lines.
ReadinessDriver::Hooks EngineHost::readiness_hooks() {
  ReadinessDriver::Hooks hooks;
  hooks.snapshot = [this] { return gates(); };
  hooks.inputs = [this] { return gate_inputs(); };
  hooks.start_running = [this]() -> std::optional<bool> {
    auto ready = apply(ex::AdminInput{ex::AdminKind::ready, {}, 0, "ENGINE_GATES_HELD"},
                       ex::Producer::admin);
    if (ready.kind != ex::DecisionKind::committed)
      return std::nullopt;
    auto running = apply(ex::AdminInput{ex::AdminKind::start_running, {}, 0, "ENGINE_GATES_HELD"},
                         ex::Producer::admin);
    return running.kind == ex::DecisionKind::committed;
  };
  hooks.emit_gates = [this](std::int64_t now, const json &snapshot) {
    export_->emit("readiness.gates", now, snapshot);
  };
  hooks.emit_running = [this](bool running) {
    export_->emit("readiness.running", monotonic_ns(), {{"running", running}});
  };
  return hooks;
}

// Each job action by ordinal, so planner.decision ordinals resolve from the export.
json EngineHost::dispatched_actions(const c::PlanningJob &job) const {
  json rows = json::array();
  for (std::size_t ordinal = 0; ordinal < job.actions.size(); ++ordinal) {
    const auto &action = job.actions[ordinal];
    rows.push_back({{"ordinal", ordinal},
                    {"target", action.target.hex()},
                    {"side", side_name(action.side)},
                    {"kind", static_cast<int>(action.kind)},
                    {"recipe", action.recipe ? action.recipe->value() : 0u},
                    {"composition_depth", action.composition_depth},
                    {"composed", composed_json(action.composed_recipes)},
                    {"limit", action.limit.coefficient},
                    {"quantum", c::native_steps(action.target_quantum)},
                    {"maximum_bundles", action.maximum_bundles.value()},
                    {"progress", exact(action.delivered_progress.amount)},
                    {"friction", money(action.predicted_friction)}});
  }
  return rows;
}

namespace {
// Typed child id of a wire identity; none when zero or invalid.
std::optional<ChildId> wire_child(const wire::Id &bytes) {
  if (bytes == wire::Id{})
    return std::nullopt;
  auto parsed = ChildId::parse(id_hex(bytes));
  return parsed ? std::optional<ChildId>(parsed.value()) : std::nullopt;
}

// Child of the economic group `fragment` completes against the core's pending parts:
// none when the group stays incomplete, the slot is already filled or it does not decode.
// The core posts a completed group to the group's own child, so that is the child read.
std::optional<ChildId> completed_group_child(const ex::CoreState &state,
                                             const wire::ExecutionFragment &fragment) {
  wire::Bytes whole;
  if (fragment.fragment_count == 1 && fragment.fragment_index == 0) {
    whole = fragment.fragment.value;
  } else {
    auto execution = ExecutionId::parse(id_hex(fragment.execution_id));
    if (!execution)
      return std::nullopt;
    auto found = state.fragments.find(execution.value());
    if (found == state.fragments.end() || found->second.parts.size() != fragment.fragment_count ||
        fragment.fragment_index >= fragment.fragment_count)
      return std::nullopt;
    const auto &parts = found->second.parts;
    for (std::size_t i = 0; i < parts.size(); ++i) {
      const bool own = i == fragment.fragment_index;
      if (own == parts[i].has_value())
        return std::nullopt; // own slot already filled, or another part still missing
      const auto &part = own ? fragment.fragment.value : *parts[i];
      whole.insert(whole.end(), part.begin(), part.end());
    }
  }
  auto group = wire::decode_group(whole);
  if (!group || group.consumed != whole.size())
    return std::nullopt;
  return wire_child(group.frame->child_id);
}
} // namespace

// Identity of a gateway-originated input before it is applied: the session and payload
// child of a report frame (decoded from the exact bytes the core decodes), or the
// activation of a transport outcome. A frame that does not decode whole, or carries a
// non-report payload, names only its session (no child); every other CoreInputBody
// alternative (not gateway-originated) names nothing.
GatewayInputIdentity gateway_input_identity(const ex::CoreState &state,
                                            const ex::CoreInputBody &body) {
  GatewayInputIdentity identity;
  if (const auto *input = std::get_if<ex::GatewayInputV1>(&body)) {
    identity.session = input->session;
    auto decoded = wire::decode_gateway(input->frame);
    if (!decoded || decoded.consumed != input->frame.size())
      return identity;
    std::visit(
        [&](const auto &payload) {
          using T = std::decay_t<decltype(payload)>;
          if constexpr (std::is_same_v<T, wire::OrderReport> ||
                        std::is_same_v<T, wire::Correction> ||
                        std::is_same_v<T, wire::PublicationFence>)
            identity.claimed = wire_child(payload.child_id);
          else if constexpr (std::is_same_v<T, wire::Reject>) {
            if (payload.child_id)
              identity.claimed = wire_child(*payload.child_id);
          } else if constexpr (std::is_same_v<T, wire::ExecutionFragment>)
            identity.claimed = completed_group_child(state, payload);
        },
        decoded.frame->payload);
  } else if (const auto *observed = std::get_if<ex::TransportObserved>(&body)) {
    identity.activation = observed->activation;
  }
  return identity;
}

// The child the core accepted one gateway input as. Accepted means committed, or a
// duplicate the core matched to history it already applied (a repeated report, fence or
// execution); a frame the core only buffered has not been applied yet.
std::optional<ChildId> core_input_child(const ex::CoreState &state,
                                        const GatewayInputIdentity &identity,
                                        const ex::CoreDecision &decision) {
  const bool accepted = (decision.kind == ex::DecisionKind::committed ||
                         decision.kind == ex::DecisionKind::duplicate) &&
                        decision.code != "BUFFERED" && decision.code != "DUPLICATE_BUFFERED_REPORT";
  if (!accepted)
    return std::nullopt;
  if (identity.session && identity.claimed) {
    auto child = state.children.find(*identity.claimed);
    if (child != state.children.end() &&
        ex::same_session(child->second->session, *identity.session))
      return identity.claimed;
    return std::nullopt;
  }
  if (identity.activation) {
    auto activation = state.activations.find(*identity.activation);
    if (activation != state.activations.end() && state.children.contains(activation->second.child))
      return activation->second.child;
  }
  return std::nullopt;
}

// The single child the inputs of one gateway event resolved to; "" for none or several.
std::string resolved_child_hex(std::span<const std::optional<ChildId>> children) {
  std::set<std::string> named;
  for (const auto &child : children)
    if (child)
      named.insert(child->hex());
  return named.size() == 1 ? *named.begin() : std::string();
}

// Receiver gaps as export JSON, in discard order (see host.hpp).
json unrecovered_gaps_json(std::span<const UnrecoveredGap> gaps) {
  json out = json::array();
  for (const auto &gap : gaps)
    out.push_back({{"instrument", gap.instrument ? json(gap.instrument->hex()) : json()},
                   {"packet", gap.packet},
                   {"reason", gap.reason}});
  return out;
}

// The gap reason that applies to one instrument's book (see host.hpp).
std::optional<std::string> unrecovered_gap_reason(std::span<const UnrecoveredGap> gaps,
                                                  const InstrumentId &instrument) {
  for (const auto &gap : gaps)
    if (!gap.instrument || *gap.instrument == instrument)
      return gap.reason;
  return std::nullopt;
}

// Stable name of a receiver synchronization state (see host.hpp).
const char *synchronization_state_name(c::SynchronizationState state) noexcept {
  switch (state) {
  case c::SynchronizationState::unsynchronized:
    return "UNSYNCHRONIZED";
  case c::SynchronizationState::live:
    return "LIVE";
  case c::SynchronizationState::gap_detected:
    return "GAP_DETECTED";
  case c::SynchronizationState::snapshot_pending:
    return "SNAPSHOT_PENDING";
  case c::SynchronizationState::applying_successors:
    return "APPLYING_SUCCESSORS";
  case c::SynchronizationState::failed:
    return "FAILED";
  }
  return "UNKNOWN";
}

// Severity rank of a synchronization state (see host.hpp).
int synchronization_severity(c::SynchronizationState state) noexcept {
  switch (state) {
  case c::SynchronizationState::live:
    return 0;
  case c::SynchronizationState::applying_successors:
    return 1;
  case c::SynchronizationState::snapshot_pending:
    return 2;
  case c::SynchronizationState::gap_detected:
    return 3;
  case c::SynchronizationState::unsynchronized:
    return 4;
  case c::SynchronizationState::failed:
    return 5;
  }
  return 6;
}

// The owner's unavailability record after one receiver application (see host.hpp).
std::optional<OwnerUnavailability>
next_owner_unavailability(std::optional<OwnerUnavailability> retained,
                          std::span<const md::AvailabilityChange> invalidations,
                          std::int64_t applied_ns, bool available) {
  // Availability after the whole application wins: an input that withdrew and then
  // restored the owner leaves nothing to explain.
  if (available)
    return std::nullopt;
  // The receiver appends changes in publication order: the first one of an owner with no
  // record is the cause, the last one is the state the application left.
  for (const auto &change : invalidations) {
    const OwnerWithdrawal withdrawal{change.reason, applied_ns, change.synchronization};
    if (!retained) {
      retained = OwnerUnavailability{withdrawal, withdrawal, change.synchronization};
      continue;
    }
    retained->latest = withdrawal;
    if (synchronization_severity(change.synchronization) >
        synchronization_severity(retained->worst))
      retained->worst = change.synchronization;
  }
  return retained;
}

// The host's per-owner records after one receiver application (see host.hpp).
void update_owner_unavailability(std::map<ChannelId, OwnerUnavailability> &records, ChannelId owner,
                                 std::span<const md::AvailabilityChange> invalidations,
                                 std::int64_t applied_ns, bool available) {
  std::optional<OwnerUnavailability> retained;
  if (const auto found = records.find(owner); found != records.end())
    retained = found->second;
  auto next = next_owner_unavailability(std::move(retained), invalidations, applied_ns, available);
  if (next)
    records[owner] = std::move(*next);
  else
    records.erase(owner);
}

// Export form of one withdrawal (see host.hpp).
json owner_withdrawal_json(const std::optional<OwnerWithdrawal> &withdrawal) {
  if (!withdrawal)
    return json();
  return {{"reason", withdrawal->reason},
          {"applied_ns", withdrawal->applied_ns},
          // The scope of `applied_ns`: the export header's `t_ns` clock.
          {"clock", "LOCAL_MONOTONIC"},
          {"synchronization_state", synchronization_state_name(withdrawal->synchronization)}};
}

// The market gate of one owner (see host.hpp).
bool owner_gate_holds(const md::BookStore *store) noexcept { return store && store->available(); }

// One receiver owner's readiness `markets` row (see host.hpp).
json market_gate_row(ChannelId owner, const md::BookStore *store,
                     const md::ReceiverReducer *reducer,
                     const std::optional<OwnerUnavailability> &unavailability) {
  const auto generation = store ? store->current() : nullptr;
  const auto field = [&](OwnerWithdrawal OwnerUnavailability::*member) {
    return unavailability ? owner_withdrawal_json((*unavailability).*member) : json();
  };
  return {{"owner", owner.value()},
          {"available", owner_gate_holds(store)},
          {"validity", generation ? static_cast<int>(generation->validity) : 0},
          {"synchronization", generation ? static_cast<int>(generation->synchronization) : 0},
          {"synchronization_state",
           generation ? synchronization_state_name(generation->synchronization) : "NONE"},
          {"cut", generation ? cut_json(generation->cut) : json()},
          // Why the owner cannot become available yet, if a discarded event caused it.
          {"unrecovered_gaps",
           reducer ? unrecovered_gaps_json(reducer->unrecovered_gaps()) : json::array()},
          // Why the owner is unavailable when no discarded event explains it (e.g. a
          // recovery that ended RECOVERY_EXHAUSTED): the latest withdrawal, the first one
          // since the owner was last available, and the worst state; null while available.
          {"withdrawal", field(&OwnerUnavailability::latest)},
          {"cause", field(&OwnerUnavailability::cause)},
          {"worst_synchronization_state",
           unavailability ? json(synchronization_state_name(unavailability->worst)) : json()}};
}

// One receiver owner's book rows (see host.hpp). A book under an unrecovered receiver
// gap carries the gap's reason and is listed even with no level: its emptiness is not a
// proven empty book. A withdrawal does not by itself list a row.
json owner_book_rows(ChannelId owner, const md::BookStore *store,
                     const md::ReceiverReducer *reducer,
                     const std::optional<OwnerUnavailability> &unavailability) {
  json rows = json::array();
  const auto generation = store ? store->current() : nullptr;
  if (!generation)
    return rows;
  const std::vector<UnrecoveredGap> no_gaps;
  const auto &gaps = reducer ? reducer->unrecovered_gaps() : no_gaps;
  // The owner's withdrawal records, rendered as on its market_gate_row and repeated on
  // each of its rows: a withdrawn owner keeps its last depth diagnostically, so listed
  // levels alone would not show that they are stale.
  const auto field = [&](OwnerWithdrawal OwnerUnavailability::*member) {
    return unavailability ? owner_withdrawal_json((*unavailability).*member) : json();
  };
  const auto withdrawn = field(&OwnerUnavailability::latest);
  const auto cause = field(&OwnerUnavailability::cause);
  for (const auto &instrument : generation->instruments) {
    const auto gap = unrecovered_gap_reason(gaps, instrument.instrument);
    json sides = json::array();
    for (const auto &side : instrument.sides) {
      json levels = json::array();
      for (const auto &level : side.levels.values())
        levels.push_back({{"price", level.price.coefficient}, {"quantity", level.quantity}});
      if (levels.empty())
        continue;
      sides.push_back({{"domain", static_cast<int>(side.domain)},
                       {"side", side_name(side.side)},
                       {"levels", levels}});
    }
    if (sides.empty() && !gap)
      continue;
    json row = {{"owner", owner.value()},
                {"instrument", instrument.instrument.hex()},
                {"validity", static_cast<int>(instrument.validity)},
                {"synchronization_state", synchronization_state_name(instrument.synchronization)},
                {"cut", cut_json(generation->cut)},
                {"sides", sides},
                {"withdrawal", withdrawn},
                {"cause", cause}};
    if (gap)
      row["unrecovered_gap"] = *gap;
    rows.push_back(std::move(row));
  }
  return rows;
}

// The receiver I/O fault fields of status and receiver_seal (see host.hpp).
json io_fault_fields(const md::IoFaultSummary &faults) {
  json counts = json::object();
  for (std::size_t index = 0; index < faults.counts.size(); ++index) {
    const auto error = static_cast<md::IoError>(index);
    // NONE is never recorded; it appears only if it somehow was, so the counts always
    // sum to the total.
    if (error == md::IoError::none && faults.counts[index] == 0)
      continue;
    counts[md::io_error_name(error)] = faults.counts[index];
  }
  json rows = json::array();
  for (std::size_t i = 0; i < faults.first.size() && i < kExportedIoFaults; ++i) {
    const auto &fault = faults.first[i];
    rows.push_back({{"error", md::io_error_name(fault.error)},
                    {"detail", fault.detail},
                    {"channel", fault.channel ? json(fault.channel->value()) : json()},
                    {"loss_generation", fault.loss_generation}});
  }
  return {{"io_fault_count", faults.total},
          {"io_fault_counts", std::move(counts)},
          {"io_faults", std::move(rows)}};
}

// run.json's receiver_seal block (see host.hpp).
json receiver_seal_json(const MarketSeal &seal) {
  json body = {{"success", seal.verdict.success},
               {"reason", seal.verdict.reason},
               {"packets", seal.io.packets},
               // Releases the core had to defer during the run; any not completed by
               // the seal is a SLOT_LEAKED fault in the counts below.
               {"releases_deferred", seal.releases.deferred}};
  body.update(io_fault_fields(seal.io_faults));
  return body;
}

// Every gate failing now, in the documented order (see host.hpp).
std::vector<std::string> failed_gates(const GateInputs &inputs) {
  std::vector<std::string> failed;
  for (const auto &owner : inputs.owners)
    if (!owner.holds)
      failed.push_back("owner:" + std::to_string(owner.owner.value()));
  for (std::size_t index = 0; index < inputs.plants_published.size(); ++index)
    if (!inputs.plants_published[index])
      failed.push_back("plant:" + std::to_string(index));
  for (const auto &session : inputs.sessions) {
    const auto prefix = "session:" + std::to_string(session.slot) + ":";
    // A session the core has no row for has no ready/frozen/gap parts to report.
    if (!session.known)
      failed.push_back(prefix + "missing");
    else {
      if (!session.core_ready)
        failed.push_back(prefix + "not_ready");
      if (session.frozen)
        failed.push_back(prefix + "frozen");
      if (session.gap)
        failed.push_back(prefix + "gap");
    }
    if (!session.gateway_ready_new)
      failed.push_back(prefix + "gateway");
  }
  // The fence latches for the rest of the run (this delivery has no account recovery path;
  // account-snapshot recovery is excluded scope) and refuses every submission, so it fails
  // readiness (fail closed) even though no owner, session or writer is broken.
  if (inputs.account_fenced)
    failed.push_back("account:fenced");
  if (!inputs.journal_ok)
    failed.push_back("writer:journal");
  if (!inputs.export_ok)
    failed.push_back("writer:events");
  if (inputs.lifecycle != ex::RunLifecycle::running)
    failed.push_back("lifecycle");
  return failed;
}

// The startup rule: every gate but the lifecycle holds (see host.hpp).
bool startup_gates_hold(const GateInputs &inputs) {
  const auto failed = failed_gates(inputs);
  return std::all_of(failed.begin(), failed.end(),
                     [](const std::string &gate) { return gate == "lifecycle"; });
}

// Live readiness (see host.hpp).
bool live_trading_ready(bool reached_running, const GateInputs &inputs) {
  return reached_running && failed_gates(inputs).empty();
}

// Owners whose market gate does not hold, in owner order (see host.hpp).
json failed_required_owners(const GateInputs &inputs) {
  json failed = json::array();
  for (const auto &owner : inputs.owners)
    if (!owner.holds)
      failed.push_back(owner.owner.value());
  return failed;
}

// The gates snapshot from its rows and inputs (see host.hpp).
json compose_gates(json markets, json tickers, json sessions, const GateInputs &inputs,
                   bool reached_running) {
  return {{"markets", std::move(markets)},
          {"tickers", std::move(tickers)},
          {"sessions", std::move(sessions)},
          {"writers_ok", inputs.journal_ok && inputs.export_ok},
          {"lifecycle", run_lifecycle_name(inputs.lifecycle)},
          {"trading_ready", live_trading_ready(reached_running, inputs)},
          {"reached_running", reached_running},
          {"failed_required_owners", failed_required_owners(inputs)},
          {"failed_gates", failed_gates(inputs)}};
}

// The projection.json document (see host.hpp).
json projection_document(json projection, json books, const json &gates) {
  return {{"projection", std::move(projection)},
          {"books", std::move(books)},
          {"markets", gates.at("markets")}};
}

// Change signature of a gates snapshot (see host.hpp).
std::string readiness_signature(const json &gates) {
  auto stable = gates;
  // The plants republish on every lifecycle tick; only "has published" matters.
  for (auto &ticker : stable["tickers"])
    ticker["publication_revision"] = ticker["publication_revision"].get<std::uint64_t>() > 0;
  // Before RUNNING the signature is otherwise the whole snapshot, as it always was.
  if (!stable.value("reached_running", false))
    return stable.dump();
  // After RUNNING market and order flow never stops: fields that move with every packet
  // or report would make every gate check a "change".
  for (auto &row : stable["markets"]) {
    row.erase("cut");
    for (const char *record : {"withdrawal", "cause"})
      if (row[record].is_object())
        row[record].erase("applied_ns");
  }
  for (auto &ticker : stable["tickers"])
    ticker.erase("direct_rows");
  for (auto &session : stable["sessions"]) {
    session.erase("applied");
    session.erase("acked");
  }
  return stable.dump();
}

// Whether a readiness line carrying `signature` is due now (see host.hpp).
bool ReadinessLinePolicy::offer(const std::string &signature, bool post_running,
                                std::int64_t now_ns, bool flush) {
  if (signature == last_signature_)
    return false;
  // Deferred, not dropped: last_signature_ stays, so a later offer emits the change.
  if (!flush && post_running && last_emit_ns_ && now_ns - *last_emit_ns_ < kPostRunningSpacingNs)
    return false;
  last_signature_ = signature;
  last_emit_ns_ = now_ns;
  return true;
}

// One turn's readiness duty: a check once the interval has passed (see host.hpp).
bool ReadinessDriver::poll(std::int64_t now_ns, const Hooks &hooks) {
  // Deliberately not conditioned on RUNNING: degradation after RUNNING must be exported.
  if (last_check_ns_ && now_ns - *last_check_ns_ < kCheckIntervalNs)
    return false;
  last_check_ns_ = now_ns;
  check(now_ns, hooks);
  return true;
}

// One readiness check: line first, then (before RUNNING only) the transition.
void ReadinessDriver::check(std::int64_t now_ns, const Hooks &hooks) {
  const auto snapshot = hooks.snapshot();
  if (lines_.offer(readiness_signature(snapshot), reached_, now_ns))
    hooks.emit_gates(now_ns, snapshot);
  // After RUNNING the core is never moved again from here, whatever the gates show.
  if (reached_ || !startup_gates_hold(hooks.inputs()))
    return;
  if (const auto running = hooks.start_running()) {
    reached_ = *running;
    hooks.emit_running(*running);
  }
}

// Stop: the current state once, ignoring the post-RUNNING spacing (see host.hpp).
bool ReadinessDriver::flush(std::int64_t now_ns, const Hooks &hooks) {
  const auto snapshot = hooks.snapshot();
  if (!lines_.offer(readiness_signature(snapshot), reached_, now_ns, true))
    return false;
  hooks.emit_gates(now_ns, snapshot);
  return true;
}

// Retained unavailability record of one owner, if it has one.
std::optional<OwnerUnavailability> EngineHost::unavailability(ChannelId owner) const {
  const auto found = unavailable_.find(owner);
  if (found == unavailable_.end())
    return std::nullopt;
  return found->second;
}

// One turn: receiver, plants, candidates, gateway events, worker outputs, timers.
bool EngineHost::turn() {
  if (!started_ || stopped_)
    return false;
  // The receiver is drained first and hardest: its descriptor pool is bounded, and a
  // core thread that falls behind a definition/snapshot burst turns into ingress loss.
  bool progressed = false;
  for (std::uint32_t round = 0; round < kMarketRoundsPerTurn; ++round) {
    if (!feed_->turn(options_.config.market_batch,
                     [this](const OwnerApplication &a) { on_market(a); }))
      break;
    progressed = true;
  }
  const auto now = monotonic_ns();
  // Lifecycle (UTC) clock for cutoff gates, bounded in frequency.
  if (now - last_lifecycle_ns_ >= kLifecycleIntervalNs) {
    last_lifecycle_ns_ = now;
    const auto utc = realtime_ns();
    for (auto &ticker : tickers_)
      (void)ticker->on_lifecycle_time(CoreSeq::make(++plant_sequence_).value(), utc);
    plants_dirty_ = true;
  }
  // Refresh only when the plant has new input or an unfinished slice.
  for (auto &ticker : tickers_) {
    if (!plants_dirty_ && !ticker->plant().continuation_pending())
      continue;
    const auto before = ticker->plant().current().publication_revision;
    (void)ticker->refresh(CoreSeq::make(++plant_sequence_).value(), kRefreshSlicesPerTurn);
    if (ticker->plant().current().publication_revision != before)
      candidates_dirty_ = true;
  }
  plants_dirty_ = false;
  // Market-driven withdrawals reach the core before any gateway event or planner result
  // of this turn is applied: a row whose source went GAP (quarantine) or vanished from the
  // plant is withdrawn first, so no plan over it can pass the gate in this turn.
  if (candidates_dirty_) {
    candidates_dirty_ = false;
    publish_candidates();
  }
  // Gateway events into the core (reports, transport outcomes, session facts).
  for (std::size_t n = 0; n < kGatewayEventsPerTurn; ++n) {
    gw::ClientEvent event;
    if (!client_->try_pop_event(event, monotonic_ns()))
      break;
    progressed = true;
    ++gateway_events_;
    // The frame is applied first so the export can name the child the core resolved it
    // to from its decision; the line keeps the observation time, before the core events
    // it caused.
    const auto observed_ns = monotonic_ns();
    std::vector<cp::CoreInput> translated;
    adapter_->translate(event, translated);
    std::vector<std::optional<ChildId>> resolved;
    json decisions = json::array();
    for (auto &item : translated) {
      auto body = gw::integration::to_core(item);
      if (!body)
        continue;
      const auto producer = std::holds_alternative<ex::GatewayInputV1>(*body)
                                ? ex::Producer::io_private
                                : ex::Producer::io_safety;
      const auto identity = gateway_input_identity(state(), *body);
      const auto decision = apply(std::move(*body), producer);
      decisions.push_back({{"kind", ex::decision_name(decision.kind)}, {"code", decision.code}});
      resolved.push_back(core_input_child(state(), identity, decision));
    }
    if (event.kind != gw::ClientEventKind::frame_observed &&
        event.kind != gw::ClientEventKind::progress)
      export_->emit("gateway.event", observed_ns,
                    {{"event", static_cast<int>(event.kind)},
                     {"slot", event.session_slot},
                     {"endpoint", settings_->sessions.at(event.session_slot).endpoint},
                     {"io_owner_sequence", event.io_owner_sequence},
                     {"state", gw::session_state_name(event.state)},
                     {"original_sequence", event.original_sequence},
                     {"previous_sequence", event.previous_sequence},
                     {"type", event.type},
                     {"via_replay", event.via_replay},
                     {"request", id_hex(event.request_id)},
                     {"child", resolved_child_hex(resolved)},
                     {"gateway_child", id_hex(event.child_id)},
                     // The control a control_outcome concerns (order_gateway ControlKind:
                     // cancel 1, status 2, ...; 0 otherwise) and the transport outcome kind
                     // of a frame write (contracts TransportOutcomeKind; 0 when the event
                     // carries none, e.g. a control rejected before any write).
                     {"control", static_cast<int>(event.control)},
                     {"outcome", event.outcome ? static_cast<int>(event.outcome->kind) : 0},
                     {"decisions", decisions},
                     {"reason", gw::reason_name(event.reason)}});
  }
  // Planner worker outputs (notices and results).
  for (std::size_t n = 0; n < kWorkerOutputsPerTurn; ++n) {
    auto output = worker_->poll();
    if (!output)
      break;
    progressed = true;
    std::visit(
        [&](auto &value) {
          using T = std::decay_t<decltype(value)>;
          // A planner explanation is engine observability only; notices and results
          // are core inputs.
          if constexpr (std::is_same_v<T, PlannerDecision>) {
            on_planner_decision(value);
          } else {
            if constexpr (std::is_same_v<T, ex::PlanningResultEnvelopeV1>)
              export_->emit("job.result", monotonic_ns(),
                            {{"job", value.job.hex()},
                             {"status", static_cast<int>(value.result.status)},
                             {"selected", value.result.selected.size()},
                             {"bundles", value.result.selected.empty()
                                             ? 0
                                             : value.result.selected.front().bundles.value()}});
            apply(std::move(value), ex::Producer::worker);
          }
        },
        *output);
  }
  while (!pending_jobs_.empty() && worker_->submit(pending_jobs_.front()))
    pending_jobs_.pop_front();
  // Core timers due at the shared clock.
  for (const auto &fired : core_->due_timers(monotonic_ns(), kTimersPerTurn)) {
    progressed = true;
    apply(fired, ex::Producer::timer);
  }
  if (holds_dirty_) {
    holds_dirty_ = false;
    publish_holds();
  }
  if (candidates_dirty_) {
    candidates_dirty_ = false;
    publish_candidates();
  }
  core_->retry_outbox(monotonic_ns());
  // Readiness export and the RUNNING transition at the driver's bounded cadence, before
  // and after RUNNING (a later degradation or recovery must reach the export).
  (void)readiness_.poll(monotonic_ns(), readiness_hooks_);
  return progressed;
}

// Build and submit one parent; the core's acceptance and the ledger decide.
CommandReply EngineHost::submit(const SubmitCommand &command) {
  CommandReply reply;
  auto target = resolve_target(catalog_->definitions(), command.instrument);
  if (!target) {
    reply.code = target.error();
    return reply;
  }
  auto client = c::ClientId::parse(options_.config.api_client_id);
  if (!client) {
    reply.code = "INVALID_CLIENT";
    return reply;
  }
  const auto &resolved = target.value();
  ParentInputs inputs{policy_.run,     stamp(policy_.host, policy_.boot, 0),
                      client.value(),  resolved.instrument.value_or(InstrumentId{}),
                      resolved.basis,  monotonic_ns(),
                      resolved.allowed};
  auto built = build_parent_spec(command, inputs, schedule_);
  if (!built) {
    reply.code = built.error();
    return reply;
  }
  const auto &parent = built.value();
  const auto quantity = std::optional<Rational>(parent.target.amount);
  c::CoreCommand core;
  core.operation = c::CoreOperation::submit_parent;
  core.authenticated_client = parent.client;
  core.run_epoch = policy_.epoch;
  core.idempotency_key = "cli:" + command.instruction;
  core.client_request_id = command.instruction;
  const auto target_name = resolved.instrument ? resolved.instrument->hex()
                                               : "basis:" + std::to_string(resolved.basis.value());
  core.semantic_digest = sha256("submit:" + command.instruction + ":" + exact(*quantity) + ":" +
                                target_name + ":" + side_name(command.side));
  core.body = parent;
  outcomes_.clear();
  auto decision = apply(ex::ApiCommandInput{core}, ex::Producer::api);
  reply.code = decision.code;
  reply.ok = decision.kind == ex::DecisionKind::committed;
  if (!outcomes_.empty()) {
    reply.code = outcomes_.back().code.empty() ? reply.code : outcomes_.back().code;
    reply.detail["http_status"] = outcomes_.back().http_status;
    reply.ok = reply.ok && outcomes_.back().http_status < 300;
  }
  const auto &root = state();
  auto found = root.instructions.find({parent.client, command.instruction});
  if (found != root.instructions.end())
    reply.detail["parent"] = found->second.hex();
  json allowed = json::array();
  for (const auto &id : parent.allowed_instruments)
    allowed.push_back(id.hex());
  reply.detail["instrument"] = resolved.instrument ? resolved.instrument->hex() : "";
  reply.detail["basis"] = resolved.basis.value();
  reply.detail["allowed"] = allowed;
  if (!resolved.profile.empty())
    reply.detail["substitution_profile"] = resolved.profile;
  reply.detail["decision"] = ex::decision_name(decision.kind);
  export_->emit("command.submit", monotonic_ns(),
                {{"instruction", command.instruction},
                 {"side", side_name(command.side)},
                 {"instrument", reply.detail["instrument"]},
                 {"basis", resolved.basis.value()},
                 {"allowed", allowed},
                 {"quantity", exact(*quantity)},
                 {"algorithm", static_cast<int>(command.algorithm)},
                 {"code", reply.code},
                 {"ok", reply.ok},
                 {"detail", reply.detail}});
  candidates_dirty_ = true;
  return reply;
}

CommandReply EngineHost::cancel(const std::string &instruction) {
  CommandReply reply;
  auto client = c::ClientId::parse(options_.config.api_client_id);
  const auto &root = state();
  auto found = root.instructions.find({client.value(), instruction});
  if (found == root.instructions.end()) {
    reply.code = "UNKNOWN_INSTRUCTION";
    return reply;
  }
  c::CoreCommand core;
  core.operation = c::CoreOperation::cancel_parent;
  core.authenticated_client = client.value();
  core.run_epoch = policy_.epoch;
  core.idempotency_key = "cli-cancel:" + instruction;
  core.semantic_digest = sha256("cancel:" + found->second.hex());
  core.resource = found->second;
  core.body = std::monostate{};
  outcomes_.clear();
  auto decision = apply(ex::ApiCommandInput{core}, ex::Producer::api);
  reply.code = outcomes_.empty() ? decision.code : outcomes_.back().code;
  reply.ok = decision.kind == ex::DecisionKind::committed;
  return reply;
}

std::optional<std::string> EngineHost::terminal_outcome(const std::string &instruction) const {
  auto client = c::ClientId::parse(options_.config.api_client_id);
  const auto &root = state();
  auto found = root.instructions.find({client.value(), instruction});
  if (found == root.instructions.end())
    return std::nullopt;
  const auto &parent = *root.parents.at(found->second);
  if (parent.lifecycle != c::ParentLifecycle::terminal)
    return std::nullopt;
  return parent.outcome ? outcome_name(*parent.outcome) : "TERMINAL";
}

// Every owner's book rows (owner_book_rows) in owner order, from the receiver's
// published generations and the host's retained unavailability records.
json EngineHost::books() const {
  json rows = json::array();
  for (const auto owner : feed_->owners()) {
    const auto *runtime = feed_->runtime(owner);
    for (auto &row :
         owner_book_rows(owner, runtime ? &runtime->store() : nullptr,
                         runtime ? &runtime->reducer() : nullptr, unavailability(owner)))
      rows.push_back(std::move(row));
  }
  return rows;
}

// Orders, parents, positions, fees, reservations and published candidates (exact).
json EngineHost::projection() const {
  const auto &root = state();
  json parents = json::array(), orders = json::array(), wallets = json::array(),
       reservations = json::array(), candidates = json::array(), fills = json::array();
  for (const auto &[id, row] : root.parents) {
    json parent = {{"parent", id.hex()},
                   {"instruction", row->instruction_id},
                   {"side", side_name(row->spec.direction)},
                   {"lifecycle", parent_lifecycle_name(row->lifecycle)},
                   {"target", exact(row->target)},
                   {"confirmed", exact(row->confirmed)},
                   {"historical", exact(row->historical)},
                   {"basis", row->spec.exposure_basis.value()},
                   {"children", row->children.size()},
                   {"terminal_reason", row->terminal_reason}};
    if (row->outcome)
      parent["outcome"] = outcome_name(*row->outcome);
    if (const auto *prices = publisher_->references(id)) {
      json refs = json::array();
      for (const auto &price : *prices)
        refs.push_back(
            {{"instrument", price.instrument.hex()}, {"quote", exact(price.quote_units)}});
      parent["admission_references"] = refs;
    }
    parents.push_back(std::move(parent));
  }
  for (const auto &[id, child] : root.children)
    orders.push_back({{"child", id.hex()},
                      {"parent", child->parent.hex()},
                      {"wave", child->wave.hex()},
                      {"instrument", child->instrument.hex()},
                      {"side", side_name(child->side)},
                      {"limit", child->limit.coefficient},
                      {"endpoint", child->endpoint},
                      {"original", child->original},
                      {"historical", child->historical},
                      {"economic", child->economic},
                      {"leaves", child->leaves},
                      {"unresolved", child->unresolved},
                      {"lifecycle", child_lifecycle_name(child->lifecycle)},
                      {"terminal_reason", child->terminal_reason.value_or("")},
                      {"fees", money(child->cumulative_fees)},
                      {"request", child->new_order_request.hex()}});
  const auto *ledger = ex::LedgerFinancialPort::inspect(root.finance);
  if (ledger) {
    const auto &state = ledger->ledger();
    for (const auto &[scope, accounting] : state.wallets) {
      const auto &view = accounting.state();
      json positions = json::object();
      for (const auto &[instrument, lots] : view.positions)
        positions[instrument.hex()] = lots;
      wallets.push_back({{"scope", static_cast<int>(scope)},
                         {"initial_cash", money(view.initial_cash)},
                         {"cash", money(view.cash)},
                         {"fees", money(view.fees)},
                         {"held_margin", money(view.held_margin)},
                         {"reference_gross", money(view.reference_gross)},
                         {"positions", positions},
                         {"executions", view.executions.size()},
                         {"revision", view.revision}});
      for (const auto &[execution, entry] : view.executions)
        fills.push_back({{"execution", execution.hex()}, {"scope", static_cast<int>(scope)}});
    }
    for (const auto &[id, reservation] : state.reservations)
      reservations.push_back({{"reservation", id.hex()},
                              {"parent", reservation.parent.hex()},
                              {"wave", reservation.wave.hex()},
                              {"children", reservation.children.size()},
                              {"status", static_cast<int>(reservation.status)}});
  }
  for (const auto &[key, candidate] : publisher_->published())
    candidates.push_back({{"target", key.target.hex()},
                          {"parent", candidate.parent.hex()},
                          {"side", side_name(candidate.view.side)},
                          {"kind", static_cast<int>(key.kind)},
                          {"recipe", key.recipe},
                          {"composition_depth", key.composition_depth},
                          {"composed", composed_json(key.composed)},
                          {"limit", candidate.view.limit.coefficient},
                          {"maximum_bundles", candidate.view.maximum_bundles.value()},
                          {"publication_revision", candidate.publication_revision}});
  json decisions = json::array();
  for (const auto &decision : planner_decisions_)
    decisions.push_back(decision);
  json references = json::array();
  for (const auto &row : parent_references_)
    references.push_back(row);
  return {{"planner_decisions", decisions},
          {"parent_references", references},
          {"core_lifecycle", run_lifecycle_name(root.lifecycle)},
          {"core_seq", root.last_core_seq},
          {"finance_revision", root.finance ? root.finance->revision() : 0},
          {"account_fenced", root.account_fenced},
          {"account_fence_reasons", root.account_fence_reasons},
          {"parents", parents},
          {"orders", orders},
          {"fills", fills},
          {"wallets", wallets},
          {"reservations", reservations},
          {"candidates", candidates}};
}

// Per basic instrument of every plant: the plant's own copy of the receiver row (level
// counts by side) and the gate reason that currently withholds direct rows, if any.
json EngineHost::ticker_inputs() const {
  json rows = json::array();
  for (const auto &ticker : tickers_) {
    const auto &plant = ticker->plant();
    const auto &universe = plant.universe();
    for (const auto &instrument : universe.instruments) {
      if (!instrument.basic)
        continue;
      const auto &copy = plant.adapter().instrument(instrument.slot);
      json levels = json::array();
      for (const auto &side : copy.sides)
        levels.push_back(side.levels.size());
      const auto gate = im::instrument_gate(universe, instrument.slot, plant.adapter(),
                                            plant.gates(), true, false);
      // The receiver's own published row for the same instrument, for comparison.
      json receiver = nullptr;
      const auto owner = universe.owners[instrument.owner_index].channel;
      const auto *runtime = feed_->runtime(owner);
      if (const auto generation = runtime ? runtime->store().current() : nullptr)
        for (const auto &row : generation->instruments)
          if (row.instrument == instrument.id)
            receiver = {
                {"validity", static_cast<int>(row.validity)},
                {"synchronization", static_cast<int>(row.synchronization)},
                {"explicit_version", row.explicit_version},
                {"report_baseline", row.report_baseline ? row.report_baseline->value() : 0}};
      rows.push_back({{"owner", owner.value()},
                      {"instrument", instrument.id.hex()},
                      {"receiver", receiver},
                      {"present", copy.present},
                      {"definition_version", copy.definition_version},
                      {"trading_state", static_cast<int>(copy.trading_state)},
                      {"validity", static_cast<int>(copy.validity)},
                      {"synchronization", static_cast<int>(copy.synchronization)},
                      // EXPLICIT-BUY, EXPLICIT-SELL, IMPLIED-BUY, IMPLIED-SELL.
                      {"levels", levels},
                      {"gate", static_cast<int>(gate)}});
    }
  }
  return rows;
}

json EngineHost::status() const {
  auto body = projection();
  body["gates"] = gates();
  body["books"] = books();
  body["ticker_inputs"] = ticker_inputs();
  json quarantined = json::array();
  for (const auto &[target, owner] : publisher_->quarantined())
    quarantined.push_back({{"instrument", target.hex()}, {"owner", owner.value()}});
  body["quarantined"] = quarantined;
  const auto &evidence = feed_->evidence();
  // Ingest counters (read-only copies of MarketFeed's evidence): datagrams no owner
  // applied, ingress datagrams or recovery frames whose payload could not be read back
  // from the descriptor pool (`unreadable` is the total, `unreadable_recovery` the
  // recovery-lane part), core releases the pool refused outright (`unreleased`; a
  // contended release is deferred instead: `releases_deferred` counts every deferral and
  // `releases_pending` those not yet completed), and recovery frames applied to an owner.
  const auto releases = feed_->release_stats();
  body["receiver"] = {{"datagrams", evidence.datagrams},
                      {"unowned", evidence.unowned},
                      {"unreadable", evidence.unreadable},
                      {"unreadable_recovery", evidence.unreadable_recovery},
                      {"unreleased", evidence.unreleased},
                      {"releases_deferred", releases.deferred},
                      {"releases_pending", releases.pending},
                      {"recovery_frames", evidence.recovery_frames},
                      {"commits", evidence.commits},
                      {"invalidations", evidence.invalidations},
                      {"recovery_requests", evidence.recovery_requests},
                      {"ingress_faults", evidence.ingress_faults},
                      {"bound_sockets", feed_->bound_sockets()}};
  // Receiver I/O faults so far (e.g. HANDLE_UNREADABLE): exact total and per-error
  // counts plus the first kExportedIoFaults rows (io_fault_fields). Only those rows are
  // copied under the reactor's bookkeeping lock, so a status poll stays O(16) however
  // many faults a long run accumulates. run.json's `receiver_seal` carries the same
  // fields for the whole run, taken after the reactor sealed.
  body["receiver"].update(io_fault_fields(feed_->io_faults(kExportedIoFaults)));
  body["gateway_events"] = gateway_events_;
  body["export_lines"] = export_->lines();
  body["worker_computed"] = worker_->computed();
  return body;
}

// Bounded stop through the core's staged shutdown, then gateway, receiver and writers.
json EngineHost::stop(std::int64_t drain_ns) {
  json summary;
  if (stopped_ || !started_)
    return summary;
  const auto begin = monotonic_ns();
  auto shutdown =
      apply(ex::AdminInput{ex::AdminKind::shutdown, {}, begin + drain_ns, "ENGINE_STOP_COMMAND"},
            ex::Producer::admin);
  summary["shutdown"] = shutdown.code;
  // Keep every lane serviced until the core drains (cancels/fences answered) or times out.
  while (monotonic_ns() < begin + drain_ns + 1'000'000'000) {
    const auto lifecycle = state().lifecycle;
    if (lifecycle == ex::RunLifecycle::draining || lifecycle == ex::RunLifecycle::failed ||
        lifecycle == ex::RunLifecycle::sealed)
      break;
    if (!turn())
      std::this_thread::sleep_for(std::chrono::microseconds(200));
  }
  const auto drained = state().lifecycle;
  summary["drained_lifecycle"] = run_lifecycle_name(drained);
  // The readiness state as the drain left it (lifecycle DRAINING, or STOPPING/FAILED when
  // the drain did not complete), exported once even if the post-RUNNING spacing deferred
  // it: the turn() checks stop with this host, and nothing later would emit it.
  (void)readiness_.flush(monotonic_ns(), readiness_hooks_);
  // Final projections are taken before the gateway and receiver stop.
  const auto final_projection = projection();
  const auto final_books = books();
  // The final gates, before the receiver's STOP barrier withdraws every owner: their
  // owner rows go into projection.json as `markets` (projection_document).
  const auto final_gates = gates();
  // Gateway: no new dispatch, then retire reactor operations. The client reports
  // `shutdown_ack` only once the supervisor stops the IO host, so events are pumped for
  // a short grace period, the host is stopped and joined, and the remaining events
  // (including the acknowledgement) are drained afterwards.
  client_->request_shutdown(monotonic_ns());
  bool acked = false;
  const auto pump = [&](std::int64_t until) {
    while (!acked) {
      gw::ClientEvent event;
      if (!client_->try_pop_event(event, monotonic_ns())) {
        if (monotonic_ns() >= until)
          return;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      acked = event.kind == gw::ClientEventKind::shutdown_ack;
      std::vector<cp::CoreInput> translated;
      adapter_->translate(event, translated);
      for (auto &item : translated)
        if (auto body = gw::integration::to_core(item))
          apply(std::move(*body), std::holds_alternative<ex::GatewayInputV1>(*body)
                                      ? ex::Producer::io_private
                                      : ex::Producer::io_safety);
    }
  };
  pump(monotonic_ns() + kGatewayGraceNs);
  io_host_->request_stop();
  const auto io = io_host_->join(std::chrono::seconds(10));
  pump(monotonic_ns() + kGatewayGraceNs);
  summary["gateway_shutdown_ack"] = acked;
  summary["io_stopped"] = {
      {"quiesced", io.quiesced}, {"retired", io.retired}, {"deadline_hit", io.deadline_hit}};
  // Receiver: STOP barrier, bounded drain, journal seal.
  const auto seal = feed_->stop([this](const OwnerApplication &a) { on_market(a); });
  summary["receiver_seal"] = receiver_seal_json(seal);
  worker_->stop();
  // Seal the core only from DRAINING; a missing drain never claims a sealed run.
  if (drained == ex::RunLifecycle::draining) {
    auto sealed = apply(ex::AdminInput{ex::AdminKind::seal_confirmed, {}, 0, "ENGINE_SEAL"},
                        ex::Producer::admin);
    summary["seal"] = sealed.code.empty() ? ex::decision_name(sealed.kind) : sealed.code;
  }
  stopped_ = true;
  summary["core_lifecycle"] = run_lifecycle_name(state().lifecycle);
  const bool journal_ok = journal_->close();
  summary["core_journal"] = {{"ok", journal_ok}, {"records", journal_->records()}};
  export_->emit("run.stop", monotonic_ns(), summary);
  const bool export_ok = export_->close();
  summary["export"] = {{"ok", export_ok}, {"lines", export_->lines()}};
  std::ofstream(options_.run_dir / "projection.json")
      << projection_document(final_projection, final_books, final_gates).dump(2) << '\n';
  std::ofstream(options_.run_dir / "run.json") << summary.dump(2) << '\n';
  return summary;
}

} // namespace atlas::engine
