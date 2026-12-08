#pragma once
#include "marketlab/md_publisher.hpp"
#include "marketlab/rng.hpp"

#include <boost/asio.hpp>

#include <functional>
#include <stdexcept>
#include <memory>

namespace marketlab {

// One observation path of the redundant feed: fixed delay, uniform jitter, independent loss.
struct FeedPath {
    boost::asio::ip::udp::endpoint destination;
    SimTime delay = 0;       // ns
    SimTime jitter = 0;      // extra uniform delay in [0, jitter] ns; may reorder packets
    std::uint32_t loss_bp = 0;  // drop probability per 10,000
};

struct FeedStats {
    std::uint64_t sent = 0;
    std::uint64_t dropped = 0;
};

// Sends each canonical packet once on path A and once on path B over UDP unicast (spec §9.7, §6.2).
// The bytes are identical; only delivery differs. Each path has its own seeded RNG stream, so
// changing one path's faults never changes the other's. Runs on the io_context's thread.
class ABFeed {
public:
    ABFeed(boost::asio::io_context& io, FeedPath a, FeedPath b, std::uint64_t seed, std::uint16_t channel);

    void send(const Packets& packets);
    const FeedStats& stats_a() const { return a_.stats; }
    const FeedStats& stats_b() const { return b_.stats; }

private:
    struct Path {
        FeedPath config;
        Rng rng;
        FeedStats stats;
    };
    void send_on(Path& path, std::shared_ptr<const std::vector<std::uint8_t>> packet);

    boost::asio::io_context& io_;
    boost::asio::ip::udp::socket socket_;
    Path a_, b_;
};

// TCP snapshot service: each accepted connection receives one complete snapshot (a stream of
// self-delimiting LAB packets) and is then closed. The snapshot is taken on the io thread, which
// owns the books, so it is always cut at a complete event boundary.
class SnapshotServer {
public:
    SnapshotServer(boost::asio::io_context& io, const boost::asio::ip::tcp::endpoint& endpoint,
                   std::function<Packets()> take_snapshot);
    void start();
    void stop();
    unsigned short port() const;

private:
    void accept();

    boost::asio::ip::tcp::acceptor acceptor_;
    std::function<Packets()> take_snapshot_;
};

}  // namespace marketlab
