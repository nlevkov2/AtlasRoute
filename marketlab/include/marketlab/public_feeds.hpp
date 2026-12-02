#pragma once
#include "marketlab/exchange.hpp"

#include <boost/asio.hpp>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>

namespace marketlab {

// The public market as JSON, rebuilt only from published market-data packets (spec §9.9). It has no
// access to the exchange, so it cannot show anything the packets do not. Prices and quantities are
// decimal strings in quote units and native steps.
class PublicView {
public:
  explicit PublicView(const atlas::Catalog &catalog);

  // Apply one packet. Returns the JSON of the event it completes, or nothing. Packets must arrive
  // in sequence, as the publisher produced them. `now` is when they were published.
  std::string apply(std::span<const std::uint8_t> packet, SimTime now);
  // Everything that changed since the last call, merged: best prices, traded quantity and last
  // price per instrument, without event or packet identities. Empty when nothing changed.
  std::string conflated(SimTime interval);
  // Displayed depth of every instrument. `cuts` adds the channel cuts and event identities.
  std::string snapshot(bool cuts) const;

private:
  struct Instrument {
    std::string name, state = "UNKNOWN";
    unsigned scale = 0;
    std::map<Price, std::uint64_t> depth[2][2]; // [explicit, implied][buy, sell]
    std::uint64_t traded = 0;
    Price last = 0;
    bool changed = false;
  };
  struct Channel {
    atlas::wire::ChannelCut cut;
    std::string trades, levels, states; // JSON items of the event being assembled
    SimTime as_of = 0;
  };
  std::string decimal(const Instrument &i, Price price) const;

  std::map<atlas::wire::Id, Instrument> instruments_;
  std::map<std::uint32_t, Channel> channels_;
};

// WebSocket stream and REST snapshot of the public market, on the manifest's ports.
//
// A WebSocket text message holds one or more JSON objects, each ending in a newline.
// WebSocket: PRECISE sends every event with its channel cut; CONFLATED one merged message per
// interval. Each message can be delayed, with seeded jitter, and order is kept. A `fund` record
// follows every second. REST: GET /v1/market/snapshot, GET /v1/fund and GET
// /health/ready (the shared Health record; 503 while the run is being sealed). A CONFLATED snapshot
// is rebuilt once per interval and has no cuts. A client first opens the stream, then reads a
// snapshot and skips events up to its cut. Stale holdings freeze the fund record: only its as_of
// shows it. Limits: 32 connections in all, 1 MiB queued per WebSocket client, then that client is
// dropped.
class PublicFeeds {
public:
  using Clock = std::function<SimTime()>;
  PublicFeeds(boost::asio::io_context &io, const boost::asio::ip::tcp::endpoint &websocket,
              const boost::asio::ip::tcp::endpoint &rest, const atlas::SharedContractBundle &shared,
              Exchange &exchange, Clock clock);
  ~PublicFeeds();

  void start();
  void stop();
  void publish(const Packets &packets); // every packet the exchange publishes, in order
  void stale_holdings(bool stale) { stale_ = stale; }
  std::function<std::string()> health; // JSON; unset: no health resource
  unsigned short websocket_port() const { return websocket_.local_endpoint().port(); }
  unsigned short rest_port() const { return rest_.local_endpoint().port(); }

private:
  class Stream;
  class Request;
  void accept_stream();
  void accept_request();
  void tick(); // conflation interval
  void fund_tick();
  void refresh_fund();
  void broadcast(std::string message);
  void deliver();

  boost::asio::ip::tcp::acceptor websocket_, rest_;
  boost::asio::steady_timer interval_, fund_timer_, delivery_;
  Clock clock_;
  PublicFeedProfile profile_;
  Exchange &exchange_;
  const atlas::FundHoldings &holdings_;
  std::string fund_name_, fund_, snapshot_;
  std::vector<std::string> holding_names_;
  PublicView view_;
  Rng jitter_;
  bool stale_ = false, stopped_ = false;
  SimTime last_due_ = 0;
  std::deque<std::pair<SimTime, std::shared_ptr<const std::string>>> waiting_;
  std::set<std::shared_ptr<Stream>> streams_;
  std::shared_ptr<std::size_t> requests_ = std::make_shared<std::size_t>(0);
};

} // namespace marketlab
