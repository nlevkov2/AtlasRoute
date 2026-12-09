// Assert-based self-checks for shared-format market data: ALMD events, ALRC recovery, A/B feed and
// the TCP recovery service. Exit 0 = pass. A hang means a missing datagram or reply.
#include "gateway_client.hpp"
#include "marketlab/background_generator.hpp"
#include "marketlab/md_transport.hpp"

#include <nlohmann/json.hpp>

#include <thread>

using namespace marketlab;
using namespace marketlab::test;
using Json = nlohmann::json;
namespace asio = boost::asio;
using namespace std::chrono_literals;

namespace {
constexpr SimTime kMs = 1'000'000;
constexpr std::uint32_t kEnergy = 1, kEquity = 2;

const std::map<std::string, std::string> &definitions() {
  static const auto d = load_definitions(
      ATLAS_SOURCE_DIR "/scenarios/shared/foundation/catalog.json", catalog_hash(shared()));
  return d;
}

struct Market {
  std::unique_ptr<Segment> segment;
  std::unique_ptr<MarketDataPublisher> md;
  explicit Market(std::uint32_t endpoint)
      : segment(test::segment(endpoint)),
        md(make_publisher(shared(), endpoint, segment->engine, definitions())) {}
};

wire::MarketDatagram datagram(const std::vector<std::uint8_t> &bytes) {
  const auto d = wire::decode_market(bytes); // enforces the 1,200-byte limit
  assert(d && d.consumed == bytes.size());
  return *d.frame;
}

std::vector<std::uint8_t> request(std::uint32_t channel, wire::SnapshotRequest r,
                                  std::uint64_t epoch = 1) {
  const auto f = wire::encode(wire::RecoveryFrame{shared().configuration.run.bytes(), channel,
                                                  epoch, id(70), std::move(r)});
  assert(f);
  return f.value();
}

// Reassemble and validate a recovery reply exactly as an engine would; returns the snapshot JSON.
Json snapshot(const Packets &frames) {
  wire::ChunkAssembly assembly(wire::kRecoverySnapshotChunks, wire::kRecoverySnapshotBytes);
  wire::ChannelCut cut;
  for (const auto &bytes : frames) {
    const auto f = wire::decode_recovery(bytes);
    assert(f && f.frame->request_id == id(70));
    if (const auto *c = std::get_if<wire::SnapshotChunk>(&f.frame->payload)) {
      assert(assembly.add(c->snapshot_id, c->index, c->count, c->whole_hash, c->content.value));
      cut = c->cut;
    } else {
      assert(std::get<wire::SnapshotComplete>(f.frame->payload).cut.event_ordinal ==
             cut.event_ordinal);
      assert(&bytes == &frames.back());
    }
  }
  const auto whole = assembly.complete();
  assert(whole);
  const auto json =
      wire::validate_market_snapshot(whole.value(), shared().configuration.run.bytes(), cut);
  assert(json); // shared schema, run and cut
  return Json::parse(json.value());
}

// Independent client book: applies only complete events, from the feed or a snapshot.
struct RefBook {
  std::uint64_t packet = 0, event = 0;
  std::map<wire::Id, std::uint64_t> sequence;
  std::map<std::tuple<wire::Id, int, Price>, std::uint64_t> levels, implied;
  std::map<wire::Id, std::string> defs;
  std::uint32_t records = 0;
  std::uint64_t trades = 0;

  void apply(const std::vector<std::uint8_t> &bytes) {
    const auto d = datagram(bytes);
    assert(d.packet_sequence == packet + 1);
    packet = d.packet_sequence;
    for (const auto &m : d.messages) {
      assert(m.event_ordinal == event + 1);
      if (const auto *e = std::get_if<wire::EventEnd>(&m.payload)) {
        assert(e->preceding_record_count == records);
        records = 0;
        ++event;
        continue;
      }
      ++records;
      if (const auto *b = std::get_if<wire::BookDelta>(&m.payload)) {
        assert(b->instrument_sequence == ++sequence[b->instrument_id]);
        auto &side_levels = b->domain == 1 ? levels : implied;
        if (b->action == 5)
          std::erase_if(side_levels, [&](const auto &l) {
            return std::get<0>(l.first) == b->instrument_id && std::get<1>(l.first) == b->side;
          });
        else if (b->action == 6)
          side_levels[{b->instrument_id, b->side, *b->price}] = *b->quantity;
        else
          assert(b->action == 7 && side_levels.erase({b->instrument_id, b->side, *b->price}) == 1);
      } else if (const auto *t = std::get_if<wire::Trade>(&m.payload)) {
        assert(t->instrument_sequence == ++sequence[t->instrument_id]);
        ++trades;
      } else if (const auto *c = std::get_if<wire::DefinitionChunk>(&m.payload)) {
        auto &text = defs[c->definition_id];
        text.append(c->JSON_bytes.value.begin(), c->JSON_bytes.value.end());
        if (c->index + 1 == c->count)
          assert(atlas::sha256(text).bytes == c->whole_hash);
      }
    }
  }
  void apply_all(const Packets &ps) {
    for (const auto &p : ps)
      apply(p);
  }
  void install(const Json &s) {
    const auto id_of = [](const Json &j) {
      return atlas::InstrumentId::parse(j.get<std::string>()).value().bytes();
    };
    packet = std::stoull(s["cut"]["packet_sequence"].get<std::string>());
    event = std::stoull(s["cut"]["event_ordinal"].get<std::string>());
    for (const auto &c : s["instrument_cuts"])
      sequence[id_of(c["instrument_id"])] =
          std::stoull(c["instrument_sequence"].get<std::string>());
    for (const auto &l : s["direct_depth"])
      levels[{id_of(l["instrument_id"]), l["side"] == "BUY" ? 1 : 2,
              std::stoll(l["price"].get<std::string>())}] =
          std::stoull(l["quantity"].get<std::string>());
    for (const auto &l : s["implied_depth"])
      implied[{id_of(l["instrument_id"]), l["side"] == "BUY" ? 1 : 2,
               std::stoll(l["price"].get<std::string>())}] =
          std::stoull(l["quantity"].get<std::string>());
  }
  // Displayed implied levels of one instrument.
  std::map<std::tuple<wire::Id, int, Price>, std::uint64_t> implied_of(const char *alias) const {
    auto out = implied;
    std::erase_if(out, [&](const auto &l) {
      return std::get<0>(l.first) != instrument(*catalog(), alias).id.bytes();
    });
    return out;
  }
  // The client book must equal the true best 10 levels per side.
  bool matches(const char *alias, const OrderBook &book) const {
    const wire::Id key = instrument(*catalog(), alias).id.bytes();
    std::map<std::tuple<wire::Id, int, Price>, std::uint64_t> want, mine;
    int count[2] = {0, 0};
    for (const auto &l : book.levels())
      if (count[l.side == Side::Sell]++ < 10)
        want[{key, l.side == Side::Buy ? 1 : 2, l.price}] = static_cast<std::uint64_t>(l.qty);
    for (const auto &l : levels)
      if (std::get<0>(l.first) == key)
        mine.insert(l);
    return want == mine;
  }
};

void opening_event() {
  Market m(kEnergy);
  bool threw = false;
  try {
    m.md->publish();
  } catch (const std::logic_error &) {
    threw = true;
  }
  assert(threw);
  RefBook ref;
  const auto ps = m.md->open();
  ref.apply_all(ps);
  assert(ps.size() > 38 && ref.event == 1 && ref.defs.size() == 38 && ref.levels.empty());
  const auto &cl = instrument(*catalog(), "LAB:CL:M01");
  assert(ref.defs[cl.id.bytes()] == definitions().at(cl.id.hex()));
  assert(Json::parse(ref.defs[cl.id.bytes()])["aliases"][0] == "LAB:CL:M01" &&
         ref.sequence[cl.id.bytes()] == 2);
  assert(m.md->publish().empty() &&
         m.md->cut().packet_sequence == ps.size()); // quiet: nothing used
  assert(datagram(ps.back()).messages.size() == m.md->cut().message_ordinal + 1);
}

void implied_trade_is_one_event_on_three_books() {
  Market m(kEnergy);
  RefBook ref;
  ref.apply_all(m.md->open());
  rest(*m.segment, "LAB:CL:M01", Side::Sell, 7'001, 2);
  rest(*m.segment, "LAB:CL:M02", Side::Buy, 6'799, 2);
  ref.apply_all(m.md->publish());
  assert(ref.levels.size() == 2 && ref.event == 2);
  const auto offer = ref.implied_of("LAB:SP:LAB");
  assert(offer.size() == 1 && std::get<2>(offer.begin()->first) == 202 &&
         offer.begin()->second == 2); // the spread offer, never the undisplayed outrights
  assert(ref.implied_of("LAB:AQ:LAB").begin()->first ==
         std::tuple(instrument(*catalog(), "LAB:AQ:LAB").id.bytes(), 1, Price(-202)));
  assert(ref.implied_of("LAB:CL:M01").empty());
  m.segment->engine.submit(local("LAB:SP:LAB"), {9, Side::Buy, 202, 2, Tif::Ioc});
  ref.apply_all(m.md->publish());
  assert(ref.trades == 3 && ref.event == 3 && ref.levels.empty() && ref.implied.empty());
}

// A state change is public, precedes the book changes it causes, and reaches snapshots.
void trading_state_changes() {
  Market m(kEnergy);
  RefBook ref;
  ref.apply_all(m.md->open());
  rest(*m.segment, "LAB:CL:M01", Side::Sell, 7'001, 2);
  rest(*m.segment, "LAB:CL:M02", Side::Buy, 6'799, 2);
  ref.apply_all(m.md->publish());
  assert(ref.implied_of("LAB:SP:LAB").size() == 1);
  m.segment->engine.set_state(local("LAB:CL:M01"), TradingState::halted);
  const auto event = m.md->publish();
  const auto s = std::get<wire::SecurityStatus>(datagram(event.at(0)).messages.at(0).payload);
  assert(s.instrument_id == instrument(*catalog(), "LAB:CL:M01").id.bytes() &&
         s.normalized_state == 5 && s.permission_bits == 0 && s.capability_version == 2);
  ref.apply_all(event);
  assert(ref.implied.empty() && ref.levels.size() == 2); // resting orders survive a halt
  assert(m.md->publish().empty());
  const auto id = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  const Json state = snapshot(m.md->recover(request(kEnergy, {{{id}}, {}})))["states"][0];
  assert(state["normalized_state"] == "HALTED" && state["order_permission"] == false &&
         state["capability_version"] == "2");
  m.segment->engine.set_state(local("LAB:CL:M01"), TradingState::open);
  ref.apply_all(m.md->publish());
  assert(ref.implied_of("LAB:SP:LAB").size() == 1);
}

void depth_is_the_best_ten_levels() {
  Market m(kEquity);
  RefBook ref;
  ref.apply_all(m.md->open());
  for (Price k = 1; k <= 15; ++k)
    rest(*m.segment, "LAB:ES:DEC26", Side::Sell, 700'000 + 25 * k, 1);
  ref.apply_all(m.md->publish());
  OrderBook &es = m.segment->engine.book(local("LAB:ES:DEC26"));
  assert(ref.levels.size() == 10 && ref.matches("LAB:ES:DEC26", es));
  rest(*m.segment, "LAB:ES:DEC26", Side::Sell, 700'000 + 25 * 20, 1); // below the display
  assert(m.md->publish().empty());
  es.submit({9, Side::Buy, 700'075, 3, Tif::Ioc}); // deeper levels move up into view
  ref.apply_all(m.md->publish());
  assert(ref.levels.size() == 10 && ref.matches("LAB:ES:DEC26", es));
}

// Independent reference for the spread's implied book: pair the k-th best lot of each leg.
std::map<std::tuple<wire::Id, int, Price>, std::uint64_t> lot_by_lot_spread(SegmentEngine &e) {
  const auto lots = [&](const char *alias, Side side) {
    std::vector<Price> out;
    for (const auto &l : e.book(local(alias)).levels())
      if (l.side == side)
        out.insert(out.end(), static_cast<std::size_t>(l.qty), l.price);
    return out;
  };
  std::map<std::tuple<wire::Id, int, Price>, std::uint64_t> out;
  for (const Side side : {Side::Buy, Side::Sell}) { // implied bid = bid1 - ask2, ask = ask1 - bid2
    const auto front = lots("LAB:CL:M01", side);
    const auto back = lots("LAB:CL:M02", side == Side::Buy ? Side::Sell : Side::Buy);
    std::vector<Price> prices;
    for (std::size_t k = 0; k < std::min(front.size(), back.size()); ++k) {
      if (const Price p = front[k] - back[k]; prices.empty() || prices.back() != p)
        prices.push_back(p);
      if (prices.size() > 2) // the catalog displays two implied levels
        break;
      ++out[{instrument(*catalog(), "LAB:SP:LAB").id.bytes(), side == Side::Buy ? 1 : 2,
             prices.back()}];
    }
  }
  return out;
}

std::vector<GeneratorInstrument> curve(SegmentEngine &e) {
  const auto g = [&](const char *alias) {
    return GeneratorInstrument{
        local(alias), 2, reference_price(*catalog(), instrument(*catalog(), alias)), 1, &e, {}};
  };
  auto spread = g("LAB:SP:LAB");
  spread.legs = {{local("LAB:CL:M01"), 1}, {local("LAB:CL:M02"), -1}};
  return {g("LAB:CL:M01"), g("LAB:CL:M02"), g("LAB:CL:M03"), spread};
}

// Live flow on the whole curve: a client from the start and one joining from a snapshot both hold
// exactly the true best ten levels.
void rebuild_and_snapshot_recovery() {
  Market m(kEnergy);
  SegmentEngine &e = m.segment->engine;
  RefBook first, late;
  bool joined = false;
  first.apply_all(m.md->open());
  BackgroundGenerator gen({}, curve(e), [&](const GeneratorAction &) {
    const auto ps = m.md->publish();
    first.apply_all(ps);
    if (joined)
      late.apply_all(ps);
  });
  const auto check = [&](const RefBook &r) {
    for (const char *alias : {"LAB:CL:M01", "LAB:CL:M02", "LAB:CL:M03", "LAB:SP:LAB"})
      assert(r.matches(alias, e.book(local(alias))));
  };
  gen.initialize(0);
  for (int i = 1; i <= 10'000; ++i) {
    gen.step(i * kMs);
    if (i == 4'000) {
      late.install(snapshot(m.md->recover(request(kEnergy, {}))));
      assert(late.sequence == first.sequence && late.levels == first.levels);
      assert(late.implied == first.implied && !late.implied.empty());
      joined = true;
    }
    if (i % 100 == 0)
      assert(first.implied_of("LAB:SP:LAB") == lot_by_lot_spread(e));
    if (i % 1'000 == 0)
      check(first);
  }
  check(late);
  assert(late.packet == first.packet && late.levels == first.levels &&
         late.implied == first.implied && first.trades > 100);
}

// Private fill first, then public data, then a fence naming exactly the event with its trades.
void fence_covers_the_order_trades() {
  Market m(kEnergy);
  RefBook ref;
  ref.apply_all(m.md->open());
  Client c{kEnergy};
  m.segment->gateway.on_frame(c.connect(), 0);
  rest(*m.segment, "LAB:CL:M01", Side::Sell, 7'001, 2);
  rest(*m.segment, "LAB:CL:M02", Side::Buy, 6'799, 2);
  ref.apply_all(m.md->publish());
  m.segment->gateway.on_frame(c.frame(order(1, "LAB:SP:LAB", Side::Buy, 202, 2)), 0);
  const auto event = m.md->publish();
  const auto f = body<wire::PublicationFence>(m.segment->gateway.fence(m.md->cut())[0]);
  const auto &mark = f.fence.watermarks.value.at(0);
  ref.apply_all(event);
  assert(ref.trades == 3 && ref.levels.empty()); // everything the order consumed
  assert(mark.event_ordinal == ref.event && mark.packet_sequence == ref.packet);
  const auto last = datagram(event.back()).messages.at(mark.message_ordinal).payload;
  assert(std::holds_alternative<wire::EventEnd>(last));
}

void recovery_requests() {
  Market m(kEquity);
  const auto rejected = [&](const Packets &p) {
    assert(p.size() == 1);
    return std::get<wire::RecoveryReject>(wire::decode_recovery(p[0]).frame->payload).reason;
  };
  assert(rejected(m.md->recover(request(kEquity, {}))) ==
         code(wire::ReasonCode::session_not_ready_value));
  m.md->open();
  const auto es = instrument(*catalog(), "LAB:ES:DEC26").id.bytes();
  const Json one = snapshot(m.md->recover(request(kEquity, {{{es}}, {}})));
  assert(one["definitions"].size() == 1 &&
         one["catalog_hash"] == atlas::hash_hex(catalog_hash(shared())));
  assert(snapshot(m.md->recover(request(kEquity, {})))["definitions"].size() == 3);
  const auto cl = instrument(*catalog(), "LAB:CL:M01").id.bytes();
  assert(rejected(m.md->recover(request(kEquity, {{{cl}}, {}}))) ==
         code(wire::ReasonCode::unsupported_definition_value));
  assert(rejected(m.md->recover(request(kEquity, {{}, wire::ChannelCut{kEquity, 1, 99, 0, 99}}))) ==
         code(wire::ReasonCode::invalid_request_value));
  assert(m.md->recover(request(kEnergy, {})).empty() &&
         m.md->recover(request(kEquity, {}, 2)).empty()); // wrong channel, epoch
  assert(m.md->recover(std::vector<std::uint8_t>(60, 0)).empty());
}

void ab_feed_over_udp() {
  asio::io_context client_io, io;
  const auto receiver = [&] {
    return asio::ip::udp::socket(client_io, {asio::ip::make_address("127.0.0.1"), 0});
  };
  auto a = receiver(), b = receiver(), c = receiver(), d = receiver();
  const auto recv = [](asio::ip::udp::socket &s) {
    std::vector<std::uint8_t> buf(2'048);
    buf.resize(s.receive(asio::buffer(buf)));
    return buf;
  };
  ABFeed clean(io, {a.local_endpoint()}, {b.local_endpoint()}, Rng(106, 6, 1), Rng(107, 7, 1));
  ABFeed lossy(io, {c.local_endpoint(), 2 * kMs, kMs, 0}, {d.local_endpoint(), 0, 0, 10'000},
               Rng(106, 6, 2), Rng(107, 7, 2));
  Market m(kEquity);
  const auto ps = m.md->open();
  clean.send(ps);
  lossy.send(ps);
  io.run();
  std::map<std::uint64_t, std::vector<std::uint8_t>> delayed;
  for (const auto &p : ps) {
    const auto x = recv(a), y = recv(b);
    assert(x == p && y == p);
    const auto z = recv(c); // jitter may reorder; all must arrive
    delayed[datagram(z).packet_sequence] = z;
  }
  assert(delayed.size() == ps.size() && d.available() == 0);
  assert(lossy.stats_b().dropped == ps.size() && clean.stats_a().sent == ps.size());
}

void recovery_over_tcp() {
  Market m(kEnergy);
  m.md->open();
  asio::io_context io;
  RecoveryServer server(io, {asio::ip::make_address("127.0.0.1"), 0},
                        [&](auto r) { return m.md->recover(r); });
  server.start();
  std::thread t([&] { io.run(); });
  asio::io_context client_io;
  asio::ip::tcp::socket s(client_io);
  s.connect({asio::ip::make_address("127.0.0.1"), server.port()});
  for (int k = 0; k < 2; ++k) { // several requests per connection
    const auto r = request(kEnergy, {});
    asio::write(s, asio::buffer(r.data(), 20));
    std::this_thread::sleep_for(10ms);
    asio::write(s, asio::buffer(r.data() + 20, r.size() - 20));
    Packets frames;
    do {
      std::vector<std::uint8_t> f(56);
      asio::read(s, asio::buffer(f));
      f.resize(static_cast<std::size_t>(f[4] | f[5] << 8 | f[6] << 16));
      asio::read(s, asio::buffer(f.data() + 56, f.size() - 56));
      frames.push_back(f);
    } while (!std::holds_alternative<wire::SnapshotComplete>(
        wire::decode_recovery(frames.back()).frame->payload));
    assert(snapshot(frames)["definitions"].size() == 38);
  }
  asio::write(s, asio::buffer(std::vector<std::uint8_t>(60, 0))); // malformed: closed
  boost::system::error_code ec;
  std::uint8_t byte;
  s.read_some(asio::buffer(&byte, 1), ec);
  assert(ec);
  asio::post(io, [&] { server.stop(); });
  t.join();
}
} // namespace

int main() {
  opening_event();
  implied_trade_is_one_event_on_three_books();
  trading_state_changes();
  depth_is_the_best_ten_levels();
  rebuild_and_snapshot_recovery();
  fence_covers_the_order_trades();
  recovery_requests();
  ab_feed_over_udp();
  recovery_over_tcp();
  std::puts("market_data_test: all passed");
}
