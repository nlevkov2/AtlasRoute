// Supplemental COR-07 acceptance measurement against the frozen Debug libraries.
// Exercise the actual broker gateway's limit reservation, terminal release and
// retained-fee correction lineage. Literal USD expectations are independent of
// the production reservation formula; the futures wallet is checked separately.
#include "marketlab/broker.hpp"
#include "marketlab/lab_segments.hpp"
#include <iostream>

using namespace marketlab;
namespace wire = atlas::wire;
// Fail an exact financial measurement without eliding a required acceptance case.
void require(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
// Retain the literal ten-share reservation, actual cash/fees and terminal release.
int main() {
  try {
    auto loaded = atlas::load_shared_bundle("scenarios/catalog-contract-v2/bundle.json");
    require(bool(loaded), "v2 admission");
    const auto &shared = *loaded.value();
    auto account = make_broker_account(shared);
    auto futures = make_account(shared, true);
    const auto untouched_futures_cash = futures->cash_balance();
    const auto initial = account->cash_balance();
    const auto &spec = instrument(*shared.foundation->catalog, "LAB:OIL_FUND");
    FundMarket fund(
        *shared.foundation->catalog, spec,
        engine_instruments(*shared.foundation->catalog, 5).at(0).rules,
        [](const auto &) { return atlas::Rational::make(70).value(); },
        random_stream(shared, "broker"));
    BrokerGateway gateway(gateway_config(shared, 5), shared.foundation->catalog, fund, account);
    const auto id = [](std::uint64_t value) {
      return atlas::CommandId::generated(1, value).value().bytes();
    };
    const auto send = [&](wire::GatewayPayload payload, std::uint64_t sequence) {
      return gateway.on_frame(
          wire::encode(wire::GatewayFrame{shared.configuration.run.bytes(), sequence ? 1U : 0U,
                                          sequence, 5, std::move(payload)})
              .value(),
          sequence);
    };
    auto ready = send(
        wire::Connect{
            id(900), id(901), 0, 0, config_hash(shared).bytes, catalog_hash(shared).bytes, {}},
        0);
    require(ready.size() == 1 && std::holds_alternative<wire::SessionReady>(
                                     wire::decode_gateway(ready.front()).frame->payload),
            "broker handshake");
    const auto child = id(10);
    send(wire::NewOrder{id(100010), child, spec.id.bytes(), 2, 2, 1, 1, 2, 10000, 2510}, 1);
    const auto reservation = initial - account->free_cash();
    require(reservation == 25106000000LL, "ten-share reservation must be USD 251.06");
    require(fund.book.submit({9, Side::Sell, 2500, 10000, Tif::Day}).rested == 10000,
            "broker source liquidity");
    gateway.on_market(2);
    const auto filled_cash = account->cash_balance();
    require(filled_cash == initial - 25005000000LL && account->working.empty() &&
                account->free_cash() == filled_cash &&
                account->free_shares(spec.id.bytes()) == 10000,
            "filled broker cash or terminal reservation release");
    gateway.correct(3, atlas::Rational::make(2501, 100).value());
    const auto corrected_cash = account->cash_balance();
    require(corrected_cash == initial - 25015000000LL && account->fee_total() == 5000000,
            "broker price correction changed fees or incorrect actual cash");
    gateway.correct(4, {});
    const auto busted_cash = account->cash_balance();
    require(busted_cash == initial - 5000000 && account->free_shares(spec.id.bytes()) == 0 &&
                account->working.empty() && futures->cash_balance() == untouched_futures_cash,
            "broker bust or futures-wallet isolation");
    std::cout << "{\"result\":\"PASS\",\"reservation\":\""
              << atlas::format_decimal(reservation, 8).value() << "\",\"fill_cash_delta\":\""
              << atlas::format_decimal(filled_cash - initial, 8).value()
              << "\",\"price_correction_cash_delta\":\""
              << atlas::format_decimal(corrected_cash - initial, 8).value()
              << "\",\"bust_cash_delta\":\""
              << atlas::format_decimal(busted_cash - initial, 8).value()
              << "\",\"terminal_reservation\":\"0\",\"futures_wallet_delta\":\"0\"}\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
