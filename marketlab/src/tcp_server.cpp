#include "marketlab/tcp_server.hpp"

#include <array>
#include <deque>

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;

class SegmentServer::Connection : public std::enable_shared_from_this<Connection> {
public:
  Connection(tcp::socket socket, SegmentServer &server)
      : socket_(std::move(socket)), server_(server) {
    socket_.set_option(tcp::no_delay(true));
  }

  void start() { read(); }

  // One write per call; `on_submit` runs when that write is handed to the socket.
  void send(const Frames &frames, std::function<void()> on_submit = {}) {
    if (!open_ || frames.empty())
      return;
    Write w{{}, std::move(on_submit)};
    for (const auto &f : frames)
      w.bytes.insert(w.bytes.end(), f.begin(), f.end());
    queue_.push_back(std::move(w));
    if (queue_.size() == 1)
      write();
  }

  // Gateway session was established on this socket at some point.
  bool established = false;

  void close() {
    if (!open_)
      return;
    open_ = false;
    boost::system::error_code ignored;
    socket_.shutdown(tcp::socket::shutdown_both, ignored);
    socket_.close(ignored);
    if (server_.connection_.get() == this) {
      server_.gateway_.on_disconnect();
      server_.connection_.reset();
    }
  }

private:
  void read() {
    auto self = shared_from_this();
    socket_.async_read_some(asio::buffer(chunk_), [this, self](auto ec, std::size_t n) {
      if (ec)
        return close();
      inbox_.insert(inbox_.end(), chunk_.begin(), chunk_.begin() + static_cast<std::ptrdiff_t>(n));
      if (!drain())
        return close();
      if (!closing_)
        read();
    });
  }

  // Hand every complete frame to the gateway. Returns false on unrecoverable framing.
  bool drain() {
    std::size_t pos = 0;
    while (open_) {
      const auto rest = std::span<const std::uint8_t>(inbox_).subspan(pos);
      if (rest.size() < 4)
        break;
      std::uint32_t length = 0; // LAB v1: u32 total frame length, 44-65,536 bytes
      for (std::size_t i = 0; i < 4; ++i)
        length |= static_cast<std::uint32_t>(rest[i]) << (8 * i);
      if (length < 44 || length > 65'536)
        return false;
      if (rest.size() < length)
        break;
      const Frames replies = server_.gateway_.on_frame(rest.first(length), server_.clock_());
      send(replies, server_.gateway_.submission());
      if (server_.gateway_.must_close()) { // after the refusal has been written
        if (queue_.empty())
          return false;
        closing_ = true;
        return true;
      }
      if (server_.gateway_.connected())
        established = true;
      if (server_.on_event_)
        send(server_.on_event_());
      pos += length;
    }
    inbox_.erase(inbox_.begin(), inbox_.begin() + static_cast<std::ptrdiff_t>(pos));
    return true;
  }

  void write() {
    auto self = shared_from_this();
    asio::async_write(socket_, asio::buffer(queue_.front().bytes),
                      [this, self](auto ec, std::size_t) {
                        if (ec)
                          return close();
                        queue_.pop_front();
                        if (!queue_.empty())
                          write();
                        else if (closing_)
                          close();
                      });
    if (const auto &f = queue_.front().on_submit)
      f();
  }

  tcp::socket socket_;
  SegmentServer &server_;
  bool open_ = true;
  bool closing_ = false;
  std::array<std::uint8_t, 4096> chunk_{};
  std::vector<std::uint8_t> inbox_;
  struct Write {
    std::vector<std::uint8_t> bytes;
    std::function<void()> on_submit;
  };
  std::deque<Write> queue_;
};

SegmentServer::SegmentServer(asio::io_context &io, const tcp::endpoint &endpoint,
                             SegmentGateway &gateway, Clock clock, std::chrono::milliseconds tick)
    : acceptor_(io, endpoint), timer_(io), gateway_(gateway), clock_(std::move(clock)),
      tick_(tick) {}

SegmentServer::~SegmentServer() { stop(); }

unsigned short SegmentServer::port() const { return acceptor_.local_endpoint().port(); }

void SegmentServer::start() {
  accept();
  schedule_tick();
}

void SegmentServer::stop() {
  boost::system::error_code ignored;
  acceptor_.close(ignored);
  timer_.cancel();
  if (connection_)
    connection_->close();
}

void SegmentServer::accept() {
  acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted)
      return;
    if (!ec) {
      if (connection_) {
        boost::system::error_code ignored;
        socket.close(ignored); // one client session per segment
      } else {
        connection_ = std::make_shared<Connection>(std::move(socket), *this);
        connection_->start();
      }
    }
    accept();
  });
}

void SegmentServer::schedule_tick() {
  timer_.expires_after(tick_);
  timer_.async_wait([this](boost::system::error_code ec) {
    if (ec)
      return;
    const Frames out = gateway_.on_timer(clock_());
    if (connection_) {
      if (connection_->established && !gateway_.connected())
        connection_->close(); // heartbeat timeout
      else
        connection_->send(out);
    }
    schedule_tick();
  });
}

} // namespace marketlab
