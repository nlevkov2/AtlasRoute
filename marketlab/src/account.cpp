#include "marketlab/account.hpp"

#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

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

Json child_json(const wire::Id &run_id, const ClientOrder &o) {
  const bool filled =
      o.state.terminal_reason == static_cast<std::uint16_t>(wire::TerminalReasonCode::filled_value);
  Json state{
      {"child_id", atlas::id_hex(o.request.child_id)},
      // Placeholder: the schema needs a nonzero parent, but the wire never tells the exchange one.
      // Clients must use their own child-to-parent mapping and ignore this field.
      {"parent_id", atlas::id_hex(o.request.child_id)},
      {"instrument_id", atlas::id_hex(o.request.instrument_id)},
      {"endpoint_id", o.endpoint},
      {"session_id", atlas::id_hex(o.session)},
      {"session_epoch", "1"},
      {"quantity_domain", "CONTRACT"},
      {"original_quantity", std::to_string(o.state.original)},
      {"filled_quantity", std::to_string(o.state.filled)},
      {"leaves_quantity", "0"},
      {"maximum_still_fillable", "0"},
      {"lifecycle", "TERMINAL"},
      {"terminal_reason", filled ? "FILLED" : "IOC_REMAINDER_CANCELLED"},
      {"cancellation", "NONE"},
      {"execution_certainty", "KNOWN"},
      {"pending_request_ids", Json::array()},
      {"cumulative_fee", money(o.state.cumulative_fee.amount, o.state.cumulative_fee.currency_id)},
      {"reconciliation", o.fence ? "PRIVATE_RESOLVED_PUBLIC_PENDING" : "RECONCILED"}};
  if (o.fence)
    state["publication_fence"] = fence_json(*o.fence);
  return {{"accepted_semantic_hash", semantic_hash(run_id, o)}, {"state", std::move(state)}};
}
} // namespace

void FuturesAccount::post(const wire::EconomicGroup &group, wire::MoneyRecord fee_change) {
  if (fee_change.currency_id != currency_)
    throw std::logic_error("fee currency differs from the account currency");
  for (const auto &p : group.postings.value) {
    auto &position = positions_[p.instrument_id];
    position = checked(atlas::checked_add(position, p.position_change));
    if (position == 0)
      positions_.erase(p.instrument_id);
  }
  fees_ = checked(atlas::checked_add(fees_, fee_change.amount));
  cash_ = checked(atlas::checked_add(cash_, -fee_change.amount));
  executions_.push_back({group.execution_id, group.child_id, group.group_version});
  ++revision_;
}

std::string FuturesAccount::snapshot_json(const wire::Id &run_id, const wire::Hash &config_hash,
                                          const wire::RecoveryCut &cut) const {
  Json children = Json::array(), executions = Json::array(), positions = Json::array();
  // The contract orders children by canonical hex, which is the map's byte order.
  for (const auto &[child, o] : orders)
    children.push_back(child_json(run_id, o));
  for (const auto &e : executions_)
    executions.push_back({{"execution_id", atlas::id_hex(e.execution)},
                          {"child_id", atlas::id_hex(e.child)},
                          {"group_version", e.version}});
  for (const auto &[instrument, steps] : positions_)
    positions.push_back({{"instrument", atlas::id_hex(instrument)},
                         {"domain", "CONTRACT"},
                         {"steps", std::to_string(steps)}});
  return Json{{"format_version", 1},
              {"run_id", atlas::id_hex(run_id)},
              {"account_id", atlas::id_hex(id)},
              {"account_scope", "FUTURES"},
              {"config_hash", atlas::hash_hex({config_hash})},
              {"cut",
               {{"session_id", atlas::id_hex(cut.session_id)},
                {"session_epoch", std::to_string(cut.session_epoch)},
                {"applied_command_seq", std::to_string(cut.applied_command_seq)},
                {"included_report_seq", std::to_string(cut.included_report_seq)},
                {"account_revision", std::to_string(cut.account_revision)}}},
              {"children", std::move(children)},
              {"executions", std::move(executions)},
              {"corrections", Json::array()},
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
