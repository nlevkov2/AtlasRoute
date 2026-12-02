#include "marketlab/md_transport.hpp"

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;
using asio::ip::udp;

namespace {
constexpr std::uint64_t kPathStreamA = 0xA0000ULL;
constexpr std::uint64_t kPathStreamB = 0xB0000ULL;
} // namespace

ABFeed::ABFeed(asio::io_context &io, FeedPath a, FeedPath b, std::uint64_t seed,
               std::uint16_t channel)
    : io_(io), socket_(io, udp::endpoint(a.destination.protocol(), 0)),
      a_{a, Rng(seed, kPathStreamA | channel), {}}, b_{b, Rng(seed, kPathStreamB | channel), {}} {
  for (const FeedPath *p : {&a, &b})
    if (p->delay < 0 || p->jitter < 0 || p->loss_bp > 10'000)
      throw std::invalid_argument("FeedPath: negative delay/jitter or loss above 10,000 bp");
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

SnapshotServer::SnapshotServer(asio::io_context &io, const tcp::endpoint &endpoint,
                               std::function<Packets()> take_snapshot)
    : acceptor_(io, endpoint), take_snapshot_(std::move(take_snapshot)) {}

unsigned short SnapshotServer::port() const { return acceptor_.local_endpoint().port(); }

void SnapshotServer::start() { accept(); }

void SnapshotServer::stop() {
  boost::system::error_code ignored;
  acceptor_.close(ignored);
}

void SnapshotServer::accept() {
  acceptor_.async_accept([this](boost::system::error_code ec, tcp::socket socket) {
    if (ec == asio::error::operation_aborted)
      return;
    if (!ec) {
      auto s = std::make_shared<tcp::socket>(std::move(socket));
      auto bytes = std::make_shared<std::vector<std::uint8_t>>();
      for (const auto &p : take_snapshot_())
        bytes->insert(bytes->end(), p.begin(), p.end());
      asio::async_write(*s, asio::buffer(*bytes),
                        [s, bytes](boost::system::error_code, std::size_t) {
                          boost::system::error_code ignored;
                          s->shutdown(tcp::socket::shutdown_both, ignored);
                          s->close(ignored);
                        });
    }
    accept();
  });
}

} // namespace marketlab
