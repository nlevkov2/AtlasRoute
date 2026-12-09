// Assert-based self-checks for options on the segment gateway (spec §9.4): admission, tick bands,
// the RFQ activation lifecycle, implied and direct option strategies, GD allocation. Exit 0 = pass.
#include "live_harness.hpp"
#include "marketlab/virtual_run.hpp"

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr SimTime kMs = 1'000'000;
constexpr std::uint32_t kEnergy = 1;

Frames only(Frames f, std::size_t n) {
  assert(f.size() == n);
  return f;
}
std::unique_ptr<Segment> options_segment() {
  NativeOptions native;
  native.options = true;
  auto s = std::make_unique<Segment>(gateway_config(shared(), kEnergy), catalog(),
                                     make_account(shared()), native);
  return s;
}
void login(Segment &s, const Client &c) {
  assert(only(s.gateway.on_frame(c.connect(), 0), 1).size() == 1 && s.gateway.connected());
}
wire::RFQ rfq(std::uint64_t request, const char *alias) {
  return {id(request), instrument(*catalog(), alias).id.bytes()};
}
atlas::Rational points(std::int64_t n, std::int64_t d = 1) {
  return atlas::Rational::make(n, d).value();
}

void admission() {
  NativeOptions native;
  assert(engine_instruments(*catalog(), kEnergy, native).size() == 38); // unchanged by default
  native.options = true;
  const auto all = engine_instruments(*catalog(), kEnergy, native);
  assert(all.size() == 38 + 14 + 10); // options, then eight pairs, SA and GD
  const auto find = [&](const char *alias) {
    return *std::find_if(all.begin(), all.end(),
                         [&](const auto &i) { return i.id == local(alias); });
  };
  assert(find("LAB:CL_OPTION:0").rules.bands.size() == 2 && find("LAB:STRADDLE:PAIR").gated);
  assert(find("LAB:GD:OPTIONS").gated && find("LAB:GD:OPTIONS").divisor == 3);
  assert(!find("LAB:SP:LAB").gated);
  // The cabinet price is these options' smallest tick, so it stays an ordinary source price.
  assert(!find("LAB:CL_OPTION:1").cabinet);

  // Without options the gateway refuses the instrument and the RFQ.
  auto plain = segment(kEnergy);
  Client c{kEnergy};
  assert(plain->gateway.on_frame(c.connect(), 0).size() == 1);
  assert(reason(only(
             plain->gateway.on_frame(c.frame(order(1, "LAB:CL_OPTION:1", Side::Buy, 100, 1)), 0),
             1)[0]) == code(ReasonCode::unsupported_definition_value));
  assert(reason(only(plain->gateway.on_frame(c.frame(rfq(2, "LAB:STRADDLE:PAIR")), 0), 1)[0]) ==
         code(ReasonCode::unsupported_definition_value));
}

void tick_bands() {
  auto s = options_segment();
  Client c{kEnergy};
  login(*s, c);
  // LAB:CL_OPTION:0 ticks 0.01 below 0.10 and 0.05 from there.
  const auto send = [&](std::uint64_t child, Price price) {
    return s->gateway.on_frame(c.frame(order(child, "LAB:CL_OPTION:0", Side::Buy, price, 1)), 0);
  };
  assert(only(send(1, 9), 2).size() == 2 && only(send(2, 10), 2).size() == 2);
  assert(reason(only(send(3, 12), 1)[0]) == code(ReasonCode::invalid_price_value));
  assert(only(send(4, 15), 2).size() == 2);

  // Premium reservation: 100.00 x 1,000 a lot against USD 1,000,000 of cash and the order's fee.
  const auto buy = [&](std::uint64_t child, std::uint64_t qty) {
    return s->gateway.on_frame(c.frame(order(child, "LAB:CL_OPTION:0", Side::Buy, 10'000, qty)), 0);
  };
  assert(only(buy(5, 9), 2).size() == 2);
  assert(reason(only(buy(6, 10), 1)[0]) == code(ReasonCode::risk_refused_value));
  // A straddle sold at a negative price pays too. Without the gross cap, margin (10,000 a lot)
  // would admit ten lots; the premium of 90,000 a lot leaves too little cash for the tenth.
  NativeOptions native;
  native.options = true;
  Segment wide(gateway_config(shared(), kEnergy), catalog(), make_account(shared(), false), native);
  Client w{kEnergy};
  login(wide, w);
  const auto sell = [&](std::uint64_t child, std::uint64_t qty) {
    return wide.gateway.on_frame(
        w.frame(order(child, "LAB:STRADDLE:PAIR", Side::Sell, -9'000, qty)), 0);
  };
  assert(only(sell(7, 9), 2).size() == 2);
  assert(reason(only(sell(8, 10), 1)[0]) == code(ReasonCode::risk_refused_value));
}

void rfq_lifecycle_and_implied_straddle() {
  auto s = options_segment();
  Client c{kEnergy};
  login(*s, c);
  rest(*s, "LAB:CL_OPTION:0", Side::Sell, 500, 3);
  rest(*s, "LAB:CL_OPTION:1", Side::Sell, 302, 3);
  std::uint64_t child = 0;
  const auto buy = [&](SimTime now) {
    return s->gateway.on_frame(c.frame(order(++child, "LAB:STRADDLE:PAIR", Side::Buy, 802, 1)),
                               now);
  };
  const auto ask = [&](const char *alias, SimTime now) {
    return body<wire::RFQAcknowledgement>(
        only(s->gateway.on_frame(c.frame(rfq(++child + 500, alias)), now), 1)[0]);
  };
  only(buy(0), 2); // inactive: the legs imply nothing

  auto ack = ask("LAB:STRADDLE:PAIR", 0);
  assert(ack.activation_state == 2 && ack.wait_until == 250 * kMs &&
         ack.active_until == 5'250 * kMs);
  only(buy(100 * kMs), 2);                   // still waiting
  ack = ask("LAB:STRADDLE:PAIR", 100 * kMs); // no extension
  assert(ack.activation_state == 2 && ack.wait_until == 250 * kMs);
  // A leg RFQ and another strategy's RFQ activate nothing here.
  assert(ask("LAB:CL_OPTION:0", 100 * kMs).activation_state == 1);
  assert(!ask("LAB:CL_OPTION:0", 100 * kMs).wait_until);

  const auto out = only(buy(250 * kMs), 3);
  const auto g = group(out[1]);
  assert(g.target_quantity == 1 && g.target_price == points(802, 100));
  assert(g.postings.value.size() == 2 && g.postings.value[0].position_change == 1 &&
         g.postings.value[1].position_change == 1);
  assert(g.postings.value[0].allocated_price == points(5) &&
         g.postings.value[1].allocated_price == points(302, 100)); // source economics
  // The premium is debited: 5.00 + 3.02 a lot at multiplier 1,000.
  assert(g.settlements.value.size() == 1 && g.settlements.value[0].exact == points(-8'020) &&
         g.settlements.value[0].rounded.amount == -8'020 * 100'000'000LL);
  assert(ask("LAB:STRADDLE:PAIR", 300 * kMs).activation_state == 3);
  // The vertical shares a leg but was never requested.
  rest(*s, "LAB:CL_OPTION:2", Side::Buy, 100, 1);
  only(s->gateway.on_frame(c.frame(order(++child, "LAB:VERTICAL:PAIR", Side::Buy, 400, 1)),
                           300 * kMs),
       2);

  // Any option of the group leaving OPEN ends the activation; an RFQ is refused meanwhile.
  s->engine.set_state(local("LAB:CL_OPTION:7"), TradingState::halted);
  only(buy(400 * kMs), 2);
  assert(reason(only(s->gateway.on_frame(c.frame(rfq(900, "LAB:STRADDLE:PAIR")), 400 * kMs),
                     1)[0]) == code(ReasonCode::not_open_value));
  s->engine.set_state(local("LAB:CL_OPTION:7"), TradingState::open);
  only(buy(500 * kMs), 2); // reopening does not restore it

  // A new request runs its own wait and window, then lapses.
  ack = ask("LAB:STRADDLE:PAIR", 1'000 * kMs);
  assert(ack.activation_state == 2 && ack.wait_until == 1'250 * kMs);
  only(buy(1'250 * kMs), 3);
  only(buy(6'250 * kMs), 2);
  assert(ask("LAB:CL_OPTION:0", 6'250 * kMs).activation_state == 1 &&
         s->activation.status(local("LAB:STRADDLE:PAIR")).state ==
             OptionActivation::State::Inactive);
}

void direct_pairs_and_gd() {
  auto s = options_segment();
  Client c{kEnergy};
  login(*s, c);
  // Direct vertical: the first leg at its anchor (frozen reference 70), the last solved.
  rest(*s, "LAB:VERTICAL:PAIR", Side::Sell, 150, 1);
  auto g = group(only(
      s->gateway.on_frame(c.frame(order(1, "LAB:VERTICAL:PAIR", Side::Buy, 150, 1)), 0), 3)[1]);
  assert(g.postings.value.size() == 2 && g.postings.value[0].position_change == 1 &&
         g.postings.value[1].position_change == -1);
  assert(atlas::subtract(g.postings.value[0].allocated_price, g.postings.value[1].allocated_price)
             .value() == points(150, 100));

  // Direct GD at 2.50: the sold group at its fair reference 2, the bought group solved to 4.50.
  rest(*s, "LAB:GD:OPTIONS", Side::Buy, 250, 1);
  g = group(
      only(s->gateway.on_frame(c.frame(order(2, "LAB:GD:OPTIONS", Side::Sell, 250, 1)), 0), 3)[1]);
  assert(g.postings.value.size() == 6);
  for (std::size_t k = 0; k < 6; ++k) {
    assert(g.postings.value[k].position_change == (k < 3 ? -1 : 1));
    assert(g.postings.value[k].allocated_price == (k < 3 ? points(9, 2) : points(2)));
  }

  // Direct GD at -3.00 would put the solved group at a premium of -1: refused, nothing trades.
  rest(*s, "LAB:GD:OPTIONS", Side::Buy, -300, 1);
  const auto refused =
      only(s->gateway.on_frame(c.frame(order(20, "LAB:GD:OPTIONS", Side::Sell, -300, 1)), 0), 1);
  assert(reason(refused[0]) == code(ReasonCode::invalid_price_value));
  assert(s->engine.book(local("LAB:GD:OPTIONS")).best_bid() == -300);
  const auto &gd = s->engine.book(local("LAB:GD:OPTIONS"));
  assert(s->engine.cancel(gd.displayed_orders(Side::Buy, -300).front().handle));

  // Implied GD: three bought calls and three sold ones, quoted as the difference of the averages.
  for (const char *alias :
       {"LAB:CL_OPTION:CALL70:M1", "LAB:CL_OPTION:CALL70:M2", "LAB:CL_OPTION:CALL70:M3"})
    rest(*s, alias, Side::Sell, 410, 1);
  rest(*s, "LAB:CL_OPTION:CALL75:M1", Side::Buy, 200, 1);
  rest(*s, "LAB:CL_OPTION:CALL75:M2", Side::Buy, 190, 1);
  rest(*s, "LAB:CL_OPTION:CALL75:M3", Side::Buy, 180, 1);
  assert(body<wire::RFQAcknowledgement>(
             only(s->gateway.on_frame(c.frame(rfq(700, "LAB:GD:OPTIONS")), 0), 1)[0])
             .activation_state == 2);
  g = group(
      only(s->gateway.on_frame(c.frame(order(3, "LAB:GD:OPTIONS", Side::Buy, 220, 1)), 250 * kMs),
           3)[1]);
  assert(g.target_price == points(220, 100) && g.postings.value.size() == 6); // 4.10 - 1.90
  assert(g.postings.value[0].allocated_price == points(410, 100) &&
         g.postings.value[5].allocated_price == points(180, 100));
}

// The strategy's public SecurityStatus carries its activation and follows it.
void public_activation() {
  auto s = options_segment();
  Client c{kEnergy};
  login(*s, c);
  const auto definitions = load_definitions(
      ATLAS_SOURCE_DIR "/scenarios/shared/foundation/catalog.json", catalog_hash(shared()));
  auto md = make_publisher(shared(), kEnergy, s->engine, definitions, nullptr, &s->activation);
  const auto straddle = instrument(*catalog(), "LAB:STRADDLE:PAIR").id.bytes();
  const auto future = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  const auto read = [&](const Packets &packets) {
    std::optional<std::uint8_t> seen;
    for (const auto &bytes : packets) {
      const auto d = wire::decode_market(bytes);
      for (const auto &m : d.frame->messages)
        if (const auto *st = std::get_if<wire::SecurityStatus>(&m.payload)) {
          if (st->instrument_id == straddle)
            seen = st->activation_state;
          else if (st->instrument_id == future)
            assert(!st->activation_state);
        }
    }
    return seen;
  };
  assert(read(md->open()) == 1);
  only(s->gateway.on_frame(c.frame(rfq(1, "LAB:STRADDLE:PAIR")), 0), 1);
  assert(read(md->publish()) == 2);
  // A recovery snapshot carries it too, valid under the shared schema.
  wire::ChunkAssembly assembly(wire::kRecoverySnapshotChunks, wire::kRecoverySnapshotBytes);
  wire::ChannelCut cut;
  const auto ask =
      wire::encode(wire::RecoveryFrame{shared().configuration.run.bytes(), kEnergy, 1, id(70),
                                       wire::SnapshotRequest{{{straddle}}, {}}});
  for (const auto &bytes : md->recover(ask.value())) {
    const auto f = wire::decode_recovery(bytes);
    if (const auto *chunk = std::get_if<wire::SnapshotChunk>(&f.frame->payload)) {
      assert(assembly.add(chunk->snapshot_id, chunk->index, chunk->count, chunk->whole_hash,
                          chunk->content.value));
      cut = chunk->cut;
    }
  }
  const auto json = wire::validate_market_snapshot(assembly.complete().value(),
                                                   shared().configuration.run.bytes(), cut);
  assert(json && json.value().find(R"("activation_state":"WAITING")") != std::string::npos);
  s->activation.advance(250 * kMs);
  assert(read(md->publish()) == 3);
  s->activation.advance(5'250 * kMs);
  assert(read(md->publish()) == 1 && md->publish().empty());
}

// An implied straddle offer ranks by its latest leg against a direct offer at the same price.
void aggregate_time_priority() {
  const std::uint32_t straddle = local("LAB:STRADDLE:PAIR"), call = local("LAB:CL_OPTION:0");
  for (const bool direct_first : {false, true}) {
    auto s = options_segment();
    s->engine.set_active(straddle, true);
    if (direct_first)
      rest(*s, "LAB:STRADDLE:PAIR", Side::Sell, 802, 1);
    rest(*s, "LAB:CL_OPTION:0", Side::Sell, 500, 1);
    rest(*s, "LAB:CL_OPTION:1", Side::Sell, 302, 1);
    if (!direct_first)
      rest(*s, "LAB:STRADDLE:PAIR", Side::Sell, 802, 1);
    const auto r = s->engine.submit(straddle, {98, Side::Buy, 802, 1, Tif::Ioc});
    assert(r.filled == 1 && r.executions[0].implied == !direct_first);
    assert(s->engine.book(straddle).best_ask().has_value() == !direct_first);
    assert(s->engine.book(call).best_ask().has_value() == direct_first);
  }
}

// A leg's display slice that refreshes is new liquidity: the aggregate loses its place to a
// direct offer that was resting before the refresh.
void refreshed_slice_renews_the_aggregate() {
  const std::uint32_t straddle = local("LAB:STRADDLE:PAIR"), call = local("LAB:CL_OPTION:0");
  auto s = options_segment();
  s->engine.set_active(straddle, true);
  assert(s->engine.submit(call, {99, Side::Sell, 500, 2, Tif::Day, 1}).rested == 2); // shows 1
  rest(*s, "LAB:CL_OPTION:1", Side::Sell, 302, 2);
  rest(*s, "LAB:STRADDLE:PAIR", Side::Sell, 802, 1);
  // The legs are older: implied first. That takes the call's slice, which refreshes.
  auto r = s->engine.submit(straddle, {98, Side::Buy, 802, 1, Tif::Ioc});
  assert(r.filled == 1 && r.executions[0].implied);
  r = s->engine.submit(straddle, {98, Side::Buy, 802, 1, Tif::Ioc});
  assert(r.filled == 1 && !r.executions[0].implied);
}

// A bust returns the premium the fill debited; the fee stays.
void bust_returns_premium() {
  NativeOptions native;
  native.options = true;
  const auto account = make_account(shared());
  Segment s(gateway_config(shared(), kEnergy), catalog(), account, native);
  Client c{kEnergy};
  login(s, c);
  rest(s, "LAB:CL_OPTION:0", Side::Sell, 500, 1);
  const auto before = account->cash_balance();
  only(s.gateway.on_frame(c.frame(order(1, "LAB:CL_OPTION:0", Side::Buy, 500, 1)), 0), 3);
  const auto fee = account->fee_total();
  assert(fee > 0 && account->cash_balance() == before - 5'000 * 100'000'000LL - fee);
  assert(s.gateway.correct(0, std::nullopt).size() == 1);
  assert(account->cash_balance() == before - fee);
}

// Background quotes around a tick-band boundary (0.10) land on each band's own grid.
void background_across_bands() {
  auto s = options_segment();
  const std::uint32_t call = local("LAB:CL_OPTION:0"); // 0.01 below 0.10, 0.05 from there
  GeneratorConfig config;
  config.initial_levels = 5;
  int below = 0, above = 0;
  // Anchored at 0.09: offers step up into the coarser band.
  BackgroundGenerator generator(config, {{call, 9, 9, 1, &s->engine, {}}},
                                [&](const GeneratorAction &a) {
                                  assert(a.handle != 0); // never refused as off-tick
                                  assert(a.price < 10 || a.price % 5 == 0);
                                  ++(a.price < 10 ? below : above);
                                });
  generator.initialize(0);
  assert(below > 0 && above > 0);
}

// Over a long run the price itself drifts across the boundary: every order stays on its band's
// grid, additions stay passive, and nothing is refused except below the price guard.
void background_drifts_across_bands() {
  auto s = options_segment();
  const std::uint32_t call = local("LAB:CL_OPTION:0");
  GeneratorConfig config;
  config.initial_levels = 1;
  config.max_ticks = 2;
  int below = 0, above = 0, traded = 0;
  BackgroundGenerator generator(config, {{call, 9, 10, 1, &s->engine, {}}},
                                [&](const GeneratorAction &a) {
                                  if (a.kind == GeneratorAction::Kind::Cancel)
                                    return;
                                  assert(a.price < 10 || a.price % 5 == 0);
                                  assert(a.handle != 0 || a.price < 0);
                                  if (a.kind == GeneratorAction::Kind::Add) {
                                    assert(a.filled == 0);
                                    ++(a.price < 10 ? below : above);
                                  } else {
                                    traded += a.filled > 0;
                                  }
                                });
  generator.initialize(0);
  for (SimTime step = 1; step <= 20'000; ++step)
    generator.step(step * kMs);
  assert(below > 100 && above > 100 && traded > 0);
}

// CreateUDS: a recognized shape over existing options resolves to its listed definition.
void create_uds() {
  auto s = options_segment();
  Client c{kEnergy};
  login(*s, c);
  const auto leg = [](const char *alias, std::uint8_t side, std::uint64_t ratio = 1) {
    return wire::UDSLeg{instrument(*catalog(), alias).id.bytes(), side, ratio};
  };
  const auto create = [&](std::uint64_t n, wire::UDSShapeCode shape, std::vector<wire::UDSLeg> legs,
                          SimTime now = 0) {
    return only(
        s->gateway.on_frame(
            c.frame(wire::CreateUDS{
                id(n), id(n + 50), 1, static_cast<std::uint16_t>(shape), {std::move(legs)}}),
            now),
        1)[0];
  };
  const auto vertical = wire::UDSShapeCode::vertical_value;
  auto ack = body<wire::UDSAcknowledgement>(
      create(1, vertical, {leg("LAB:CL_OPTION:2", 2), leg("LAB:CL_OPTION:0", 1)})); // any order
  assert(ack.instrument_id == instrument(*catalog(), "LAB:VERTICAL:PAIR").id.bytes() &&
         ack.definition_id == id(51) && !ack.authoritative_definition_pending);
  // Creation in an OPEN group started the automatic RFQ.
  assert(s->activation.status(local("LAB:VERTICAL:PAIR")).state ==
         OptionActivation::State::Waiting);
  // An equivalent request is the same definition, and does not extend the wait.
  ack = body<wire::UDSAcknowledgement>(
      create(2, vertical, {leg("LAB:CL_OPTION:0", 1), leg("LAB:CL_OPTION:2", 2)}, 100 * kMs));
  assert(ack.definition_id == id(51) &&
         s->activation.status(local("LAB:VERTICAL:PAIR")).wait_until == 250 * kMs);

  const auto refused = [&](const std::vector<std::uint8_t> &frame) {
    return reason(frame) == code(ReasonCode::unsupported_definition_value);
  };
  // Reversed sides, an unlisted ratio, a futures leg, a nested leg and a repeated leg.
  assert(refused(create(3, vertical, {leg("LAB:CL_OPTION:0", 2), leg("LAB:CL_OPTION:2", 1)})));
  assert(refused(create(4, vertical, {leg("LAB:CL_OPTION:0", 1, 2), leg("LAB:CL_OPTION:2", 2)})));
  assert(refused(create(5, wire::UDSShapeCode::sa_value,
                        {leg("LAB:CL:M01", 1), leg("LAB:CL:M02", 1), leg("LAB:CL:M03", 1)})));
  assert(refused(create(6, vertical, {leg("LAB:STRADDLE:PAIR", 1), leg("LAB:CL_OPTION:2", 2)})));
  assert(refused(create(7, vertical, {leg("LAB:CL_OPTION:0", 1), leg("LAB:CL_OPTION:0", 2)})));

  // Outside OPEN the definition is acknowledged and nothing activates.
  s->engine.set_state(local("LAB:CL_OPTION:5"), TradingState::halted);
  ack = body<wire::UDSAcknowledgement>(
      create(8, wire::UDSShapeCode::straddle_value,
             {leg("LAB:CL_OPTION:0", 1), leg("LAB:CL_OPTION:1", 1)}, 200 * kMs));
  assert(ack.instrument_id == instrument(*catalog(), "LAB:STRADDLE:PAIR").id.bytes() &&
         s->activation.status(local("LAB:STRADDLE:PAIR")).state ==
             OptionActivation::State::Inactive);
}

// The scripted path: RFQ as a scenario event, activation applied by the next exchange event.
void scripted_rfq_run() {
  const std::filesystem::path file = ATLAS_SOURCE_DIR "/scenarios/marketlab/option-rfq.json";
  const Scenario s = load_scenario(file, *catalog());
  assert(s.native.options && s.events[3].kind == ScenarioEvent::Kind::Rfq);
  std::string digests;
  for (int round = 0; round < 2; ++round) {
    Exchange e(shared(), kBundle, 1, false, s);
    auto &engine = e.endpoints().at(kEnergy).segment.engine;
    run_virtual(e, shared().configuration.run.bytes(), 200 * kMs);
    assert(engine.book(local("LAB:STRADDLE:PAIR")).best_bid() == 805); // still waiting
    Exchange full(shared(), kBundle, 1, false, s);
    auto &done = full.endpoints().at(kEnergy).segment.engine;
    run_virtual(full, shared().configuration.run.bytes(), 400 * kMs);
    assert(!done.book(local("LAB:STRADDLE:PAIR")).best_bid() &&
           !done.book(local("LAB:CL_OPTION:0")).best_ask() &&
           done.book(local("LAB:STRADDLE:PAIR")).last_trade() == 802);
    assert(round == 0 || digests == full.digests());
    digests = full.digests();
  }
  // With a background market the option outrights are quoted, the same way each run.
  Scenario quoted = s;
  quoted.background = true;
  quoted.events.clear();
  for (int round = 0; round < 2; ++round) {
    Exchange e(shared(), kBundle, 1, true, quoted);
    run_virtual(e, shared().configuration.run.bytes(), 400 * kMs);
    const auto &engine = e.endpoints().at(kEnergy).segment.engine;
    for (const char *alias : {"LAB:CL_OPTION:0", "LAB:CL_OPTION:CALL75:M3"})
      assert(engine.book(local(alias)).best_bid() && engine.book(local(alias)).best_ask());
    assert(!engine.book(local("LAB:STRADDLE:PAIR")).best_bid());
    assert(round == 0 || digests == e.digests());
    digests = e.digests();
  }
  // Options stay out of a scenario that does not ask for them.
  const auto path = temp("marketlab_options_scenario.json");
  std::ofstream(path) << R"({"schema_version":"marketlab-scenario/1","events":[
      {"time_ns":"0","type":"RFQ","instrument":"LAB:STRADDLE:PAIR"}]})";
  bool refused = false;
  try {
    load_scenario(path, *catalog());
  } catch (const std::runtime_error &) {
    refused = true;
  }
  std::filesystem::remove(path);
  assert(refused);
}

} // namespace

int main() {
  admission();
  tick_bands();
  rfq_lifecycle_and_implied_straddle();
  direct_pairs_and_gd();
  aggregate_time_priority();
  refreshed_slice_renews_the_aggregate();
  bust_returns_premium();
  background_across_bands();
  background_drifts_across_bands();
  create_uds();
  public_activation();
  scripted_rfq_run();
  std::puts("options_test: all passed");
  return 0;
}
