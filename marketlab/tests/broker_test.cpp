// Assert-based self-checks for the fund model and the fractional broker. Exit 0 = pass.
#include "gateway_client.hpp"
#include "marketlab/broker.hpp"

#include <nlohmann/json.hpp>

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr std::uint32_t kBroker = 5;
constexpr std::int64_t kUsd = 100'000'000; // 1e-8 USD
constexpr const char *kFund = "LAB:OIL_FUND";
constexpr SimTime kMs = 1'000'000;

struct Desk {
  std::map<wire::Id, atlas::Rational> prices; // futures price overrides, in points
  std::shared_ptr<BrokerAccount> account;
  FundMarket fund;
  BrokerGateway gateway;
  Client client{kBroker};
  SimTime now = 0;

  explicit Desk(std::int64_t cash = 1'000'000 * kUsd, std::int64_t shares = 0)
      : account([&] {
          auto start = shared().configuration.authoritative;
          start.broker_cash.coefficient = cash;
          if (shares)
            start.positions = {
                {instrument(*catalog(), kFund).id, atlas::QuantityDomain::share_step, shares}};
          return std::make_shared<BrokerAccount>(id(1), start);
        }()),
        fund(
            *catalog(), instrument(*catalog(), kFund),
            engine_instruments(*catalog(), kBroker).at(0).rules,
            [this](const atlas::InstrumentSpec &f) {
              const auto p = prices.find(f.id.bytes());
              return p == prices.end() ? atlas::Rational::make(70).value() : p->second;
            },
            random_stream(shared(), "broker")),
        gateway(gateway_config(shared(), kBroker), catalog(), fund, account) {
    body<wire::SessionReady>(gateway.on_frame(client.connect(), 0).at(0));
  }
  void quote(Side side, Price cents, Qty steps) {
    assert(fund.book.submit({7, side, cents, steps, Tif::Day}).rested == steps);
  }
  wire::NewOrder order(std::uint64_t child, Side side, Price cents, std::uint64_t steps) {
    auto o = test::order(child, kFund, side, cents, steps);
    o.tif = 2;
    return o;
  }
  Frames send(wire::GatewayPayload p) {
    return gateway.on_frame(client.frame(std::move(p)), now += kMs * 10);
  }
  std::uint16_t refused(const wire::NewOrder &o) {
    const auto out = send(o);
    assert(out.size() == 1);
    return reason(out[0]);
  }
};
wire::OrderState state(const std::vector<std::uint8_t> &f) {
  return body<wire::OrderReport>(f).state;
}
bool terminal(const wire::OrderState &s, wire::TerminalReasonCode r) {
  return s.lifecycle == 3 && *s.terminal_reason == static_cast<std::uint16_t>(r);
}

void nav_follows_the_holdings() {
  Desk d;
  assert(d.fund.nav_per_share(0) == 25 * kUsd);
  // 200 near lots up $1.00 and 100 next lots down $0.50: +150,000 over 1,000,000 shares.
  d.prices[instrument(*catalog(), "LAB:CL:M01").id.bytes()] = atlas::Rational::make(71).value();
  d.prices[instrument(*catalog(), "LAB:CL:M02").id.bytes()] = atlas::Rational::make(139, 2).value();
  assert(d.fund.nav_per_share(0) == 25 * kUsd + 15'000'000);

  // Quotes straddle fair value, keep to cents, and vanished size returns only with a refresh.
  std::size_t refreshes = 0;
  for (int i = 1; i <= 20'000; ++i) {
    d.fund.step(i * kMs);
    if (!d.fund.book.has_changes())
      continue;
    ++refreshes;
    d.fund.book.take_changes();
    const std::int64_t fair = d.fund.nav_per_share(i * kMs) + d.fund.premium();
    const Price bid = *d.fund.book.best_bid(), ask = *d.fund.book.best_ask();
    assert(bid * 1'000'000 <= fair - 500'000 && ask * 1'000'000 >= fair + 500'000);
    assert(ask - bid <= 3 && d.fund.book.resting_orders() == 2);
  }
  assert(refreshes > 1'800 && refreshes < 2'200);
  assert(std::abs(d.fund.premium()) < kUsd / 10);
}

// Accrual and expense are USD per 24 hours of run time.
void nav_accrues() {
  auto data = catalog()->definitions();
  data.holdings.at(0).cash_accrual = atlas::Rational::make(3'000'000).value();
  data.holdings.at(0).expense = atlas::Rational::make(1'000'000).value();
  const auto changed = atlas::Catalog::create(data);
  assert(changed);
  const FundMarket fund(
      *changed.value(), instrument(*changed.value(), kFund),
      engine_instruments(*changed.value(), kBroker).at(0).rules,
      [](const auto &) { return atlas::Rational::make(70).value(); },
      random_stream(shared(), "broker"));
  assert(fund.nav_per_share(43'200'000 * kMs) == 26 * kUsd); // half a day of 2 per share
}

void fractional_fills_then_work_and_improve() {
  Desk d;
  d.quote(Side::Sell, 2'500, 1'250);                       // 1.25 shares at 25.00
  d.quote(Side::Sell, 2'501, 333);                         // 0.333 at 25.01
  auto out = d.send(d.order(1, Side::Buy, 2'501, 10'000)); // 10 shares
  assert(out.size() == 4 && state(out[0]).lifecycle == 1);
  const auto a = group(out[1]), b = group(out[2]);
  assert(a.target_quantity == 1'250 && a.target_price == atlas::Rational::make(25).value());
  assert(a.postings.value.at(0).position_change == 1'250);
  assert(a.settlements.value.at(0).rounded.amount == -31 * kUsd - 25'000'000); // 31.25 exactly
  // 8.32833 exactly; the order's running total 39.57833 rounds to 39.58, so this fill pays 8.33.
  assert(b.settlements.value.at(0).exact == atlas::Rational::make(-832'833, 100'000).value() &&
         b.settlements.value.at(0).rounded.amount == -833'000'000);
  assert(a.cumulative_fees.value.at(0).amount == 1'000'000 && // the one-cent minimum
         b.cumulative_fees.value.at(0).amount == 1'000'000);  // 0.0079 is still below it
  assert(state(out[3]).lifecycle == 2 && state(out[3]).leaves == 8'417);
  assert(d.gateway.fence({1, 1, 1, 0, 1}).empty()); // not terminal yet

  assert(d.gateway.on_market(d.now).empty()); // nothing new to trade with
  d.quote(Side::Sell, 2'502, 50'000);         // above the limit
  assert(d.gateway.on_market(d.now).empty());
  d.quote(Side::Sell, 2'490, 50'000); // better than the limit: the client gets that price
  out = d.gateway.on_market(d.now);
  assert(out.size() == 2 && group(out[0]).target_price == atlas::Rational::make(249, 10).value());
  assert(terminal(state(out[1]), wire::TerminalReasonCode::filled_value));
  assert(state(out[1]).cumulative_fee.amount == 5'000'000); // 10 shares at half a cent
  assert(d.gateway.fence({1, 1, 2, 0, 2}).size() == 1);
  assert(d.account->working.empty());
  assert(d.account->free_shares(instrument(*catalog(), kFund).id.bytes()) == 10'000);
}

void admission() {
  Desk d(100 * kUsd, 2'000); // $100 and two shares
  using R = ReasonCode;
  assert(d.refused(d.order(1, Side::Buy, 2'500, 39)) == code(R::invalid_quantity_value)); // $0.975
  assert(d.refused(d.order(2, Side::Buy, 2'500, 4'000)) == code(R::risk_refused_value));  // no fee
  assert(d.refused(d.order(3, Side::Sell, 2'500, 2'001)) == code(R::risk_refused_value)); // short
  assert(d.refused(d.order(4, Side::Buy, 10'001, 1'000)) == code(R::invalid_price_value));
  auto ioc = d.order(5, Side::Buy, 2'500, 1'000);
  ioc.tif = 1;
  assert(d.refused(ioc) == code(R::unsupported_tif_value));
  auto future = test::order(6, "LAB:CL:M01", Side::Buy, 7'000, 1);
  assert(d.refused(future) == code(R::wrong_segment_value));
  // Working orders hold their cash and shares.
  assert(d.send(d.order(7, Side::Buy, 2'500, 3'000)).size() == 2);
  assert(d.refused(d.order(8, Side::Buy, 2'500, 1'000)) == code(R::risk_refused_value));
  assert(d.send(d.order(9, Side::Sell, 2'600, 1'500)).size() == 2);
  assert(d.refused(d.order(10, Side::Sell, 2'600, 501)) == code(R::risk_refused_value));
  // An exact repeat answers with the working state; cancelling frees the reservation.
  auto again = d.order(7, Side::Buy, 2'500, 3'000);
  again.request_id = id(555);
  assert(state(d.send(again).at(0)).lifecycle == 2);
  const auto out = d.send(wire::CancelOrder{id(90), id(7)});
  assert(out.size() == 1 && state(out[0]).cancel_state == 4 &&
         terminal(state(out[0]), wire::TerminalReasonCode::user_cancelled_value) &&
         body<wire::OrderReport>(out[0]).originating_request == id(90));
  assert(d.send(d.order(11, Side::Buy, 2'500, 3'900)).size() == 2);
  d.fund.state = TradingState::halted;
  assert(d.refused(d.order(12, Side::Buy, 2'500, 100)) == code(R::not_open_value));
}

// 200 and 100 futures stand behind a million shares, so 5,000 shares carry one near contract.
void fund_stress() {
  Desk d;
  const auto &row = d.fund.spec.admission.stress_rows.at(0);
  assert(d.fund.exposure(row.factor, 5'000'000) == atlas::Rational::make(1).value());
  auto data = catalog()->definitions();
  for (auto &i : data.instruments)
    if (i.aliases.front() == kFund)
      i.admission.stress_rows.at(0).coefficient = atlas::Rational::make(100'000'000).value();
  const auto strict = atlas::Catalog::create(data); // limit 1,000,000: 0.01 contracts, 50 shares
  assert(strict);
  FundMarket fund(
      *strict.value(), instrument(*strict.value(), kFund),
      engine_instruments(*strict.value(), kBroker).at(0).rules,
      [](const auto &) { return atlas::Rational::make(70).value(); },
      random_stream(shared(), "broker"));
  BrokerGateway g(gateway_config(shared(), kBroker), strict.value(), fund,
                  std::make_shared<BrokerAccount>(id(1), shared().configuration.authoritative));
  Client c{kBroker};
  g.on_frame(c.connect(), 0);
  assert(reason(g.on_frame(c.frame(d.order(1, Side::Buy, 2'500, 50'001)), 1).at(0)) ==
         code(ReasonCode::risk_refused_value));
  assert(g.on_frame(c.frame(d.order(2, Side::Buy, 2'500, 50'000)), 2).size() == 2);
}

void cancel_and_fill_race() {
  for (const bool fill_first : {true, false}) {
    Desk d;
    d.quote(Side::Sell, 2'500, 400);
    d.send(d.order(1, Side::Buy, 2'500, 1'000));
    d.quote(Side::Sell, 2'500, 5'000);
    Frames fills;
    if (fill_first)
      fills = d.gateway.on_market(d.now);
    const auto reply = d.send(wire::CancelOrder{id(90), id(1)});
    if (!fill_first)
      fills = d.gateway.on_market(d.now);
    if (fill_first) {
      assert(fills.size() == 2 && reason(reply.at(0)) == code(ReasonCode::cancel_rejected_value));
    } else {
      assert(fills.empty() && state(reply.at(0)).filled == 400); // the partial fill stays
      assert(d.gateway.fence({1, 1, 1, 0, 1}).size() == 1);
    }
  }
}

void session_end() {
  Desk d;
  d.send(d.order(1, Side::Buy, 2'400, 1'000));
  d.fund.state = TradingState::halted;
  assert(d.gateway.on_market(d.now).empty()); // kept through a halt
  d.fund.state = TradingState::closed;
  const auto out = d.gateway.on_market(d.now);
  assert(out.size() == 1 && terminal(state(out[0]), wire::TerminalReasonCode::day_expired_value));
  assert(d.account->working.empty() && d.gateway.on_market(d.now).empty());
}

nlohmann::json snapshot(Desk &d) {
  wire::ChunkAssembly assembly(wire::kRecoverySnapshotChunks, wire::kRecoverySnapshotBytes);
  wire::RecoveryCut cut;
  for (const auto &f : d.send(wire::AccountSnapshotRequest{id(6), {}})) {
    const auto c = body<wire::RecoverySnapshotChunk>(f);
    assert(
        assembly.add(c.snapshot_id, c.chunk_index, c.chunk_count, c.total_hash, c.content.value));
    cut = c.cut;
  }
  const auto whole = assembly.complete();
  assert(whole);
  const auto json =
      wire::validate_account_snapshot(whole.value(), shared().configuration.run.bytes(), cut);
  assert(json);
  return nlohmann::json::parse(json.value());
}

// Fills while the client is away are sequenced, replayed and in the snapshot.
void recovery() {
  Desk d;
  d.send(d.order(1, Side::Buy, 2'500, 1'000));
  d.send(d.order(2, Side::Buy, 2'400, 1'000));
  const std::uint64_t before = d.gateway.last_outbound_sequence();
  d.gateway.on_disconnect();
  d.quote(Side::Sell, 2'500, 600);
  const auto missed = d.gateway.on_market(d.now);
  assert(missed.size() == 1);
  const auto ready = body<wire::SessionReady>(d.gateway.on_frame(d.client.connect(1), d.now).at(0));
  assert(ready.latest_report_seq == before + 1);
  const auto batch =
      body<wire::ReplayBatch>(d.send(wire::ReplayReports{id(7), before + 1, before + 1, 10}).at(0));
  assert(std::equal(missed[0].begin() + 44, missed[0].end(),
                    batch.records.value.at(0).body.value.begin()));
  const auto j = snapshot(d);
  assert(j["account_scope"] == "BROKER" && j["children"].size() == 2);
  const auto &child = j["children"][0]["state"];
  assert(child["lifecycle"] == "WORKING" && child["leaves_quantity"] == "400" &&
         child["quantity_domain"] == "SHARE_STEP" && child["reconciliation"] == "OPEN");
  assert(j["positions"][0]["domain"] == "SHARE_STEP" && j["positions"][0]["steps"] == "600");
  assert(j["balances"][0]["amount"] == "999984.99"); // 15.00 and a one-cent fee
  d.send(wire::CancelOrder{id(90), id(2)});
  const auto after = snapshot(d)["children"][1]["state"];
  assert(after["lifecycle"] == "TERMINAL" && after["terminal_reason"] == "USER_CANCELLED" &&
         after["cancellation"] == "CONFIRMED");
}

// Random flow against an independent ledger built only from the reports.
void ledger_matches_reports(std::int64_t dollars, std::int64_t steps, std::size_t min_fills) {
  Rng rng(3, 1);
  Desk d(dollars * kUsd, steps);
  std::int64_t cash = dollars * kUsd, shares = steps;
  std::map<wire::Id, wire::NewOrder> orders;
  std::map<wire::Id, std::pair<std::int64_t, atlas::Rational>> paid; // rounded total, exact total
  std::map<wire::Id, std::int64_t> fees, filled;
  std::size_t fills = 0, cancels = 0;
  const auto apply = [&](const Frames &frames) {
    for (const auto &f : frames) {
      const auto payload = decode(f).payload;
      if (const auto *r = std::get_if<wire::OrderReport>(&payload)) {
        assert(static_cast<std::int64_t>(r->state.filled) == filled[r->child_id]);
        cancels += r->state.cancel_state == 4;
      }
      if (!std::holds_alternative<wire::ExecutionFragment>(payload))
        continue;
      const auto g = group(f);
      const auto &o = orders.at(g.child_id);
      const auto limit = atlas::from_scaled(o.limit_price, 2).value();
      assert(o.side == 1 ? g.target_price <= limit : g.target_price >= limit);
      const auto &s = g.settlements.value.at(0);
      const auto &p = g.postings.value.at(0);
      const auto exact =
          atlas::multiply(g.target_price, atlas::Rational::make(-p.position_change, 1'000).value());
      assert(s.exact == exact.value());
      auto &[rounded, total] = paid[g.child_id];
      rounded += s.rounded.amount;
      total = atlas::add(total, s.exact).value();
      const auto error = atlas::subtract(total, atlas::from_scaled(rounded, 8).value()).value();
      assert(error <= atlas::Rational::make(1, 200).value() &&
             error >= atlas::Rational::make(-1, 200).value()); // half a cent per order
      const std::int64_t fee = g.cumulative_fees.value.at(0).amount;
      cash += s.rounded.amount - (fee - fees[g.child_id]);
      fees[g.child_id] = fee;
      shares += p.position_change;
      filled[g.child_id] += static_cast<std::int64_t>(g.target_quantity);
      assert(filled[g.child_id] <= static_cast<std::int64_t>(o.quantity));
      ++fills;
    }
  };
  std::uint64_t child = 1;
  for (int i = 1; i <= 6'000; ++i) {
    d.fund.step(d.now += kMs);
    apply(d.gateway.on_market(d.now));
    if (rng.below(4) == 0) {
      const auto o = d.order(child, rng.below(2) ? Side::Buy : Side::Sell,
                             2'490 + static_cast<Price>(rng.below(21)), 40 + rng.below(30'000));
      orders[o.child_id] = o;
      apply(d.send(o));
      ++child;
    } else if (child > 1 && rng.below(5) == 0) {
      apply(d.send(
          wire::CancelOrder{id(200'000 + static_cast<std::uint64_t>(i)),
                            id(child - 1 - rng.below(std::min<std::uint64_t>(child - 1, 8)))}));
    }
    assert(cash >= 0 && shares >= 0 && d.account->free_cash() >= 0 &&
           d.account->free_shares(instrument(*catalog(), kFund).id.bytes()) >= 0);
    std::int64_t held_cash = 0, held_shares = 0;
    for (const auto &[c, w] : d.account->working) {
      held_cash += w.cash;
      held_shares += w.shares;
    }
    assert(d.account->free_cash() + held_cash == cash);
    assert(d.account->free_shares(instrument(*catalog(), kFund).id.bytes()) + held_shares ==
           shares);
  }
  std::printf("random broker flow: %zu fills, %zu cancels\n", fills, cancels);
  assert(fills >= min_fills && cancels >= 10);
}
} // namespace

int main() {
  nav_follows_the_holdings();
  nav_accrues();
  fractional_fills_then_work_and_improve();
  admission();
  fund_stress();
  cancel_and_fill_race();
  session_end();
  recovery();
  ledger_matches_reports(2'000, 5'000, 20); // mostly blocked by its own working orders
  ledger_matches_reports(100'000, 3'000'000, 500);
  std::puts("broker_test: all passed");
}
