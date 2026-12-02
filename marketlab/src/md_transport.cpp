#include "marketlab/md_transport.hpp"

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;
using asio::ip::udp;

ABFeed::ABFeed(asio::io_context &io, FeedPath a, FeedPath b, Rng rng_a, Rng rng_b)
    : io_(io), socket_(io, udp::endpoint(a.destination.protocol(), 0)), a_{a, rng_a, {}, 'A'},
      b_{b, rng_b, {}, 'B'} {
  for (const FeedPath *p : {&a, &b})
    if (p->delay < 0 || p->jitter < 0 || p->loss_bp > 10'000)
      throw std::invalid_argument("FeedPath: negative delay/jitter or loss above 10,000 bp");
}

void ABFeed::configure(char path, SimTime delay, SimTime jitter, std::uint32_t loss_bp) {
  if (delay < 0 || jitter < 0 || loss_bp > 10'000 || (path != 'A' && path != 'B'))
    throw std::invalid_argument("ABFeed: invalid path settings");
  FeedPath &p = path == 'A' ? a_.config : b_.config;
  p.delay = delay;
  p.jitter = jitter;
  p.loss_bp = loss_bp;
}

void ABFeed::send(const Packets &packets) {
  for (const auto &p : packets) {
    auto shared = std::make_shared<const std::vector<std::uint8_t>>(p); // one canonical copy
    send_on(a_, shared);
    send_on(b_, shared);
  }
}

void ABFeed::send_on(Path &path, std::shared_ptr<const std::vector<std::uint8_t>> packet) {
  // Draw loss and delay for every packet, so a path's stream never depends on its settings'
  // history.
  const bool drop = path.rng.below(10'000) < path.config.loss_bp;
  const SimTime delay =
      path.config.delay +
      static_cast<SimTime>(path.rng.below(static_cast<std::uint64_t>(path.config.jitter) + 1));
  if (on_decision)
    on_decision(path.name, *packet, drop, delay);
  if (drop) {
    ++path.stats.dropped;
    return;
  }
  ++path.stats.sent;
  const udp::endpoint to = path.config.destination;
  auto transmit = [this, packet, to] {
    socket_.async_send_to(asio::buffer(*packet), to,
                          [packet](boost::system::error_code, std::size_t) {});
  };
  if (delay == 0)
    return transmit();
  auto timer = std::make_shared<asio::steady_timer>(io_, std::chrono::nanoseconds(delay));
  timer->async_wait([timer, transmit](boost::system::error_code ec) {
    if (!ec)
      transmit();
  });
}

class RecoveryServer::Connection : public std::enable_shared_from_this<Connection> {
public:
  Connection(tcp::socket socket, Answer answer)
      : socket_(std::move(socket)), answer_(std::move(answer)) {}

  // ALRC: magic at 0, u32 total length at 4, 56-byte header, at most 65,536 bytes.
  void read() {
    request_.resize(56);
    asio::async_read(socket_, asio::buffer(request_),
                     [self = shared_from_this()](boost::system::error_code ec, std::size_t) {
                       if (ec)
                         return;
                       std::uint32_t length = 0;
                       for (std::size_t i = 0; i < 4; ++i)
                         length |= static_cast<std::uint32_t>(self->request_[4 + i]) << (8 * i);
                       if (length < 56 || length > 65'536)
                         return; // dropping the last reference closes the socket
                       self->request_.resize(length);
                       self->read_body();
                     });
  }

private:
  void read_body() {
    asio::async_read(socket_, asio::buffer(request_.data() + 56, request_.size() - 56),
                     [self = shared_from_this()](boost::system::error_code ec, std::size_t) {
                       if (ec)
                         return;
                       self->reply_.clear();
                       for (const auto &f : self->answer_(self->request_))
                         self->reply_.insert(self->reply_.end(), f.begin(), f.end());
                       if (!self->reply_.empty())
                         self->write();
                     });
  }
  void write() {
    asio::async_write(socket_, asio::buffer(reply_),
                      [self = shared_from_this()](boost::system::error_code ec, std::size_t) {
                        if (!ec)
                          self->read();
                      });
  }

  tcp::socket socket_;
  Answer answer_;
  std::vector<std::uint8_t> request_, reply_;
};

RecoveryServer::RecoveryServer(asio::io_context &io, const tcp::endpoint &endpoint, Answer answer)
    : acceptor_(io, endpoint), answer_(std::move(answer)) {}

unsigned short RecoveryServer::port() const { return acceptor_.local_endpoint().port(); }

void RecoveryServer::start() { accept(); }

void RecoveryServer::stop() {
  boost::system::error_code ignored;
  acceptor_.close(ignored);
}

void RecoveryServer::accept() {
  acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted)
      return;
    if (!ec)
      std::make_shared<Connection>(std::move(socket), answer_)->read();
    accept();
  });
}

} // namespace marketlab
