// Assert-based self-checks for the segment gateway on the shared LAB v1 wire. Exit 0 = pass.
#include "gateway_client.hpp"

using namespace marketlab;
using namespace marketlab::test;
using wire::ReasonCode;

namespace {
constexpr SimTime kSec = 1'000'000'000;
constexpr std::uint32_t kEnergy = 1, kEquity = 2;

Frames only(Frames f, std::size_t n) {
  assert(f.size() == n);
  return f;
}
void login(SegmentGateway &gw, const Client &c, SimTime now = 0) {
  const auto out = only(gw.on_frame(c.connect(), now), 1);
  assert(decode(out[0]).wire_sequence == 0 &&
         body<wire::SessionReady>(out[0]).next_command_seq == 1);
  assert(gw.connected());
}

void catalog_adapter() {
  const auto energy = engine_instruments(*catalog(), kEnergy),
             equity = engine_instruments(*catalog(), kEquity);
  assert(energy.size() == 27 && equity.size() == 3); // 26 CL months + 1 spread; ES, MES, NES
  SegmentEngine e(energy);
  assert(e.book(local("LAB:CL:M01")).rules().tick == 1 &&
         SegmentEngine(equity).book(local("LAB:ES:DEC26")).rules().tick == 25);
  assert((e.exposure(local("LAB:SP:LAB"))[0] == 1 && e.exposure(local("LAB:SP:LAB"))[1] == -1));
  assert(reference_price(*catalog(), instrument(*catalog(), "LAB:CL:M01")) == 7'000);
}

void handshake() {
  auto s = segment(kEquity);
  Client c{kEquity};
  auto refused = [&](const std::vector<std::uint8_t> &f, ReasonCode r) {
    const auto out = only(s->gateway.on_frame(f, 0), 1);
    assert(reason(out[0]) == code(r) && decode(out[0]).wire_sequence == 0);
    assert(s->gateway.must_close() && !s->gateway.connected());
    s->gateway.on_disconnect();
  };
  refused(c.encode(wire::Heartbeat{1, {}}, 1, 1), ReasonCode::session_not_ready_value);
  refused(Client{kEnergy}.connect(), ReasonCode::wrong_segment_value);
  refused(c.connect(1), ReasonCode::session_not_ready_value); // nothing to resume
  wire::Connect bad{
      id(900), id(901), 0, 0, config_hash(shared()).bytes, config_hash(shared()).bytes, {}};
  refused(c.encode(bad, 0, 0), ReasonCode::config_mismatch_value);
  bad.catalog_hash = catalog_hash(shared()).bytes;
  bad.credential.value = {1, 2, 3};
  refused(c.encode(bad, 0, 0), ReasonCode::session_not_ready_value);

  login(s->gateway, c);
  auto garbage = c.frame(wire::Heartbeat{1, {}});
  garbage[4] = 9; // unsupported version
  assert(s->gateway.on_frame(garbage, 0).empty() && s->gateway.must_close());
}

void outright_fill_reports_and_fees() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  rest(*s, "LAB:ES:DEC26", Side::Sell, 700'000, 2);
  rest(*s, "LAB:ES:DEC26", Side::Sell, 700'025, 1);
  const auto out =
      only(s->gateway.on_frame(c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'025, 5)), 0), 4);
  for (std::size_t i = 0; i < out.size(); ++i)
    assert(decode(out[i]).wire_sequence == i + 1);
  const auto accepted = body<wire::OrderReport>(out[0]);
  assert(accepted.child_id == id(1) && accepted.state.lifecycle == 1 && accepted.state.leaves == 5);
  const auto g1 = group(out[1]), g2 = group(out[2]);
  assert(g1.target_quantity == 2 && g1.target_price == atlas::Rational::make(7000).value() &&
         g1.target_leaves == 3);
  assert(g2.target_quantity == 1 && g2.cumulative_target_quantity == 3 &&
         g2.execution_id != g1.execution_id);
  assert(g1.postings.value.size() == 1 && g1.postings.value[0].position_change == 2);
  assert(g2.cumulative_fees.value[0].amount == 300'000'000); // $1 per lot, 1e-8 units
  const auto done = body<wire::OrderReport>(out[3]).state;
  assert(done.lifecycle == 3 && done.filled == 3 && done.leaves == 0 &&
         done.cumulative_fee.amount == 300'000'000);
  assert(*done.terminal_reason ==
         static_cast<std::uint16_t>(wire::TerminalReasonCode::ioc_remainder_cancelled_value));

  rest(*s, "LAB:ES:DEC26", Side::Buy, 699'975, 1);
  const auto sold =
      only(s->gateway.on_frame(c.frame(order(2, "LAB:ES:DEC26", Side::Sell, 699'975, 1)), 0), 3);
  assert(group(sold[1]).postings.value[0].position_change == -1);
  assert(*body<wire::OrderReport>(sold[2]).state.terminal_reason ==
         static_cast<std::uint16_t>(wire::TerminalReasonCode::filled_value));
}

// Spread fills post both legs; leg prices always reproduce the traded spread price.
void spread_postings() {
  auto check = [](const wire::EconomicGroup &g, std::int64_t qty) {
    assert(g.postings.value.size() == 2 && g.views.value.size() == 1);
    assert(g.postings.value[0].position_change == qty &&
           g.postings.value[1].position_change == -qty);
    assert(atlas::subtract(g.postings.value[0].allocated_price, g.postings.value[1].allocated_price)
               .value() == g.target_price);
  };
  auto s = segment(kEnergy);
  Client c{kEnergy};
  login(s->gateway, c);
  rest(*s, "LAB:CL:M01", Side::Sell, 7'001, 3);
  rest(*s, "LAB:CL:M02", Side::Buy, 6'799, 3);
  auto out = only(s->gateway.on_frame(c.frame(order(1, "LAB:SP:LAB", Side::Buy, 202, 2)), 0), 3);
  const auto implied = group(out[1]);
  check(implied, 2);
  assert(implied.postings.value[0].allocated_price ==
         atlas::from_scaled(7'001, 2).value()); // source economics
  assert(implied.postings.value[0].policy_id == 97);

  auto d = segment(kEnergy);
  Client c2{kEnergy};
  login(d->gateway, c2);
  rest(*d, "LAB:SP:LAB", Side::Buy, 195, 1);
  out = only(d->gateway.on_frame(c2.frame(order(1, "LAB:SP:LAB", Side::Sell, 195, 1)), 0), 3);
  const auto direct = group(out[1]);
  check(direct, -1);
  assert(direct.postings.value[0].allocated_price ==
         atlas::Rational::make(70).value()); // frozen reference anchor
  assert(direct.postings.value[0].policy_id == 96);
}

void order_rejections_and_idempotency() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  auto rejected = [&](wire::NewOrder o, ReasonCode r) {
    const auto out = only(s->gateway.on_frame(c.frame(o), 0), 1);
    assert(reason(out[0]) == code(r) && body<wire::Reject>(out[0]).child_id == o.child_id);
  };
  const auto good = order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1);
  auto o = good;
  o.instrument_id = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  rejected(o, ReasonCode::wrong_segment_value);
  o = good;
  o.instrument_id = id(77);
  o.instrument_id[8] = 0xFF;
  o.instrument_id[9] = 0xFF;
  rejected(o, ReasonCode::unsupported_definition_value);
  o = good;
  o.definition_version = 9;
  rejected(o, ReasonCode::unsupported_definition_value);
  o = good;
  o.tif = 2; // DAY
  rejected(o, ReasonCode::unsupported_tif_value);
  o = good;
  o.limit_price = 700'001;
  rejected(o, ReasonCode::invalid_price_value);
  o = good;
  o.limit_price = 800'025; // past the buy guard
  rejected(o, ReasonCode::invalid_price_value);
  o = good;
  o.quantity = 1'001;
  rejected(o, ReasonCode::invalid_quantity_value);

  only(s->gateway.on_frame(c.frame(good), 0), 2); // accepted, then IOC remainder cancelled
  auto again = good;
  again.request_id = id(555); // same order, new request
  const auto status = body<wire::OrderReport>(only(s->gateway.on_frame(c.frame(again), 0), 1)[0]);
  assert(status.state.lifecycle == 3 && status.originating_request == id(555));
  again.quantity = 2;
  rejected(again, ReasonCode::integrity_fault_value);

  assert(reason(only(s->gateway.on_frame(c.frame(wire::CancelOrder{id(3), id(1)}), 0), 1)[0]) ==
         code(ReasonCode::cancel_rejected_value));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::CancelOrder{id(3), id(88)}), 0), 1)[0]) ==
         code(ReasonCode::unknown_child_value));
  assert(body<wire::OrderReport>(
             only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), {}}), 0), 1)[0])
             .child_id == id(1));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(88)}), 0), 1)[0]) ==
         code(ReasonCode::unknown_child_value));
  assert(reason(only(s->gateway.on_frame(c.frame(wire::RFQ{id(5), good.instrument_id}), 0),
                     1)[0]) == code(ReasonCode::unsupported_definition_value));
  body<wire::RecoveryRequired>(
      only(s->gateway.on_frame(c.frame(wire::AccountSnapshotRequest{id(6), {}}), 0), 1)[0]);
}

void sequencing() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  const auto first = c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1));
  const auto second = c.frame(order(2, "LAB:ES:DEC26", Side::Buy, 700'000, 1));
  assert(reason(only(s->gateway.on_frame(second, 0), 1)[0]) ==
         code(ReasonCode::sequence_gap_value));
  assert(s->gateway.next_inbound_sequence() == 1); // nothing admitted past the gap
  only(s->gateway.on_frame(first, 0), 2);
  only(s->gateway.on_frame(second, 0), 2);
  assert(s->gateway.on_frame(first, 0).empty() &&
         !s->gateway.must_close()); // exact duplicate delivery
  const auto conflicting = c.encode(wire::Heartbeat{1, {}}, 1, 1);
  assert(reason(only(s->gateway.on_frame(conflicting, 0), 1)[0]) ==
         code(ReasonCode::integrity_fault_value));
  assert(s->gateway.must_close());
}

void credits() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  std::uint64_t child = 1;
  auto next = [&](SimTime t) {
    return s->gateway.on_frame(c.frame(order(child++, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), t);
  };
  for (int i = 0; i < 200; ++i)
    only(next(0), 2);
  assert(reason(only(next(0), 1)[0]) == code(ReasonCode::capacity_exceeded_value));
  // Control lane is separate; 1 ms refills exactly one order credit.
  body<wire::OrderReport>(
      only(s->gateway.on_frame(c.frame(wire::OrderStatus{id(4), id(1)}), 0), 1)[0]);
  only(next(kSec / 1000), 2);
  assert(reason(only(next(kSec / 1000), 1)[0]) == code(ReasonCode::capacity_exceeded_value));
}

void replay_resume_and_retention() {
  auto config = gateway_config(shared(), kEquity);
  config.limits.retained_reports = 4;
  auto s = segment(kEquity, config);
  Client c{kEquity};
  login(s->gateway, c);
  const auto sent =
      only(s->gateway.on_frame(c.frame(order(1, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), 0), 2);
  s->gateway.on_disconnect();
  const auto ready = body<wire::SessionReady>(only(s->gateway.on_frame(c.connect(1), kSec), 1)[0]);
  assert(ready.next_command_seq == c.seq && ready.latest_report_seq == 2);
  const auto batch = body<wire::ReplayBatch>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), 1, 2, 10}), kSec), 1)[0]);
  assert(batch.complete && batch.records.value.size() == 2 &&
         batch.records.value[1].wire_sequence == 2);
  assert(std::equal(sent[1].begin() + 44, sent[1].end(),
                    batch.records.value[1].body.value.begin())); // original bytes
  const auto part = body<wire::ReplayBatch>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(7), 1, 2, 1}), kSec), 1)[0]);
  assert(!part.complete && part.records.value.size() == 1);
  for (std::uint64_t k = 2; k <= 3; ++k)
    only(s->gateway.on_frame(c.frame(order(k, "LAB:ES:DEC26", Side::Buy, 700'000, 1)), kSec), 2);
  const auto gone = body<wire::RecoveryRequired>(
      only(s->gateway.on_frame(c.frame(wire::ReplayReports{id(8), 1, 9, 10}), kSec), 1)[0]);
  assert(gone.reason == code(ReasonCode::snapshot_required_value));

  s->gateway.on_disconnect(); // a second, different session cannot replace the first
  assert(reason(only(s->gateway.on_frame(c.connect(0), kSec), 1)[0]) ==
         code(ReasonCode::session_not_ready_value));
}

void heartbeats() {
  auto s = segment(kEquity);
  Client c{kEquity};
  login(s->gateway, c);
  assert(s->gateway.on_timer(kSec / 2).empty());
  const auto hb = only(s->gateway.on_timer(kSec), 1);
  assert(decode(hb[0]).wire_sequence == 1 && !body<wire::Heartbeat>(hb[0]).echo_id); // sequenced
  const auto echo = only(s->gateway.on_frame(c.frame(wire::Heartbeat{42, {}}), 2 * kSec), 1);
  assert(body<wire::Heartbeat>(echo[0]).echo_id == 42u);
  assert(s->gateway.on_frame(c.frame(wire::Heartbeat{43, 1}), 2 * kSec)
             .empty()); // echoes are not echoed
  s->gateway.on_timer(4 * kSec);
  assert(s->gateway.connected());
  s->gateway.on_timer(5 * kSec); // three missed intervals
  assert(!s->gateway.connected());
}
} // namespace

int main() {
  catalog_adapter();
  handshake();
  outright_fill_reports_and_fees();
  spread_postings();
  order_rejections_and_idempotency();
  sequencing();
  credits();
  replay_resume_and_retention();
  heartbeats();
  std::puts("gateway_test: all passed");
}
