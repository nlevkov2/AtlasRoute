// Receiver acceptance of bytes produced by the shipping native publisher (review T7m).
//
// Purpose and responsibilities
//   Prove that the receiver reducer commits the real publisher's event shape exactly, using
//   bytes emitted by `marketlab::CmePublisher` itself rather than a hand-written vector. One
//   LAB event large enough to make every category span several native messages (45 trades,
//   64 explicit rows and 46 implied rows; at most 43 rows fit one message) is fed to the
//   publisher across several LAB datagrams. Its native output is checked for the shape §6.4
//   depends on (each category chunked, its final bit only on its last chunk, the event end
//   on the last message, several packets), then delivered to a FROM_PACKET_ONE reducer.
//   The reducer must commit exactly one generation with the books, trades, report
//   baselines and cut written below, with no fault, no recovery request and no unrecovered
//   gap. The event also carries one LAB SecurityStatus, and a second event carries only a
//   status: the emitted template 30 MatchEventIndicator must be exactly 0x00 inside a
//   larger event and 0x80 when the status ends its event, so the receiver's refusal of a
//   category-final bit on a status message cannot fire on the publisher's real bytes.
//
// Role in the architecture
//   The only receiver test that links the simulator library. It uses the publisher as a
//   byte source alone: nothing the reducer sees comes from simulator state other than the
//   datagrams a live receiver would read from its socket, and every expectation is
//   computed from the LAB input this test authored. The other md suites stay free of any
//   simulator link, as the receiver libraries themselves are.
//
// Ownership and assumptions
//   * No socket, no wall clock and no simulator process; the publisher runs in-process.
//   * Expected books, trade report numbers and baselines are counted here from the LAB
//     source list in the order the publisher numbers them (per instrument, in source order,
//     before category packing). The cut is cross-checked against the publisher's own
//     advertised cut, the value its snapshot loop and recovery would name.
//   * The reducer starts FROM_PACKET_ONE with every definition already verified, so each
//     packet is applied on arrival, as on a live owner whose definition loop came first.
//     Without an installed snapshot no empty tail is proved, so levels are compared
//     without tail knowledge (`expect_prices`).
#define BOOST_TEST_MODULE AtlasMarketDataPublisherBytes
#include <boost/test/included/unit_test.hpp>

#include "state_harness.hpp"
#include <atlas/wire/codec.hpp>
#include <marketlab/cme_publisher.hpp>

namespace {

namespace wire = atlas::wire;

// The source LAB channel of CL:M01..M03 in the committed catalog (`layout_channel`).
constexpr std::uint32_t kLabChannel = 1;
// LAB messages per source datagram; small enough for the 1200-byte LAB MTU.
constexpr std::size_t kLabMessagesPerDatagram = 10;

// Build LAB source messages for one event while counting each instrument's native report
// numbers the way the publisher assigns them, so expectations come from this list alone.
struct LabEvent {
  std::vector<wire::MarketMessage> messages;
  std::map<std::string, std::uint32_t> reports;
  // Expected native report number of each trade, in source (and so trade-category) order.
  std::vector<std::uint32_t> trade_reports;

  // Append one book delta (insert when `price` is new on that side, else a change).
  void book(const char *instrument, bool implied, Side side, std::uint16_t rank, std::int64_t price,
            std::uint64_t quantity, bool change) {
    wire::BookDelta delta;
    delta.instrument_id = id(instrument).bytes();
    delta.definition_version = 1;
    delta.instrument_sequence = ++reports[instrument];
    delta.domain =
        static_cast<std::uint8_t>(implied ? wire::BookDomainCode::disseminated_implied_value
                                          : wire::BookDomainCode::explicit_value);
    delta.side = static_cast<std::uint8_t>(side == Side::buy ? wire::SideCode::buy_value
                                                             : wire::SideCode::sell_value);
    delta.action = static_cast<std::uint8_t>(change ? wire::BookOperationCode::change_rank_value
                                                    : wire::BookOperationCode::insert_rank_value);
    delta.rank = rank;
    delta.price = price;
    delta.quantity = quantity;
    messages.push_back({1, delta});
  }

  // Append one public trade.
  void trade(const char *instrument, std::int64_t price, std::uint64_t quantity) {
    wire::Trade print;
    print.instrument_id = id(instrument).bytes();
    print.definition_version = 1;
    print.instrument_sequence = ++reports[instrument];
    print.price = price;
    print.quantity = quantity;
    print.quantity_domain = 1;
    print.volume_role = 1;
    trade_reports.push_back(reports[instrument]);
    messages.push_back({1, print});
  }

  // Append one instrument-scoped security status. It carries no report number: the
  // publisher emits template 30 without RptSeq, so no baseline counts it.
  void status(const char *instrument, wire::TradingStateCode state) {
    wire::SecurityStatus record;
    record.instrument_id = id(instrument).bytes();
    record.raw_state = static_cast<std::uint16_t>(state);
    record.normalized_state = static_cast<std::uint8_t>(state);
    record.permission_bits = 3;
    record.capability_version = 1;
    messages.push_back({1, record});
  }
};

// Feed one LAB event to `publisher` across several LAB datagrams, continuing `lab_sequence`,
// and return the native packets it emits at the event end. Every earlier LAB datagram must
// emit nothing, since only an EventEnd completes a native event.
std::vector<std::vector<std::uint8_t>> publish(marketlab::CmePublisher &publisher,
                                               const LabEvent &event, std::uint64_t &lab_sequence) {
  std::vector<std::vector<std::uint8_t>> native;
  const auto run = RunId::generated(9, 1).value().bytes();
  const auto records = static_cast<std::uint32_t>(event.messages.size());
  for (std::size_t from = 0; from < event.messages.size(); from += kLabMessagesPerDatagram) {
    wire::MarketDatagram lab{run, kLabChannel, 1, ++lab_sequence, {}};
    const auto to = std::min(event.messages.size(), from + kLabMessagesPerDatagram);
    lab.messages.assign(event.messages.begin() + static_cast<std::ptrdiff_t>(from),
                        event.messages.begin() + static_cast<std::ptrdiff_t>(to));
    if (to == event.messages.size())
      lab.messages.push_back({1, wire::EventEnd{records, 1}});
    const auto encoded = wire::encode(lab);
    BOOST_REQUIRE_MESSAGE(bool(encoded), "LAB datagram " << lab_sequence << " did not encode");
    auto out = publisher.apply(encoded.value(), 1796169600000000000ULL);
    if (to == event.messages.size())
      native = std::move(out);
    else
      BOOST_CHECK(out.empty());
  }
  return native;
}

// Return the MatchEventIndicator of every message in a native datagram, by template.
std::vector<std::pair<std::uint16_t, std::uint8_t>>
indicators(const std::vector<std::uint8_t> &packet) {
  std::vector<std::pair<std::uint16_t, std::uint8_t>> out;
  auto decoded = decode_native_datagram(packet, c::FeedKind::incremental);
  BOOST_REQUIRE(decoded);
  for (const auto &message : decoded.datagram->messages) {
    if (const auto *book = std::get_if<NativeIncrementalBook>(&message.body))
      out.emplace_back(46, book->match_event_indicator);
    else if (const auto *trade = std::get_if<NativeTradeSummary>(&message.body))
      out.emplace_back(48, trade->match_event_indicator);
    else if (const auto *status = std::get_if<NativeSecurityStatus>(&message.body))
      out.emplace_back(30, status->match_event_indicator);
    else
      out.emplace_back(0, 0);
  }
  return out;
}

} // namespace

// The publisher's own bytes for one multi-packet, multi-message event commit exactly.
BOOST_AUTO_TEST_CASE(real_publisher_event_commits_exactly) {
  const auto catalog = publisher_catalog();
  marketlab::CmePublisher::Options options;
  options.incremental_channel = kIncremental;
  options.allowlist = {id(kM01), id(kM02), id(kM03)};
  marketlab::CmePublisher publisher(*catalog, kLabChannel, options);

  // Source order interleaves categories per instrument, so the native report numbers do
  // not follow category packing order and the reducer's per-instrument sort is exercised.
  LabEvent event;
  for (std::uint16_t k = 0; k < 10; ++k) {
    const auto quantity = static_cast<std::uint64_t>(k + 1);
    event.book(kM01, false, Side::buy, k + 1, 7000 - k, quantity, false);
    event.book(kM01, true, Side::buy, 1, 6998, quantity, k != 0);
    event.book(kM01, false, Side::sell, k + 1, 7001 + k, quantity, false);
    event.book(kM02, false, Side::buy, k + 1, 6950 - k, quantity, false);
    event.trade(kM02, 6950, 1);
    event.book(kM02, false, Side::sell, k + 1, 6951 + k, quantity, false);
    event.trade(kM02, 6951, 2);
    if (k < 4)
      event.book(kM03, false, Side::buy, k + 1, 6800 - k, quantity, false);
  }
  // 35 more implied changes take M01's implied bid to 45; 25 more trades make 45.
  for (std::uint16_t k = 10; k < 45; ++k)
    event.book(kM01, true, Side::buy, 1, 6998, static_cast<std::uint64_t>(k + 1), true);
  for (int k = 0; k < 25; ++k)
    event.trade(kM02, 6952, 3);
  // A status mid-event: the publisher still emits statuses before every category.
  event.status(kM01, wire::TradingStateCode::open_value);
  event.book(kM01, true, Side::sell, 1, 7003, 1, false);
  BOOST_REQUIRE_EQUAL(event.trade_reports.size(), 45u);

  std::uint64_t lab_sequence = 0;
  const auto native = publish(publisher, event, lab_sequence);

  // The native shape §6.4 relies on: the status first with no indicator bit at all, then
  // trades, explicit and implied messages in that order, two of each, each category's
  // final bit only on its last chunk, the end on the last.
  std::vector<std::pair<std::uint16_t, std::uint8_t>> shape;
  for (const auto &packet : native)
    for (const auto &entry : indicators(packet))
      shape.push_back(entry);
  const std::vector<std::pair<std::uint16_t, std::uint8_t>> expected_shape{
      {30, 0x00}, {48, 0x00}, {48, 0x01}, {46, 0x00}, {46, 0x04}, {46, 0x00}, {46, 0x90}};
  BOOST_CHECK(shape == expected_shape);
  BOOST_REQUIRE_GE(native.size(), 2u);

  // Deliver the publisher's packets to a FROM_PACKET_ONE reducer with verified definitions.
  FakeCore core({}, ReceiverReducer::StartupPolicy::from_packet_one);
  BOOST_CHECK(core.store->state(id(kM01))->trading_state != TradingState::open);
  ReducerOutput last;
  for (std::size_t i = 0; i < native.size(); ++i) {
    auto output = core.deliver(native[i], kIncremental);
    BOOST_CHECK(output.faults.empty());
    BOOST_CHECK(output.invalidations.empty());
    BOOST_CHECK(output.requests.empty());
    if (i + 1 < native.size())
      BOOST_CHECK(output.commits.empty());
    else
      last = std::move(output);
  }
  BOOST_REQUIRE_EQUAL(last.commits.size(), 1u);
  const auto &committed = last.commits.front()->cut;
  BOOST_CHECK_EQUAL(committed.packet.value(), native.size());
  BOOST_CHECK_EQUAL(committed.packet.value(), publisher.cut().packet_sequence);
  BOOST_CHECK_EQUAL(committed.message_ordinal, publisher.cut().message_ordinal);
  BOOST_CHECK_EQUAL(committed.event_ordinal, 1u);
  BOOST_CHECK(last.commits.front()->available);

  BOOST_REQUIRE_EQUAL(last.trades.size(), 45u);
  for (std::size_t k = 0; k < 45; ++k) {
    BOOST_CHECK(last.trades[k].instrument == id(kM02));
    BOOST_CHECK_EQUAL(last.trades[k].key.sequence.value(), event.trade_reports[k]);
    BOOST_CHECK(last.trades[k].cut == committed);
  }
  BOOST_CHECK_EQUAL(last.trades.front().price.coefficient, 6950);
  BOOST_CHECK_EQUAL(last.trades.back().price.coefficient, 6952);
  BOOST_CHECK_EQUAL(last.trades.back().native_quantity, 3);

  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(!core.reducer->needs_recovery());
  BOOST_CHECK(core.store->available());
  // Report baselines: M01 20 explicit + 46 implied, M02 20 explicit + 45 trades, M03 4.
  BOOST_CHECK_EQUAL(core.store->state(id(kM01))->report_baseline->value(), 66u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM02))->report_baseline->value(), 65u);
  BOOST_CHECK_EQUAL(core.store->state(id(kM03))->report_baseline->value(), 4u);
  std::vector<ExpectedLevel> m01_bids, m01_asks, m02_bids, m02_asks, m03_bids;
  for (std::int64_t k = 0; k < 10; ++k) {
    m01_bids.push_back({7000 - k, k + 1});
    m01_asks.push_back({7001 + k, k + 1});
    m02_bids.push_back({6950 - k, k + 1});
    m02_asks.push_back({6951 + k, k + 1});
  }
  for (std::int64_t k = 0; k < 4; ++k)
    m03_bids.push_back({6800 - k, k + 1});
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::buy), m01_bids);
  expect_prices(core.side(kM01, c::BookDomain::explicit_book, Side::sell), m01_asks);
  expect_prices(core.side(kM02, c::BookDomain::explicit_book, Side::buy), m02_bids);
  expect_prices(core.side(kM02, c::BookDomain::explicit_book, Side::sell), m02_asks);
  expect_prices(core.side(kM03, c::BookDomain::explicit_book, Side::buy), m03_bids);
  expect_prices(core.side(kM01, c::BookDomain::disseminated_implied, Side::buy), {{6998, 45}});
  expect_prices(core.side(kM01, c::BookDomain::disseminated_implied, Side::sell), {{7003, 1}});
  // The status was applied by the same commit; only M01 was named.
  BOOST_CHECK(core.store->state(id(kM01))->trading_state == TradingState::open);
  BOOST_CHECK(core.store->state(id(kM03))->trading_state != TradingState::open);

  // A status-only event: one template 30 message carrying the end bit and nothing else,
  // in one packet. It commits event 2 at the publisher's cut and opens M03 alone, with no
  // trade, no report baseline change, no fault and no gap.
  LabEvent status_only;
  status_only.status(kM03, wire::TradingStateCode::open_value);
  const auto status_packets = publish(publisher, status_only, lab_sequence);
  BOOST_REQUIRE_EQUAL(status_packets.size(), 1u);
  const std::vector<std::pair<std::uint16_t, std::uint8_t>> status_shape{{30, 0x80}};
  BOOST_CHECK(indicators(status_packets.front()) == status_shape);
  const auto opened = core.deliver(status_packets.front(), kIncremental);
  BOOST_CHECK(opened.faults.empty());
  BOOST_CHECK(opened.invalidations.empty());
  BOOST_CHECK(opened.requests.empty());
  BOOST_CHECK(opened.trades.empty());
  BOOST_REQUIRE_EQUAL(opened.commits.size(), 1u);
  const auto &status_cut = opened.commits.front()->cut;
  BOOST_CHECK_EQUAL(status_cut.packet.value(), native.size() + 1);
  BOOST_CHECK_EQUAL(status_cut.packet.value(), publisher.cut().packet_sequence);
  BOOST_CHECK_EQUAL(status_cut.message_ordinal, 0u);
  BOOST_CHECK_EQUAL(status_cut.event_ordinal, 2u);
  BOOST_CHECK(core.store->state(id(kM03))->trading_state == TradingState::open);
  BOOST_CHECK_EQUAL(core.store->state(id(kM03))->report_baseline->value(), 4u);
  BOOST_CHECK(core.reducer->unrecovered_gaps().empty());
  BOOST_CHECK(core.store->available());
}
