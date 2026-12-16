// Independent scripted LAB gateway peer for real-socket client tests.
//
// Purpose and responsibilities
//   A bounded, test-only TCP peer that the test thread drives step by step: accept one
//   connection on an ephemeral loopback port, read exact LAB frames (44-byte header
//   length prefix), send encoded frames or arbitrary raw bytes (truncated frames, bad
//   lengths), constrain its receive buffer, and close abruptly.
//
// Independence
//   Plain blocking POSIX sockets with poll() timeouts. It shares no code with the
//   reactor (no Asio, no FrameAssembler) and does not link marketlab, so it is an
//   independent implementation of the peer side of the wire. It is not a simulator:
//   every reply is scripted by the test.
#pragma once
#include <atlas/wire/primitives.hpp>
#include <chrono>
#include <cstdint>
#include <optional>
#include <vector>

namespace atlas::order_gateway::test {

class ScriptedPeer {
public:
  using Millis = std::chrono::milliseconds;
  // Bind 127.0.0.1:0 and listen; `receive_buffer` > 0 is applied to accepted sockets.
  explicit ScriptedPeer(int receive_buffer = 0);
  ~ScriptedPeer();
  ScriptedPeer(const ScriptedPeer &) = delete;
  ScriptedPeer &operator=(const ScriptedPeer &) = delete;

  std::uint16_t port() const noexcept { return port_; }
  // Accept the next connection (closing any previous one); false on timeout.
  bool accept(Millis timeout);
  // Read one complete frame; nullopt on timeout, EOF or a bad declared length.
  std::optional<wire::Bytes> read_frame(Millis timeout);
  // Read exactly `n` raw bytes; nullopt on timeout or EOF.
  std::optional<wire::Bytes> read_exact(std::size_t n, Millis timeout);
  // Send all bytes; false on error.
  bool send(const wire::Bytes &bytes);
  // True once the client closed its side (EOF observed within `timeout`).
  bool wait_eof(Millis timeout);
  // Close the accepted connection abruptly.
  void close_connection();
  bool connected() const noexcept { return connection_ >= 0; }

private:
  int listener_ = -1, connection_ = -1, receive_buffer_ = 0;
  std::uint16_t port_ = 0;
};

} // namespace atlas::order_gateway::test
