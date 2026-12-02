#pragma once
#include "marketlab/gateway.hpp"
#include "marketlab/live_kernel.hpp"

#include <boost/asio.hpp>

#include <functional>
#include <memory>

namespace marketlab {

// TCP endpoint for one Gateway (spec §9.6). Runs on the io_context's single thread, which
// must be the only thread touching the gateway and its engine.
// - Reassembles length-prefixed frames from the byte stream; an impossible declared length closes
//   the connection because the stream cannot be resynchronized.
// - One outbound write at a time, so frames never interleave.
// - One client connection per segment; extra connections are closed immediately.
// - A periodic tick drives heartbeats; a gateway-side heartbeat timeout closes the socket.
// - Frames, heartbeat ticks and disconnects go through `admit_through` when set, so a LiveKernel
//   orders them with everything else; otherwise they apply immediately. A connection is not
//   read while the gateway's command capacity of frames waits, so a full queue pushes back through
//   TCP and loses nothing. Frames received before a disconnect still apply before it.
class SegmentServer {
public:
  using Clock = std::function<SimTime()>;

  SegmentServer(boost::asio::io_context &io, const boost::asio::ip::tcp::endpoint &endpoint,
                Gateway &gateway, Clock clock,
                std::chrono::milliseconds tick = std::chrono::milliseconds(100));
  ~SegmentServer();

  void start();
  void stop();
  unsigned short port() const;

  // Send frames no client frame asked for. While no session is established they are dropped here;
  // the gateway has retained its reports for replay.
  void push(const Frames &frames);

  // Injected transport faults (spec §9.10). They change what reaches the socket, never the gateway:
  // its reports stay sequenced and retained, so a client recovers by replay.
  void disconnect();                           // drop the connection now
  void outage(SimTime duration);               // also refuse connections until it ends
  void delay_reports(SimTime delay);           // everything sent from now on, in order
  void drop_reports(std::uint32_t count);      // lose the next writes other than heartbeats
  void duplicate_reports(std::uint32_t count); // send the next writes other than heartbeats twice
  void break_next_write();                     // send half of it, then drop the connection

  // Whether everything handed to the current connection has been written.
  bool idle() const;

  using Admit = std::function<void(InputKind, std::vector<std::uint8_t>, LiveKernel::Apply)>;
  void admit_through(Admit admit) { admit_ = std::move(admit); } // before start()

  // Called after each client frame is fully processed: a complete exchange-event boundary,
  // where market data is published. The frames it returns go to the client.
  void on_event(std::function<Frames()> hook) { on_event_ = std::move(hook); }

private:
  class Connection;

  void accept();
  void schedule_tick();
  void admit(InputKind kind, std::vector<std::uint8_t> bytes, LiveKernel::Apply apply);

  boost::asio::ip::tcp::acceptor acceptor_;
  boost::asio::steady_timer timer_;
  Gateway &gateway_;
  Clock clock_;
  std::chrono::milliseconds tick_;
  std::shared_ptr<Connection> connection_;
  std::function<Frames()> on_event_;
  SimTime report_delay_ = 0, outage_until_ = 0;
  std::uint32_t drops_ = 0, duplicates_ = 0;
  bool break_next_ = false;
  Admit admit_;
};

} // namespace marketlab
