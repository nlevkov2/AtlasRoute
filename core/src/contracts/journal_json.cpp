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
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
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

// Trusted validation of the versioned native recovery aggregate.
//
// Purpose and responsibilities
//   Implement `validate_native_market_snapshot` and the schema-identity accessor. The
//   closed schema is compiled in, so a user-supplied replacement with the same `$id`
//   cannot relax any constraint. Beyond shape this function enforces the scope,
//   baseline and depth semantics that make a zero report sequence a baseline rather
//   than an applied counter.
//
// Ownership and assumptions
//   * The expected cut and the admitted source context come from immutable connection
//     and admission facts, never from the aggregate's own fields.
//   * Nothing here installs a snapshot. A validated aggregate is an owned canonical
//     string; applying it is the recovery coordinator's separate transaction.
namespace atlas::wire {
namespace {
// The compiled aggregate schema bytes this binary trusts.
const std::string &native_snapshot_schema() {
  static const std::string value =
// The generated schema copies live beside the cold configuration loader.
#include "../native_snapshot_v2_schema.inc"
      ;
  return value;
}
// Parse a canonical decimal u32 string, refusing anything outside the exact domain.
//
// The schema's pattern already rejects a plus sign, a leading zero and a negative, so
// this adds only the numeric range that JSON Schema cannot express for a string.
std::optional<std::uint32_t> parse_u32_string(const nlohmann::json &value) {
  if (!value.is_string())
    return std::nullopt;
  auto parsed = parse_u64(value.get<std::string>());
  if (!parsed || parsed.value() > UINT32_MAX)
    return std::nullopt;
  return static_cast<std::uint32_t>(parsed.value());
}
// Compare one hash field against an admitted context hash.
bool same_hash(const nlohmann::json &document, const char *field, const Hash &expected) {
  const auto found = document.find(field);
  return found != document.end() && found->is_string() &&
         found->get<std::string>() == hash_hex(ContentHash{expected});
}
} // namespace

// Return the exact SHA-256 of the trusted aggregate schema bytes.
std::string native_market_snapshot_schema_sha256() {
  // The released artifact carries a trailing newline, which is part of its identity.
  return hash_hex(sha256(native_snapshot_schema() + "\n"));
}

// Validate the versioned native recovery aggregate; see the header contract.
Result<std::string, Error> validate_native_market_snapshot(std::span<const std::uint8_t> bytes,
                                                           const NativeSnapshotContext &context,
                                                           const ChannelCut &cut) {
  const std::string_view input(reinterpret_cast<const char *>(bytes.data()), bytes.size());
  // Canonical JSON validation remains required, including duplicate-key, depth and
  // unknown-field rejection, which `validate_shared_json` performs for the supplied
  // trusted rules.
  auto checked = validate_shared_json("native:NativeMarketSnapshot", input);
  if (!checked || checked.value() != input)
    return Result<std::string, Error>::failure(Error::json);
  try {
    const auto document = nlohmann::json::parse(checked.value());
    // Identity and admitted source context first: a wrong-run or wrong-bundle aggregate
    // must never reach the semantic checks.
    if (document.at("run_id").get<std::string>() != id_hex(context.run_id) ||
        !same_hash(document, "config_hash", context.config_hash) ||
        !same_hash(document, "catalog_hash", context.catalog_hash) ||
        !same_hash(document, "run_manifest_sha256", context.run_manifest_sha256) ||
        !same_hash(document, "shared_bundle_root", context.shared_bundle_root) ||
        !same_hash(document, "native_layout_sha256", context.native_layout_sha256))
      return Result<std::string, Error>::failure(Error::scope);
    if (!same_cut(document.at("cut"), cut))
      return Result<std::string, Error>::failure(Error::scope);
    // The cut's message ordinal must be strictly inside the cut packet's message count.
    const auto message_count = document.at("cut_packet_message_count").get<std::uint32_t>();
    if (message_count == 0 || message_count <= cut.message_ordinal)
      return Result<std::string, Error>::failure(Error::integrity);

    // Exactly one baseline per instrument of the full recovery scope, sorted by
    // serialized InstrumentId, with no repeat.
    std::map<std::string, std::uint32_t> baselines;
    std::string previous;
    for (const auto &row : document.at("native_report_baselines")) {
      const auto instrument = row.at("instrument_id").get<std::string>();
      const auto sequence = parse_u32_string(row.at("last_report_sequence"));
      if (!sequence)
        return Result<std::string, Error>::failure(Error::domain);
      if (!previous.empty() && instrument <= previous)
        return Result<std::string, Error>::failure(Error::integrity);
      previous = instrument;
      if (!baselines.emplace(instrument, sequence.value()).second)
        return Result<std::string, Error>::failure(Error::integrity);
    }
    // Definitions and states cover exactly the same ordered instrument scope. A zero
    // baseline does not remove an instrument's definition or status.
    const auto scope_matches = [&](const char *array, const char *key) {
      std::string prior;
      std::size_t seen = 0;
      for (const auto &row : document.at(array)) {
        const auto *holder = &row;
        if (std::string(array) == "definitions")
          holder = &row.at("instrument");
        const auto instrument = holder->at(key).get<std::string>();
        if (!prior.empty() && instrument <= prior)
          return false;
        prior = instrument;
        if (!baselines.contains(instrument))
          return false;
        ++seen;
      }
      return seen == baselines.size();
    };
    if (!scope_matches("definitions", "id") || !scope_matches("states", "instrument_id"))
      return Result<std::string, Error>::failure(Error::scope);

    // Depth rows: every row's instrument must have a positive baseline equal to its own
    // sequence, prices unique per instrument and side, and at most ten levels per side.
    for (const char *array : {"direct_depth", "implied_depth"}) {
      std::map<std::pair<std::string, std::string>, std::set<std::int64_t>> prices;
      for (const auto &row : document.at(array)) {
        const auto instrument = row.at("instrument_id").get<std::string>();
        const auto baseline = baselines.find(instrument);
        if (baseline == baselines.end())
          return Result<std::string, Error>::failure(Error::scope);
        // A zero baseline requires empty depth for that instrument: a never-updated
        // instrument cannot carry a level.
        if (baseline->second == 0)
          return Result<std::string, Error>::failure(Error::integrity);
        auto sequence = parse_u64(row.at("instrument_sequence").get<std::string>());
        if (!sequence || sequence.value() != baseline->second)
          return Result<std::string, Error>::failure(Error::integrity);
        auto price = parse_u64(row.at("price").get<std::string>().front() == '-'
                                   ? row.at("price").get<std::string>().substr(1)
                                   : row.at("price").get<std::string>());
        if (!price)
          return Result<std::string, Error>::failure(Error::domain);
        const std::int64_t signed_price = row.at("price").get<std::string>().front() == '-'
                                              ? -static_cast<std::int64_t>(price.value())
                                              : static_cast<std::int64_t>(price.value());
        auto &side = prices[{instrument, row.at("side").get<std::string>()}];
        if (!side.insert(signed_price).second || side.size() > 10)
          return Result<std::string, Error>::failure(Error::integrity);
        // Native quantity must be positive: a zero-size level is not retained depth.
        auto quantity = parse_u64(row.at("quantity").get<std::string>());
        if (!quantity || quantity.value() == 0)
          return Result<std::string, Error>::failure(Error::domain);
      }
    }
    return checked.value();
  } catch (const nlohmann::json::exception &) {
    return Result<std::string, Error>::failure(Error::json);
  }
}
} // namespace atlas::wire
