// Bounded bytes-to-records decoding of the six pinned native templates.
//
// Purpose and responsibilities
//   Implement `decode_native_datagram` and the exact native price conversion. All
//   offsets, widths, null sentinels, entry widths, group dimension forms and
//   declared padding come from `native_layout.inc`, generated from the pinned
//   NativeLayout descriptor; this file contains no independently spelled offset.
//
// Role in the architecture
//   Pure core-owned stage with no sockets, clocks, catalog access or book state. It
//   is reused unchanged by live reception, replay and fuzzing, which is why every
//   entry point takes bytes plus a feed kind and returns owned values.
//
// Ownership and assumptions
//   * A fault is returned instead of, never alongside, a value. The caller therefore
//     cannot observe a partially decoded message.
//   * The whole datagram is validated before anything is returned, so a malformed
//     trailing message rejects the entire datagram.
//   * Integers are assembled from bytes in explicit little-endian order. Reserved
//     padding is consumed and counted but not required to be zero, because the pinned
//     source declares no zero constraint for it.
//   * Internally a small throwing Failure type keeps the bounds checks readable; it
//     never escapes this translation unit's public entry points.
#include <algorithm>
#include <array>
#include <atlas/market_data/native_decoder.hpp>
#include <cstring>
#include <new>
#include <string_view>
#include <utility>

// The generated constants declare their own full namespace, so they are included at
// file scope; nesting them inside another namespace would qualify them twice.
#include "native_layout.inc"

namespace atlas::market_data {
namespace {

// Raise one stable fault from inside the bounded parser.
struct Failure {
  DecodeFault fault;
};

// Mutable fault context so a deep check can report the narrowest known scope.
struct Context {
  std::uint32_t message_ordinal = 0, group_ordinal = 0, entry_ordinal = 0;
  std::uint16_t template_id = 0;
  std::optional<std::int32_t> security_id;
};

// Fail with `error` at `offset`, attaching the current message/group/entry scope.
[[noreturn]] void fail(const Context &context, NativeError error, std::size_t offset) {
  throw Failure{{error, offset, context.message_ordinal, context.group_ordinal,
                 context.entry_ordinal, context.template_id, context.security_id}};
}

// Assert a bounded-parser condition, failing atomically when it does not hold.
void require(bool condition, const Context &context, NativeError error, std::size_t offset) {
  if (!condition)
    fail(context, error, offset);
}

// Read `width` bytes at `offset` as an unsigned little-endian integer.
//
// The caller has already proved containment of the enclosing block; this helper
// additionally asserts the span bound so a generated constant that does not match the
// block it belongs to cannot read past the buffer.
std::uint64_t read_unsigned(std::span<const std::uint8_t> block, std::size_t offset,
                            std::size_t width, const Context &context) {
  require(width >= 1 && width <= 8 && offset <= block.size() && width <= block.size() - offset,
          context, NativeError::root_length, offset);
  std::uint64_t value = 0;
  for (std::size_t i = 0; i < width; ++i)
    value |= static_cast<std::uint64_t>(block[offset + i]) << (8 * i);
  return value;
}

// Reinterpret an unsigned bit pattern of `width` bytes as a two's-complement signed
// value without relying on implementation-defined narrowing of a wider type.
std::int64_t to_signed(std::uint64_t pattern, std::size_t width) noexcept {
  if (width == 8)
    return static_cast<std::int64_t>(pattern);
  const std::uint64_t sign_bit = std::uint64_t{1} << (8 * width - 1);
  if ((pattern & sign_bit) == 0)
    return static_cast<std::int64_t>(pattern);
  // Subtract 2^(8*width) in unsigned arithmetic, then convert the in-range result.
  const std::uint64_t magnitude = (sign_bit << 1) - pattern;
  return -static_cast<std::int64_t>(magnitude);
}

// Decode a bounded NUL-padded fixed-width character field.
//
// Only trailing NULs are removed. An embedded NUL followed by nonpadding content, or
// any character outside printable ASCII, is material corruption rather than a name to
// compare loosely, because these strings feed exchange/group/symbol comparisons.
std::string read_text(std::span<const std::uint8_t> block, std::size_t offset, std::size_t width,
                      const Context &context) {
  require(offset <= block.size() && width <= block.size() - offset, context,
          NativeError::root_length, offset);
  std::size_t used = width;
  while (used > 0 && block[offset + used - 1] == 0)
    --used;
  for (std::size_t i = 0; i < used; ++i) {
    const auto byte = block[offset + i];
    // Reject an interior NUL and any non-printable or non-ASCII byte.
    require(byte >= 0x20 && byte < 0x7f, context, NativeError::unsupported_material, offset + i);
  }
  return std::string(reinterpret_cast<const char *>(block.data()) + offset, used);
}

// Read a required unsigned field of the declared width.
template <class T>
T read_required_unsigned(std::span<const std::uint8_t> block, std::size_t offset, std::size_t width,
                         const Context &context) {
  return static_cast<T>(read_unsigned(block, offset, width, context));
}

// Read a required signed field of the declared width.
template <class T>
T read_required_signed(std::span<const std::uint8_t> block, std::size_t offset, std::size_t width,
                       const Context &context) {
  return static_cast<T>(to_signed(read_unsigned(block, offset, width, context), width));
}

// Read an optional unsigned field: the field-specific sentinel means absent.
template <class T>
std::optional<T> read_optional_unsigned(std::span<const std::uint8_t> block, std::size_t offset,
                                        std::size_t width, std::uint64_t null,
                                        const Context &context) {
  const auto pattern = read_unsigned(block, offset, width, context);
  if (pattern == null)
    return std::nullopt;
  return static_cast<T>(pattern);
}

// Read an optional signed field: the field-specific sentinel means absent. The same bit
// pattern in a required field is a numeric boundary and never reaches this overload.
template <class T>
std::optional<T> read_optional_signed(std::span<const std::uint8_t> block, std::size_t offset,
                                      std::size_t width, std::uint64_t null,
                                      const Context &context) {
  const auto pattern = read_unsigned(block, offset, width, context);
  if (pattern == null)
    return std::nullopt;
  return static_cast<T>(to_signed(pattern, width));
}

// One repeating group's verified dimensions and entry span.
struct GroupSpan {
  std::uint8_t count = 0;
  std::size_t entries_begin = 0, entry_bytes = 0, total_bytes = 0;
};

// Validate one group's dimensions in place and return its verified extent.
//
// `cursor` is the group's first byte inside the message body. Three-byte dimensions
// carry the count at offset 2; eight-byte dimensions carry it at offset 7, after five
// reserved bytes that are consumed but unconstrained. The declared entry block length
// must equal the pinned width, and count * entry_bytes must fit inside the message.
// A zero-count group still consumes its dimensions.
GroupSpan read_group(std::span<const std::uint8_t> body, std::size_t cursor,
                     std::size_t dimension_bytes, std::size_t count_offset,
                     std::size_t block_length_offset, std::size_t entry_bytes,
                     const Context &context, std::size_t body_origin) {
  require(cursor <= body.size() && dimension_bytes <= body.size() - cursor, context,
          NativeError::group_length, body_origin + cursor);
  const auto declared = read_unsigned(body, cursor + block_length_offset, 2, context);
  require(declared == entry_bytes, context, NativeError::group_length,
          body_origin + cursor + block_length_offset);
  const auto count =
      static_cast<std::uint8_t>(read_unsigned(body, cursor + count_offset, 1, context));
  GroupSpan span;
  span.count = count;
  span.entry_bytes = entry_bytes;
  span.entries_begin = cursor + dimension_bytes;
  // Multiply only after proving the product cannot exceed the remaining body.
  const std::size_t remaining = body.size() - span.entries_begin;
  require(entry_bytes == 0 || count <= remaining / entry_bytes, context, NativeError::group_length,
          body_origin + cursor + count_offset);
  span.total_bytes = dimension_bytes + static_cast<std::size_t>(count) * entry_bytes;
  return span;
}

// Decode template 30 from its verified root block.
NativeSecurityStatus decode_security_status(std::span<const std::uint8_t> body, Context &context) {
  NativeSecurityStatus value;
  value.transact_time = read_required_unsigned<std::uint64_t>(
      body, layout::kT30_TransactTime_offset, layout::kT30_TransactTime_width, context);
  value.security_group =
      read_text(body, layout::kT30_SecurityGroup_offset, layout::kT30_SecurityGroup_width, context);
  value.asset = read_text(body, layout::kT30_Asset_offset, layout::kT30_Asset_width, context);
  value.security_id = read_optional_signed<std::int32_t>(body, layout::kT30_SecurityID_offset,
                                                         layout::kT30_SecurityID_width,
                                                         layout::kT30_SecurityID_null, context);
  // Record the scope as soon as it is known so a later failure in this message can
  // report the narrowest instrument rather than fencing the whole group.
  context.security_id = value.security_id;
  value.trade_date = read_optional_unsigned<std::uint16_t>(body, layout::kT30_TradeDate_offset,
                                                           layout::kT30_TradeDate_width,
                                                           layout::kT30_TradeDate_null, context);
  value.match_event_indicator =
      read_required_unsigned<std::uint8_t>(body, layout::kT30_MatchEventIndicator_offset,
                                           layout::kT30_MatchEventIndicator_width, context);
  value.trading_status = read_optional_unsigned<std::uint8_t>(
      body, layout::kT30_SecurityTradingStatus_offset, layout::kT30_SecurityTradingStatus_width,
      layout::kT30_SecurityTradingStatus_null, context);
  value.halt_reason = read_required_unsigned<std::uint8_t>(body, layout::kT30_HaltReason_offset,
                                                           layout::kT30_HaltReason_width, context);
  value.trading_event =
      read_required_unsigned<std::uint8_t>(body, layout::kT30_SecurityTradingEvent_offset,
                                           layout::kT30_SecurityTradingEvent_width, context);
  return value;
}

// Decode template 46, including the order group that must be present and empty.
NativeIncrementalBook decode_incremental_book(std::span<const std::uint8_t> body, Context &context,
                                              std::size_t body_origin) {
  NativeIncrementalBook value;
  const auto root = body.first(layout::kT46_root_block);
  value.transact_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT46_TransactTime_offset, layout::kT46_TransactTime_width, context);
  value.match_event_indicator =
      read_required_unsigned<std::uint8_t>(root, layout::kT46_MatchEventIndicator_offset,
                                           layout::kT46_MatchEventIndicator_width, context);
  std::size_t cursor = layout::kT46_root_block;

  context.group_ordinal = 0;
  const auto entries = read_group(body, cursor, layout::kT46_NoMDEntries_dimension_bytes,
                                  layout::kT46_NoMDEntries_count_offset,
                                  layout::kT46_NoMDEntries_block_length_offset,
                                  layout::kT46_NoMDEntries_entry_bytes, context, body_origin);
  value.entries.reserve(entries.count);
  for (std::uint8_t i = 0; i < entries.count; ++i) {
    context.entry_ordinal = i;
    const auto entry =
        body.subspan(entries.entries_begin + static_cast<std::size_t>(i) * entries.entry_bytes,
                     entries.entry_bytes);
    NativeBookEntry row;
    row.entry_ordinal = i;
    row.price_mantissa = read_optional_signed<std::int64_t>(
        entry, layout::kT46_NoMDEntries_MDEntryPx_offset, layout::kT46_NoMDEntries_MDEntryPx_width,
        layout::kT46_NoMDEntries_MDEntryPx_null, context);
    row.size =
        read_optional_signed<std::int32_t>(entry, layout::kT46_NoMDEntries_MDEntrySize_offset,
                                           layout::kT46_NoMDEntries_MDEntrySize_width,
                                           layout::kT46_NoMDEntries_MDEntrySize_null, context);
    row.security_id =
        read_required_signed<std::int32_t>(entry, layout::kT46_NoMDEntries_SecurityID_offset,
                                           layout::kT46_NoMDEntries_SecurityID_width, context);
    context.security_id = row.security_id;
    row.report_sequence =
        read_required_unsigned<std::uint32_t>(entry, layout::kT46_NoMDEntries_RptSeq_offset,
                                              layout::kT46_NoMDEntries_RptSeq_width, context);
    row.number_of_orders =
        read_optional_signed<std::int32_t>(entry, layout::kT46_NoMDEntries_NumberOfOrders_offset,
                                           layout::kT46_NoMDEntries_NumberOfOrders_width,
                                           layout::kT46_NoMDEntries_NumberOfOrders_null, context);
    row.price_level =
        read_required_unsigned<std::uint8_t>(entry, layout::kT46_NoMDEntries_MDPriceLevel_offset,
                                             layout::kT46_NoMDEntries_MDPriceLevel_width, context);
    row.update_action = read_required_unsigned<std::uint8_t>(
        entry, layout::kT46_NoMDEntries_MDUpdateAction_offset,
        layout::kT46_NoMDEntries_MDUpdateAction_width, context);
    row.entry_type = static_cast<char>(
        read_required_unsigned<std::uint8_t>(entry, layout::kT46_NoMDEntries_MDEntryType_offset,
                                             layout::kT46_NoMDEntries_MDEntryType_width, context));
    row.tradeable_size =
        read_optional_signed<std::int32_t>(entry, layout::kT46_NoMDEntries_TradeableSize_offset,
                                           layout::kT46_NoMDEntries_TradeableSize_width,
                                           layout::kT46_NoMDEntries_TradeableSize_null, context);
    // A nonnull order count must be nonnegative; negatives are not a representable
    // population and must not reach the reducer as metadata.
    require(!row.number_of_orders || *row.number_of_orders >= 0, context, NativeError::numeric,
            body_origin + entries.entries_begin);
    value.entries.push_back(std::move(row));
  }
  context.entry_ordinal = 0;
  context.security_id.reset();
  cursor = entries.entries_begin + static_cast<std::size_t>(entries.count) * entries.entry_bytes;

  context.group_ordinal = 1;
  const auto orders = read_group(body, cursor, layout::kT46_NoOrderIDEntries_dimension_bytes,
                                 layout::kT46_NoOrderIDEntries_count_offset,
                                 layout::kT46_NoOrderIDEntries_block_length_offset,
                                 layout::kT46_NoOrderIDEntries_entry_bytes, context, body_origin);
  // Order-level data is outside the admitted subset: a nonempty group is unsupported
  // material, not a group to skip, even though its bytes are structurally decodable.
  require(orders.count == 0, context, NativeError::unsupported_material,
          body_origin + cursor + layout::kT46_NoOrderIDEntries_count_offset);
  cursor += orders.total_bytes;
  // The message must be fully consumed; declared padding is included in the root block.
  require(cursor == body.size(), context, NativeError::unconsumed_bytes, body_origin + cursor);
  return value;
}

// Decode template 48, including the order group that must be present and empty.
NativeTradeSummary decode_trade_summary(std::span<const std::uint8_t> body, Context &context,
                                        std::size_t body_origin) {
  NativeTradeSummary value;
  const auto root = body.first(layout::kT48_root_block);
  value.transact_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT48_TransactTime_offset, layout::kT48_TransactTime_width, context);
  value.match_event_indicator =
      read_required_unsigned<std::uint8_t>(root, layout::kT48_MatchEventIndicator_offset,
                                           layout::kT48_MatchEventIndicator_width, context);
  std::size_t cursor = layout::kT48_root_block;

  context.group_ordinal = 0;
  const auto entries = read_group(body, cursor, layout::kT48_NoMDEntries_dimension_bytes,
                                  layout::kT48_NoMDEntries_count_offset,
                                  layout::kT48_NoMDEntries_block_length_offset,
                                  layout::kT48_NoMDEntries_entry_bytes, context, body_origin);
  value.entries.reserve(entries.count);
  for (std::uint8_t i = 0; i < entries.count; ++i) {
    context.entry_ordinal = i;
    const auto entry =
        body.subspan(entries.entries_begin + static_cast<std::size_t>(i) * entries.entry_bytes,
                     entries.entry_bytes);
    NativeTradeEntry row;
    row.entry_ordinal = i;
    // Price and size are required in template 48, so INT64_MAX/INT32_MAX here are
    // numeric boundary values rather than absent fields.
    row.price_mantissa =
        read_required_signed<std::int64_t>(entry, layout::kT48_NoMDEntries_MDEntryPx_offset,
                                           layout::kT48_NoMDEntries_MDEntryPx_width, context);
    row.size =
        read_required_signed<std::int32_t>(entry, layout::kT48_NoMDEntries_MDEntrySize_offset,
                                           layout::kT48_NoMDEntries_MDEntrySize_width, context);
    row.security_id =
        read_required_signed<std::int32_t>(entry, layout::kT48_NoMDEntries_SecurityID_offset,
                                           layout::kT48_NoMDEntries_SecurityID_width, context);
    context.security_id = row.security_id;
    row.report_sequence =
        read_required_unsigned<std::uint32_t>(entry, layout::kT48_NoMDEntries_RptSeq_offset,
                                              layout::kT48_NoMDEntries_RptSeq_width, context);
    row.number_of_orders =
        read_required_signed<std::int32_t>(entry, layout::kT48_NoMDEntries_NumberOfOrders_offset,
                                           layout::kT48_NoMDEntries_NumberOfOrders_width, context);
    row.aggressor_side =
        read_optional_unsigned<std::uint8_t>(entry, layout::kT48_NoMDEntries_AggressorSide_offset,
                                             layout::kT48_NoMDEntries_AggressorSide_width,
                                             layout::kT48_NoMDEntries_AggressorSide_null, context);
    row.update_action = read_required_unsigned<std::uint8_t>(
        entry, layout::kT48_NoMDEntries_MDUpdateAction_offset,
        layout::kT48_NoMDEntries_MDUpdateAction_width, context);
    row.trade_entry_id = read_optional_unsigned<std::uint32_t>(
        entry, layout::kT48_NoMDEntries_MDTradeEntryID_offset,
        layout::kT48_NoMDEntries_MDTradeEntryID_width, layout::kT48_NoMDEntries_MDTradeEntryID_null,
        context);
    // Only MDUpdateAction 0 (new trade) is in this publisher subset. Change, delete
    // and correction semantics must not silently decrement benchmark volume.
    require(row.update_action == 0, context, NativeError::unsupported_material,
            body_origin + entries.entries_begin +
                static_cast<std::size_t>(i) * entries.entry_bytes +
                layout::kT48_NoMDEntries_MDUpdateAction_offset);
    // A trade print must carry positive size; the order count must be nonnegative and
    // zero means unavailable rather than "no orders participated".
    require(row.size > 0, context, NativeError::numeric,
            body_origin + entries.entries_begin +
                static_cast<std::size_t>(i) * entries.entry_bytes +
                layout::kT48_NoMDEntries_MDEntrySize_offset);
    require(row.number_of_orders >= 0, context, NativeError::numeric,
            body_origin + entries.entries_begin +
                static_cast<std::size_t>(i) * entries.entry_bytes +
                layout::kT48_NoMDEntries_NumberOfOrders_offset);
    value.entries.push_back(std::move(row));
  }
  context.entry_ordinal = 0;
  context.security_id.reset();
  cursor = entries.entries_begin + static_cast<std::size_t>(entries.count) * entries.entry_bytes;

  context.group_ordinal = 1;
  const auto orders = read_group(body, cursor, layout::kT48_NoOrderIDEntries_dimension_bytes,
                                 layout::kT48_NoOrderIDEntries_count_offset,
                                 layout::kT48_NoOrderIDEntries_block_length_offset,
                                 layout::kT48_NoOrderIDEntries_entry_bytes, context, body_origin);
  require(orders.count == 0, context, NativeError::unsupported_material,
          body_origin + cursor + layout::kT48_NoOrderIDEntries_count_offset);
  cursor += orders.total_bytes;
  require(cursor == body.size(), context, NativeError::unconsumed_bytes, body_origin + cursor);
  return value;
}

// Decode template 52.
NativeSnapshotRefresh decode_snapshot(std::span<const std::uint8_t> body, Context &context,
                                      std::size_t body_origin) {
  NativeSnapshotRefresh value;
  const auto root = body.first(layout::kT52_root_block);
  value.last_msg_seq_num_processed =
      read_required_unsigned<std::uint32_t>(root, layout::kT52_LastMsgSeqNumProcessed_offset,
                                            layout::kT52_LastMsgSeqNumProcessed_width, context);
  value.total_num_reports = read_required_unsigned<std::uint32_t>(
      root, layout::kT52_TotNumReports_offset, layout::kT52_TotNumReports_width, context);
  value.security_id = read_required_signed<std::int32_t>(root, layout::kT52_SecurityID_offset,
                                                         layout::kT52_SecurityID_width, context);
  context.security_id = value.security_id;
  value.report_sequence = read_required_unsigned<std::uint32_t>(root, layout::kT52_RptSeq_offset,
                                                                layout::kT52_RptSeq_width, context);
  value.transact_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT52_TransactTime_offset, layout::kT52_TransactTime_width, context);
  value.last_update_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT52_LastUpdateTime_offset, layout::kT52_LastUpdateTime_width, context);
  value.trade_date = read_optional_unsigned<std::uint16_t>(root, layout::kT52_TradeDate_offset,
                                                           layout::kT52_TradeDate_width,
                                                           layout::kT52_TradeDate_null, context);
  value.trading_status = read_optional_unsigned<std::uint8_t>(
      root, layout::kT52_MDSecurityTradingStatus_offset, layout::kT52_MDSecurityTradingStatus_width,
      layout::kT52_MDSecurityTradingStatus_null, context);
  value.high_limit_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT52_HighLimitPrice_offset, layout::kT52_HighLimitPrice_width,
      layout::kT52_HighLimitPrice_null, context);
  value.low_limit_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT52_LowLimitPrice_offset, layout::kT52_LowLimitPrice_width,
      layout::kT52_LowLimitPrice_null, context);
  value.max_variation_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT52_MaxPriceVariation_offset, layout::kT52_MaxPriceVariation_width,
      layout::kT52_MaxPriceVariation_null, context);
  std::size_t cursor = layout::kT52_root_block;

  context.group_ordinal = 0;
  const auto entries = read_group(body, cursor, layout::kT52_NoMDEntries_dimension_bytes,
                                  layout::kT52_NoMDEntries_count_offset,
                                  layout::kT52_NoMDEntries_block_length_offset,
                                  layout::kT52_NoMDEntries_entry_bytes, context, body_origin);
  value.entries.reserve(entries.count);
  for (std::uint8_t i = 0; i < entries.count; ++i) {
    context.entry_ordinal = i;
    const auto entry =
        body.subspan(entries.entries_begin + static_cast<std::size_t>(i) * entries.entry_bytes,
                     entries.entry_bytes);
    NativeSnapshotEntry row;
    row.entry_ordinal = i;
    row.price_mantissa = read_optional_signed<std::int64_t>(
        entry, layout::kT52_NoMDEntries_MDEntryPx_offset, layout::kT52_NoMDEntries_MDEntryPx_width,
        layout::kT52_NoMDEntries_MDEntryPx_null, context);
    row.size =
        read_optional_signed<std::int32_t>(entry, layout::kT52_NoMDEntries_MDEntrySize_offset,
                                           layout::kT52_NoMDEntries_MDEntrySize_width,
                                           layout::kT52_NoMDEntries_MDEntrySize_null, context);
    row.number_of_orders =
        read_optional_signed<std::int32_t>(entry, layout::kT52_NoMDEntries_NumberOfOrders_offset,
                                           layout::kT52_NoMDEntries_NumberOfOrders_width,
                                           layout::kT52_NoMDEntries_NumberOfOrders_null, context);
    row.price_level =
        read_optional_signed<std::int8_t>(entry, layout::kT52_NoMDEntries_MDPriceLevel_offset,
                                          layout::kT52_NoMDEntries_MDPriceLevel_width,
                                          layout::kT52_NoMDEntries_MDPriceLevel_null, context);
    row.trading_reference_date = read_optional_unsigned<std::uint16_t>(
        entry, layout::kT52_NoMDEntries_TradingReferenceDate_offset,
        layout::kT52_NoMDEntries_TradingReferenceDate_width,
        layout::kT52_NoMDEntries_TradingReferenceDate_null, context);
    row.open_close_settl_flag = read_optional_unsigned<std::uint8_t>(
        entry, layout::kT52_NoMDEntries_OpenCloseSettlFlag_offset,
        layout::kT52_NoMDEntries_OpenCloseSettlFlag_width,
        layout::kT52_NoMDEntries_OpenCloseSettlFlag_null, context);
    row.settl_price_type = read_required_unsigned<std::uint8_t>(
        entry, layout::kT52_NoMDEntries_SettlPriceType_offset,
        layout::kT52_NoMDEntries_SettlPriceType_width, context);
    row.entry_type = static_cast<char>(
        read_required_unsigned<std::uint8_t>(entry, layout::kT52_NoMDEntries_MDEntryType_offset,
                                             layout::kT52_NoMDEntries_MDEntryType_width, context));
    require(!row.number_of_orders || *row.number_of_orders >= 0, context, NativeError::numeric,
            body_origin + entries.entries_begin);
    value.entries.push_back(std::move(row));
  }
  context.entry_ordinal = 0;
  cursor = entries.entries_begin + static_cast<std::size_t>(entries.count) * entries.entry_bytes;
  require(cursor == body.size(), context, NativeError::unconsumed_bytes, body_origin + cursor);
  return value;
}

// Decode the four definition groups shared by templates 54 and 56, then the leg group
// for template 56. The cursor advances in declared wire order; every group is walked
// even when its count is zero, because the dimensions are always consumed.
std::size_t decode_definition_groups(std::span<const std::uint8_t> body, std::size_t cursor,
                                     NativeDefinition &value, Context &context,
                                     std::size_t body_origin) {
  const bool spread = value.spread;
  context.group_ordinal = 0;
  const auto events = read_group(
      body, cursor,
      spread ? layout::kT56_NoEvents_dimension_bytes : layout::kT54_NoEvents_dimension_bytes,
      spread ? layout::kT56_NoEvents_count_offset : layout::kT54_NoEvents_count_offset,
      spread ? layout::kT56_NoEvents_block_length_offset
             : layout::kT54_NoEvents_block_length_offset,
      spread ? layout::kT56_NoEvents_entry_bytes : layout::kT54_NoEvents_entry_bytes, context,
      body_origin);
  for (std::uint8_t i = 0; i < events.count; ++i) {
    context.entry_ordinal = i;
    const auto entry =
        body.subspan(events.entries_begin + static_cast<std::size_t>(i) * events.entry_bytes,
                     events.entry_bytes);
    NativeDefinitionEvent row;
    row.event_type = read_required_unsigned<std::uint8_t>(
        entry,
        spread ? layout::kT56_NoEvents_EventType_offset : layout::kT54_NoEvents_EventType_offset,
        spread ? layout::kT56_NoEvents_EventType_width : layout::kT54_NoEvents_EventType_width,
        context);
    row.event_time = read_required_unsigned<std::uint64_t>(
        entry,
        spread ? layout::kT56_NoEvents_EventTime_offset : layout::kT54_NoEvents_EventTime_offset,
        spread ? layout::kT56_NoEvents_EventTime_width : layout::kT54_NoEvents_EventTime_width,
        context);
    value.events.push_back(row);
  }
  context.entry_ordinal = 0;
  cursor = events.entries_begin + static_cast<std::size_t>(events.count) * events.entry_bytes;

  context.group_ordinal = 1;
  const auto feeds = read_group(
      body, cursor,
      spread ? layout::kT56_NoMDFeedTypes_dimension_bytes
             : layout::kT54_NoMDFeedTypes_dimension_bytes,
      spread ? layout::kT56_NoMDFeedTypes_count_offset : layout::kT54_NoMDFeedTypes_count_offset,
      spread ? layout::kT56_NoMDFeedTypes_block_length_offset
             : layout::kT54_NoMDFeedTypes_block_length_offset,
      spread ? layout::kT56_NoMDFeedTypes_entry_bytes : layout::kT54_NoMDFeedTypes_entry_bytes,
      context, body_origin);
  for (std::uint8_t i = 0; i < feeds.count; ++i) {
    context.entry_ordinal = i;
    const auto entry = body.subspan(
        feeds.entries_begin + static_cast<std::size_t>(i) * feeds.entry_bytes, feeds.entry_bytes);
    NativeFeedType row;
    row.feed = read_text(entry,
                         spread ? layout::kT56_NoMDFeedTypes_MDFeedType_offset
                                : layout::kT54_NoMDFeedTypes_MDFeedType_offset,
                         spread ? layout::kT56_NoMDFeedTypes_MDFeedType_width
                                : layout::kT54_NoMDFeedTypes_MDFeedType_width,
                         context);
    row.market_depth =
        read_required_signed<std::int8_t>(entry,
                                          spread ? layout::kT56_NoMDFeedTypes_MarketDepth_offset
                                                 : layout::kT54_NoMDFeedTypes_MarketDepth_offset,
                                          spread ? layout::kT56_NoMDFeedTypes_MarketDepth_width
                                                 : layout::kT54_NoMDFeedTypes_MarketDepth_width,
                                          context);
    value.feeds.push_back(std::move(row));
  }
  context.entry_ordinal = 0;
  cursor = feeds.entries_begin + static_cast<std::size_t>(feeds.count) * feeds.entry_bytes;

  context.group_ordinal = 2;
  const auto attributes = read_group(
      body, cursor,
      spread ? layout::kT56_NoInstAttrib_dimension_bytes
             : layout::kT54_NoInstAttrib_dimension_bytes,
      spread ? layout::kT56_NoInstAttrib_count_offset : layout::kT54_NoInstAttrib_count_offset,
      spread ? layout::kT56_NoInstAttrib_block_length_offset
             : layout::kT54_NoInstAttrib_block_length_offset,
      spread ? layout::kT56_NoInstAttrib_entry_bytes : layout::kT54_NoInstAttrib_entry_bytes,
      context, body_origin);
  for (std::uint8_t i = 0; i < attributes.count; ++i) {
    context.entry_ordinal = i;
    const auto entry = body.subspan(attributes.entries_begin +
                                        static_cast<std::size_t>(i) * attributes.entry_bytes,
                                    attributes.entry_bytes);
    value.instrument_attributes.push_back(read_required_unsigned<std::uint32_t>(
        entry,
        spread ? layout::kT56_NoInstAttrib_InstAttribValue_offset
               : layout::kT54_NoInstAttrib_InstAttribValue_offset,
        spread ? layout::kT56_NoInstAttrib_InstAttribValue_width
               : layout::kT54_NoInstAttrib_InstAttribValue_width,
        context));
  }
  context.entry_ordinal = 0;
  cursor = attributes.entries_begin +
           static_cast<std::size_t>(attributes.count) * attributes.entry_bytes;

  context.group_ordinal = 3;
  const auto lots = read_group(
      body, cursor,
      spread ? layout::kT56_NoLotTypeRules_dimension_bytes
             : layout::kT54_NoLotTypeRules_dimension_bytes,
      spread ? layout::kT56_NoLotTypeRules_count_offset : layout::kT54_NoLotTypeRules_count_offset,
      spread ? layout::kT56_NoLotTypeRules_block_length_offset
             : layout::kT54_NoLotTypeRules_block_length_offset,
      spread ? layout::kT56_NoLotTypeRules_entry_bytes : layout::kT54_NoLotTypeRules_entry_bytes,
      context, body_origin);
  for (std::uint8_t i = 0; i < lots.count; ++i) {
    context.entry_ordinal = i;
    const auto entry = body.subspan(
        lots.entries_begin + static_cast<std::size_t>(i) * lots.entry_bytes, lots.entry_bytes);
    NativeLotTypeRule row;
    row.lot_type =
        read_required_signed<std::int8_t>(entry,
                                          spread ? layout::kT56_NoLotTypeRules_LotType_offset
                                                 : layout::kT54_NoLotTypeRules_LotType_offset,
                                          spread ? layout::kT56_NoLotTypeRules_LotType_width
                                                 : layout::kT54_NoLotTypeRules_LotType_width,
                                          context);
    row.min_lot_size =
        read_optional_signed<std::int32_t>(entry,
                                           spread ? layout::kT56_NoLotTypeRules_MinLotSize_offset
                                                  : layout::kT54_NoLotTypeRules_MinLotSize_offset,
                                           spread ? layout::kT56_NoLotTypeRules_MinLotSize_width
                                                  : layout::kT54_NoLotTypeRules_MinLotSize_width,
                                           spread ? layout::kT56_NoLotTypeRules_MinLotSize_null
                                                  : layout::kT54_NoLotTypeRules_MinLotSize_null,
                                           context);
    value.lot_type_rules.push_back(row);
  }
  context.entry_ordinal = 0;
  cursor = lots.entries_begin + static_cast<std::size_t>(lots.count) * lots.entry_bytes;

  if (spread) {
    context.group_ordinal = 4;
    const auto legs =
        read_group(body, cursor, layout::kT56_NoLegs_dimension_bytes,
                   layout::kT56_NoLegs_count_offset, layout::kT56_NoLegs_block_length_offset,
                   layout::kT56_NoLegs_entry_bytes, context, body_origin);
    for (std::uint8_t i = 0; i < legs.count; ++i) {
      context.entry_ordinal = i;
      const auto entry = body.subspan(
          legs.entries_begin + static_cast<std::size_t>(i) * legs.entry_bytes, legs.entry_bytes);
      NativeDefinitionLeg row;
      row.security_id =
          read_required_signed<std::int32_t>(entry, layout::kT56_NoLegs_LegSecurityID_offset,
                                             layout::kT56_NoLegs_LegSecurityID_width, context);
      row.side = read_required_unsigned<std::uint8_t>(entry, layout::kT56_NoLegs_LegSide_offset,
                                                      layout::kT56_NoLegs_LegSide_width, context);
      row.ratio = read_required_signed<std::int8_t>(entry, layout::kT56_NoLegs_LegRatioQty_offset,
                                                    layout::kT56_NoLegs_LegRatioQty_width, context);
      row.price_mantissa = read_optional_signed<std::int64_t>(
          entry, layout::kT56_NoLegs_LegPrice_offset, layout::kT56_NoLegs_LegPrice_width,
          layout::kT56_NoLegs_LegPrice_null, context);
      row.option_delta =
          read_optional_signed<std::int32_t>(entry, layout::kT56_NoLegs_LegOptionDelta_offset,
                                             layout::kT56_NoLegs_LegOptionDelta_width,
                                             layout::kT56_NoLegs_LegOptionDelta_null, context);
      value.legs.push_back(row);
    }
    context.entry_ordinal = 0;
    cursor = legs.entries_begin + static_cast<std::size_t>(legs.count) * legs.entry_bytes;
  }
  return cursor;
}

// Decode template 54's root block and its four groups.
NativeDefinition decode_future_definition(std::span<const std::uint8_t> body, Context &context,
                                          std::size_t body_origin) {
  NativeDefinition value;
  value.spread = false;
  const auto root = body.first(layout::kT54_root_block);
  value.match_event_indicator =
      read_required_unsigned<std::uint8_t>(root, layout::kT54_MatchEventIndicator_offset,
                                           layout::kT54_MatchEventIndicator_width, context);
  value.total_num_reports = read_optional_unsigned<std::uint32_t>(
      root, layout::kT54_TotNumReports_offset, layout::kT54_TotNumReports_width,
      layout::kT54_TotNumReports_null, context);
  value.security_update_action = static_cast<char>(
      read_required_unsigned<std::uint8_t>(root, layout::kT54_SecurityUpdateAction_offset,
                                           layout::kT54_SecurityUpdateAction_width, context));
  value.last_update_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT54_LastUpdateTime_offset, layout::kT54_LastUpdateTime_width, context);
  value.trading_status = read_optional_unsigned<std::uint8_t>(
      root, layout::kT54_MDSecurityTradingStatus_offset, layout::kT54_MDSecurityTradingStatus_width,
      layout::kT54_MDSecurityTradingStatus_null, context);
  value.appl_id = read_required_signed<std::int16_t>(root, layout::kT54_ApplID_offset,
                                                     layout::kT54_ApplID_width, context);
  value.market_segment_id = read_required_unsigned<std::uint8_t>(
      root, layout::kT54_MarketSegmentID_offset, layout::kT54_MarketSegmentID_width, context);
  value.underlying_product = read_required_unsigned<std::uint8_t>(
      root, layout::kT54_UnderlyingProduct_offset, layout::kT54_UnderlyingProduct_width, context);
  value.security_exchange = read_text(root, layout::kT54_SecurityExchange_offset,
                                      layout::kT54_SecurityExchange_width, context);
  value.security_group =
      read_text(root, layout::kT54_SecurityGroup_offset, layout::kT54_SecurityGroup_width, context);
  value.asset = read_text(root, layout::kT54_Asset_offset, layout::kT54_Asset_width, context);
  value.symbol = read_text(root, layout::kT54_Symbol_offset, layout::kT54_Symbol_width, context);
  value.security_id = read_required_signed<std::int32_t>(root, layout::kT54_SecurityID_offset,
                                                         layout::kT54_SecurityID_width, context);
  context.security_id = value.security_id;
  value.security_type =
      read_text(root, layout::kT54_SecurityType_offset, layout::kT54_SecurityType_width, context);
  value.cfi_code =
      read_text(root, layout::kT54_CFICode_offset, layout::kT54_CFICode_width, context);
  value.maturity_year = read_optional_unsigned<std::uint16_t>(
      root, layout::kT54_MaturityMonthYear_year_offset, layout::kT54_MaturityMonthYear_year_width,
      layout::kT54_MaturityMonthYear_year_null, context);
  value.maturity_month = read_optional_unsigned<std::uint8_t>(
      root, layout::kT54_MaturityMonthYear_month_offset, layout::kT54_MaturityMonthYear_month_width,
      layout::kT54_MaturityMonthYear_month_null, context);
  value.maturity_day = read_optional_unsigned<std::uint8_t>(
      root, layout::kT54_MaturityMonthYear_day_offset, layout::kT54_MaturityMonthYear_day_width,
      layout::kT54_MaturityMonthYear_day_null, context);
  value.maturity_week = read_optional_unsigned<std::uint8_t>(
      root, layout::kT54_MaturityMonthYear_week_offset, layout::kT54_MaturityMonthYear_week_width,
      layout::kT54_MaturityMonthYear_week_null, context);
  value.currency =
      read_text(root, layout::kT54_Currency_offset, layout::kT54_Currency_width, context);
  value.settl_currency =
      read_text(root, layout::kT54_SettlCurrency_offset, layout::kT54_SettlCurrency_width, context);
  value.match_algorithm = static_cast<char>(read_required_unsigned<std::uint8_t>(
      root, layout::kT54_MatchAlgorithm_offset, layout::kT54_MatchAlgorithm_width, context));
  value.min_trade_vol = read_required_unsigned<std::uint32_t>(
      root, layout::kT54_MinTradeVol_offset, layout::kT54_MinTradeVol_width, context);
  value.max_trade_vol = read_required_unsigned<std::uint32_t>(
      root, layout::kT54_MaxTradeVol_offset, layout::kT54_MaxTradeVol_width, context);
  // Template 54 declares MinPriceIncrement required; the projection stores it as
  // present so the resolver can apply one tick rule to both definition templates.
  value.min_price_increment_mantissa = read_required_signed<std::int64_t>(
      root, layout::kT54_MinPriceIncrement_offset, layout::kT54_MinPriceIncrement_width, context);
  value.display_factor_mantissa = read_required_signed<std::int64_t>(
      root, layout::kT54_DisplayFactor_offset, layout::kT54_DisplayFactor_width, context);
  value.unit_of_measure_qty_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT54_UnitOfMeasureQty_offset, layout::kT54_UnitOfMeasureQty_width,
      layout::kT54_UnitOfMeasureQty_null, context);
  value.min_price_increment_amount_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT54_MinPriceIncrementAmount_offset, layout::kT54_MinPriceIncrementAmount_width,
      layout::kT54_MinPriceIncrementAmount_null, context);
  value.user_defined_instrument = static_cast<char>(
      read_required_unsigned<std::uint8_t>(root, layout::kT54_UserDefinedInstrument_offset,
                                           layout::kT54_UserDefinedInstrument_width, context));
  value.instrument_guid = read_optional_unsigned<std::uint64_t>(
      root, layout::kT54_InstrumentGUID_offset, layout::kT54_InstrumentGUID_width,
      layout::kT54_InstrumentGUID_null, context);
  const auto cursor =
      decode_definition_groups(body, layout::kT54_root_block, value, context, body_origin);
  require(cursor == body.size(), context, NativeError::unconsumed_bytes, body_origin + cursor);
  return value;
}

// Decode template 56's root block, its four shared groups and its leg group.
NativeDefinition decode_spread_definition(std::span<const std::uint8_t> body, Context &context,
                                          std::size_t body_origin) {
  NativeDefinition value;
  value.spread = true;
  const auto root = body.first(layout::kT56_root_block);
  value.match_event_indicator =
      read_required_unsigned<std::uint8_t>(root, layout::kT56_MatchEventIndicator_offset,
                                           layout::kT56_MatchEventIndicator_width, context);
  value.total_num_reports = read_optional_unsigned<std::uint32_t>(
      root, layout::kT56_TotNumReports_offset, layout::kT56_TotNumReports_width,
      layout::kT56_TotNumReports_null, context);
  value.security_update_action = static_cast<char>(
      read_required_unsigned<std::uint8_t>(root, layout::kT56_SecurityUpdateAction_offset,
                                           layout::kT56_SecurityUpdateAction_width, context));
  value.last_update_time = read_required_unsigned<std::uint64_t>(
      root, layout::kT56_LastUpdateTime_offset, layout::kT56_LastUpdateTime_width, context);
  value.trading_status = read_optional_unsigned<std::uint8_t>(
      root, layout::kT56_MDSecurityTradingStatus_offset, layout::kT56_MDSecurityTradingStatus_width,
      layout::kT56_MDSecurityTradingStatus_null, context);
  value.appl_id = read_required_signed<std::int16_t>(root, layout::kT56_ApplID_offset,
                                                     layout::kT56_ApplID_width, context);
  value.market_segment_id = read_required_unsigned<std::uint8_t>(
      root, layout::kT56_MarketSegmentID_offset, layout::kT56_MarketSegmentID_width, context);
  value.underlying_product = read_optional_unsigned<std::uint8_t>(
      root, layout::kT56_UnderlyingProduct_offset, layout::kT56_UnderlyingProduct_width,
      layout::kT56_UnderlyingProduct_null, context);
  value.security_exchange = read_text(root, layout::kT56_SecurityExchange_offset,
                                      layout::kT56_SecurityExchange_width, context);
  value.security_group =
      read_text(root, layout::kT56_SecurityGroup_offset, layout::kT56_SecurityGroup_width, context);
  value.asset = read_text(root, layout::kT56_Asset_offset, layout::kT56_Asset_width, context);
  value.symbol = read_text(root, layout::kT56_Symbol_offset, layout::kT56_Symbol_width, context);
  value.security_id = read_required_signed<std::int32_t>(root, layout::kT56_SecurityID_offset,
                                                         layout::kT56_SecurityID_width, context);
  context.security_id = value.security_id;
  value.security_type =
      read_text(root, layout::kT56_SecurityType_offset, layout::kT56_SecurityType_width, context);
  value.cfi_code =
      read_text(root, layout::kT56_CFICode_offset, layout::kT56_CFICode_width, context);
  value.maturity_year = read_optional_unsigned<std::uint16_t>(
      root, layout::kT56_MaturityMonthYear_year_offset, layout::kT56_MaturityMonthYear_year_width,
      layout::kT56_MaturityMonthYear_year_null, context);
  value.maturity_month = read_optional_unsigned<std::uint8_t>(
      root, layout::kT56_MaturityMonthYear_month_offset, layout::kT56_MaturityMonthYear_month_width,
      layout::kT56_MaturityMonthYear_month_null, context);
  value.maturity_day = read_optional_unsigned<std::uint8_t>(
      root, layout::kT56_MaturityMonthYear_day_offset, layout::kT56_MaturityMonthYear_day_width,
      layout::kT56_MaturityMonthYear_day_null, context);
  value.maturity_week = read_optional_unsigned<std::uint8_t>(
      root, layout::kT56_MaturityMonthYear_week_offset, layout::kT56_MaturityMonthYear_week_width,
      layout::kT56_MaturityMonthYear_week_null, context);
  value.currency =
      read_text(root, layout::kT56_Currency_offset, layout::kT56_Currency_width, context);
  value.security_sub_type = read_text(root, layout::kT56_SecuritySubType_offset,
                                      layout::kT56_SecuritySubType_width, context);
  value.user_defined_instrument = static_cast<char>(
      read_required_unsigned<std::uint8_t>(root, layout::kT56_UserDefinedInstrument_offset,
                                           layout::kT56_UserDefinedInstrument_width, context));
  value.match_algorithm = static_cast<char>(read_required_unsigned<std::uint8_t>(
      root, layout::kT56_MatchAlgorithm_offset, layout::kT56_MatchAlgorithm_width, context));
  value.min_trade_vol = read_required_unsigned<std::uint32_t>(
      root, layout::kT56_MinTradeVol_offset, layout::kT56_MinTradeVol_width, context);
  value.max_trade_vol = read_required_unsigned<std::uint32_t>(
      root, layout::kT56_MaxTradeVol_offset, layout::kT56_MaxTradeVol_width, context);
  value.min_price_increment_mantissa = read_optional_signed<std::int64_t>(
      root, layout::kT56_MinPriceIncrement_offset, layout::kT56_MinPriceIncrement_width,
      layout::kT56_MinPriceIncrement_null, context);
  value.display_factor_mantissa = read_required_signed<std::int64_t>(
      root, layout::kT56_DisplayFactor_offset, layout::kT56_DisplayFactor_width, context);
  value.instrument_guid = read_optional_unsigned<std::uint64_t>(
      root, layout::kT56_InstrumentGUID_offset, layout::kT56_InstrumentGUID_width,
      layout::kT56_InstrumentGUID_null, context);
  const auto cursor =
      decode_definition_groups(body, layout::kT56_root_block, value, context, body_origin);
  require(cursor == body.size(), context, NativeError::unconsumed_bytes, body_origin + cursor);
  return value;
}

// Return the pinned root block length of a supported template.
std::uint16_t pinned_root_block(std::uint16_t template_id) noexcept {
  switch (template_id) {
  case 30:
    return layout::kT30_root_block;
  case 46:
    return layout::kT46_root_block;
  case 48:
    return layout::kT48_root_block;
  case 52:
    return layout::kT52_root_block;
  case 54:
    return layout::kT54_root_block;
  default:
    return layout::kT56_root_block;
  }
}

// Decide whether a supported template may appear on a delivery feed.
//
// A correct template on the wrong feed is a feed-identity failure: the receiver must
// not reinterpret the stream from its payload, because the delivery identity comes
// from the resolved registry, not from bytes.
bool template_allowed_on_feed(std::uint16_t template_id, contracts::FeedKind feed) noexcept {
  switch (feed) {
  case contracts::FeedKind::incremental:
    return template_id == 30 || template_id == 46 || template_id == 48;
  case contracts::FeedKind::snapshot:
    return template_id == 52;
  case contracts::FeedKind::definition:
    return template_id == 54 || template_id == 56;
  }
  return false;
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *native_error_name(NativeError error) noexcept {
  switch (error) {
  case NativeError::none:
    return "NONE";
  case NativeError::packet_bound:
    return "NATIVE_PACKET_BOUND";
  case NativeError::message_length:
    return "NATIVE_MESSAGE_LENGTH";
  case NativeError::schema_version:
    return "NATIVE_SCHEMA_VERSION";
  case NativeError::root_length:
    return "NATIVE_ROOT_LENGTH";
  case NativeError::group_length:
    return "NATIVE_GROUP_LENGTH";
  case NativeError::unconsumed_bytes:
    return "NATIVE_UNCONSUMED_BYTES";
  case NativeError::unsupported_material:
    return "NATIVE_UNSUPPORTED_MATERIAL";
  case NativeError::feed_mismatch:
    return "NATIVE_FEED_MISMATCH";
  case NativeError::numeric:
    return "NATIVE_NUMERIC";
  }
  return "NATIVE_UNKNOWN";
}

// Expose the generated constants' descriptor identity for admission comparison.
std::string_view layout_descriptor_sha256() noexcept { return layout::kDescriptorSha256; }

// Decode and fully validate one datagram; see the header for the admission contract.
NativeDecodeResult decode_native_datagram(std::span<const std::uint8_t> bytes,
                                          contracts::FeedKind feed) {
  Context context;
  try {
    // Envelope first: a truncated prefix is never decoded as a full packet, and an
    // oversized payload is rejected rather than trimmed to a plausible length.
    require(bytes.size() >= kPacketHeaderBytes && bytes.size() <= kMaxDatagramBytes, context,
            NativeError::packet_bound, 0);
    NativeDatagram datagram;
    datagram.packet_sequence = static_cast<std::uint32_t>(read_unsigned(bytes, 0, 4, context));
    datagram.sending_time = read_unsigned(bytes, 4, 8, context);
    // Zero is not a delivery sequence in any native domain, so it cannot seed a cursor.
    require(datagram.packet_sequence != 0, context, NativeError::packet_bound, 0);

    std::size_t cursor = kPacketHeaderBytes;
    std::uint32_t ordinal = 0;
    while (cursor < bytes.size()) {
      context.message_ordinal = ordinal;
      context.group_ordinal = 0;
      context.entry_ordinal = 0;
      context.template_id = 0;
      context.security_id.reset();
      // The ten-byte message header must be fully contained before any field is read.
      require(bytes.size() - cursor >= kMessageHeaderBytes, context, NativeError::message_length,
              cursor);
      const auto message_size = read_unsigned(bytes, cursor, 2, context);
      const auto block_length = read_unsigned(bytes, cursor + 2, 2, context);
      const auto template_id =
          static_cast<std::uint16_t>(read_unsigned(bytes, cursor + 4, 2, context));
      const auto schema_id =
          static_cast<std::uint16_t>(read_unsigned(bytes, cursor + 6, 2, context));
      const auto version = static_cast<std::uint16_t>(read_unsigned(bytes, cursor + 8, 2, context));
      context.template_id = template_id;
      // MsgSize covers the header and all groups, so it both bounds and is bounded.
      require(message_size >= kMessageHeaderBytes, context, NativeError::message_length, cursor);
      require(message_size <= bytes.size() - cursor, context, NativeError::message_length, cursor);
      require(schema_id == layout::kSchemaId && version == layout::kSchemaVersion, context,
              NativeError::schema_version, cursor + 6);
      const auto supported =
          std::find(layout::kSupportedTemplates.begin(), layout::kSupportedTemplates.end(),
                    template_id) != layout::kSupportedTemplates.end();
      // Every unknown template is material: there is no harmless-skip list, and a
      // SecurityID offset is never guessed inside an unknown layout.
      require(supported, context, NativeError::unsupported_material, cursor + 4);
      require(template_allowed_on_feed(template_id, feed), context, NativeError::feed_mismatch,
              cursor + 4);
      // A longer declared root is not accepted as forward compatibility.
      require(block_length == pinned_root_block(template_id), context, NativeError::root_length,
              cursor + 2);
      const auto body_origin = cursor + kMessageHeaderBytes;
      const auto body = bytes.subspan(body_origin, message_size - kMessageHeaderBytes);
      require(body.size() >= block_length, context, NativeError::root_length, body_origin);

      NativeMessage message;
      message.block_length = static_cast<std::uint16_t>(block_length);
      message.template_id = template_id;
      message.schema_id = schema_id;
      message.version = version;
      message.ordinal = ordinal;
      message.begin = cursor;
      message.end = cursor + message_size;
      switch (template_id) {
      case 30:
        // Template 30 has no groups: its body is exactly the root block.
        require(body.size() == block_length, context, NativeError::unconsumed_bytes, body_origin);
        message.body = decode_security_status(body, context);
        break;
      case 46:
        message.body = decode_incremental_book(body, context, body_origin);
        break;
      case 48:
        message.body = decode_trade_summary(body, context, body_origin);
        break;
      case 52:
        message.body = decode_snapshot(body, context, body_origin);
        break;
      case 54:
        message.body = decode_future_definition(body, context, body_origin);
        break;
      default:
        message.body = decode_spread_definition(body, context, body_origin);
        break;
      }
      datagram.messages.push_back(std::move(message));
      cursor += message_size;
      // The packing bound is a framing invariant, so exceeding it is a length fault
      // rather than a configurable receiver limit.
      require(datagram.messages.size() <= kMaxMessagesPerDatagram, context,
              NativeError::message_length, cursor);
      ++ordinal;
    }
    // A message never spans datagrams, so the final message must end exactly at the
    // datagram boundary. Trailing bytes reject the whole datagram.
    require(cursor == bytes.size(), context, NativeError::unconsumed_bytes, cursor);
    return {DecodeFault{}, std::move(datagram)};
  } catch (const Failure &failure) {
    return {failure.fault, std::nullopt};
  } catch (const std::bad_alloc &) {
    // A bounded allocation failure is a resource fault with evidence, never an abort.
    return {DecodeFault{NativeError::packet_bound, 0, context.message_ordinal,
                        context.group_ordinal, context.entry_ordinal, context.template_id,
                        context.security_id},
            std::nullopt};
  }
}

// Convert a native mantissa to an exact scaled coefficient; see the header contract.
Result<std::int64_t> native_price_coefficient(std::int64_t mantissa, std::int64_t display_factor,
                                              unsigned scale) noexcept {
  // Both decimals have exponent -9, so the quotient's exponent is 18 - scale. Scales
  // above nine cannot cancel exactly in this native envelope and are refused here
  // rather than silently rounded.
  if (scale > 9)
    return Result<std::int64_t>::failure(NumericError::domain);
  // A nonpositive DisplayFactor would invert or annihilate the quote; the resolver
  // additionally requires the exact catalog-expected factor.
  if (display_factor <= 0)
    return Result<std::int64_t>::failure(NumericError::domain);
  // Cross-cancel first: dividing by 10^(18-scale) keeps the intermediate product at
  // mantissa x factor, which fits a 128-bit intermediate for every wire value.
  __int128 divisor = 1;
  for (unsigned i = 0; i < 18 - scale; ++i)
    divisor *= 10;
  // INT64_MIN is widened, never negated in i64.
  const __int128 product = static_cast<__int128>(mantissa) * static_cast<__int128>(display_factor);
  const __int128 quotient = product / divisor;
  // Truncating division is only acceptable when it is exact; a remainder is a
  // representation failure, not a value to round onto a tick.
  if (product != quotient * divisor)
    return Result<std::int64_t>::failure(NumericError::inexact);
  if (quotient > static_cast<__int128>(INT64_MAX) || quotient < static_cast<__int128>(INT64_MIN))
    return Result<std::int64_t>::failure(NumericError::overflow);
  return static_cast<std::int64_t>(quotient);
}

} // namespace atlas::market_data
