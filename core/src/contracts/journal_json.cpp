// Typed canonical JSON admission for large material journal payloads. Schema IDs
// are closed in lab-v1.json; raw unknown financial content is never replay-ready.
#include <atlas/wire/codec.hpp>
namespace atlas::wire {
Result<bool, Error> validate_journal_json(std::uint16_t kind, std::span<const std::uint8_t> bytes) {
  constexpr std::array<std::string_view, 6> names = {"CompleteMarketEvent", "CoreCommand",
                                                     "ExecutionReport",     "PhysicalObservation",
                                                     "PlanningJob",         "PlanningResult"};
  if (kind == 0 || kind > names.size())
    return Result<bool, Error>::failure(Error::type);
  const std::string_view source(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  auto checked = validate_shared_json(names[kind - 1], source);
  if (!checked || checked.value() != source)
    return Result<bool, Error>::failure(Error::json);
  return true;
}
} // namespace atlas::wire

// JSON remains private to the cold aggregate boundary; public headers expose owned
// values and explicit errors without making the parser an application dependency.
#include <nlohmann/json.hpp>
namespace atlas::wire {
namespace {
// Match canonical cut fields without comparing numerical counters across epochs.
bool same_cut(const nlohmann::json &j, const ChannelCut &c) {
  return j.at("channel_id").get<std::uint32_t>() == c.channel_id &&
         j.at("channel_epoch").get<std::string>() == std::to_string(c.channel_epoch) &&
         j.at("packet_sequence").get<std::string>() == std::to_string(c.packet_sequence) &&
         j.at("message_ordinal").get<std::uint32_t>() == c.message_ordinal &&
         j.at("event_ordinal").get<std::string>() == std::to_string(c.event_ordinal);
}
// Decode a canonical typed aggregate only after its independently bounded reassembly.
Result<std::string, Error> aggregate(std::string_view name, std::span<const std::uint8_t> bytes) {
  std::string_view input(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  auto checked = validate_shared_json(name, input);
  if (!checked || checked.value() != input)
    return Result<std::string, Error>::failure(Error::json);
  return checked.value();
}
} // namespace
Result<std::string, Error> validate_market_snapshot(std::span<const std::uint8_t> bytes, Id run,
                                                    const ChannelCut &cut) {
  auto checked = aggregate("MarketSnapshot", bytes);
  if (!checked)
    return checked;
  try {
    auto j = nlohmann::json::parse(checked.value());
    if (j.at("run_id").get<std::string>() != id_hex(run) || !same_cut(j.at("cut"), cut))
      return Result<std::string, Error>::failure(Error::scope);
    return checked.value();
  } catch (const nlohmann::json::exception &) {
    return Result<std::string, Error>::failure(Error::json);
  }
}
Result<std::string, Error> validate_account_snapshot(std::span<const std::uint8_t> bytes, Id run,
                                                     const RecoveryCut &cut) {
  auto checked = aggregate("AccountRecovery", bytes);
  if (!checked)
    return checked;
  try {
    auto j = nlohmann::json::parse(checked.value());
    const auto &c = j.at("cut");
    if (j.at("run_id").get<std::string>() != id_hex(run) ||
        c.at("session_id").get<std::string>() != id_hex(cut.session_id) ||
        c.at("session_epoch").get<std::string>() != std::to_string(cut.session_epoch) ||
        c.at("applied_command_seq").get<std::string>() != std::to_string(cut.applied_command_seq) ||
        c.at("included_report_seq").get<std::string>() != std::to_string(cut.included_report_seq) ||
        c.at("account_revision").get<std::string>() != std::to_string(cut.account_revision))
      return Result<std::string, Error>::failure(Error::scope);
    if (!j.at("history_complete").get<bool>() &&
        j.at("missing_history_reason").get<std::string>().empty())
      return Result<std::string, Error>::failure(Error::integrity);
    std::string prior;
    for (const auto &child : j.at("children")) {
      auto id = child.at("state").at("child_id").get<std::string>();
      if (!prior.empty() && id <= prior)
        return Result<std::string, Error>::failure(Error::integrity);
      prior = id;
    }
    if (j.at("children").size() >
            parse_u64(j.at("accepted_child_capacity").get<std::string>()).value() ||
        j.at("executions").size() + j.at("corrections").size() >
            parse_u64(j.at("economic_identity_capacity").get<std::string>()).value())
      return Result<std::string, Error>::failure(Error::capacity);
    return checked.value();
  } catch (const nlohmann::json::exception &) {
    return Result<std::string, Error>::failure(Error::json);
  }
}
} // namespace atlas::wire
