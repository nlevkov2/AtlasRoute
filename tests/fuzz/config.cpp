// Strict JSON parser/semantic-normalization fuzz entry point. Bundle filesystem
// validation has deterministic adversarial fixtures; this target isolates untrusted
// in-memory JSON, duplicate/Unicode/nesting handling and bounded decimal conversion.
#include <atlas/core/config.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
// Exercise the production strict parser without any file writes or service startup.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  if (size <= 65536)
    (void)atlas::canonical_semantic_json(
        std::string_view(reinterpret_cast<const char *>(data), size));
  return 0;
}
