// LAB byte-codec primitives. These owned boundary carriers express exact wire
// bytes, not trading authorization. Bounded strings/blobs/lists are checked before
// allocation on decode and before encoding. Domain projections use Task 1A types.
#pragma once
#include <array>
#include <atlas/contracts/common.hpp>
#include <span>
#include <string>
#include <vector>
namespace atlas::wire {
using Bytes = std::vector<std::uint8_t>;
using Id = std::array<std::uint8_t, 16>;
using Hash = std::array<std::uint8_t, 32>;
template <std::size_t N> struct Text {
  std::string value;
};
template <std::size_t N> struct Blob {
  Bytes value;
};
template <class T, std::size_t N> struct List {
  std::vector<T> value;
};
enum class Error {
  none,
  need_more,
  length,
  version,
  type,
  domain,
  utf8,
  trailing,
  integrity,
  capacity,
  crc,
  scope,
  json
};
// Stable diagnostic spelling used by probes, fuzz regressions and offline imports.
const char *error_name(Error error) noexcept;
template <class T> struct Decoded {
  Error error{Error::need_more};
  std::size_t consumed{};
  std::optional<T> frame;
  // A verified complete frame is the only successful state; no partial value escapes.
  explicit operator bool() const noexcept { return error == Error::none && frame.has_value(); }
};
// Strict UTF-8 without NUL, overlong encodings, surrogate codepoints or > U+10FFFF.
bool valid_utf8(std::string_view text) noexcept;
} // namespace atlas::wire
