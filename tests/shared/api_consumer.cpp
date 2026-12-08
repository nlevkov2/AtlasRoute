// Independent API/data consumer: verifies a complete economic fixture, normalizes
// a parent request and checks immutable snapshot/resume cuts. This is a projection
// probe without an HTTP listener, idempotency reducer or financial ledger.
#include <atlas/contracts/api.hpp>
#include <atlas/wire/codec.hpp>
#include <filesystem>
#include <fstream>
#include <iostream>
// Validate simulator report bytes and print the typed API command's semantic digest.
int main(int argc, char **argv) {
  if (argc != 3)
    return 2;
  auto loaded = atlas::load_shared_bundle(argv[1]);
  if (!loaded)
    return 1;
  std::ifstream input(std::filesystem::path(argv[2]) / "simulator-report.bin", std::ios::binary);
  atlas::wire::Bytes bytes{std::istreambuf_iterator<char>(input), {}};
  auto decoded = atlas::wire::decode_gateway(bytes);
  if (!decoded)
    return 1;
  auto *fragment = std::get_if<atlas::wire::ExecutionFragment>(&decoded.frame->payload);
  if (!fragment)
    return 1;
  atlas::wire::ChunkAssembly assembly(64, 1048576);
  if (!assembly.add(fragment->execution_id, fragment->fragment_index, fragment->fragment_count,
                    fragment->group_hash, fragment->fragment.value))
    return 1;
  auto content = assembly.complete();
  if (!content)
    return 1;
  auto group = atlas::wire::decode_group(content.value());
  if (!group || group.frame->postings.value.size() != 1 || group.frame->views.value.size() != 1)
    return 1;
  const auto request_path = std::filesystem::path(argv[1]).parent_path() / "api-request.json";
  std::ifstream file(request_path);
  std::string request{std::istreambuf_iterator<char>(file), {}};
  const auto &f = *loaded.value()->foundation;
  atlas::contracts::ApiContext context;
  context.client = atlas::contracts::ClientId::generated(3, 1).value();
  context.scope = "trade";
  context.idempotency_key = "fixture-key";
  context.client_request_id = "fixture-request";
  context.operation_resource = "POST /v1/instructions";
  const auto &host = f.configuration.hosts.front();
  context.monotonic_origin = {
      host.host, host.boot, 1, host.clock, atlas::contracts::ClockDomain::virtual_logical, 0, {}};
  auto projected = atlas::contracts::project_parent_request(request, context, f);
  if (!projected) {
    std::cerr << projected.error().code << ':' << projected.error().path << '\n';
    return 1;
  }
  atlas::PublicCursor latest{f.configuration.run, f.configuration.epoch,
                             atlas::ApiEventSeq::make(3).value()};
  auto snapshot = latest;
  snapshot.sequence = atlas::ApiEventSeq::make(2).value();
  auto resumed =
      atlas::contracts::decode_cursor(atlas::contracts::encode_cursor(snapshot), latest, 1);
  if (!resumed || resumed.value().sequence.value() != 2)
    return 1;
  auto typed = atlas::contracts::serialize_parent_spec(projected.value().parent);
  if (!typed)
    return 1;
  std::ofstream typed_output(std::filesystem::path(argv[2]) / "api-parent-spec.json");
  typed_output << typed.value() << '\n';
  std::ofstream output(std::filesystem::path(argv[2]) / "api-command.json");
  output << projected.value().normalized_semantics << '\n';
  std::cout << "CONTRACT_ONLY API root=" << atlas::hash_hex(loaded.value()->root)
            << " semantic=" << atlas::hash_hex(projected.value().command.semantic_digest)
            << " snapshot_cursor=2 next_event=3\n";
  return output ? 0 : 1;
}
