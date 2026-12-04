// Bounded v2 scenario/native-manifest shape fuzzing through the production strict
// parser and trusted registry. Corpus seeds include every tagged action/fault;
// malformed lengths, decimal strings, Unicode and unknown members are refused
// before any filesystem mutation, socket creation or runtime state publication.
#include <atlas/core/config.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
// Exercise all shared parser/shape branches without starting simulator services.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  if (size <= 8388608) {
    std::string_view bytes(reinterpret_cast<const char *>(data), size);
    (void)atlas::validate_shared_json("v2:Scenario", bytes);
    (void)atlas::validate_shared_json("v2:NativeLayout", bytes);
  }
  return 0;
}
