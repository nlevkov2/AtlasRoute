// Independent engine-side contract probe. Loads the immutable complete bundle,
// resolves a native LAB target and exports an owned command frame. It performs no
// planning, matching, admission or sending; the output is a development artifact.
#include <atlas/wire/codec.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
// Export a native target order for the simulator probe to validate independently.
int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  auto loaded = atlas::load_shared_bundle(argv[1]);
  if (!loaded) {
    std::cerr << loaded.error().code << ':' << loaded.error().path << '\n';
    return 1;
  }
  const auto &f = *loaded.value()->foundation;
  const atlas::InstrumentSpec *target = nullptr;
  for (const auto &i : f.catalog->definitions().instruments)
    if (i.aliases.front() == "LAB:ES:DEC26")
      target = &i;
  if (!target)
    return 1;
  atlas::wire::NewOrder order;
  order.request_id = atlas::CommandId::generated(1, 1).value().bytes();
  order.child_id = atlas::ChildId::generated(1, 2).value().bytes();
  order.instrument_id = target->id.bytes();
  order.catalog_epoch = target->catalog_epoch.value();
  order.definition_version = target->definition_version;
  order.side = 1;
  order.order_type = 1;
  order.tif = 1;
  order.quantity = 2;
  order.limit_price = atlas::parse_decimal("7001", target->pricing.scale).value();
  atlas::wire::GatewayFrame frame{f.configuration.run.bytes(), 1, 1, target->endpoint.value(),
                                  order};
  auto encoded = atlas::wire::encode(frame);
  if (!encoded)
    return 1;
  std::filesystem::create_directories(argv[2]);
  std::ofstream output(std::filesystem::path(argv[2]) / "engine-order.bin", std::ios::binary);
  output.write(reinterpret_cast<const char *>(encoded.value().data()),
               static_cast<std::streamsize>(encoded.value().size()));
  std::cout << "CONTRACT_ONLY engine root=" << atlas::hash_hex(loaded.value()->root)
            << " command_bytes=" << encoded.value().size() << '\n';
  return output ? 0 : 1;
}
