#pragma once
#include <array>
#include <cstdint>
#include <span>
#include <vector>

// Little-endian byte writer/reader shared by the LAB wire codecs. Reader does no bounds checks:
// callers validate lengths before reading.
namespace marketlab::le {

struct Writer {
    std::vector<std::uint8_t>& out;
    void uint(std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u8(std::uint8_t v) { uint(v, 1); }
    void u16(std::uint16_t v) { uint(v, 2); }
    void u32(std::uint32_t v) { uint(v, 4); }
    void u64(std::uint64_t v) { uint(v, 8); }
    void i64(std::int64_t v) { uint(static_cast<std::uint64_t>(v), 8); }
    template <std::size_t N> void bytes(const std::array<std::uint8_t, N>& v) { out.insert(out.end(), v.begin(), v.end()); }
};

struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t pos = 0;
    std::uint64_t uint(int bytes) {
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(in[pos++]) << (8 * i);
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(uint(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(uint(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(uint(4)); }
    std::uint64_t u64() { return uint(8); }
    std::int64_t i64() { return static_cast<std::int64_t>(uint(8)); }
    template <std::size_t N> std::array<std::uint8_t, N> bytes() {
        std::array<std::uint8_t, N> v;
        for (auto& b : v) b = in[pos++];
        return v;
    }
};

}  // namespace marketlab::le
