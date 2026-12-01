// Existing illustrative LAB header scaffold from the initial repository.
// Documents native field widths only; it is not a codec or a serialization ABI.
// Task 1B owns reviewed wire registries, byte-level encoding and compatibility tests.
#pragma once
#include <cstdint>

namespace marketlab {

// LAB order-protocol framing header, little-endian on the wire (spec §9.6).
#pragma pack(push, 1)
struct LabFrameHeader {
  std::uint32_t total_length; // whole frame, bounded at 64 KiB
  std::uint16_t version;
  std::uint16_t type;
  std::uint8_t run_id[16]; // 128-bit run ID
  std::uint64_t session_epoch;
  std::uint64_t directional_sequence;
  std::uint32_t segment_id;
};
#pragma pack(pop)

static_assert(sizeof(LabFrameHeader) == 44, "spec §9.6: header is 44 bytes");
inline constexpr std::uint32_t kMaxFrameBytes = 64 * 1024;

} // namespace marketlab
