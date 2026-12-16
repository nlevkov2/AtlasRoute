// Monotonic single-owner input scheduling and exact applied-input journaling.
// Late observations clamp once to committed time; requested, effective and handled
// times remain separate. Bounded pumping yields to sockets without changing owner
// order, and journals redact credentials while preserving deterministic replay.
#include "marketlab/live_kernel.hpp"

#include <atlas/wire/codec.hpp>

#include <boost/asio/post.hpp>

#include <algorithm>
#include <sstream>
#include <utility>

namespace marketlab {

namespace {
// Decode one canonical lower-case hexadecimal journal digit or refuse the input.
int digit(char c) {
  if (c >= '0' && c <= '9')
    return c - '0';
  if (c >= 'a' && c <= 'f')
    return c - 'a' + 10;
  throw std::runtime_error("input journal: bad hex digit");
}

// Credentials never reach a file. A LAB endpoint expects none, so any that is sent is refused; the
// one-byte stand-in is refused the same way on replay.
std::vector<std::uint8_t> without_credential(const JournalEntry &e) {
  if (e.kind != InputKind::Frame)
    return e.bytes;
  auto d = atlas::wire::decode_gateway(e.bytes);
  auto *connect = d ? std::get_if<atlas::wire::Connect>(&d.frame->payload) : nullptr;
  if (!connect || connect->credential.value.empty())
    return e.bytes;
  connect->credential.value = {0};
  const auto bytes = atlas::wire::encode(*d.frame);
  if (!bytes)
    throw std::logic_error("input journal: cannot redact a credential");
  return bytes.value();
}
} // namespace

// Open the applied-input journal and persist its immutable configuration header.
InputJournal::InputJournal(const std::filesystem::path &file, const std::string &header)
    : out_(file, std::ios::binary) {
  out_ << header << '\n';
  if (!out_.flush())
    throw std::runtime_error("cannot write input journal " + file.string());
}

// Persist original/effective/handled time and redacted bytes in final owner order.
void InputJournal::append(const JournalEntry &e) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  const auto bytes = without_credential(e);
  hex.reserve(2 * bytes.size());
  for (const std::uint8_t b : bytes) {
    hex += kHex[b >> 4];
    hex += kHex[b & 15];
  }
  out_ << e.effective << ' ' << e.requested << ' ' << e.handled << ' '
       << static_cast<std::uint16_t>(e.kind) << ' ' << e.source << ' ' << (hex.empty() ? "-" : hex)
       << '\n';
}

// Flush the owned output and refuse incomplete persistent evidence.
void InputJournal::finish(const std::string &footer) {
  out_ << "end " << footer << '\n';
  if (!out_.flush())
    throw std::runtime_error("input journal is incomplete: write failed");
}

// Read a complete bounded framed request or immutable journal representation.
InputJournal::Contents InputJournal::read(const std::filesystem::path &file) {
  std::ifstream in(file, std::ios::binary);
  Contents c;
  if (!std::getline(in, c.header))
    throw std::runtime_error("cannot read input journal " + file.string());
  for (std::string line; std::getline(in, line);) {
    if (line.starts_with("end ")) {
      c.footer = line.substr(4);
      return c;
    }
    std::istringstream fields(line);
    JournalEntry e{};
    std::uint16_t kind = 0;
    std::string hex;
    if (!(fields >> e.effective >> e.requested >> e.handled >> kind >> e.source >> hex) ||
        kind < 1 || kind > (c.header.find("marketlab-journal/2") != std::string::npos ? 9 : 7) ||
        (hex != "-" && hex.size() % 2 != 0))
      throw std::runtime_error("input journal: malformed line");
    e.kind = static_cast<InputKind>(kind);
    if (hex != "-")
      for (std::size_t i = 0; i < hex.size(); i += 2)
        e.bytes.push_back(static_cast<std::uint8_t>(digit(hex[i]) * 16 + digit(hex[i + 1])));
    c.entries.push_back(std::move(e));
  }
  throw std::runtime_error("input journal: no end line, the run did not finish cleanly");
}

// Pin the monotonic owner clock, applied-input journal and admitted heap capacity.
LiveKernel::LiveKernel(boost::asio::io_context &io, RunId run, Clock clock, InputJournal *journal,
                       std::size_t capacity, std::size_t safety_reserve)
    : io_(io), timer_(io), kernel_(run, capacity, false), clock_(std::move(clock)),
      journal_(journal), capacity_(capacity), safety_reserve_(safety_reserve) {
  if (safety_reserve_ >= capacity_)
    throw KernelError("SAFETY_RESERVE_BOUND");
}

// Return the running causal parent without retaining borrowed event storage.
std::vector<Ordinal> LiveKernel::parents() const {
  return running_ ? std::vector<Ordinal>{*running_} : std::vector<Ordinal>{};
}

// Stamp observed input and queue it once at the clamped owner-effective time.
void LiveKernel::admit(InputKind kind, std::uint32_t source, std::vector<std::uint8_t> bytes,
                       Apply apply) {
  if (safety_reserve_ && kind != InputKind::Seal && kind != InputKind::Disconnect &&
      kind != InputKind::Tick && kernel_.pending() >= capacity_ - safety_reserve_)
    throw KernelError("PENDING_KERNEL_CAPACITY_EXCEEDED");
  const SimTime observed = clock_();
  SimTime effective = observed;
  if (kind == InputKind::Frame || kind == InputKind::Disconnect)
    if (const auto h = holds_.find(source); h != holds_.end()) {
      if (observed > INT64_MAX - h->second.delay)
        throw KernelError("DEADLINE_OVERFLOW");
      effective = h->second.last = std::max(observed + h->second.delay, h->second.last);
    }
  add(kernel_.admit_external(effective, static_cast<std::uint16_t>(kind), source, 0, parents()),
      {observed, false, std::move(bytes), std::move(apply)});
}

// Set ordered forwarding delay for later admitted inputs from this owner.
void LiveKernel::hold(std::uint32_t source, SimTime delay) {
  if (delay < 0)
    throw std::invalid_argument("LiveKernel: negative hold");
  holds_[source].delay = delay;
}

// Set the current logical owner time for every subsequent event publication.
void LiveKernel::at(SimTime deadline, InputKind kind, std::uint32_t source, Apply apply) {
  if (safety_reserve_ && kind != InputKind::Seal && kind != InputKind::Disconnect &&
      kind != InputKind::Tick && kernel_.pending() >= capacity_ - safety_reserve_)
    throw KernelError("PENDING_KERNEL_CAPACITY_EXCEEDED");
  add(kernel_.schedule(deadline, static_cast<std::uint16_t>(kind), source, 0, parents()),
      {deadline, true, {}, std::move(apply)});
}

// Retain an already admitted event payload and update queue high-water evidence.
void LiveKernel::add(Ordinal ordinal, Pending pending) {
  pending_.emplace(ordinal, std::move(pending));
  stats_.max_pending = std::max(stats_.max_pending, pending_.size());
  if (!running_) // the pump re-arms itself after the events it is running
    wake();
}

// Arrange owner-thread pumping without creating concurrent event reducers.
void LiveKernel::wake() {
  if (posted_ || stopped_)
    return;
  posted_ = true;
  boost::asio::post(io_, [this] { pump(); });
}

// Stop admission and cancel owner timers before destroying referenced services.
void LiveKernel::stop() {
  stopped_ = true;
  timer_.cancel();
}

// Run a bounded batch before allowing socket observations to progress.
void LiveKernel::pump() {
  posted_ = false;
  const SimTime round = clock_();
  for (std::size_t n = 0; !stopped_; ++n) {
    const auto next = kernel_.next_time();
    if (!next)
      return;
    const SimTime wait = *next - clock_();
    if (wait > 0) {
      timer_.expires_after(std::chrono::nanoseconds(wait)); // replaces any earlier wait
      timer_.async_wait([this](boost::system::error_code ec) {
        if (!ec)
          wake();
      });
      return;
    }
    if (n == kBatch || (n > 0 && clock_() - round >= kRound))
      return wake();
    kernel_.step([this](const Event &e, EventKernel &) { run(e); });
  }
}

// Apply one admitted event at its effective time and journal the resolved outcome.
void LiveKernel::run(const Event &e) {
  auto node = pending_.extract(e.ordinal);
  Pending &p = node.mapped();
  const SimTime handled = clock_();
  if (p.timer) {
    const SimTime late = handled - p.requested;
    ++stats_.timers;
    stats_.late += late > 1'000'000;
    stats_.max_late = std::max(stats_.max_late, late);
    stats_.last_late = late;
  }
  running_ = e.ordinal;
  const bool applied = p.apply(p.bytes, e.time, p.requested);
  running_.reset();
  if (applied && journal_)
    journal_->append({e.time, p.requested, handled, static_cast<InputKind>(e.type), e.source,
                      std::move(p.bytes)});
}

} // namespace marketlab
