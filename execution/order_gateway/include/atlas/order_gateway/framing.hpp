// Pure bounded LAB framing and exact write-progress accounting.
//
// Purpose and responsibilities
//   * `FrameAssembler` turns arbitrary receive chunks into complete length-delimited LAB
//     gateway frames with exact half-open receive-stream ranges and application-observed
//     first-fragment/availability stamps (spec §9.1). It never decodes a body; the strict
//     codec does that on the complete frame.
//   * `WriteProgress` is the production progress reducer of one active frame write
//     (spec §9.2): it accounts every completion's transferred bytes before its error,
//     yields the exact successful TX range and classifies the final transport outcome.
//
// Role in the architecture
//   Both are pure and socket-free, so deterministic completion scripts (n>0 + error,
//   zero + error, cancellation after positive progress, repeated zero progress) drive the
//   same code the reactor uses on real sockets. The reactor owns one instance of each per
//   connection attempt.
//
// Bounds and ownership
//   * The assembler's storage is reserved once at the admitted maximum frame size and
//     never grows. A declared length outside [44, max] is rejected before any allocation
//     or body interpretation; there is no resynchronization search afterwards.
//   * Input chunks are borrowed only for the duration of `offer`/`next` processing and
//     the caller must not rearm (overwrite) the chunk's buffer while `has_pending_input()`
//     is true. A returned frame span is valid until the next call.
//   * All stream arithmetic is checked; overflow is reported, never wrapped.
#pragma once
#include <atlas/contracts/execution.hpp>
#include <atlas/order_gateway/types.hpp>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace atlas::order_gateway {

class FrameAssembler {
public:
  enum class Status : std::uint8_t {
    frame = 1,      // a complete frame is returned
    need_more = 2,  // all offered bytes consumed; a partial frame may be retained
    bad_length = 3, // declared length outside bounds; stream is untrusted from here
    overflow = 4    // checked stream-offset arithmetic would overflow
  };
  struct Result {
    Status status = Status::need_more;
    std::span<const std::uint8_t> frame;
    std::uint64_t stream_begin = 0, stream_end = 0;
    std::int64_t first_ns = 0, final_ns = 0;
    std::uint32_t declared_length = 0;
  };

  // Reserve the bounded assembly storage once; `max_frame` is clamped to [44, 65536].
  explicit FrameAssembler(std::size_t max_frame = kMaxFrameBytes);
  // Lower the effective bound (e.g. after Ready). Never raises above construction.
  void set_max_frame(std::size_t max_frame) noexcept;
  // Return to the initial empty state for a new connection attempt; the reserved storage
  // is kept, so a recycled attempt never reallocates. Precondition: no read references it.
  void reset() noexcept;
  // Borrow one received chunk stamped at its completion. Precondition: no pending input.
  void offer(std::span<const std::uint8_t> chunk, std::int64_t completion_ns);
  // Produce the next complete frame, or need_more once the chunk is exhausted.
  Result next();
  // True while an offered chunk still has unconsumed bytes.
  bool has_pending_input() const noexcept { return input_position_ < input_.size(); }
  // Exact retained incomplete prefix (or bad tail) for evidence. Never decoded.
  std::span<const std::uint8_t> retained_tail() const noexcept;
  // True when a frame has started but not completed.
  bool partial_in_progress() const noexcept { return !assembly_.empty() && !emitted_assembly_; }
  // Stamp of the earliest read contributing to the current partial frame.
  std::int64_t partial_first_ns() const noexcept { return partial_first_ns_; }
  // Receive-stream offset of the next byte the assembler will consume.
  std::uint64_t stream_offset() const noexcept { return stream_offset_; }
  // True after a bad length; every later call returns bad_length.
  bool failed() const noexcept { return failed_; }

private:
  std::size_t capacity_, max_frame_;
  std::vector<std::uint8_t> assembly_;
  bool emitted_assembly_ = false, failed_ = false;
  std::span<const std::uint8_t> input_;
  std::size_t input_position_ = 0;
  std::int64_t input_stamp_ = 0, partial_first_ns_ = 0;
  std::uint64_t stream_offset_ = 0, partial_begin_ = 0;
  // Read the little-endian u32 total length from four bytes.
  static std::uint32_t length_of(const std::uint8_t *bytes) noexcept;
  // Retain the bad declared length's bytes plus bounded remaining input as evidence.
  Result fail(std::uint32_t declared);
};

// Exact progress of one frame on one connection (spec §9.2, §10.3).
class WriteProgress {
public:
  // Begin a frame at the connection TX cursor. Fails on checked-addition overflow.
  static std::optional<WriteProgress> begin(std::uint64_t tx_begin, std::uint64_t length);
  // Record that one async_write_some for the remaining suffix was initiated.
  void initiated() noexcept;
  // Account one completion: transferred bytes FIRST, then the error flag. Returns the
  // half-open successful range of this completion when `transferred > 0`.
  std::optional<std::pair<std::uint64_t, std::uint64_t>> complete(std::uint64_t transferred,
                                                                  bool error) noexcept;
  // Bytes still to send.
  std::uint64_t remaining() const noexcept { return length_ - completed_; }
  // Completed prefix length.
  std::uint64_t completed() const noexcept { return completed_; }
  std::uint64_t length() const noexcept { return length_; }
  std::uint64_t tx_begin() const noexcept { return tx_begin_; }
  // True while an initiated operation has not completed.
  bool outstanding() const noexcept { return outstanding_; }
  // True once at least one operation was initiated (the frame "started").
  bool started() const noexcept { return started_; }
  bool done() const noexcept { return completed_ == length_; }
  // Consecutive successful completions that transferred zero bytes.
  std::uint32_t zero_progress() const noexcept { return zero_progress_; }
  // Intended physical span of the frame.
  std::pair<std::uint64_t, std::uint64_t> intended() const noexcept {
    return {tx_begin_, tx_begin_ + length_};
  }
  // Successful prefix range, absent when nothing was transferred.
  std::optional<std::pair<std::uint64_t, std::uint64_t>> successful() const noexcept;
  // Classify the outcome now. With an operation still outstanding the answer is a
  // provisional transport_failed_unknown; zero/partial require retired byte counts.
  contracts::TransportOutcomeKind classify(bool evidence_lost = false) const noexcept;

private:
  std::uint64_t tx_begin_ = 0, length_ = 0, completed_ = 0;
  bool started_ = false, outstanding_ = false;
  std::uint32_t zero_progress_ = 0;
};

} // namespace atlas::order_gateway
