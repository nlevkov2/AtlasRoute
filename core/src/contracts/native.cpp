// Pure native stream resolution and role-aware readiness for atlas-contracts/2.
// All three delivery feeds receive distinct existing ChannelIds before any packet
// identity can be created. Endpoint/session records are copied, never borrowed.
// This boundary validates metadata only; callers retain responsibility for exact
// artifact/source audits and evidence authorizing their own TESTED capability.
#include <algorithm>
#include <atlas/contracts/native.hpp>
#include <set>
#include <tuple>

namespace atlas::contracts {
namespace {
struct Invalid {
  ValidationError error;
};
// Fail atomically with a stable code and configuration path.
void require(bool condition, const char *code, const std::string &path) {
  if (!condition)
    throw Invalid{{code, path, "invalid native stream contract"}};
}
} // namespace

// Return the exact serialized spelling of a recovery mode.
const char *native_recovery_mode_name(NativeRecoveryMode mode) noexcept {
  switch (mode) {
  case NativeRecoveryMode::lab_alrc_native_cut_v1:
    return "LAB_ALRC_NATIVE_CUT_V1";
  case NativeRecoveryMode::lab_alrc_native_cut_v2:
    return "LAB_ALRC_NATIVE_CUT_V2";
  }
  return "LAB_ALRC_NATIVE_CUT_UNKNOWN";
}

// Build one globally unique delivery registry including the unchanged LAB feeds.
Result<std::vector<ResolvedChannelStream>, ValidationError>
resolve_channel_streams(const std::vector<ChannelBinding> &channels,
                        const std::vector<NativeBinding> &native, ContentHash layout_hash) {
  try {
    std::vector<ResolvedChannelStream> out;
    std::set<std::uint32_t> ids, endpoint_ids, owners;
    std::set<std::tuple<std::string, std::uint16_t, Protocol>> flows;
    // Reserve delivery flows as well as IDs: ambiguous receive identity is invalid.
    const auto endpoint = [&](const EndpointBinding &e, SegmentId segment, Protocol protocol) {
      require(e.segment == segment && e.protocol == protocol && e.port != 0 && !e.address.empty(),
              "CHANNEL_ENDPOINT", "/channels/endpoints");
      require(endpoint_ids.insert(e.id.value()).second &&
                  flows.emplace(e.address, e.port, e.protocol).second,
              "DUPLICATE_ENDPOINT", "/channels/endpoints");
    };
    const auto append = [&](const ChannelBinding &c, ChannelId id, FeedKind feed,
                            const EndpointBinding &a, const EndpointBinding &b) {
      require(id.value() != 0 && ids.insert(id.value()).second, "DUPLICATE_CHANNEL",
              "/channels/id");
      endpoint(a, c.segment, Protocol::udp_unicast);
      endpoint(b, c.segment, Protocol::udp_unicast);
      out.push_back({id, c.epoch, c.segment, feed, c.id, a, b});
      require(out.size() <= 16, "BOUND_EXCEEDED", "/channels");
    };
    for (const auto &c : channels) {
      require(c.format == "LAB_EXTENSION" || c.format == "DOCUMENTED_SUBSET", "CHANNEL_FORMAT",
              "/channels/format");
      append(c, c.id, FeedKind::incremental, c.path_a, c.path_b);
      endpoint(c.recovery, c.segment, Protocol::tcp);
    }
    for (const auto &n : native) {
      require(owners.insert(n.incremental.value()).second, "DUPLICATE_CHANNEL", "/channels/native");
      const auto parent = std::find_if(channels.begin(), channels.end(),
                                       [&](const auto &c) { return c.id == n.incremental; });
      const auto source = std::find_if(channels.begin(), channels.end(),
                                       [&](const auto &c) { return c.id == n.source; });
      require(parent != channels.end() && parent->format == "DOCUMENTED_SUBSET" &&
                  source != channels.end() && source->format == "LAB_EXTENSION" &&
                  parent->segment == source->segment,
              "CHANNEL_SOURCE", "/channels/native/source_channel_id");
      require(n.layout_id == "CME-MDP3-S1-V13-ATLAS-LAB-1" && n.layout_hash == layout_hash &&
                  parse_hash(hash_hex(layout_hash)),
              "HASH_MISMATCH", "/channels/native/layout_sha256");
      require(!n.instruments.empty() && n.instruments.size() <= 128 &&
                  std::is_sorted(n.instruments.begin(), n.instruments.end()) &&
                  std::adjacent_find(n.instruments.begin(), n.instruments.end()) ==
                      n.instruments.end(),
              "CHANNEL_ALLOWLIST", "/channels/native/instrument_ids");
      // The schema hash is bound to mode V2 and forbidden for mode V1, so a legacy
      // binding cannot smuggle an aggregate schema and a V2 binding cannot omit one.
      require((n.recovery_mode == NativeRecoveryMode::lab_alrc_native_cut_v2) ==
                  n.recovery_schema_hash.has_value(),
              "RECOVERY_MODE_MISMATCH", "/channels/native/recovery_schema_sha256");
      if (n.recovery_schema_hash)
        require(bool(parse_hash(hash_hex(*n.recovery_schema_hash))), "HASH_MISMATCH",
                "/channels/native/recovery_schema_sha256");
      require(n.max_datagram_bytes == 1420 && n.definition_interval_ns > 0 &&
                  n.definition_interval_ns <= INT64_MAX && n.snapshot_interval_ns > 0 &&
                  n.snapshot_interval_ns <= INT64_MAX,
              "BOUND_EXCEEDED", "/channels/native");
      append(*parent, n.definition, FeedKind::definition, n.definition_a, n.definition_b);
      append(*parent, n.snapshot, FeedKind::snapshot, n.snapshot_a, n.snapshot_b);
    }
    for (const auto &c : channels)
      require((c.format == "DOCUMENTED_SUBSET") == owners.contains(c.id.value()), "CHANNEL_FORMAT",
              "/channels/native");
    return out;
  } catch (const Invalid &e) {
    return Result<std::vector<ResolvedChannelStream>, ValidationError>::failure(e.error);
  }
}

// A publisher may qualify without an engine decoder; engine trading may not.
Result<bool, ValidationError>
validate_native_readiness(const std::vector<ResolvedChannelStream> &streams,
                          const NativeReadiness &capability, ConsumerRole role) {
  try {
    std::set<std::uint32_t> published, engine;
    for (auto id : capability.enabled_publication) {
      require(published.insert(id.value()).second, "DUPLICATE_CHANNEL",
              "/enabled_publication_channels");
      require(std::any_of(
                  streams.begin(), streams.end(),
                  [&](const auto &s) { return s.channel_id == id && s.channel_id.value() != 0; }),
              "UNKNOWN_REFERENCE", "/enabled_publication_channels");
    }
    for (auto id : capability.enabled_engine) {
      require(engine.insert(id.value()).second && published.contains(id.value()),
              "CHANNEL_SELECTION", "/enabled_engine_channels");
      require(std::any_of(streams.begin(), streams.end(),
                          [&](const auto &s) {
                            return s.channel_id == id && s.feed_kind == FeedKind::incremental;
                          }),
              "CHANNEL_SELECTION", "/enabled_engine_channels");
    }
    for (const auto &s : streams)
      if (published.contains(s.channel_id.value()))
        require(published.contains(s.incremental_channel_id.value()), "CHANNEL_SELECTION",
                "/enabled_publication_channels");
    for (const auto &s : streams)
      if (published.contains(s.incremental_channel_id.value()))
        require(published.contains(s.channel_id.value()), "CHANNEL_SELECTION",
                "/enabled_publication_channels");
    require(capability.audited && capability.publisher_tested, "PUBLISHER_CAPABILITY_UNAVAILABLE",
            "/publisher");
    if (role == ConsumerRole::engine_trading)
      require(capability.engine_decoder_tested, "TRADING_CAPABILITY_UNAVAILABLE",
              "/engine_decoder");
    return true;
  } catch (const Invalid &e) {
    return Result<bool, ValidationError>::failure(e.error);
  }
}
} // namespace atlas::contracts

namespace atlas::contracts {
// Validate mandatory behavior bindings and selected recipe closure before runtime admission.
Result<bool, ValidationError> validate_v2_selection(const RunManifest &run,
                                                    const Catalog &catalog) {
  try {
    require(bool(run.v2), "MISSING_FIELD", "/selection");
    const auto &v = *run.v2;
    require(v.correction_policy == "ECONOMIC_REVERSAL_PAUSE_V1" &&
                v.correction_fee_policy == "RETAIN_CUMULATIVE_CHARGES_V1" &&
                v.futures_cash_policy == "FEES_ONLY_NO_SETTLEMENT_V1",
            "ACCOUNTING_POLICY", "/correction_policy");
    require(!v.instruments.empty() && v.instruments.size() <= 128 &&
                std::is_sorted(v.instruments.begin(), v.instruments.end()) &&
                std::adjacent_find(v.instruments.begin(), v.instruments.end()) ==
                    v.instruments.end(),
            "SELECTION", "/selection/instrument_ids");
    std::set<ProfileId> profile_ids;
    for (auto id : v.profiles) {
      require(profile_ids.insert(id).second &&
                  std::any_of(catalog.definitions().profiles.begin(),
                              catalog.definitions().profiles.end(),
                              [&](const auto &p) { return p.id == id; }),
              "UNKNOWN_REFERENCE", "/selection/profile_ids");
    }
    require(!profile_ids.empty() && profile_ids.size() <= 128, "SELECTION",
            "/selection/profile_ids");
    for (auto id : v.instruments) {
      const auto *instrument = catalog.find(id);
      require(instrument != nullptr, "UNKNOWN_REFERENCE", "/selection/instrument_ids");
      for (const auto &leg : instrument->legs)
        require(std::binary_search(v.instruments.begin(), v.instruments.end(), leg.instrument),
                "SELECTION", "/selection/instrument_ids");
      for (const auto &p : catalog.definitions().profiles) {
        if (!profile_ids.contains(p.id) ||
            std::find(instrument->profiles.begin(), instrument->profiles.end(), p.id) ==
                instrument->profiles.end())
          continue;
        for (auto recipe_id : p.native_recipes) {
          const auto recipe = std::find_if(
              catalog.definitions().recipes.begin(), catalog.definitions().recipes.end(),
              [&](const auto &r) { return r.id == recipe_id && r.target == id; });
          if (recipe == catalog.definitions().recipes.end())
            continue;
          for (const auto &source : recipe->sources)
            require(
                std::binary_search(v.instruments.begin(), v.instruments.end(), source.instrument),
                "SELECTION", "/selection/instrument_ids");
        }
      }
    }
    std::set<ChannelId> published;
    for (auto id : v.publication_channels)
      require(published.insert(id).second &&
                  std::any_of(v.channels.begin(), v.channels.end(),
                              [&](const auto &c) { return c.channel_id == id; }),
              "SELECTION", "/selection/publication_channel_ids");
    for (auto id : v.engine_channels)
      require(published.contains(id) && std::any_of(v.channels.begin(), v.channels.end(),
                                                    [&](const auto &c) {
                                                      return c.channel_id == id &&
                                                             c.feed_kind == FeedKind::incremental;
                                                    }),
              "SELECTION", "/selection/engine_channel_ids");
    for (const auto &n : v.native)
      for (auto id : n.instruments) {
        const auto *instrument = catalog.find(id);
        require(instrument && instrument->layout_channel == n.source &&
                    std::binary_search(v.instruments.begin(), v.instruments.end(), id) &&
                    (instrument->kind == InstrumentKind::future ||
                     instrument->kind == InstrumentKind::strategy),
                "CHANNEL_ALLOWLIST", "/channels/native/instrument_ids");
      }
    const ScenarioLimits envelope;
#define ATLAS_LIMIT(field)                                                                         \
  require(v.limits.field > 0 && v.limits.field <= envelope.field, "BOUND_EXCEEDED",                \
          "/scenario_binding/limits/" #field)
    ATLAS_LIMIT(file_bytes);
    ATLAS_LIMIT(event_count);
    ATLAS_LIMIT(event_payload_bytes);
    ATLAS_LIMIT(order_refs);
    ATLAS_LIMIT(json_depth);
    ATLAS_LIMIT(horizon_ns);
    ATLAS_LIMIT(max_delay_ns);
    ATLAS_LIMIT(max_jitter_ns);
    ATLAS_LIMIT(max_outage_ns);
    ATLAS_LIMIT(max_stall_ns);
    ATLAS_LIMIT(report_fault_count);
    ATLAS_LIMIT(pending_kernel_events);
    ATLAS_LIMIT(resting_orders);
    ATLAS_LIMIT(pending_feed_packets);
    ATLAS_LIMIT(pending_feed_bytes);
#undef ATLAS_LIMIT
    return true;
  } catch (const Invalid &e) {
    return Result<bool, ValidationError>::failure(e.error);
  }
}
} // namespace atlas::contracts
