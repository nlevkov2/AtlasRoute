// Native publisher implementation experiments over actual loopback UDP sockets.
// These tests exercise the encoder directly alongside the independent source and
// byte audit; production startup is covered separately by native_live. Observations
// feed a separate Python byte parser/index oracle, including simultaneous rates
// sequence-one feeds with distinct manifest-bound delivery ChannelIds.
//
// Recovery mode V2 is exercised on a shadow publisher fed the same LAB packets as the
// committed mode-V1 rates publisher. No committed manifest selects mode V2, so the
// shadow is bound directly with an owner context built from the admitted bundle
// artifacts; its aggregate is checked against the receiver's own validator, the V1
// output at the same cut, and every request refusal.
#include "marketlab/cme_publisher.hpp"
#include "marketlab/exchange.hpp"
#include "marketlab/md_transport.hpp"
#include <atlas/contracts/native.hpp>
#include <boost/asio.hpp>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <set>
#include <thread>

using namespace marketlab;
namespace asio = boost::asio;
using asio::ip::udp;
namespace {
// Decode native u32 packet sequences at their documented byte-zero position.
std::uint32_t sequence(const std::vector<std::uint8_t> &packet) {
  if (packet.size() < 12)
    throw std::runtime_error("short packet");
  std::uint32_t value = 0;
  for (std::size_t index = 0; index < 4; ++index)
    value |= std::uint32_t(packet[index]) << (8 * index);
  return value;
}
// Convert exact captured bytes without invoking the SBE encoder or schema decoder.
std::string hex(const std::vector<std::uint8_t> &packet) {
  const char *digits = "0123456789abcdef";
  std::string result;
  for (auto byte : packet) {
    result += digits[byte >> 4];
    result += digits[byte & 15];
  }
  return result;
}
// Fail this experiment explicitly instead of omitting a missing observation.
void require(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
// Return one admitted artifact's hash from the shared bundle or its nested foundation.
atlas::wire::Hash artifact_hash(const atlas::SharedContractBundle &shared, std::string_view role) {
  for (const auto &artifact : shared.artifacts)
    if (artifact.role == role)
      return artifact.hash.bytes;
  for (const auto &artifact : shared.foundation->artifacts)
    if (artifact.role == role)
      return artifact.hash.bytes;
  throw std::runtime_error("missing admitted artifact role");
}
// Encode one native snapshot request on `channel`/`epoch` for `run`.
std::vector<std::uint8_t> snapshot_request(const atlas::wire::Id &run, std::uint32_t channel,
                                           std::uint64_t epoch, std::uint64_t counter,
                                           atlas::wire::SnapshotRequest request = {}) {
  const auto encoded = atlas::wire::encode(atlas::wire::RecoveryFrame{
      run, channel, epoch, atlas::CommandId::generated(1, counter).value().bytes(),
      std::move(request)});
  require(bool(encoded), "recovery request encoding");
  return encoded.value();
}
// Compare two complete-event cuts field by field (the wire type has no equality).
bool same_cut(const atlas::wire::ChannelCut &a, const atlas::wire::ChannelCut &b) {
  return a.channel_id == b.channel_id && a.channel_epoch == b.channel_epoch &&
         a.packet_sequence == b.packet_sequence && a.message_ordinal == b.message_ordinal &&
         a.event_ordinal == b.event_ordinal;
}
// Return the single reject reason in `replies`, refusing any other reply shape.
std::uint16_t single_reject(const std::vector<std::vector<std::uint8_t>> &replies) {
  require(replies.size() == 1, "expected exactly one recovery reply");
  const auto decoded = atlas::wire::decode_recovery(replies.front());
  require(bool(decoded), "recovery reply decode");
  const auto *reject = std::get_if<atlas::wire::RecoveryReject>(&decoded.frame->payload);
  require(reject != nullptr, "expected a recovery reject");
  return reject->reason;
}
// Reassemble a chunked ALRC reply, checking its whole hash and returning the content and
// the Complete frame's cut.
std::pair<std::string, atlas::wire::ChannelCut>
reassemble(const std::vector<std::vector<std::uint8_t>> &replies) {
  std::string content;
  atlas::wire::Hash hash{};
  for (const auto &reply : replies) {
    const auto decoded = atlas::wire::decode_recovery(reply);
    require(bool(decoded), "recovery reply decode");
    if (const auto *chunk = std::get_if<atlas::wire::SnapshotChunk>(&decoded.frame->payload)) {
      content.append(reinterpret_cast<const char *>(chunk->content.value.data()),
                     chunk->content.value.size());
      hash = chunk->whole_hash;
    } else if (const auto *complete =
                   std::get_if<atlas::wire::SnapshotComplete>(&decoded.frame->payload)) {
      require(complete->whole_hash == hash && atlas::sha256(content).bytes == hash,
              "recovery whole-content hash");
      return {content, complete->cut};
    } else
      throw std::runtime_error("recovery refused");
  }
  throw std::runtime_error("recovery reply had no Complete frame");
}
struct Receiver {
  udp::socket socket;
  atlas::EndpointBinding endpoint;
  std::string feed;
  // Bind each actual manifest flow before any publisher enqueues packets.
  Receiver(asio::io_context &io, atlas::EndpointBinding binding, std::string kind)
      : socket(io, udp::endpoint(asio::ip::make_address(binding.address), binding.port)),
        endpoint(std::move(binding)), feed(std::move(kind)) {
    socket.non_blocking(true);
  }
  // Collect exactly the known enqueued physical observations after io_context drain.
  void read(std::ofstream &output, std::size_t count, std::uint64_t &ordinal) {
    for (std::size_t index = 0; index < count; ++index) {
      std::vector<std::uint8_t> packet(1421);
      udp::endpoint from;
      boost::system::error_code error;
      const auto size = socket.receive_from(asio::buffer(packet), from, 0, error);
      require(!error, "missing actual UDP observation");
      packet.resize(size);
      output << nlohmann::json{{"capture_id",
                                atlas::id_hex(
                                    atlas::CommandId::generated(3, 1000000).value().bytes())},
                               {"packet_ordinal", std::to_string(++ordinal)},
                               {"address", endpoint.address},
                               {"port", endpoint.port},
                               {"feed", feed},
                               {"hex", hex(packet)}}
                    .dump()
             << '\n';
    }
  }
};
} // namespace
namespace marketlab {
namespace wire = atlas::wire;
// Reach real counter guards at their terminal values; normal runtime callers have
// no counter-reset API. All attempts must refuse before returning any packet.
struct CmeSequenceBoundaryTest {
  // Cover independent auxiliary, incremental, instrument and event sequence domains.
  static void verify(CmePublisher &publisher, const wire::Id &run) {
    const auto refuses = [](auto action) {
      bool rejected = false;
      try {
        action();
      } catch (const std::overflow_error &) {
        rejected = true;
      }
      require(rejected, "native sequence boundary accepted");
    };
    publisher.definition_sequence_ = UINT32_MAX;
    refuses([&] { publisher.definitions(1); });
    require(publisher.definition_sequence_ == UINT32_MAX, "definition sequence wrapped");
    publisher.snapshot_sequence_ = UINT32_MAX;
    refuses([&] { publisher.snapshot(1); });
    require(publisher.snapshot_sequence_ == UINT32_MAX, "snapshot sequence wrapped");
    const auto instrument = atlas::InstrumentId::generated(1, 30).value();
    wire::Trade trade;
    trade.instrument_id = instrument.bytes();
    trade.definition_version = 2;
    trade.instrument_sequence = 1;
    trade.trade_id = atlas::CommandId::generated(1, 50000).value().bytes();
    trade.price = 700000;
    trade.quantity = 1;
    trade.quantity_domain = trade.volume_role = 1;
    const auto packet =
        wire::encode(wire::MarketDatagram{run, 3, 1, 1, {{1, trade}, {2, wire::EventEnd{1, 2}}}})
            .value();
    publisher.sequence_ = UINT32_MAX;
    refuses([&] { publisher.apply(packet, 1); });
    require(publisher.sequence_ == UINT32_MAX, "incremental sequence wrapped");
    publisher.sequence_ = 0;
    auto &instrument_sequence = publisher.instruments_.at(instrument.bytes()).sequence;
    instrument_sequence = UINT32_MAX;
    refuses([&] { publisher.apply(packet, 1); });
    require(instrument_sequence == UINT32_MAX, "instrument report sequence wrapped");
    instrument_sequence = 0;
    publisher.cut_.event_ordinal = UINT64_MAX;
    refuses([&] { publisher.apply(packet, 1); });
    require(publisher.cut_.event_ordinal == UINT64_MAX, "event ordinal wrapped");
    require(publisher.sequence_ == 0, "exhausted event advanced packet sequence");
  }
};
} // namespace marketlab
// Exercise independent stream sequences, complete-event recovery, A/B bytes and capacity failure.
int main(int argc, char **argv) {
  try {
    if (argc != 2)
      return 2;
    auto loaded =
        atlas::load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json");
    require(bool(loaded), "bundle admission failed");
    const auto &shared = *loaded.value();
    auto scenario = load_shared_scenario(
        ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/scenarios/empty.json", shared, false);
    Exchange exchange(shared, ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/bundle.json",
                      scenario.generator.seed, false, scenario);
    asio::io_context io;
    std::ofstream output(argv[1]);
    require(bool(output), "cannot retain capture");
    auto budget = std::make_shared<FeedBudget>();
    std::map<std::uint32_t, std::unique_ptr<CmePublisher>> publishers;
    std::map<std::uint32_t, std::unique_ptr<ABFeed>> feeds;
    std::map<std::uint32_t, std::pair<std::unique_ptr<Receiver>, std::unique_ptr<Receiver>>>
        receivers;
    std::map<std::uint32_t, std::size_t> expected;
    std::uint64_t capture_ordinal = 0;
    for (const auto &binding : shared.configuration.v2->native) {
      const auto key = binding.incremental.value();
      publishers[key] = std::make_unique<CmePublisher>(
          *shared.foundation->catalog, binding.source.value(),
          // The committed fixture binds the released legacy recovery mode, so this
          // publisher keeps its byte-identical mode-V1 output and needs no owner
          // context. Every committed channel is at epoch 1.
          CmePublisher::Options{.incremental_channel = key,
                                .allowlist = binding.instruments,
                                .matching_policies = scenario.native.matching_policies,
                                .implied_depth = scenario.native.depth,
                                .epoch = 1,
                                .recovery_mode =
                                    atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v1,
                                .owner = std::nullopt});
      for (const auto &stream : shared.configuration.v2->channels)
        if (stream.incremental_channel_id == binding.incremental) {
          const auto number = stream.channel_id.value();
          const auto kind =
              stream.feed_kind == atlas::contracts::FeedKind::definition ? "DEFINITION"
              : stream.feed_kind == atlas::contracts::FeedKind::snapshot ? "SNAPSHOT"
                                                                         : "INCREMENTAL";
          receivers[number] = {std::make_unique<Receiver>(io, stream.path_a, kind),
                               std::make_unique<Receiver>(io, stream.path_b, kind)};
          feeds[number] = std::make_unique<ABFeed>(
              io, FeedPath{{asio::ip::make_address(stream.path_a.address), stream.path_a.port}},
              FeedPath{{asio::ip::make_address(stream.path_b.address), stream.path_b.port}},
              Rng(1, 2, number), Rng(3, 4, number), budget);
        }
      auto &endpoint = exchange.endpoints().at(binding.source.value());
      endpoint.feed = [&, key](const Packets &packets) {
        for (const auto &packet : packets) {
          const auto native = publishers.at(key)->apply(packet, 1796169600000000000ULL);
          expected[key] += native.size();
          feeds.at(key)->send(native);
        }
      };
    }
    // Mode-V2 shadow of the rates owner. Its owner context comes only from admitted
    // artifacts: this v2 bundle carries no SOURCE_RUN_MANIFEST, so the run manifest hash
    // is this test's own input (scenario_v3_test covers the bundle-carried path).
    const auto &rates_binding = shared.configuration.v2->native.back();
    const auto rates_key = rates_binding.incremental.value();
    const auto manifest_epoch = [&](atlas::ChannelId channel) {
      for (const auto &c : shared.configuration.channels)
        if (c.id == channel)
          return c.epoch.value();
      throw std::runtime_error("channel not in the manifest");
    };
    CmePublisher::OwnerContext native_owner;
    native_owner.run_id = shared.configuration.run.bytes();
    native_owner.owner_channel_id = rates_key;
    native_owner.channel_epoch = manifest_epoch(rates_binding.incremental);
    native_owner.source_lab_channel_id = rates_binding.source.value();
    native_owner.source_lab_epoch = manifest_epoch(rates_binding.source);
    native_owner.config_hash = artifact_hash(shared, "CONFIGURATION");
    native_owner.catalog_hash = artifact_hash(shared, "CATALOG");
    native_owner.native_layout_sha256 = artifact_hash(shared, "NATIVE_LAYOUT");
    native_owner.shared_bundle_root = shared.root.bytes;
    {
      std::ifstream manifest(ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/run-manifest.json",
                             std::ios::binary);
      require(bool(manifest), "run manifest unreadable");
      const std::string bytes{std::istreambuf_iterator<char>(manifest), {}};
      native_owner.run_manifest_sha256 = atlas::sha256(bytes).bytes;
    }
    const auto v2_options = [&](CmePublisher::OwnerContext context, std::uint64_t epoch) {
      return CmePublisher::Options{.incremental_channel = rates_key,
                                   .allowlist = rates_binding.instruments,
                                   .matching_policies = scenario.native.matching_policies,
                                   .implied_depth = scenario.native.depth,
                                   .epoch = epoch,
                                   .recovery_mode =
                                       atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v2,
                                   .owner = std::move(context)};
    };
    // Construction refuses a mode-V2 publisher without its native_owner context, with an
    // native_owner on another channel, or whose native_owner epoch disagrees with the manifest
    // epoch.
    const auto refuses_construction = [&](CmePublisher::Options options, const char *what) {
      bool refused = false;
      try {
        CmePublisher probe(*shared.foundation->catalog, rates_binding.source.value(),
                           std::move(options));
      } catch (const std::invalid_argument &) {
        refused = true;
      }
      require(refused, what);
    };
    {
      auto missing = v2_options(native_owner, native_owner.channel_epoch);
      missing.owner.reset();
      refuses_construction(std::move(missing), "mode V2 accepted no native_owner context");
      auto elsewhere = native_owner;
      elsewhere.owner_channel_id = rates_key + 1;
      refuses_construction(v2_options(elsewhere, native_owner.channel_epoch),
                           "mode V2 accepted an native_owner on another channel");
      refuses_construction(v2_options(native_owner, native_owner.channel_epoch + 1),
                           "mode V2 accepted an native_owner epoch unlike the manifest epoch");
    }
    CmePublisher shadow(*shared.foundation->catalog, rates_binding.source.value(),
                        v2_options(native_owner, native_owner.channel_epoch));
    {
      auto &source = exchange.endpoints().at(rates_binding.source.value());
      auto committed = std::move(source.feed);
      source.feed = [&shadow, committed](const Packets &packets) {
        for (const auto &packet : packets)
          shadow.apply(packet, 1796169600000000000ULL);
        committed(packets);
      };
    }
    // Before any event the native cut does not exist, so recovery is refused.
    require(single_reject(shadow.recover(
                snapshot_request(native_owner.run_id, rates_key, native_owner.channel_epoch, 80),
                *exchange.endpoints().at(rates_binding.source.value()).publisher)) ==
                static_cast<std::uint16_t>(atlas::wire::ReasonCode::session_not_ready_value),
            "mode V2 answered before its native cut existed");
    exchange.open(0);
    for (const auto &binding : shared.configuration.v2->native) {
      auto &publisher = *publishers.at(binding.incremental.value());
      auto definitions = publisher.definitions(1796169600000000000ULL);
      auto snapshots = publisher.snapshot(1796169600000000000ULL);
      require(!definitions.empty() && !snapshots.empty() && sequence(definitions.front()) == 1 &&
                  sequence(snapshots.front()) == 1,
              "first auxiliary sequence");
      auto second_definitions = publisher.definitions(1796169601000000000ULL);
      auto second_snapshots = publisher.snapshot(1796169601000000000ULL);
      require(sequence(second_definitions.front()) == sequence(definitions.back()) + 1 &&
                  sequence(second_snapshots.front()) == sequence(snapshots.back()) + 1,
              "auxiliary sequence restarted");
      definitions.insert(definitions.end(), second_definitions.begin(), second_definitions.end());
      snapshots.insert(snapshots.end(), second_snapshots.begin(), second_snapshots.end());
      expected[binding.definition.value()] += definitions.size();
      feeds.at(binding.definition.value())->send(definitions);
      expected[binding.snapshot.value()] += snapshots.size();
      feeds.at(binding.snapshot.value())->send(snapshots);
      atlas::wire::RecoveryFrame request{
          shared.configuration.run.bytes(), binding.incremental.value(), 1,
          atlas::CommandId::generated(1, 88).value().bytes(), atlas::wire::SnapshotRequest{}};
      const auto encoded = atlas::wire::encode(request);
      require(bool(encoded), "recovery request");
      const auto recovered = publisher.recover(
          encoded.value(), *exchange.endpoints().at(binding.source.value()).publisher);
      require(!recovered.empty(), "native recovery omitted");
      const auto last = atlas::wire::decode_recovery(recovered.back());
      require(bool(last), "native recovery decode");
      const auto *complete = std::get_if<atlas::wire::SnapshotComplete>(&last.frame->payload);
      require(complete && complete->cut.channel_id == binding.incremental.value() &&
                  complete->cut.packet_sequence == publisher.cut().packet_sequence,
              "native recovery cut mismatch");
    }
    // Mode V2 at the same owner boundary as the committed V1 rates publisher.
    {
      auto &source = *exchange.endpoints().at(rates_binding.source.value()).publisher;
      auto &legacy = *publishers.at(rates_key);
      require(same_cut(shadow.cut(), legacy.cut()), "shadow and V1 publisher at different cuts");
      require(shadow.cut().channel_id == rates_key &&
                  shadow.cut().channel_epoch == native_owner.channel_epoch,
              "mode V2 cut is not the native owner's channel and epoch");
      const auto [content, cut] = reassemble(shadow.recover(
          snapshot_request(native_owner.run_id, rates_key, native_owner.channel_epoch, 81),
          source));
      require(same_cut(cut, shadow.cut()), "mode V2 Complete cut is not the native cut");
      // The receiver's own validator, with the admission context a receiver would hold.
      atlas::wire::NativeSnapshotContext context;
      context.run_id = native_owner.run_id;
      context.config_hash = native_owner.config_hash;
      context.catalog_hash = native_owner.catalog_hash;
      context.run_manifest_sha256 = native_owner.run_manifest_sha256;
      context.shared_bundle_root = native_owner.shared_bundle_root;
      context.native_layout_sha256 = native_owner.native_layout_sha256;
      const std::span<const std::uint8_t> view{
          reinterpret_cast<const std::uint8_t *>(content.data()), content.size()};
      const auto validated = atlas::wire::validate_native_market_snapshot(view, context, cut);
      require(bool(validated), "receiver validator rejected the mode V2 aggregate");
      // A receiver bound to another run manifest rejects it: the hash is really checked.
      auto foreign_context = context;
      foreign_context.run_manifest_sha256[0] ^= 1;
      require(!atlas::wire::validate_native_market_snapshot(view, foreign_context, cut),
              "mode V2 aggregate accepted under another run manifest");

      const auto aggregate = nlohmann::json::parse(content);
      require(aggregate.at("schema_version") == "atlas-native-market-snapshot/2" &&
                  aggregate.at("format_version") == 2 && !aggregate.contains("instrument_cuts"),
              "mode V2 aggregate version or legacy cuts");
      require(aggregate.at("run_id") == atlas::id_hex(native_owner.run_id) &&
                  aggregate.at("run_manifest_sha256") ==
                      atlas::hash_hex({native_owner.run_manifest_sha256}) &&
                  aggregate.at("config_hash") == atlas::hash_hex({native_owner.config_hash}) &&
                  aggregate.at("catalog_hash") == atlas::hash_hex({native_owner.catalog_hash}) &&
                  aggregate.at("shared_bundle_root") ==
                      atlas::hash_hex({native_owner.shared_bundle_root}) &&
                  aggregate.at("native_layout_sha256") ==
                      atlas::hash_hex({native_owner.native_layout_sha256}),
              "mode V2 owner metadata");
      require(aggregate.at("cut_packet_message_count") == cut.message_ordinal + 1,
              "mode V2 cut packet message count");
      // One baseline, definition and status per allowlisted instrument, in ID order.
      const auto &baselines = aggregate.at("native_report_baselines");
      require(baselines.size() == rates_binding.instruments.size() &&
                  aggregate.at("definitions").size() == baselines.size() &&
                  aggregate.at("states").size() == baselines.size(),
              "mode V2 scope is not the full allowlist");
      // Per-instrument baselines equal the V1 output's sequences at the same cut,
      // including the untouched zeros V1 cannot express validly.
      const auto v1 = nlohmann::json::parse(
          reassemble(legacy.recover(snapshot_request(native_owner.run_id, rates_key,
                                                     native_owner.channel_epoch, 82),
                                    source))
              .first);
      std::map<std::string, std::string> v1_sequences;
      for (const auto &row : v1.at("instrument_cuts"))
        v1_sequences.emplace(row.at("instrument_id"), row.at("instrument_sequence"));
      std::size_t zeros = 0;
      std::string previous;
      for (const auto &row : baselines) {
        const auto id = row.at("instrument_id").get<std::string>();
        require(previous < id, "mode V2 baselines out of InstrumentId order");
        previous = id;
        require(v1_sequences.contains(id) &&
                    v1_sequences.at(id) == row.at("last_report_sequence").get<std::string>(),
                "mode V2 baseline differs from V1 at the same cut");
        if (row.at("last_report_sequence") == "0") {
          ++zeros;
          for (const char *name : {"direct_depth", "implied_depth"})
            for (const auto &level : aggregate.at(name))
              require(level.at("instrument_id") != id, "NEVER_UPDATED instrument carries depth");
        }
      }
      require(zeros > 0, "the empty scenario left no NEVER_UPDATED instrument to check");

      // Refusals. Another run on this channel and epoch: one explicit config reject.
      require(single_reject(shadow.recover(
                  snapshot_request(atlas::CommandId::generated(1, 777).value().bytes(), rates_key,
                                   native_owner.channel_epoch, 83),
                  source)) ==
                  static_cast<std::uint16_t>(atlas::wire::ReasonCode::config_mismatch_value),
              "mode V2 wrong run not refused");
      // Another epoch or channel is not addressed to this owner: no reply.
      require(shadow
                  .recover(snapshot_request(native_owner.run_id, rates_key,
                                            native_owner.channel_epoch + 1, 84),
                           source)
                  .empty(),
              "mode V2 answered a wrong-epoch request");
      require(shadow
                  .recover(snapshot_request(native_owner.run_id, rates_key + 1,
                                            native_owner.channel_epoch, 85),
                           source)
                  .empty(),
              "mode V2 answered a wrong-channel request");
      // A cut in the future, and an instrument outside the allowlist, are incompatible.
      atlas::wire::SnapshotRequest future;
      future.after_cut = cut;
      future.after_cut->event_ordinal = cut.event_ordinal + 1;
      require(single_reject(shadow.recover(snapshot_request(native_owner.run_id, rates_key,
                                                            native_owner.channel_epoch, 86, future),
                                           source)) ==
                  static_cast<std::uint16_t>(atlas::wire::ReasonCode::session_not_ready_value),
              "mode V2 accepted a future cut");
      atlas::wire::SnapshotRequest outside;
      outside.scope.value.push_back(atlas::InstrumentId::generated(1, 999).value().bytes());
      require(
          single_reject(shadow.recover(snapshot_request(native_owner.run_id, rates_key,
                                                        native_owner.channel_epoch, 87, outside),
                                       source)) ==
              static_cast<std::uint16_t>(atlas::wire::ReasonCode::unsupported_definition_value),
          "mode V2 accepted an instrument outside its allowlist");
      // A source whose LAB identity differs from the admitted owner context.
      for (auto &[id, endpoint] : exchange.endpoints())
        if (id != rates_binding.source.value()) {
          require(single_reject(shadow.recover(snapshot_request(native_owner.run_id, rates_key,
                                                                native_owner.channel_epoch, 88),
                                               *endpoint.publisher)) ==
                      static_cast<std::uint16_t>(atlas::wire::ReasonCode::config_mismatch_value),
                  "mode V2 delegated to a source unlike its admitted owner");
          break;
        }
    }
    io.run();
    require(budget->pending_packets == 0 && budget->pending_bytes == 0, "feed budget leaked");
    // Read sequence-one packets from all three rates feeds in interleaved
    // receive order, preserving the actual UDP bytes rather than rewriting IDs.
    for (const auto number : {103U, 203U, 303U}) {
      receivers.at(number).first->read(output, 1, capture_ordinal);
      receivers.at(number).second->read(output, 1, capture_ordinal);
      --expected[number];
    }
    for (auto &[number, pair] : receivers) {
      pair.first->read(output, expected[number], capture_ordinal);
      pair.second->read(output, expected[number], capture_ordinal);
    }
    require(bool(output.flush()), "incomplete capture");
    // Exercise native-cut ALRC recovery through an actual TCP listener, using
    // unchanged wire framing and the same complete-event native snapshot owner.
    io.restart();
    const auto &rates = shared.configuration.v2->native.back();
    // A request naming another run is refused, not answered with an empty source snapshot that
    // used to end the live run.
    {
      const auto foreign =
          atlas::wire::encode(
              atlas::wire::RecoveryFrame{atlas::CommandId::generated(1, 777).value().bytes(), 103,
                                         1, atlas::CommandId::generated(1, 998).value().bytes(),
                                         atlas::wire::SnapshotRequest{}})
              .value();
      const auto replies =
          publishers.at(rates.incremental.value())
              ->recover(foreign, *exchange.endpoints().at(rates.source.value()).publisher);
      require(replies.size() == 1, "foreign-run recovery reply count");
      const auto decoded = atlas::wire::decode_recovery(replies[0]);
      require(bool(decoded) &&
                  std::holds_alternative<atlas::wire::RecoveryReject>(decoded.frame->payload),
              "foreign-run recovery must be refused");
    }
    RecoveryServer recovery(
        io, {asio::ip::make_address("127.0.0.1"), 0}, [&](std::span<const std::uint8_t> bytes) {
          return publishers.at(rates.incremental.value())
              ->recover(bytes, *exchange.endpoints().at(rates.source.value()).publisher);
        });
    recovery.start();
    std::jthread owner([&] { io.run(); });
    // Destroyed before owner, so an early exit stops io before the join (Apple libc++ lacks
    // std::stop_callback).
    const struct StopIo {
      boost::asio::io_context &io;
      ~StopIo() { io.stop(); }
    } stop_io{io};
    asio::io_context client_io;
    asio::ip::tcp::socket client(client_io);
    client.connect({asio::ip::make_address("127.0.0.1"), recovery.port()});
    const auto request =
        atlas::wire::encode(
            atlas::wire::RecoveryFrame{shared.configuration.run.bytes(), 103, 1,
                                       atlas::CommandId::generated(1, 999).value().bytes(),
                                       atlas::wire::SnapshotRequest{}})
            .value();
    asio::write(client, asio::buffer(request));
    std::string recovered_json;
    atlas::wire::Hash expected_hash{};
    for (;;) {
      std::vector<std::uint8_t> bytes(8);
      asio::read(client, asio::buffer(bytes));
      std::uint32_t length = 0;
      for (std::size_t index = 0; index < 4; ++index)
        length |= std::uint32_t(bytes[4 + index]) << (8 * index);
      require(length >= 56 && length <= 65536, "ALRC TCP length");
      bytes.resize(length);
      asio::read(client, asio::buffer(bytes.data() + 8, bytes.size() - 8));
      auto decoded = atlas::wire::decode_recovery(bytes);
      require(bool(decoded), "ALRC TCP frame invalid");
      if (const auto *chunk = std::get_if<atlas::wire::SnapshotChunk>(&decoded.frame->payload)) {
        recovered_json.append(reinterpret_cast<const char *>(chunk->content.value.data()),
                              chunk->content.value.size());
        expected_hash = chunk->whole_hash;
      } else if (const auto *complete =
                     std::get_if<atlas::wire::SnapshotComplete>(&decoded.frame->payload)) {
        require(complete->cut.channel_id == 103 && complete->whole_hash == expected_hash,
                "ALRC native completion");
        break;
      } else
        throw std::runtime_error("ALRC native recovery refused");
    }
    require(atlas::sha256(recovered_json).bytes == expected_hash, "ALRC whole content hash");
    asio::post(io, [&] {
      recovery.stop();
      io.stop();
    });
    owner.join();
    client.close(); // release the ALRC peer before restarting its io_context
    // A genuine asynchronous UDP send failure remains counted through completion.
    io.restart();
    ABFeed invalid(io, FeedPath{{asio::ip::make_address("127.0.0.1"), 0}},
                   FeedPath{{asio::ip::make_address("127.0.0.1"), 0}}, Rng(1, 2), Rng(3, 4),
                   budget);
    invalid.send({std::vector<std::uint8_t>(12)});
    io.run();
    require(invalid.stats_a().failed == 1 && invalid.stats_b().failed == 1 &&
                budget->pending_packets == 0,
            "send failure not counted");
    // Admission exhaustion is explicit and creates no half-enqueued A/B pair.
    budget->packet_limit = 1;
    bool exhausted = false;
    try {
      feeds.begin()->second->send({std::vector<std::uint8_t>(12)});
    } catch (const std::runtime_error &) {
      exhausted = true;
    }
    require(exhausted && budget->exhausted == 1 && budget->pending_packets == 0,
            "feed exhaustion not atomic");
    // Shared bytes are charged once even though the two path deliveries count twice.
    budget->packet_limit = 2;
    budget->byte_limit = 11;
    exhausted = false;
    try {
      feeds.begin()->second->send({std::vector<std::uint8_t>(12)});
    } catch (const std::runtime_error &) {
      exhausted = true;
    }
    require(exhausted && budget->exhausted == 2 && budget->pending_packets == 0 &&
                budget->pending_bytes == 0,
            "feed byte exhaustion not atomic");
    budget->byte_limit = 12;
    feeds.begin()->second->send({std::vector<std::uint8_t>(12)});
    require(budget->pending_packets == 2 && budget->pending_bytes == 12,
            "A/B shared byte accounting");
    io.restart();
    io.run();
    require(budget->pending_packets == 0 && budget->pending_bytes == 0,
            "A/B capacity not released");
    // One source event with sixty trades must buffer every intermediate input
    // and publish multiple packets with exactly one final event-end marker.
    const auto instrument = atlas::InstrumentId::generated(1, 30).value();
    CmePublisher multi(
        *shared.foundation->catalog, 3,
        CmePublisher::Options{.incremental_channel = 103,
                              .allowlist = {instrument},
                              .matching_policies = {},
                              .implied_depth = 1,
                              .epoch = 1,
                              .recovery_mode =
                                  atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v1,
                              .owner = std::nullopt});
    for (std::uint64_t index = 1; index <= 60; ++index) {
      atlas::wire::Trade trade;
      trade.instrument_id = instrument.bytes();
      trade.definition_version = 2;
      trade.instrument_sequence = index;
      trade.trade_id = atlas::CommandId::generated(1, index).value().bytes();
      trade.price = 7000;
      trade.quantity = 1;
      trade.quantity_domain = 1;
      trade.volume_role = 1;
      const auto source =
          atlas::wire::encode(atlas::wire::MarketDatagram{
                                  shared.configuration.run.bytes(), 3, 1, index, {{1, trade}}})
              .value();
      require(multi.apply(source, 1796169600000000000ULL).empty(),
              "native intermediate event escaped");
    }
    const auto end =
        atlas::wire::encode(
            atlas::wire::MarketDatagram{
                shared.configuration.run.bytes(), 3, 1, 61, {{1, atlas::wire::EventEnd{60, 2}}}})
            .value();
    const auto complete = multi.apply(end, 1796169600000000000ULL);
    require(complete.size() >= 2, "event did not span packets");
    require(multi.apply(end, 1796169600000000000ULL).empty(),
            "duplicate event-end created a commit");
    nlohmann::json event = nlohmann::json::array();
    for (const auto &packet : complete)
      event.push_back(hex(packet));
    std::ofstream(std::string(argv[1]) + ".event.json") << event.dump();
    CmeSequenceBoundaryTest::verify(*publishers.at(103), shared.configuration.run.bytes());
    std::cout << "PASS direct native socket implementation checks; production admission is "
                 "verified separately\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
