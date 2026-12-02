// Independent simulator-side consumer of engine fixture bytes. Validates catalog,
// endpoint, units and TIF, then serializes a prescribed economic-group fixture. No
// matcher or authoritative execution service is implemented by this probe.
#include <atlas/wire/codec.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
// Consume the engine artifact and export a separate typed report-group artifact.
int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  auto loaded = atlas::load_shared_bundle(argv[1]);
  if (!loaded)
    return 1;
  std::ifstream input(std::filesystem::path(argv[2]) / "engine-order.bin", std::ios::binary);
  atlas::wire::Bytes bytes{std::istreambuf_iterator<char>(input), {}};
  auto decoded = atlas::wire::decode_gateway(bytes);
  if (!decoded)
    return 1;
  auto *order = std::get_if<atlas::wire::NewOrder>(&decoded.frame->payload);
  if (!order || !atlas::wire::validate_order(*order, decoded.frame->endpoint_id,
                                             *loaded.value()->foundation->catalog))
    return 1;
  // Wrong-owner rejection is separate from the identical directional sequence value.
  if (atlas::wire::validate_order(*order, 1, *loaded.value()->foundation->catalog))
    return 1;
  auto key = atlas::InstrumentId::parse(atlas::id_hex(order->instrument_id));
  const auto *spec = loaded.value()->foundation->catalog->find(key.value());
  atlas::wire::EconomicGroup group;
  group.execution_id = atlas::ExecutionId::generated(2, 1).value().bytes();
  group.child_id = order->child_id;
  group.group_version = 1;
  group.instrument_id = order->instrument_id;
  group.target_quantity = 2;
  group.target_price = atlas::from_scaled(order->limit_price, spec->pricing.scale).value();
  group.cumulative_target_quantity = 2;
  group.target_leaves = 0;
  group.postings.value.push_back(
      {order->instrument_id, 2, group.target_price, spec->direct_allocation.value()});
  group.views.value.push_back(
      {0, order->instrument_id, 2, group.target_price, spec->direct_allocation.value(), 1});
  auto body = atlas::wire::encode(group);
  if (!body)
    return 1;
  atlas::wire::ExecutionFragment fragment;
  fragment.report_id = atlas::CommandId::generated(2, 2).value().bytes();
  fragment.child_id = order->child_id;
  fragment.execution_id = group.execution_id;
  fragment.group_version = 1;
  fragment.fragment_count = 1;
  fragment.group_hash =
      atlas::sha256({reinterpret_cast<const char *>(body.value().data()), body.value().size()})
          .bytes;
  fragment.fragment.value = body.value();
  auto frame = *decoded.frame;
  frame.wire_sequence = 1;
  frame.payload = fragment;
  auto encoded = atlas::wire::encode(frame);
  if (!encoded)
    return 1;
  std::ofstream output(std::filesystem::path(argv[2]) / "simulator-report.bin", std::ios::binary);
  output.write(reinterpret_cast<const char *>(encoded.value().data()),
               static_cast<std::streamsize>(encoded.value().size()));
  std::cout << "CONTRACT_ONLY simulator root=" << atlas::hash_hex(loaded.value()->root)
            << " posting_rows=1 nonposting_views=1\n";
  return output ? 0 : 1;
}
