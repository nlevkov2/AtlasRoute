// Engine-owned pure decoder for the pinned CME MDP 3.0 LAB native subset.
//
// Purpose and responsibilities
//   Turn one received UDP datagram's bytes into owned native records with their
//   exact byte offsets, or into a single stable fault with no partially valid
//   value. The six admitted templates are SecurityStatus 30, IncrementalRefreshBook
//   46, IncrementalRefreshTradeSummary 48, SnapshotFullRefresh 52,
//   InstrumentDefinitionFuture 54 and InstrumentDefinitionSpread 56.
//
// Role in the architecture
//   This is the first core-owned stage after the market I/O reactor hands over an
//   owned byte copy. It performs framing and representation checks only: it does
//   not open sockets, read clocks, resolve catalog identity, arbitrate A/B copies,
//   assemble complete events or touch any book. Those are the reference resolver,
//   receiver reducer and book store respectively.
//
// Ownership and assumptions
//   * Every returned record owns its values; no span, pointer or reference into the
//     caller's buffer escapes. The caller may release its buffer immediately.
//   * All wire integers are explicitly little endian and are assembled byte by
//     byte. No packed struct, unaligned dereference or host-ABI assumption exists.
//   * Field offsets, widths, null sentinels and group forms come from generated
//     constants derived from the pinned NativeLayout descriptor, never from
//     constants spelled out here. `layout_descriptor_sha256()` exposes the exact
//     descriptor identity the compiled constants were generated from so admission
//     can refuse a mismatched layout artifact.
//   * Null sentinels are field specific. A required field holding the same bit
//     pattern as some optional field's sentinel is a numeric boundary value, not an
//     absent value, and the record types encode that distinction with std::optional
//     only on genuinely optional fields.
//   * Prices are returned as raw mantissas. Converting a mantissa to an exact
//     Price coefficient needs the instrument's DisplayFactor and catalog scale and
//     therefore belongs to the reference resolver; `native_price_coefficient` here
//     is the shared exact-arithmetic primitive both use.
#pragma once
#include <atlas/contracts/native.hpp>
#include <atlas/core/identity.hpp>
#include <atlas/core/quantity.hpp>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace atlas::market_data {

// Stable decoder fault codes. The names are the specification's error vocabulary and
// are exported in evidence; they are never renumbered or reused for a new meaning.
enum class NativeError : std::uint16_t {
  none = 0,
  packet_bound = 1,         // NATIVE_PACKET_BOUND: datagram size/sequence envelope
  message_length = 2,       // NATIVE_MESSAGE_LENGTH: MsgSize framing/containment
  schema_version = 3,       // NATIVE_SCHEMA_VERSION: schema or version mismatch
  root_length = 4,          // NATIVE_ROOT_LENGTH: declared root block length mismatch
  group_length = 5,         // NATIVE_GROUP_LENGTH: group dimensions/entry length/fit
  unconsumed_bytes = 6,     // NATIVE_UNCONSUMED_BYTES: message or datagram not fully used
  unsupported_material = 7, // NATIVE_UNSUPPORTED_MATERIAL: template/row we may not ignore
  feed_mismatch = 8,        // NATIVE_FEED_MISMATCH: right template on the wrong delivery feed
  numeric = 9               // NATIVE_NUMERIC: representation/domain failure of a value
};
// Return the stable spelling used in journals, evidence and tests.
const char *native_error_name(NativeError error) noexcept;

// Exact descriptor identity of the compiled layout constants, for admission checks.
std::string_view layout_descriptor_sha256() noexcept;

// Framing constants of the native envelope. These are inherited format facts, not
// configurable receiver policy, so they are compile-time constants rather than limits.
inline constexpr std::size_t kPacketHeaderBytes = 12;
inline constexpr std::size_t kMessageHeaderBytes = 10;
inline constexpr std::size_t kMaxDatagramBytes = 1420;
// One byte beyond the envelope, so an oversized datagram is detected rather than
// silently truncated to a structurally plausible prefix.
inline constexpr std::size_t kReceiveSentinelBytes = kMaxDatagramBytes + 1;
// The smallest structurally supported incremental message: ten header bytes, an
// eleven-byte root and the three plus eight byte group dimensions of templates 46/48.
inline constexpr std::size_t kMinIncrementalMessageBytes = 32;
// Therefore at most this many complete messages can share one maximal datagram.
inline constexpr std::size_t kMaxMessagesPerDatagram =
    (kMaxDatagramBytes - kPacketHeaderBytes) / kMinIncrementalMessageBytes;

// A fault names one offset and the best scope known at the point of failure. A
// partially decoded object is never returned alongside it.
struct DecodeFault {
  NativeError error = NativeError::none;
  // Byte offset within the datagram at which the check failed.
  std::size_t byte_offset = 0;
  // Zero-based message ordinal being decoded, and the group/entry within it. These
  // stay zero when the fault precedes any message, group or entry.
  std::uint32_t message_ordinal = 0, group_ordinal = 0, entry_ordinal = 0;
  // Template being decoded when known; zero before the header was read.
  std::uint16_t template_id = 0;
  // Narrowest identifiable scope: the wire SecurityID if the failing row carried a
  // readable one. Absent means the fault's instrument scope is unknown, which the
  // reducer must escalate to the owning incremental group.
  std::optional<std::int32_t> security_id;
};

// Template 30. The receiver keeps the raw source code and halt reason as metadata and
// normalizes trading state later; decoding never interprets permissions.
struct NativeSecurityStatus {
  std::uint64_t transact_time = 0;
  std::string security_group, asset;
  // Absent SecurityID means a group/asset-scoped status, resolved through the
  // registered group map. Zero is a value, never the optional sentinel.
  std::optional<std::int32_t> security_id;
  std::optional<std::uint16_t> trade_date;
  std::uint8_t match_event_indicator = 0;
  std::optional<std::uint8_t> trading_status;
  std::uint8_t halt_reason = 0, trading_event = 0;
};

// One NoMDEntries row of template 46.
struct NativeBookEntry {
  std::optional<std::int64_t> price_mantissa;
  std::optional<std::int32_t> size;
  std::int32_t security_id = 0;
  std::uint32_t report_sequence = 0;
  std::optional<std::int32_t> number_of_orders;
  std::uint8_t price_level = 0, update_action = 0;
  char entry_type = 0;
  std::optional<std::int32_t> tradeable_size;
  // Zero-based ordinal within this message's group, part of canonical entry identity.
  std::uint32_t entry_ordinal = 0;
};

// Template 46. The order-ID group must be present with count zero: a nonempty order
// group is unsupported material even though it is structurally decodable.
struct NativeIncrementalBook {
  std::uint64_t transact_time = 0;
  std::uint8_t match_event_indicator = 0;
  std::vector<NativeBookEntry> entries;
};

// One NoMDEntries row of template 48. Price, size, SecurityID, RptSeq and
// NumberOfOrders are required here, so they are not optional: an INT32_MAX trade size
// is a numeric boundary that must still satisfy the financial domain.
struct NativeTradeEntry {
  std::int64_t price_mantissa = 0;
  std::int32_t size = 0;
  std::int32_t security_id = 0;
  std::uint32_t report_sequence = 0;
  std::int32_t number_of_orders = 0;
  // Absent or zero means no disseminated aggressor direction; no side is inferred.
  std::optional<std::uint8_t> aggressor_side;
  std::uint8_t update_action = 0;
  // Retained as native metadata only; it is never reinterpreted as a shared ExecutionId.
  std::optional<std::uint32_t> trade_entry_id;
  std::uint32_t entry_ordinal = 0;
};

// Template 48.
struct NativeTradeSummary {
  std::uint64_t transact_time = 0;
  std::uint8_t match_event_indicator = 0;
  std::vector<NativeTradeEntry> entries;
};

// One NoMDEntries row of template 52. A snapshot row is a full-state level, not an
// incremental action, so it carries a declared rank rather than an update action.
struct NativeSnapshotEntry {
  std::optional<std::int64_t> price_mantissa;
  std::optional<std::int32_t> size;
  std::optional<std::int32_t> number_of_orders;
  std::optional<std::int8_t> price_level;
  std::optional<std::uint16_t> trading_reference_date;
  std::optional<std::uint8_t> open_close_settl_flag;
  // 0x80 is an unknown settlement flag, not a price sentinel; it is retained raw.
  std::uint8_t settl_price_type = 0;
  char entry_type = 0;
  std::uint32_t entry_ordinal = 0;
};

// Template 52. `last_msg_seq_num_processed` names the owning incremental packet and
// never this snapshot stream's own delivery sequence.
struct NativeSnapshotRefresh {
  std::uint32_t last_msg_seq_num_processed = 0, total_num_reports = 0;
  std::int32_t security_id = 0;
  // Report zero is a never-updated baseline, distinct from a zero quantity.
  std::uint32_t report_sequence = 0;
  std::uint64_t transact_time = 0, last_update_time = 0;
  std::optional<std::uint16_t> trade_date;
  std::optional<std::uint8_t> trading_status;
  std::optional<std::int64_t> high_limit_mantissa, low_limit_mantissa, max_variation_mantissa;
  std::vector<NativeSnapshotEntry> entries;
};

// NoEvents row of templates 54 and 56.
struct NativeDefinitionEvent {
  std::uint8_t event_type = 0;
  std::uint64_t event_time = 0;
};

// NoMDFeedTypes row: the declared depth of one published feed, GBX or GBI.
struct NativeFeedType {
  std::string feed;
  std::int8_t market_depth = 0;
};

// NoLotTypeRules row. MinLotSize keeps the descriptor's own -4 exponent and is never
// converted with the -9 price rule.
struct NativeLotTypeRule {
  std::int8_t lot_type = 0;
  std::optional<std::int32_t> min_lot_size;
};

// NoLegs row of template 56. LegSide 1/2 plus a positive magnitude 1..127 encode the
// signed catalog ratio; LegOptionDelta keeps its own -4 exponent.
struct NativeDefinitionLeg {
  std::int32_t security_id = 0;
  std::uint8_t side = 0;
  std::int8_t ratio = 0;
  std::optional<std::int64_t> price_mantissa;
  std::optional<std::int32_t> option_delta;
};

// Templates 54 and 56 in one projection. `spread` records which template produced it,
// so the resolver can require leg closure for 56 and reject legs on 54 without
// inferring the kind from field presence. Fields absent from a template stay absent.
struct NativeDefinition {
  bool spread = false;
  std::uint8_t match_event_indicator = 0;
  std::optional<std::uint32_t> total_num_reports;
  char security_update_action = 0;
  std::uint64_t last_update_time = 0;
  std::optional<std::uint8_t> trading_status;
  std::int16_t appl_id = 0;
  std::uint8_t market_segment_id = 0;
  std::optional<std::uint8_t> underlying_product;
  std::string security_exchange, security_group, asset, symbol, security_type, cfi_code;
  std::int32_t security_id = 0;
  std::optional<std::uint16_t> maturity_year;
  std::optional<std::uint8_t> maturity_month, maturity_day, maturity_week;
  std::string currency;
  // Template 54 publishes SettlCurrency; template 56 publishes SecuritySubType.
  std::optional<std::string> settl_currency, security_sub_type;
  char match_algorithm = 0, user_defined_instrument = 0;
  std::uint32_t min_trade_vol = 0, max_trade_vol = 0;
  // Template 54 requires MinPriceIncrement; template 56 makes it optional.
  std::optional<std::int64_t> min_price_increment_mantissa;
  std::int64_t display_factor_mantissa = 0;
  std::optional<std::int64_t> unit_of_measure_qty_mantissa, min_price_increment_amount_mantissa;
  std::optional<std::uint64_t> instrument_guid;
  std::vector<NativeDefinitionEvent> events;
  std::vector<NativeFeedType> feeds;
  std::vector<std::uint32_t> instrument_attributes;
  std::vector<NativeLotTypeRule> lot_type_rules;
  std::vector<NativeDefinitionLeg> legs;
};

using NativeMessageBody = std::variant<NativeSecurityStatus, NativeIncrementalBook,
                                       NativeTradeSummary, NativeSnapshotRefresh, NativeDefinition>;

// One decoded message with the framing facts needed for canonical identity, raw-span
// evidence and recovery cuts. `begin`/`end` is a half-open range over the datagram and
// includes the ten-byte message header, matching the exporter's range convention.
struct NativeMessage {
  std::uint16_t block_length = 0, template_id = 0, schema_id = 0, version = 0;
  std::uint32_t ordinal = 0;
  std::size_t begin = 0, end = 0;
  NativeMessageBody body;
};

// One decoded datagram. A legal header-only packet yields an empty `messages` vector:
// it advances delivery continuity but creates no event cut or book freshness.
struct NativeDatagram {
  std::uint32_t packet_sequence = 0;
  std::uint64_t sending_time = 0;
  std::vector<NativeMessage> messages;
};

// Either a fully verified datagram or exactly one fault. The datagram is present only
// when every message, group and byte of the input validated, so a bad trailing message
// cannot leave earlier messages of the same datagram applied.
struct NativeDecodeResult {
  DecodeFault fault;
  std::optional<NativeDatagram> datagram;
  // A verified datagram is the only successful state.
  explicit operator bool() const noexcept {
    return fault.error == NativeError::none && datagram.has_value();
  }
};

// Decode and fully validate one datagram received on `feed`.
//
// `bytes` is the admitted application payload, excluding IP/UDP headers. `feed` is the
// delivery stream's resolved kind: a structurally correct template arriving on the
// wrong feed is a feed-identity failure rather than grounds to relabel the stream.
//
// The entire datagram is preflighted: all messages are decoded and all lengths checked
// before any value is returned. Lengths are checked before every subtraction,
// multiplication, allocation and pointer advance.
NativeDecodeResult decode_native_datagram(std::span<const std::uint8_t> bytes,
                                          contracts::FeedKind feed);

// Convert a native price mantissa to an exact scaled Price coefficient.
//
//   whole_quote        = mantissa * display_factor / 10^18
//   Price.coefficient  = mantissa * display_factor * 10^scale / 10^18
//
// The two decimal exponents are cross-cancelled before dividing, the product is taken
// in a checked 128-bit intermediate, the division must be exact, and the result must be
// representable in i64. There is no float, truncation, implicit rounding or saturation,
// and INT64_MIN is handled without being negated in i64. A remainder is rejected rather
// than rounded onto a tick.
Result<std::int64_t> native_price_coefficient(std::int64_t mantissa, std::int64_t display_factor,
                                              unsigned scale) noexcept;

} // namespace atlas::market_data
