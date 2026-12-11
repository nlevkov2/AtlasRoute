// Independent literal SBE encoder shared by the receiver acceptance tests.
//
// Purpose and responsibilities
//   Assemble native datagrams, messages, groups and definition bodies from offsets and
//   widths transcribed by hand from the specification's reviewed template tables. It
//   is deliberately a second implementation of the wire layout: it never reads the
//   decoder's generated layout constants, so a wrong generated offset cannot cancel
//   out against a wrong expectation.
//
// Role in the architecture
//   Test-only input builder for `tests/market_data/*`. It is intentionally permissive:
//   tests must be able to emit malformed bytes, so nothing here validates, and the
//   production decoder must reject whatever a test declares invalid.
//
// Ownership and assumptions
//   * Every block is zero filled and written by explicit offset, so an unwritten byte
//     is observably zero rather than accidentally carrying a previous value.
//   * Optional fields are written as their field-specific null sentinels, and required
//     fields carry plain values, so the null-versus-boundary distinction is visible in
//     the fixtures themselves.
//   * This header includes Boost.Test because the builders assert their own
//     preconditions with BOOST_REQUIRE; include it only from a test translation unit.
#pragma once
#include <atlas/contracts/native.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <boost/test/included/unit_test.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace atlas::market_data::vectors {

// Reviewed framing constants, transcribed from the specification's §4.2 table.
constexpr std::size_t kPacketHeader = 12, kMessageHeader = 10;
// Reviewed root block lengths of the six admitted templates, from the §4.1 table.
constexpr std::uint16_t kRoot30 = 30, kRoot46 = 11, kRoot48 = 11, kRoot52 = 59, kRoot54 = 224,
                        kRoot56 = 255;
// Reviewed group entry widths, from the §4.1 table.
constexpr std::uint16_t kEntry46 = 32, kOrders46 = 24, kEntry48 = 32, kOrders48 = 16, kEntry52 = 22,
                        kEvents = 9, kFeeds = 4, kAttribs = 4, kLotRules = 5, kLegs = 18;

// A fixed-size block written by explicit offset, so each test writes exactly the
// field it means and every unwritten byte stays zero.
struct Block {
  std::vector<std::uint8_t> bytes;
  // Allocate a zero-filled block of the declared width.
  explicit Block(std::size_t width) : bytes(width, 0) {}
  // Write `width` bytes of `value` in little-endian order at `offset`.
  Block &put(std::size_t offset, std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i)
      bytes.at(offset + i) = static_cast<std::uint8_t>(value >> (8 * i));
    return *this;
  }
  // Write a signed value using its two's-complement bit pattern.
  Block &puts(std::size_t offset, std::int64_t value, std::size_t width) {
    return put(offset, static_cast<std::uint64_t>(value), width);
  }
  // Write a NUL-padded fixed-width character field.
  Block &text(std::size_t offset, std::string_view value, std::size_t width) {
    BOOST_REQUIRE(value.size() <= width);
    for (std::size_t i = 0; i < width; ++i)
      bytes.at(offset + i) = i < value.size() ? static_cast<std::uint8_t>(value[i]) : 0;
    return *this;
  }
};

// Append one block's bytes to a growing buffer.
void append(std::vector<std::uint8_t> &out, const Block &block) {
  out.insert(out.end(), block.bytes.begin(), block.bytes.end());
}

// Build a three-byte group dimension: declared entry block length then u8 count.
Block dimension3(std::uint16_t entry_bytes, std::uint8_t count) {
  return Block(3).put(0, entry_bytes, 2).put(2, count, 1);
}

// Build an eight-byte group dimension: declared entry block length, five reserved
// bytes, then the u8 count at offset 7.
Block dimension8(std::uint16_t entry_bytes, std::uint8_t count) {
  return Block(8).put(0, entry_bytes, 2).put(7, count, 1);
}

// Frame one SBE message: ten-byte header plus the supplied body bytes.
//
// `size_override` lets a test emit a deliberately wrong MsgSize without changing the
// body, which is how the framing failures are exercised.
std::vector<std::uint8_t> message(std::uint16_t block_length, std::uint16_t template_id,
                                  const std::vector<std::uint8_t> &body,
                                  std::optional<std::uint16_t> size_override = std::nullopt,
                                  std::uint16_t schema = 1, std::uint16_t version = 13) {
  Block header(kMessageHeader);
  const auto size =
      size_override.value_or(static_cast<std::uint16_t>(kMessageHeader + body.size()));
  header.put(0, size, 2)
      .put(2, block_length, 2)
      .put(4, template_id, 2)
      .put(6, schema, 2)
      .put(8, version, 2);
  std::vector<std::uint8_t> out;
  append(out, header);
  out.insert(out.end(), body.begin(), body.end());
  return out;
}

// Build one datagram: twelve-byte header plus the concatenated messages.
std::vector<std::uint8_t> datagram(std::uint32_t sequence, std::uint64_t sending_time,
                                   const std::vector<std::vector<std::uint8_t>> &messages) {
  std::vector<std::uint8_t> out;
  append(out, Block(kPacketHeader).put(0, sequence, 4).put(4, sending_time, 8));
  for (const auto &m : messages)
    out.insert(out.end(), m.begin(), m.end());
  return out;
}

// Body of a template 46 message with the supplied book entries.
struct BookRow {
  std::optional<std::int64_t> price;
  std::optional<std::int32_t> size;
  std::int32_t security_id;
  std::uint32_t report_sequence;
  std::optional<std::int32_t> orders;
  std::uint8_t level, action;
  char type;
};
std::vector<std::uint8_t> book_body(std::uint64_t transact_time, std::uint8_t indicator,
                                    const std::vector<BookRow> &rows, std::uint8_t order_count = 0,
                                    std::uint16_t entry_bytes = kEntry46) {
  std::vector<std::uint8_t> out;
  append(out, Block(kRoot46).put(0, transact_time, 8).put(8, indicator, 1));
  append(out, dimension3(entry_bytes, static_cast<std::uint8_t>(rows.size())));
  for (const auto &row : rows) {
    Block entry(kEntry46);
    // INT64_MAX / INT32_MAX are the field-specific absent sentinels of these optional
    // fields; the same patterns in template 48's required fields are plain numbers.
    entry.puts(0, row.price.value_or(INT64_MAX), 8)
        .puts(8, row.size.value_or(INT32_MAX), 4)
        .puts(12, row.security_id, 4)
        .put(16, row.report_sequence, 4)
        .puts(20, row.orders.value_or(INT32_MAX), 4)
        .put(24, row.level, 1)
        .put(25, row.action, 1)
        .put(26, static_cast<std::uint8_t>(row.type), 1)
        .puts(27, INT32_MAX, 4);
    append(out, entry);
  }
  append(out, dimension8(kOrders46, order_count));
  // A nonempty order group still has to carry its declared entries so the test
  // exercises the unsupported-material refusal rather than a length refusal.
  for (std::uint8_t i = 0; i < order_count; ++i)
    append(out, Block(kOrders46));
  return out;
}

// Body of a template 48 message with the supplied trade entries.
struct TradeRow {
  std::int64_t price;
  std::int32_t size;
  std::int32_t security_id;
  std::uint32_t report_sequence;
  std::int32_t orders = 0;
  std::optional<std::uint8_t> aggressor = std::nullopt;
  std::uint8_t action = 0;
  std::optional<std::uint32_t> trade_id = std::nullopt;
};
std::vector<std::uint8_t> trade_body(std::uint64_t transact_time, std::uint8_t indicator,
                                     const std::vector<TradeRow> &rows,
                                     std::uint8_t order_count = 0) {
  std::vector<std::uint8_t> out;
  append(out, Block(kRoot48).put(0, transact_time, 8).put(8, indicator, 1));
  append(out, dimension3(kEntry48, static_cast<std::uint8_t>(rows.size())));
  for (const auto &row : rows) {
    Block entry(kEntry48);
    entry.puts(0, row.price, 8)
        .puts(8, row.size, 4)
        .puts(12, row.security_id, 4)
        .put(16, row.report_sequence, 4)
        .puts(20, row.orders, 4)
        .put(24, row.aggressor.value_or(255), 1)
        .put(25, row.action, 1)
        .put(26, row.trade_id.value_or(0xffffffffU), 4);
    append(out, entry);
  }
  append(out, dimension8(kOrders48, order_count));
  for (std::uint8_t i = 0; i < order_count; ++i)
    append(out, Block(kOrders48));
  return out;
}

// Body of a template 52 message with the supplied snapshot rows.
struct SnapshotRow {
  std::optional<std::int64_t> price;
  std::optional<std::int32_t> size;
  std::optional<std::int8_t> level;
  char type;
};
std::vector<std::uint8_t> snapshot_body(std::uint32_t last_processed, std::uint32_t total_reports,
                                        std::int32_t security_id, std::uint32_t report_sequence,
                                        std::uint64_t transact_time, std::uint8_t status,
                                        const std::vector<SnapshotRow> &rows) {
  std::vector<std::uint8_t> out;
  Block root(kRoot52);
  root.put(0, last_processed, 4)
      .put(4, total_reports, 4)
      .puts(8, security_id, 4)
      .put(12, report_sequence, 4)
      .put(16, transact_time, 8)
      .put(24, transact_time, 8)
      .put(32, 65535, 2)
      .put(34, status, 1)
      .puts(35, INT64_MAX, 8)
      .puts(43, INT64_MAX, 8)
      .puts(51, INT64_MAX, 8);
  append(out, root);
  append(out, dimension3(kEntry52, static_cast<std::uint8_t>(rows.size())));
  for (const auto &row : rows) {
    Block entry(kEntry52);
    entry.puts(0, row.price.value_or(INT64_MAX), 8)
        .puts(8, row.size.value_or(INT32_MAX), 4)
        .puts(12, INT32_MAX, 4)
        .puts(16, row.level.value_or(127), 1)
        .put(17, 65535, 2)
        .put(19, 255, 1)
        // 0x80 is an unknown settlement flag, retained raw rather than read as a price.
        .put(20, 0x80, 1)
        .put(21, static_cast<std::uint8_t>(row.type), 1);
    append(out, entry);
  }
  return out;
}

// Body of a template 30 security-status message.
std::vector<std::uint8_t>
status_body(std::uint64_t transact_time, std::string_view group, std::string_view asset,
            std::optional<std::int32_t> security_id, std::uint8_t indicator, std::uint8_t status,
            std::uint8_t halt_reason = 0, std::uint8_t trading_event = 0) {
  Block root(kRoot30);
  root.put(0, transact_time, 8)
      .text(8, group, 6)
      .text(14, asset, 6)
      .puts(20, security_id.value_or(INT32_MAX), 4)
      .put(24, 65535, 2)
      .put(26, indicator, 1)
      .put(27, status, 1)
      .put(28, halt_reason, 1)
      .put(29, trading_event, 1);
  std::vector<std::uint8_t> out;
  append(out, root);
  return out;
}

// The four definition group tails shared by templates 54 and 56, in wire order.
std::vector<std::uint8_t> definition_groups(std::uint64_t event_time, std::int8_t gbx_depth,
                                            std::optional<std::int8_t> gbi_depth,
                                            std::uint32_t attributes,
                                            std::uint8_t lot_rule_count = 0) {
  std::vector<std::uint8_t> out;
  append(out, dimension3(kEvents, 1));
  append(out, Block(kEvents).put(0, 7, 1).put(1, event_time, 8));
  append(out, dimension3(kFeeds, gbi_depth ? 2 : 1));
  append(out, Block(kFeeds).text(0, "GBX", 3).puts(3, gbx_depth, 1));
  if (gbi_depth)
    append(out, Block(kFeeds).text(0, "GBI", 3).puts(3, *gbi_depth, 1));
  append(out, dimension3(kAttribs, 1));
  append(out, Block(kAttribs).put(0, attributes, 4));
  append(out, dimension3(kLotRules, lot_rule_count));
  for (std::uint8_t i = 0; i < lot_rule_count; ++i)
    append(out, Block(kLotRules).put(0, 1, 1).puts(1, INT32_MAX, 4));
  return out;
}

// Everything template 54 needs; defaults describe the committed energy CL:M03 future.
struct FutureDefinition {
  std::uint8_t indicator = 0x80;
  std::uint32_t total_reports = 1;
  char update_action = 'A';
  std::uint64_t last_update_time = 1'000;
  std::uint8_t status = 17;
  std::int16_t appl_id = 101;
  std::uint8_t segment = 1, underlying = 16;
  std::string exchange = "XLAB", group = "ENERGY", asset = "CL", symbol = "LAB:CL:M03";
  std::int32_t security_id = 3;
  std::string security_type = "FUT", cfi = "FXXXXX";
  std::uint16_t year = 2027;
  std::uint8_t month = 2, day = 20;
  std::string currency = "USD", settl_currency = "USD";
  char algorithm = 'F', user_defined = 'N';
  std::uint32_t min_trade_vol = 1, max_trade_vol = 1000;
  std::int64_t min_price_increment = 1'000'000'000;         // tick coefficient 1 x 10^9
  std::int64_t display_factor = 10'000'000;                 // 10^(9-2)
  std::int64_t unit_of_measure_qty = 1'000'000'000'000;     // multiplier 1000 x 10^9
  std::int64_t min_price_increment_amount = 10'000'000'000; // 0.01 x 1000 x 10^9
  std::uint64_t event_time = 2'000;
  std::int8_t gbx_depth = 10;
  std::optional<std::int8_t> gbi_depth = std::nullopt;
  std::uint32_t attributes = 1U | (1U << 10) | (1U << 19);
  std::uint8_t lot_rules = 0;
};

// Encode one template 54 body by explicit offset.
std::vector<std::uint8_t> future_definition_body(const FutureDefinition &d) {
  Block root(kRoot54);
  root.put(0, d.indicator, 1)
      .put(1, d.total_reports, 4)
      .text(5, std::string(1, d.update_action), 1)
      .put(6, d.last_update_time, 8)
      .put(14, d.status, 1)
      .puts(15, d.appl_id, 2)
      .put(17, d.segment, 1)
      .put(18, d.underlying, 1)
      .text(19, d.exchange, 4)
      .text(23, d.group, 6)
      .text(29, d.asset, 6)
      .text(35, d.symbol, 20)
      .puts(55, d.security_id, 4)
      .text(59, d.security_type, 6)
      .text(65, d.cfi, 6)
      .put(71, d.year, 2)
      .put(73, d.month, 1)
      .put(74, d.day, 1)
      .put(75, 255, 1)
      .text(76, d.currency, 3)
      .text(79, d.settl_currency, 3)
      .text(82, std::string(1, d.algorithm), 1)
      .put(83, d.min_trade_vol, 4)
      .put(87, d.max_trade_vol, 4)
      .puts(91, d.min_price_increment, 8)
      .puts(99, d.display_factor, 8)
      .put(107, 255, 1)
      .put(108, 255, 1)
      .put(109, 255, 1)
      .puts(140, d.unit_of_measure_qty, 8)
      .puts(148, INT64_MAX, 8)
      .put(156, 0x80, 1)
      .puts(157, INT32_MAX, 4)
      .puts(161, INT32_MAX, 4)
      .puts(165, INT64_MAX, 8)
      .puts(173, INT64_MAX, 8)
      .puts(181, INT64_MAX, 8)
      .puts(189, INT32_MAX, 4)
      .put(193, 65535, 2)
      .puts(195, INT32_MAX, 4)
      .puts(199, INT32_MAX, 4)
      .puts(203, 127, 1)
      .puts(204, 127, 1)
      .puts(205, d.min_price_increment_amount, 8)
      .text(213, std::string(1, d.user_defined), 1)
      .put(214, 65535, 2)
      .put(216, 0xffffffffffffffffULL, 8);
  std::vector<std::uint8_t> out;
  append(out, root);
  const auto groups =
      definition_groups(d.event_time, d.gbx_depth, d.gbi_depth, d.attributes, d.lot_rules);
  out.insert(out.end(), groups.begin(), groups.end());
  return out;
}

// One declared strategy leg of template 56.
struct SpreadLeg {
  std::int32_t security_id;
  std::uint8_t side;
  std::int8_t ratio;
};

// Everything template 56 needs; defaults describe a two-leg energy calendar spread.
struct SpreadDefinition {
  std::uint8_t indicator = 0x80;
  std::uint32_t total_reports = 1;
  char update_action = 'A';
  std::uint64_t last_update_time = 1'000;
  std::uint8_t status = 17;
  std::int16_t appl_id = 101;
  std::uint8_t segment = 1;
  std::optional<std::uint8_t> underlying = 16;
  std::string exchange = "XLAB", group = "ENERGY", asset = "CL", symbol = "LAB:SP:LAB";
  std::int32_t security_id = 48;
  std::string security_type = "FUT", cfi = "FMXXXX";
  std::uint16_t year = 2026;
  std::uint8_t month = 12, day = 20;
  std::string currency = "USD", sub_type = "SP";
  char user_defined = 'N', algorithm = 'F';
  std::uint32_t min_trade_vol = 1, max_trade_vol = 1000;
  std::optional<std::int64_t> min_price_increment = 1'000'000'000;
  std::int64_t display_factor = 10'000'000;
  std::uint64_t event_time = 2'000;
  std::int8_t gbx_depth = 10;
  // The publisher declares GBI as the profile's implied level count, two for the
  // committed calendar spread's profile, not clamped to the native route depth.
  std::optional<std::int8_t> gbi_depth = 2;
  std::uint32_t attributes = 1U | (1U << 10) | (1U << 19);
  std::uint8_t lot_rules = 0;
  std::vector<SpreadLeg> legs{{1, 1, 1}, {2, 2, 1}};
};

// Encode one template 56 body by explicit offset.
std::vector<std::uint8_t> spread_definition_body(const SpreadDefinition &d) {
  Block root(kRoot56);
  root.put(0, d.indicator, 1)
      .put(1, d.total_reports, 4)
      .text(5, std::string(1, d.update_action), 1)
      .put(6, d.last_update_time, 8)
      .put(14, d.status, 1)
      .puts(15, d.appl_id, 2)
      .put(17, d.segment, 1)
      .put(18, d.underlying.value_or(255), 1)
      .text(19, d.exchange, 4)
      .text(23, d.group, 6)
      .text(29, d.asset, 6)
      .text(35, d.symbol, 20)
      .puts(55, d.security_id, 4)
      .text(59, d.security_type, 6)
      .text(65, d.cfi, 6)
      .put(71, d.year, 2)
      .put(73, d.month, 1)
      .put(74, d.day, 1)
      .put(75, 255, 1)
      .text(76, d.currency, 3)
      .text(79, d.sub_type, 5)
      .text(84, std::string(1, d.user_defined), 1)
      .text(85, std::string(1, d.algorithm), 1)
      .put(86, d.min_trade_vol, 4)
      .put(90, d.max_trade_vol, 4)
      .puts(94, d.min_price_increment.value_or(INT64_MAX), 8)
      .puts(102, d.display_factor, 8)
      .put(110, 255, 1)
      .puts(111, INT64_MAX, 8)
      .puts(119, 127, 1)
      .text(120, "CTRCT", 30)
      .puts(150, INT64_MAX, 8)
      .put(158, 0x80, 1)
      .puts(159, INT32_MAX, 4)
      .puts(163, INT32_MAX, 4)
      .puts(167, INT64_MAX, 8)
      .puts(175, INT64_MAX, 8)
      .puts(183, INT64_MAX, 8)
      .put(191, 255, 1)
      .put(192, 255, 1)
      .put(193, 65535, 2)
      .put(212, 0xffffffffffffffffULL, 8);
  std::vector<std::uint8_t> out;
  append(out, root);
  const auto groups =
      definition_groups(d.event_time, d.gbx_depth, d.gbi_depth, d.attributes, d.lot_rules);
  out.insert(out.end(), groups.begin(), groups.end());
  append(out, dimension3(kLegs, static_cast<std::uint8_t>(d.legs.size())));
  for (const auto &leg : d.legs) {
    Block entry(kLegs);
    entry.puts(0, leg.security_id, 4)
        .put(4, leg.side, 1)
        .puts(5, leg.ratio, 1)
        .puts(6, INT64_MAX, 8)
        .puts(14, INT32_MAX, 4);
    append(out, entry);
  }
  return out;
}

// Decode one incremental datagram and require success.
NativeDatagram decode_ok(const std::vector<std::uint8_t> &bytes,
                         contracts::FeedKind feed = contracts::FeedKind::incremental) {
  auto result = decode_native_datagram(bytes, feed);
  BOOST_REQUIRE_MESSAGE(bool(result), "unexpected fault " << native_error_name(result.fault.error)
                                                          << " at offset "
                                                          << result.fault.byte_offset);
  return *result.datagram;
}

// Decode and require exactly the expected fault, with no returned value.
void decode_fails(const std::vector<std::uint8_t> &bytes, NativeError expected,
                  contracts::FeedKind feed = contracts::FeedKind::incremental) {
  auto result = decode_native_datagram(bytes, feed);
  BOOST_REQUIRE_MESSAGE(!result, "expected " << native_error_name(expected) << " but decoded");
  // A fault never carries a partially decoded value.
  BOOST_CHECK(!result.datagram.has_value());
  BOOST_CHECK_EQUAL(native_error_name(result.fault.error), native_error_name(expected));
}

} // namespace atlas::market_data::vectors
