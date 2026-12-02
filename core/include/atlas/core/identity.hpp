// Strong identity and counter domains shared by all AtlasRoute consumers.
// IDs are opaque serialized bytes, not UUIDs. Producer/counter halves are explicitly
// little endian. Epochs and sequence domains never convert implicitly into each other.
#pragma once
#include <array>
#include <atlas/core/result.hpp>
#include <compare>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>

namespace atlas {
// Registry references retain their domain in the type system; zero is not registered.
template <class Tag> class RegistryId {
  std::uint32_t value_{};

public:
  // Explicit construction supports static registry constants and administrative segment zero.
  constexpr RegistryId() noexcept = default;
  // Explicit numeric construction never converts a different registry domain.
  explicit constexpr RegistryId(std::uint32_t value) noexcept : value_(value) {}
  // Read the registry number only at an explicit serialization/lookup boundary.
  constexpr std::uint32_t value() const noexcept { return value_; }
  auto operator<=>(const RegistryId &) const = default;
};
#define ATLAS_REGISTRY(name)                                                                       \
  struct name##Tag {};                                                                             \
  using name = RegistryId<name##Tag>
ATLAS_REGISTRY(SegmentId);
ATLAS_REGISTRY(ChannelId);
ATLAS_REGISTRY(ProducerId);
ATLAS_REGISTRY(CurrencyId);
ATLAS_REGISTRY(QuotePolicyId);
ATLAS_REGISTRY(AllocationPolicyId);
ATLAS_REGISTRY(MatchingPolicyId);
ATLAS_REGISTRY(FeePolicyId);
ATLAS_REGISTRY(RecipeId);
ATLAS_REGISTRY(BasisId);
ATLAS_REGISTRY(ProfileId);
ATLAS_REGISTRY(EvidenceId);
ATLAS_REGISTRY(CalendarId);
ATLAS_REGISTRY(EndpointId);
ATLAS_REGISTRY(SessionId);
ATLAS_REGISTRY(ReferenceId);
ATLAS_REGISTRY(FactorId);
#undef ATLAS_REGISTRY

// Distinct u64 domains reject zero at their public factory and stop on increment overflow.
template <class Tag> class Counter {
  std::uint64_t value_{};
  explicit constexpr Counter(std::uint64_t value) noexcept : value_(value) {}

public:
  // Default is uninitialized, never an applied/generated sequence; validate before publication.
  constexpr Counter() noexcept = default;
  // Admit a nonzero sequence or epoch from cold configuration or an explicit boundary.
  static Result<Counter> make(std::uint64_t value) noexcept {
    if (value == 0)
      return Result<Counter>::failure(NumericError::domain);
    return Counter(value);
  }
  // Access the integer for explicit encoding; no implicit arithmetic conversion exists.
  constexpr std::uint64_t value() const noexcept { return value_; }
  // Advance monotonically; overflow requires an owner stop/barrier, never wraparound.
  Result<Counter> next() const noexcept {
    if (value_ == 0)
      return Result<Counter>::failure(NumericError::domain);
    if (value_ == std::numeric_limits<std::uint64_t>::max())
      return Result<Counter>::failure(NumericError::overflow);
    return Counter(value_ + 1);
  }
  auto operator<=>(const Counter &) const = default;
};
#define ATLAS_COUNTER(name)                                                                        \
  struct name##Tag {};                                                                             \
  using name = Counter<name##Tag>
ATLAS_COUNTER(ConfigEpoch);
ATLAS_COUNTER(CatalogEpoch);
ATLAS_COUNTER(SessionEpoch);
ATLAS_COUNTER(ChannelEpoch);
ATLAS_COUNTER(ClockEpoch);
ATLAS_COUNTER(RunEpoch);
ATLAS_COUNTER(CoreSeq);
ATLAS_COUNTER(OwnerSeq);
ATLAS_COUNTER(ApiEventSeq);
ATLAS_COUNTER(PacketSeq);
ATLAS_COUNTER(InstrumentSeq);
ATLAS_COUNTER(CommandSeq);
ATLAS_COUNTER(ReportSeq);
ATLAS_COUNTER(ConnectionIncarnation);
#undef ATLAS_COUNTER

// Validate/encode the common 16-byte form without erasing the public ID's type.
Result<std::array<std::uint8_t, 16>> parse_id_bytes(std::string_view text) noexcept;
// Render bytes in their serialized order as exactly 32 lowercase hexadecimal digits.
std::string id_hex(const std::array<std::uint8_t, 16> &bytes);

template <class Tag> class OpaqueId {
  std::array<std::uint8_t, 16> bytes_{};
  explicit OpaqueId(std::array<std::uint8_t, 16> bytes) noexcept : bytes_(bytes) {}

public:
  // Default is an invalid/uninitialized ID; absence in published records uses optional.
  OpaqueId() noexcept = default;
  // Parse the exact canonical human form; zero and uppercase spellings are invalid.
  static Result<OpaqueId> parse(std::string_view text) noexcept {
    auto bytes = parse_id_bytes(text);
    if (!bytes)
      return Result<OpaqueId>::failure(bytes.error());
    return OpaqueId(bytes.value());
  }
  // Generate a run-local ID from an assigned nonzero prefix and monotone nonzero counter.
  static Result<OpaqueId> generated(std::uint64_t prefix, std::uint64_t counter) noexcept {
    if (prefix == 0 || counter == 0)
      return Result<OpaqueId>::failure(NumericError::domain);
    std::array<std::uint8_t, 16> bytes{};
    for (unsigned i = 0; i < 8; ++i) {
      bytes[i] = static_cast<std::uint8_t>(prefix >> (8 * i));
      bytes[i + 8] = static_cast<std::uint8_t>(counter >> (8 * i));
    }
    return OpaqueId(bytes);
  }
  // Inspect canonical bytes for serialization, never native object layout.
  const auto &bytes() const noexcept { return bytes_; }
  // Test initialization at an admission boundary.
  bool valid() const noexcept { return bytes_ != std::array<std::uint8_t, 16>{}; }
  // Return canonical human-readable identity without UUID reinterpretation.
  std::string hex() const { return id_hex(bytes_); }
  auto operator<=>(const OpaqueId &) const = default;
};
#define ATLAS_ID(name)                                                                             \
  struct name##Tag {};                                                                             \
  using name = OpaqueId<name##Tag>
ATLAS_ID(RunId);
ATLAS_ID(HostId);
ATLAS_ID(BootId);
ATLAS_ID(InstrumentId);
ATLAS_ID(ParentId);
ATLAS_ID(ChildId);
ATLAS_ID(ExecutionId);
ATLAS_ID(CommandId);
ATLAS_ID(JobId);
ATLAS_ID(GrantId);
ATLAS_ID(ReservationId);
ATLAS_ID(WaveId);
ATLAS_ID(TraceId);
#undef ATLAS_ID

struct ContentHash {
  std::array<std::uint8_t, 32> bytes{};
  auto operator<=>(const ContentHash &) const = default;
};
// Exported/indexed generated identities always carry their run qualification.
template <class Id> struct RunQualified {
  RunId run;
  Id id;
  auto operator<=>(const RunQualified &) const = default;
};
struct CatalogRef {
  RunId run;
  ConfigEpoch config;
  CatalogEpoch catalog;
  ContentHash content;
};
struct SessionKey {
  RunId run;
  EndpointId endpoint;
  SegmentId segment;
  SessionId session;
  SessionEpoch epoch;
};
struct CanonicalPacketKey {
  RunId run;
  ChannelId channel;
  ChannelEpoch reset;
  PacketSeq sequence;
};
struct MessageKey {
  CanonicalPacketKey packet;
  std::uint32_t ordinal{};
};
struct PublicCursor {
  RunId run;
  RunEpoch epoch;
  ApiEventSeq sequence;
};
} // namespace atlas
