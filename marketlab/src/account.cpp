#include "marketlab/account.hpp"

#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <stdexcept>

namespace marketlab {

namespace wire = atlas::wire;
using Json = nlohmann::json; // sorted keys: dump() is the canonical compact form

namespace {
template <class T> T checked(atlas::Result<T> r) {
  if (!r)
    throw std::logic_error("futures account arithmetic out of range");
  return r.value();
}

Json money(std::int64_t amount, std::uint32_t currency) {
  return {{"amount", checked(atlas::format_decimal(amount, 8))}, {"currency", currency}};
}

Json fence_json(const wire::Fence &f) {
  Json marks = Json::array();
  for (const auto &c : f.watermarks.value)
    marks.push_back({{"channel_id", c.channel_id},
                     {"channel_epoch", std::to_string(c.channel_epoch)},
                     {"packet_sequence", std::to_string(c.packet_sequence)},
                     {"message_ordinal", c.message_ordinal},
                     {"event_ordinal", std::to_string(c.event_ordinal)}});
  return {{"fence_id", atlas::id_hex(f.fence_id)}, {"watermarks", std::move(marks)}};
}

// LAB definition: SHA-256 of the order's v1 wire body without its leading request ID.
std::string semantic_hash(const wire::Id &run_id, const ClientOrder &o) {
  const auto frame = wire::encode(wire::GatewayFrame{run_id, 1, 1, o.endpoint, o.request});
  if (!frame)
    throw std::logic_error("accepted order no longer encodes");
  const std::string_view bytes(reinterpret_cast<const char *>(frame.value().data()),
                               frame.value().size());
  return atlas::hash_hex(atlas::sha256(bytes.substr(44 + 16)));
}

Json child_json(const wire::Id &run_id, const ClientOrder &o, const char *domain) {
  static constexpr const char *kCancel[] = {"NONE", "REQUESTED", "PENDING", "CONFIRMED",
                                            "REJECTED"};
  static constexpr const char *kReason[] = {
      "FILLED",   "IOC_REMAINDER_CANCELLED", "USER_CANCELLED",   "DAY_EXPIRED",
      "REJECTED", "SESSION_RESET",           "INSTRUMENT_CLOSED"};
  const std::string leaves = std::to_string(o.state.leaves);
  Json state{
      {"child_id", atlas::id_hex(o.request.child_id)},
      // Placeholder: the schema needs a nonzero parent, but the wire never tells the exchange one.
      // Clients must use their own child-to-parent mapping and ignore this field.
      {"parent_id", atlas::id_hex(o.request.child_id)},
      {"instrument_id", atlas::id_hex(o.request.instrument_id)},
      {"endpoint_id", o.endpoint},
      {"session_id", atlas::id_hex(o.session)},
      {"session_epoch", "1"},
      {"quantity_domain", domain},
      {"original_quantity", std::to_string(o.state.original)},
      {"filled_quantity", std::to_string(o.state.filled)},
      {"leaves_quantity", leaves},
      {"maximum_still_fillable", leaves},
      {"lifecycle", o.state.terminal_reason ? "TERMINAL" : "WORKING"},
      {"cancellation", kCancel[o.state.cancel_state - 1]},
      {"execution_certainty", "KNOWN"},
      {"pending_request_ids", Json::array()},
      {"cumulative_fee", money(o.state.cumulative_fee.amount, o.state.cumulative_fee.currency_id)},
      {"reconciliation", !o.state.terminal_reason ? "OPEN"
                         : o.fence                ? "PRIVATE_RESOLVED_PUBLIC_PENDING"
                                                  : "RECONCILED"}};
  if (o.state.terminal_reason)
    state["terminal_reason"] = kReason[*o.state.terminal_reason - 1];
  if (o.fence)
    state["publication_fence"] = fence_json(*o.fence);
  return {{"accepted_semantic_hash", semantic_hash(run_id, o)}, {"state", std::move(state)}};
}

// Reserved margin and absolute reference value of one lot, in 1e-8 units of the account currency.
struct LotCharge {
  std::int64_t margin, gross;
};
LotCharge lot_charge(const atlas::Catalog &catalog, const atlas::InstrumentSpec &spec) {
  const auto &anchors = catalog.definitions().anchors;
  const auto anchor = std::find_if(anchors.begin(), anchors.end(),
                                   [&](const auto &a) { return a.id == spec.admission.reference; });
  if (anchor == anchors.end())
    throw std::logic_error("catalog instrument has no reference price");
  const auto value =
      checked(atlas::to_scaled_exact(checked(atlas::multiply(anchor->value, spec.multiplier)), 8));
  return {spec.admission.margin.coefficient, std::abs(value)};
}
} // namespace

FuturesAccount::FuturesAccount(wire::Id id, std::shared_ptr<const atlas::Catalog> catalog,
                               const atlas::AccountSnapshot &start, atlas::AccountLimits limits)
    : Account(id, "FUTURES", start.futures_cash), catalog_(std::move(catalog)),
      limits_(std::move(limits)) {
  if (!catalog_ || limits_.margin_cap.unit.value() != currency_ ||
      limits_.gross_cap.unit.value() != currency_ || limits_.fee_cap.unit.value() != currency_)
    throw std::invalid_argument("FuturesAccount: missing catalog or limits in another currency");
  for (const auto &p : start.positions) {
    if (p.domain != atlas::QuantityDomain::contract)
      continue; // shares belong to the broker account
    const auto *spec = catalog_->find(p.instrument);
    if (!spec || !spec->legs.empty())
      throw std::invalid_argument("FuturesAccount: starting position is not an outright");
    if (p.steps != 0)
      positions_[p.instrument.bytes()] = p.steps;
  }
}

const char *FuturesAccount::financial_refusal(const atlas::InstrumentSpec &spec,
                                              std::int64_t signed_lots,
                                              std::int64_t order_fee) const {
  auto after = positions_;
  std::vector<wire::Id> touched;
  const auto add = [&](const atlas::InstrumentId &leg, std::int64_t lots) {
    auto &position = after[leg.bytes()];
    position = checked(atlas::checked_add(position, lots));
    touched.push_back(leg.bytes());
  };
  if (spec.legs.empty())
    add(spec.id, signed_lots);
  for (const auto &leg : spec.legs)
    add(leg.instrument, checked(atlas::checked_mul(signed_lots, leg.signed_contract_ratio)));

  const auto held = [&](const wire::Id &leg) {
    const auto p = positions_.find(leg);
    return p == positions_.end() ? 0 : std::abs(p->second);
  };
  const auto find = [&](const wire::Id &leg) -> const atlas::InstrumentSpec & {
    const auto parsed = atlas::InstrumentId::parse(atlas::id_hex(leg));
    const auto *s = parsed ? catalog_->find(parsed.value()) : nullptr;
    if (!s)
      throw std::logic_error("position in an instrument outside the catalog");
    return *s;
  };
  for (const auto &leg : touched)
    if (std::abs(after[leg]) > find(leg).admission.gross_cap && std::abs(after[leg]) > held(leg))
      return "instrument position limit";

  const auto charges = [&](const std::map<wire::Id, std::int64_t> &positions) {
    LotCharge total{0, 0};
    for (const auto &[leg, lots] : positions) {
      const auto lot = lot_charge(*catalog_, find(leg));
      total.margin = checked(atlas::checked_add(
          total.margin, checked(atlas::checked_mul(lot.margin, std::abs(lots)))));
      total.gross = checked(
          atlas::checked_add(total.gross, checked(atlas::checked_mul(lot.gross, std::abs(lots)))));
    }
    return total;
  };
  const LotCharge now = charges(positions_), then = charges(after);
  if (then.margin > limits_.margin_cap.coefficient && then.margin > now.margin)
    return "account margin limit";
  if (then.gross > limits_.gross_cap.coefficient && then.gross > now.gross)
    return "account gross exposure limit";

  // Net exposure by factor, in contracts, through each outright's exposure basis.
  const auto exposure = [&](const std::map<wire::Id, std::int64_t> &positions) {
    std::map<std::uint32_t, atlas::Rational> out;
    for (const auto &[leg, lots] : positions) {
      const auto &bases = catalog_->definitions().bases;
      const auto basis = std::find_if(bases.begin(), bases.end(), [&](const auto &b) {
        return b.id == find(leg).exposure_basis;
      });
      if (basis == bases.end())
        throw std::logic_error("catalog exposure basis missing");
      for (std::size_t k = 0; k < basis->factors.size(); ++k) {
        auto &sum = out[basis->factors[k].value()];
        sum = checked(atlas::add(
            sum,
            checked(atlas::multiply(basis->direction[k], checked(atlas::Rational::make(lots))))));
      }
    }
    return out;
  };
  auto before = exposure(positions_), held_after = exposure(after);
  const auto breaks = [&](const atlas::RiskRow &row) {
    const auto stressed = [&](std::map<std::uint32_t, atlas::Rational> &by_factor) {
      const auto v = checked(atlas::multiply(row.coefficient, by_factor[row.factor.value()]));
      return v < atlas::Rational{} ? checked(atlas::subtract(atlas::Rational{}, v)) : v;
    };
    const auto value = stressed(held_after);
    return value > row.limit && value > stressed(before);
  };
  if (std::any_of(limits_.stress.begin(), limits_.stress.end(), breaks))
    return "account stress limit";
  std::vector<const atlas::InstrumentSpec *> rows{&spec};
  for (const auto &leg : touched)
    rows.push_back(&find(leg));
  for (const auto *i : rows)
    if (std::any_of(i->admission.stress_rows.begin(), i->admission.stress_rows.end(), breaks))
      return "instrument stress limit";
  if (order_fee > limits_.fee_cap.coefficient - fees_)
    return "account fee limit";
  const std::int64_t cash = cash_ - order_fee;
  if (cash < 0 || (then.margin > cash && then.margin > now.margin))
    return "insufficient account cash";
  return nullptr;
}

BrokerAccount::BrokerAccount(wire::Id id, const atlas::AccountSnapshot &start)
    : Account(id, "BROKER", start.broker_cash) {
  for (const auto &p : start.positions) {
    if (p.domain == atlas::QuantityDomain::contract)
      continue;
    if (p.steps < 0)
      throw std::invalid_argument("BrokerAccount: short starting position");
    if (p.steps != 0)
      positions_[p.instrument.bytes()] = p.steps;
  }
}

std::int64_t BrokerAccount::free_cash() const {
  std::int64_t free = cash_;
  for (const auto &[child, w] : working)
    free = checked(atlas::checked_add(free, -w.cash));
  return free;
}

std::int64_t BrokerAccount::free_shares(const wire::Id &instrument) const {
  std::int64_t free = position(instrument);
  for (const auto &[child, w] : working)
    if (orders.at(child).request.instrument_id == instrument)
      free -= w.shares;
  return free;
}

std::int64_t Account::position(const wire::Id &instrument) const {
  const auto p = positions_.find(instrument);
  return p == positions_.end() ? 0 : p->second;
}

void Account::post(const wire::EconomicGroup &group, wire::MoneyRecord fee_change) {
  if (fee_change.currency_id != currency_)
    throw std::logic_error("fee currency differs from the account currency");
  for (const auto &p : group.postings.value) {
    auto &position = positions_[p.instrument_id];
    position = checked(atlas::checked_add(position, p.position_change));
    if (position == 0)
      positions_.erase(p.instrument_id);
  }
  for (const auto &s : group.settlements.value) {
    if (s.currency_id != currency_)
      throw std::logic_error("settlement currency differs from the account currency");
    cash_ = checked(atlas::checked_add(cash_, s.rounded.amount));
  }
  fees_ = checked(atlas::checked_add(fees_, fee_change.amount));
  cash_ = checked(atlas::checked_add(cash_, -fee_change.amount));
  executions_.push_back({group.execution_id, group.child_id, group.group_version});
  ++revision_;
}

void Account::reverse(const wire::EconomicGroup &group, const wire::Id &correction,
                      std::optional<wire::Id> replacement) {
  for (const auto &c : corrections_)
    if (c.prior == group.execution_id)
      throw std::runtime_error("execution already corrected");
  if (!futures())
    for (const auto &p : group.postings.value)
      if (position(p.instrument_id) < p.position_change)
        throw std::runtime_error("correction would leave the broker account short");
  for (const auto &p : group.postings.value) {
    auto &position = positions_[p.instrument_id];
    position = checked(atlas::checked_add(position, -p.position_change));
    if (position == 0)
      positions_.erase(p.instrument_id);
  }
  for (const auto &s : group.settlements.value)
    cash_ = checked(atlas::checked_add(cash_, -s.rounded.amount));
  corrections_.push_back({correction, group.execution_id, group.group_version, replacement});
  ++revision_;
}

std::string Account::snapshot_json(const wire::Id &run_id, const wire::Hash &config_hash,
                                   const wire::RecoveryCut &cut) const {
  const char *domain = futures() ? "CONTRACT" : "SHARE_STEP";
  Json children = Json::array(), executions = Json::array(), positions = Json::array(),
       corrections = Json::array();
  // The contract orders children by canonical hex, which is the map's byte order.
  for (const auto &[child, o] : orders)
    children.push_back(child_json(run_id, o, domain));
  for (const auto &e : executions_)
    executions.push_back({{"execution_id", atlas::id_hex(e.execution)},
                          {"child_id", atlas::id_hex(e.child)},
                          {"group_version", e.version}});
  for (const auto &c : corrections_) {
    corrections.push_back({{"correction_id", atlas::id_hex(c.correction)},
                           {"prior_execution_id", atlas::id_hex(c.prior)},
                           {"prior_group_version", c.version}});
    if (c.replacement)
      corrections.back()["replacement_execution_id"] = atlas::id_hex(*c.replacement);
  }
  for (const auto &[instrument, steps] : positions_)
    positions.push_back({{"instrument", atlas::id_hex(instrument)},
                         {"domain", domain},
                         {"steps", std::to_string(steps)}});
  return Json{{"format_version", 1},
              {"run_id", atlas::id_hex(run_id)},
              {"account_id", atlas::id_hex(id)},
              {"account_scope", scope_},
              {"config_hash", atlas::hash_hex({config_hash})},
              {"cut",
               {{"session_id", atlas::id_hex(cut.session_id)},
                {"session_epoch", std::to_string(cut.session_epoch)},
                {"applied_command_seq", std::to_string(cut.applied_command_seq)},
                {"included_report_seq", std::to_string(cut.included_report_seq)},
                {"account_revision", std::to_string(cut.account_revision)}}},
              {"children", std::move(children)},
              {"executions", std::move(executions)},
              {"corrections", std::move(corrections)},
              {"balances", {money(cash_, currency_)}},
              {"positions", std::move(positions)},
              {"cumulative_fees", {money(fees_, currency_)}},
              {"terminal_residuals", Json::array()},
              {"history_complete", true},
              {"missing_history_reason", ""},
              {"accepted_child_capacity", std::to_string(kCapacity)},
              {"economic_identity_capacity", std::to_string(kCapacity)}}
      .dump();
}

} // namespace marketlab
