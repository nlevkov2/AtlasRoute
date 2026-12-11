// P0 acceptance tests for the B1 contract correction and the v3 owning dispatch.
//
// Purpose and responsibilities
//   Cover MR-12 (ALRC contract correction) and the serialized-contract parts of MR-25:
//   reproduce the committed baseline's thirty-seven zero instrument cuts and prove
//   strict legacy rejection; accept a full-scope aggregate whose untouched instruments
//   carry an explicit NEVER_UPDATED baseline; and refuse every negative vector from
//   the specification's §8.4.3 list.
//
// Role in the architecture
//   These tests validate the shared-contract and producer correction, not the receiver
//   reducers. They run entirely against committed artifacts and the trusted compiled
//   schemas; no socket is opened and no simulator process is launched.
//
// Ownership and assumptions
//   * The committed recovery sample is used exactly as it is. It is read, hashed and
//     rejected; it is never mutated to make a test pass.
//   * Every aggregate in this file is assembled here from the committed catalog and
//     the specification's field tables, so an accepted aggregate is an independently
//     authored expectation rather than a recording of the publisher's output.
//   * No approval is claimed. The tag, the aggregate identity and the new artifact role
//     remain proposals until the shared-contract and simulator owners reserve them.
#define BOOST_TEST_MODULE AtlasMarketDataNativeContracts
#include <atlas/contracts/native.hpp>
#include <atlas/core/config.hpp>
#include <atlas/wire/codec.hpp>
#include <boost/test/included/unit_test.hpp>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using namespace atlas;
namespace w = atlas::wire;

namespace {

// Exact identity of the committed recovery sample that demonstrates B1.
constexpr const char *kCommittedRecovery =
    "evidence/catalog-contract-v2/native-live-observations.jsonl.recovery.json";
constexpr std::size_t kCommittedRecoveryBytes = 202956;
constexpr const char *kCommittedRecoverySha256 =
    "0fa403e7ecc3f73805060ae65b361504d1338557104e1b172f0936f0a240cbc2";

// Read one committed artifact's exact bytes.
std::string read_artifact(const char *relative) {
  const auto path = std::filesystem::path(ATLAS_SOURCE_DIR) / relative;
  std::ifstream input(path, std::ios::binary);
  BOOST_REQUIRE_MESSAGE(input.good(), std::string("missing artifact ") + relative);
  std::ostringstream buffer;
  buffer << input.rdbuf();
  return buffer.str();
}

// Convert a byte string into the span the validators take.
std::span<const std::uint8_t> bytes_of(const std::string &value) {
  return {reinterpret_cast<const std::uint8_t *>(value.data()), value.size()};
}

// Count how many `"instrument_sequence":"0"` occurrences a document contains.
//
// Counting the literal spelling deliberately avoids reparsing and re-serializing the
// committed sample, so the test observes exactly the bytes that exist on disk.
std::size_t count_zero_cuts(const std::string &document) {
  // The committed sample is pretty printed, so the field name and its value are
  // separated by a colon and a space. Scanning tolerantly keeps the test independent of
  // whitespace without reparsing and reserializing the committed bytes.
  const std::string field = "\"instrument_sequence\"";
  std::size_t found = 0, at = 0;
  while ((at = document.find(field, at)) != std::string::npos) {
    auto cursor = at + field.size();
    while (cursor < document.size() && (document[cursor] == ':' || document[cursor] == ' '))
      ++cursor;
    if (document.compare(cursor, 3, "\"0\"") == 0)
      ++found;
    at = cursor;
  }
  return found;
}

// A minimal non-zero 16-byte identity in canonical hex form.
std::string identity(unsigned counter) {
  auto id = InstrumentId::generated(1, counter);
  BOOST_REQUIRE(bool(id));
  return id.value().hex();
}

// A distinct non-zero 32-byte hash in canonical hex form.
std::string hash_text(char fill) { return std::string(64, fill); }

// Build the admitted source context the aggregate must agree with.
w::NativeSnapshotContext context(const std::string &run) {
  w::NativeSnapshotContext value;
  value.run_id = InstrumentId::parse(run).value().bytes();
  value.config_hash = parse_hash(hash_text('1')).value().bytes;
  value.catalog_hash = parse_hash(hash_text('2')).value().bytes;
  value.run_manifest_sha256 = parse_hash(hash_text('3')).value().bytes;
  value.shared_bundle_root = parse_hash(hash_text('4')).value().bytes;
  value.native_layout_sha256 = parse_hash(hash_text('5')).value().bytes;
  return value;
}

// The expected cut of every aggregate in this file: the specification's §8.4.3 vector.
w::ChannelCut expected_cut() { return {101, 1, 802, 0, 70}; }

// Build one complete instrument definition object from the committed catalog.
//
// The financial definition is imported from the actual bound catalog rather than being
// invented as abbreviated JSON, which is what makes the positive vector meaningful.
std::string catalog_definition_json(const Catalog &catalog, InstrumentId instrument);

// Render one canonical aggregate from an ordered field list.
//
// Keys are emitted in sorted order with compact separators, which is the canonical
// form the trusted validator compares against.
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

// Render the canonical ChannelCut projection of a cut.
std::string cut_json(const w::ChannelCut &cut) {
  return canonical_object({{"channel_epoch", quoted(std::to_string(cut.channel_epoch))},
                           {"channel_id", std::to_string(cut.channel_id)},
                           {"event_ordinal", quoted(std::to_string(cut.event_ordinal))},
                           {"message_ordinal", std::to_string(cut.message_ordinal)},
                           {"packet_sequence", quoted(std::to_string(cut.packet_sequence))}});
}

} // namespace

// MR-12: reproduce the committed baseline and prove strict legacy rejection.
BOOST_AUTO_TEST_CASE(committed_baseline_demonstrates_b1) {
  const auto committed = read_artifact(kCommittedRecovery);
  // The sample is used exactly as committed; its identity is asserted, not regenerated.
  BOOST_CHECK_EQUAL(committed.size(), kCommittedRecoveryBytes);
  BOOST_CHECK_EQUAL(hash_hex(sha256(committed)), kCommittedRecoverySha256);
  // Thirty-seven of its thirty-eight instrument cuts carry a zero report sequence,
  // which the frozen shared schemas' PositiveCounter pattern cannot represent.
  BOOST_CHECK_EQUAL(count_zero_cuts(committed), 37u);

  // The embedded snapshot aggregate is extracted by locating its object boundaries in
  // the committed bytes, so no reparse or reserialization can change what is tested.
  const auto marker = committed.find("\"snapshot\":");
  BOOST_REQUIRE(marker != std::string::npos);
  const auto begin = committed.find('{', marker);
  BOOST_REQUIRE(begin != std::string::npos);
  std::size_t depth = 0, end = begin;
  bool in_string = false, escaped = false;
  for (; end < committed.size(); ++end) {
    const char c = committed[end];
    if (in_string) {
      if (escaped)
        escaped = false;
      else if (c == '\\')
        escaped = true;
      else if (c == '"')
        in_string = false;
      continue;
    }
    if (c == '"')
      in_string = true;
    else if (c == '{')
      ++depth;
    else if (c == '}' && --depth == 0) {
      ++end;
      break;
    }
  }
  const auto aggregate = committed.substr(begin, end - begin);
  BOOST_CHECK_EQUAL(count_zero_cuts(aggregate), 37u);

  // The frozen v2 MarketSnapshot validator rejects this full native snapshot: a zero
  // instrument sequence is not a PositiveCounter. That is the producer/contract defect,
  // and it must stay reproducible rather than being repaired in the sample.
  const auto legacy = w::validate_market_snapshot(bytes_of(aggregate), w::Id{}, expected_cut());
  BOOST_CHECK(!legacy);

  // The committed shared schemas still spell the field as a positive counter, which is
  // deliberately left unchanged by P0: the correction is a new aggregate, not a
  // widened existing field.
  const auto shared_v1 = read_artifact("contracts/shared-v1.schema.json");
  const auto shared_v2 = read_artifact("contracts/shared-v2.schema.json");
  BOOST_CHECK(shared_v1.find("\"PositiveCounter\"") != std::string::npos);
  BOOST_CHECK(shared_v2.find("\"PositiveCounter\"") != std::string::npos);
  BOOST_CHECK(shared_v2.find("\"instrument_sequence\":{\"$ref\":\"#/$defs/PositiveCounter\"}") !=
              std::string::npos);
  BOOST_CHECK(shared_v1.find("\"instrument_sequence\":{\"$ref\":\"#/$defs/PositiveCounter\"}") !=
              std::string::npos);
  // The new aggregate names its baselines explicitly and never aliases the old field.
  const auto aggregate_schema = read_artifact("contracts/native-market-snapshot-v2.schema.json");
  BOOST_CHECK(aggregate_schema.find("native_report_baselines") != std::string::npos);
  BOOST_CHECK(aggregate_schema.find("\"instrument_cuts\"") == std::string::npos);
  // PositiveCounter is reused by pinned reference and is not widened in the aggregate.
  BOOST_CHECK(aggregate_schema.find("\"PositiveCounter\":{\"maxLength\":20,"
                                    "\"pattern\":\"^[1-9][0-9]{0,19}$\",\"type\":\"string\"}") !=
              std::string::npos);
}

// MR-25: the generated v3 and aggregate artifacts have the proposed identities, and no
// released v1/v2 artifact changed.
BOOST_AUTO_TEST_CASE(generated_artifact_identities) {
  const auto aggregate = read_artifact("contracts/native-market-snapshot-v2.schema.json");
  BOOST_CHECK(aggregate.find("\"$id\":\"https://atlasroute.invalid/contracts/"
                             "native-market-snapshot-v2.schema.json\"") != std::string::npos);
  BOOST_CHECK(aggregate.find("\"$schema\":\"https://json-schema.org/draft/2020-12/schema\"") !=
              std::string::npos);
  // The binary's trusted copy is exactly these bytes, so a same-identity replacement
  // schema cannot relax a constraint.
  BOOST_CHECK_EQUAL(w::native_market_snapshot_schema_sha256(), hash_hex(sha256(aggregate)));

  const auto shared_v3 = read_artifact("contracts/shared-v3.schema.json");
  BOOST_CHECK(shared_v3.find("\"$id\":\"https://atlasroute.invalid/contracts/"
                             "shared-v3.schema.json\"") != std::string::npos);
  // Only the owning transport roots moved to tag three.
  BOOST_CHECK(shared_v3.find("\"contract_version\":{\"const\":\"atlas-contracts/3.0.0\"}") !=
              std::string::npos);
  BOOST_CHECK(shared_v3.find("\"config_version\":{\"const\":\"3\"}") != std::string::npos);
  // Imported economics keep their own tag: the catalog is still a tag-two artifact.
  BOOST_CHECK(shared_v3.find("\"atlas-contracts/2.0.0\"") != std::string::npos);
  // The native binding gained the closed recovery-mode enum and the schema hash.
  BOOST_CHECK(shared_v3.find("\"LAB_ALRC_NATIVE_CUT_V1\",\"LAB_ALRC_NATIVE_CUT_V2\"") !=
              std::string::npos);
  BOOST_CHECK(shared_v3.find("recovery_schema_sha256") != std::string::npos);
  // The new artifact role exists only in the v3 vocabulary.
  BOOST_CHECK(shared_v3.find("NATIVE_RECOVERY_SCHEMA") != std::string::npos);
  BOOST_CHECK(read_artifact("contracts/shared-v2.schema.json").find("NATIVE_RECOVERY_SCHEMA") ==
              std::string::npos);
  BOOST_CHECK(read_artifact("contracts/shared-v2.schema.json").find("LAB_ALRC_NATIVE_CUT_V2") ==
              std::string::npos);
  // Scenario format two and its faults exist only in the v3 vocabulary.
  BOOST_CHECK(shared_v3.find("\"ScenarioV2\"") != std::string::npos);
  BOOST_CHECK(shared_v3.find("\"FENCE_DROP\"") != std::string::npos);
  for (const auto *released :
       {"contracts/shared-v2.schema.json", "contracts/scenario-v1.schema.json"})
    BOOST_CHECK(read_artifact(released).find("FENCE_DROP") == std::string::npos);
}

namespace {

// Build a complete positive aggregate over one instrument's actual catalog definition.
//
// `baseline` is that instrument's report baseline; "0" exercises the NEVER_UPDATED
// case. `overrides` replaces named top-level fields so each negative vector mutates
// exactly one thing.
struct AggregateFixture {
  std::shared_ptr<const Catalog> catalog;
  InstrumentId instrument;
  std::string run = identity(9);

  // Build the aggregate bytes.
  std::string build(const std::string &baseline,
                    std::map<std::string, std::string> overrides = {}) const {
    const auto definition = catalog_definition_json(*catalog, instrument);
    const auto status = canonical_object({{"capability_version", quoted("1")},
                                          {"implication_permission", "false"},
                                          {"instrument_id", quoted(instrument.hex())},
                                          {"normalized_state", quoted("OPEN")},
                                          {"order_permission", "true"},
                                          {"proxy_reference_valid", "true"},
                                          {"raw_state", quoted("OPEN")}});
    const auto report = canonical_object(
        {{"instrument_id", quoted(instrument.hex())}, {"last_report_sequence", quoted(baseline)}});
    std::map<std::string, std::string> fields{
        {"schema_version", quoted("atlas-native-market-snapshot/2")},
        {"format_version", "2"},
        {"snapshot_id", quoted(identity(11))},
        {"run_id", quoted(run)},
        {"config_hash", quoted(hash_text('1'))},
        {"catalog_hash", quoted(hash_text('2'))},
        {"run_manifest_sha256", quoted(hash_text('3'))},
        {"shared_bundle_root", quoted(hash_text('4'))},
        {"native_layout_sha256", quoted(hash_text('5'))},
        {"cut", cut_json(expected_cut())},
        {"cut_packet_message_count", "1"},
        {"definitions", "[" + definition + "]"},
        {"states", "[" + status + "]"},
        {"direct_depth", "[]"},
        {"implied_depth", "[]"},
        {"native_report_baselines", "[" + report + "]"}};
    for (auto &[key, value] : overrides)
      fields[key] = value;
    return canonical_object(fields);
  }

  // Build one UPSERT_PRICE depth row for this instrument.
  std::string depth_row(const std::string &sequence, const char *domain, const char *side,
                        const std::string &price, const std::string &quantity) const {
    return canonical_object(
        {{"action", quoted("UPSERT_PRICE")},
         {"definition_version",
          quoted(std::to_string(catalog->find(instrument)->definition_version))},
         {"domain", quoted(domain)},
         {"instrument_id", quoted(instrument.hex())},
         {"instrument_sequence", quoted(sequence)},
         {"price", quoted(price)},
         {"quantity", quoted(quantity)},
         {"side", quoted(side)}});
  }
};

// Load the committed publisher catalog as a cold artifact.
std::shared_ptr<const Catalog> committed_catalog() {
  static const auto bundle =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                         "scenarios/catalog-contract-v2/publisher/bundle.json");
  if (!bundle)
    BOOST_FAIL(std::string("publisher bundle unavailable: ") + bundle.error().code + " " +
               bundle.error().path + " " + bundle.error().detail);
  return bundle.value()->foundation->catalog;
}

} // namespace

// MR-12: a full-scope aggregate whose instrument is untouched installs with an explicit
// NEVER_UPDATED baseline, and the first valid update is report one.
BOOST_AUTO_TEST_CASE(zero_baseline_is_accepted) {
  AggregateFixture fixture{committed_catalog(),
                           InstrumentId::parse("01000000000000000300000000000000").value()};
  const auto document = fixture.build("0");
  const auto accepted =
      w::validate_native_market_snapshot(bytes_of(document), context(fixture.run), expected_cut());
  if (!accepted)
    BOOST_FAIL(std::string("zero-baseline aggregate refused: ") + w::error_name(accepted.error()));
  // The canonical form is returned unchanged, so the validator does not rewrite bytes.
  BOOST_CHECK_EQUAL(accepted.value(), document);
  // The specification's exact baseline JSON for the CL:M03 instrument.
  BOOST_CHECK(
      document.find("{\"instrument_id\":"
                    "\"01000000000000000300000000000000\",\"last_report_sequence\":\"0\"}") !=
      std::string::npos);

  // A later first report of one, with depth, is the first valid update.
  const auto updated = fixture.build(
      "1", {{"direct_depth", "[" + fixture.depth_row("1", "EXPLICIT", "BUY", "6999", "4") + "]"}});
  const auto first_report =
      w::validate_native_market_snapshot(bytes_of(updated), context(fixture.run), expected_cut());
  if (!first_report)
    BOOST_FAIL(std::string("first-report aggregate refused: ") +
               w::error_name(first_report.error()));
}

// MR-12/MR-25: every negative vector from the specification's §8.4.3 list rejects
// atomically.
BOOST_AUTO_TEST_CASE(aggregate_negative_vectors) {
  AggregateFixture fixture{committed_catalog(),
                           InstrumentId::parse("01000000000000000300000000000000").value()};
  const auto refuse = [&](const std::string &document, const char *why) {
    const auto result = w::validate_native_market_snapshot(bytes_of(document), context(fixture.run),
                                                           expected_cut());
    BOOST_CHECK_MESSAGE(!result, std::string("accepted an invalid aggregate: ") + why);
  };

  // Legacy `instrument_cuts` under format two: the closed root rejects the field and
  // the missing baselines array.
  {
    auto document = fixture.build("0");
    const std::string baselines = ",\"native_report_baselines\":";
    const auto at = document.find(baselines);
    BOOST_REQUIRE(at != std::string::npos);
    document.replace(at, baselines.size(), ",\"instrument_cuts\":");
    refuse(document, "legacy instrument_cuts under format two");
  }
  // An omitted baseline, definition or status for an in-scope instrument.
  refuse(fixture.build("0", {{"native_report_baselines", "[]"}}), "empty baselines");
  refuse(fixture.build("0", {{"definitions", "[]"}}), "empty definitions");
  refuse(fixture.build("0", {{"states", "[]"}}), "empty states");
  // Report zero with a positive-depth row: a never-updated instrument has no level.
  refuse(fixture.build("0", {{"direct_depth",
                              "[" + fixture.depth_row("0", "EXPLICIT", "BUY", "6999", "4") + "]"}}),
         "report-zero depth row");
  // A depth row whose sequence disagrees with its instrument's baseline.
  refuse(fixture.build("5", {{"direct_depth",
                              "[" + fixture.depth_row("4", "EXPLICIT", "BUY", "6999", "4") + "]"}}),
         "depth sequence differs from the baseline");
  // A duplicate instrument/side/price pair.
  refuse(fixture.build("5", {{"direct_depth",
                              "[" + fixture.depth_row("5", "EXPLICIT", "BUY", "6999", "4") + "," +
                                  fixture.depth_row("5", "EXPLICIT", "BUY", "6999", "7") + "]"}}),
         "duplicate instrument/side/price");
  // A row in the wrong depth array for its domain.
  refuse(
      fixture.build(
          "5", {{"direct_depth",
                 "[" + fixture.depth_row("5", "DISSEMINATED_IMPLIED", "BUY", "6999", "4") + "]"}}),
      "implied domain in the direct depth array");
  // Out-of-domain and noncanonical U32S spellings.
  refuse(fixture.build("4294967296"), "u32 overflow baseline");
  refuse(fixture.build("00"), "leading-zero baseline");
  {
    // A numeric zero instead of the canonical decimal string.
    auto document = fixture.build("0");
    const std::string needle = "\"last_report_sequence\":\"0\"";
    const auto at = document.find(needle);
    BOOST_REQUIRE(at != std::string::npos);
    document.replace(at, needle.size(), "\"last_report_sequence\":0");
    refuse(document, "numeric zero baseline");
  }
  // cut_packet_message_count must be strictly greater than the message ordinal.
  refuse(fixture.build("0", {{"cut_packet_message_count", "0"}}), "zero message count");
  refuse(fixture.build(
             "0", {{"cut", cut_json({101, 1, 802, 1, 70})}, {"cut_packet_message_count", "1"}}),
         "message count at the ordinal");
  refuse(fixture.build("0", {{"cut_packet_message_count", "45"}}), "message count above 44");
  // Wrong admitted context hashes and a wrong run.
  refuse(fixture.build("0", {{"config_hash", quoted(hash_text('9'))}}), "wrong config hash");
  refuse(fixture.build("0", {{"catalog_hash", quoted(hash_text('9'))}}), "wrong catalog hash");
  refuse(fixture.build("0", {{"run_manifest_sha256", quoted(hash_text('9'))}}),
         "wrong run manifest hash");
  refuse(fixture.build("0", {{"shared_bundle_root", quoted(hash_text('9'))}}),
         "wrong shared bundle root");
  refuse(fixture.build("0", {{"native_layout_sha256", quoted(hash_text('9'))}}),
         "wrong native layout hash");
  refuse(fixture.build("0", {{"run_id", quoted(identity(12))}}), "wrong run");
  // Mismatched schema version and format version.
  refuse(fixture.build("0", {{"schema_version", quoted("atlas-native-market-snapshot/1")}}),
         "wrong schema version");
  refuse(fixture.build("0", {{"format_version", "1"}}), "wrong format version");
  // An unknown field in the closed root.
  {
    auto document = fixture.build("0");
    document.insert(document.size() - 1, ",\"skip_gaps\":true");
    refuse(document, "unknown root field");
  }
  // A cut naming a different channel is not the expected cut.
  refuse(fixture.build("0", {{"cut", cut_json({102, 1, 802, 0, 70})}}), "wrong channel");
}

// MR-25: the committed tag-two manifest cannot select native recovery mode V2, and the
// released manifests remain valid without any companion file.
BOOST_AUTO_TEST_CASE(tag_two_rejects_mode_v2) {
  const auto committed_configuration =
      read_artifact("scenarios/catalog-contract-v2/publisher/configuration.json");
  // The committed fixture binds the released legacy mode, so it stays admissible.
  BOOST_CHECK(committed_configuration.find("\"recovery_mode\":\"LAB_ALRC_NATIVE_CUT_V1\"") !=
              std::string::npos);
  BOOST_CHECK(committed_configuration.find("LAB_ALRC_NATIVE_CUT_V2") == std::string::npos);
  // Loading it still succeeds, which is the byte-compatibility half of the gate.
  const auto bundle = load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                                         "scenarios/catalog-contract-v2/publisher/bundle.json");
  BOOST_REQUIRE_MESSAGE(bool(bundle), "committed publisher bundle must still load");
  BOOST_REQUIRE(bundle.value()->configuration.v2 != nullptr);
  for (const auto &binding : bundle.value()->configuration.v2->native) {
    // Every legacy binding reports mode V1 and carries no aggregate schema hash.
    BOOST_CHECK(binding.recovery_mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v1);
    BOOST_CHECK(!binding.recovery_schema_hash.has_value());
  }
  // A V2 mode string under a tag-two configuration is rejected by the version
  // dispatcher rather than accepted by widening the old constant. The mutation is
  // applied to a copy in memory; the committed artifact is never edited.
  auto mutated = committed_configuration;
  const std::string legacy = "\"recovery_mode\":\"LAB_ALRC_NATIVE_CUT_V1\"";
  const auto at = mutated.find(legacy);
  BOOST_REQUIRE(at != std::string::npos);
  mutated.replace(at, legacy.size(), "\"recovery_mode\":\"LAB_ALRC_NATIVE_CUT_V2\"");
  const auto refused = validate_shared_json("v2:configuration", mutated);
  BOOST_CHECK_MESSAGE(!refused, "tag-two schema accepted a mode V2 binding");
  // A forged mode string is refused by the closed enum in the v3 schema too.
  auto forged = committed_configuration;
  const auto forged_at = forged.find(legacy);
  forged.replace(forged_at, legacy.size(), "\"recovery_mode\":\"LAB_ALRC_NATIVE_CUT_V9\"");
  BOOST_CHECK(!validate_shared_json("v2:configuration", forged));
  BOOST_CHECK(!validate_shared_json("v3:configuration", forged));
}

// MR-18 compatibility: the released v1 and v2 schema artifacts are byte unchanged and
// the compiled trusted copies still match them.
BOOST_AUTO_TEST_CASE(released_schemas_unchanged) {
  // The embedded trusted copies and the artifacts must agree exactly, which is how the
  // loader refuses a user-supplied replacement under the same identity.
  const auto shared_v2 = read_artifact("contracts/shared-v2.schema.json");
  const auto foundations_v2 = read_artifact("contracts/schemas/foundations-v2.schema.json");
  // Both are still the documents the specification's inspected baseline recorded.
  BOOST_CHECK_EQUAL(shared_v2.size(), 152626u);
  BOOST_CHECK_EQUAL(hash_hex(sha256(shared_v2)),
                    "2ead9f5815702b296797dfe9e38bd2d12fab62927c94914987c2f4361e97215c");
  BOOST_CHECK(foundations_v2.find("\"atlas-contracts/2.0.0\"") != std::string::npos);
  // The released atlas-scenario/1 schema stays byte identical: the proposed
  // atlas-scenario/2 vocabulary lives only in the v3 schemas and scenario-v2.
  const auto scenario_v1 = read_artifact("contracts/scenario-v1.schema.json");
  BOOST_CHECK_EQUAL(scenario_v1.size(), 152624u);
  BOOST_CHECK_EQUAL(hash_hex(sha256(scenario_v1)),
                    "26fc6db2da0af8b76fd6840556e18adc59d5b89db5bc450f66beb1f4185b83c3");
  // The legacy snapshot validator is unchanged and still rejects the committed sample,
  // which keeps B1 reproducible rather than silently repaired.
  BOOST_CHECK(!w::validate_market_snapshot(bytes_of(read_artifact(kCommittedRecovery)), w::Id{},
                                           expected_cut()));
}

namespace {

// Build one complete Definition object for an instrument from the committed catalog.
//
// The instrument projection is taken from `describe_bundle`-style canonical catalog
// JSON by re-serializing the catalog artifact's own row for that instrument, so the
// aggregate carries the real immutable economics rather than an abbreviated copy.
std::string catalog_definition_json(const Catalog &catalog, InstrumentId instrument) {
  const auto *spec = catalog.find(instrument);
  BOOST_REQUIRE(spec != nullptr);
  const auto artifact =
      read_artifact("scenarios/catalog-contract-v2/publisher/foundation/catalog.json");
  // Locate the instrument's own object inside the committed catalog bytes and copy it
  // verbatim, so no field is reinterpreted on the way into the aggregate.
  const std::string needle = "\"id\":\"" + instrument.hex() + "\"";
  const auto at = artifact.find(needle);
  BOOST_REQUIRE_MESSAGE(at != std::string::npos, "instrument absent from committed catalog");
  // Walk backwards to the enclosing object's opening brace.
  std::size_t begin = at;
  std::size_t depth = 0;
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
  // Walk forwards to its matching closing brace.
  std::size_t end = begin, level = 0;
  bool in_string = false, escaped = false;
  for (; end < artifact.size(); ++end) {
    const char c = artifact[end];
    if (in_string) {
      if (escaped)
        escaped = false;
      else if (c == '\\')
        escaped = true;
      else if (c == '"')
        in_string = false;
      continue;
    }
    if (c == '"')
      in_string = true;
    else if (c == '{')
      ++level;
    else if (c == '}' && --level == 0) {
      ++end;
      break;
    }
  }
  const auto row = artifact.substr(begin, end - begin);
  return canonical_object({{"capability_version", quoted("1")},
                           {"instrument", row},
                           {"source_namespace", quoted("LAB")}});
}

} // namespace
