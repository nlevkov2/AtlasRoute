// Pure bounded decimal/rational parser fuzz entry point. Arbitrary input is never
// interpreted as an allocation size; every admitted arithmetic failure is explicit.
#include <atlas/core/numeric.hpp>
#include <cstddef>
#include <cstdint>
#include <string_view>
// Exercise all supported input scales and signed/nonnegative grammar on bounded bytes.
extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t *data, std::size_t size) {
  if (size > 4096)
    return 0;
  const std::string_view text(reinterpret_cast<const char *>(data), size);
  for (unsigned scale = 0; scale <= 12; ++scale) {
    const auto value = atlas::parse_decimal(text, scale);
    if (value) {
      auto exact = atlas::from_scaled(value.value(), scale);
      if (exact)
        (void)atlas::to_scaled_exact(exact.value(), scale);
    }
    (void)atlas::parse_decimal(text, scale, true);
  }
  return 0;
}
