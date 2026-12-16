// Bounded redundant UDP delivery and unchanged ALRC TCP recovery services.
// Each canonical payload has two independently seeded physical observations;
// shared allocation bytes count once while queued A/B work counts separately.
// Owner-thread counters retain drops, queue exhaustion and asynchronous send
// failures so an incomplete publication cannot be reported as successful.
#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/md_publisher.hpp"
#include "marketlab/rng.hpp"

#include <boost/asio.hpp>

#include <functional>
#include <memory>
#include <stdexcept>

namespace marketlab {

// One observation path of the redundant feed: fixed delay, uniform jitter, independent loss.
struct FeedPath {
  boost::asio::ip::udp::endpoint destination;
  SimTime delay = 0;         // ns
  SimTime jitter = 0;        // extra uniform delay in [0, jitter] ns; may reorder packets
  std::uint32_t loss_bp = 0; // drop probability per 10,000
};

struct FeedStats {
  std::uint64_t sent = 0;
  std::uint64_t dropped = 0;
  std::uint64_t failed = 0;
};

struct FeedBudget {
  std::size_t packet_limit = 8192, byte_limit = 16777216;
  std::size_t pending_packets = 0, pending_bytes = 0;
  std::uint64_t exhausted = 0;
};

// Sends each canonical packet once on path A and once on path B over UDP unicast (spec §9.7, §6.2).
// The bytes are identical; only delivery differs. Each path has its own seeded RNG stream, so
// changing one path's faults never changes the other's. Runs on the io_context's thread.
class ABFeed {
public:
  // Share one admitted budget across all native and LAB streams.
  ABFeed(boost::asio::io_context &io, FeedPath a, FeedPath b, Rng rng_a, Rng rng_b,
         std::shared_ptr<FeedBudget> budget = {});

  // Encode and retain one sequenced logical report before transport delivery.
  void send(const Packets &packets);
  // Injected fault: new delay, jitter and loss of one path ('A' or 'B') from now on.
  void configure(char path, SimTime delay, SimTime jitter, std::uint32_t loss_bp);
  // Told of every packet copy: path, whether it was dropped, and its modeled delay.
  std::function<void(char path, std::span<const std::uint8_t> packet, bool dropped, SimTime delay)>
      on_decision;
  // Read path A submission, modeled-loss and asynchronous-failure counters.
  const FeedStats &stats_a() const { return a_.stats; }
  // Read path B submission, modeled-loss and asynchronous-failure counters.
  const FeedStats &stats_b() const { return b_.stats; }

private:
  struct Path {
    FeedPath config;
    Rng rng;
    FeedStats stats;
    char name;
  };
  // Draw deterministic path loss/jitter and retain queued ownership through send completion.
  void send_on(Path &path, std::shared_ptr<const std::vector<std::uint8_t>> packet);

  boost::asio::io_context &io_;
  boost::asio::ip::udp::socket socket_;
  Path a_, b_;
  std::shared_ptr<FeedBudget> budget_;
};

// TCP recovery service on the shared ALRC framing. Each connection may send requests one after
// another; `answer` returns the reply frames, or nothing to close the connection. Runs on the io
// thread that owns the publisher, so answers always fall between complete events.
class RecoveryServer {
public:
  using Answer = std::function<Packets(std::span<const std::uint8_t> request)>;

  // Bind the selected ALRC listener to its complete-event snapshot owner.
  RecoveryServer(boost::asio::io_context &io, const boost::asio::ip::tcp::endpoint &endpoint,
                 Answer answer);
  // Begin owner admission before sockets can introduce external inputs.
  void start();
  // Stop admission and cancel owner timers before destroying referenced services.
  void stop();
  // Read the actual bound listener port for clients and loopback evidence.
  unsigned short port() const;

private:
  class Connection;
  // Retain a new native child and its canonical accepted command semantics.
  void accept();

  boost::asio::ip::tcp::acceptor acceptor_;
  Answer answer_;
};

} // namespace marketlab
