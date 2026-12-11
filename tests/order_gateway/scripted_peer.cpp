// Independent scripted LAB gateway peer; see scripted_peer.hpp.
//
// Every blocking call is bounded by poll() with the caller's timeout, so a misbehaving
// client cannot hang a test. Frames are delimited by the little-endian u32 total length
// at offset 0, checked against the 44..65536 bounds before any read of the body.
#include "scripted_peer.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace atlas::order_gateway::test {
namespace {

using Clock = std::chrono::steady_clock;

// Milliseconds left until `deadline`, at least zero.
int remaining(Clock::time_point deadline) {
  const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
  return left.count() < 0 ? 0 : static_cast<int>(left.count());
}

// Wait for `events` on `fd` until `deadline`; true when ready.
bool wait(int fd, short events, Clock::time_point deadline) {
  for (;;) {
    pollfd p{fd, events, 0};
    const int ready = ::poll(&p, 1, remaining(deadline));
    if (ready > 0)
      return true;
    if (ready == 0)
      return false;
    if (errno != EINTR)
      return false;
  }
}

} // namespace

// Bind an ephemeral loopback listener.
ScriptedPeer::ScriptedPeer(int receive_buffer) : receive_buffer_(receive_buffer) {
  listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener_ < 0)
    throw std::runtime_error("peer socket failed");
  int yes = 1;
  ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
  if (receive_buffer_ > 0) // inherited by accepted sockets; must precede listen
    ::setsockopt(listener_, SOL_SOCKET, SO_RCVBUF, &receive_buffer_, sizeof receive_buffer_);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = 0;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(listener_, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0 ||
      ::listen(listener_, 4) != 0)
    throw std::runtime_error("peer bind/listen failed");
  socklen_t length = sizeof address;
  ::getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &length);
  port_ = ntohs(address.sin_port);
}

// Close everything; the client observes EOF/reset.
ScriptedPeer::~ScriptedPeer() {
  close_connection();
  if (listener_ >= 0)
    ::close(listener_);
}

// Accept the next connection within the timeout.
bool ScriptedPeer::accept(Millis timeout) {
  close_connection();
  if (!wait(listener_, POLLIN, Clock::now() + timeout))
    return false;
  connection_ = ::accept(listener_, nullptr, nullptr);
  if (connection_ < 0)
    return false;
  int yes = 1;
  ::setsockopt(connection_, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof yes);
  return true;
}

// Read exactly `n` bytes before the deadline.
std::optional<wire::Bytes> ScriptedPeer::read_exact(std::size_t n, Millis timeout) {
  if (connection_ < 0)
    return std::nullopt;
  const auto deadline = Clock::now() + timeout;
  wire::Bytes out(n);
  std::size_t have = 0;
  while (have < n) {
    if (!wait(connection_, POLLIN, deadline))
      return std::nullopt;
    const auto got = ::recv(connection_, out.data() + have, n - have, 0);
    if (got <= 0) {
      if (got < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      return std::nullopt;
    }
    have += static_cast<std::size_t>(got);
  }
  return out;
}

// Read one length-delimited frame.
std::optional<wire::Bytes> ScriptedPeer::read_frame(Millis timeout) {
  const auto deadline = Clock::now() + timeout;
  auto prefix = read_exact(4, timeout);
  if (!prefix)
    return std::nullopt;
  const std::uint32_t total = std::uint32_t{(*prefix)[0]} | std::uint32_t{(*prefix)[1]} << 8 |
                              std::uint32_t{(*prefix)[2]} << 16 | std::uint32_t{(*prefix)[3]} << 24;
  if (total < 44 || total > 65536)
    return std::nullopt;
  auto rest = read_exact(total - 4,
                         std::chrono::duration_cast<Millis>(deadline - Clock::now()) + Millis(1));
  if (!rest)
    return std::nullopt;
  prefix->insert(prefix->end(), rest->begin(), rest->end());
  return prefix;
}

// Send every byte (bounded by a 5 s write deadline).
bool ScriptedPeer::send(const wire::Bytes &bytes) {
  if (connection_ < 0)
    return false;
  const auto deadline = Clock::now() + std::chrono::seconds(5);
  std::size_t sent = 0;
  while (sent < bytes.size()) {
    if (!wait(connection_, POLLOUT, deadline))
      return false;
#ifdef MSG_NOSIGNAL
    const auto n = ::send(connection_, bytes.data() + sent, bytes.size() - sent, MSG_NOSIGNAL);
#else
    const auto n = ::send(connection_, bytes.data() + sent, bytes.size() - sent, 0);
#endif
    if (n <= 0) {
      if (n < 0 && (errno == EINTR || errno == EAGAIN))
        continue;
      return false;
    }
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

// Drain until EOF or the timeout.
bool ScriptedPeer::wait_eof(Millis timeout) {
  if (connection_ < 0)
    return true;
  const auto deadline = Clock::now() + timeout;
  std::uint8_t sink[4096];
  for (;;) {
    if (!wait(connection_, POLLIN, deadline))
      return false;
    const auto got = ::recv(connection_, sink, sizeof sink, 0);
    if (got == 0)
      return true;
    if (got < 0 && errno != EINTR && errno != EAGAIN)
      return true; // reset counts as closed
  }
}

// Abortive close of the accepted connection.
void ScriptedPeer::close_connection() {
  if (connection_ >= 0) {
    ::close(connection_);
    connection_ = -1;
  }
}

} // namespace atlas::order_gateway::test
