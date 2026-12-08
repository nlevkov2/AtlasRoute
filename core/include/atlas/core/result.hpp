// Explicit, allocation-free success/error transport for hot financial operations.
// C++20 lacks std::expected; this small tagged value never uses exceptions for an
// arithmetic failure. Callers must test the tag before accessing either alternative.
#pragma once
#include <cassert>
#include <utility>
#include <variant>

namespace atlas {
enum class NumericError {
  parse,
  precision,
  domain,
  unit_mismatch,
  divide_by_zero,
  overflow,
  inexact,
  capacity
};

// A value or an error, with no implicit conversion from the error into a value.
template <class T, class E = NumericError> class Result {
  std::variant<T, E> storage_;
  explicit Result(E error, int) noexcept : storage_(std::in_place_index<1>, std::move(error)) {}

public:
  // Construct a successful result, moving its owned value into the active slot.
  Result(T value) noexcept : storage_(std::in_place_index<0>, std::move(value)) {}
  // Construct a failed result without requiring a default-constructible T.
  static Result failure(E error) noexcept { return Result(std::move(error), 0); }
  // Test success before reading the value; there is no truthiness of the value itself.
  explicit operator bool() const noexcept { return storage_.index() == 0; }
  // Return the successful value; calling this on a failure is a programmer error.
  const T &value() const noexcept {
    assert(*this);
    return std::get<0>(storage_);
  }
  // Return a mutable successful value for an explicitly owned local result.
  T &value() noexcept {
    assert(*this);
    return std::get<0>(storage_);
  }
  // Return the error; calling this on success is a programmer error.
  const E &error() const noexcept {
    assert(!*this);
    return std::get<1>(storage_);
  }
};
// Stable spelling for logs/tests; no locale or allocation on the error path.
const char *numeric_error_name(NumericError error) noexcept;
} // namespace atlas
