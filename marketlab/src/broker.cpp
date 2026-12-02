#include "marketlab/broker.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {

namespace wire = atlas::wire;
using wire::ReasonCode;

namespace {
constexpr std::int64_t kCent = 1'000'000;    // in 1e-8 USD
constexpr std::int64_t kCentPerStep = 1'000; // one cent times 0.001 share, in 1e-8 USD
constexpr auto code(auto value) { return static_cast<std::uint16_t>(value); }

template <class T> T must(atlas::Result<T> r) {
  if (!r)
    throw std::logic_error("broker arithmetic out of range");
  return r.value();
}
std::int64_t value_of(Price cents, Qty steps) {
  return must(atlas::checked_mul(must(atlas::checked_mul(cents, steps)), kCentPerStep));
}
} // namespace

BrokerGateway::BrokerGateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                             FundMarket &market, std::shared_ptr<BrokerAccount> account)
    : Gateway(std::move(config), std::move(catalog), account, "marketlab-v1:DAY:FUND"),
      market_(market), broker_(std::move(account)) {
  if (market_.spec.pricing.scale != 2 ||
      market_.spec.quantity.step != atlas::Rational::make(1, 1'000).value())
    throw std::invalid_argument("broker supports cent prices and 0.001-share steps only");
}

void BrokerGateway::handle(std::uint64_t seq, const wire::NewOrder &m, Frames &out) {
  const auto refuse = [&](ReasonCode r, const char *why) {
    out.push_back(reject(r, why, seq, m.request_id, m.child_id));
  };
  if (known_child(seq, m, out))
    return;
  const atlas::InstrumentSpec *spec = order_instrument(seq, m, out);
  if (!spec)
    return;
  if (spec != &market_.spec)
    return refuse(ReasonCode::unsupported_definition_value, "asset not supported by the broker");
  const bool buy = m.side == code(wire::SideCode::buy_value);
  const auto steps = static_cast<Qty>(m.quantity);
  switch (market_.book.validate(
      {config_.endpoint, buy ? Side::Buy : Side::Sell, m.limit_price, steps, Tif::Day})) {
  case RejectReason::InvalidQuantity:
  case RejectReason::QuantityAboveMax:
    return refuse(ReasonCode::invalid_quantity_value, "quantity outside the asset's limits");
  case RejectReason::InvalidPrice:
  case RejectReason::PriceOutsideBand:
    return refuse(ReasonCode::invalid_price_value, "price off tick or outside the guard band");
  case RejectReason::NotOpen:
  case RejectReason::None:
    break;
  }
  if (market_.state != TradingState::open)
    return refuse(ReasonCode::not_open_value, "asset is not open");
  if (!wire::validate_order(m, config_.endpoint, *catalog_))
    return refuse(ReasonCode::invalid_request_value, "order fails the shared contract");

  const auto &fees = catalog_->definitions().fees;
  const auto fee = std::find_if(fees.begin(), fees.end(),
                                [&](const auto &f) { return f.id == spec->admission.fee_policy; });
  const std::int64_t notional = value_of(m.limit_price, steps);
  if (fee == fees.end() || must(atlas::from_scaled(notional, 8)) < fee->minimum_notional)
    return refuse(ReasonCode::invalid_quantity_value, "below the minimum notional");
  if (!broker_->admits(1))
    return refuse(ReasonCode::capacity_exceeded_value, "account capacity reached");
  const std::int64_t whole_fee = cumulative_fee(*spec, m.quantity);
  const Qty held = broker_->free_shares(m.instrument_id);
  if (buy && notional + whole_fee + kCent > broker_->free_cash())
    return refuse(ReasonCode::risk_refused_value, "insufficient broker cash");
  if (buy && held + steps > spec->admission.gross_cap)
    return refuse(ReasonCode::risk_refused_value, "instrument position limit");
  if (buy)
    for (const auto &row : spec->admission.stress_rows)
      if (must(atlas::multiply(row.coefficient, market_.exposure(row.factor, held + steps))) >
          row.limit)
        return refuse(ReasonCode::risk_refused_value, "instrument stress limit");
  if (!buy && steps > held)
    return refuse(ReasonCode::risk_refused_value, "sale not covered by free shares");
  // The proceeds of a sale may not cover its own fee: the fee needs cash of its own.
  if (!buy && whole_fee + kCent > broker_->free_cash())
    return refuse(ReasonCode::risk_refused_value, "insufficient broker cash");

  ClientOrder &o = accept(seq, m, *spec);
  out.push_back(order_report(o, seq, m.request_id));
  stage(wire::StageCode::g1_value);
  stage(wire::StageCode::o0_value);
  Order order{m.child_id, steps};
  reserve(order);
  match(order, out);
  stage(wire::StageCode::o1_value);
  if (order.leaves == 0)
    return;
  o.state.lifecycle = static_cast<std::uint8_t>(wire::GatewayLifecycleCode::working_value);
  out.push_back(order_report(o, seq, m.request_id));
  working_.push_back(order);
}

void BrokerGateway::reserve(const Order &order) {
  const ClientOrder &o = broker_->orders.at(order.child);
  auto &w = broker_->working[order.child];
  w = {};
  const std::int64_t fee =
      cumulative_fee(market_.spec, o.state.original) - o.state.cumulative_fee.amount;
  if (o.request.side == code(wire::SideCode::buy_value)) {
    w.cash = value_of(o.request.limit_price, order.leaves) + fee + kCent;
  } else {
    w.cash = fee + kCent;
    w.shares = order.leaves;
  }
}

void BrokerGateway::match(Order &order, Frames &out) {
  ClientOrder &o = broker_->orders.at(order.child);
  const atlas::InstrumentSpec &spec = market_.spec;
  const bool buy = o.request.side == code(wire::SideCode::buy_value);
  const Side resting = buy ? Side::Sell : Side::Buy;
  while (order.leaves > 0) {
    const auto quote = buy ? market_.book.best_ask() : market_.book.best_bid();
    if (!quote || (buy ? *quote > o.request.limit_price : *quote < o.request.limit_price))
      return;
    const auto fills = market_.book.consume(resting, *quote, order.leaves);
    Qty traded = 0;
    for (const Fill &f : fills) {
      if (broker_->executions_full())
        throw EngineCapacityError("SIMULATOR_CAPACITY_EXCEEDED: broker executions");
      traded += f.qty;
      order.leaves -= f.qty;
      o.state.filled += static_cast<std::uint64_t>(f.qty);
      o.state.leaves = static_cast<std::uint64_t>(order.leaves);
      const std::int64_t exact = value_of(f.price, f.qty);
      order.value = must(atlas::checked_add(order.value, exact));
      const std::int64_t paid =
          must(atlas::round_nearest_ties_even(order.value, kCent)) * kCent - order.paid;
      order.paid += paid;
      const std::int64_t fee = cumulative_fee(spec, o.state.filled);
      const int sign = buy ? -1 : 1; // cash received

      wire::EconomicGroup g;
      g.execution_id = next_id();
      g.child_id = order.child;
      g.group_version = 1;
      g.instrument_id = o.request.instrument_id;
      g.target_quantity = static_cast<std::uint64_t>(f.qty);
      g.target_price = must(atlas::from_scaled(f.price, spec.pricing.scale));
      g.cumulative_target_quantity = o.state.filled;
      g.target_leaves = o.state.leaves;
      g.cumulative_fees.value.push_back({spec.currency.value(), fee});
      g.postings.value.push_back(
          {o.request.instrument_id, -sign * f.qty, g.target_price, spec.direct_allocation.value()});
      g.settlements.value.push_back({spec.currency.value(),
                                     must(atlas::from_scaled(sign * exact, 8)),
                                     {spec.currency.value(), sign * paid},
                                     must(atlas::from_scaled(sign * (exact - paid), 8))});
      out.push_back(post(g, fee - o.state.cumulative_fee.amount));
      o.state.cumulative_fee.amount = fee;
    }
    market_.book.print_trade(
        {buy ? Side::Buy : Side::Sell, *quote, traded, static_cast<std::uint32_t>(fills.size())});
    reserve(order);
  }
  finish(order, wire::TerminalReasonCode::filled_value, out);
}

void BrokerGateway::finish(Order &order, wire::TerminalReasonCode reason, Frames &out,
                           std::optional<std::uint64_t> seq, std::optional<wire::Id> request) {
  ClientOrder &o = broker_->orders.at(order.child);
  order.leaves = 0;
  o.state.leaves = 0;
  o.state.lifecycle = static_cast<std::uint8_t>(wire::GatewayLifecycleCode::terminal_value);
  o.state.terminal_reason = code(reason);
  broker_->working.erase(order.child);
  out.push_back(order_report(o, seq ? seq : std::optional(o.command_seq), request));
  terminal(o);
}

void BrokerGateway::handle(std::uint64_t seq, const wire::CancelOrder &m, Frames &out) {
  const auto w = std::find_if(working_.begin(), working_.end(),
                              [&](const Order &o) { return o.child == m.child_id; });
  if (w == working_.end()) {
    const bool known = find_order(m.child_id) != nullptr;
    out.push_back(
        reject(known ? ReasonCode::cancel_rejected_value : ReasonCode::unknown_child_value,
               known ? "order already terminal" : "unknown order", seq, m.request_id, m.child_id));
    return;
  }
  for (const auto s : {wire::StageCode::g1_value, wire::StageCode::o0_value})
    stage(s);
  broker_->orders.at(m.child_id).state.cancel_state =
      static_cast<std::uint8_t>(wire::CancellationCode::confirmed_value);
  stage(wire::StageCode::o1_value);
  finish(*w, wire::TerminalReasonCode::user_cancelled_value, out, seq, m.request_id);
  working_.erase(w);
}

Frames BrokerGateway::end(SimTime now) {
  now_ = now;
  traced_.reset();
  Frames out;
  for (Order &order : working_)
    finish(order, wire::TerminalReasonCode::session_reset_value, out);
  working_.clear();
  return out;
}

Frames BrokerGateway::on_market(SimTime now) {
  now_ = now;
  traced_.reset();
  Frames out;
  const bool ended =
      market_.state == TradingState::closed || market_.state == TradingState::expired;
  for (Order &order : working_)
    if (ended)
      finish(order,
             market_.state == TradingState::closed
                 ? wire::TerminalReasonCode::day_expired_value
                 : wire::TerminalReasonCode::instrument_closed_value,
             out);
    else if (market_.state == TradingState::open)
      match(order, out);
  std::erase_if(working_, [](const Order &o) { return o.leaves == 0; });
  return out;
}

} // namespace marketlab
