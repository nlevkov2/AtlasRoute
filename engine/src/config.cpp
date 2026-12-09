// Engine configuration loader: closed JSON objects, explicit fields, paths resolved
// against the configuration file's directory. See config.hpp for the contract.
// Ownership: engine host workstream. Cold supervisor thread only.
#include <atlas/engine/config.hpp>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>

namespace atlas::engine {
namespace {
using json = nlohmann::json;

// Collecting parser: the first refusal wins and is returned with its exact path.
struct Reader {
  std::optional<ConfigError> error;

  // Record a refusal unless an earlier one is already recorded.
  void fail(const std::string &path, const std::string &detail) {
    if (!error)
      error = ConfigError{path, detail};
  }
  // Refuse any key of `object` outside `allowed` (closed objects).
  void closed(const json &object, const std::string &path, std::set<std::string> allowed) {
    if (!object.is_object()) {
      fail(path, "expected an object");
      return;
    }
    for (const auto &[key, value] : object.items())
      if (!allowed.contains(key))
        fail(path + "/" + key, "unknown field");
  }
  // Required string member.
  std::string text(const json &object, const std::string &path, const char *key) {
    if (!object.contains(key) || !object.at(key).is_string()) {
      fail(path + "/" + key, "required string");
      return {};
    }
    return object.at(key).get<std::string>();
  }
  // Required 32-character lowercase hex identity.
  std::string id(const json &object, const std::string &path, const char *key) {
    auto value = text(object, path, key);
    if (!error &&
        (value.size() != 32 || value.find_first_not_of("0123456789abcdef") != std::string::npos))
      fail(path + "/" + key, "expected 32 lowercase hex characters");
    return value;
  }
  // Required unsigned integer within [minimum, maximum].
  std::uint64_t number(const json &object, const std::string &path, const char *key,
                       std::uint64_t minimum, std::uint64_t maximum) {
    if (!object.contains(key) || !object.at(key).is_number_unsigned()) {
      fail(path + "/" + key, "required unsigned integer");
      return 0;
    }
    const auto value = object.at(key).get<std::uint64_t>();
    if (value < minimum || value > maximum)
      fail(path + "/" + key, "out of range");
    return value;
  }
  // Optional unsigned integer with an explicit default when absent.
  std::uint64_t number_or(const json &object, const std::string &path, const char *key,
                          std::uint64_t fallback, std::uint64_t minimum, std::uint64_t maximum) {
    if (!object.contains(key))
      return fallback;
    return number(object, path, key, minimum, maximum);
  }
};

// Resolve a configured path against the configuration file's directory.
std::filesystem::path resolve(const std::filesystem::path &base, const std::string &value) {
  std::filesystem::path path(value);
  return path.is_absolute() ? path : base / path;
}
} // namespace

// Parse and validate one configuration document.
Result<EngineConfig, ConfigError> parse_engine_config(std::string_view bytes,
                                                      const std::filesystem::path &base) {
  using Failure = Result<EngineConfig, ConfigError>;
  json document;
  try {
    document = json::parse(bytes);
  } catch (const json::exception &e) {
    return Failure::failure({"", std::string("JSON_PARSE: ") + e.what()});
  }
  Reader r;
  r.closed(document, "",
           {"schema", "shared_bundle", "receiver_binding", "engine", "segments", "tickers",
            "planner", "lanes", "schedule"});
  if (r.error)
    return Failure::failure(*r.error);
  if (r.text(document, "", "schema") != kEngineConfigSchema)
    r.fail("/schema", "unsupported schema");
  EngineConfig config;
  config.shared_bundle = resolve(base, r.text(document, "", "shared_bundle"));
  config.receiver_binding = resolve(base, r.text(document, "", "receiver_binding"));

  const auto &engine = document.contains("engine") ? document.at("engine") : json();
  r.closed(engine, "/engine",
           {"host_id", "boot_id", "gateway_client_id", "api_client_id", "core_id_prefix",
            "gateway_id_prefix", "command_id_prefix", "decision_retention"});
  if (!r.error) {
    config.host_id = r.id(engine, "/engine", "host_id");
    config.boot_id = r.id(engine, "/engine", "boot_id");
    config.gateway_client_id = r.id(engine, "/engine", "gateway_client_id");
    config.api_client_id = r.id(engine, "/engine", "api_client_id");
    // Generated identities carry the prefix in their high bytes; zero is never valid.
    config.core_id_prefix = r.number(engine, "/engine", "core_id_prefix", 1, 0xFFFFFFFF);
    config.gateway_id_prefix = r.number(engine, "/engine", "gateway_id_prefix", 1, 0xFFFFFFFF);
    config.command_id_prefix = r.number(engine, "/engine", "command_id_prefix", 1, 0xFFFFFFFF);
    config.decision_retention = static_cast<std::uint32_t>(
        r.number_or(engine, "/engine", "decision_retention", 4096, 0, 1u << 20));
    if (!r.error && (config.core_id_prefix == config.gateway_id_prefix ||
                     config.core_id_prefix == config.command_id_prefix ||
                     config.gateway_id_prefix == config.command_id_prefix))
      r.fail("/engine", "generated-ID prefixes must be pairwise distinct");
  }

  if (!document.contains("segments") || !document.at("segments").is_array() ||
      document.at("segments").empty() || document.at("segments").size() > 4)
    r.fail("/segments", "one to four segment sessions required");
  else {
    std::set<std::uint32_t> endpoints;
    for (std::size_t i = 0; i < document.at("segments").size() && !r.error; ++i) {
      const auto path = "/segments/" + std::to_string(i);
      const auto &row = document.at("segments").at(i);
      r.closed(row, path, {"endpoint", "session_id", "expected_account", "credential_reference"});
      SegmentConfig segment;
      // Endpoint 5 (broker) is excluded from the order gateway client.
      segment.endpoint = static_cast<std::uint32_t>(r.number(row, path, "endpoint", 1, 4));
      segment.session_id = r.id(row, path, "session_id");
      segment.expected_account = r.id(row, path, "expected_account");
      segment.credential_reference = r.text(row, path, "credential_reference");
      if (!r.error && !endpoints.insert(segment.endpoint).second)
        r.fail(path + "/endpoint", "duplicate endpoint");
      config.segments.push_back(std::move(segment));
    }
  }

  if (document.contains("tickers")) {
    if (!document.at("tickers").is_array())
      r.fail("/tickers", "expected an array");
    else
      for (std::size_t i = 0; i < document.at("tickers").size() && !r.error; ++i) {
        const auto path = "/tickers/" + std::to_string(i);
        const auto &row = document.at("tickers").at(i);
        r.closed(row, path,
                 {"owner_channel", "layout_channel", "instruments", "owners", "selection",
                  "matching_depth", "settings_revision", "conflict_prefix"});
        TickerConfig ticker;
        ticker.settings_revision = r.number_or(row, path, "settings_revision", 1, 1, UINT32_MAX);
        ticker.conflict_prefix = r.number(row, path, "conflict_prefix", 1, 0xFFFFFFFF);
        if (row.contains("selection")) {
          static const std::set<std::string> kSelections{"basic_cl", "deep_cl", "equity_direct",
                                                         "demo"};
          if (!row.at("selection").is_string() ||
              !kSelections.contains(row.at("selection").get<std::string>()))
            r.fail(path + "/selection", "supported: basic_cl, deep_cl, equity_direct, demo");
          else
            ticker.selection = row.at("selection").get<std::string>();
        }
        if (row.contains("matching_depth"))
          ticker.matching_depth =
              static_cast<unsigned>(r.number(row, path, "matching_depth", 1, 2));
        // One owner binding: the single-owner form (fields on the ticker itself) or the
        // `owners` array, never both.
        const auto owner = [&](const json &binding, const std::string &where) {
          TickerOwnerConfig out;
          out.owner_channel =
              static_cast<std::uint32_t>(r.number(binding, where, "owner_channel", 1, 0xFFFFFFFF));
          out.layout_channel = static_cast<std::uint32_t>(
              r.number_or(binding, where, "layout_channel", 0, 0, 0xFFFFFFFF));
          if (binding.contains("instruments")) {
            if (!binding.at("instruments").is_array())
              r.fail(where + "/instruments", "expected an array of ids");
            else
              for (const auto &value : binding.at("instruments"))
                if (!value.is_string() || value.get<std::string>().size() != 32)
                  r.fail(where + "/instruments", "expected 32-character instrument ids");
                else
                  out.instruments.push_back(value.get<std::string>());
          }
          return out;
        };
        if (row.contains("owners")) {
          if (row.contains("owner_channel") || row.contains("layout_channel") ||
              row.contains("instruments"))
            r.fail(path, "owner fields and `owners` are mutually exclusive");
          else if (!row.at("owners").is_array() || row.at("owners").empty())
            r.fail(path + "/owners", "expected a non-empty array");
          else
            for (std::size_t k = 0; k < row.at("owners").size() && !r.error; ++k) {
              const auto where = path + "/owners/" + std::to_string(k);
              r.closed(row.at("owners").at(k), where,
                       {"owner_channel", "layout_channel", "instruments"});
              if (!r.error)
                ticker.owners.push_back(owner(row.at("owners").at(k), where));
            }
        } else
          ticker.owners.push_back(owner(row, path));
        std::set<std::uint32_t> channels;
        for (const auto &binding : ticker.owners)
          if (!channels.insert(binding.owner_channel).second)
            r.fail(path, "duplicate owner channel " + std::to_string(binding.owner_channel));
        config.tickers.push_back(std::move(ticker));
      }
  }

  if (document.contains("schedule")) {
    const auto &schedule = document.at("schedule");
    r.closed(schedule, "/schedule", {"twap_bins", "volume_profiles", "vwap_profile"});
    if (!r.error) {
      config.schedule.twap_bins =
          static_cast<std::uint32_t>(r.number_or(schedule, "/schedule", "twap_bins", 60, 1, 60));
      if (schedule.contains("volume_profiles")) {
        if (!schedule.at("volume_profiles").is_object())
          r.fail("/schedule/volume_profiles", "expected an object of weight arrays");
        else
          for (const auto &[name, weights] : schedule.at("volume_profiles").items()) {
            const auto where = "/schedule/volume_profiles/" + name;
            if (!weights.is_array() || weights.empty() || weights.size() > 60) {
              r.fail(where, "expected 1..60 weights");
              continue;
            }
            std::vector<std::uint64_t> bins;
            for (const auto &weight : weights)
              if (!weight.is_number_unsigned() || weight.get<std::uint64_t>() == 0 ||
                  weight.get<std::uint64_t>() > 1'000'000'000)
                r.fail(where, "weights are positive integers up to 1e9");
              else
                bins.push_back(weight.get<std::uint64_t>());
            config.schedule.volume_profiles[name] = std::move(bins);
          }
      }
      if (schedule.contains("vwap_profile")) {
        // It may name a catalog volume profile, so existence is checked at startup
        // (resolve_schedule) against the configured and the catalog profiles.
        if (!schedule.at("vwap_profile").is_string() ||
            schedule.at("vwap_profile").get<std::string>().empty())
          r.fail("/schedule/vwap_profile", "expected a profile name");
        else
          config.schedule.vwap_profile = schedule.at("vwap_profile").get<std::string>();
      }
    }
  }
  if (document.contains("planner")) {
    if (!document.at("planner").is_string() ||
        (document.at("planner").get<std::string>() != "direct" &&
         document.at("planner").get<std::string>() != "denomination"))
      r.fail("/planner", "supported planners: direct, denomination");
    else
      config.planner = document.at("planner").get<std::string>();
  }
  if (document.contains("lanes")) {
    const auto &lanes = document.at("lanes");
    r.closed(lanes, "/lanes", {"command", "job", "result", "market_batch"});
    if (!r.error) {
      config.command_lane =
          static_cast<std::uint32_t>(r.number_or(lanes, "/lanes", "command", 256, 1, 65536));
      config.job_lane =
          static_cast<std::uint32_t>(r.number_or(lanes, "/lanes", "job", 16, 1, 4096));
      config.result_lane =
          static_cast<std::uint32_t>(r.number_or(lanes, "/lanes", "result", 64, 1, 4096));
      config.market_batch =
          static_cast<std::uint32_t>(r.number_or(lanes, "/lanes", "market_batch", 64, 1, 4096));
    }
  }
  if (r.error)
    return Failure::failure(*r.error);
  return config;
}

// Read a bounded configuration file and parse it relative to its own directory.
Result<EngineConfig, ConfigError> load_engine_config(const std::filesystem::path &path) {
  using Failure = Result<EngineConfig, ConfigError>;
  std::ifstream file(path, std::ios::binary);
  if (!file)
    return Failure::failure({"", "CONFIG_UNREADABLE: " + path.string()});
  std::ostringstream bytes;
  bytes << file.rdbuf();
  const auto text = bytes.str();
  if (text.size() > (1u << 20))
    return Failure::failure({"", "CONFIG_TOO_LARGE"});
  return parse_engine_config(text, std::filesystem::absolute(path).parent_path());
}

} // namespace atlas::engine
