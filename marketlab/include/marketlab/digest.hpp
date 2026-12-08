#pragma once
#include <atlas/core/config.hpp>
#include <atlas/wire/codec.hpp>

#include <span>
#include <string>

namespace marketlab {

// Next link of a hash chain: SHA-256 of the previous link followed by the new bytes.
inline atlas::wire::Hash chain(const atlas::wire::Hash &previous,
                               std::span<const std::uint8_t> bytes) {
  std::string joined(previous.begin(), previous.end());
  joined.append(bytes.begin(), bytes.end());
  return atlas::sha256(joined).bytes;
}

} // namespace marketlab
