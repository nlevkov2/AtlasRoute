#include "marketlab/tcp_server.hpp"

#include <algorithm>
#include <array>
#include <deque>

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;

class SegmentServer::Connection : public std::enable_shared_from_this<Connection> {
public:
  Connection(tcp::socket socket, SegmentServer &server)
      : socket_(std::move(socket)), timer_(socket_.get_executor()), server_(server) {
    socket_.set_option(tcp::no_delay(true));
  }

  void start() { read(); }

  // One write per call; `on_submit` runs when that write is handed to the socket.
  void send(const Frames &frames, std::function<void()> on_submit = {}) {
    if (!open_ || frames.empty())
      return;
    const bool heartbeat = frames.size() == 1 && frames[0][6] == 7 && frames[0][7] == 0;
    if (established && !heartbeat && server_.drops_ > 0) {
      --server_.drops_;
      return;
    }
    due_ = std::max(due_, server_.clock_() + server_.report_delay_);
    Write w{{}, std::move(on_submit), due_};
    const bool twice = established && !heartbeat && server_.duplicates_ > 0;
    server_.duplicates_ -= twice;
    for (int copy = 0; copy <= twice; ++copy)
      for (const auto &f : frames)
        w.bytes.insert(w.bytes.end(), f.begin(), f.end());
    queue_.push_back(std::move(w));
    if (queue_.size() == 1)
      write();
  }

  bool idle() const { return queue_.empty(); }

  // Gateway session was established on this socket at some point.
  bool established = false;

  void close() {
    if (!open_)
      return;
    open_ = false;
    timer_.cancel();
    boost::system::error_code ignored;
    socket_.shutdown(tcp::socket::shutdown_both, ignored);
    socket_.close(ignored);
    if (server_.connection_.get() == this) {
      server_.admit(InputKind::Disconnect, {},
                    [&gateway = server_.gateway_](auto, SimTime, SimTime) {
                      gateway.on_disconnect();
                      return true;
                    });
      server_.connection_.reset();
    }
  }

private:
  void read() {
    auto self = shared_from_this();
    reading_ = true;
    socket_.async_read_some(asio::buffer(chunk_), [this, self](auto ec, std::size_t n) {
      reading_ = false;
      if (ec) {
        ended_ = true; // what arrived before still applies first
        return next();
      }
      inbox_.insert(inbox_.end(), chunk_.begin(), chunk_.begin() + static_cast<std::ptrdiff_t>(n));
      drain();
    });
  }

  // Admit every complete frame, then read on while the queue has room.
  void drain() {
    std::vector<std::vector<std::uint8_t>> frames;
    std::size_t pos = 0;
    for (;;) {
      const auto rest = std::span<const std::uint8_t>(inbox_).subspan(pos);
      if (rest.size() < 4)
        break;
      std::uint32_t length = 0; // LAB v1: u32 total frame length, 44-65,536 bytes
      for (std::size_t i = 0; i < 4; ++i)
        length |= static_cast<std::uint32_t>(rest[i]) << (8 * i);
      if (length < 44 || length > 65'536) {
        unrecoverable_ = true; // close once the valid frames before it were applied
        break;
      }
      if (rest.size() < length)
        break;
      frames.emplace_back(rest.begin(), rest.begin() + length);
      pos += length;
    }
    inbox_.erase(inbox_.begin(), inbox_.begin() + static_cast<std::ptrdiff_t>(pos));
    waiting_ += frames.size();
    auto self = shared_from_this();
    for (auto &f : frames)
      server_.admit(InputKind::Frame, std::move(f),
                    [this, self](auto bytes, SimTime now, SimTime observed) {
                      const bool applied = open_ && !closing_;
                      if (applied)
                        apply(bytes, now, observed);
                      --waiting_;
                      next();
                      return applied;
                    });
    next();
  }

  void next() {
    if (!open_ || closing_)
      return;
    if (ended_ || unrecoverable_) {
      if (waiting_ == 0)
        close();
    } else if (!reading_ && waiting_ < server_.gateway_.command_capacity()) {
      read();
    }
  }

  void apply(std::span<const std::uint8_t> frame, SimTime now, SimTime observed) {
    const Frames replies = server_.gateway_.on_frame(frame, now, observed);
    send(replies, server_.gateway_.submission());
    if (server_.gateway_.must_close()) { // after the refusal has been written
      if (queue_.empty())
        return close();
      closing_ = true;
      return;
    }
    if (server_.gateway_.connected())
      established = true;
    if (server_.on_event_)
      send(server_.on_event_());
  }

  void write() {
    auto self = shared_from_this();
    if (const SimTime wait = queue_.front().due - server_.clock_(); wait > 0) {
      timer_.expires_after(std::chrono::nanoseconds(wait));
      timer_.async_wait([this, self](auto ec) {
        if (!ec && open_)
          write();
      });
      return;
    }
    if (established && server_.break_next_) {
      server_.break_next_ = false;
      auto &bytes = queue_.front().bytes;
      bytes.resize(bytes.size() / 2);
      asio::async_write(socket_, asio::buffer(bytes), [this, self](auto, std::size_t) { close(); });
      return;
    }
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
  asio::steady_timer timer_;
  SegmentServer &server_;
  SimTime due_ = 0; // of the latest write, so delayed writes keep their order
  bool open_ = true;
  bool closing_ = false;
  bool unrecoverable_ = false, ended_ = false, reading_ = false;
  std::size_t waiting_ = 0; // admitted frames not applied yet
  std::array<std::uint8_t, 4096> chunk_{};
  std::vector<std::uint8_t> inbox_;
  struct Write {
    std::vector<std::uint8_t> bytes;
    std::function<void()> on_submit;
    SimTime due;
  };
  std::deque<Write> queue_;
};

SegmentServer::SegmentServer(asio::io_context &io, const tcp::endpoint &endpoint, Gateway &gateway,
                             Clock clock, std::chrono::milliseconds tick)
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

void SegmentServer::disconnect() {
  if (connection_)
    connection_->close();
}
void SegmentServer::outage(SimTime duration) {
  outage_until_ = clock_() + duration;
  disconnect();
}
void SegmentServer::delay_reports(SimTime delay) { report_delay_ = delay; }
void SegmentServer::drop_reports(std::uint32_t count) { drops_ = count; }
void SegmentServer::duplicate_reports(std::uint32_t count) { duplicates_ = count; }
void SegmentServer::break_next_write() { break_next_ = true; }
bool SegmentServer::idle() const { return !connection_ || connection_->idle(); }

void SegmentServer::push(const Frames &frames) {
  if (connection_ && gateway_.connected())
    connection_->send(frames);
}

void SegmentServer::admit(InputKind kind, std::vector<std::uint8_t> bytes,
                          LiveKernel::Apply apply) {
  if (admit_)
    return admit_(kind, std::move(bytes), std::move(apply));
  const SimTime now = clock_();
  apply(bytes, now, now);
}

void SegmentServer::accept() {
  acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted)
      return;
    if (!ec) {
      if (connection_ || clock_() < outage_until_) {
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
    admit(InputKind::Tick, {}, [this](auto, SimTime now, SimTime) {
      const Frames out = gateway_.on_timer(now);
      if (connection_) {
        if (connection_->established && !gateway_.connected())
          connection_->close(); // heartbeat timeout
        else
          connection_->send(out);
      }
      return true;
    });
    schedule_tick();
  });
}

} // namespace marketlab
