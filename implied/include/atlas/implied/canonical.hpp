// Canonical decision-digest encoding for the ticker plant (docs/specs/ticker-plant.md §8.4).
//
// Purpose and responsibilities
//   Stream the pinned `ATLAS_TICKER_CANONICAL_V1` JSON projection used for universe,
//   input and output digests: lexicographically sorted object keys (checked, not
//   re-sorted), no insignificant whitespace, integers and scaled coefficients as decimal
//   strings, reduced rationals as {"d","n"} string objects, IDs/hashes in their existing
//   lowercase encodings, enums by symbolic name, booleans as JSON booleans and absence
//   as null. The digest is SHA-256 over the UTF-8 prefix line plus the JSON value.
//
// Ownership and lifetime
//   The writer appends into a caller-owned `std::string`; publication reuses one
//   preallocated buffer (clear() keeps capacity) so steady-state digesting does not grow
//   the heap once the admitted envelope has been reserved. The writer is single-thread
//   and owned by whichever core-thread function is digesting.
//
// Failure scope
//   Emitting keys out of order is a programmer error in a named projection version; it
//   latches `ok()==false` so the caller refuses to publish a non-canonical digest rather
//   than silently producing a different identity.
#pragma once
#include <array>
#include <atlas/core/config.hpp>
#include <atlas/core/identity.hpp>
#include <atlas/core/numeric.hpp>
#include <cstdint>
#include <string>
#include <string_view>

namespace atlas::implied {

// Prefix line hashed before every canonical value (one LF, no trailing LF after JSON).
inline constexpr std::string_view kCanonicalPrefix = "ATLAS_TICKER_CANONICAL_V1\n";

class CanonicalWriter {
public:
  // Bind the writer to an owned output buffer; existing content is replaced by the prefix.
  explicit CanonicalWriter(std::string &out) noexcept;
  // Open an object; keys inside it must then be emitted in strictly increasing order.
  void begin_object();
  // Close the innermost object.
  void end_object();
  // Open an array whose element order is the caller's documented sorted order.
  void begin_array();
  // Close the innermost array.
  void end_array();
  // Emit an object key; a key not strictly greater than its predecessor latches failure.
  void key(std::string_view name);
  // Emit a JSON string with the pinned escaping rules (lowercase \u00xx controls).
  void string(std::string_view value);
  // Emit signed/unsigned integers as canonical decimal strings.
  void integer(std::int64_t value);
  void unsigned_integer(std::uint64_t value);
  // Emit a reduced rational as {"d":"..","n":".."}.
  void rational(Rational value);
  // Emit booleans and null.
  void boolean(bool value);
  void null();
  // Emit a content hash as 64 lowercase hex digits.
  void hash(const ContentHash &value);
  // Emit 16 serialized ID bytes as 32 lowercase hex digits.
  void id_bytes(const std::array<std::uint8_t, 16> &bytes);
  // False after any ordering/nesting violation.
  bool ok() const noexcept { return ok_ && depth_ == 0; }
  // The canonical JSON value (the buffer after the prefix line).
  std::string_view json() const noexcept {
    return std::string_view(out_).substr(kCanonicalPrefix.size());
  }
  // SHA-256 of prefix line plus value. The prefix is written into the buffer at
  // construction so digesting needs no second concatenation buffer.
  ContentHash digest() const noexcept { return sha256(out_); }

private:
  // Insert a separating comma when this is not the first element in the container.
  void separator();
  std::string &out_;
  static constexpr std::size_t kMaxDepth = 24;
  std::array<bool, kMaxDepth> first_{};
  std::array<bool, kMaxDepth> is_object_{};
  std::array<std::string, kMaxDepth> last_key_{};
  std::size_t depth_ = 0;
  bool after_key_ = false;
  bool ok_ = true;
};

// SHA-256 of the canonical prefix line followed by `json`.
ContentHash canonical_digest(std::string_view json);

} // namespace atlas::implied
