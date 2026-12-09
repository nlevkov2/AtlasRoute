// Private symmetric canonical archive for runtime records (journal, lane payloads and
// decision digests).
//
// Purpose: each struct lists its fields ONCE in an io(Archive&, T&) overload; the
// Writer archive emits explicit little-endian canonical bytes and the Reader archive
// decodes them with strict bounds (lengths checked against remaining bytes before any
// allocation, reduced-rational/nonzero-counter validation, closed variant indexes).
// No pointer or native object layout is ever serialized.
// Ownership: engine/core, private to atlas_core_runtime (not an installed header).
// Thread/role: pure functions over owned values. Failure: Reader::ok becomes false and
// stays false; callers refuse the whole record (no partial value escapes).
#pragma once
#include <atlas/execution/runtime_types.hpp>
#include <cstring>
#include <map>
#include <set>
#include <span>
#include <type_traits>

namespace atlas::execution::archive {

struct Writer {
  static constexpr bool reading = false;
  wire::Bytes out;
  // Writing never fails; the flag lets shared io overloads test one member.
  bool ok = true;
  // Append raw little-endian bytes of an unsigned integer of the given width.
  void put(std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i)
      out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  }
  // Append an opaque byte run.
  void bytes(const std::uint8_t *data, std::size_t size) {
    out.insert(out.end(), data, data + size);
  }
};

struct Reader {
  static constexpr bool reading = true;
  std::span<const std::uint8_t> in;
  std::size_t pos{};
  bool ok = true;
  // Read an unsigned little-endian integer; fails closed past the end.
  std::uint64_t get(std::size_t width) {
    if (!ok || in.size() - pos < width) {
      ok = false;
      return 0;
    }
    std::uint64_t value = 0;
    for (std::size_t i = 0; i < width; ++i)
      value |= std::uint64_t{in[pos + i]} << (8 * i);
    pos += width;
    return value;
  }
  // Copy an opaque byte run; fails closed past the end.
  void bytes(std::uint8_t *data, std::size_t size) {
    if (!ok || in.size() - pos < size) {
      ok = false;
      return;
    }
    if (size)
      std::memcpy(data, in.data() + pos, size);
    pos += size;
  }
  // Remaining bytes bound every declared element count before allocation.
  std::size_t remaining() const noexcept { return in.size() - pos; }
};

template <class A, class T> void io(A &a, T &value);

// Integral and enum fields use their exact width, little endian, two's complement.
template <class A, class T>
  requires(std::is_integral_v<T> || std::is_enum_v<T>)
void io_scalar(A &a, T &value) {
  using U = std::conditional_t<std::is_enum_v<T>, std::underlying_type<T>, std::type_identity<T>>;
  using Raw = std::make_unsigned_t<
      std::conditional_t<std::is_same_v<typename U::type, bool>, std::uint8_t, typename U::type>>;
  if constexpr (A::reading)
    value = static_cast<T>(static_cast<Raw>(a.get(sizeof(Raw))));
  else
    a.put(static_cast<Raw>(value), sizeof(Raw));
}
// Strings are u32 length-prefixed UTF-8 bytes.
template <class A> void io_string(A &a, std::string &value) {
  std::uint32_t size = static_cast<std::uint32_t>(value.size());
  io_scalar(a, size);
  if constexpr (A::reading) {
    if (size > a.remaining()) {
      a.ok = false;
      return;
    }
    value.resize(size);
    a.bytes(reinterpret_cast<std::uint8_t *>(value.data()), size);
  } else
    a.bytes(reinterpret_cast<const std::uint8_t *>(value.data()), size);
}
// Fixed-width identity/hash bytes: copied verbatim, no length prefix.
template <class A, std::size_t N> void io(A &a, std::array<std::uint8_t, N> &value) {
  if constexpr (A::reading)
    a.bytes(value.data(), N);
  else
    a.bytes(value.data(), N);
}
// Opaque byte runs: u32 length prefix bounded by the remaining input.
template <class A> void io(A &a, wire::Bytes &value) {
  std::uint32_t size = static_cast<std::uint32_t>(value.size());
  io_scalar(a, size);
  if constexpr (A::reading) {
    if (size > a.remaining()) {
      a.ok = false;
      return;
    }
    value.resize(size);
    a.bytes(value.data(), size);
  } else
    a.bytes(value.data(), size);
}
// Vectors: u32 count bounded before allocation, then each element.
template <class A, class T> void io(A &a, std::vector<T> &values) {
  std::uint32_t size = static_cast<std::uint32_t>(values.size());
  io_scalar(a, size);
  if constexpr (A::reading) {
    // Every element occupies at least one byte, so this bound precedes allocation.
    if (size > a.remaining()) {
      a.ok = false;
      return;
    }
    values.clear();
    values.resize(size);
  }
  for (auto &value : values) {
    if (!a.ok)
      return;
    io(a, value);
  }
}
// Optionals: one presence byte (0 or 1 only), then the value.
template <class A, class T> void io(A &a, std::optional<T> &value) {
  std::uint8_t present = value.has_value();
  io_scalar(a, present);
  if (present > 1)
    a.ok = false;
  if constexpr (A::reading) {
    if (present == 1) {
      value.emplace();
      io(a, *value);
    } else
      value.reset();
  } else if (present)
    io(a, *value);
}
// Pairs: first then second.
template <class A, class X, class Y> void io(A &a, std::pair<X, Y> &value) {
  io(a, value.first);
  io(a, value.second);
}
// Variants carry a closed u8 alternative index.
template <class A, class... T> void io(A &a, std::variant<T...> &value) {
  std::uint8_t index = static_cast<std::uint8_t>(value.index());
  io_scalar(a, index);
  if constexpr (A::reading) {
    if (index >= sizeof...(T)) {
      a.ok = false;
      return;
    }
    [&]<std::size_t... I>(std::index_sequence<I...>) {
      ((index == I ? (value.template emplace<I>(), void()) : void()), ...);
    }(std::index_sequence_for<T...>{});
  }
  std::visit([&](auto &alternative) { io(a, alternative); }, value);
}
template <class A> void io(A &, std::monostate &) {}
// Opaque ids: 16 raw bytes; all-zero bytes decode to the default (absent) id.
template <class A, class Tag> void io(A &a, OpaqueId<Tag> &value) {
  std::array<std::uint8_t, 16> bytes = value.bytes();
  io(a, bytes);
  if constexpr (A::reading) {
    if (bytes == std::array<std::uint8_t, 16>{})
      value = OpaqueId<Tag>{};
    else {
      auto parsed = OpaqueId<Tag>::parse(id_hex(bytes));
      if (!parsed)
        a.ok = false;
      else
        value = parsed.value();
    }
  }
}
// Counters: u64; zero decodes to the default uninitialized counter.
template <class A, class Tag> void io(A &a, Counter<Tag> &value) {
  std::uint64_t raw = value.value();
  io_scalar(a, raw);
  if constexpr (A::reading) {
    if (raw == 0)
      value = Counter<Tag>{};
    else
      value = Counter<Tag>::make(raw).value();
  }
}
// Registry ids: their u32 registry value.
template <class A, class Tag> void io(A &a, RegistryId<Tag> &value) {
  std::uint32_t raw = value.value();
  io_scalar(a, raw);
  if constexpr (A::reading)
    value = RegistryId<Tag>(raw);
}
// Rationals: numerator and denominator, refusing any non-reduced form.
template <class A> void io(A &a, Rational &value) {
  std::int64_t n = value.numerator(), d = value.denominator();
  io_scalar(a, n);
  io_scalar(a, d);
  if constexpr (A::reading) {
    auto made = Rational::make(n, d);
    // Only the unique reduced representation is canonical.
    if (!made || made.value().numerator() != n || made.value().denominator() != d)
      a.ok = false;
    else
      value = made.value();
  }
}
// Nonnegative quantities: i64 steps, refusing negative values on read.
template <class A, class Tag> void io(A &a, NonnegativeQty<Tag> &value) {
  std::int64_t raw = value.value();
  io_scalar(a, raw);
  if constexpr (A::reading) {
    auto made = NonnegativeQty<Tag>::make(raw);
    if (!made)
      a.ok = false;
    else
      value = made.value();
  }
}
// Scaled values: coefficient then unit.
template <class A, class Tag, class Key> void io(A &a, ScaledValue<Tag, Key> &value) {
  io(a, value.coefficient);
  io(a, value.unit);
}
// Exact values: rational amount then unit.
template <class A, class Tag, class Key> void io(A &a, ExactValue<Tag, Key> &value) {
  io(a, value.amount);
  io(a, value.unit);
}
// Content hashes: 32 raw bytes.
template <class A> void io(A &a, ContentHash &value) { io(a, value.bytes); }
// Durations: signed nanoseconds.
template <class A> void io(A &a, DurationNs &value) {
  std::int64_t raw = value.value();
  io_scalar(a, raw);
  if constexpr (A::reading)
    value = DurationNs(raw);
}

// Dispatch scalars/strings, then the struct overloads declared in archive_types.inc.
template <class A, class T> void io(A &a, T &value) {
  if constexpr (std::is_integral_v<T> || std::is_enum_v<T>)
    io_scalar(a, value);
  else if constexpr (std::is_same_v<T, std::string>)
    io_string(a, value);
  else
    io_fields(a, value);
}

// Write a const value. The shared io() overloads take T& so one field list serves both
// directions; every Writer instantiation only reads its argument (stores happen only
// under `if constexpr (A::reading)`), so this is the single audited place where a
// const value is passed through that signature and it is never modified.
template <class T> void put(Writer &w, const T &value) { io(w, const_cast<T &>(value)); }
// Encode one owned value canonically.
template <class T> wire::Bytes encode(const T &value) {
  Writer w;
  put(w, value);
  return std::move(w.out);
}
// Decode one value; refuses trailing bytes.
template <class T> std::optional<T> decode(std::span<const std::uint8_t> bytes) {
  Reader r{bytes};
  T value{};
  io(r, value);
  if (!r.ok || r.pos != bytes.size())
    return std::nullopt;
  return value;
}
} // namespace atlas::execution::archive
