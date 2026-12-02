#include "marketlab/public_feeds.hpp"

#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>
#include <boost/beast/websocket.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <stdexcept>

namespace marketlab {

namespace asio = boost::asio;
namespace beast = boost::beast;
namespace http = beast::http;
namespace wire = atlas::wire;
using asio::ip::tcp;
using Json = nlohmann::json;

namespace {
constexpr std::size_t kConnections = 32, kStreamBytes = 1'048'576;
constexpr SimTime kFundInterval = 1'000'000'000;

void item(std::string &list, const Json &j) {
  if (!list.empty())
    list += ',';
  list += j.dump();
}
std::string text(std::uint64_t v) { return std::to_string(v); }
} // namespace

PublicView::PublicView(const atlas::Catalog &catalog) {
  for (const auto &i : catalog.definitions().instruments) {
    auto &out = instruments_[i.id.bytes()];
    out.name = i.aliases.front();
    out.scale = i.pricing.scale;
  }
}

std::string PublicView::decimal(const Instrument &i, Price price) const {
  return atlas::format_decimal(price, i.scale).value();
}

std::string PublicView::apply(std::span<const std::uint8_t> packet, SimTime now) {
  const auto d = wire::decode_market(packet);
  if (!d)
    throw std::logic_error("PublicView: the exchange published an invalid packet");
  Channel &c = channels_[d.frame->channel_id];
  std::string out;
  for (std::size_t n = 0; n < d.frame->messages.size(); ++n) {
    const auto &m = d.frame->messages[n];
    if (const auto *b = std::get_if<wire::BookDelta>(&m.payload)) {
      Instrument &i = instruments_.at(b->instrument_id);
      auto &side = i.depth[b->domain - 1][b->side - 1];
      i.changed = true;
      Json level{{"instrument", i.name},
                 {"domain", b->domain == 1 ? "EXPLICIT" : "IMPLIED"},
                 {"side", b->side == 1 ? "BUY" : "SELL"}};
      if (b->action == static_cast<std::uint8_t>(wire::BookOperationCode::clear_side_value)) {
        side.clear();
        level["clear"] = true;
      } else {
        if (b->quantity)
          side[*b->price] = *b->quantity;
        else
          side.erase(*b->price);
        level["price"] = decimal(i, *b->price);
        level["quantity"] = text(b->quantity.value_or(0)); // 0: the level is gone
      }
      item(c.levels, level);
    } else if (const auto *t = std::get_if<wire::Trade>(&m.payload)) {
      Instrument &i = instruments_.at(t->instrument_id);
      i.traded += t->quantity;
      i.last = t->price;
      i.changed = true;
      item(c.trades, {{"instrument", i.name},
                      {"price", decimal(i, t->price)},
                      {"quantity", text(t->quantity)}});
    } else if (const auto *s = std::get_if<wire::SecurityStatus>(&m.payload)) {
      static constexpr const char *kStates[] = {"UNKNOWN", "CLOSED", "PREOPEN",
                                                "OPEN",    "HALTED", "EXPIRED"};
      Instrument &i = instruments_.at(s->instrument_id.value());
      i.state = kStates[s->normalized_state - 1];
      i.changed = true;
      item(c.states, {{"instrument", i.name}, {"state", i.state}});
    } else if (std::holds_alternative<wire::EventEnd>(m.payload)) {
      c.cut = {d.frame->channel_id, d.frame->channel_epoch, d.frame->packet_sequence,
               static_cast<std::uint32_t>(n), m.event_ordinal};
      c.as_of = now;
      out += std::string(out.empty() ? "" : "\n") +
             "{\"type\":\"market\",\"channel\":" + text(c.cut.channel_id) +
             ",\"event_ordinal\":\"" + text(c.cut.event_ordinal) + "\",\"packet_sequence\":\"" +
             text(c.cut.packet_sequence) + "\",\"published_ns\":\"" + std::to_string(now) +
             "\",\"trades\":[" + c.trades + "],\"levels\":[" + c.levels + "],\"states\":[" +
             c.states + "]}";
      c.trades.clear();
      c.levels.clear();
      c.states.clear();
    }
  }
  return out;
}

std::string PublicView::conflated(SimTime interval) {
  Json list = Json::array();
  for (auto &[id, i] : instruments_) {
    if (!i.changed)
      continue;
    i.changed = false;
    Json j{{"instrument", i.name}, {"state", i.state}};
    const auto &bids = i.depth[0][0], &asks = i.depth[0][1];
    if (!bids.empty())
      j["bid"] = {{"price", decimal(i, bids.rbegin()->first)},
                  {"quantity", text(bids.rbegin()->second)}};
    if (!asks.empty())
      j["ask"] = {{"price", decimal(i, asks.begin()->first)},
                  {"quantity", text(asks.begin()->second)}};
    if (i.traded > 0)
      j["trades"] = {{"quantity", text(i.traded)}, {"last_price", decimal(i, i.last)}};
    i.traded = 0;
    list.push_back(std::move(j));
  }
  if (list.empty())
    return {};
  return Json{{"type", "conflated"},
              {"interval_ns", std::to_string(interval)},
              {"instruments", std::move(list)}}
      .dump();
}

std::string PublicView::snapshot(bool cuts) const {
  Json out{{"instruments", Json::array()}};
  SimTime as_of = 0;
  for (const auto &[id, c] : channels_) {
    as_of = std::max(as_of, c.as_of);
    if (cuts)
      out["channels"].push_back({{"channel", id},
                                 {"event_ordinal", text(c.cut.event_ordinal)},
                                 {"packet_sequence", text(c.cut.packet_sequence)},
                                 {"as_of_ns", std::to_string(c.as_of)}});
  }
  out["as_of_ns"] = std::to_string(as_of);
  for (const auto &[id, i] : instruments_) {
    if (i.state == "UNKNOWN")
      continue; // not traded in this run
    Json j{{"instrument", i.name}, {"state", i.state}};
    static constexpr const char *kNames[2][2] = {{"bids", "asks"},
                                                 {"implied_bids", "implied_asks"}};
    for (int domain = 0; domain < 2; ++domain)
      for (int side = 0; side < 2; ++side) {
        Json levels = Json::array();
        const auto &depth = i.depth[domain][side];
        const auto add = [&](const auto &l) {
          levels.push_back({{"price", decimal(i, l.first)}, {"quantity", text(l.second)}});
        };
        if (side == 0)
          std::for_each(depth.rbegin(), depth.rend(), add); // best first
        else
          std::for_each(depth.begin(), depth.end(), add);
        j[kNames[domain][side]] = std::move(levels);
      }
    out["instruments"].push_back(std::move(j));
  }
  return out.dump();
}

class PublicFeeds::Stream : public std::enable_shared_from_this<Stream> {
public:
  Stream(tcp::socket socket, PublicFeeds &feeds) : ws_(std::move(socket)), feeds_(feeds) {
    // A large kernel buffer would hide a slow client behind megabytes of stale messages.
    boost::system::error_code ignored;
    beast::get_lowest_layer(ws_).socket().set_option(asio::socket_base::send_buffer_size(65'536),
                                                     ignored);
    ws_.set_option(beast::websocket::stream_base::timeout::suggested(beast::role_type::server));
    ws_.read_message_max(1'024);
    ws_.text(true);
  }
  void start() {
    ws_.async_accept([self = shared_from_this()](beast::error_code ec) {
      if (ec || self->closed_)
        return self->close();
      self->open_ = true;
      self->read();
    });
  }
  void send(const std::shared_ptr<const std::string> &message) {
    if (!open_)
      return;
    if (pending_.size() + writing_.size() + message->size() > kStreamBytes)
      return close(); // too slow: it must reconnect and read a snapshot
    pending_ += *message;
    pending_ += '\n';
    if (writing_.empty())
      write();
  }
  void close() {
    if (closed_)
      return;
    closed_ = true;
    open_ = false;
    beast::get_lowest_layer(ws_).close();
    feeds_.streams_.erase(shared_from_this());
  }

private:
  void read() { // clients have nothing to say; this answers pings and notices closing
    ws_.async_read(in_, [self = shared_from_this()](beast::error_code ec, std::size_t) {
      if (ec)
        return self->close();
      self->in_.clear();
      self->read();
    });
  }
  void write() { // everything queued so far, so one write per loop turn keeps up with any backlog
    writing_.swap(pending_);
    ws_.async_write(asio::buffer(writing_),
                    [self = shared_from_this()](beast::error_code ec, std::size_t) {
                      if (ec || self->closed_)
                        return self->close();
                      self->writing_.clear();
                      if (!self->pending_.empty())
                        self->write();
                    });
  }

  beast::websocket::stream<beast::tcp_stream> ws_;
  PublicFeeds &feeds_;
  beast::flat_buffer in_{1'024};
  std::string pending_, writing_; // JSON lines
  bool open_ = false, closed_ = false;
};

class PublicFeeds::Request : public std::enable_shared_from_this<Request> {
public:
  Request(tcp::socket socket, PublicFeeds &feeds)
      : stream_(std::move(socket)), feeds_(feeds), open_(feeds.requests_) {
    ++*open_;
  }
  ~Request() { --*open_; } // possibly after the feeds: the io_context may hold the last handler
  void read() {
    parser_.emplace();
    parser_->body_limit(1'024);
    stream_.expires_after(std::chrono::seconds(30));
    http::async_read(stream_, buffer_, *parser_,
                     [self = shared_from_this()](beast::error_code ec, std::size_t) {
                       if (!ec && !self->feeds_.stopped_)
                         self->answer();
                     });
  }

private:
  void answer() {
    const auto &request = parser_->get();
    response_ = {};
    response_.version(request.version());
    response_.keep_alive(request.keep_alive());
    response_.set(http::field::content_type, "application/json");
    response_.set(http::field::cache_control, "no-store");
    if (request.method() != http::verb::get) {
      response_.result(http::status::method_not_allowed);
      response_.set(http::field::allow, "GET");
      response_.body() = R"({"error":"only GET is supported"})";
    } else if (request.target() == "/v1/market/snapshot") {
      response_.body() = feeds_.profile_.conflated ? feeds_.snapshot_ : feeds_.view_.snapshot(true);
    } else if (request.target() == "/v1/fund") {
      response_.body() = feeds_.fund_;
    } else if (request.target() == "/health/ready" && feeds_.health) {
      response_.body() = feeds_.health();
      if (Json::parse(response_.body()).at("state") == "STOPPING")
        response_.result(http::status::service_unavailable);
    } else {
      response_.result(http::status::not_found);
      response_.body() = R"({"error":"unknown resource"})";
    }
    response_.prepare_payload();
    http::async_write(stream_, response_,
                      [self = shared_from_this()](beast::error_code ec, std::size_t) {
                        if (!ec && self->response_.keep_alive() && !self->feeds_.stopped_)
                          self->read();
                      });
  }

  beast::tcp_stream stream_;
  PublicFeeds &feeds_;
  std::shared_ptr<std::size_t> open_;
  beast::flat_buffer buffer_{16'384};
  std::optional<http::request_parser<http::string_body>> parser_;
  http::response<http::string_body> response_;
};

PublicFeeds::PublicFeeds(asio::io_context &io, const tcp::endpoint &websocket,
                         const tcp::endpoint &rest, const atlas::SharedContractBundle &shared,
                         Exchange &exchange, Clock clock)
    : websocket_(io, websocket), rest_(io, rest), interval_(io), fund_timer_(io), delivery_(io),
      clock_(std::move(clock)), profile_(exchange.feeds()), exchange_(exchange),
      holdings_([&]() -> const atlas::FundHoldings & {
        for (const auto &h : shared.foundation->catalog->definitions().holdings)
          if (h.instrument == exchange.broker().fund.spec.id)
            return h;
        throw std::invalid_argument("PublicFeeds: the fund has no holdings");
      }()),
      fund_name_(exchange.broker().fund.spec.aliases.front()), view_(*shared.foundation->catalog),
      jitter_([&] {
        const auto &s = random_stream(shared, "ws-rest");
        return Rng(s.seed, s.stream);
      }()) {
  for (const auto &h : holdings_.holdings)
    holding_names_.push_back(shared.foundation->catalog->find(h.instrument)->aliases.front());
  snapshot_ = view_.snapshot(false);
}

PublicFeeds::~PublicFeeds() { stop(); }

void PublicFeeds::start() {
  accept_stream();
  accept_request();
  refresh_fund();
  fund_tick();
  if (profile_.conflated)
    tick();
}

void PublicFeeds::stop() {
  if (stopped_)
    return;
  stopped_ = true;
  boost::system::error_code ignored;
  websocket_.close(ignored);
  rest_.close(ignored);
  for (auto *t : {&interval_, &fund_timer_, &delivery_})
    t->cancel();
  for (const auto &s : std::set(streams_))
    s->close();
}

void PublicFeeds::accept_stream() {
  websocket_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted || stopped_)
      return;
    if (!ec && streams_.size() + *requests_ < kConnections) {
      const auto s = std::make_shared<Stream>(std::move(socket), *this);
      streams_.insert(s);
      s->start();
    }
    accept_stream();
  });
}

void PublicFeeds::accept_request() {
  rest_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted || stopped_)
      return;
    if (!ec && streams_.size() + *requests_ < kConnections)
      std::make_shared<Request>(std::move(socket), *this)->read();
    accept_request();
  });
}

void PublicFeeds::publish(const Packets &packets) {
  for (const auto &p : packets) {
    std::string event = view_.apply(p, clock_());
    if (!event.empty() && !profile_.conflated)
      broadcast(std::move(event));
  }
}

void PublicFeeds::tick() {
  interval_.expires_after(std::chrono::nanoseconds(profile_.interval));
  interval_.async_wait([this](boost::system::error_code ec) {
    if (ec || stopped_)
      return;
    snapshot_ = view_.snapshot(false);
    if (std::string merged = view_.conflated(profile_.interval); !merged.empty())
      broadcast(std::move(merged));
    tick();
  });
}

void PublicFeeds::refresh_fund() {
  if (stale_ && !fund_.empty())
    return;
  const SimTime now = clock_();
  Json holdings = Json::array();
  for (std::size_t k = 0; k < holdings_.holdings.size(); ++k)
    holdings.push_back(
        {{"instrument", holding_names_[k]},
         {"contracts", std::to_string(holdings_.holdings[k].signed_contract_ratio)}});
  fund_ = Json{{"type", "fund"},
               {"instrument", fund_name_},
               {"as_of_ns", std::to_string(now)},
               {"shares_outstanding", std::to_string(holdings_.shares_outstanding)},
               {"nav_per_share",
                atlas::format_decimal(exchange_.broker().fund.nav_per_share(now), 8).value()},
               {"holdings", std::move(holdings)}}
              .dump();
}

void PublicFeeds::fund_tick() {
  fund_timer_.expires_after(std::chrono::nanoseconds(kFundInterval));
  fund_timer_.async_wait([this](boost::system::error_code ec) {
    if (ec || stopped_)
      return;
    refresh_fund();
    broadcast(fund_);
    fund_tick();
  });
}

void PublicFeeds::broadcast(std::string message) {
  // Draw for every message, so the jitter sequence does not depend on who is listening.
  const SimTime extra =
      static_cast<SimTime>(jitter_.below(static_cast<std::uint64_t>(profile_.jitter) + 1));
  if (streams_.empty() || stopped_)
    return;
  last_due_ = std::max(last_due_, clock_() + profile_.delay + extra);
  waiting_.emplace_back(last_due_, std::make_shared<const std::string>(std::move(message)));
  if (waiting_.size() == 1)
    deliver();
}

void PublicFeeds::deliver() {
  while (!waiting_.empty()) {
    if (const SimTime wait = waiting_.front().first - clock_(); wait > 0) {
      delivery_.expires_after(std::chrono::nanoseconds(wait));
      delivery_.async_wait([this](boost::system::error_code ec) {
        if (!ec && !stopped_)
          deliver();
      });
      return;
    }
    for (const auto &s : std::set(streams_)) // a slow client leaves the set while we send
      s->send(waiting_.front().second);
    waiting_.pop_front();
  }
}

} // namespace marketlab
