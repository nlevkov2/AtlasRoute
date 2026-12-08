// Canonical opaque-ID text conversion. No UUID library, entropy source or platform
// byte order is involved; deterministic fixtures and network encoders share this form.
#include <atlas/core/identity.hpp>
namespace atlas {
// Decode exactly two lowercase hex digits per serialized byte and reject all-zero IDs.
Result<std::array<std::uint8_t, 16>> parse_id_bytes(std::string_view text) noexcept {
  if (text.size() != 32)
    return Result<std::array<std::uint8_t, 16>>::failure(NumericError::parse);
  std::array<std::uint8_t, 16> bytes{};
  for (std::size_t i = 0; i < 32; ++i) {
    const char c = text[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return Result<std::array<std::uint8_t, 16>>::failure(NumericError::parse);
    const auto nibble = static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    bytes[i / 2] = static_cast<std::uint8_t>(bytes[i / 2] * 16U + nibble);
  }
  if (bytes == std::array<std::uint8_t, 16>{})
    return Result<std::array<std::uint8_t, 16>>::failure(NumericError::domain);
  return bytes;
}
// Encode byte order directly; producer 1/counter 2 starts 0100...0200..., not 000...001.
std::string id_hex(const std::array<std::uint8_t, 16> &bytes) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string text;
  text.reserve(32);
  for (auto byte : bytes) {
    text.push_back(digits[byte >> 4]);
    text.push_back(digits[byte & 15]);
  }
  return text;
}
} // namespace atlas
