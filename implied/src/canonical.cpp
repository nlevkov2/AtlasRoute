// Canonical ATLAS_TICKER_CANONICAL_V1 writer implementation (ticker-plant spec §8.4).
//
// Owned by the ticker plant; runs on the core thread only. See canonical.hpp for the
// encoding contract. This file holds no global state.
#include <atlas/implied/canonical.hpp>

namespace atlas::implied {

// Bind to the caller's buffer and start with the prefix line, keeping reserved capacity.
CanonicalWriter::CanonicalWriter(std::string &out) noexcept : out_(out) {
  out_.clear();
  out_.append(kCanonicalPrefix);
}

// Commas separate elements; a value directly after a key needs no separator.
void CanonicalWriter::separator() {
  if (after_key_) {
    after_key_ = false;
    return;
  }
  if (depth_ == 0)
    return;
  if (!first_[depth_ - 1])
    out_.push_back(',');
  first_[depth_ - 1] = false;
  // A bare value inside an object (without a key) is a projection error.
  if (is_object_[depth_ - 1])
    ok_ = false;
}

// Open a container and record whether keys are expected inside it.
void CanonicalWriter::begin_object() {
  separator();
  if (depth_ == kMaxDepth) {
    ok_ = false;
    return;
  }
  out_.push_back('{');
  first_[depth_] = true;
  is_object_[depth_] = true;
  last_key_[depth_].clear();
  ++depth_;
}

// Close the innermost object; mismatched nesting latches failure.
void CanonicalWriter::end_object() {
  if (depth_ == 0 || !is_object_[depth_ - 1] || after_key_) {
    ok_ = false;
    return;
  }
  --depth_;
  out_.push_back('}');
}

// Open an array; element order is supplied by the caller's sorted iteration.
void CanonicalWriter::begin_array() {
  separator();
  if (depth_ == kMaxDepth) {
    ok_ = false;
    return;
  }
  out_.push_back('[');
  first_[depth_] = true;
  is_object_[depth_] = false;
  ++depth_;
}

// Close the innermost array.
void CanonicalWriter::end_array() {
  if (depth_ == 0 || is_object_[depth_ - 1]) {
    ok_ = false;
    return;
  }
  --depth_;
  out_.push_back(']');
}

// Keys must be strictly increasing UTF-8 byte strings: the canonical form sorts keys,
// and checking rather than re-sorting keeps the writer allocation-free and exposes a
// projection whose field order drifted from its named version.
void CanonicalWriter::key(std::string_view name) {
  if (depth_ == 0 || !is_object_[depth_ - 1] || after_key_) {
    ok_ = false;
    return;
  }
  auto &last = last_key_[depth_ - 1];
  if (!first_[depth_ - 1] && !(std::string_view(last) < name))
    ok_ = false;
  if (!first_[depth_ - 1])
    out_.push_back(',');
  first_[depth_ - 1] = false;
  last.assign(name);
  out_.push_back('"');
  out_.append(name);
  out_.append("\":");
  after_key_ = true;
}

// Escape quote/backslash and U+0000-001F as lowercase \u00xx; everything else verbatim.
void CanonicalWriter::string(std::string_view value) {
  separator();
  static constexpr char hex[] = "0123456789abcdef";
  out_.push_back('"');
  for (const char c : value) {
    const auto byte = static_cast<unsigned char>(c);
    if (c == '"' || c == '\\') {
      out_.push_back('\\');
      out_.push_back(c);
    } else if (byte < 0x20) {
      out_.append("\\u00");
      out_.push_back(hex[byte >> 4]);
      out_.push_back(hex[byte & 0xf]);
    } else
      out_.push_back(c);
  }
  out_.push_back('"');
}

// Canonical decimal string without leading zeros; INT64_MIN handled via unsigned math.
void CanonicalWriter::integer(std::int64_t value) {
  separator();
  out_.push_back('"');
  std::uint64_t magnitude =
      value < 0 ? ~static_cast<std::uint64_t>(value) + 1u : static_cast<std::uint64_t>(value);
  if (value < 0)
    out_.push_back('-');
  char digits[24];
  std::size_t n = 0;
  do {
    digits[n++] = static_cast<char>('0' + magnitude % 10u);
    magnitude /= 10u;
  } while (magnitude != 0);
  while (n != 0)
    out_.push_back(digits[--n]);
  out_.push_back('"');
}

// Unsigned counters use the same canonical string form.
void CanonicalWriter::unsigned_integer(std::uint64_t value) {
  separator();
  out_.push_back('"');
  char digits[24];
  std::size_t n = 0;
  do {
    digits[n++] = static_cast<char>('0' + value % 10u);
    value /= 10u;
  } while (value != 0);
  while (n != 0)
    out_.push_back(digits[--n]);
  out_.push_back('"');
}

// Reduced rationals always carry a positive denominator (Rational's invariant).
void CanonicalWriter::rational(Rational value) {
  begin_object();
  key("d");
  integer(value.denominator());
  key("n");
  integer(value.numerator());
  end_object();
}

// JSON booleans.
void CanonicalWriter::boolean(bool value) {
  separator();
  out_.append(value ? "true" : "false");
}

// JSON null denotes absence (never zero).
void CanonicalWriter::null() {
  separator();
  out_.append("null");
}

// Existing lowercase SHA-256 encoding.
void CanonicalWriter::hash(const ContentHash &value) {
  separator();
  static constexpr char hex[] = "0123456789abcdef";
  out_.push_back('"');
  for (const auto byte : value.bytes) {
    out_.push_back(hex[byte >> 4]);
    out_.push_back(hex[byte & 0xf]);
  }
  out_.push_back('"');
}

// Existing lowercase 128-bit ID encoding in serialized byte order.
void CanonicalWriter::id_bytes(const std::array<std::uint8_t, 16> &bytes) {
  separator();
  static constexpr char hex[] = "0123456789abcdef";
  out_.push_back('"');
  for (const auto byte : bytes) {
    out_.push_back(hex[byte >> 4]);
    out_.push_back(hex[byte & 0xf]);
  }
  out_.push_back('"');
}

// Hash the pinned prefix line followed by the canonical JSON bytes.
ContentHash canonical_digest(std::string_view json) {
  std::string buffer;
  buffer.reserve(kCanonicalPrefix.size() + json.size());
  buffer.append(kCanonicalPrefix);
  buffer.append(json);
  return sha256(buffer);
}

} // namespace atlas::implied
