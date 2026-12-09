// R1 acceptance tests for the pure native decoder and reference projection.
//
// Purpose and responsibilities
//   Cover MR-01 (layout and template scope), MR-02 (parser boundaries), MR-03 (exact
//   finance and nulls) and MR-04 (definition projection), plus the pure parts of
//   MR-10 (counter domains) and MR-19 (no out-of-bounds or partial value).
//
// Role in the architecture
//   These are independent-expectation tests: every datagram is assembled here by a
//   literal encoder whose offsets and widths are transcribed from the specification's
//   reviewed template tables, NOT read from the decoder's generated layout constants.
//   A wrong generated offset therefore cannot cancel out against a wrong expectation.
//   No expected value in this file is produced by running the code under test.
//
// Ownership and assumptions
//   * No socket, no clock, no simulator process and no publisher header is used. The
//     catalog comes from the committed publisher bundle, read as a cold artifact.
//   * The encoder is deliberately permissive: tests need to emit malformed bytes, so
//     it validates nothing and the decoder must reject what the test declares invalid.
#define BOOST_TEST_MODULE AtlasMarketDataNativeDecode
#include <atlas/core/config.hpp>
#include <atlas/market_data/native_decoder.hpp>
#include <atlas/market_data/reference_resolver.hpp>
#include <boost/test/included/unit_test.hpp>

#include "native_vectors.hpp"
#include <filesystem>
#include <map>
#include <string>
#include <vector>

using namespace atlas;
using namespace atlas::market_data;
namespace c = atlas::contracts;

// The literal encoder lives in a shared header so the state and recovery tests build
// their inputs from the same independent second implementation of the wire layout.
using namespace atlas::market_data::vectors;

// MR-01: all six templates decode on their own feed with their declared forms, and the
// template/feed matrix refuses a correct template on the wrong delivery stream.
BOOST_AUTO_TEST_CASE(template_scope_and_feed_matrix) {
  const auto status =
      datagram(1, 7, {message(kRoot30, 30, status_body(100, "ENERGY", "CL", 3, 0x80, 17))});
  const auto book = datagram(
      1, 7,
      {message(kRoot46, 46, book_body(100, 0x80, {{700'000'000'000, 4, 3, 1, {}, 1, 0, '0'}}))});
  const auto trade =
      datagram(1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {{700'000'000'000, 3, 3, 2}}))});
  const auto snapshot = datagram(
      1, 7,
      {message(kRoot52, 52, snapshot_body(802, 1, 3, 5, 100, 17, {{700'000'000'000, 4, 1, '0'}}))});
  const auto future = datagram(1, 7, {message(kRoot54, 54, future_definition_body({}))});
  const auto spread = datagram(1, 7, {message(kRoot56, 56, spread_definition_body({}))});

  BOOST_CHECK(std::holds_alternative<NativeSecurityStatus>(decode_ok(status).messages.at(0).body));
  BOOST_CHECK(std::holds_alternative<NativeIncrementalBook>(decode_ok(book).messages.at(0).body));
  BOOST_CHECK(std::holds_alternative<NativeTradeSummary>(decode_ok(trade).messages.at(0).body));
  BOOST_CHECK(std::holds_alternative<NativeSnapshotRefresh>(
      decode_ok(snapshot, c::FeedKind::snapshot).messages.at(0).body));
  BOOST_CHECK(std::holds_alternative<NativeDefinition>(
      decode_ok(future, c::FeedKind::definition).messages.at(0).body));
  BOOST_CHECK(std::holds_alternative<NativeDefinition>(
      decode_ok(spread, c::FeedKind::definition).messages.at(0).body));

  // Each of the three feeds refuses the other feeds' templates.
  decode_fails(snapshot, NativeError::feed_mismatch, c::FeedKind::incremental);
  decode_fails(future, NativeError::feed_mismatch, c::FeedKind::incremental);
  decode_fails(book, NativeError::feed_mismatch, c::FeedKind::snapshot);
  decode_fails(spread, NativeError::feed_mismatch, c::FeedKind::snapshot);
  decode_fails(status, NativeError::feed_mismatch, c::FeedKind::definition);
  decode_fails(snapshot, NativeError::feed_mismatch, c::FeedKind::definition);

  // Template 55 is present in the descriptor but unsupported; 37, 4 and an unknown
  // high template are material. There is no harmless-skip list.
  for (std::uint16_t unsupported :
       {std::uint16_t{55}, std::uint16_t{37}, std::uint16_t{4}, std::uint16_t{9999}})
    decode_fails(datagram(1, 7, {message(kRoot46, unsupported, book_body(100, 0x80, {}))}),
                 NativeError::unsupported_material);

  // A wrong schema or version is refused before any field is interpreted.
  decode_fails(
      datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}), std::nullopt, 2, 13)}),
      NativeError::schema_version);
  decode_fails(
      datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}), std::nullopt, 1, 12)}),
      NativeError::schema_version);

  // A declared root length other than the pinned one is refused in both directions: a
  // longer root is not accepted as forward compatibility.
  decode_fails(datagram(1, 7, {message(kRoot46 + 1, 46, book_body(100, 0x80, {}))}),
               NativeError::root_length);
  decode_fails(datagram(1, 7, {message(kRoot46 - 1, 46, book_body(100, 0x80, {}))}),
               NativeError::root_length);

  // A nonempty order group is unsupported material even though it is decodable.
  decode_fails(datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}, 1))}),
               NativeError::unsupported_material);
  decode_fails(datagram(1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {}, 1))}),
               NativeError::unsupported_material);

  // A header-only packet is a legal sequenced observation with no messages.
  const auto header_only = datagram(5, 7, {});
  const auto decoded = decode_ok(header_only);
  BOOST_CHECK_EQUAL(decoded.packet_sequence, 5u);
  BOOST_CHECK(decoded.messages.empty());
}

// MR-01: the packing bound is a framing invariant. A full 43-row template 46 packet is
// exactly 1,420 bytes; a 44-row packet cannot fit and must be refused.
BOOST_AUTO_TEST_CASE(maximum_packet_packing) {
  const auto rows = [](std::size_t count) {
    std::vector<BookRow> out;
    for (std::size_t i = 0; i < count; ++i)
      out.push_back({700'000'000'000 + static_cast<std::int64_t>(i),
                     1,
                     3,
                     static_cast<std::uint32_t>(i + 1),
                     {},
                     1,
                     0,
                     '0'});
    return out;
  };
  const auto full = datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, rows(43)))});
  BOOST_CHECK_EQUAL(full.size(), 1420u);
  BOOST_CHECK_EQUAL(decode_ok(full).messages.at(0).body.index(), 1u);
  const auto oversized = datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, rows(44)))});
  BOOST_CHECK_EQUAL(oversized.size(), 1452u);
  decode_fails(oversized, NativeError::packet_bound);
}

// MR-02: every truncation point of a literal datagram, and the explicit envelope
// bounds, refuse without returning a value.
BOOST_AUTO_TEST_CASE(parser_boundaries_and_truncation) {
  const auto base = datagram(
      7, 11,
      {message(kRoot46, 46, book_body(100, 0x04, {{700'000'000'000, 4, 3, 1, {}, 1, 0, '0'}})),
       message(kRoot48, 48, trade_body(100, 0x81, {{700'000'000'000, 3, 3, 2}}))});
  BOOST_REQUIRE(bool(decode_native_datagram(base, c::FeedKind::incremental)));
  // A prefix that ends exactly on a message boundary is itself a legal shorter
  // datagram: 12 bytes is a header-only observation and 12 + the first message is a
  // one-message datagram. Every other prefix cuts a header or body and must refuse
  // without returning a partially decoded value.
  const std::size_t first_boundary = kPacketHeader;
  const std::size_t second_boundary = kPacketHeader + kMessageHeader + kRoot46 + 3 + kEntry46 + 8;
  for (std::size_t cut = 0; cut < base.size(); ++cut) {
    std::vector<std::uint8_t> prefix(base.begin(), base.begin() + static_cast<long>(cut));
    auto result = decode_native_datagram(prefix, c::FeedKind::incremental);
    if (cut == first_boundary || cut == second_boundary) {
      BOOST_REQUIRE_MESSAGE(bool(result), "boundary prefix of " << cut << " bytes refused");
      continue;
    }
    BOOST_REQUIRE_MESSAGE(!result, "prefix of " << cut << " bytes decoded");
    BOOST_CHECK(!result.datagram.has_value());
  }
  // One trailing byte beyond the last message rejects the whole datagram: it cannot
  // even hold a message header.
  auto trailing = base;
  trailing.push_back(0);
  decode_fails(trailing, NativeError::message_length);
  // A message whose body extends past its declared root and groups leaves bytes
  // unconsumed inside the message, which rejects the datagram.
  {
    auto body = status_body(100, "ENERGY", "CL", 3, 0x80, 17);
    body.push_back(0);
    decode_fails(datagram(1, 7, {message(kRoot30, 30, body)}), NativeError::unconsumed_bytes);
  }

  // A packet below the twelve-byte header and one above the 1,420-byte envelope.
  decode_fails(std::vector<std::uint8_t>(11, 0), NativeError::packet_bound);
  decode_fails(std::vector<std::uint8_t>(1421, 0), NativeError::packet_bound);
  // Zero is not a delivery sequence in any native domain.
  decode_fails(datagram(0, 7, {}), NativeError::packet_bound);

  // MsgSize below the ten-byte header, and MsgSize beyond the datagram.
  decode_fails(datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}), 9)}),
               NativeError::message_length);
  decode_fails(datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}), 500)}),
               NativeError::message_length);
  // MsgSize shorter than the declared root block cannot contain it.
  decode_fails(datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}), 20)}),
               NativeError::root_length);

  // A declared group entry length other than the pinned width is refused.
  decode_fails(datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}, 0, 33))}),
               NativeError::group_length);

  // A count that cannot fit in the remaining message bytes is refused before any
  // multiplication could overflow: 255 entries never fit one datagram.
  {
    std::vector<std::uint8_t> body;
    append(body, Block(kRoot46).put(0, 100, 8).put(8, 0x80, 1));
    append(body, dimension3(kEntry46, 255));
    append(body, dimension8(kOrders46, 0));
    decode_fails(datagram(1, 7, {message(kRoot46, 46, body)}), NativeError::group_length);
  }

  // A zero-count eight-byte group still consumes its dimensions, including the five
  // reserved bytes before the count.
  {
    const auto zero_groups = datagram(1, 7, {message(kRoot46, 46, book_body(100, 0x80, {}))});
    const auto decoded = decode_ok(zero_groups);
    BOOST_REQUIRE_EQUAL(decoded.messages.size(), 1u);
    // 10 header + 11 root + 3 entry dimensions + 8 order dimensions.
    BOOST_CHECK_EQUAL(decoded.messages.at(0).end - decoded.messages.at(0).begin, 32u);
    BOOST_CHECK(std::get<NativeIncrementalBook>(decoded.messages.at(0).body).entries.empty());
  }

  // A maximum 26-leg definition decodes; each leg is retained in declared order.
  {
    SpreadDefinition wide;
    wide.legs.clear();
    for (std::int32_t i = 0; i < 26; ++i)
      wide.legs.push_back({i + 1, static_cast<std::uint8_t>(i % 2 == 0 ? 1 : 2), 1});
    // Decoding a 26-leg definition is a parser bound; whether those legs match a
    // catalog strategy is the resolver's separate decision.
    const auto decoded =
        decode_ok(datagram(1, 7, {message(kRoot56, 56, spread_definition_body(wide))}),
                  c::FeedKind::definition);
    const auto &definition = std::get<NativeDefinition>(decoded.messages.at(0).body);
    BOOST_REQUIRE_EQUAL(definition.legs.size(), 26u);
    BOOST_CHECK_EQUAL(definition.legs.at(25).security_id, 26);
  }
}

// MR-02/MR-07 preflight: a malformed trailing message rejects the entire datagram, so
// an earlier valid message of that datagram can never be applied.
BOOST_AUTO_TEST_CASE(whole_datagram_preflight) {
  const auto good =
      message(kRoot46, 46, book_body(100, 0x04, {{700'000'000'000, 4, 3, 1, {}, 1, 0, '0'}}));
  const auto bad = message(kRoot48, 48, trade_body(100, 0x81, {{700'000'000'000, 3, 3, 2}}, 1));
  auto bytes = datagram(9, 7, {good, bad});
  auto result = decode_native_datagram(bytes, c::FeedKind::incremental);
  BOOST_REQUIRE(!result);
  BOOST_CHECK(!result.datagram.has_value());
  // The fault names the second message, not the first.
  BOOST_CHECK_EQUAL(result.fault.message_ordinal, 1u);
  BOOST_CHECK_EQUAL(result.fault.template_id, 48);
}

// MR-03: the four independently reviewed literal conversions, the supported scales, and
// every refusal mode of the exact price arithmetic.
BOOST_AUTO_TEST_CASE(exact_price_conversion) {
  // These four triples and their coefficients are the specification's independent
  // examples; none is produced by running the implementation.
  BOOST_CHECK_EQUAL(native_price_coefficient(7'001'000'000'000LL, 10'000'000LL, 2).value(), 7001);
  BOOST_CHECK_EQUAL(native_price_coefficient(999'525'000'000'000LL, 100'000LL, 4).value(), 999525);
  BOOST_CHECK_EQUAL(native_price_coefficient(110'005'000'000'000LL, 10'000LL, 5).value(), 110005);
  BOOST_CHECK_EQUAL(native_price_coefficient(-125'000'000'000LL, 10'000'000LL, 2).value(), -125);

  // A coefficient-producing remainder is rejected, never rounded onto a tick.
  BOOST_CHECK(!native_price_coefficient(7'001'000'000'001LL, 10'000'000LL, 2));
  BOOST_CHECK(native_price_coefficient(7'001'000'000'001LL, 10'000'000LL, 2).error() ==
              NumericError::inexact);
  // A zero or negative DisplayFactor would annihilate or invert the quote.
  BOOST_CHECK(!native_price_coefficient(7'001'000'000'000LL, 0LL, 2));
  BOOST_CHECK(!native_price_coefficient(7'001'000'000'000LL, -10'000'000LL, 2));
  // Scales above nine cannot cancel exactly in this native envelope.
  BOOST_CHECK(!native_price_coefficient(1LL, 1LL, 10));
  // A factor that is not the instrument's expected power of ten still has to divide
  // exactly; 3 does not divide 10^16.
  BOOST_CHECK(!native_price_coefficient(7'001'000'000'000LL, 3LL, 2));

  // INT64_MIN is converted without ever being negated in i64. With factor 10^7 and
  // scale 2 the divisor is 10^16, which does not divide INT64_MIN x 10^7 exactly, so
  // the exact-division rule refuses it rather than truncating.
  BOOST_CHECK(!native_price_coefficient(INT64_MIN, 10'000'000LL, 2));
  // Factor 10^9 at scale 9 cancels exactly against the divisor, so it is the identity
  // case and must succeed rather than overflow.
  BOOST_CHECK_EQUAL(native_price_coefficient(INT64_MAX - 7, 1'000'000'000LL, 9).value(),
                    INT64_MAX - 7);
  // One more decimal in the factor makes the exact quotient ten times the mantissa,
  // which is outside i64: that is an overflow refusal, never a wrap.
  BOOST_CHECK(!native_price_coefficient(INT64_MAX - 7, 10'000'000'000LL, 9));
  BOOST_CHECK(native_price_coefficient(INT64_MAX - 7, 10'000'000'000LL, 9).error() ==
              NumericError::overflow);
  // Factor 10^9 at scale 9 cancels the whole divisor, so INT64_MIN round-trips
  // exactly; with the scale-2 factor the same mantissa leaves a remainder above.
  BOOST_CHECK_EQUAL(native_price_coefficient(INT64_MIN, 1'000'000'000LL, 9).value(), INT64_MIN);
  // Exact zero converts to exact zero in every admitted scale.
  for (unsigned scale = 0; scale <= 9; ++scale)
    BOOST_CHECK_EQUAL(native_price_coefficient(0, 1'000'000'000LL, scale).value(), 0);
}

// MR-03: null sentinels are field specific. The same bit pattern is absence in an
// optional field and a numeric boundary in a required one.
BOOST_AUTO_TEST_CASE(field_specific_nulls_and_boundaries) {
  // Optional book price and size at their sentinels are absent, and the optional order
  // count stays honestly unavailable rather than becoming zero.
  const auto absent = decode_ok(datagram(
      1, 7,
      {message(kRoot46, 46,
               book_body(100, 0x80, {{std::nullopt, std::nullopt, 3, 1, {}, 1, 2, '0'}}))}));
  const auto &row = std::get<NativeIncrementalBook>(absent.messages.at(0).body).entries.at(0);
  BOOST_CHECK(!row.price_mantissa.has_value());
  BOOST_CHECK(!row.size.has_value());
  BOOST_CHECK(!row.number_of_orders.has_value());
  BOOST_CHECK(!row.tradeable_size.has_value());

  // A required trade size of INT32_MAX is a numeric boundary that decodes, and a
  // required trade price of INT64_MAX likewise stays a number.
  const auto boundary = decode_ok(datagram(
      1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {{INT64_MAX, INT32_MAX, 3, 2}}))}));
  const auto &trade = std::get<NativeTradeSummary>(boundary.messages.at(0).body).entries.at(0);
  BOOST_CHECK_EQUAL(trade.price_mantissa, INT64_MAX);
  BOOST_CHECK_EQUAL(trade.size, INT32_MAX);
  // That boundary price still has no exact representation, which the conversion refuses.
  BOOST_CHECK(!native_price_coefficient(trade.price_mantissa, 10'000'000LL, 2));

  // Absent and zero aggressor sides both mean no disseminated direction; no side is
  // inferred from either, and a published 1/2 is retained as source buy/sell.
  const auto aggressors =
      decode_ok(datagram(1, 7,
                         {message(kRoot48, 48,
                                  trade_body(100, 0x81,
                                             {{1, 1, 3, 2, 0, std::nullopt},
                                              {1, 1, 3, 3, 0, std::uint8_t{0}},
                                              {1, 1, 3, 4, 0, std::uint8_t{1}},
                                              {1, 1, 3, 5, 0, std::uint8_t{2}}}))}));
  const auto &entries = std::get<NativeTradeSummary>(aggressors.messages.at(0).body).entries;
  BOOST_CHECK(!entries.at(0).aggressor_side.has_value());
  BOOST_CHECK_EQUAL(*entries.at(1).aggressor_side, 0);
  BOOST_CHECK_EQUAL(*entries.at(2).aggressor_side, 1);
  BOOST_CHECK_EQUAL(*entries.at(3).aggressor_side, 2);
  // The publisher prints carry no trade entry ID; its sentinel means absent.
  BOOST_CHECK(!entries.at(0).trade_entry_id.has_value());

  // A nonzero published trade entry ID is retained as native metadata only.
  const auto with_id = decode_ok(datagram(
      1, 7,
      {message(kRoot48, 48,
               trade_body(100, 0x81, {{1, 1, 3, 2, 0, std::nullopt, 0, std::uint32_t{77}}}))}));
  BOOST_CHECK_EQUAL(
      *std::get<NativeTradeSummary>(with_id.messages.at(0).body).entries.at(0).trade_entry_id, 77u);

  // Only MDUpdateAction 0 (new trade) is supported on template 48.
  for (std::uint8_t action : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{5}})
    decode_fails(
        datagram(
            1, 7,
            {message(kRoot48, 48, trade_body(100, 0x81, {{1, 1, 3, 2, 0, std::nullopt, action}}))}),
        NativeError::unsupported_material);
  // A nonpositive trade size and a negative order count are numeric refusals.
  decode_fails(datagram(1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {{1, 0, 3, 2}}))}),
               NativeError::numeric);
  decode_fails(datagram(1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {{1, -1, 3, 2}}))}),
               NativeError::numeric);
  decode_fails(datagram(1, 7, {message(kRoot48, 48, trade_body(100, 0x81, {{1, 1, 3, 2, -1}}))}),
               NativeError::numeric);

  // An absent snapshot SecurityID is impossible (the field is required), but report
  // zero is a legal never-updated baseline with no rows.
  const auto empty_snapshot =
      decode_ok(datagram(1, 7, {message(kRoot52, 52, snapshot_body(802, 38, 3, 0, 100, 17, {}))}),
                c::FeedKind::snapshot);
  const auto &refresh = std::get<NativeSnapshotRefresh>(empty_snapshot.messages.at(0).body);
  BOOST_CHECK_EQUAL(refresh.report_sequence, 0u);
  BOOST_CHECK_EQUAL(refresh.last_msg_seq_num_processed, 802u);
  BOOST_CHECK(refresh.entries.empty());
  // SettlPriceType 0x80 is retained raw as an unknown settlement flag.
  const auto settled = decode_ok(
      datagram(1, 7,
               {message(kRoot52, 52, snapshot_body(802, 1, 3, 1, 100, 17, {{1, 1, 1, '0'}}))}),
      c::FeedKind::snapshot);
  BOOST_CHECK_EQUAL(
      std::get<NativeSnapshotRefresh>(settled.messages.at(0).body).entries.at(0).settl_price_type,
      0x80);

  // An absent template 30 SecurityID is a group/asset-scoped status, and zero is a
  // value rather than the optional sentinel.
  const auto group_status = decode_ok(datagram(
      1, 7, {message(kRoot30, 30, status_body(100, "ENERGY", "CL", std::nullopt, 0x80, 17))}));
  BOOST_CHECK(
      !std::get<NativeSecurityStatus>(group_status.messages.at(0).body).security_id.has_value());
  const auto zero_status = decode_ok(
      datagram(1, 7, {message(kRoot30, 30, status_body(100, "ENERGY", "CL", 0, 0x80, 17))}));
  BOOST_CHECK_EQUAL(*std::get<NativeSecurityStatus>(zero_status.messages.at(0).body).security_id,
                    0);
  // Status code 255 is the optional sentinel and means no disseminated status.
  const auto unknown_status = decode_ok(
      datagram(1, 7, {message(kRoot30, 30, status_body(100, "ENERGY", "CL", 3, 0x80, 255))}));
  BOOST_CHECK(!std::get<NativeSecurityStatus>(unknown_status.messages.at(0).body)
                   .trading_status.has_value());
}

// MR-02: bounded fixed strings are compared after removing trailing NULs only. An
// embedded NUL followed by content, or a non-ASCII byte, is material corruption.
BOOST_AUTO_TEST_CASE(bounded_string_decoding) {
  FutureDefinition definition;
  const auto clean =
      decode_ok(datagram(1, 7, {message(kRoot54, 54, future_definition_body(definition))}),
                c::FeedKind::definition);
  const auto &decoded = std::get<NativeDefinition>(clean.messages.at(0).body);
  BOOST_CHECK_EQUAL(decoded.security_group, "ENERGY");
  BOOST_CHECK_EQUAL(decoded.asset, "CL");
  BOOST_CHECK_EQUAL(decoded.symbol, "LAB:CL:M03");

  // Corrupt the symbol field in place: an interior NUL followed by content.
  auto body = future_definition_body(definition);
  body.at(35 + 3) = 0;
  decode_fails(datagram(1, 7, {message(kRoot54, 54, body)}), NativeError::unsupported_material,
               c::FeedKind::definition);
  // A non-ASCII byte in a name field is likewise refused.
  body = future_definition_body(definition);
  body.at(35 + 2) = 0x80;
  decode_fails(datagram(1, 7, {message(kRoot54, 54, body)}), NativeError::unsupported_material,
               c::FeedKind::definition);
}

// MR-02: a datagram carrying two complete messages keeps exact per-message byte ranges
// and zero-based ordinals, which later becomes canonical message identity.
BOOST_AUTO_TEST_CASE(message_ranges_and_ordinals) {
  const auto first =
      message(kRoot46, 46, book_body(100, 0x04, {{700'000'000'000, 4, 3, 1, {}, 1, 0, '0'}}));
  const auto second = message(kRoot48, 48, trade_body(100, 0x81, {{700'000'000'000, 3, 3, 2}}));
  const auto decoded = decode_ok(datagram(12, 34, {first, second}));
  BOOST_REQUIRE_EQUAL(decoded.messages.size(), 2u);
  BOOST_CHECK_EQUAL(decoded.packet_sequence, 12u);
  BOOST_CHECK_EQUAL(decoded.sending_time, 34u);
  BOOST_CHECK_EQUAL(decoded.messages.at(0).ordinal, 0u);
  BOOST_CHECK_EQUAL(decoded.messages.at(0).begin, kPacketHeader);
  BOOST_CHECK_EQUAL(decoded.messages.at(0).end, kPacketHeader + first.size());
  BOOST_CHECK_EQUAL(decoded.messages.at(1).ordinal, 1u);
  BOOST_CHECK_EQUAL(decoded.messages.at(1).begin, kPacketHeader + first.size());
  BOOST_CHECK_EQUAL(decoded.messages.at(1).end, kPacketHeader + first.size() + second.size());
  // The entry ordinal is zero-based within its own message's group.
  BOOST_CHECK_EQUAL(
      std::get<NativeIncrementalBook>(decoded.messages.at(0).body).entries.at(0).entry_ordinal, 0u);
}

// MR-01: the compiled layout constants and the admitted descriptor are the same bytes.
BOOST_AUTO_TEST_CASE(layout_identity) {
  BOOST_CHECK_EQUAL(std::string(layout_descriptor_sha256()),
                    "4269f7e239e15a3d4b7da23aebc3eab57d442b45f0200d60c5ef45c649099c80");
  BOOST_CHECK_EQUAL(kMaxMessagesPerDatagram, 44u);
  BOOST_CHECK_EQUAL(kReceiveSentinelBytes, 1421u);
}

namespace {

// Load the committed publisher bundle's immutable catalog as a cold artifact.
std::shared_ptr<const Catalog> publisher_catalog() {
  static const auto bundle =
      load_shared_bundle(std::filesystem::path(ATLAS_SOURCE_DIR) /
                         "scenarios/catalog-contract-v2/publisher/bundle.json");
  if (!bundle)
    BOOST_FAIL(std::string("publisher bundle unavailable: ") + bundle.error().code + " " +
               bundle.error().path + " " + bundle.error().detail);
  return bundle.value()->foundation->catalog;
}

// Build a resolver for the committed energy owner 101 with the two instruments the
// definition vectors use, plus the rates override the publisher fixture advertises.
std::shared_ptr<const NativeReferenceResolver> energy_resolver() {
  auto catalog = publisher_catalog();
  // Counters 3 and 48 are LAB:CL:M03 and LAB:SP:LAB in the committed catalog order.
  const auto m03 = InstrumentId::parse("01000000000000000300000000000000").value();
  const auto spread = InstrumentId::parse("01000000000000003000000000000000").value();
  const auto second = InstrumentId::parse("01000000000000000200000000000000").value();
  NativeReferenceResolver::OwnerBinding owner;
  owner.incremental = ChannelId(101);
  owner.segment = SegmentId(1);
  owner.allowlist = {second, m03, spread};
  std::sort(owner.allowlist.begin(), owner.allowlist.end());
  owner.explicit_depth = 10;
  CatalogRef reference{};
  auto resolver = NativeReferenceResolver::create(catalog, reference, {owner}, {});
  if (!resolver)
    BOOST_FAIL(std::string("resolver refused: ") + reference_error_name(resolver.error().error) +
               " " + resolver.error().field);
  return resolver.value();
}

} // namespace

// MR-04: the wire map resolves only approved LAB identities on their owning channel.
BOOST_AUTO_TEST_CASE(wire_map_identity) {
  const auto resolver = energy_resolver();
  const auto *spec = resolver->resolve(ChannelId(101), InstrumentNamespace::lab, 3);
  BOOST_REQUIRE(spec != nullptr);
  BOOST_CHECK_EQUAL(spec->aliases.front(), "LAB:CL:M03");
  // An unknown counter, the wrong owner and a non-LAB namespace all refuse; there is
  // no fallback by template, segment or source LAB channel.
  BOOST_CHECK(resolver->resolve(ChannelId(101), InstrumentNamespace::lab, 9999) == nullptr);
  BOOST_CHECK(resolver->resolve(ChannelId(102), InstrumentNamespace::lab, 3) == nullptr);
  BOOST_CHECK(resolver->resolve(ChannelId(101), InstrumentNamespace::cme_imported, 3) == nullptr);
  // The allowlist is exposed in serialized InstrumentId order, which is loop order.
  const auto *allowlist = resolver->allowlist(ChannelId(101));
  BOOST_REQUIRE(allowlist != nullptr);
  BOOST_CHECK(std::is_sorted(allowlist->begin(), allowlist->end()));

  // A duplicated allowlist entry and an unsorted allowlist both refuse atomically.
  const auto m03 = InstrumentId::parse("01000000000000000300000000000000").value();
  NativeReferenceResolver::OwnerBinding duplicate;
  duplicate.incremental = ChannelId(101);
  duplicate.segment = SegmentId(1);
  duplicate.allowlist = {m03, m03};
  BOOST_CHECK(!NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {duplicate}, {}));
  // An instrument outside the catalog refuses rather than being invented.
  NativeReferenceResolver::OwnerBinding unknown;
  unknown.incremental = ChannelId(101);
  unknown.segment = SegmentId(1);
  unknown.allowlist = {InstrumentId::parse("0100000000000000ff00000000000000").value()};
  BOOST_CHECK(!NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {unknown}, {}));
  // A wrong segment is an owner mismatch, not a relabelling of the stream.
  NativeReferenceResolver::OwnerBinding wrong_segment;
  wrong_segment.incremental = ChannelId(101);
  wrong_segment.segment = SegmentId(2);
  wrong_segment.allowlist = {m03};
  const auto refused =
      NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {wrong_segment}, {});
  BOOST_REQUIRE(!refused);
  BOOST_CHECK(refused.error().error == ReferenceError::owner_mismatch);
}

// MR-04: a correct template 54 definition verifies, and each represented material field
// has its own distinct refusal.
BOOST_AUTO_TEST_CASE(future_definition_projection) {
  const auto resolver = energy_resolver();
  const MessageKey source{
      {RunId{}, ChannelId(201), ChannelEpoch::make(1).value(), PacketSeq::make(400).value()}, 0};
  const auto verify = [&](const FutureDefinition &definition) {
    const auto decoded =
        decode_ok(datagram(1, 7, {message(kRoot54, 54, future_definition_body(definition))}),
                  c::FeedKind::definition);
    return resolver->verify(std::get<NativeDefinition>(decoded.messages.at(0).body), ChannelId(101),
                            source);
  };

  const auto verified = verify({});
  if (!verified)
    BOOST_FAIL(std::string("verification refused: ") +
               reference_error_name(verified.error().error) + " " + verified.error().field);
  // The accepted definition records the catalog version, not a wire timestamp.
  BOOST_CHECK_EQUAL(verified.value().definition_version, 2u);
  BOOST_CHECK_EQUAL(verified.value().last_update_time, 1000u);
  BOOST_CHECK_EQUAL(verified.value().explicit_depth, 10u);
  // GBI may be absent until the instrument has published implied state; absence does
  // not promise zero locally calculable liquidity.
  BOOST_CHECK(!verified.value().implied_depth.has_value());
  // The expected GBI ceiling is the catalog profile's implied level count exactly as
  // the publisher declares it, not clamped to the native route depth of one: profile 1
  // declares two implied levels, so both the outright and the calendar spread (one of
  // the instruments the live publisher run refused under the old clamp) expect two.
  BOOST_CHECK_EQUAL(*resolver->expected_implied_depth(
                        InstrumentId::parse("01000000000000000300000000000000").value()),
                    2u);
  BOOST_CHECK_EQUAL(*resolver->expected_implied_depth(
                        InstrumentId::parse("01000000000000003000000000000000").value()),
                    2u);

  // An equivalent repeated Add refreshes provenance with the same fingerprint, so the
  // reducer can tell a refresh from a conflicting economic change.
  FutureDefinition refreshed;
  refreshed.last_update_time = 9'999;
  const auto second = verify(refreshed);
  BOOST_REQUIRE(bool(second));
  BOOST_CHECK(second.value().native_fingerprint == verified.value().native_fingerprint);
  BOOST_CHECK_EQUAL(second.value().last_update_time, 9999u);

  // Each distinct projection mismatch has its own code and field path.
  const auto refuses = [&](FutureDefinition definition, ReferenceError error, const char *field) {
    const auto result = verify(definition);
    BOOST_REQUIRE_MESSAGE(!result, "expected " << reference_error_name(error) << " at " << field);
    BOOST_CHECK_EQUAL(reference_error_name(result.error().error), reference_error_name(error));
    BOOST_CHECK_EQUAL(result.error().field, field);
  };
  {
    FutureDefinition d;
    d.update_action = 'M';
    refuses(d, ReferenceError::unsupported_material, "/SecurityUpdateAction");
  }
  {
    FutureDefinition d;
    d.appl_id = 102;
    refuses(d, ReferenceError::owner_mismatch, "/ApplID");
  }
  {
    FutureDefinition d;
    d.segment = 2;
    refuses(d, ReferenceError::owner_mismatch, "/MarketSegmentID");
  }
  {
    FutureDefinition d;
    d.exchange = "XCME";
    refuses(d, ReferenceError::definition_conflict, "/SecurityExchange");
  }
  {
    FutureDefinition d;
    d.group = "EQUITY";
    refuses(d, ReferenceError::definition_conflict, "/SecurityGroup");
  }
  {
    FutureDefinition d;
    d.asset = "ES";
    refuses(d, ReferenceError::definition_conflict, "/Asset");
  }
  {
    FutureDefinition d;
    d.symbol = "LAB:CL:M04";
    refuses(d, ReferenceError::definition_conflict, "/Symbol");
  }
  {
    FutureDefinition d;
    d.cfi = "FMXXXX";
    refuses(d, ReferenceError::definition_conflict, "/CFICode");
  }
  {
    FutureDefinition d;
    d.year = 2026;
    refuses(d, ReferenceError::definition_conflict, "/MaturityMonthYear");
  }
  {
    FutureDefinition d;
    d.settl_currency = "EUR";
    refuses(d, ReferenceError::definition_conflict, "/SettlCurrency");
  }
  {
    FutureDefinition d;
    d.algorithm = 'K';
    refuses(d, ReferenceError::policy_mismatch, "/MatchAlgorithm");
  }
  {
    FutureDefinition d;
    d.user_defined = 'Y';
    refuses(d, ReferenceError::definition_conflict, "/UserDefinedInstrument");
  }
  {
    FutureDefinition d;
    d.max_trade_vol = 999;
    refuses(d, ReferenceError::definition_conflict, "/MinTradeVol");
  }
  {
    // A DisplayFactor that is not 10^(9-scale) misscales every price on the instrument.
    FutureDefinition d;
    d.display_factor = 1'000'000;
    refuses(d, ReferenceError::definition_conflict, "/DisplayFactor");
  }
  {
    FutureDefinition d;
    d.min_price_increment = 2'000'000'000;
    refuses(d, ReferenceError::definition_conflict, "/MinPriceIncrement");
  }
  {
    FutureDefinition d;
    d.unit_of_measure_qty = 1;
    refuses(d, ReferenceError::definition_conflict, "/UnitOfMeasureQty");
  }
  {
    // The tick monetary amount is catalog tick x multiplier, with no second
    // DisplayFactor application.
    FutureDefinition d;
    d.min_price_increment_amount = 10'000'000;
    refuses(d, ReferenceError::definition_conflict, "/MinPriceIncrementAmount");
  }
  {
    FutureDefinition d;
    d.gbx_depth = 5;
    refuses(d, ReferenceError::depth_mismatch, "/NoMDFeedTypes/GBX");
  }
  {
    // CL:M03's profile declares two implied levels and the publisher advertises exactly
    // that, unclamped by the native route depth: a declared GBI of two is accepted, while
    // one (the old clamped value) and three both differ from the expected ceiling.
    FutureDefinition d;
    d.gbi_depth = std::int8_t{2};
    BOOST_CHECK(bool(verify(d)));
    d.gbi_depth = std::int8_t{1};
    refuses(d, ReferenceError::depth_mismatch, "/NoMDFeedTypes/GBI");
    d.gbi_depth = std::int8_t{3};
    refuses(d, ReferenceError::depth_mismatch, "/NoMDFeedTypes/GBI");
  }
  {
    FutureDefinition d;
    d.attributes = 1U;
    refuses(d, ReferenceError::unsupported_material, "/NoInstAttrib/InstAttribValue");
  }
  {
    FutureDefinition d;
    d.lot_rules = 1;
    refuses(d, ReferenceError::unsupported_material, "/NoLotTypeRules");
  }
  {
    // An unknown wire identity is never inserted into the catalog.
    FutureDefinition d;
    d.security_id = 4242;
    const auto result = verify(d);
    BOOST_REQUIRE(!result);
    BOOST_CHECK(result.error().error == ReferenceError::unknown_instrument);
    BOOST_CHECK(!result.error().instrument.has_value());
  }
}

// MR-04: a template 56 definition verifies its legs in declared order with exact signed
// ratios, referenced identity and closure.
BOOST_AUTO_TEST_CASE(spread_definition_legs) {
  const auto resolver = energy_resolver();
  const MessageKey source{
      {RunId{}, ChannelId(201), ChannelEpoch::make(1).value(), PacketSeq::make(401).value()}, 0};
  const auto verify = [&](const SpreadDefinition &definition) {
    const auto decoded =
        decode_ok(datagram(1, 7, {message(kRoot56, 56, spread_definition_body(definition))}),
                  c::FeedKind::definition);
    return resolver->verify(std::get<NativeDefinition>(decoded.messages.at(0).body), ChannelId(101),
                            source);
  };
  // The committed LAB:SP:LAB strategy is a +1 / -1 calendar on CL:M02 and CL:M03, with
  // its profile's two implied levels, as the publisher declares them.
  const auto verified = verify({});
  if (!verified)
    BOOST_FAIL(std::string("verification refused: ") +
               reference_error_name(verified.error().error) + " " + verified.error().field);
  BOOST_REQUIRE(verified.value().implied_depth.has_value());
  BOOST_CHECK_EQUAL(*verified.value().implied_depth, 2u);

  const auto refuses = [&](SpreadDefinition definition, ReferenceError error, const char *field) {
    const auto result = verify(definition);
    BOOST_REQUIRE_MESSAGE(!result, "expected " << reference_error_name(error) << " at " << field);
    BOOST_CHECK_EQUAL(reference_error_name(result.error().error), reference_error_name(error));
    BOOST_CHECK_EQUAL(result.error().field, field);
  };
  {
    // A reordered leg vector is a mismatch: flattening may not hide it.
    SpreadDefinition d;
    d.legs = {{2, 2, 1}, {1, 1, 1}};
    refuses(d, ReferenceError::leg_mismatch, "/NoLegs/LegRatioQty");
  }
  {
    // A wrong referenced identity breaks leg closure.
    SpreadDefinition d;
    d.legs = {{1, 1, 1}, {4, 2, 1}};
    refuses(d, ReferenceError::leg_mismatch, "/NoLegs/LegSecurityID");
  }
  {
    // A missing leg is refused rather than treated as a shorter strategy.
    SpreadDefinition d;
    d.legs = {{1, 1, 1}};
    refuses(d, ReferenceError::leg_mismatch, "/NoLegs");
  }
  {
    // A nonpositive magnitude cannot encode a signed ratio.
    SpreadDefinition d;
    d.legs = {{1, 1, 0}, {2, 2, 1}};
    refuses(d, ReferenceError::leg_mismatch, "/NoLegs/LegRatioQty");
  }
  {
    // An unrecognized LegSide is not a sign.
    SpreadDefinition d;
    d.legs = {{1, 3, 1}, {2, 2, 1}};
    refuses(d, ReferenceError::leg_mismatch, "/NoLegs/LegSide");
  }
  {
    // Template 56 publishes SecuritySubType, never SettlCurrency.
    SpreadDefinition d;
    d.sub_type = "";
    refuses(d, ReferenceError::definition_conflict, "/SecuritySubType");
  }
}

// MR-04: the rates override is resolved by exact MatchingPolicyId, not by letter.
BOOST_AUTO_TEST_CASE(effective_matching_policy_override) {
  auto catalog = publisher_catalog();
  // Counter 0x1e is LAB:SR3:M1, the instrument the committed publisher scenario
  // overrides to matching policy 1.
  const auto rates = InstrumentId::parse("01000000000000001e00000000000000").value();
  NativeReferenceResolver::OwnerBinding owner;
  owner.incremental = ChannelId(103);
  owner.segment = SegmentId(3);
  owner.allowlist = {rates};
  owner.explicit_depth = 10;
  // Without the override the instrument keeps its catalog policy.
  const auto plain = NativeReferenceResolver::create(catalog, CatalogRef{}, {owner}, {});
  BOOST_REQUIRE(bool(plain));
  const auto *spec = plain.value()->resolve(ChannelId(103), InstrumentNamespace::lab, 0x1e);
  BOOST_REQUIRE(spec != nullptr);
  BOOST_CHECK(plain.value()->effective_policy(rates).value() == spec->matching_policy);
  // With the override the effective policy is the override's exact ID.
  const auto overridden = NativeReferenceResolver::create(catalog, CatalogRef{}, {owner},
                                                          {{rates, MatchingPolicyId(1)}});
  BOOST_REQUIRE(bool(overridden));
  BOOST_CHECK(overridden.value()->effective_policy(rates).value() == MatchingPolicyId(1));
  // An override naming an instrument outside every allowlist is a binding error.
  BOOST_CHECK(!NativeReferenceResolver::create(
      catalog, CatalogRef{}, {owner},
      {{InstrumentId::parse("01000000000000000300000000000000").value(), MatchingPolicyId(1)}}));
}

// MR-03/MR-04: per-instrument price and quantity projection applies the catalog scale,
// the admitted domain and the lot quantum, but never an order-entry grid to a print.
BOOST_AUTO_TEST_CASE(instrument_price_and_quantity_projection) {
  const auto resolver = energy_resolver();
  const auto m03 = InstrumentId::parse("01000000000000000300000000000000").value();
  // 70.01 at scale 2 with the expected factor 10^7.
  const auto price = resolver->price(m03, 7'001'000'000'000LL);
  BOOST_REQUIRE(bool(price));
  BOOST_CHECK_EQUAL(price.value().coefficient, 7001);
  BOOST_CHECK(price.value().unit == m03);
  // The committed CL band covers -100..101 with a 0.01 step, so 70.01 is on the grid.
  BOOST_CHECK(bool(resolver->check_price_domain(m03, price.value(), true)));
  // CL's tick equals its scale granularity, so every representable CL price is on the
  // grid. The committed ES future has a 0.25 tick at scale 2, which gives a price that
  // is exactly representable yet off the order-entry grid: accepted as a public print,
  // refused as executable book depth.
  const auto equity = InstrumentId::parse("01000000000000001b00000000000000").value();
  NativeReferenceResolver::OwnerBinding equity_owner;
  equity_owner.incremental = ChannelId(102);
  equity_owner.segment = SegmentId(2);
  equity_owner.allowlist = {equity};
  equity_owner.explicit_depth = 10;
  const auto equity_resolver =
      NativeReferenceResolver::create(publisher_catalog(), CatalogRef{}, {equity_owner}, {});
  BOOST_REQUIRE(bool(equity_resolver));
  // 7000.01 at scale 2: representable, but not a multiple of the 0.25 step.
  const auto off_grid = equity_resolver.value()->price(equity, 700'001'000'000'000LL);
  BOOST_REQUIRE(bool(off_grid));
  BOOST_CHECK_EQUAL(off_grid.value().coefficient, 700001);
  BOOST_CHECK(bool(equity_resolver.value()->check_price_domain(equity, off_grid.value(), false)));
  BOOST_CHECK(!equity_resolver.value()->check_price_domain(equity, off_grid.value(), true));
  // A half-tick CL mantissa has no exact coefficient at scale 2 and is refused by the
  // arithmetic itself rather than by the tick rule.
  BOOST_CHECK(!resolver->price(m03, 7'001'500'000'000LL));
  // A price beyond the admitted upper bound refuses even though i64 could hold it.
  const auto far = resolver->price(m03, 500'000'000'000'000LL);
  BOOST_REQUIRE(bool(far));
  BOOST_CHECK(!resolver->check_price_domain(m03, far.value(), false));
  // A negative price is valid where the domain permits it.
  const auto negative = resolver->price(m03, -1'250'000'000'00LL);
  BOOST_REQUIRE(bool(negative));
  BOOST_CHECK_EQUAL(negative.value().coefficient, -125);
  BOOST_CHECK(bool(resolver->check_price_domain(m03, negative.value(), true)));
  // A Price read at another instrument's key is refused.
  const auto other = InstrumentId::parse("01000000000000000200000000000000").value();
  BOOST_CHECK(!resolver->check_price_domain(other, price.value(), false));

  // Aggregated depth above the per-order maximum is accepted: that maximum is not a
  // depth cap.
  BOOST_CHECK_EQUAL(resolver->quantity(m03, 5000).value().value(), 5000);
  BOOST_CHECK_EQUAL(resolver->quantity(m03, 0).value().value(), 0);
  // A negative quantity and an unknown instrument both refuse.
  BOOST_CHECK(!resolver->quantity(m03, -1));
  BOOST_CHECK(!resolver->quantity(InstrumentId{}, 1));
}

// MR-04: an absent SecurityID resolves through the registered group/asset map, and an
// unknown scope yields no instruments so the caller fences the owning group.
BOOST_AUTO_TEST_CASE(group_scope_resolution) {
  const auto resolver = energy_resolver();
  const auto energy = resolver->resolve_group_scope(ChannelId(101), "ENERGY", "CL");
  // All three allowlisted energy instruments share group ENERGY and asset CL.
  BOOST_CHECK_EQUAL(energy.size(), 3u);
  BOOST_CHECK(resolver->resolve_group_scope(ChannelId(101), "ENERGY", "ES").empty());
  BOOST_CHECK(resolver->resolve_group_scope(ChannelId(102), "ENERGY", "CL").empty());
}
