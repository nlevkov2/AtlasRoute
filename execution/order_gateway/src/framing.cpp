// Bounded LAB frame assembly and exact write-progress classification.
//
// Purpose and responsibilities
//   Implement `FrameAssembler` and `WriteProgress` (framing.hpp). The assembler prefers
//   zero-copy emission of frames wholly inside the borrowed chunk and copies only the
//   bytes needed for a frame that spans chunks; the progress reducer turns completion
//   (bytes, error) pairs into exact successful ranges and certainty-preserving outcomes.
//
// Ownership and assumptions
//   * The assembly vector is reserved at construction and its size never exceeds the
//     effective max frame, so no append reallocates while a span to it is held.
//   * A frame returned from assembly storage stays valid until the next call; the next
//     call clears it first (`emitted_assembly_`).
#include <algorithm>
#include <atlas/order_gateway/framing.hpp>
#include <limits>

namespace atlas::order_gateway {

// Reserve once at the clamped admitted maximum; never grows afterwards.
FrameAssembler::FrameAssembler(std::size_t max_frame)
    : capacity_(std::clamp<std::size_t>(max_frame, kHeaderBytes, kMaxFrameBytes)),
      max_frame_(capacity_) {
  assembly_.reserve(capacity_);
}

// Lower the effective bound; raising past the reserved capacity is refused silently.
void FrameAssembler::set_max_frame(std::size_t max_frame) noexcept {
  max_frame_ = std::clamp<std::size_t>(max_frame, kHeaderBytes, capacity_);
}

// Clear every cursor and the retained bytes; capacity stays reserved.
void FrameAssembler::reset() noexcept {
  max_frame_ = capacity_;
  assembly_.clear();
  emitted_assembly_ = failed_ = false;
  input_ = {};
  input_position_ = 0;
  input_stamp_ = partial_first_ns_ = 0;
  stream_offset_ = partial_begin_ = 0;
}

// Read the explicit little-endian total-length field.
std::uint32_t FrameAssembler::length_of(const std::uint8_t *bytes) noexcept {
  return static_cast<std::uint32_t>(bytes[0]) | static_cast<std::uint32_t>(bytes[1]) << 8 |
         static_cast<std::uint32_t>(bytes[2]) << 16 | static_cast<std::uint32_t>(bytes[3]) << 24;
}

// Borrow one chunk; the caller keeps the underlying buffer unmodified until consumed.
void FrameAssembler::offer(std::span<const std::uint8_t> chunk, std::int64_t completion_ns) {
  input_ = chunk;
  input_position_ = 0;
  input_stamp_ = completion_ns;
}

// Retained incomplete prefix or bad tail; empty once a frame was just emitted from it.
std::span<const std::uint8_t> FrameAssembler::retained_tail() const noexcept {
  if (emitted_assembly_)
    return {};
  return {assembly_.data(), assembly_.size()};
}

// Retain the bad bytes (bounded) and latch failure; no resynchronization follows.
FrameAssembler::Result FrameAssembler::fail(std::uint32_t declared) {
  failed_ = true;
  if (emitted_assembly_) {
    assembly_.clear();
    emitted_assembly_ = false;
  }
  const auto room = capacity_ - assembly_.size();
  const auto take = std::min(room, input_.size() - input_position_);
  assembly_.insert(assembly_.end(), input_.begin() + static_cast<std::ptrdiff_t>(input_position_),
                   input_.begin() + static_cast<std::ptrdiff_t>(input_position_ + take));
  // The retained bad bytes keep their stream positions: the offset advances over what is
  // now held as evidence, and any excess beyond the bound is consumed as lost tail.
  stream_offset_ += input_.size() - input_position_;
  input_position_ = input_.size();
  Result result;
  result.status = Status::bad_length;
  result.declared_length = declared;
  result.stream_begin = partial_begin_;
  result.stream_end = stream_offset_;
  return result;
}

// Produce the next complete frame from retained assembly plus the borrowed chunk.
FrameAssembler::Result FrameAssembler::next() {
  if (failed_) {
    Result result;
    result.status = Status::bad_length;
    // Further input is consumed without interpretation; the stream is untrusted.
    stream_offset_ += input_.size() - input_position_;
    input_position_ = input_.size();
    return result;
  }
  if (emitted_assembly_) {
    assembly_.clear();
    emitted_assembly_ = false;
  }
  const auto available = input_.size() - input_position_;
  const auto *in = input_.data() + input_position_;
  // Fast path: nothing retained and the whole frame is inside the chunk.
  if (assembly_.empty()) {
    if (available == 0)
      return {};
    partial_begin_ = stream_offset_;
    if (available >= 4) {
      const auto declared = length_of(in);
      if (declared < kHeaderBytes || declared > max_frame_)
        return fail(declared);
      if (available >= declared) {
        if (stream_offset_ > std::numeric_limits<std::uint64_t>::max() - declared)
          return {Status::overflow, {}, 0, 0, 0, 0, declared};
        Result result;
        result.status = Status::frame;
        result.frame = {in, declared};
        result.stream_begin = stream_offset_;
        result.stream_end = stream_offset_ + declared;
        result.first_ns = result.final_ns = input_stamp_;
        result.declared_length = declared;
        stream_offset_ += declared;
        input_position_ += declared;
        return result;
      }
    }
    // Start a partial frame: this read is its first contributing observation.
    partial_first_ns_ = input_stamp_;
  }
  // Slow path: complete the header, then copy only the bytes the frame needs.
  if (assembly_.size() < 4) {
    const auto take = std::min<std::size_t>(4 - assembly_.size(), available);
    assembly_.insert(assembly_.end(), in, in + take);
    input_position_ += take;
    stream_offset_ += take;
    if (assembly_.size() < 4)
      return {};
  }
  const auto declared = length_of(assembly_.data());
  if (declared < kHeaderBytes || declared > max_frame_)
    return fail(declared);
  const auto rest = input_.size() - input_position_;
  const auto take = std::min<std::size_t>(declared - assembly_.size(), rest);
  const auto *from = input_.data() + input_position_;
  assembly_.insert(assembly_.end(), from, from + take);
  input_position_ += take;
  stream_offset_ += take;
  if (assembly_.size() < declared)
    return {};
  Result result;
  result.status = Status::frame;
  result.frame = {assembly_.data(), assembly_.size()};
  result.stream_begin = partial_begin_;
  result.stream_end = stream_offset_;
  // The earliest contributing read is the first-fragment time; the read supplying the
  // final required byte is the availability time. Both are application observations.
  result.first_ns = partial_first_ns_;
  result.final_ns = input_stamp_;
  result.declared_length = declared;
  emitted_assembly_ = true;
  return result;
}

// Begin a frame at the TX cursor with checked addition.
std::optional<WriteProgress> WriteProgress::begin(std::uint64_t tx_begin, std::uint64_t length) {
  if (length == 0 || tx_begin > std::numeric_limits<std::uint64_t>::max() - length)
    return std::nullopt;
  WriteProgress progress;
  progress.tx_begin_ = tx_begin;
  progress.length_ = length;
  return progress;
}

// Note initiation of one async_write_some for the remaining suffix.
void WriteProgress::initiated() noexcept {
  started_ = true;
  outstanding_ = true;
}

// Account bytes before the error: a positive count with an error is still progress.
std::optional<std::pair<std::uint64_t, std::uint64_t>>
WriteProgress::complete(std::uint64_t transferred, bool error) noexcept {
  outstanding_ = false;
  // A socket can never report more than requested; clamp defensively so a buggy stream
  // cannot move the cursor beyond the frame.
  transferred = std::min(transferred, remaining());
  std::optional<std::pair<std::uint64_t, std::uint64_t>> range;
  if (transferred > 0) {
    range = std::pair{tx_begin_ + completed_, tx_begin_ + completed_ + transferred};
    completed_ += transferred;
    zero_progress_ = 0;
  } else if (!error) {
    // A zero-byte success makes no progress; the reactor allows one deferred retry and
    // fails the attempt on repetition instead of spinning.
    ++zero_progress_;
  }
  return range;
}

// Successful prefix, or absent for zero transferred bytes.
std::optional<std::pair<std::uint64_t, std::uint64_t>> WriteProgress::successful() const noexcept {
  if (completed_ == 0)
    return std::nullopt;
  return std::pair{tx_begin_, tx_begin_ + completed_};
}

// Certainty-preserving classification (spec §10.3).
contracts::TransportOutcomeKind WriteProgress::classify(bool evidence_lost) const noexcept {
  using Kind = contracts::TransportOutcomeKind;
  if (!started_)
    return Kind::rejected_before_send;
  if (completed_ == length_)
    // A full completed prefix is FRAME_SUBMITTED even if an error accompanied the final
    // callback; the error is reported separately.
    return Kind::frame_submitted;
  // A pending callback cannot be called zero or partial: its count is unknown.
  if (outstanding_ || evidence_lost)
    return Kind::transport_failed_unknown;
  return completed_ == 0 ? Kind::zero_bytes_sent : Kind::partial_possibly_sent;
}

} // namespace atlas::order_gateway
