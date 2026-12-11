// V2 financial integration tests using literal approved outcomes and real gateway
// wire frames. Staged refusal must preserve live source depth and account state.
// Calendar tests distinguish private leaf allocations from three public strategy
// prints; coarse SP OUT verifies the named source-price improvement in both directions.
#define BOOST_TEST_MODULE MarketlabCatalogV2
#include "marketlab/exchange.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/tcp_server.hpp"
#include <atlas/contracts/native.hpp>
#include <atlas/execution/correction_accounting.hpp>
#include <boost/test/included/unit_test.hpp>
#include <nlohmann/json.hpp>
#include <thread>

using namespace marketlab;
namespace wire = atlas::wire;
namespace {
// Exact literal whole-unit financial values, independent of the matcher implementation.
atlas::Rational r(std::int64_t n, std::int64_t d = 1) {
  return atlas::Rational::make(n, d).value();
}
// Produce test-side opaque client identities using the existing LAB wire convention.
wire::Id identity(std::uint64_t n) { return atlas::CommandId::generated(1, n).value().bytes(); }
struct Harness {
  std::shared_ptr<const atlas::SharedContractBundle> shared;
  std::shared_ptr<FuturesAccount> account;
  NativeOptions native;
  std::unique_ptr<Segment> segment;
  std::uint64_t sequence = 1;
  std::uint32_t endpoint;
  // Admit the same reviewed v2 bundle used by the independent contract checker.
  explicit Harness(std::uint32_t id) : endpoint(id) {
    auto loaded =
        atlas::load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
    if (!loaded)
      throw std::runtime_error(loaded.error().code + ":" + loaded.error().path);
    shared = loaded.value();
    account = make_account(*shared, true);
    native.selected_instruments = shared->configuration.v2->instruments;
    segment = std::make_unique<Segment>(gateway_config(*shared, id), shared->foundation->catalog,
                                        account, native);
    wire::Connect connect{identity(900),
                          identity(901),
                          0,
                          0,
                          config_hash(*shared).bytes,
                          catalog_hash(*shared).bytes,
                          {}};
    auto result = send(connect, 0);
    if (result.size() != 1)
      throw std::runtime_error("handshake failed");
  }
  // Send a complete canonical gateway frame; every test uses the real session reducer.
  Frames send(wire::GatewayPayload payload, std::uint64_t seq) {
    auto encoded = wire::encode(wire::GatewayFrame{shared->configuration.run.bytes(), seq ? 1U : 0U,
                                                   seq, endpoint, std::move(payload)});
    if (!encoded)
      throw std::runtime_error("test frame failed encoding");
    return segment->gateway.on_frame(encoded.value(), 0);
  }
  // Submit one IOC using the catalog's exact version/scale and existing wire tag.
  Frames take(std::uint32_t id, Side side, Price price, std::uint64_t quantity) {
    const auto *spec =
        shared->foundation->catalog->find(atlas::InstrumentId::generated(1, id).value());
    wire::NewOrder order{identity(sequence + 100000),
                         identity(sequence),
                         spec->id.bytes(),
                         spec->catalog_epoch.value(),
                         spec->definition_version,
                         static_cast<std::uint8_t>(side == Side::Buy ? 1 : 2),
                         1,
                         1,
                         quantity,
                         price};
    return send(order, sequence++);
  }
  // Execute a real TCP session over the same private LAB frames after liquidity
  // setup, then join the sole server owner before inspecting financial state.
  Frames take_tcp(std::uint32_t id, Side side, Price price, std::uint64_t quantity) {
    namespace asio = boost::asio;
    using asio::ip::tcp;
    segment->gateway.on_disconnect();
    asio::io_context io;
    SegmentServer server(io, tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0),
                         segment->gateway, [] { return SimTime(0); });
    server.start();
    std::jthread owner([&] { io.run(); });
    // Destroyed before owner, so an early exit stops io before the join (Apple libc++ lacks
    // std::stop_callback).
    const struct StopIo {
      boost::asio::io_context &io;
      ~StopIo() { io.stop(); }
    } stop_io{io};
    asio::io_context client_io;
    tcp::socket socket(client_io);
    socket.connect({asio::ip::make_address("127.0.0.1"), server.port()});
    const auto write = [&](wire::GatewayPayload payload, std::uint64_t seq) {
      const auto bytes =
          wire::encode(wire::GatewayFrame{shared->configuration.run.bytes(), seq ? 1U : 0U, seq,
                                          endpoint, std::move(payload)})
              .value();
      asio::write(socket, asio::buffer(bytes));
    };
    const auto read = [&] {
      std::vector<std::uint8_t> bytes(4);
      asio::read(socket, asio::buffer(bytes));
      std::uint32_t size = 0;
      for (std::size_t index = 0; index < 4; ++index)
        size |= std::uint32_t(bytes[index]) << (8 * index);
      if (size < 4 || size > 65536)
        throw std::runtime_error("TCP report length");
      bytes.resize(size);
      asio::read(socket, asio::buffer(bytes.data() + 4, bytes.size() - 4));
      return bytes;
    };
    write(wire::Connect{identity(900),
                        identity(901),
                        1,
                        0,
                        config_hash(*shared).bytes,
                        catalog_hash(*shared).bytes,
                        {}},
          0);
    auto ready = wire::decode_gateway(read());
    if (!ready || !std::holds_alternative<wire::SessionReady>(ready.frame->payload))
      throw std::runtime_error("TCP handshake");
    const auto *spec =
        shared->foundation->catalog->find(atlas::InstrumentId::generated(1, id).value());
    write(wire::NewOrder{identity(100001), identity(1), spec->id.bytes(),
                         spec->catalog_epoch.value(), spec->definition_version,
                         static_cast<std::uint8_t>(side == Side::Buy ? 1 : 2), 1, 1, quantity,
                         price},
          1);
    Frames frames;
    for (;;) {
      auto bytes = read();
      auto decoded = wire::decode_gateway(bytes);
      if (!decoded)
        throw std::runtime_error("TCP report invalid");
      if (const auto *reject = std::get_if<wire::Reject>(&decoded.frame->payload))
        throw std::runtime_error("TCP rejection: " + reject->detail.value);
      const auto *report = std::get_if<wire::OrderReport>(&decoded.frame->payload);
      const bool terminal = report && report->state.terminal_reason.has_value();
      frames.push_back(std::move(bytes));
      if (terminal)
        break;
    }
    asio::post(io, [&] {
      server.stop();
      io.stop();
    });
    owner.join();
    return frames;
  }
  // Rest direct scripted customer liquidity without creating an engine client child.
  void rest(std::uint32_t id, Side side, Price price, Qty quantity) {
    auto result = segment->engine.submit(id, {160, side, price, quantity, Tif::Day});
    if (!result.accepted() || result.rested != quantity)
      throw std::runtime_error("resting fixture failed");
  }
};
// Reassemble only hash-verified complete economic groups from the actual gateway reports.
std::vector<wire::EconomicGroup> groups(const Frames &frames) {
  std::vector<wire::EconomicGroup> result;
  for (const auto &frame : frames) {
    auto decoded = wire::decode_gateway(frame);
    if (!decoded)
      throw std::runtime_error("invalid report");
    if (const auto *fragment = std::get_if<wire::ExecutionFragment>(&decoded.frame->payload)) {
      if (atlas::sha256({reinterpret_cast<const char *>(fragment->fragment.value.data()),
                         fragment->fragment.value.size()})
              .bytes != fragment->group_hash)
        throw std::runtime_error("economic group hash mismatch");
      auto group = wire::decode_group(fragment->fragment.value);
      if (!group)
        throw std::runtime_error("incomplete economic group");
      result.push_back(*group.frame);
    }
  }
  return result;
}
} // namespace

// FIN-02/04: direct allocations are checked before accepted orders, depth or account changes.
BOOST_AUTO_TEST_CASE(direct_ab_refusal_and_pk_zero_mean_change) {
  Harness h(3);
  h.rest(58, Side::Sell, 200, 2);
  const auto before = h.segment->engine.book(58).depth_at(Side::Sell, 200);
  const auto revision = h.account->revision();
  const auto refused = h.take(58, Side::Buy, 200, 1);
  BOOST_REQUIRE_EQUAL(refused.size(), 1);
  const auto decoded = wire::decode_gateway(refused[0]);
  BOOST_REQUIRE(decoded);
  const auto *reject = std::get_if<wire::Reject>(&decoded.frame->payload);
  BOOST_REQUIRE(reject);
  BOOST_CHECK(reject->detail.value.find("ALLOCATION_BOUNDS") != std::string::npos);
  BOOST_CHECK_EQUAL(h.segment->engine.book(58).depth_at(Side::Sell, 200), before);
  BOOST_CHECK_EQUAL(h.account->revision(), revision);
  h.rest(59, Side::Sell, 2, 2);
  const auto result = groups(h.take(59, Side::Buy, 2, 1));
  BOOST_REQUIRE_EQUAL(result.size(), 1);
  BOOST_REQUIRE_EQUAL(result[0].postings.value.size(), 4);
  for (const auto &posting : result[0].postings.value)
    BOOST_CHECK(posting.allocated_price == r(3501, 50));
  BOOST_CHECK(result[0].settlements.value.empty());
  Harness fx(4);
  fx.rest(95, Side::Sell, 1, 2);
  const auto fx_before = fx.account->revision();
  const auto off_tick = fx.take(95, Side::Buy, 1, 1);
  BOOST_REQUIRE_EQUAL(off_tick.size(), 1);
  const auto rejected = wire::decode_gateway(off_tick[0]);
  BOOST_REQUIRE(rejected);
  const auto *precision = std::get_if<wire::Reject>(&rejected.frame->payload);
  BOOST_REQUIRE(precision);
  BOOST_CHECK(precision->detail.value.find("ALLOCATION_PRECISION") != std::string::npos);
  BOOST_CHECK_EQUAL(fx.segment->engine.book(95).depth_at(Side::Sell, 1), 2);
  BOOST_CHECK_EQUAL(fx.account->revision(), fx_before);
}

// SA direct keeps its EXISTING_TAG_RULE in v2: every leg at the strategy price, none solved.
BOOST_AUTO_TEST_CASE(sa_direct_legs_all_at_the_strategy_price) {
  Harness h(1);
  h.rest(55, Side::Sell, 7001, 2);
  const auto result = groups(h.take(55, Side::Buy, 7001, 1));
  BOOST_REQUIRE_EQUAL(result.size(), 1);
  BOOST_REQUIRE_EQUAL(result[0].postings.value.size(), 3);
  for (const auto &posting : result[0].postings.value)
    BOOST_CHECK(posting.allocated_price == r(7001, 100));
}

// A reversed tie-order run reverses the calendar-built BF recipes too, and the calendar terms keep
// naming the front (+1) and back (-1) calendar whatever their slot order.
BOOST_AUTO_TEST_CASE(reversed_ties_cover_calendar_recipes) {
  Harness standard(1);
  NativeOptions native = standard.native;
  native.reverse_ties = true;
  const Segment reversed(gateway_config(*standard.shared, 1), standard.shared->foundation->catalog,
                         standard.account, native);
  const auto key = [](const Recipe &recipe) {
    std::vector<std::size_t> out{recipe.allocation_policy, recipe.parts.size()};
    for (const auto &source : recipe.sources)
      out.push_back(source.slot);
    return out;
  };
  for (const std::uint32_t bf : {51U}) { // the endpoint-1 calendar-built BF
    const auto &forward = standard.segment->engine.recipes(bf);
    const auto &backward = reversed.engine.recipes(bf);
    BOOST_REQUIRE_EQUAL(forward.size(), backward.size());
    BOOST_REQUIRE_GT(forward.size(), 1U);
    for (std::size_t n = 0; n < forward.size(); ++n)
      BOOST_CHECK(key(forward[n]) == key(backward[forward.size() - 1 - n]));
    for (const auto &recipe : forward)
      for (const auto &part : recipe.parts) {
        if (part.price.size() >= 1)
          BOOST_CHECK_EQUAL(recipe.sources.at(part.price[0].source).sign, 1);
        if (part.price.size() == 2)
          BOOST_CHECK_EQUAL(recipe.sources.at(part.price[1].source).sign, -1);
      }
  }
}

// FIN-05: two directly resting calendars produce one joint allocation and three strategy prints.
BOOST_AUTO_TEST_CASE(two_calendar_butterfly_joint_prices_and_public_cardinality) {
  Harness h(1);
  h.rest(48, Side::Sell, 100, 3);
  h.rest(85, Side::Buy, 50, 4);
  const auto result = groups(h.take(51, Side::Buy, 50, 2));
  BOOST_REQUIRE_EQUAL(result.size(), 1);
  const auto &postings = result[0].postings.value;
  BOOST_REQUIRE_EQUAL(postings.size(), 3);
  BOOST_CHECK(postings[0].allocated_price == r(70));
  BOOST_CHECK(postings[1].allocated_price == r(69));
  BOOST_CHECK(postings[2].allocated_price == r(137, 2));
  BOOST_CHECK_EQUAL(postings[0].position_change, 2);
  BOOST_CHECK_EQUAL(postings[1].position_change, -4);
  BOOST_CHECK_EQUAL(postings[2].position_change, 2);
  BOOST_CHECK(result[0].settlements.value.empty());
  BOOST_CHECK_EQUAL(h.segment->engine.book(48).depth_at(Side::Sell, 100), 1);
  BOOST_CHECK_EQUAL(h.segment->engine.book(85).depth_at(Side::Buy, 50), 2);
  for (auto id : {1U, 2U, 3U})
    BOOST_CHECK(h.segment->engine.book(id).take_changes().trades.empty());
  for (auto id : {48U, 85U, 51U}) {
    auto changes = h.segment->engine.book(id).take_changes();
    BOOST_REQUIRE_EQUAL(changes.trades.size(), 1);
    BOOST_CHECK_EQUAL(changes.trades[0].qty, 2);
  }
}

// FIN-06: selling/buying the coarse back leg improves the source calendar quote exactly once.
BOOST_AUTO_TEST_CASE(coarse_sp_rounding_improves_source_both_directions) {
  for (bool buy : {false, true}) {
    Harness h(3);
    h.rest(90, buy ? Side::Buy : Side::Sell, 50, 5);
    h.rest(87, buy ? Side::Sell : Side::Buy, 999525, 10);
    const auto reports =
        groups(h.take(88, buy ? Side::Buy : Side::Sell, buy ? 999500 : 999450, 10));
    BOOST_REQUIRE_EQUAL(reports.size(), 1);
    BOOST_CHECK_EQUAL(reports[0].target_quantity, 5);
    BOOST_CHECK(reports[0].target_price == (buy ? r(1999, 20) : r(19989, 200)));
    auto spread = h.segment->engine.book(90).take_changes();
    BOOST_REQUIRE_EQUAL(spread.trades.size(), 1);
    BOOST_CHECK_EQUAL(spread.trades[0].price, buy ? 25 : 75);
    BOOST_CHECK_EQUAL(h.segment->engine.book(87).depth_at(buy ? Side::Sell : Side::Buy, 999525), 5);
  }
}

// FIN-07: private middle/back prices remain exact off-grid; only the three strategies print.
BOOST_AUTO_TEST_CASE(coarse_calendar_butterfly_private_precision) {
  Harness h(3);
  h.rest(90, Side::Buy, 150, 2);
  h.rest(91, Side::Sell, 100, 2);
  const auto reports = groups(h.take(92, Side::Sell, 50, 2));
  BOOST_REQUIRE_EQUAL(reports.size(), 1);
  BOOST_REQUIRE_EQUAL(reports[0].postings.value.size(), 3);
  BOOST_CHECK(reports[0].postings.value[0].allocated_price == r(39981, 400));
  BOOST_CHECK(reports[0].postings.value[1].allocated_price == r(1599, 16));
  BOOST_CHECK(reports[0].postings.value[2].allocated_price == r(39971, 400));
  for (auto id : {87U, 88U, 89U})
    BOOST_CHECK(h.segment->engine.book(id).take_changes().trades.empty());
  for (auto id : {90U, 91U, 92U})
    BOOST_CHECK_EQUAL(h.segment->engine.book(id).take_changes().trades.size(), 1);
}

// MATCH-01/03: futures T/K profiles retain exact policy IDs and active maker budgets.
BOOST_AUTO_TEST_CASE(futures_matching_policy_ids_and_entitlements) {
  Harness rates(3), fx(4);
  BOOST_CHECK(rates.segment->engine.book(30).allocation().top);
  BOOST_CHECK_EQUAL(rates.segment->engine.book(58).allocation().lmm_bp.size(), 2);
  BOOST_CHECK_EQUAL(fx.segment->engine.book(95).allocation().fifo_share_pct, 40);
  auto &engine = rates.segment->engine;
  BOOST_REQUIRE(engine.submit(58, {1, Side::Sell, 7000, 50, Tif::Day, 0, 1}).accepted());
  BOOST_REQUIRE(engine.submit(58, {2, Side::Sell, 7000, 50, Tif::Day, 0, 2}).accepted());
  auto result = engine.submit(58, {3, Side::Buy, 7000, 10, Tif::Ioc});
  BOOST_CHECK_EQUAL(result.filled, 10);
  // A maker outside the target's approved identity list is rejected before book mutation.
  BOOST_CHECK_THROW(engine.submit(58, {4, Side::Sell, 7000, 1, Tif::Day, 0, 3}),
                    std::runtime_error);
  BOOST_CHECK_THROW(engine.submit(30, {4, Side::Sell, 7000, 1, Tif::Day, 0, 1}),
                    std::runtime_error);
  for (const auto *profile :
       {&rates.segment->engine.book(58).allocation(), &fx.segment->engine.book(95).allocation()}) {
    const std::vector<AllocOrder> orders{{1, 1000, false, 0, 1}, {2, 1000, false, 0, 2}};
    std::map<AllocHandle, Qty> budgets;
    for (const auto &part : allocate(orders, 100, *profile, 1))
      if (part.stage == AllocStage::Lmm)
        budgets[part.handle] += part.qty;
    BOOST_CHECK_EQUAL(budgets[1], 5);
    BOOST_CHECK_EQUAL(budgets[2], 6);
    // At one lot, the older eligible maker wins even when its percentage is smaller.
    const auto shortage = allocate(orders, 1, *profile, 1);
    BOOST_REQUIRE_EQUAL(shortage.size(), 1);
    BOOST_CHECK_EQUAL(shortage[0].handle, 1);
    BOOST_CHECK(shortage[0].stage == AllocStage::Lmm);
  }
}

// COR-01/02: retained IOC history and charged fees survive economic bust/repricing.
BOOST_AUTO_TEST_CASE(futures_corrections_retain_fees_and_terminal_ioc) {
  for (bool reprice : {false, true}) {
    Harness h(1);
    const auto cash = h.account->cash_balance();
    h.rest(1, Side::Sell, 7000, 5);
    const auto fills = groups(h.take(1, Side::Buy, 7000, 5));
    BOOST_REQUIRE_EQUAL(fills.size(), 1);
    const auto &fill = fills[0];
    BOOST_CHECK_EQUAL(h.account->cash_balance(), cash - 500000000);
    const auto revision = h.account->revision();
    const auto corrected =
        h.segment->gateway.correct(1, reprice ? std::optional(r(7001, 100)) : std::nullopt);
    BOOST_CHECK_EQUAL(h.account->revision(), revision + 1);
    BOOST_CHECK_EQUAL(h.account->cash_balance(), cash - 500000000);
    BOOST_CHECK_EQUAL(h.account->fee_total(), 500000000);
    BOOST_CHECK_EQUAL(h.account->economic_quantity(fill.child_id), reprice ? 5 : 0);
    const auto &child = h.account->orders.at(fill.child_id).state;
    BOOST_CHECK_EQUAL(child.filled, 5);
    BOOST_CHECK_EQUAL(child.leaves, 0);
    BOOST_REQUIRE(child.terminal_reason);
    const auto replacements = groups(corrected);
    BOOST_CHECK_EQUAL(replacements.size(), reprice ? 1 : 0);
    if (reprice) {
      BOOST_CHECK(replacements[0].postings.value[0].allocated_price == r(7001, 100));
      BOOST_CHECK(replacements[0].settlements.value.empty());
      const auto entry = atlas::multiply(replacements[0].target_price, r(5000));
      BOOST_REQUIRE(entry);
      BOOST_CHECK(entry.value() == r(350050));
      const auto pnl =
          atlas::multiply(atlas::subtract(r(70), replacements[0].target_price).value(), r(5000));
      BOOST_REQUIRE(pnl);
      BOOST_CHECK(pnl.value() == r(-50));
    }
    const wire::RecoveryCut cut{identity(900), 1, 1, 1, h.account->revision()};
    const auto snapshot = h.account->snapshot_json(h.shared->configuration.run.bytes(),
                                                   config_hash(*h.shared).bytes, cut);
    auto validated = atlas::validate_shared_json("v2:AccountRecovery", snapshot);
    BOOST_REQUIRE_MESSAGE(
        static_cast<bool>(validated),
        (validated ? std::string{} : validated.error().code + ":" + validated.error().path));
    const auto state = nlohmann::json::parse(snapshot);
    BOOST_CHECK_EQUAL(state.at("format_version").get<int>(), 2);
    BOOST_CHECK_EQUAL(state.at("children")[0].at("historical_filled_quantity").get<std::string>(),
                      "5");
    BOOST_CHECK_EQUAL(state.at("children")[0].at("economic_filled_quantity").get<std::string>(),
                      reprice ? "5" : "0");
    BOOST_CHECK(!state.at("children")[0].contains("parent_id"));
  }
}

// COR-03: economic identity dedup precedes stale-head validation, even after a later correction.
BOOST_AUTO_TEST_CASE(correction_redelivery_never_rolls_back_a_later_head) {
  Harness h(1);
  h.rest(1, Side::Sell, 7000, 5);
  const auto original = groups(h.take(1, Side::Buy, 7000, 5))[0];
  const auto first = h.segment->gateway.correct(1, r(7001, 100));
  const auto replacement = groups(first)[0];
  const auto association =
      std::get<wire::Correction>(wire::decode_gateway(first[0]).frame->payload);
  BOOST_CHECK(!h.account->correct(original, replacement, association.correction_id));
  h.segment->gateway.correct(2, r(3501, 50));
  const auto revision = h.account->revision();
  const auto cash = h.account->cash_balance();
  BOOST_CHECK(!h.account->correct(original, replacement, association.correction_id));
  h.account->post(replacement, {1, 0});
  BOOST_CHECK_EQUAL(h.account->revision(), revision);
  BOOST_CHECK_EQUAL(h.account->cash_balance(), cash);
  BOOST_CHECK_THROW(h.account->correct(replacement, std::nullopt, identity(999999)),
                    std::runtime_error);
  BOOST_CHECK_EQUAL(h.account->revision(), revision);
}

// COR-07: broker settlement reversal uses actual recorded cash and leaves futures wallets alone.
BOOST_AUTO_TEST_CASE(broker_actual_cash_bust_and_reprice) {
  for (bool reprice : {false, true}) {
    Account broker(identity(5000), "BROKER", {100000000000LL, atlas::CurrencyId(1)});
    broker.use_version_two();
    wire::EconomicGroup group;
    group.execution_id = identity(10);
    group.child_id = identity(11);
    group.group_version = 1;
    group.instrument_id = atlas::InstrumentId::generated(1, 83).value().bytes();
    group.target_quantity = 10000;
    group.cumulative_target_quantity = 10000;
    group.target_price = r(25);
    group.postings.value.push_back({group.instrument_id, 10000, r(25), 166});
    group.cumulative_fees.value.push_back({1, 5000000});
    group.settlements.value.push_back({1, r(-250), {1, -25000000000LL}, r(0)});
    broker.post(group, {1, 5000000});
    BOOST_CHECK_EQUAL(broker.cash_balance(), 100000000000LL - 25000000000LL - 5000000);
    auto next = group;
    next.execution_id = identity(12);
    next.target_price = next.postings.value[0].allocated_price = r(2501, 100);
    next.settlements.value[0] = {1, r(-2501, 10), {1, -25010000000LL}, r(0)};
    broker.correct(group, reprice ? std::optional(next) : std::nullopt, identity(13));
    BOOST_CHECK_EQUAL(broker.cash_balance(),
                      reprice ? 100000000000LL - 25015000000LL : 100000000000LL - 5000000);
    BOOST_CHECK_EQUAL(broker.fee_total(), 5000000);
  }
}

// COR-06: actual gateway recovery joins to engine-owned mappings and derives
// corrected progress without receiving a gateway ParentId or notional cash rule.
BOOST_AUTO_TEST_CASE(gateway_recovery_joins_engine_frozen_mapping_and_deduplicates) {
  namespace c = atlas::contracts;
  namespace e = atlas::execution;
  Harness h(1);
  h.rest(1, Side::Sell, 7000, 5);
  auto original = groups(h.take(1, Side::Buy, 7000, 5)).at(0);
  auto corrected = h.segment->gateway.correct(0, r(7001, 100));
  e::CorrectionAccounting owner(
      h.shared->configuration.run, config_hash(*h.shared), c::AccountScope::futures,
      h.shared->configuration.authoritative.futures_cash, {}, h.shared->foundation->catalog,
      h.shared->configuration.account_limits);
  e::ParentAccounting parent;
  parent.id = atlas::ParentId::generated(1, 888).value();
  parent.basis = atlas::BasisId(1);
  parent.admitted = r(5);
  BOOST_REQUIRE(owner.bind_parent(parent));
  e::FrozenChildMapping mapping;
  mapping.child = atlas::ChildId::parse(atlas::id_hex(original.child_id)).value();
  mapping.parent = parent.id;
  mapping.instrument = atlas::InstrumentId::generated(1, 1).value();
  mapping.domain = atlas::QuantityDomain::contract;
  mapping.progress_per_native = r(1);
  mapping.native_state = h.account->orders.at(original.child_id).state;
  const auto accepted =
      wire::encode(wire::GatewayFrame{h.shared->configuration.run.bytes(), 1, 1, 1,
                                      h.account->orders.at(original.child_id).request})
          .value();
  mapping.accepted_semantics =
      atlas::sha256({reinterpret_cast<const char *>(accepted.data() + 60), accepted.size() - 60});
  BOOST_REQUIRE(owner.bind_child(mapping));
  const auto snapshot =
      h.account->snapshot_json(h.shared->configuration.run.bytes(), config_hash(*h.shared).bytes,
                               {identity(900), 1, 1, 100, h.account->revision()});
  const auto restored = owner.restore_gateway(snapshot);
  BOOST_REQUIRE_MESSAGE(bool(restored), (restored ? "" : restored.error().code));
  BOOST_CHECK(owner.state().parents.at(parent.id).confirmed == r(5));
  BOOST_CHECK(owner.state().parents.at(parent.id).historical == r(5));
  BOOST_CHECK_EQUAL(owner.state().cash.coefficient, h.account->cash_balance());
  const auto before = owner.state().revision;
  for (const auto &frame : corrected) {
    const auto decoded = wire::decode_gateway(frame);
    if (decoded && (std::holds_alternative<wire::Correction>(decoded.frame->payload) ||
                    std::holds_alternative<wire::ExecutionFragment>(decoded.frame->payload)))
      BOOST_REQUIRE(owner.consume(frame));
  }
  BOOST_CHECK_EQUAL(owner.state().revision, before);
  const auto busted = h.segment->gateway.correct(0, {});
  for (const auto &frame : busted) {
    const auto decoded = wire::decode_gateway(frame);
    if (decoded && std::holds_alternative<wire::Correction>(decoded.frame->payload))
      BOOST_REQUIRE(owner.consume(frame));
  }
  BOOST_CHECK(owner.state().positions.empty());
  BOOST_CHECK(owner.state().parents.at(parent.id).confirmed == r(0));
  BOOST_CHECK_EQUAL(owner.state().cash.coefficient, h.account->cash_balance());
}

// NET-07: required financial paths run through actual TCP order entry, with the
// same private economics and source remainders as the independent literal cases.
BOOST_AUTO_TEST_CASE(real_tcp_coarse_sp_two_calendar_bf_and_fx_k) {
  {
    Harness h(3);
    h.rest(90, Side::Sell, 50, 5);
    h.rest(87, Side::Buy, 999525, 10);
    const auto result = groups(h.take_tcp(88, Side::Sell, 999450, 10));
    BOOST_REQUIRE_EQUAL(result.size(), 1);
    BOOST_CHECK_EQUAL(result[0].target_quantity, 5);
    BOOST_CHECK(result[0].target_price == r(19989, 200));
    BOOST_CHECK_EQUAL(h.segment->engine.book(90).depth_at(Side::Sell, 50), 0);
    BOOST_CHECK_EQUAL(h.segment->engine.book(87).depth_at(Side::Buy, 999525), 5);
  }
  {
    Harness h(1);
    h.rest(48, Side::Sell, 100, 3);
    h.rest(85, Side::Buy, 50, 4);
    const auto result = groups(h.take_tcp(51, Side::Buy, 50, 2));
    BOOST_REQUIRE_EQUAL(result.size(), 1);
    BOOST_REQUIRE_EQUAL(result[0].postings.value.size(), 3);
    BOOST_CHECK(result[0].postings.value[0].allocated_price == r(70));
    BOOST_CHECK(result[0].postings.value[1].allocated_price == r(69));
    BOOST_CHECK(result[0].postings.value[2].allocated_price == r(137, 2));
  }
  {
    Harness h(4);
    h.rest(95, Side::Sell, 5, 100);
    const auto result = groups(h.take_tcp(95, Side::Buy, 5, 3));
    BOOST_REQUIRE_EQUAL(result.size(), 1);
    BOOST_CHECK_EQUAL(result[0].target_quantity, 3);
    BOOST_CHECK_EQUAL(result[0].postings.value.size(), 2);
    BOOST_CHECK(result[0].settlements.value.empty());
    BOOST_CHECK(h.segment->engine.book(95).allocation().fifo_share_pct == 40);
  }
}

// MATCH-02/04/05: participation thresholds, resulting minima and lifetime TOP
// bounds remain independent; K ceil arithmetic conserves even the largest quantity.
BOOST_AUTO_TEST_CASE(v2_matching_stage_boundary_literals) {
  Harness h(3);
  const auto &policies = h.shared->foundation->catalog->definitions().matching;
  const auto profile = [&](std::uint32_t id) {
    return allocation_profile(*std::find_if(policies.begin(), policies.end(),
                                            [&](const auto &p) { return p.id.value() == id; }),
                              false);
  };
  for (const auto policy : {4U, 6U}) {
    auto p = profile(policy);
    BOOST_CHECK_EQUAL(p.pro_rata_threshold_lots, 10);
    BOOST_CHECK_EQUAL(p.pro_rata_min_lots, 2);
    const std::vector<AllocOrder> orders{{1, 9, false}, {2, 10, false}, {3, 11, false}};
    const auto result = allocate(orders, 10, p, 1);
    std::map<AllocHandle, Qty> prorata;
    for (const auto &part : result)
      if (part.stage == AllocStage::ProRata)
        prorata[part.handle] += part.qty;
    BOOST_CHECK_EQUAL(prorata[1], 0);
    BOOST_CHECK_EQUAL(prorata[2], 4);
    BOOST_CHECK_EQUAL(prorata[3], 5);
  }
  for (const Qty used : {39, 40, 41}) {
    const std::vector<AllocOrder> orders{{1, 100, true, used}, {2, 100, false}};
    Qty top = 0;
    for (const auto &part : allocate(orders, 50, profile(2), 1))
      if (part.stage == AllocStage::Top)
        top += part.qty;
    BOOST_CHECK_EQUAL(top, used == 39 ? 1 : 0);
  }
  for (const Qty quantity : {1, 2, 3, 49}) {
    const std::vector<AllocOrder> orders{{1, 100, false}, {2, 100, false}};
    Qty total = 0, fifo = 0;
    for (const auto &part : allocate(orders, quantity, profile(10), 1)) {
      total += part.qty;
      if (part.stage == AllocStage::FifoShare)
        fifo += part.qty;
    }
    BOOST_CHECK_EQUAL(total, quantity);
    BOOST_CHECK_EQUAL(fifo, (quantity * 40 + 99) / 100);
  }
  for (const Qty size : {2, 3, 4}) {
    const std::vector<AllocOrder> orders{{1, size, true}, {2, 100, false}};
    Qty top = 0;
    for (const auto &part : allocate(orders, 4, profile(2), 1))
      if (part.stage == AllocStage::Top)
        top += part.qty;
    BOOST_CHECK_EQUAL(top, size < 3 ? 0 : size);
  }
  // The resulting two-lot minimum is independent of the ten-lot participation gate.
  for (const Qty quantity : {2, 4, 6}) {
    const std::vector<AllocOrder> orders{{1, 10, false}, {2, 10, false}};
    Qty prorata = 0;
    for (const auto &part : allocate(orders, quantity, profile(4), 1))
      if (part.stage == AllocStage::ProRata)
        prorata += part.qty;
    BOOST_CHECK_EQUAL(prorata, quantity == 2 ? 0 : quantity);
  }
  // Widen proportional sums even when the total displayed pool exceeds signed i64.
  const std::vector<AllocOrder> huge{{1, INT64_MAX, false}, {2, INT64_MAX, false}};
  Qty total = 0;
  for (const auto &part : allocate(huge, 49, profile(10), 1))
    total += part.qty;
  BOOST_CHECK_EQUAL(total, 49);
}

// C6 implementation-only owner/replay proof. This in-memory capability test double
// models a future successfully audited publisher; it does not alter any retained
// source, layout artifact, TESTED declaration or current release readiness.
BOOST_AUTO_TEST_CASE(native_owner_replay_includes_auxiliary_sequence_domains) {
  auto loaded =
      atlas::load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  BOOST_REQUIRE(loaded);
  auto shared = *loaded.value();
  auto configuration =
      std::make_shared<atlas::contracts::V2RunConfiguration>(*shared.configuration.v2);
  for (const auto channel : {101U, 102U, 103U, 201U, 202U, 203U, 301U, 302U, 303U})
    configuration->publication_channels.push_back(atlas::ChannelId(channel));
  shared.configuration.v2 = configuration;
  const auto path =
      std::filesystem::path(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
  auto scenario = load_shared_scenario(path.parent_path() / "scenarios/empty.json", shared, false);
  BOOST_CHECK_THROW(Exchange(shared, path, scenario.generator.seed, false, scenario),
                    std::invalid_argument);
  configuration->native_audited = configuration->publisher_tested = true;
  configuration->native_utc_origin = 1796169600000000000ULL;
  atlas::CompiledRunCapabilities compiled;
  compiled.simulator_publisher_tested = compiled.native_publisher_tested = true;
  compiled.instruments = configuration->instruments;
  compiled.profiles = configuration->profiles;
  Exchange live(shared, path, scenario.generator.seed, false, scenario, true, &compiled);
  Exchange replay(shared, path, scenario.generator.seed, false, scenario, true, &compiled);
  std::vector<JournalEntry> entries{{0, 0, 0, InputKind::Open, 0, {}}};
  for (const SimTime at : {1, 1000000001})
    for (const auto channel : {101U, 102U, 103U}) {
      entries.push_back({at, at, at, InputKind::NativeDefinition, channel, {}});
      entries.push_back({at, at, at, InputKind::NativeSnapshot, channel, {}});
    }
  for (const auto &entry : entries)
    live.replay(entry);
  for (const auto &entry : entries)
    replay.replay(entry);
  BOOST_CHECK_EQUAL(live.digests(), replay.digests());
  auto digests = nlohmann::json::parse(live.digests());
  BOOST_CHECK_EQUAL(digests.at("native").size(), 9);
}

// C1 role admission checks binary-owned support independently of declared native
// metadata. The capability record is an explicit unit test double, not a release
// capability declaration; current native source audit remains unavailable.
BOOST_AUTO_TEST_CASE(role_admission_requires_own_service_and_supported_selection) {
  const auto path =
      std::filesystem::path(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/run-manifest.json");
  auto contract = atlas::load_run_manifest(path, atlas::RunConsumer::contract_only);
  BOOST_REQUIRE(contract);
  atlas::CompiledRunCapabilities capabilities;
  capabilities.instruments = contract.value().v2->instruments;
  capabilities.profiles = contract.value().v2->profiles;
  BOOST_CHECK(
      !atlas::load_run_manifest(path, atlas::RunConsumer::simulator_publisher, capabilities));
  capabilities.simulator_publisher_tested = true;
  BOOST_CHECK(
      atlas::load_run_manifest(path, atlas::RunConsumer::simulator_publisher, capabilities));
  BOOST_CHECK(!atlas::load_run_manifest(path, atlas::RunConsumer::engine_trading, capabilities));
  capabilities.instruments.pop_back();
  BOOST_CHECK(
      !atlas::load_run_manifest(path, atlas::RunConsumer::simulator_publisher, capabilities));
}

// VAL-04: ordinary input cannot consume the reviewed kernel's seal/control reserve.
BOOST_AUTO_TEST_CASE(kernel_retains_control_capacity_when_ordinary_work_is_full) {
  boost::asio::io_context io;
  LiveKernel kernel(io, identity(999), [] { return SimTime(0); }, nullptr, 4, 1);
  const auto apply = [](auto, SimTime, SimTime) { return true; };
  for (std::uint32_t index = 0; index < 3; ++index)
    kernel.at(100, InputKind::Scenario, index, apply);
  BOOST_CHECK_THROW(kernel.at(100, InputKind::Scenario, 3, apply), KernelError);
  kernel.at(100, InputKind::Seal, 0, apply);
  BOOST_CHECK_EQUAL(kernel.stats().max_pending, 4);
  kernel.stop();
  // Widened thresholds cannot overflow even when compared with two-lot resources.
  auto profile = AllocationProfile::A();
  profile.top_min_lots = profile.top_cap_lots = profile.pro_rata_min_lots =
      profile.pro_rata_threshold_lots = INT64_MAX;
  const std::vector<AllocOrder> orders{{1, 4, true}};
  const auto result = allocate(orders, 2, profile, 2);
  Qty total = 0;
  for (const auto &part : result) {
    total += part.qty;
    BOOST_CHECK(part.stage == AllocStage::Fifo);
  }
  BOOST_CHECK_EQUAL(total, 2);
}

// FIN-05/07: literal CL, same-tick rates and coarse calendar examples run in both
// directions. Actual gateway cash/fees and engine-owned held margin remain
// separate from signed entry valuation; public output contains three strategies.
BOOST_AUTO_TEST_CASE(calendar_examples_both_directions_cash_margin_and_valuation) {
  struct Example {
    std::uint32_t endpoint, target, first, second;
    Price first_quote, second_quote, target_quote;
    Qty first_size, second_size;
    std::vector<atlas::Rational> prices;
    atlas::Rational target_price;
    std::int64_t margin_coefficient;
  };
  const std::vector<Example> examples{
      {1, 51, 48, 85, 100, 50, 50, 3, 4, {r(70), r(69), r(137, 2)}, r(1, 2), 4000000000000LL},
      // Original SR3 margins remain USD 2000 per leaf; the new coarse leaves use USD 5000.
      {3,
       63,
       61,
       86,
       2,
       1,
       1,
       3,
       4,
       {r(70), r(3499, 50), r(6997, 100)},
       r(1, 100),
       1600000000000LL},
      {3,
       92,
       90,
       91,
       150,
       100,
       50,
       2,
       2,
       {r(39981, 400), r(1599, 16), r(39971, 400)},
       r(1, 200),
       4000000000000LL}};
  for (const auto &example : examples)
    for (const Side side : {Side::Buy, Side::Sell}) {
      Harness h(example.endpoint);
      const auto passive = side == Side::Buy ? Side::Sell : Side::Buy;
      h.rest(example.first, passive, example.first_quote, example.first_size);
      h.rest(example.second, side, example.second_quote, example.second_size);
      const auto executions = groups(h.take(example.target, side, example.target_quote, 2));
      BOOST_REQUIRE_EQUAL(executions.size(), 1);
      const auto &group = executions.front();
      BOOST_REQUIRE_EQUAL(group.postings.value.size(), 3);
      const std::int64_t sign = side == Side::Buy ? 1 : -1;
      BOOST_CHECK(group.target_price == example.target_price);
      BOOST_CHECK(group.settlements.value.empty());
      atlas::Rational signed_entry;
      for (std::size_t index = 0; index < 3; ++index) {
        const auto &posting = group.postings.value[index];
        BOOST_CHECK(posting.allocated_price == example.prices[index]);
        BOOST_CHECK_EQUAL(posting.position_change, sign * (index == 1 ? -4 : 2));
        signed_entry =
            atlas::add(signed_entry,
                       atlas::multiply(posting.allocated_price, r(posting.position_change)).value())
                .value();
      }
      // Quote value is analytical entry valuation, never a futures principal debit.
      BOOST_CHECK(atlas::multiply(signed_entry, r(1000)).value() ==
                  atlas::multiply(example.target_price, r(sign * 2000)).value());
      BOOST_CHECK_EQUAL(h.account->cash_balance(),
                        h.shared->configuration.authoritative.futures_cash.coefficient - 200000000);
      BOOST_CHECK_EQUAL(h.account->fee_total(), 200000000);
      BOOST_CHECK_EQUAL(
          h.segment->engine.book(example.first).depth_at(passive, example.first_quote),
          example.first_size - 2);
      BOOST_CHECK_EQUAL(h.segment->engine.book(example.second).depth_at(side, example.second_quote),
                        example.second_size - 2);
      std::size_t prints = 0;
      for (const auto id : h.segment->engine.instruments())
        for (const auto &trade : h.segment->engine.book(id).take_changes().trades) {
          BOOST_CHECK(id == example.target || id == example.first || id == example.second);
          BOOST_CHECK_EQUAL(trade.qty, 2);
          ++prints;
        }
      BOOST_CHECK_EQUAL(prints, 3);
      namespace c = atlas::contracts;
      namespace e = atlas::execution;
      e::CorrectionAccounting owner(
          h.shared->configuration.run, config_hash(*h.shared), c::AccountScope::futures,
          h.shared->configuration.authoritative.futures_cash, {}, h.shared->foundation->catalog,
          h.shared->configuration.account_limits);
      const auto *spec = h.shared->foundation->catalog->find(
          atlas::InstrumentId::parse(atlas::id_hex(group.instrument_id)).value());
      e::ParentAccounting parent;
      parent.id = atlas::ParentId::generated(1, 888).value();
      parent.basis = spec->exposure_basis;
      parent.admitted = r(2);
      BOOST_REQUIRE(owner.bind_parent(parent));
      e::FrozenChildMapping mapping;
      mapping.child = atlas::ChildId::parse(atlas::id_hex(group.child_id)).value();
      mapping.parent = parent.id;
      mapping.instrument = spec->id;
      mapping.domain = atlas::QuantityDomain::contract;
      mapping.progress_per_native = r(1);
      mapping.side = side == Side::Buy ? atlas::Side::buy : atlas::Side::sell;
      mapping.native_state = h.account->orders.at(group.child_id).state;
      const auto accepted =
          wire::encode(wire::GatewayFrame{h.shared->configuration.run.bytes(), 1, 1,
                                          example.endpoint,
                                          h.account->orders.at(group.child_id).request})
              .value();
      mapping.accepted_semantics = atlas::sha256(
          {reinterpret_cast<const char *>(accepted.data() + 60), accepted.size() - 60});
      BOOST_REQUIRE(owner.bind_child(mapping));
      const auto body = wire::encode(group).value();
      const auto applied = owner.original(
          group, atlas::sha256({reinterpret_cast<const char *>(body.data()), body.size()}).bytes);
      BOOST_REQUIRE_MESSAGE(bool(applied), (applied ? std::string{} : applied.error().code));
      BOOST_CHECK_EQUAL(owner.state().held_margin.coefficient, example.margin_coefficient);
      BOOST_CHECK_EQUAL(owner.state().cash.coefficient, h.account->cash_balance());
      BOOST_CHECK(owner.state().parents.at(parent.id).confirmed == r(2));
    }
}
