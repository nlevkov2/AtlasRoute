// Runs a market and prints its CME packets for tools/test_cme_sbe.py, one JSON object per line:
// {"feed","channel","hex"}, then {"truth": PublicView snapshot}.
#include "gateway_client.hpp"
#include "marketlab/cme_publisher.hpp"
#include "marketlab/public_feeds.hpp"
#include "marketlab/virtual_run.hpp"

#include <fstream>
#include <random>

using namespace marketlab;

int main() {
  const auto &shared = test::shared();
  const auto &catalog = *shared.foundation->catalog;
  const auto file = std::filesystem::temp_directory_path() /
                    ("marketlab_cme_" + std::to_string(std::random_device{}()) + ".json");
  // Halts and reopens one instrument among seeded background trading.
  std::ofstream(file) << R"({"schema_version":"marketlab-scenario/1","background":{"seed":"9"},
    "events":[
    {"time_ns":"300000000","type":"STATE","instrument":"LAB:CL:M01","state":"HALTED"},
    {"time_ns":"500000000","type":"STATE","instrument":"LAB:CL:M01","state":"OPEN"}]})";
  Exchange exchange(shared, ATLAS_SOURCE_DIR "/scenarios/shared/bundle.json", 9, false,
                    load_scenario(file, catalog));
  std::filesystem::remove(file);

  std::uint64_t utc = 1'796'169'600'000'000'000; // 2026-12-02T00:00:00Z
  const auto print = [](const char *feed, std::uint32_t channel, const Packets &packets) {
    for (const auto &p : packets) {
      std::printf("{\"feed\":\"%s\",\"channel\":%u,\"hex\":\"", feed, channel);
      for (const auto byte : p)
        std::printf("%02x", byte);
      std::printf("\"}\n");
    }
  };
  PublicView view(catalog);
  std::map<std::uint32_t, CmePublisher> cme;
  for (auto &[id, endpoint] : exchange.endpoints()) {
    const std::uint32_t channel = channel_binding(shared, id).id.value();
    cme.try_emplace(channel, catalog, channel);
    endpoint.feed = [&, channel](const Packets &packets) {
      for (const auto &p : packets) {
        utc += 1'000;
        view.apply(p, 0);
        auto &publisher = cme.at(channel);
        const auto out = publisher.apply(p, utc);
        print("incremental", channel, out);
      }
    };
  }
  // A mid-run snapshot would need a pause: the run is one call, so take it at the end.
  run_virtual(exchange, shared.configuration.run.bytes(), 1'000'000'000);
  for (const auto &[channel, publisher] : cme) {
    print("definition", channel, publisher.definitions(utc));
    print("snapshot", channel, publisher.snapshot(utc));
  }
  std::printf("{\"truth\":%s}\n", view.snapshot(false).c_str());
  return 0;
}
