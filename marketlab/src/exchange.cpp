#include "marketlab/exchange.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

namespace marketlab {

using Json = nlohmann::json;

namespace {
constexpr SimTime kStep = 1'000'000; // 1 ms
}

Exchange::Endpoint::Endpoint(const atlas::SharedContractBundle &shared, std::uint32_t id,
                             const std::map<std::string, std::string> &definitions,
                             std::shared_ptr<FuturesAccount> account, const NativeOptions &native,
                             FundMarket *fund)
    : segment(gateway_config(shared, id), shared.foundation->catalog, std::move(account), native),
      publisher(make_publisher(shared, id, segment.engine, definitions, fund)) {}

Exchange::Broker::Broker(const atlas::SharedContractBundle &shared,
                         const atlas::InstrumentSpec &spec, InstrumentRules rules,
                         FundMarket::FuturePrice price)
    : endpoint(spec.endpoint.value()), channel(spec.layout_channel.value()),
      fund(*shared.foundation->catalog, spec, rules, std::move(price),
           random_stream(shared, "broker")),
      gateway(gateway_config(shared, endpoint), shared.foundation->catalog, fund,
              make_broker_account(shared)) {}

void Exchange::Endpoint::publish() {
  const Packets packets = publisher->publish();
  if (feed)
    feed(packets);
}

Exchange::Exchange(const atlas::SharedContractBundle &shared,
                   const std::filesystem::path &bundle_file, std::uint64_t seed, bool background,
                   std::optional<Scenario> scenario, bool gross_cap) {
  const auto &catalog = *shared.foundation->catalog;
  const auto definitions = load_definitions(
      bundle_file.parent_path() / "foundation" / "catalog.json", catalog_hash(shared));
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
  for (const std::uint32_t id : {cl1.endpoint.value(), es.endpoint.value(), sr3.endpoint.value()})
    endpoints_.try_emplace(id, shared, id, definitions, account,
                           scenario ? scenario->native : NativeOptions{}, &broker_->fund);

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
  if (!background)
    return;
  settings.stream = random_stream(shared, "background").stream;

  // Background market anchored at the catalog reference prices. The CL months share the energy
  // group's common shock and the calendar spread follows its legs' factors. The SR3 months share
  // another.
  // Each generator action is one exchange event, published as it commits.
  const auto participant = [&](const atlas::InstrumentSpec &spec, std::uint32_t group) {
    SegmentEngine &engine = endpoints_.at(spec.endpoint.value()).segment.engine;
    const std::uint32_t id = local_id(spec.id);
    return GeneratorInstrument{
        id, group, reference_price(catalog, spec), engine.book(id).rules().tick, &engine, {}};
  };
  GeneratorInstrument spread = participant(cl12, 2);
  spread.legs = {{local_id(cl1.id), 1}, {local_id(cl2.id), -1}};
  generator_.emplace(settings,
                     std::vector{participant(es, 1), participant(cl1, 2), participant(cl2, 2),
                                 participant(cl3, 2), spread, participant(sr3, 3),
                                 participant(instrument(catalog, "LAB:SR3:M2"), 3),
                                 participant(instrument(catalog, "LAB:SR3:M3"), 3),
                                 participant(instrument(catalog, "LAB:SR3:M4"), 3)},
                     [this](const GeneratorAction &a) {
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

void Exchange::at(SimTime now) {
  for (auto &[id, e] : endpoints_)
    e.publisher->time(now);
}

void Exchange::publish() {
  for (auto &[id, e] : endpoints_)
    e.publish();
}

void Exchange::open(SimTime now) {
  at(now);
  for (auto &[id, e] : endpoints_) {
    const Packets packets = e.publisher->open();
    if (e.feed)
      e.feed(packets);
  }
  if (generator_)
    generator_->initialize(now);
}

Gateway &Exchange::gateway(std::uint32_t id) {
  if (id == broker_->endpoint)
    return broker_->gateway;
  return endpoints_.at(id).segment.gateway;
}

void Exchange::settle_broker(SimTime now) {
  Frames out = broker_->gateway.on_market(now); // private first, then the public change it made
  for (auto &f : committed(broker_->endpoint))
    out.push_back(std::move(f));
  if (on_reports && !out.empty())
    on_reports(broker_->endpoint, std::move(out));
}

Frames Exchange::committed(std::uint32_t id) {
  Endpoint &e = endpoints_.at(id == broker_->endpoint ? broker_->channel : id);
  Gateway &gateway = this->gateway(id);
  e.publisher->time(gateway.now());
  const Packets packets = e.publisher->publish(); // first, so the fence names an existing event
  gateway.published(atlas::wire::StageCode::m0_value, e.publisher->cut());
  if (e.feed)
    e.feed(packets);
  gateway.published(atlas::wire::StageCode::m1_value, e.publisher->cut());
  return gateway.fence(e.publisher->cut());
}

void Exchange::step(SimTime now) {
  at(now);
  if (!generator_)
    throw std::logic_error("Exchange: no background market in this run");
  generator_->step(now);
  broker_->fund.step(now);
  if (broker_->fund.book.has_changes())
    settle_broker(now);
}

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
    else
      endpoints_.at(s.endpoint).segment.engine.set_state(s.instrument, s.state);
    break;
  }
  settle_broker(now);
  publish();
}

void Exchange::schedule_step(LiveKernel &kernel, SimTime due) {
  kernel.at(due, InputKind::Step, 0, [this, &kernel](auto, SimTime now, SimTime) {
    if (sealed_)
      return false;
    step(now);
    schedule_step(kernel, now + kStep);
    return true;
  });
}

void Exchange::start(LiveKernel &kernel, LiveKernel::Clock clock) {
  kernel.admit(InputKind::Open, 0, {},
               [this, &kernel, clock = std::move(clock)](auto, SimTime now, SimTime) {
                 open(now);
                 // Building the opening book takes real time; the market opens when it is complete.
                 const SimTime opened = std::max(now, clock());
                 for (std::uint32_t k = 0; k < script_.size(); ++k)
                   kernel.at(opened + script_[k].time, InputKind::Scenario, k,
                             [this, k](auto, SimTime at, SimTime) {
                               if (sealed_)
                                 return false;
                               scripted(k, at);
                               return true;
                             });
                 if (generator_)
                   schedule_step(kernel, opened + kStep);
                 return true;
               });
}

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
  }
}

std::string Exchange::digests() const {
  Json out = Json::object();
  for (const auto &[id, e] : endpoints_)
    out[std::to_string(id)] = {{"reports", atlas::hash_hex({e.segment.gateway.output_digest()})},
                               {"market_data", atlas::hash_hex({e.publisher->output_digest()})}};
  out[std::to_string(broker_->endpoint)] = {
      {"reports", atlas::hash_hex({broker_->gateway.output_digest()})}};
  return out.dump();
}

} // namespace marketlab
