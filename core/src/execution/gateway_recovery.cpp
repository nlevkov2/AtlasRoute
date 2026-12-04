// Engine-owned join of complete gateway v2 native recovery to frozen parent maps.
// No gateway ParentId/progress is accepted. Exact original/active economic group
// hashes, retained correction chains and recorded settlement/fee balances are
// validated before the existing atomic checkpoint installer can publish state.
// A malformed or incomplete recovery fences trading without inventing history.
#include <algorithm>
#include <atlas/execution/correction_accounting.hpp>
#include <nlohmann/json.hpp>
#include <stdexcept>

namespace atlas::execution {
namespace {
using Json = nlohmann::json;
// Propagate stable recovery validation paths without publishing a partial join.
void require(bool condition, const char *code) {
  if (!condition)
    throw std::runtime_error(code);
}
// Convert canonical opaque JSON identities into the existing typed domain.
template <class T> T identity(const Json &value) {
  auto parsed = T::parse(value.get<std::string>());
  require(bool(parsed), "RECOVERY_IDENTITY");
  return parsed.value();
}
// Decode exact rationals with checked canonical financial types.
Rational rational(const Json &value) {
  auto parsed = Rational::make(std::stoll(value.at("n").get<std::string>()),
                               std::stoll(value.at("d").get<std::string>()));
  require(bool(parsed), "RECOVERY_RATIONAL");
  return parsed.value();
}
// Read the unchanged wire Money units; execution cash is never derived from prices.
wire::MoneyRecord money(const Json &value) {
  auto amount = parse_decimal(value.at("amount").get<std::string>(), 8);
  require(bool(amount), "RECOVERY_MONEY");
  return {value.at("currency").get<std::uint32_t>(), amount.value()};
}
// Read a mandatory exact-byte hash without permitting an all-zero placeholder.
wire::Hash content_hash(const Json &value) {
  const auto parsed = parse_hash(value.get<std::string>());
  require(bool(parsed), "RECOVERY_HASH");
  return parsed.value().bytes;
}
// Recover one unchanged ChannelCut from its existing JSON identity fields.
wire::ChannelCut cut(const Json &value) {
  return {value.at("channel_id"), std::stoull(value.at("channel_epoch").get<std::string>()),
          std::stoull(value.at("packet_sequence").get<std::string>()), value.at("message_ordinal"),
          std::stoull(value.at("event_ordinal").get<std::string>())};
}
// Reconstruct the exact unchanged EconomicGroup wire body before verifying its hash.
wire::EconomicGroup group(const Json &value) {
  wire::EconomicGroup result;
  result.execution_id = identity<ExecutionId>(value.at("execution_id")).bytes();
  result.child_id = identity<ChildId>(value.at("child_id")).bytes();
  result.instrument_id = identity<InstrumentId>(value.at("instrument_id")).bytes();
  result.group_version = value.at("group_version");
  result.target_quantity = std::stoull(value.at("target_quantity").get<std::string>());
  result.target_price = rational(value.at("target_price"));
  result.cumulative_target_quantity =
      std::stoull(value.at("cumulative_target_quantity").get<std::string>());
  result.target_leaves = std::stoull(value.at("target_leaves").get<std::string>());
  for (const auto &row : value.at("posting_legs"))
    result.postings.value.push_back({identity<InstrumentId>(row.at("instrument_id")).bytes(),
                                     std::stoll(row.at("signed_position_steps").get<std::string>()),
                                     rational(row.at("allocated_price")),
                                     row.at("allocation_policy_id")});
  for (const auto &row : value.at("settlements"))
    result.settlements.value.push_back({row.at("currency_id"), rational(row.at("exact")),
                                        money(row.at("rounded")), rational(row.at("residual"))});
  for (const auto &row : value.at("cumulative_fees"))
    result.cumulative_fees.value.push_back(money(row));
  for (const auto &row : value.at("allocation_views"))
    result.views.value.push_back({row.at("group_ordinal"),
                                  identity<InstrumentId>(row.at("instrument_id")).bytes(),
                                  std::stoll(row.at("signed_quantity").get<std::string>()),
                                  rational(row.at("price")), row.at("policy_id"),
                                  static_cast<std::uint8_t>(row.at("role") == "SUMMARY" ? 1
                                                            : row.at("role") == "LEG"   ? 2
                                                                                        : 3)});
  if (value.contains("publication_fence")) {
    wire::Fence fence;
    fence.fence_id = identity<CommandId>(value.at("publication_fence").at("fence_id")).bytes();
    for (const auto &row : value.at("publication_fence").at("watermarks"))
      fence.watermarks.value.push_back(cut(row));
    result.public_fence = fence;
  }
  return result;
}
// Match the engine reducer's report-independent association identity exactly.
wire::Hash association_hash(RunId run, c::AccountScope scope, wire::Correction association) {
  association.report_id = association.correction_id;
  const auto encoded = wire::encode(wire::GatewayFrame{run.bytes(), 1, 1, 1, association});
  require(bool(encoded), "CORRECTION_IDENTITY");
  std::string text = scope == c::AccountScope::futures ? "FUTURES" : "BROKER";
  text.append(reinterpret_cast<const char *>(encoded.value().data()), encoded.value().size());
  return sha256(text).bytes;
}
} // namespace
// Recover native history atomically and derive all engine progress from frozen mappings.
c::Check CorrectionAccounting::restore_gateway(std::string_view bytes) {
  try {
    require(bytes.size() <= bytes_, "ACCOUNTING_RETENTION_EXHAUSTED");
    const auto checked = validate_shared_json("v2:AccountRecovery", bytes);
    if (!checked) {
      state_.recovery_required = true;
      return c::Check::failure(checked.error());
    }
    const auto document = Json::parse(checked.value());
    require(document.at("history_complete") == true && document.at("pending_corrections").empty(),
            "RECOVERY_HISTORY_MISSING");
    require(identity<RunId>(document.at("run_id")) == state_.run &&
                content_hash(document.at("config_hash")) == state_.configuration.bytes &&
                document.at("account_scope") ==
                    (state_.scope == c::AccountScope::futures ? "FUTURES" : "BROKER"),
            "RECOVERY_IDENTITY_OR_POLICY");
    auto joined = state_;
    joined.executions.clear();
    joined.retained_group_hashes.clear();
    joined.applied.clear();
    joined.pending.clear();
    joined.replacements.clear();
    joined.fragments.clear();
    joined.recovery_required = false;
    require(document.at("children").size() == joined.children.size(), "CHILD_PARENT_MAPPING");
    for (const auto &row : document.at("children")) {
      const auto child = identity<ChildId>(row.at("child_id"));
      require(joined.children.contains(child), "CHILD_PARENT_MAPPING");
      auto &mapping = joined.children.at(child);
      require(identity<InstrumentId>(row.at("instrument_id")) == mapping.instrument &&
                  row.at("quantity_domain") ==
                      (mapping.domain == QuantityDomain::contract ? "CONTRACT" : "SHARE_STEP"),
              "CHILD_PARENT_MAPPING");
      require(content_hash(row.at("accepted_semantic_hash")) == mapping.accepted_semantics.bytes,
              "CHILD_PARENT_MAPPING");
      auto &native = mapping.native_state;
      require(!native.terminal_reason || row.at("lifecycle") == "TERMINAL", "RECOVERY_CHILD_STATE");
      require(std::stoull(row.at("historical_filled_quantity").get<std::string>()) >= native.filled,
              "RECOVERY_CHILD_STATE");
      require(native.original == std::stoull(row.at("original_quantity").get<std::string>()),
              "CHILD_PARENT_MAPPING");
      native.filled = std::stoull(row.at("historical_filled_quantity").get<std::string>());
      native.leaves = std::stoull(row.at("leaves_quantity").get<std::string>());
      native.lifecycle = static_cast<std::uint8_t>(row.at("lifecycle") == "TERMINAL"  ? 3
                                                   : row.at("lifecycle") == "WORKING" ? 2
                                                                                      : 1);
      if (row.contains("terminal_reason")) {
        const std::vector<std::string> reasons = {
            "FILLED",   "IOC_REMAINDER_CANCELLED", "USER_CANCELLED",   "DAY_EXPIRED",
            "REJECTED", "SESSION_RESET",           "INSTRUMENT_CLOSED"};
        const auto at =
            std::find(reasons.begin(), reasons.end(), row.at("terminal_reason").get<std::string>());
        require(at != reasons.end(), "RECOVERY_CHILD_STATE");
        native.terminal_reason = static_cast<std::uint16_t>(std::distance(reasons.begin(), at) + 1);
      } else
        native.terminal_reason.reset();
      const std::vector<std::string> cancellations = {"NONE", "REQUESTED", "PENDING", "CONFIRMED",
                                                      "REJECTED"};
      const auto at = std::find(cancellations.begin(), cancellations.end(),
                                row.at("cancellation").get<std::string>());
      require(at != cancellations.end(), "RECOVERY_CHILD_STATE");
      native.cancel_state = static_cast<std::uint8_t>(std::distance(cancellations.begin(), at) + 1);
      native.cumulative_fee = money(row.at("cumulative_fee"));
      mapping.historical_quantity =
          std::stoull(row.at("historical_filled_quantity").get<std::string>());
      mapping.economic_quantity =
          std::stoull(row.at("economic_filled_quantity").get<std::string>());
    }
    std::map<CommandId, Json> corrections;
    for (const auto &row : document.at("corrections"))
      require(corrections.emplace(identity<CommandId>(row.at("correction_id")), row).second,
              "CORRECTION_IDENTITY_CONFLICT");
    for (const auto &row : document.at("executions")) {
      auto original = group(row.at("original_group").at("group"));
      auto original_hash = content_hash(row.at("original_group").at("content_sha256"));
      const auto origin = identity<ExecutionId>(row.at("origin_execution_id"));
      require(origin.bytes() == original.execution_id, "RECOVERY_HISTORY_MISSING");
      AccountingEntry entry{original, original_hash, {}, {}, 0, {}};
      if (row.contains("active_group")) {
        entry.active = group(row.at("active_group").at("group"));
        entry.active_hash = content_hash(row.at("active_group").at("content_sha256"));
      }
      auto head = original.execution_id;
      auto head_hash = original_hash;
      auto version = original.group_version;
      joined.retained_group_hashes.emplace(origin, original_hash);
      for (const auto &correction_value : row.at("applied_correction_ids")) {
        const auto key = identity<CommandId>(correction_value);
        require(corrections.contains(key), "RECOVERY_HISTORY_MISSING");
        const auto &record = corrections.at(key);
        wire::Correction association;
        association.report_id = association.correction_id = key.bytes();
        association.child_id = identity<ChildId>(record.at("child_id")).bytes();
        association.prior_execution_id =
            identity<ExecutionId>(record.at("prior_execution_id")).bytes();
        association.prior_group_version = record.at("prior_group_version");
        association.reason =
            static_cast<std::uint16_t>(record.at("reason") == "TRADE_BUST" ? 1 : 2);
        std::optional<wire::Hash> replacement_hash;
        if (record.contains("replacement_execution_id")) {
          association.replacement_execution =
              identity<ExecutionId>(record.at("replacement_execution_id")).bytes();
          replacement_hash = content_hash(record.at("replacement_group_sha256"));
        }
        require(association.child_id == original.child_id &&
                    association.prior_execution_id == head &&
                    association.prior_group_version == version &&
                    content_hash(record.at("prior_group_sha256")) == head_hash,
                "RECOVERY_HISTORY_MISSING");
        const auto text =
            std::string("ATLAS_CORRECTION_V2|") + id_hex(association.child_id) + "|" +
            id_hex(head) + "|" + std::to_string(version) + "|" +
            (association.replacement_execution ? id_hex(*association.replacement_execution) : "-") +
            "|" + std::to_string(association.reason) + "|" + hash_hex({head_hash}) + "|" +
            (replacement_hash ? hash_hex({*replacement_hash}) : "-");
        require(sha256(text).bytes == content_hash(record.at("semantic_sha256")),
                "CORRECTION_IDENTITY_CONFLICT");
        require(joined.applied
                    .emplace(key, AppliedCorrection{association,
                                                    association_hash(joined.run, joined.scope,
                                                                     association),
                                                    head_hash, replacement_hash})
                    .second,
                "CORRECTION_IDENTITY_CONFLICT");
        entry.corrections.push_back(key.bytes());
        if (association.replacement_execution) {
          head = *association.replacement_execution;
          head_hash = *replacement_hash;
          joined.retained_group_hashes.emplace(ExecutionId::parse(id_hex(head)).value(), head_hash);
        } else
          head = {};
        // Gateway price corrections preserve the existing group-version convention.
        version = 1;
      }
      require(
          (entry.active && entry.active->execution_id == head && *entry.active_hash == head_hash) ||
              (!entry.active && head == wire::Id{}),
          "RECOVERY_HISTORY_MISSING");
      require(joined.executions.emplace(origin, std::move(entry)).second,
              "RECOVERY_HISTORY_MISSING");
    }
    require(joined.applied.size() == corrections.size(), "RECOVERY_HISTORY_MISSING");
    // Original cumulative fees are historical; compute each incremental debit in
    // child fill order, never from corrected prices or active-head notional.
    for (const auto &[child, mapping] : joined.children) {
      (void)mapping;
      std::vector<AccountingEntry *> entries;
      for (auto &[id, entry] : joined.executions) {
        (void)id;
        if (entry.original.child_id == child.bytes())
          entries.push_back(&entry);
      }
      std::sort(entries.begin(), entries.end(), [](const auto *a, const auto *b) {
        return a->original.cumulative_target_quantity < b->original.cumulative_target_quantity;
      });
      std::int64_t previous = 0;
      for (auto *entry : entries) {
        std::int64_t total = 0;
        for (const auto &fee : entry->original.cumulative_fees.value) {
          auto sum = checked_add(total, fee.amount);
          require(bool(sum), "OVERFLOW");
          total = sum.value();
        }
        require(total >= previous, "FEE_POLICY_MISMATCH");
        entry->charged_fee = total - previous;
        previous = total;
      }
    }
    require(bool(rebuild_recovery(joined)), "RECOVERY_LEDGER_MISMATCH");
    for (const auto &row : document.at("children")) {
      const auto &mapping = joined.children.at(identity<ChildId>(row.at("child_id")));
      require(mapping.historical_quantity ==
                      std::stoull(row.at("historical_filled_quantity").get<std::string>()) &&
                  mapping.economic_quantity ==
                      std::stoull(row.at("economic_filled_quantity").get<std::string>()),
              "RECOVERY_PROGRESS_MISMATCH");
    }
    require(document.at("balances").size() == 1 &&
                money(document.at("balances")[0]).amount == joined.cash.coefficient &&
                money(document.at("balances")[0]).currency_id == joined.cash.unit.value() &&
                document.at("cumulative_fees").size() == 1 &&
                money(document.at("cumulative_fees")[0]).amount == joined.fees.coefficient &&
                money(document.at("cumulative_fees")[0]).currency_id == joined.fees.unit.value(),
            "RECOVERY_LEDGER_MISMATCH");
    std::map<InstrumentId, std::int64_t> positions;
    for (const auto &row : document.at("positions"))
      positions.emplace(identity<InstrumentId>(row.at("instrument")),
                        std::stoll(row.at("steps").get<std::string>()));
    require(positions == joined.positions, "RECOVERY_LEDGER_MISMATCH");
    joined.revision = std::stoull(document.at("accounting_revision").get<std::string>());
    for (auto &[parent, state] : joined.parents)
      if (!joined.applied.empty()) {
        (void)state;
        require(joined.work_generation != UINT64_MAX, "OVERFLOW");
        fence(joined, parent, c::CorrectionState::reconciling);
      }
    return restore(joined);
  } catch (const std::exception &) {
    state_.recovery_required = true;
    return c::Check::failure({"RECOVERY_HISTORY_MISSING", "/account_recovery",
                              "invalid, incomplete or mismatched gateway recovery"});
  }
}
} // namespace atlas::execution
