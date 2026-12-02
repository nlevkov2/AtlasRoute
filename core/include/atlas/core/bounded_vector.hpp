// Fixed-capacity owned sequences and sparse economic normalization.
// Failed appends are visible and leave the active prefix unchanged. These containers
// define memory bounds, not wire sizes; codecs must serialize their active elements.
#pragma once
#include <array>
#include <atlas/core/numeric.hpp>
#include <cassert>
#include <cstddef>
#include <span>
#include <type_traits>
#include <utility>
namespace atlas {
template <class T, std::size_t N> class BoundedVector {
  std::array<T, N> storage_{};
  std::size_t size_{};

public:
  // Append one owned item atomically with respect to capacity, never truncate.
  bool try_push(const T &value) noexcept(std::is_nothrow_copy_assignable_v<T>) {
    if (size_ == N)
      return false;
    storage_[size_] = value;
    ++size_;
    return true;
  }
  // Return the number of initialized active elements.
  std::size_t size() const noexcept { return size_; }
  // Return the compile-time representational bound.
  static constexpr std::size_t capacity() noexcept { return N; }
  // Expose the active prefix only, never inactive backing storage.
  std::span<const T> values() const noexcept { return {storage_.data(), size_}; }
  // Permit mutation only for the current owner during construction/normalization.
  std::span<T> values() noexcept { return {storage_.data(), size_}; }
  // Checked-in-debug indexed access for an already validated active index.
  const T &operator[](std::size_t index) const noexcept {
    assert(index < size_);
    return storage_[index];
  }
  // Mutable indexed access does not alter active size.
  T &operator[](std::size_t index) noexcept {
    assert(index < size_);
    return storage_[index];
  }
};
template <class Key> struct SparseEntry {
  Key key;
  Rational amount;
};
// Sort and sum repeated economic keys with checked arithmetic, optionally removing zero.
// Resource consumption callers must use nonnegative=true: opposing exposure never
// cancels a resource requirement. This is a generic primitive, not a candidate record.
template <class Key, std::size_t N>
Result<BoundedVector<SparseEntry<Key>, N>>
normalize_sparse(BoundedVector<SparseEntry<Key>, N> input, bool nonnegative = false,
                 bool remove_zero = true) noexcept {
  for (std::size_t i = 1; i < input.size(); ++i) {
    auto value = input[i];
    std::size_t j = i;
    while (j > 0 && value.key < input[j - 1].key) {
      input[j] = input[j - 1];
      --j;
    }
    input[j] = value;
  }
  BoundedVector<SparseEntry<Key>, N> output;
  for (const auto &entry : input.values()) {
    if (nonnegative && entry.amount < Rational{})
      return Result<BoundedVector<SparseEntry<Key>, N>>::failure(NumericError::domain);
    if (output.size() != 0 && output[output.size() - 1].key == entry.key) {
      auto sum = add(output[output.size() - 1].amount, entry.amount);
      if (!sum)
        return Result<BoundedVector<SparseEntry<Key>, N>>::failure(sum.error());
      output[output.size() - 1].amount = sum.value();
    } else if (!output.try_push(entry))
      return Result<BoundedVector<SparseEntry<Key>, N>>::failure(NumericError::capacity);
  }
  if (!remove_zero)
    return output;
  BoundedVector<SparseEntry<Key>, N> filtered;
  for (const auto &entry : output.values())
    if (entry.amount != Rational{} && !filtered.try_push(entry))
      return Result<BoundedVector<SparseEntry<Key>, N>>::failure(NumericError::capacity);
  return filtered;
}
} // namespace atlas
