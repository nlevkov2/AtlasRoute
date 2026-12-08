// Self-contained FIPS 180-4 SHA-256 over immutable UTF-8 bytes. This small cold-path
// implementation avoids introducing a crypto runtime into financial consumers;
// independent hashlib vectors verify padding, block boundaries and file identities.
#include <array>
#include <atlas/core/config.hpp>
#include <bit>
#include <cstdint>
namespace atlas {
namespace {
constexpr std::array<std::uint32_t, 64> constants = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
// Compress one explicit big-endian block, independent of host alignment/endianness.
void compress(std::array<std::uint32_t, 8> &state,
              const std::array<std::uint8_t, 64> &block) noexcept {
  std::array<std::uint32_t, 64> w{};
  for (std::size_t i = 0; i < 16; ++i)
    w[i] = (std::uint32_t(block[4 * i]) << 24) | (std::uint32_t(block[4 * i + 1]) << 16) |
           (std::uint32_t(block[4 * i + 2]) << 8) | block[4 * i + 3];
  for (std::size_t i = 16; i < 64; ++i) {
    const auto a = w[i - 15], b = w[i - 2];
    w[i] = w[i - 16] + (std::rotr(a, 7) ^ std::rotr(a, 18) ^ (a >> 3)) + w[i - 7] +
           (std::rotr(b, 17) ^ std::rotr(b, 19) ^ (b >> 10));
  }
  auto a = state[0], b = state[1], c = state[2], d = state[3], e = state[4], f = state[5],
       g = state[6], h = state[7];
  for (std::size_t i = 0; i < 64; ++i) {
    const auto t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
                    ((e & f) ^ (~e & g)) + constants[i] + w[i];
    const auto t2 =
        (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
    h = g;
    g = f;
    f = e;
    e = d + t1;
    d = c;
    c = b;
    b = a;
    a = t1 + t2;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}
} // namespace
// Hash complete bytes with SHA-256's mandatory 1-bit, zero padding and u64 bit length.
ContentHash sha256(std::string_view bytes) noexcept {
  std::array<std::uint32_t, 8> state = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                        0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::array<std::uint8_t, 64> block{};
  std::size_t used = 0;
  for (char c : bytes) {
    block[used++] = static_cast<std::uint8_t>(static_cast<unsigned char>(c));
    if (used == 64) {
      compress(state, block);
      used = 0;
    }
  }
  block[used++] = 0x80;
  if (used > 56) {
    while (used < 64)
      block[used++] = 0;
    compress(state, block);
    used = 0;
  }
  while (used < 56)
    block[used++] = 0;
  const auto bits = static_cast<std::uint64_t>(bytes.size()) * 8;
  for (unsigned i = 0; i < 8; ++i)
    block[63 - i] = static_cast<std::uint8_t>(bits >> (8 * i));
  compress(state, block);
  ContentHash result;
  for (std::size_t i = 0; i < 8; ++i)
    for (unsigned j = 0; j < 4; ++j)
      result.bytes[4 * i + j] = static_cast<std::uint8_t>(state[i] >> (24 - 8 * j));
  return result;
}
// Render all 32 digest bytes as lowercase hex, preserving leading zeros.
std::string hash_hex(ContentHash hash) {
  constexpr std::string_view digits = "0123456789abcdef";
  std::string out;
  out.reserve(64);
  for (auto byte : hash.bytes) {
    out.push_back(digits[byte >> 4]);
    out.push_back(digits[byte & 15]);
  }
  return out;
}
// A missing/zero hash is never a successful reference to an unavailable future artifact.
Result<ContentHash> parse_hash(std::string_view text) noexcept {
  if (text.size() != 64)
    return Result<ContentHash>::failure(NumericError::parse);
  ContentHash result;
  for (std::size_t i = 0; i < 64; ++i) {
    char c = text[i];
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return Result<ContentHash>::failure(NumericError::parse);
    const auto value = static_cast<std::uint8_t>(c <= '9' ? c - '0' : c - 'a' + 10);
    result.bytes[i / 2] = static_cast<std::uint8_t>(result.bytes[i / 2] * 16U + value);
  }
  if (result.bytes == std::array<std::uint8_t, 32>{})
    return Result<ContentHash>::failure(NumericError::domain);
  return result;
}
} // namespace atlas
