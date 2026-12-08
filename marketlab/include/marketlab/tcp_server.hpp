#pragma once
#include "marketlab/gateway.hpp"

#include <boost/asio.hpp>

#include <functional>
#include <memory>

namespace marketlab {

// TCP endpoint for one SegmentGateway (spec §9.6). Runs on the io_context's single thread, which
// must be the only thread touching the gateway and its books.
// - Reassembles length-prefixed frames from the byte stream; an impossible declared length closes
//   the connection because the stream cannot be resynchronized.
// - One outbound write at a time, so frames never interleave.
// - One client connection per segment; extra connections are closed immediately.
// - A periodic tick drives heartbeats; a gateway-side heartbeat timeout closes the socket.
// shortcut: wall clock is read directly, not through the event kernel's socket mode; move ingress
// through EventKernel::admit_external when socket-mode ordering and overdue tracking are built.
class SegmentServer {
public:
    using Clock = std::function<SimTime()>;

    SegmentServer(boost::asio::io_context& io, const boost::asio::ip::tcp::endpoint& endpoint,
                  SegmentGateway& gateway, Clock clock,
                  std::chrono::milliseconds tick = std::chrono::milliseconds(100));
    ~SegmentServer();

    void start();
    void stop();
    unsigned short port() const;

    // Send gateway output produced outside a client frame (e.g. background fills). Dropped when no
    // client is connected; the gateway retains sequenced reports for replay.
    void deliver(const Frames& frames);

    // Called after each client frame is fully processed: a complete exchange-event boundary,
    // where market data is published.
    void on_event(std::function<void()> hook) { on_event_ = std::move(hook); }

private:
    class Connection;

    void accept();
    void schedule_tick();

    boost::asio::ip::tcp::acceptor acceptor_;
    boost::asio::steady_timer timer_;
    SegmentGateway& gateway_;
    Clock clock_;
    std::chrono::milliseconds tick_;
    std::shared_ptr<Connection> connection_;
    std::function<void()> on_event_;
};

}  // namespace marketlab
