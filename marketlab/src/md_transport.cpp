// Single-owner A/B UDP sends with deterministic path draws and shared queue
// admission. Transmission failures remain observable after asynchronous completion;
// ALRC connections retain bounded framing and never accept partial requests.
#include "marketlab/md_transport.hpp"

namespace marketlab {

namespace asio = boost::asio;
using asio::ip::tcp;
using asio::ip::udp;

// Pin independent A/B fault streams and one shared admitted delivery budget.
ABFeed::ABFeed(asio::io_context &io, FeedPath a, FeedPath b, Rng rng_a, Rng rng_b,
               std::shared_ptr<FeedBudget> budget)
    : io_(io), socket_(io, udp::endpoint(a.destination.protocol(), 0)), a_{a, rng_a, {}, 'A'},
      b_{b, rng_b, {}, 'B'}, budget_(budget ? std::move(budget) : std::make_shared<FeedBudget>()) {
  for (const FeedPath *p : {&a, &b})
    if (p->delay < 0 || p->jitter < 0 || p->loss_bp > 10'000 || p->delay > INT64_MAX - p->jitter)
      throw std::invalid_argument("FeedPath: negative delay/jitter or loss above 10,000 bp");
}

// Validate replacement path settings before changing later packet scheduling.
void ABFeed::configure(char path, SimTime delay, SimTime jitter, std::uint32_t loss_bp) {
  if (delay < 0 || jitter < 0 || loss_bp > 10'000 || delay > INT64_MAX - jitter ||
      (path != 'A' && path != 'B'))
    throw std::invalid_argument("ABFeed: invalid path settings");
  FeedPath &p = path == 'A' ? a_.config : b_.config;
  p.delay = delay;
  p.jitter = jitter;
  p.loss_bp = loss_bp;
}

// Encode and retain one sequenced logical report before transport delivery.
void ABFeed::send(const Packets &packets) {
  for (const auto &p : packets) {
    if (p.size() > budget_->byte_limit - budget_->pending_bytes ||
        budget_->packet_limit - budget_->pending_packets < 2) {
      ++budget_->exhausted;
      throw std::runtime_error("PENDING_FEED_CAPACITY_EXCEEDED");
    }
    // Reserve the two observations before enqueuing either; payload storage is
    // released only after both sends (including modeled drops) release ownership.
    budget_->pending_bytes += p.size();
    auto shared = std::shared_ptr<const std::vector<std::uint8_t>>(
        new std::vector<std::uint8_t>(p), [budget = budget_](const auto *payload) {
          budget->pending_bytes -= payload->size();
          delete payload;
        });
    send_on(a_, shared);
    send_on(b_, shared);
  }
}

// Draw deterministic path loss/jitter and retain queued ownership through send completion.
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
  ++budget_->pending_packets;
  const udp::endpoint to = path.config.destination;
  auto transmit = [this, &path, packet, to] {
    socket_.async_send_to(
        asio::buffer(*packet), to,
        [this, &path, packet](boost::system::error_code error, std::size_t written) {
          --budget_->pending_packets;
          if (error || written != packet->size())
            ++path.stats.failed;
        });
  };
  if (delay == 0)
    return transmit();
  auto timer = std::make_shared<asio::steady_timer>(io_, std::chrono::nanoseconds(delay));
  timer->async_wait([this, timer, transmit](boost::system::error_code ec) {
    if (!ec)
      transmit();
    else
      --budget_->pending_packets;
  });
}

class RecoveryServer::Connection : public std::enable_shared_from_this<Connection> {
public:
  // Retain one ALRC connection and its owner-bound snapshot answer callback.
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
  // Complete the bounded ALRC request body before invoking recovery state access.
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
  // Write a complete retained ALRC response before accepting the next request.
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

// Bind the selected ALRC listener to its complete-event snapshot owner.
RecoveryServer::RecoveryServer(asio::io_context &io, const tcp::endpoint &endpoint, Answer answer)
    : acceptor_(io, endpoint), answer_(std::move(answer)) {}

// Read the actual bound listener port for clients and loopback evidence.
unsigned short RecoveryServer::port() const { return acceptor_.local_endpoint().port(); }

// Begin owner admission before sockets can introduce external inputs.
void RecoveryServer::start() { accept(); }

// Stop admission and cancel owner timers before destroying referenced services.
void RecoveryServer::stop() {
  boost::system::error_code ignored;
  acceptor_.close(ignored);
}

// Retain a new native child and its canonical accepted command semantics.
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
