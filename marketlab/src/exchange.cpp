// Orchestrate immutable LAB catalogs, selected markets and ordered scenario inputs.
// V2 selection and effective policy IDs apply before definitions/opening; logical
// scheduling never depends on UTC. Exact journal identities bind scenario/schema,
// native layout and correction/cash policy without exposing future events to clients.
#include "marketlab/exchange.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <set>
#include <stdexcept>

namespace marketlab {

using Json = nlohmann::json;

namespace {
constexpr SimTime kStep = 1'000'000; // 1 ms

// The manifest epoch of one market-data channel.
std::uint64_t channel_epoch(const atlas::SharedContractBundle &shared, std::uint32_t channel) {
  for (const auto &c : shared.configuration.channels)
    if (c.id.value() == channel)
      return c.epoch.value();
  throw std::invalid_argument("CHANNEL_SELECTION: native channel not in the run manifest");
}
} // namespace

// Bind one endpoint matcher, gateway and source LAB publisher to the same catalog.
Exchange::Endpoint::Endpoint(const atlas::SharedContractBundle &shared, std::uint32_t id,
                             const std::map<std::string, std::string> &definitions,
                             std::shared_ptr<FuturesAccount> account, const NativeOptions &native,
                             FundMarket *fund)
    : segment(gateway_config(shared, id), shared.foundation->catalog, std::move(account), native),
      publisher(
          make_publisher(shared, id, segment.engine, definitions, fund, &segment.activation)) {}

// Bind the fund market and its independent cash-settling broker gateway.
Exchange::Broker::Broker(const atlas::SharedContractBundle &shared,
                         const atlas::InstrumentSpec &spec, InstrumentRules rules,
                         FundMarket::FuturePrice price)
    : endpoint(spec.endpoint.value()), channel(spec.layout_channel.value()),
      fund(*shared.foundation->catalog, spec, rules, std::move(price),
           random_stream(shared, "broker")),
      gateway(gateway_config(shared, endpoint), shared.foundation->catalog, fund,
              make_broker_account(shared)) {}

// Publish pending complete-event changes once after matching economics commit.
void Exchange::Endpoint::publish(SimTime now) { deliver(publisher->publish(), now); }

// Native conversion advances once per source event independently of delivery loss.
void Exchange::Endpoint::deliver(const Packets &packets, SimTime now) {
  if (feed)
    feed(packets);
  if (native) {
    if (now < 0 || static_cast<std::uint64_t>(now) > UINT64_MAX - utc_origin)
      throw std::overflow_error("NATIVE_TIME_OVERFLOW");
    for (const auto &packet : packets) {
      const auto converted = native->apply(packet, utc_origin + static_cast<std::uint64_t>(now));
      if (native_feed)
        native_feed(converted);
    }
  }
}

namespace {
// Return one admitted shared artifact's exact hash, refusing an absent role.
//
// The aggregate's `config_hash` is the shared bundle's own CONFIGURATION artifact hash,
// which in the inspected baseline differs from the nested foundation CONFIGURATION
// reference; binding the wrong one would make a receiver reject every aggregate.
atlas::ContentHash shared_artifact_hash(const atlas::SharedContractBundle &shared,
                                        std::string_view role) {
  for (const auto &artifact : shared.artifacts)
    if (artifact.role == role)
      return artifact.hash;
  for (const auto &artifact : shared.foundation->artifacts)
    if (artifact.role == role)
      return artifact.hash;
  throw std::invalid_argument("RECOVERY_CONTRACT_UNAVAILABLE: missing admitted artifact role");
}
} // namespace

// Construct selected owners and immutable scenario settings before market opening.
Exchange::Exchange(const atlas::SharedContractBundle &shared,
                   const std::filesystem::path &bundle_file, std::uint64_t seed, bool background,
                   std::optional<Scenario> scenario, bool gross_cap,
                   const atlas::CompiledRunCapabilities *compiled) {
  version_two_ = bool(shared.configuration.v2);
  if (version_two_)
    kernel_capacity_ = shared.configuration.v2->limits.pending_kernel_events;
  if (scenario)
    native_options_ = scenario->native;
  const auto &catalog = *shared.foundation->catalog;
  if (version_two_) // a v2 run trades options when its manifest selects one
    for (const auto &id : shared.configuration.v2->instruments)
      if (const auto *spec = catalog.find(id))
        native_options_.options |=
            spec->kind == atlas::InstrumentKind::option ||
            std::any_of(spec->legs.begin(), spec->legs.end(), [&](const auto &l) {
              return catalog.find(l.instrument)->kind == atlas::InstrumentKind::option;
            });
  auto definitions = load_definitions(bundle_file.parent_path() / "foundation" / "catalog.json",
                                      catalog_hash(shared));
  if (version_two_ && scenario)
    for (const auto &[instrument_id, policy] : scenario->native.matching_policies) {
      const auto id = atlas::InstrumentId::generated(1, instrument_id).value().hex();
      auto definition = Json::parse(definitions.at(id));
      definition["matching_policy"] = policy.value();
      definitions[id] = definition.dump();
    }
  const auto &es = instrument(catalog, "LAB:ES:DEC26");
  const auto &cl1 = instrument(catalog, "LAB:CL:M01");
  const auto &cl2 = instrument(catalog, "LAB:CL:M02");
  const auto &cl3 = instrument(catalog, "LAB:CL:M03");
  const auto &cl12 = instrument(catalog, "LAB:SP:LAB");
  const auto &sr3 = instrument(catalog, "LAB:SR3:M1");
  const auto account = make_account(shared, gross_cap);
  const std::uint32_t broker = shared.configuration.broker.id.value();
  const auto funds = engine_instruments(catalog, broker);
  if (funds.size() != 1)
    throw std::invalid_argument("the broker supports exactly one fund");
  const auto fund = std::find_if(catalog.definitions().instruments.begin(),
                                 catalog.definitions().instruments.end(),
                                 [&](const auto &i) { return i.endpoint.value() == broker; });
  // The fund values its futures at the midpoint, else the last trade, else the frozen reference.
  const auto future_price = [this, &catalog](const atlas::InstrumentSpec &future) {
    const OrderBook &book =
        endpoints_.at(future.endpoint.value()).segment.engine.book(local_id(future.id));
    const Price twice = book.best_bid() && book.best_ask() ? *book.best_bid() + *book.best_ask()
                        : book.last_trade()                ? 2 * *book.last_trade()
                                                           : 2 * reference_price(catalog, future);
    return atlas::multiply(atlas::from_scaled(twice, future.pricing.scale).value(),
                           atlas::Rational::make(1, 2).value())
        .value();
  };
  broker_ = std::make_unique<Broker>(shared, *fund, funds.front().rules, future_price);
  std::set<std::uint32_t> selected_endpoints{cl1.endpoint.value(), es.endpoint.value(),
                                             sr3.endpoint.value()};
  if (native_options_.fx) // the FX segment runs only when a run asks for the triangle
    for (const auto &spec : catalog.definitions().instruments)
      if (spec.kind == atlas::InstrumentKind::fx_spot)
        selected_endpoints.insert(spec.endpoint.value());
  if (version_two_) {
    selected_endpoints.clear();
    for (const auto &id : shared.configuration.v2->instruments) {
      const auto *spec = catalog.find(id);
      if (spec->endpoint.value() != broker)
        selected_endpoints.insert(spec->endpoint.value());
    }
    // shortcut: the broker always runs and publishes and values its fund on this endpoint, so a
    // selection without it is refused at startup; skip the broker instead if such runs are needed.
    if (!selected_endpoints.contains(broker_->channel))
      throw std::invalid_argument("CHANNEL_SELECTION: the fund publishes and values its holdings "
                                  "on endpoint " +
                                  std::to_string(broker_->channel) +
                                  ", which the instrument selection omits");
  }
  for (const auto id : selected_endpoints)
    endpoints_.try_emplace(id, shared, id, definitions, account, native_options_, &broker_->fund);
  if (version_two_)
    for (auto &[id, endpoint] : endpoints_)
      for (const auto instrument_id : endpoint.segment.engine.instruments())
        endpoint.segment.engine.set_state(instrument_id, TradingState::unknown);

  if (version_two_)
    for (auto &[id, endpoint] : endpoints_) {
      endpoint.segment.engine.admit_resting =
          [this, id, limit = shared.configuration.v2->limits.resting_orders](std::size_t proposed) {
            auto total = proposed + broker_->fund.book.resting_orders();
            for (const auto &[other, market] : endpoints_)
              if (other != id)
                total += market.segment.engine.resting_orders();
            if (total > limit)
              throw EngineCapacityError("RESTING_ORDER_CAPACITY_EXCEEDED");
          };
    }
  if (version_two_)
    for (const auto &binding : shared.configuration.v2->native) {
      const auto &v = *shared.configuration.v2;
      if (std::find(v.publication_channels.begin(), v.publication_channels.end(),
                    binding.incremental) == v.publication_channels.end())
        continue;
      if (!compiled || !compiled->simulator_publisher_tested ||
          !compiled->native_publisher_tested || !v.native_audited || !v.publisher_tested ||
          !v.native_utc_origin)
        throw std::invalid_argument(
            "PUBLISHER_CAPABILITY_UNAVAILABLE: audited native owner and UTC mapping required");
      auto source = std::find_if(endpoints_.begin(), endpoints_.end(), [&](const auto &entry) {
        return entry.second.publisher->cut().channel_id == binding.source.value();
      });
      if (source == endpoints_.end())
        throw std::invalid_argument("CHANNEL_SELECTION: native source not running");
      auto &endpoint = source->second;
      // Pass the frozen owner context into the native publisher. These are admitted
      // immutable facts of the owning run manifest, configuration and shared bundle;
      // the publisher copies them into a mode-V2 aggregate and never derives them from
      // observed bytes. Mode V1 leaves the context unused and its output byte
      // identical. The LAB source and the native owner have independent epoch domains,
      // so each epoch is read from its own channel binding rather than assumed equal.
      CmePublisher::OwnerContext owner;
      owner.run_id = shared.configuration.run.bytes();
      owner.owner_channel_id = binding.incremental.value();
      owner.channel_epoch = channel_epoch(shared, binding.incremental.value());
      owner.source_lab_channel_id = binding.source.value();
      owner.source_lab_epoch = channel_epoch(shared, binding.source.value());
      owner.config_hash = shared_artifact_hash(shared, "CONFIGURATION").bytes;
      owner.catalog_hash = shared_artifact_hash(shared, "CATALOG").bytes;
      owner.native_layout_sha256 = shared_artifact_hash(shared, "NATIVE_LAYOUT").bytes;
      owner.shared_bundle_root = shared.root.bytes;
      if (binding.recovery_schema_hash)
        owner.recovery_schema_sha256 = binding.recovery_schema_hash->bytes;
      // `run_manifest_sha256` must be the hash of the admitted source run-manifest bytes,
      // which the receiver binds through its SOURCE_RUN_MANIFEST reference. The shared
      // bundle does not carry those bytes (its CONFIGURATION artifact is a different
      // file), and the simulator is given only the bundle. Rather than stamp a stand-in
      // hash that every receiver would reject, mode V2 is refused until an owner
      // supplies the manifest hash as an admitted input.
      if (binding.recovery_mode == atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v2)
        throw std::invalid_argument("RECOVERY_CONTRACT_UNAVAILABLE: mode V2 needs the admitted "
                                    "source run-manifest hash, which the simulator is not given");
      endpoint.native = std::make_unique<CmePublisher>(
          catalog, binding.source.value(),
          CmePublisher::Options{.incremental_channel = binding.incremental.value(),
                                .allowlist = binding.instruments,
                                .matching_policies = native_options_.matching_policies,
                                .implied_depth = native_options_.depth,
                                .epoch = owner.channel_epoch,
                                .recovery_mode = binding.recovery_mode,
                                .owner = owner});
      endpoint.utc_origin = *v.native_utc_origin;
      endpoint.native_feed = [this, channel = binding.incremental.value()](const Packets &packets) {
        native_packets(channel, packets);
      };
      native_bindings_.push_back(binding);
    }
  GeneratorConfig settings;
  settings.seed = seed;
  if (scenario) {
    background = scenario->background;
    settings = scenario->generator;
    feeds_ = scenario->feeds;
    script_ = std::move(scenario->events);
    for (const auto &e : script_)
      if ((e.kind == ScenarioEvent::Kind::Place || e.kind == ScenarioEvent::Kind::State) &&
          e.endpoint != broker && !endpoints_.contains(e.endpoint))
        throw std::invalid_argument("scenario uses an endpoint this build does not run");
  }
  identity_ = Json{{"format", "marketlab-journal/1"},
                   {"configuration", atlas::hash_hex(config_hash(shared))},
                   {"catalog", atlas::hash_hex(catalog_hash(shared))},
                   {"seed", std::to_string(seed)},
                   {"background", background},
                   {"gross_cap", gross_cap},
                   {"scenario", scenario ? atlas::hash_hex(scenario->hash) : ""}}
                  .dump();
  if (version_two_) {
    auto identity = Json::parse(identity_);
    identity["format"] = "marketlab-journal/2";
    identity["effective_configuration_sha256"] =
        atlas::hash_hex(shared.configuration.v2->effective_configuration_hash);
    identity["correction_policy"] = shared.configuration.v2->correction_policy;
    identity["correction_fee_policy"] = shared.configuration.v2->correction_fee_policy;
    identity["futures_cash_policy"] = shared.configuration.v2->futures_cash_policy;
    for (const auto &artifact : shared.artifacts)
      if (artifact.role == "SCENARIO_SCHEMA" || artifact.role == "NATIVE_LAYOUT")
        identity[artifact.role] = atlas::hash_hex(artifact.hash);
    identity_ = identity.dump();
  }
  if (!background)
    return;
  if (!version_two_)
    settings.stream = random_stream(shared, "background").stream;

  // Background market anchored at the catalog reference prices. The CL months share the energy
  // group's common shock and the calendar spread follows its legs' factors. The SR3 months share
  // another.
  // Each generator action is one exchange event, published as it commits.
  const auto participant = [&](const atlas::InstrumentSpec &spec, std::uint32_t group) {
    SegmentEngine &engine = endpoints_.at(spec.endpoint.value()).segment.engine;
    const std::uint32_t id = local_id(spec.id);
    // The tick of the band the reference is in: an option far from its first band quotes there.
    const Price anchor = reference_price(catalog, spec);
    return GeneratorInstrument{id,      group, anchor, engine.book(id).rules().tick_at(anchor),
                               &engine, {}};
  };
  GeneratorInstrument spread = participant(cl12, 2);
  spread.legs = {{local_id(cl1.id), 1}, {local_id(cl2.id), -1}};
  std::vector<GeneratorInstrument> population{participant(es, 1),
                                              participant(cl1, 2),
                                              participant(cl2, 2),
                                              participant(cl3, 2),
                                              spread,
                                              participant(sr3, 3),
                                              participant(instrument(catalog, "LAB:SR3:M2"), 3),
                                              participant(instrument(catalog, "LAB:SR3:M3"), 3),
                                              participant(instrument(catalog, "LAB:SR3:M4"), 3)};
  // Option outrights share a fourth shock around their reference premiums. Their strategies get
  // no orders of their own: the legs imply them once an RFQ activates one.
  if (native_options_.options)
    for (const auto &spec : catalog.definitions().instruments)
      if (spec.kind == atlas::InstrumentKind::option && spec.legs.empty() &&
          endpoints_.contains(spec.endpoint.value()))
        population.push_back(participant(spec, 4));
  if (version_two_) {
    population.clear();
    for (const auto &[id, group] : scenario->background_instruments) {
      const auto *spec = catalog.find(id);
      auto member = participant(*spec, group);
      for (const auto &leg : spec->legs)
        member.legs.push_back(
            {local_id(leg.instrument), static_cast<std::int32_t>(leg.signed_contract_ratio)});
      population.push_back(std::move(member));
    }
  }
  generator_.emplace(settings, std::move(population), [this](const GeneratorAction &a) {
    if (truth_)
      truth_(Json{{"type", "background"},
                  {"time_ns", std::to_string(a.time)},
                  {"instrument", a.instrument},
                  {"action", a.kind == GeneratorAction::Kind::Add      ? "ADD"
                             : a.kind == GeneratorAction::Kind::Cancel ? "CANCEL"
                                                                       : "TAKE"},
                  {"side", a.side == Side::Buy ? "BUY" : "SELL"},
                  {"price", std::to_string(a.price)},
                  {"quantity", std::to_string(a.qty)},
                  {"order", std::to_string(a.handle)},
                  {"filled", std::to_string(a.filled)}}
                 .dump());
    publish();
  });
}

// Attach restricted simulator truth without exposing future inputs to public consumers.
void Exchange::truth(std::function<void(const std::string &)> sink) {
  truth_ = std::move(sink);
  for (auto &[id, e] : endpoints_)
    e.segment.gateway.on_match = [this](const ClientOrder &o, const EngineResult &r, SimTime now) {
      if (!truth_)
        return;
      Json executions = Json::array(), sources = Json::array();
      for (const auto &x : r.executions)
        executions.push_back({{"price", std::to_string(x.price)},
                              {"quantity", std::to_string(x.qty)},
                              {"implied", x.implied},
                              {"recipe", x.recipe}});
      for (const auto &f : r.resting_fills)
        sources.push_back({{"instrument", f.instrument},
                           {"side", f.side == Side::Buy ? "BUY" : "SELL"},
                           {"order", std::to_string(f.fill.resting)},
                           {"owner", f.fill.resting_owner},
                           {"price", std::to_string(f.fill.price)},
                           {"quantity", std::to_string(f.fill.qty)}});
      truth_(Json{{"type", "match"},
                  {"time_ns", std::to_string(now)},
                  {"child_id", atlas::id_hex(o.request.child_id)},
                  {"instrument_id", atlas::id_hex(o.request.instrument_id)},
                  {"executions", std::move(executions)},
                  {"sources", std::move(sources)}}
                 .dump());
    };
}

// Stop new admission and terminate working orders at one ordered boundary.
void Exchange::seal(SimTime now) {
  at(now);
  sealed_ = true;
  for (auto &[id, e] : endpoints_)
    e.segment.gateway.stop_admission();
  broker_->gateway.stop_admission();
  Frames out = broker_->gateway.end(now);
  for (auto &f : committed(broker_->endpoint))
    out.push_back(std::move(f));
  if (on_reports && !out.empty())
    on_reports(broker_->endpoint, std::move(out));
  publish();
}

// Set the current logical owner time for every subsequent event publication.
void Exchange::at(SimTime now) {
  logical_time_ = now;
  for (auto &[id, e] : endpoints_)
    e.segment.activation.advance(now);
  for (auto &[id, e] : endpoints_)
    e.publisher->time(now);
}

// Publish pending complete-event changes once after matching economics commit.
void Exchange::publish() {
  for (auto &[id, e] : endpoints_)
    e.publish(logical_time_);
}

// Commit definitions, trading states and opening liquidity before scripted input.
void Exchange::open(SimTime now) {
  at(now);
  for (auto &[id, e] : endpoints_) {
    if (version_two_)
      for (const auto instrument_id : e.segment.engine.instruments())
        e.segment.engine.set_state(instrument_id, TradingState::open);
    const Packets packets = e.publisher->open();
    e.deliver(packets, now);
  }
  if (generator_)
    generator_->initialize(now);
}

// Resolve a selected gateway owner without creating a missing service.
Gateway &Exchange::gateway(std::uint32_t id) {
  if (id == broker_->endpoint)
    return broker_->gateway;
  return endpoints_.at(id).segment.gateway;
}

// Reconcile broker working orders after authoritative fund liquidity or state changes.
void Exchange::settle_broker(SimTime now) {
  Frames out = broker_->gateway.on_market(now); // private first, then the public change it made
  for (auto &f : committed(broker_->endpoint))
    out.push_back(std::move(f));
  if (on_reports && !out.empty())
    on_reports(broker_->endpoint, std::move(out));
}

// Publish an applied gateway event before issuing its per-format private fences.
Frames Exchange::committed(std::uint32_t id) {
  Endpoint &e = endpoints_.at(id == broker_->endpoint ? broker_->channel : id);
  Gateway &gateway = this->gateway(id);
  logical_time_ = gateway.now();
  e.publisher->time(gateway.now());
  const Packets packets = e.publisher->publish(); // first, so the fence names an existing event
  gateway.published(atlas::wire::StageCode::m0_value, e.publisher->cut());
  e.deliver(packets, gateway.now());
  gateway.published(atlas::wire::StageCode::m1_value, e.publisher->cut());
  std::vector<atlas::wire::ChannelCut> cuts{e.publisher->cut()};
  if (e.native)
    cuts.push_back(e.native->cut());
  return gateway.fence(cuts);
}

// Apply one deterministic background step and commit resulting visible changes.
void Exchange::step(SimTime now) {
  at(now);
  if (!generator_)
    throw std::logic_error("Exchange: no background market in this run");
  generator_->step(now);
  broker_->fund.step(now);
  if (broker_->fund.book.has_changes())
    settle_broker(now);
}

// Apply one validated array-index event without omitting invalid runtime outcomes.
void Exchange::scripted(std::uint32_t index, SimTime now) {
  at(now);
  const ScenarioEvent &s = script_.at(index);
  const bool fund = s.endpoint == broker_->endpoint;
  switch (s.kind) {
  case ScenarioEvent::Kind::Place: {
    OrderHandle handle = 0;
    if (!fund)
      handle = endpoints_.at(s.endpoint).segment.engine.submit(s.instrument, s.order).handle;
    else if (broker_->fund.state == TradingState::open)
      handle = broker_->fund.book.submit(s.order).handle;
    if (handle == 0)
      throw std::runtime_error("scenario event " + std::to_string(index) +
                               " places an order while the instrument is not open");
    scripted_[s.ref] = {s.endpoint, handle};
    break;
  }
  case ScenarioEvent::Kind::Cancel: {
    const auto &[endpoint, handle] = scripted_.at(s.ref);
    // A filled order is a lost race.
    if (endpoint == broker_->endpoint)
      broker_->fund.book.cancel(handle);
    else
      endpoints_.at(endpoint).segment.engine.cancel(handle);
    break;
  }
  case ScenarioEvent::Kind::Fault:
    if (truth_)
      truth_(Json{{"type", "fault"},
                  {"time_ns", std::to_string(now)},
                  {"fault", s.fault.name},
                  {"script_index", index}}
                 .dump());
    // These change gateway output, so they act here, where a replay repeats them.
    if (s.fault.kind == Fault::Kind::FenceDrop)
      return gateway(s.fault.endpoint).drop_fences(s.fault.count);
    if (s.fault.kind == Fault::Kind::LateGroup) {
      Frames out = gateway(s.fault.endpoint).late_group(now);
      if (on_reports)
        on_reports(s.fault.endpoint, std::move(out));
      return;
    }
    if (on_fault)
      on_fault(s.fault);
    return;
  case ScenarioEvent::Kind::Correct: {
    Frames out = gateway(s.endpoint).correct(now, s.price);
    if (on_reports)
      on_reports(s.endpoint, std::move(out));
    return;
  }
  case ScenarioEvent::Kind::State:
    if (fund)
      broker_->fund.state = s.state;
    else {
      endpoints_.at(s.endpoint).segment.engine.set_state(s.instrument, s.state);
      endpoints_.at(s.endpoint).segment.activation.advance(now); // leaving OPEN ends activation
    }
    break;
  case ScenarioEvent::Kind::Rfq:
    if (fund || !endpoints_.at(s.endpoint).segment.activation.rfq(s.instrument, now))
      throw std::runtime_error("scenario event " + std::to_string(index) +
                               " requests quotes while the option group is not open");
    break;
  }
  settle_broker(now);
  publish();
}

// Schedule the next background step on the same single-owner event kernel.
void Exchange::schedule_step(LiveKernel &kernel, SimTime due) {
  kernel.at(due, InputKind::Step, 0, [this, &kernel](auto, SimTime now, SimTime) {
    if (sealed_)
      return false;
    step(now);
    schedule_step(kernel, now + kStep);
    return true;
  });
}

// Begin owner admission before sockets can introduce external inputs.
void Exchange::start(LiveKernel &kernel, LiveKernel::Clock clock) {
  kernel.admit(InputKind::Open, 0, {},
               [this, &kernel, clock = std::move(clock)](auto, SimTime now, SimTime) {
                 open(now);
                 // Building the opening book takes real time; the market opens when it is complete.
                 const SimTime opened = std::max(now, clock());
                 for (std::uint32_t k = 0; k < script_.size(); ++k) {
                   if (script_[k].time > INT64_MAX - opened)
                     throw KernelError("SCENARIO_DEADLINE_OVERFLOW");
                   kernel.at(opened + script_[k].time, InputKind::Scenario, k,
                             [this, k](auto, SimTime at, SimTime) {
                               if (sealed_)
                                 return false;
                               scripted(k, at);
                               return true;
                             });
                 }
                 if (generator_)
                   schedule_step(kernel, opened + kStep);
                 return true;
               });
}

// Apply the original journal owner order without replaying physical transport side effects.
void Exchange::replay(const JournalEntry &e) {
  switch (e.kind) {
  case InputKind::Open:
    return open(e.effective);
  case InputKind::Frame:
    gateway(e.source).on_frame(e.bytes, e.effective);
    if (!gateway(e.source).must_close())
      committed(e.source);
    return;
  case InputKind::Disconnect:
    return gateway(e.source).on_disconnect();
  case InputKind::Tick:
    gateway(e.source).on_timer(e.effective);
    return;
  case InputKind::Step:
    return step(e.effective);
  case InputKind::Scenario:
    return scripted(e.source, e.effective);
  case InputKind::Seal:
    return seal(e.effective);
  case InputKind::NativeDefinition:
    return native_loop(e.source, true, e.effective);
  case InputKind::NativeSnapshot:
    return native_loop(e.source, false, e.effective);
  }
}

// Return canonical per-endpoint output digests for deterministic replay comparison.
std::string Exchange::digests() const {
  Json out = Json::object();
  for (const auto &[id, e] : endpoints_)
    out[std::to_string(id)] = {{"reports", atlas::hash_hex({e.segment.gateway.output_digest()})},
                               {"market_data", atlas::hash_hex({e.publisher->output_digest()})}};
  out[std::to_string(broker_->endpoint)] = {
      {"reports", atlas::hash_hex({broker_->gateway.output_digest()})}};
  if (!native_digests_.empty()) {
    out["native"] = Json::object();
    for (const auto &[channel, digest] : native_digests_)
      out["native"][std::to_string(channel)] = atlas::hash_hex({digest});
  }
  return out.dump();
}

// Hash canonical native output before physical A/B faults, preserving stream domains.
void Exchange::native_packets(std::uint32_t channel, const Packets &packets) {
  for (const auto &packet : packets) {
    auto &digest = native_digests_[channel];
    std::string bytes(reinterpret_cast<const char *>(digest.data()), digest.size());
    bytes.append(reinterpret_cast<const char *>(packet.data()), packet.size());
    digest = atlas::sha256(bytes).bytes;
  }
  if (on_native)
    on_native(channel, packets);
}

// Auxiliary loop inputs have distinct journal tags and never change financial state.
void Exchange::native_loop(std::uint32_t incremental, bool definitions, SimTime now) {
  const auto binding =
      std::find_if(native_bindings_.begin(), native_bindings_.end(),
                   [&](const auto &item) { return item.incremental.value() == incremental; });
  if (binding == native_bindings_.end())
    throw std::invalid_argument("CHANNEL_SELECTION: native loop not selected");
  auto source = std::find_if(endpoints_.begin(), endpoints_.end(), [&](const auto &entry) {
    return entry.second.publisher->cut().channel_id == binding->source.value();
  });
  auto &endpoint = source->second;
  if (now < 0 || static_cast<std::uint64_t>(now) > UINT64_MAX - endpoint.utc_origin)
    throw std::overflow_error("NATIVE_TIME_OVERFLOW");
  const auto utc = endpoint.utc_origin + static_cast<std::uint64_t>(now);
  native_packets(definitions ? binding->definition.value() : binding->snapshot.value(),
                 definitions ? endpoint.native->definitions(utc) : endpoint.native->snapshot(utc));
}

} // namespace marketlab
