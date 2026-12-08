// Authoritative simulator account posting and versioned execution-lineage recovery.
// V2 mutation stages all position/cash/dedup state before publication. Corrections
// reverse actual recorded settlement rows only and retain cumulative charged fees;
// futures principal, entry-price valuation and margin are separate noncash views.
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
// Promote checked financial arithmetic failures before changing account state.
template <class T> T checked(atlas::Result<T> r) {
  if (!r)
    throw std::logic_error("futures account arithmetic out of range");
  return r.value();
}

// Serialize actual wallet posting units as exact eight-decimal Money.
Json money(std::int64_t amount, std::uint32_t currency) {
  return {{"amount", checked(atlas::format_decimal(amount, 8))}, {"currency", currency}};
}

// Serialize existing complete-event watermark identities without remapping channels.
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

// Serialize versioned native child facts; gateway v2 carries no invented engine parent/progress.
Json child_json(const wire::Id &run_id, const ClientOrder &o, const char *domain,
                bool native = false, std::uint64_t economic = 0, std::uint64_t revision = 0) {
  static constexpr const char *kCancel[] = {"NONE", "REQUESTED", "PENDING", "CONFIRMED",
                                            "REJECTED"};
  static constexpr const char *kReason[] = {
      "FILLED",   "IOC_REMAINDER_CANCELLED", "USER_CANCELLED",   "DAY_EXPIRED",
      "REJECTED", "SESSION_RESET",           "INSTRUMENT_CLOSED"};
  const std::string leaves = std::to_string(o.state.leaves);
  Json state{
      {"child_id", atlas::id_hex(o.request.child_id)},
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
  if (native) {
    state.erase("filled_quantity");
    state.erase("pending_request_ids");
    state.erase("reconciliation");
    state.erase("publication_fence");
    state["historical_filled_quantity"] = std::to_string(o.state.filled);
    state["economic_filled_quantity"] = std::to_string(economic);
    state["accounting_revision"] = std::to_string(revision);
    state["accepted_semantic_hash"] = semantic_hash(run_id, o);
    return state;
  }
  // Preserve the historical v1 fixture representation only for explicitly pinned legacy runs.
  state["parent_id"] = atlas::id_hex(o.request.child_id);
  return {{"accepted_semantic_hash", semantic_hash(run_id, o)}, {"state", std::move(state)}};
}

// Serialize complete native economics with explicit domains and actual recorded cash rows.
Json group_json(const wire::EconomicGroup &group, const char *domain) {
  const auto rat = [](atlas::Rational value) {
    return Json{{"n", std::to_string(value.numerator())},
                {"d", std::to_string(value.denominator())}};
  };
  Json postings = Json::array(), settlements = Json::array(), fees = Json::array(),
       views = Json::array();
  for (const auto &p : group.postings.value)
    postings.push_back({{"instrument_id", atlas::id_hex(p.instrument_id)},
                        {"quantity_domain", domain},
                        {"signed_position_steps", std::to_string(p.position_change)},
                        {"allocated_price", rat(p.allocated_price)},
                        {"allocation_policy_id", p.policy_id},
                        {"posting_role", "POSITION"}});
  for (const auto &s : group.settlements.value)
    settlements.push_back({{"currency_id", s.currency_id},
                           {"exact", rat(s.exact)},
                           {"rounded", money(s.rounded.amount, s.rounded.currency_id)},
                           {"residual", rat(s.residual)}});
  for (const auto &fee : group.cumulative_fees.value)
    fees.push_back(money(fee.amount, fee.currency_id));
  for (const auto &view : group.views.value)
    views.push_back({{"group_ordinal", view.group_ordinal},
                     {"instrument_id", atlas::id_hex(view.instrument_id)},
                     {"signed_quantity", std::to_string(view.signed_quantity)},
                     {"price", rat(view.price)},
                     {"policy_id", view.policy_id},
                     {"role", view.role == 1   ? "SUMMARY"
                              : view.role == 2 ? "LEG"
                                               : "GROUP"}});
  Json result = {{"execution_id", atlas::id_hex(group.execution_id)},
                 {"child_id", atlas::id_hex(group.child_id)},
                 {"group_version", group.group_version},
                 {"instrument_id", atlas::id_hex(group.instrument_id)},
                 {"target_quantity", std::to_string(group.target_quantity)},
                 {"target_price", rat(group.target_price)},
                 {"cumulative_target_quantity", std::to_string(group.cumulative_target_quantity)},
                 {"target_leaves", std::to_string(group.target_leaves)},
                 {"posting_legs", postings},
                 {"settlements", settlements},
                 {"cumulative_fees", fees},
                 {"allocation_views", views}};
  if (group.public_fence)
    result["publication_fence"] = fence_json(*group.public_fence);
  return result;
}
// Hash retained wire content rather than regenerating historical settlement amounts.
Json frozen_group(const wire::EconomicGroup &group, const char *domain) {
  const auto encoded = wire::encode(group);
  if (!encoded)
    throw std::runtime_error("retained economic group no longer encodes");
  return {{"content_sha256",
           atlas::hash_hex(atlas::sha256(
               {reinterpret_cast<const char *>(encoded.value().data()), encoded.value().size()}))},
          {"group", group_json(group, domain)}};
}

// Reserved margin and absolute reference value of one lot, in 1e-8 units of the account currency.
struct LotCharge {
  std::int64_t margin, gross;
};
// Compute conservative per-contract margin and frozen-reference gross capacity charges.
LotCharge lot_charge(const atlas::Catalog &catalog, const atlas::InstrumentSpec &spec) {
  const auto &anchors = catalog.definitions().anchors;
  const auto anchor = std::find_if(anchors.begin(), anchors.end(),
                                   [&](const auto &a) { return a.id == spec.admission.reference; });
  if (anchor == anchors.end())
    throw std::logic_error("catalog instrument has no reference price");
  // Rounded up: an inverted FX reference (50/37) has no exact 1e-8 form.
  const auto value = checked(atlas::to_scaled_exact(
      checked(atlas::round_to_step(checked(atlas::multiply(anchor->value, spec.multiplier)),
                                   checked(atlas::from_scaled(1, 8)), atlas::Rounding::ceil)),
      8));
  return {spec.admission.margin.coefficient, std::abs(value)};
}
} // namespace

// Pin futures starting positions, conservative admission limits and frozen catalog.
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

// Check conservative post-fill margin/gross/stress/fee capacity using actual cash.
const char *FuturesAccount::financial_refusal(const atlas::InstrumentSpec &spec,
                                              std::int64_t signed_lots,
                                              std::int64_t order_fee,
                                              std::int64_t premium) const {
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
  const std::int64_t cash = checked(atlas::checked_add(cash_ - order_fee, -premium));
  if (cash < 0 || (then.margin > cash && then.margin > now.margin))
    return "insufficient account cash";
  return nullptr;
}

// Pin the separate broker wallet and reject unsupported short starting shares.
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

// Subtract outstanding broker cash reservations from actual spendable wallet cash.
std::int64_t BrokerAccount::free_cash() const {
  std::int64_t free = cash_;
  for (const auto &[child, w] : working)
    free = checked(atlas::checked_add(free, -w.cash));
  return free;
}

// Subtract possibly fillable broker sell reservations from recorded held shares.
std::int64_t BrokerAccount::free_shares(const wire::Id &instrument) const {
  std::int64_t free = position(instrument);
  for (const auto &[child, w] : working)
    if (orders.at(child).request.instrument_id == instrument)
      free -= w.shares;
  return free;
}

// Read a recorded native position, treating an absent row as exact zero.
std::int64_t Account::position(const wire::Id &instrument) const {
  const auto p = positions_.find(instrument);
  return p == positions_.end() ? 0 : p->second;
}

// Commit validated position, settlement and fee changes with retained execution identity.
void Account::post(const wire::EconomicGroup &group, wire::MoneyRecord fee_change) {
  if (version_two_) {
    const auto encoded = wire::encode(group);
    if (!encoded)
      throw std::runtime_error("EXECUTION_GROUP_INVALID");
    const auto digest = atlas::sha256({reinterpret_cast<const char *>(encoded.value().data()),
                                       encoded.value().size()})
                            .bytes;
    const auto known = heads_.find(group.execution_id);
    if (known != heads_.end()) {
      if (known->second.hash != digest)
        throw std::runtime_error("EXECUTION_IDENTITY_CONFLICT");
      return;
    }
    // Include both owned original/active copies and a conservative JSON recovery
    // expansion before posting; retained reversal history is never evicted.
    const auto bytes = 16 * encoded.value().size() + 1024;
    if (executions_full() || bytes > retained_limit_ - retained_bytes_)
      throw std::runtime_error("ACCOUNTING_RETENTION_EXHAUSTED");
    if (futures() && !group.settlements.value.empty())
      throw std::runtime_error("SETTLEMENT_POLICY_MISMATCH");
    if (fee_change.currency_id != currency_ || fee_change.amount < 0)
      throw std::runtime_error("FEE_POLICY_MISMATCH");
    auto positions = positions_;
    auto cash = cash_;
    const auto fees = checked(atlas::checked_add(fees_, fee_change.amount));
    for (const auto &posting : group.postings.value) {
      auto &position = positions[posting.instrument_id];
      position = checked(atlas::checked_add(position, posting.position_change));
      if (!position)
        positions.erase(posting.instrument_id);
    }
    for (const auto &settlement : group.settlements.value) {
      if (settlement.currency_id != currency_ || settlement.rounded.currency_id != currency_ ||
          checked(atlas::subtract(settlement.exact,
                                  checked(atlas::from_scaled(settlement.rounded.amount, 8)))) !=
              settlement.residual)
        throw std::runtime_error("SETTLEMENT_POLICY_MISMATCH");
      cash = checked(atlas::checked_add(cash, settlement.rounded.amount));
    }
    cash = checked(atlas::checked_add(cash, -fee_change.amount));
    auto lineages = lineages_;
    auto heads = heads_;
    auto executions = executions_;
    lineages.emplace(group.execution_id, Lineage{group, group, {}});
    heads.emplace(group.execution_id, Head{group.execution_id, digest, group.group_version});
    executions.push_back({group.execution_id, group.child_id, group.group_version});
    if (revision_ == UINT64_MAX)
      throw std::runtime_error("ACCOUNTING_REVISION_OVERFLOW");
    positions_ = std::move(positions);
    cash_ = cash;
    fees_ = fees;
    lineages_ = std::move(lineages);
    heads_ = std::move(heads);
    executions_ = std::move(executions);
    retained_bytes_ += bytes;
    ++revision_;
    return;
  }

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

// Apply the pinned legacy reversal path only for explicitly legacy account semantics.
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

// Freeze complete versioned account history and exact actual wallet state for recovery.
std::string Account::snapshot_json(const wire::Id &run_id, const wire::Hash &config_hash,
                                   const wire::RecoveryCut &cut) const {
  const char *domain = futures() ? "CONTRACT" : "SHARE_STEP";
  Json children = Json::array(), executions = Json::array(), positions = Json::array(),
       corrections = Json::array();
  // The contract orders children by canonical hex, which is the map's byte order.
  for (const auto &[child, o] : orders)
    children.push_back(child_json(run_id, o, domain, version_two_,
                                  version_two_ ? economic_quantity(child) : 0, revision_));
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
  Json result = {{"format_version", 1},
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
                 {"economic_identity_capacity", std::to_string(kCapacity)}};
  if (version_two_) {
    result["format_version"] = 2;
    result.erase("terminal_residuals");
    result["correction_policy"] = "ECONOMIC_REVERSAL_PAUSE_V1";
    result["correction_fee_policy"] = "RETAIN_CUMULATIVE_CHARGES_V1";
    result["futures_cash_policy"] = "FEES_ONLY_NO_SETTLEMENT_V1";
    result["accounting_revision"] = std::to_string(revision_);
    result["pending_corrections"] = Json::array();
    result["executions"] = Json::array();
    result["corrections"] = Json::array();
    for (const auto &[origin, lineage] : lineages_) {
      Json ids = Json::array();
      for (const auto &id : lineage.corrections)
        ids.push_back(atlas::id_hex(id));
      Json entry = {
          {"origin_execution_id", atlas::id_hex(origin)},
          {"child_id", atlas::id_hex(lineage.original.child_id)},
          {"instrument_id", atlas::id_hex(lineage.original.instrument_id)},
          {"quantity_domain", domain},
          {"original_group", frozen_group(lineage.original, domain)},
          {"historical_target_quantity", std::to_string(lineage.original.target_quantity)},
          {"status", lineage.active ? "ACTIVE" : "BUSTED"},
          {"economic_target_quantity",
           std::to_string(lineage.active ? lineage.active->target_quantity : 0)},
          {"applied_correction_ids", ids}};
      if (lineage.active)
        entry["active_group"] = frozen_group(*lineage.active, domain);
      result["executions"].push_back(std::move(entry));
    }
    for (const auto &c : corrections_) {
      Json entry = {{"correction_id", atlas::id_hex(c.correction)},
                    {"child_id", atlas::id_hex(c.child)},
                    {"reason", c.reason == 1 ? "TRADE_BUST" : "PRICE_ADJUSTMENT"},
                    {"semantic_sha256", atlas::hash_hex({c.digest})},
                    {"prior_execution_id", atlas::id_hex(c.prior)},
                    {"prior_group_version", c.version},
                    {"prior_group_sha256", atlas::hash_hex({c.prior_hash})}};
      if (c.replacement) {
        entry["replacement_execution_id"] = atlas::id_hex(*c.replacement);
        entry["replacement_group_sha256"] = atlas::hash_hex({*c.replacement_hash});
      }
      result["corrections"].push_back(std::move(entry));
    }
  }
  return result.dump();
}

} // namespace marketlab

namespace marketlab {
// Runtime policy changes cannot reinterpret already admitted legacy executions.
void Account::use_version_two(std::size_t byte_limit) {
  if (byte_limit == 0 || byte_limit > 33554432)
    throw std::invalid_argument("ACCOUNTING_RETENTION_BOUND");
  retained_limit_ = std::min(retained_limit_, byte_limit);
  if (version_two_)
    return;
  if (!orders.empty() || !executions_.empty())
    throw std::logic_error("account policy changed during a run");
  version_two_ = true;
}
// Sum active native quantities across retained original lineages without changing history.
std::uint64_t Account::economic_quantity(const wire::Id &child) const {
  std::uint64_t quantity = 0;
  for (const auto &[id, lineage] : lineages_) {
    (void)id;
    if (lineage.active && lineage.original.child_id == child) {
      if (UINT64_MAX - quantity < lineage.active->target_quantity)
        throw std::overflow_error("economic quantity");
      quantity += lineage.active->target_quantity;
    }
  }
  return quantity;
}
// Apply economic facts even when they expose a deficit; risk reconciliation follows the commit.
bool Account::correct(const wire::EconomicGroup &prior,
                      const std::optional<wire::EconomicGroup> &replacement,
                      const wire::Id &correction) {
  if (!version_two_)
    throw std::logic_error("v2 correction reducer requires explicit policy binding");
  const auto old_bytes = wire::encode(prior);
  if (!old_bytes)
    throw std::runtime_error("EXECUTION_GROUP_INVALID");
  const auto old_hash = atlas::sha256({reinterpret_cast<const char *>(old_bytes.value().data()),
                                       old_bytes.value().size()})
                            .bytes;
  auto semantic = old_bytes.value();
  std::optional<wire::Hash> new_hash;
  if (replacement) {
    const auto encoded = wire::encode(*replacement);
    if (!encoded)
      throw std::runtime_error("EXECUTION_GROUP_INVALID");
    new_hash = atlas::sha256(
                   {reinterpret_cast<const char *>(encoded.value().data()), encoded.value().size()})
                   .bytes;
    semantic.insert(semantic.end(), encoded.value().begin(), encoded.value().end());
  }
  // Canonical semantic digest binds ownership, association fields and exact group
  // hashes, independently of report delivery identity and subsequent active heads.
  const auto reason = replacement ? 2 : 1;
  const auto semantic_text = std::string("ATLAS_CORRECTION_V2|") + atlas::id_hex(prior.child_id) +
                             "|" + atlas::id_hex(prior.execution_id) + "|" +
                             std::to_string(prior.group_version) + "|" +
                             (replacement ? atlas::id_hex(replacement->execution_id) : "-") + "|" +
                             std::to_string(reason) + "|" + atlas::hash_hex({old_hash}) + "|" +
                             (new_hash ? atlas::hash_hex({*new_hash}) : "-");
  const auto digest = atlas::sha256(semantic_text).bytes;
  for (const auto &known : corrections_)
    if (known.correction == correction) {
      if (known.digest != digest)
        throw std::runtime_error("CORRECTION_IDENTITY_CONFLICT");
      return false;
    }
  const auto retained_cost = semantic.size() * 16 + 1024;
  if (executions_full() || retained_cost > retained_limit_ - retained_bytes_)
    throw std::runtime_error("ACCOUNTING_RETENTION_EXHAUSTED");
  const auto head = heads_.find(prior.execution_id);
  if (head == heads_.end() || head->second.version != prior.group_version ||
      head->second.hash != old_hash)
    throw std::runtime_error("CORRECTION_PRIOR_UNKNOWN");
  const auto &retained = lineages_.at(head->second.origin);
  if (!retained.active || retained.active->execution_id != prior.execution_id)
    throw std::runtime_error("CORRECTION_STALE_HEAD");
  if (futures() && (!prior.settlements.value.empty() ||
                    (replacement && !replacement->settlements.value.empty())))
    throw std::runtime_error("SETTLEMENT_POLICY_MISMATCH");
  if (replacement) {
    if (replacement->child_id != prior.child_id ||
        replacement->instrument_id != prior.instrument_id ||
        replacement->target_quantity != prior.target_quantity ||
        replacement->cumulative_target_quantity != prior.cumulative_target_quantity ||
        replacement->target_leaves != prior.target_leaves ||
        heads_.contains(replacement->execution_id))
      throw std::runtime_error("CORRECTION_OWNER_OR_QUANTITY");
    std::map<wire::Id, __int128> vector;
    for (const auto &p : prior.postings.value)
      vector[p.instrument_id] -= p.position_change;
    for (const auto &p : replacement->postings.value)
      vector[p.instrument_id] += p.position_change;
    for (const auto &[id, quantity] : vector) {
      (void)id;
      if (quantity)
        throw std::runtime_error("CORRECTION_POSITION_VECTOR");
    }
    if (prior.cumulative_fees.value.size() != replacement->cumulative_fees.value.size())
      throw std::runtime_error("FEE_POLICY_MISMATCH");
    for (std::size_t n = 0; n < prior.cumulative_fees.value.size(); ++n)
      if (prior.cumulative_fees.value[n].amount != replacement->cumulative_fees.value[n].amount ||
          prior.cumulative_fees.value[n].currency_id !=
              replacement->cumulative_fees.value[n].currency_id)
        throw std::runtime_error("FEE_POLICY_MISMATCH");
  }
  auto positions = positions_;
  auto cash = cash_;
  const auto apply = [&](const wire::EconomicGroup &group, int sign) {
    for (const auto &posting : group.postings.value) {
      const auto change = checked(atlas::checked_mul(posting.position_change, sign));
      auto &position = positions[posting.instrument_id];
      position = checked(atlas::checked_add(position, change));
      if (!position)
        positions.erase(posting.instrument_id);
    }
    for (const auto &settlement : group.settlements.value) {
      if (settlement.currency_id != currency_ || settlement.rounded.currency_id != currency_ ||
          checked(atlas::subtract(settlement.exact,
                                  checked(atlas::from_scaled(settlement.rounded.amount, 8)))) !=
              settlement.residual)
        throw std::runtime_error("SETTLEMENT_POLICY_MISMATCH");
      cash = checked(
          atlas::checked_add(cash, checked(atlas::checked_mul(settlement.rounded.amount, sign))));
    }
  };
  apply(prior, -1);
  if (replacement)
    apply(*replacement, 1);
  auto lineages = lineages_;
  auto heads = heads_;
  auto corrections = corrections_;
  auto &lineage = lineages.at(head->second.origin);
  lineage.active = replacement;
  lineage.corrections.push_back(correction);
  if (replacement)
    heads.emplace(replacement->execution_id,
                  Head{head->second.origin, *new_hash, replacement->group_version});
  Corrected record{correction, prior.execution_id, prior.group_version,
                   replacement ? std::optional(replacement->execution_id) : std::nullopt};
  record.child = prior.child_id;
  record.reason = static_cast<std::uint16_t>(reason);
  record.digest = digest;
  record.prior_hash = old_hash;
  record.replacement_hash = new_hash;
  corrections.push_back(record);
  if (revision_ == UINT64_MAX)
    throw std::runtime_error("ACCOUNTING_REVISION_OVERFLOW");
  positions_ = std::move(positions);
  cash_ = cash;
  lineages_ = std::move(lineages);
  heads_ = std::move(heads);
  corrections_ = std::move(corrections);
  retained_bytes_ += retained_cost;
  ++revision_;
  return true;
}
} // namespace marketlab
