#pragma once
#include "marketlab/fund_market.hpp"
#include "marketlab/gateway.hpp"

#include <vector>

namespace marketlab {

// The fractional-share broker (spec §9.8): endpoint 5 on the same session protocol as the futures
// gateways, with its own cash, shares and working orders. Limit DAY orders in whole share steps.
//
// LAB policies: a marketable order takes the quotes it crosses, best first, at their prices. The
// remainder works privately and is reconsidered, oldest order first, whenever the quotes change.
// Cancels take effect when they are processed, so a cancel and a fill race only through the order
// in which the exchange applies them. Orders are kept while the fund is HALTED; CLOSED is the
// session end and expires them, EXPIRED ends them as INSTRUMENT_CLOSED. Cash settles per fill to
// the cent, cumulatively per order, so an order's total rounding never exceeds half a cent.
// The fund's stress rows bound a buy's resulting holding, in USD: coefficient (USD per contract)
// times the futures contracts behind the shares.
class BrokerGateway : public Gateway {
public:
  BrokerGateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                FundMarket &market, std::shared_ptr<BrokerAccount> account);

  // Call after the fund's quotes or state changed. Returns unsolicited reports; while the client is
  // away they are sequenced and retained for its replay.
  Frames on_market(SimTime now);

  // End of the run: every working order ends as SESSION_RESET.
  Frames end(SimTime now);

private:
  struct Order {
    atlas::wire::Id child;
    Qty leaves;
    std::int64_t value = 0; // exact value of the fills so far, 1e-8 USD
    std::int64_t paid = 0;  // of which settled, whole cents
  };
  using Gateway::handle;
  void handle(std::uint64_t seq, const atlas::wire::NewOrder &m, Frames &out) override;
  void handle(std::uint64_t seq, const atlas::wire::CancelOrder &m, Frames &out) override;

  void match(Order &order, Frames &out); // against the current quotes
  void reserve(const Order &order);
  void finish(Order &order, atlas::wire::TerminalReasonCode reason, Frames &out,
              std::optional<std::uint64_t> seq = {}, std::optional<atlas::wire::Id> request = {});

  FundMarket &market_;
  std::shared_ptr<BrokerAccount> broker_;
  std::vector<Order> working_; // oldest first
};

} // namespace marketlab
