// Audited native publisher integration through the production LiveExchange owner.
// Real TCP orders and ALRC recovery share the owner with all thirteen UDP streams.
// Retained observations are inspected by an independent Python byte oracle; this
// executable also proves private fences, fees-only cash, replay and sealed results.
// Engine native decoding remains outside this publisher-only acceptance test.
#include "marketlab/live_exchange.hpp"
#include <chrono>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <thread>

using namespace marketlab;
namespace asio = boost::asio;
namespace wire = atlas::wire;
using Json = nlohmann::json;
namespace {
// Refuse incomplete integration evidence instead of silently omitting an assertion.
void require(bool value, const char *reason) {
  if (!value)
    throw std::runtime_error(reason);
}
// Retain exact physical payloads in a portable observation archive.
std::string hex(std::span<const std::uint8_t> bytes) {
  std::string out;
  for (auto byte : bytes) {
    out += "0123456789abcdef"[byte >> 4];
    out += "0123456789abcdef"[byte & 15];
  }
  return out;
}
// Read one bounded TCP frame, whose first u32 includes the complete frame length.
std::vector<std::uint8_t> read_frame(asio::ip::tcp::socket &socket, bool recovery = false) {
  std::vector<std::uint8_t> bytes(recovery ? 8 : 4);
  asio::read(socket, asio::buffer(bytes));
  const auto offset = recovery ? 4U : 0U;
  std::uint32_t length = 0;
  for (unsigned index = 0; index < 4; ++index)
    length |= std::uint32_t(bytes[offset + index]) << (8 * index);
  require(length >= bytes.size() && length <= 65536, "TCP frame bound");
  const auto first = bytes.size();
  bytes.resize(length);
  asio::read(socket, asio::buffer(bytes.data() + first, length - first));
  return bytes;
}
struct Receiver {
  asio::ip::udp::socket socket;
  atlas::EndpointBinding endpoint;
  std::uint32_t channel;
  std::string kind;
  char path;
  // Bind real manifest destinations before opening the production publisher.
  Receiver(asio::io_context &io, atlas::EndpointBinding binding, std::uint32_t id, std::string feed,
           char side)
      : socket(io, {asio::ip::make_address(binding.address), binding.port}), endpoint(binding),
        channel(id), kind(std::move(feed)), path(side) {
    socket.set_option(asio::socket_base::receive_buffer_size(1024 * 1024));
    socket.non_blocking(true);
  }
  // Drain after the sole owner joins; compare physical receipts to completed sends.
  void drain(std::ofstream &capture, std::uint64_t expected, std::uint64_t &ordinal) {
    std::uint64_t count = 0;
    for (;;) {
      std::vector<std::uint8_t> bytes(65536);
      asio::ip::udp::endpoint from;
      boost::system::error_code error;
      const auto size = socket.receive_from(asio::buffer(bytes), from, 0, error);
      if (error == asio::error::would_block || error == asio::error::try_again)
        break;
      require(!error, "UDP receiver failure");
      bytes.resize(size);
      ++count;
      if (channel < 100) {
        const auto decoded = wire::decode_market(bytes);
        require(bool(decoded) && decoded.frame->channel_id == channel,
                "native bytes reached LAB destination");
      } else {
        capture << Json{{"capture_id", atlas::CommandId::generated(3, 2000000).value().hex()},
                        {"packet_ordinal", std::to_string(++ordinal)},
                        {"address", endpoint.address},
                        {"port", endpoint.port},
                        {"feed", kind},
                        {"hex", hex(bytes)}}
                       .dump()
                << '\n';
      }
    }
    require(count > 0 && count == expected, "physical UDP send/receive mismatch");
  }
};
} // namespace

// Exercise actual audited publisher admission, private execution, all UDP streams,
// native-cut recovery, complete sealing and byte-identical owner-order replay.
int main(int argc, char **argv) {
  try {
    require(argc == 2, "capture destination required");
    const std::filesystem::path base = ATLAS_SOURCE_DIR "/scenarios/catalog-contract-v2/publisher";
    const auto compiled = publisher_capabilities();
    auto manifest = atlas::load_run_manifest(base / "run-manifest.json",
                                             atlas::RunConsumer::simulator_publisher, compiled);
    require(bool(manifest), manifest ? "" : manifest.error().code.c_str());
    require(!atlas::load_run_manifest(base / "run-manifest.json",
                                      atlas::RunConsumer::engine_trading, compiled),
            "publisher granted engine service support");
    const auto loaded = atlas::load_shared_bundle(base / "bundle.json");
    require(bool(loaded), loaded ? "" : loaded.error().code.c_str());
    const auto &shared = *loaded.value();
    auto scenario = load_shared_scenario(base / "scenarios/empty.json", shared, true);
    Exchange exchange(shared, base / "bundle.json", scenario.generator.seed, false, scenario, true,
                      &compiled);
    asio::io_context io, receiver_io, client_io;
    std::vector<std::unique_ptr<Receiver>> receivers;
    for (const auto &stream : shared.configuration.v2->channels) {
      const auto kind = stream.feed_kind == atlas::contracts::FeedKind::definition ? "DEFINITION"
                        : stream.feed_kind == atlas::contracts::FeedKind::snapshot ? "SNAPSHOT"
                                                                                   : "INCREMENTAL";
      receivers.push_back(std::make_unique<Receiver>(receiver_io, stream.path_a,
                                                     stream.channel_id.value(), kind, 'A'));
      receivers.push_back(std::make_unique<Receiver>(receiver_io, stream.path_b,
                                                     stream.channel_id.value(), kind, 'B'));
    }
    const std::string prefix = argv[1];
    InputJournal journal(prefix + ".journal", exchange.identity());
    TruthLog truth(prefix + ".truth");
    auto origin = std::chrono::steady_clock::now();
    const auto clock = [&] {
      return static_cast<SimTime>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - origin)
                                      .count());
    };
    LiveExchange live(io, shared, exchange, clock, &journal, nullptr, &truth, {0, true});
    origin = std::chrono::steady_clock::now();
    live.start();
    std::jthread owner([&] { io.run(); });
    // Destroyed before owner, so an early exit stops io before the join (Apple libc++ lacks
    // std::stop_callback).
    const struct StopIo {
      boost::asio::io_context &io;
      ~StopIo() { io.stop(); }
    } stop_io{io};
    asio::ip::tcp::socket client(client_io);
    client.connect({asio::ip::make_address("127.0.0.1"), live.server(1).port()});
    const auto id = [](std::uint64_t counter) {
      return atlas::CommandId::generated(1, counter).value().bytes();
    };
    const auto send = [&](wire::GatewayPayload payload, std::uint64_t sequence) {
      const auto bytes =
          wire::encode(wire::GatewayFrame{shared.configuration.run.bytes(), sequence ? 1U : 0U,
                                          sequence, 1, std::move(payload)})
              .value();
      asio::write(client, asio::buffer(bytes));
    };
    send(
        wire::Connect{
            id(900), id(901), 0, 0, config_hash(shared).bytes, catalog_hash(shared).bytes, {}},
        0);
    auto ready = wire::decode_gateway(read_frame(client));
    require(bool(ready) && std::holds_alternative<wire::SessionReady>(ready.frame->payload),
            "live handshake");
    const auto instrument = atlas::InstrumentId::generated(1, 3).value();
    send(wire::NewOrder{id(1), id(2), instrument.bytes(), 2, 2, 1, 1, 1, 5, 7000}, 1);
    std::uint64_t groups = 0;
    wire::ChannelCut native_fence{};
    for (;;) {
      const auto response = wire::decode_gateway(read_frame(client));
      require(bool(response), "live private frame");
      require(!std::holds_alternative<wire::Reject>(response.frame->payload), "live IOC rejected");
      if (const auto *fragment = std::get_if<wire::ExecutionFragment>(&response.frame->payload)) {
        auto group = wire::decode_group(fragment->fragment.value);
        require(bool(group) && group.frame->target_quantity == 5 &&
                    group.frame->postings.value.size() == 1 &&
                    group.frame->postings.value[0].position_change == 5 &&
                    group.frame->settlements.value.empty(),
                "live IOC economic group");
        ++groups;
      }
      if (const auto *fence = std::get_if<wire::PublicationFence>(&response.frame->payload)) {
        require(fence->fence.watermarks.value.size() == 2, "dual publication fence cardinality");
        for (const auto &cut : fence->fence.watermarks.value)
          if (cut.channel_id == 101)
            native_fence = cut;
        require(native_fence.packet_sequence > 0, "native private fence missing");
        break;
      }
    }
    require(groups == 1, "dual publication double filled");
    send(wire::AccountSnapshotRequest{id(1000), {}}, 2);
    wire::ChunkAssembly account_chunks(128, 8 * 1024 * 1024);
    for (;;) {
      const auto response = wire::decode_gateway(read_frame(client));
      require(bool(response), "account snapshot frame");
      const auto *chunk = std::get_if<wire::RecoverySnapshotChunk>(&response.frame->payload);
      require(chunk != nullptr && bool(account_chunks.add(chunk->snapshot_id, chunk->chunk_index,
                                                          chunk->chunk_count, chunk->total_hash,
                                                          chunk->content.value)),
              "account snapshot chunk");
      if (account_chunks.complete())
        break;
    }
    const auto account_bytes = account_chunks.complete().value();
    const auto account = Json::parse(account_bytes.begin(), account_bytes.end());
    require(atlas::parse_decimal(account.at("balances")[0].at("amount").get<std::string>(), 8)
                        .value() ==
                    shared.configuration.authoritative.futures_cash.coefficient - 500000000 &&
                account.at("cumulative_fees")[0].at("amount") == "5" &&
                account.at("positions").size() == 1 &&
                account.at("positions")[0].at("steps") == "5",
            "live futures cash/fee/position mismatch");
    client.close();
    // Two real one-second loops must continue their own packet sequence domains.
    std::this_thread::sleep_for(std::chrono::milliseconds(1150));
    asio::ip::tcp::socket recovery(client_io);
    recovery.connect({asio::ip::make_address("127.0.0.1"), live.recovery(101).port()});
    const auto request = wire::encode(wire::RecoveryFrame{shared.configuration.run.bytes(), 101, 1,
                                                          id(999), wire::SnapshotRequest{}})
                             .value();
    asio::write(recovery, asio::buffer(request));
    wire::ChunkAssembly chunks(128, 8 * 1024 * 1024);
    wire::ChannelCut recovery_cut{};
    for (;;) {
      const auto reply = wire::decode_recovery(read_frame(recovery, true));
      require(bool(reply), "live native recovery frame");
      if (const auto *chunk = std::get_if<wire::SnapshotChunk>(&reply.frame->payload))
        require(bool(chunks.add(chunk->snapshot_id, chunk->index, chunk->count, chunk->whole_hash,
                                chunk->content.value)),
                "live native chunk");
      else if (const auto *complete = std::get_if<wire::SnapshotComplete>(&reply.frame->payload)) {
        recovery_cut = complete->cut;
        require(recovery_cut.channel_id == 101 &&
                    recovery_cut.packet_sequence >= native_fence.packet_sequence &&
                    bool(chunks.complete()),
                "live native recovery cut");
        break;
      } else
        throw std::runtime_error("live native recovery refused");
    }
    recovery.close();
    asio::post(io, [&] { live.seal(1000000000, [&] { io.stop(); }); });
    owner.join();
    journal.finish(exchange.digests());
    truth.finish();
    std::ofstream capture(prefix);
    std::uint64_t ordinal = 0;
    for (auto &receiver : receivers) {
      const auto &feed = live.feed(receiver->channel);
      receiver->drain(capture, receiver->path == 'A' ? feed.stats_a().sent : feed.stats_b().sent,
                      ordinal);
    }
    require(bool(capture.flush()), "live capture incomplete");
    auto replay_scenario = load_shared_scenario(base / "scenarios/empty.json", shared, true);
    Exchange replay(shared, base / "bundle.json", replay_scenario.generator.seed, false,
                    replay_scenario, true, &compiled);
    for (const auto &entry : InputJournal::read(prefix + ".journal").entries)
      replay.replay(entry);
    require(replay.digests() == exchange.digests(), "native live replay mismatch");
    auto result = Json::parse(
        live.result({{"JOURNAL", prefix + ".journal"}, {"TRUTH", prefix + ".truth"}}, false));
    require(result.at("success").get<bool>() && result.at("stream_packet_watermarks").size() == 13,
            "native run not complete");
    require(bool(atlas::validate_shared_json("v2:RunResult", result.dump())),
            "v2 run-result shape");
    std::ofstream(prefix + ".result.json") << result.dump(2) << '\n';
    const auto snapshot_bytes = chunks.complete().value();
    std::ofstream(prefix + ".recovery.json")
        << Json{{"cut", recovery_cut.packet_sequence},
                {"snapshot", Json::parse(snapshot_bytes.begin(), snapshot_bytes.end())}}
               .dump(2)
        << '\n';
    std::cout << "PASS audited native live publication, actual IOC/fences/ALRC and owner replay\n";
  } catch (const std::exception &error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
