// Non-sending contract development command. Loads an atomic foundation bundle and
// emits canonical typed economics/hashes, or performs bounded hashing/semantic probes.
// It never opens sockets, executes recipes, admits orders or claims trading readiness.
#include <array>
#include <atlas/core/config.hpp>
#include <iostream>
#include <iterator>
#include <string>
namespace {
// Print a stable code/path error to stderr and return failure to scripts/CTest.
int error(const atlas::ValidationError &failure) {
  std::cerr << failure.code << ":" << failure.path << ":" << failure.detail << '\n';
  return 1;
}
} // namespace
// Dispatch pure validation modes; no arguments outside the documented command are ignored.
int main(int argc, char **argv) {
  if (argc == 2 && std::string(argv[1]) == "--sizes") {
    std::cout << "{\"Money\":[" << sizeof(atlas::Money) << "," << alignof(atlas::Money)
              << "],\"Price\":[" << sizeof(atlas::Price) << "," << alignof(atlas::Price)
              << "],\"Rational\":[" << sizeof(atlas::Rational) << "," << alignof(atlas::Rational)
              << "],\"ResultRational\":[" << sizeof(atlas::Result<atlas::Rational>) << ","
              << alignof(atlas::Result<atlas::Rational>) << "],\"pool_bytes\":134217728}\n";
    return 0;
  }
  if (argc == 2 && (std::string(argv[1]) == "--sha256" || std::string(argv[1]) == "--semantic")) {
    std::string bytes;
    std::array<char, 4096> buffer{};
    while (std::cin.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) ||
           std::cin.gcount() != 0) {
      const auto count = static_cast<std::size_t>(std::cin.gcount());
      if (count > 8388608U - bytes.size())
        return error({"FILE_SIZE_LIMIT", "/stdin", "probe input exceeds 8 MiB"});
      bytes.append(buffer.data(), count);
    }
    if (std::string(argv[1]) == "--sha256") {
      std::cout << atlas::hash_hex(atlas::sha256(bytes)) << '\n';
      return 0;
    }
    auto result = atlas::canonical_semantic_json(bytes);
    if (!result)
      return error(result.error());
    std::cout << result.value() << '\n';
    return 0;
  }
  if (argc == 3 && std::string(argv[1]) == "--shared") {
    const auto result = atlas::load_shared_bundle(argv[2]);
    if (!result)
      return error(result.error());
    std::cout << "{\"scope\":\"CONTRACT_ONLY\",\"root\":\"" << atlas::hash_hex(result.value()->root)
              << "\",\"foundation_root\":\"" << atlas::hash_hex(result.value()->foundation->root)
              << "\"}\n";
    return 0;
  }
  if (argc == 3 && std::string(argv[1]) == "--shared-json") {
    std::string bytes{std::istreambuf_iterator<char>(std::cin), {}};
    auto result = atlas::validate_shared_json(argv[2], bytes);
    if (!result)
      return error(result.error());
    std::cout << result.value() << '\n';
    return 0;
  }
  if (argc == 3 && std::string(argv[1]) == "--run-manifest") {
    const auto result = atlas::load_run_manifest(argv[2]);
    if (!result)
      return error(result.error());
    return error({"CONTRACT_ONLY", "/manifest", "no trading capability implemented"});
  }
  if (argc != 2) {
    std::cerr << "USAGE: atlas-contract-probe bundle.json | --sha256 | --semantic | --run-manifest "
                 "file\n";
    return 2;
  }
  const auto loaded = atlas::load_foundation_bundle(argv[1]);
  if (!loaded)
    return error(loaded.error());
  std::cout << atlas::describe_bundle(*loaded.value()) << '\n';
  return 0;
}
