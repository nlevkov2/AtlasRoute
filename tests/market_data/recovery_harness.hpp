// Shared fake-core harness for the receiver's recovery and runtime acceptance tests.
//
// Purpose and responsibilities
//   Build one owner's complete stack (resolver over the committed publisher catalog,
//   book store, receiver reducer and recovery coordinator) for the three-instrument
//   energy scope, and provide the input builders those tests share: canonical mode-V2
//   aggregates authored from the committed catalog and the §8.4.1 field table, ALRC
//   frames and replies, native book/definition/snapshot messages and hand-written level
//   comparisons.
//
// Role in the architecture
//   `native_recovery.cpp` drives the coordinator and reducer directly; `native_runtime.cpp`
//   moves the same components into an `OwnerRuntime` and drives that, as the component
//   runner does. Sharing one harness keeps the two suites' inputs identical.
//
// Ownership and assumptions
//   * Included by exactly one translation unit per test executable, after Boost.Test and
//     `native_vectors.hpp`; everything here lives in an anonymous namespace.
//   * No expected state is read back from the implementation: aggregates are authored
//     here, and expected levels are written by hand in each test.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/market_data/receiver.hpp>
#include <atlas/market_data/recovery.hpp>

#include "native_vectors.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
using namespace atlas::market_data::vectors;
namespace c = atlas::contracts;
namespace w = atlas::wire;

namespace {

// The committed energy instruments this file's owner scope uses, in serialized order.
constexpr const char *kM01 = "01000000000000000100000000000000";
constexpr const char *kM02 = "01000000000000000200000000000000";
constexpr const char *kM03 = "01000000000000000300000000000000";
constexpr std::int32_t kWireM01 = 1, kWireM02 = 2, kWireM03 = 3;
constexpr std::uint32_t kIncremental = 101, kDefinitions = 201, kSnapshots = 301;

// Parse one committed catalog identity.
InstrumentId id(const char *hex) { return InstrumentId::parse(hex).value(); }

// Read one committed artifact's exact bytes.
std::string read_artifact(const char *relative) {
  const auto path = std::filesystem::path(ATLAS_SOURCE_DIR) / relative;
  std::ifstream input(path, std::ios::binary);
  BOOST_REQUIRE(input.good());
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

// Load the committed publisher bundle's immutable catalog as a cold artifact.
std::shared_ptr<const Catalog> publisher_catalog() {
  static const auto bundle =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                         "scenarios/catalog-contract-v2/publisher/bundle.json");
  if (!bundle)
    BOOST_FAIL(std::string("publisher bundle unavailable: ") + bundle.error().code + " " +
               bundle.error().path);
  return bundle.value()->foundation->catalog;
}

// A distinct non-zero 32-byte hash in canonical hex form.
std::string hash_text(char fill) { return std::string(64, fill); }

// Render one canonical JSON object from sorted keys with compact separators.
std::string canonical_object(std::map<std::string, std::string> fields) {
  std::string out = "{";
  bool first = true;
  for (const auto &[key, value] : fields) {
    if (!first)
      out += ',';
    first = false;
    out += '"';
    out += key;
    out += "\":";
    out += value;
  }
  out += '}';
  return out;
}

// Render a canonical JSON string literal.
std::string quoted(const std::string &value) { return '"' + value + '"'; }

// The fake core owner for the recovery path.
struct RecoveryHarness {
  std::shared_ptr<const NativeReferenceResolver> resolver;
  std::unique_ptr<BookStore> store;
  std::unique_ptr<ReceiverReducer> reducer;
  std::unique_ptr<RecoveryCoordinator> coordinator;
  RunId run = RunId::generated(9, 1).value();
  std::int64_t now_ns = 1'000'000;
  std::uint64_t id_counter = 0;
  std::vector<InstrumentId> allowlist{id(kM01), id(kM02), id(kM03)};
  // Optional normalized trading state per serialized instrument for authored aggregates;
  // absent instruments are OPEN. A non-OPEN state disables both permissions, as the
  // specification's status rules require.
  std::map<std::string, std::string> trading_states;

  // Build the whole owner stack in mode `mode`, with the reducer's admitted `limits`.
  // `generations` is the store's immutable retention budget; the retention-exhaustion
  // regression tests lower it so a held reader blocks publication quickly.
  explicit RecoveryHarness(
      c::NativeRecoveryMode mode = c::NativeRecoveryMode::lab_alrc_native_cut_v2,
      bool aggregate_available = true, ReceiverReducer::Limits limits = {},
      std::uint32_t generations = 8) {
    std::sort(allowlist.begin(), allowlist.end());
    NativeReferenceResolver::OwnerBinding owner;
    owner.incremental = ChannelId(kIncremental);
    owner.segment = SegmentId(1);
    owner.allowlist = allowlist;
    owner.explicit_depth = 10;
    owner.scenario_implied_depth = 1;
    auto created = NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {owner}, {});
    if (!created)
      BOOST_FAIL(std::string("resolver refused: ") + reference_error_name(created.error().error));
    resolver = created.value();

    BookStore::Settings settings;
    settings.run = run;
    settings.channel = ChannelId(kIncremental);
    settings.epoch = ChannelEpoch::make(1).value();
    settings.generations = generations;
    std::vector<BookStore::InstrumentAdmission> admissions;
    for (const auto &instrument : allowlist)
      admissions.push_back(
          {instrument, resolver->catalog().find(instrument)->definition_version, 10,
           resolver->expected_implied_depth(instrument).value_or(std::uint16_t{0})});
    auto built = BookStore::create(settings, admissions);
    if (!built)
      BOOST_FAIL(std::string("store refused: ") + book_error_name(built.error().error));
    store = std::move(built.value());

    ReceiverReducer::OwnerStreams streams;
    streams.incremental = ChannelId(kIncremental);
    streams.definition = ChannelId(kDefinitions);
    streams.snapshot = ChannelId(kSnapshots);
    streams.epoch = ChannelEpoch::make(1).value();
    streams.definition_interval_ns = 1'000'000'000;
    streams.snapshot_interval_ns = 1'000'000'000;
    auto made = ReceiverReducer::create(resolver, *store, streams, limits,
                                        ReceiverReducer::StartupPolicy::midstream_snapshot, run, 4);
    if (!made)
      BOOST_FAIL(std::string("reducer refused: ") + receiver_error_name(made.error().error));
    reducer = std::move(made.value());

    auto recovery = RecoveryCoordinator::create(
        resolver, ChannelId(kIncremental), ChannelEpoch::make(1).value(), run, mode,
        aggregate_available, context(), RecoveryCoordinator::Limits{}, 5);
    if (!recovery)
      BOOST_FAIL(std::string("coordinator refused: ") +
                 recovery_error_name(recovery.error().error));
    coordinator = std::move(recovery.value());
  }

  // The admitted source context every aggregate must agree with.
  w::NativeSnapshotContext context() const {
    w::NativeSnapshotContext value;
    value.run_id = run.bytes();
    value.config_hash = parse_hash(hash_text('1')).value().bytes;
    value.catalog_hash = parse_hash(hash_text('2')).value().bytes;
    value.run_manifest_sha256 = parse_hash(hash_text('3')).value().bytes;
    value.shared_bundle_root = parse_hash(hash_text('4')).value().bytes;
    value.native_layout_sha256 = parse_hash(hash_text('5')).value().bytes;
    return value;
  }

  // Return a deterministic clock stamp and advance the harness clock.
  c::ClockStamp stamp(std::int64_t advance = 1000) {
    c::ClockStamp value;
    value.clock_id = 3;
    value.epoch = ClockEpoch::make(1).value();
    value.domain = c::ClockDomain::local_monotonic;
    value.value_ns = now_ns;
    now_ns += advance;
    return value;
  }

  // Record the already tested resolver output for every allowlisted instrument, so the
  // recovery tests exercise recovery rather than re-testing definition verification.
  void record_definitions() {
    for (const auto &instrument : allowlist) {
      VerifiedDefinition definition;
      definition.instrument = instrument;
      definition.definition_version = resolver->catalog().find(instrument)->definition_version;
      definition.effective_policy = *resolver->effective_policy(instrument);
      definition.explicit_depth = 10;
      BOOST_REQUIRE(bool(reducer->record_definition(definition)));
    }
  }

  // Deliver one datagram and return the reducer's output.
  ReducerOutput deliver(const std::vector<std::uint8_t> &payload, std::uint32_t channel) {
    DatagramInput input;
    input.observation = c::ObservationId::generated(7, ++id_counter).value();
    input.raw_span = CommandId::generated(8, id_counter).value();
    input.receive_ordinal = id_counter;
    input.channel = ChannelId(channel);
    input.epoch = ChannelEpoch::make(1).value();
    input.path = c::ObservationPath::a;
    input.socket_generation = 1;
    input.payload = payload;
    input.applied_at = stamp();
    return reducer->apply(input);
  }

  // Install one validated candidate through the reducer's single recovery transaction
  // (`ReceiverReducer::install`), then tell the coordinator the episode succeeded.
  //
  // This is the production path: the candidate's frozen loss generation is the
  // reducer's current one, exactly as the owner runtime freezes it when the attempt
  // starts; books, baselines, cursors and lineage are staged together, retained
  // successors are replayed, and the result publishes only after every check passed.
  // The returned output holds the published generation and any replayed successor
  // commits.
  ReducerOutput install(BaselineCandidate candidate) {
    candidate.loss_generation = reducer->loss_generation();
    ReducerOutput output;
    auto installed = reducer->install(candidate, stamp(), output);
    if (!installed)
      BOOST_FAIL(std::string("install refused: ") + receiver_error_name(installed.error().error) +
                 " " + installed.error().field);
    coordinator->installed();
    return output;
  }

  // Install a prior exact baseline with no depth at `cut`, as a previously completed
  // recovery would have, through the same transaction.
  void anchor(const c::ChannelCut &cut, std::uint32_t cut_packet_message_count,
              std::vector<std::pair<InstrumentId, std::uint32_t>> baselines) {
    BaselineCandidate candidate;
    candidate.source = SnapshotSource::alrc;
    candidate.attempt = c::AttemptId::generated(9, ++id_counter).value();
    candidate.snapshot = c::SnapshotId::generated(9, id_counter).value();
    candidate.snapshot_sha256 = sha256("prior-anchor-" + std::to_string(id_counter));
    candidate.cut = cut;
    candidate.cut_packet_message_count = cut_packet_message_count;
    std::sort(baselines.begin(), baselines.end(),
              [](const auto &left, const auto &right) { return left.first < right.first; });
    candidate.baselines = std::move(baselines);
    candidate.loss_generation = reducer->loss_generation();
    ReducerOutput output;
    auto installed = reducer->install(candidate, stamp(), output);
    if (!installed)
      BOOST_FAIL(std::string("prior anchor refused: ") +
                 receiver_error_name(installed.error().error) + " " + installed.error().field);
  }

  // Return one instrument's current side.
  const BookSide &side(const char *instrument, c::BookDomain domain, Side which) const {
    const auto *state = store->state(id(instrument));
    BOOST_REQUIRE(state != nullptr);
    return state->sides[side_index(domain, which)];
  }

  // Build the canonical mode-V2 aggregate over the full owner scope.
  //
  // `baselines` maps serialized identity to report baseline; `depth_rows` are already
  // rendered canonical BookDelta objects. Overrides replace named top-level fields so a
  // negative vector mutates exactly one thing.
  std::string aggregate(const std::map<std::string, std::uint32_t> &baselines,
                        const c::ChannelCut &cut, std::uint32_t message_count,
                        const std::vector<std::string> &direct_rows = {},
                        const std::vector<std::string> &implied_rows = {},
                        std::map<std::string, std::string> overrides = {}) const {
    const auto catalog_artifact =
        read_artifact("scenarios/catalog-contract-v2/publisher/foundation/catalog.json");
    std::vector<std::string> definitions, states, reports;
    for (const auto &instrument : allowlist) {
      const auto hex = instrument.hex();
      definitions.push_back(
          canonical_object({{"capability_version", quoted("1")},
                            {"instrument", catalog_row(catalog_artifact, instrument)},
                            {"source_namespace", quoted("LAB")}}));
      const auto state =
          trading_states.contains(hex) ? trading_states.at(hex) : std::string("OPEN");
      states.push_back(canonical_object({{"capability_version", quoted("1")},
                                         {"implication_permission", "false"},
                                         {"instrument_id", quoted(hex)},
                                         {"normalized_state", quoted(state)},
                                         {"order_permission", state == "OPEN" ? "true" : "false"},
                                         {"proxy_reference_valid", "true"},
                                         {"raw_state", quoted(state)}}));
      reports.push_back(
          canonical_object({{"instrument_id", quoted(hex)},
                            {"last_report_sequence", quoted(std::to_string(baselines.at(hex)))}}));
    }
    const auto array = [](const std::vector<std::string> &rows) {
      std::string out = "[";
      for (std::size_t i = 0; i < rows.size(); ++i) {
        if (i != 0)
          out += ',';
        out += rows[i];
      }
      out += ']';
      return out;
    };
    std::map<std::string, std::string> fields{
        {"schema_version", quoted("atlas-native-market-snapshot/2")},
        {"format_version", "2"},
        {"snapshot_id", quoted(InstrumentId::generated(1, 77).value().hex())},
        {"run_id", quoted(run.hex())},
        {"config_hash", quoted(hash_text('1'))},
        {"catalog_hash", quoted(hash_text('2'))},
        {"run_manifest_sha256", quoted(hash_text('3'))},
        {"shared_bundle_root", quoted(hash_text('4'))},
        {"native_layout_sha256", quoted(hash_text('5'))},
        {"cut",
         canonical_object({{"channel_epoch", quoted(std::to_string(cut.epoch.value()))},
                           {"channel_id", std::to_string(cut.channel.value())},
                           {"event_ordinal", quoted(std::to_string(cut.event_ordinal))},
                           {"message_ordinal", std::to_string(cut.message_ordinal)},
                           {"packet_sequence", quoted(std::to_string(cut.packet.value()))}})},
        {"cut_packet_message_count", std::to_string(message_count)},
        {"definitions", array(definitions)},
        {"states", array(states)},
        {"direct_depth", array(direct_rows)},
        {"implied_depth", array(implied_rows)},
        {"native_report_baselines", array(reports)}};
    for (auto &[key, value] : overrides)
      fields[key] = value;
    return canonical_object(fields);
  }

  // Render one canonical UPSERT_PRICE depth row.
  std::string depth_row(const char *instrument, std::uint32_t sequence, const char *domain,
                        const char *side, std::int64_t price, std::int64_t quantity) const {
    return canonical_object(
        {{"action", quoted("UPSERT_PRICE")},
         {"definition_version",
          quoted(std::to_string(resolver->catalog().find(id(instrument))->definition_version))},
         {"domain", quoted(domain)},
         {"instrument_id", quoted(instrument)},
         {"instrument_sequence", quoted(std::to_string(sequence))},
         {"price", quoted(std::to_string(price))},
         {"quantity", quoted(std::to_string(quantity))},
         {"side", quoted(side)}});
  }

  // Copy one instrument's verbatim catalog object out of the committed artifact.
  static std::string catalog_row(const std::string &artifact, InstrumentId instrument) {
    const std::string needle = "\"id\":\"" + instrument.hex() + "\"";
    const auto at = artifact.find(needle);
    BOOST_REQUIRE(at != std::string::npos);
    std::size_t begin = at, depth = 0;
    while (begin > 0) {
      --begin;
      if (artifact[begin] == '}')
        ++depth;
      else if (artifact[begin] == '{') {
        if (depth == 0)
          break;
        --depth;
      }
    }
    std::size_t end = begin, level = 0;
    bool in_string = false, escaped = false;
    for (; end < artifact.size(); ++end) {
      const char ch = artifact[end];
      if (in_string) {
        if (escaped)
          escaped = false;
        else if (ch == '\\')
          escaped = true;
        else if (ch == '"')
          in_string = false;
        continue;
      }
      if (ch == '"')
        in_string = true;
      else if (ch == '{')
        ++level;
      else if (ch == '}' && --level == 0) {
        ++end;
        break;
      }
    }
    return artifact.substr(begin, end - begin);
  }

  // Encode one ALRC frame for the in-flight attempt.
  std::vector<std::uint8_t> frame(const CommandId &request, w::RecoveryPayload payload) const {
    auto encoded = w::encode(
        w::RecoveryFrame{run.bytes(), kIncremental, 1, request.bytes(), std::move(payload)});
    BOOST_REQUIRE(bool(encoded));
    return encoded.value();
  }
};

// Build one complete mode-V2 ALRC reply: all chunks then the matching Complete.
std::vector<std::vector<std::uint8_t>> alrc_reply(const RecoveryHarness &harness,
                                                  const CommandId &request,
                                                  const std::string &aggregate,
                                                  const c::ChannelCut &cut) {
  const w::ChannelCut wire_cut{cut.channel.value(), cut.epoch.value(), cut.packet.value(),
                               cut.message_ordinal, cut.event_ordinal};
  const auto hash = sha256(aggregate).bytes;
  const auto snapshot = InstrumentId::generated(1, 55).value().bytes();
  constexpr std::size_t width = 60000;
  const auto count = static_cast<std::uint16_t>((aggregate.size() + width - 1) / width);
  std::vector<std::vector<std::uint8_t>> out;
  for (std::uint16_t index = 0; index < count; ++index) {
    const auto part = aggregate.substr(index * width, width);
    out.push_back(harness.frame(
        request,
        w::SnapshotChunk{snapshot, wire_cut, index, count, hash, {{part.begin(), part.end()}}}));
  }
  out.push_back(harness.frame(request, w::SnapshotComplete{snapshot, wire_cut, hash}));
  return out;
}

// One expected level, written by hand in the test's own terms.
struct ExpectedLevel {
  std::int64_t coefficient;
  std::int64_t quantity;
};

// Compare one side against an independently authored expected level array.
void expect_levels(const BookSide &side, const std::vector<ExpectedLevel> &expected) {
  BOOST_REQUIRE_EQUAL(side.levels.size(), expected.size());
  for (std::size_t i = 0; i < expected.size(); ++i) {
    BOOST_CHECK_EQUAL(side.levels[i].price.coefficient, expected[i].coefficient);
    BOOST_CHECK_EQUAL(side.levels[i].quantity, expected[i].quantity);
  }
}

// Build the mantissa of a scale-2 coefficient, as the publisher encodes it.
std::int64_t mantissa(std::int64_t coefficient) { return coefficient * 1'000'000'000LL; }

// Build one template 46 book message.
std::vector<std::uint8_t> book_message(std::uint8_t indicator, const std::vector<BookRow> &rows) {
  return message(11, 46, book_body(100, indicator, rows));
}

// Build one template 54 definition message for one wire identity.
std::vector<std::uint8_t> definition_message(std::int32_t security, const char *symbol,
                                             std::uint32_t year, std::uint8_t month,
                                             std::uint8_t day, std::uint32_t total,
                                             bool final_marker) {
  FutureDefinition definition;
  definition.security_id = security;
  definition.symbol = symbol;
  definition.year = static_cast<std::uint16_t>(year);
  definition.month = month;
  definition.day = day;
  definition.total_reports = total;
  definition.indicator = final_marker ? 0x80 : 0x00;
  return message(224, 54, future_definition_body(definition));
}

// Build one template 52 snapshot message.
std::vector<std::uint8_t> snapshot_message(std::uint32_t last_processed, std::uint32_t total,
                                           std::int32_t security, std::uint32_t report,
                                           std::uint64_t transact,
                                           const std::vector<SnapshotRow> &rows) {
  return message(59, 52,
                 snapshot_body(last_processed, total, security, report, transact, 17, rows));
}

// The three allowlisted instruments' wire identities in serialized InstrumentId order.
struct LoopInstrument {
  std::int32_t wire;
  const char *symbol;
  std::uint32_t year;
  std::uint8_t month, day;
};
const std::vector<LoopInstrument> kLoopOrder{{kWireM01, "LAB:CL:M01", 2026, 12, 20},
                                             {kWireM02, "LAB:CL:M02", 2027, 1, 20},
                                             {kWireM03, "LAB:CL:M03", 2027, 2, 20}};

} // namespace
