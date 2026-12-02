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
                             std::shared_ptr<FuturesAccount> account, const NativeOptions &native)
    : segment(gateway_config(shared, id), shared.foundation->catalog, std::move(account), native),
      publisher(make_publisher(shared, id, segment.engine, definitions)) {}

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
  const auto account = make_account(shared, gross_cap);
  for (const std::uint32_t id : {cl1.endpoint.value(), es.endpoint.value()})
    endpoints_.try_emplace(id, shared, id, definitions, account,
                           scenario ? scenario->native : NativeOptions{});

  GeneratorConfig settings;
  settings.seed = seed;
  if (scenario) {
    background = scenario->background;
    settings = scenario->generator;
    script_ = std::move(scenario->events);
    for (const auto &e : script_)
      if (e.kind != ScenarioEvent::Kind::Cancel && !endpoints_.contains(e.endpoint))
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
  // group's common shock and the calendar spread follows its legs' factors.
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
                                 participant(cl3, 2), spread},
                     [this](const GeneratorAction &) { publish(); });
}

void Exchange::publish() {
  for (auto &[id, e] : endpoints_)
    e.publish();
}

void Exchange::open(SimTime now) {
  for (auto &[id, e] : endpoints_) {
    const Packets packets = e.publisher->open();
    if (e.feed)
      e.feed(packets);
  }
  if (generator_)
    generator_->initialize(now);
}

Frames Exchange::committed(std::uint32_t id) {
  Endpoint &e = endpoints_.at(id);
  SegmentGateway &gateway = e.segment.gateway;
  const Packets packets = e.publisher->publish(); // first, so the fence names an existing event
  gateway.published(atlas::wire::StageCode::m0_value, e.publisher->cut());
  if (e.feed)
    e.feed(packets);
  gateway.published(atlas::wire::StageCode::m1_value, e.publisher->cut());
  return gateway.fence(e.publisher->cut());
}

void Exchange::step(SimTime now) {
  if (!generator_)
    throw std::logic_error("Exchange: no background market in this run");
  generator_->step(now);
}

void Exchange::scripted(std::uint32_t index) {
  const ScenarioEvent &s = script_.at(index);
  switch (s.kind) {
  case ScenarioEvent::Kind::Place: {
    const auto r = endpoints_.at(s.endpoint).segment.engine.submit(s.instrument, s.order);
    if (!r.accepted())
      throw std::runtime_error("scenario event " + std::to_string(index) +
                               " places an order while the instrument is not open");
    scripted_[s.ref] = {s.endpoint, r.handle};
    break;
  }
  case ScenarioEvent::Kind::Cancel: {
    const auto &[endpoint, handle] = scripted_.at(s.ref);
    endpoints_.at(endpoint).segment.engine.cancel(handle); // a filled order is a lost race
    break;
  }
  case ScenarioEvent::Kind::State:
    endpoints_.at(s.endpoint).segment.engine.set_state(s.instrument, s.state);
    break;
  }
  publish();
}

void Exchange::schedule_step(LiveKernel &kernel, SimTime due) {
  kernel.at(due, InputKind::Step, 0, [this, &kernel](auto, SimTime now, SimTime) {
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
                             [this, k](auto, SimTime, SimTime) {
                               scripted(k);
                               return true;
                             });
                 if (generator_)
                   schedule_step(kernel, opened + kStep);
                 return true;
               });
}

void Exchange::replay(const JournalEntry &e) {
  const auto gateway = [&]() -> SegmentGateway & {
    return endpoints_.at(e.source).segment.gateway;
  };
  switch (e.kind) {
  case InputKind::Open:
    return open(e.effective);
  case InputKind::Frame:
    gateway().on_frame(e.bytes, e.effective);
    if (!gateway().must_close())
      committed(e.source);
    return;
  case InputKind::Disconnect:
    return gateway().on_disconnect();
  case InputKind::Tick:
    gateway().on_timer(e.effective);
    return;
  case InputKind::Step:
    return step(e.effective);
  case InputKind::Scenario:
    return scripted(e.source);
  }
}

std::string Exchange::digests() const {
  Json out = Json::object();
  for (const auto &[id, e] : endpoints_)
    out[std::to_string(id)] = {{"reports", atlas::hash_hex({e.segment.gateway.output_digest()})},
                               {"market_data", atlas::hash_hex({e.publisher->output_digest()})}};
  return out.dump();
}

} // namespace marketlab
