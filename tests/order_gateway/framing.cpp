// Framing, write-progress classification and pacing-credit tests (spec §§9.2–9.4, 10.5).
//
// Purpose
//   Prove the pure transport pieces the reactor relies on: every segmentation of a
//   byte stream yields the same frames with exact stream ranges; a bad declared length
//   closes the stream while preserving earlier frames and the raw tail; write cursors
//   account bytes before errors and classify zero/partial/full/unknown exactly; token
//   buckets refill in integer arithmetic without drift or overflow.
//
// Ownership
//   No sockets and no reactor; frames are encoded with the shared codec.
#define BOOST_TEST_MODULE AtlasOrderGatewayFraming
#include "support.hpp"
#include <atlas/order_gateway/credits.hpp>
#include <atlas/order_gateway/framing.hpp>
#include <boost/test/included/unit_test.hpp>
#include <random>

using namespace atlas;
using namespace atlas::order_gateway;
using Kind = contracts::TransportOutcomeKind;

namespace {

// Three concatenated heartbeat frames of known lengths.
std::vector<wire::Bytes> sample_frames() {
  SessionSettings s;
  s.run_id = test::id(77);
  s.endpoint = 1;
  std::vector<wire::Bytes> out;
  for (std::uint64_t k = 1; k <= 3; ++k)
    out.push_back(test::frame(
        s, 1, k, wire::Heartbeat{k, k == 2 ? std::optional<std::uint64_t>(9) : std::nullopt}));
  return out;
}

// Feed `stream` in the given chunk sizes; collect every emitted frame.
std::vector<FrameAssembler::Result> feed(const wire::Bytes &stream,
                                         const std::vector<std::size_t> &chunks,
                                         std::vector<wire::Bytes> &copies) {
  FrameAssembler assembler;
  std::vector<FrameAssembler::Result> results;
  std::size_t offset = 0, index = 0;
  std::int64_t clock = 100;
  while (offset < stream.size()) {
    const auto size = std::min(chunks[index++ % chunks.size()], stream.size() - offset);
    // The chunk must stay alive only until its frames are consumed; copy them out.
    wire::Bytes chunk(stream.begin() + static_cast<std::ptrdiff_t>(offset),
                      stream.begin() + static_cast<std::ptrdiff_t>(offset + size));
    assembler.offer(chunk, clock++);
    for (;;) {
      auto result = assembler.next();
      if (result.status != FrameAssembler::Status::frame)
        break;
      copies.emplace_back(result.frame.begin(), result.frame.end());
      results.push_back(result);
    }
    offset += size;
  }
  BOOST_TEST(!assembler.partial_in_progress());
  return results;
}

} // namespace

BOOST_AUTO_TEST_CASE(every_segmentation_yields_identical_frames_and_ranges) {
  const auto frames = sample_frames();
  wire::Bytes stream;
  for (const auto &f : frames)
    stream.insert(stream.end(), f.begin(), f.end());
  std::mt19937 rng(42);
  std::vector<std::vector<std::size_t>> plans = {{1}, {2}, {43}, {44}, {45}, {stream.size()}};
  for (int k = 0; k < 50; ++k) {
    std::vector<std::size_t> plan;
    for (int j = 0; j < 8; ++j)
      plan.push_back(std::uniform_int_distribution<std::size_t>(1, 120)(rng));
    plans.push_back(plan);
  }
  for (const auto &plan : plans) {
    std::vector<wire::Bytes> copies;
    const auto results = feed(stream, plan, copies);
    BOOST_TEST_REQUIRE(results.size() == frames.size());
    std::uint64_t offset = 0;
    for (std::size_t i = 0; i < frames.size(); ++i) {
      BOOST_TEST(copies[i] == frames[i]);
      BOOST_TEST(results[i].stream_begin == offset);
      offset += frames[i].size();
      BOOST_TEST(results[i].stream_end == offset);
      BOOST_TEST(results[i].first_ns <= results[i].final_ns);
    }
  }
}

BOOST_AUTO_TEST_CASE(bad_length_preserves_preceding_frames_and_tail) {
  const auto frames = sample_frames();
  wire::Bytes stream = frames[0];
  // A header claiming 43 bytes (below the 44-byte header) follows a valid frame.
  wire::Bytes bad(44, 0);
  bad[0] = 43;
  stream.insert(stream.end(), bad.begin(), bad.end());
  FrameAssembler assembler;
  assembler.offer(stream, 1);
  auto first = assembler.next();
  BOOST_TEST_REQUIRE((first.status == FrameAssembler::Status::frame));
  BOOST_TEST(wire::Bytes(first.frame.begin(), first.frame.end()) == frames[0]);
  auto second = assembler.next();
  BOOST_TEST((second.status == FrameAssembler::Status::bad_length));
  BOOST_TEST(second.declared_length == 43u);
  BOOST_TEST(assembler.failed());
  // No resynchronization: the raw untrusted bytes are retained as evidence.
  BOOST_TEST(assembler.retained_tail().size() == bad.size());
  // Oversized declarations fail the same way.
  FrameAssembler big(1024);
  wire::Bytes huge(8, 0);
  huge[0] = 0x01;
  huge[1] = 0x08; // 2049 > 1024
  big.offer(huge, 1);
  BOOST_TEST((big.next().status == FrameAssembler::Status::bad_length));
}

BOOST_AUTO_TEST_CASE(partial_prefix_is_retained_with_first_byte_time) {
  const auto frames = sample_frames();
  FrameAssembler assembler;
  wire::Bytes prefix(frames[0].begin(), frames[0].begin() + 10);
  assembler.offer(prefix, 500);
  BOOST_TEST((assembler.next().status == FrameAssembler::Status::need_more));
  BOOST_TEST(assembler.partial_in_progress());
  BOOST_TEST(assembler.partial_first_ns() == 500);
  BOOST_TEST(assembler.retained_tail().size() == 10u);
  wire::Bytes rest(frames[0].begin() + 10, frames[0].end());
  assembler.offer(rest, 900);
  auto result = assembler.next();
  BOOST_TEST_REQUIRE((result.status == FrameAssembler::Status::frame));
  BOOST_TEST(result.first_ns == 500);
  BOOST_TEST(result.final_ns == 900);
  BOOST_TEST(!assembler.partial_in_progress());
}

BOOST_AUTO_TEST_CASE(write_progress_classification) {
  // Never started: rejected before send, no successful range.
  auto idle = WriteProgress::begin(100, 50).value();
  BOOST_TEST((idle.classify() == Kind::rejected_before_send));
  BOOST_TEST(!idle.successful());

  // Started, completion reported zero bytes with an error: zero bytes sent.
  auto zero = WriteProgress::begin(100, 50).value();
  zero.initiated();
  BOOST_TEST(!zero.complete(0, true));
  BOOST_TEST((zero.classify() == Kind::zero_bytes_sent));

  // Bytes before errors: 20 bytes accounted, then the error; partial with exact range.
  auto partial = WriteProgress::begin(100, 50).value();
  partial.initiated();
  auto range = partial.complete(20, true);
  BOOST_TEST_REQUIRE(range.has_value());
  BOOST_TEST(range->first == 100u);
  BOOST_TEST(range->second == 120u);
  BOOST_TEST((partial.classify() == Kind::partial_possibly_sent));
  BOOST_TEST(partial.successful()->second == 120u);

  // Full frame across several slices: submitted, intended == successful.
  auto full = WriteProgress::begin(100, 50).value();
  for (std::uint64_t slice : {7u, 7u, 36u}) {
    full.initiated();
    full.complete(slice, false);
  }
  BOOST_TEST(full.done());
  BOOST_TEST((full.classify() == Kind::frame_submitted));
  BOOST_TEST(full.successful()->first == full.intended().first);
  BOOST_TEST(full.successful()->second == full.intended().second);

  // Operation still outstanding (canceled, callback not yet run): unknown, provisional.
  auto pending = WriteProgress::begin(0, 50).value();
  pending.initiated();
  BOOST_TEST((pending.classify() == Kind::transport_failed_unknown));
  // Evidence loss also forces unknown.
  BOOST_TEST((partial.classify(true) == Kind::transport_failed_unknown));

  // A completion claiming more than requested is rejected, never wraps the cursor.
  auto over = WriteProgress::begin(0, 10).value();
  over.initiated();
  over.complete(11, false);
  BOOST_TEST(over.completed() <= 10u);

  // Checked arithmetic: a cursor that would overflow refuses to begin.
  BOOST_TEST(!WriteProgress::begin(std::numeric_limits<std::uint64_t>::max() - 5, 10));
}

BOOST_AUTO_TEST_CASE(token_bucket_refills_exactly) {
  constexpr std::int64_t second = 1'000'000'000;
  TokenBucket bucket(100, 20, true, 0);
  int taken = 0;
  while (bucket.take(0))
    ++taken;
  BOOST_TEST(taken == 20);
  BOOST_TEST(!bucket.available(0));
  // 10 ms at 100/s refills exactly one token; no drift from repeated small steps.
  for (int i = 0; i < 10; ++i)
    bucket.refill(i * second / 1000);
  BOOST_TEST(!bucket.available(9 * second / 1000));
  BOOST_TEST(bucket.available(10 * second / 1000));
  // Never exceeds burst after a long idle period; huge gaps do not overflow.
  bucket.refill(std::numeric_limits<std::int64_t>::max() / 2);
  BOOST_TEST(bucket.tokens() == 20);
  // Reserve: recovery work cannot consume the urgent reserve.
  TokenBucket control(100, 20, true, 0);
  int recovery = 0;
  while (control.take(0, 8))
    ++recovery;
  BOOST_TEST(recovery == 12);
  BOOST_TEST(control.take(0, 0)); // urgent work still has tokens
  // Resume starts at zero: no burst is assumed after reconnect.
  TokenBucket resumed(1000, 200, false, 0);
  BOOST_TEST(!resumed.available(0));
  BOOST_TEST(resumed.next_available(0) == second / 1000);
  // Time going backwards never mints tokens.
  TokenBucket backwards(100, 20, false, 10 * second);
  backwards.refill(5 * second);
  BOOST_TEST(backwards.tokens() == 0);
}
