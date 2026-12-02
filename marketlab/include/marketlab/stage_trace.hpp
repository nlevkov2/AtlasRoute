#pragma once
#include "marketlab/event_kernel.hpp"

#include <atlas/wire/codec.hpp>

#include <boost/asio/thread_pool.hpp>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>

namespace marketlab {

// Records the marketlab stages of each order (g0 g1 o0 o1 a0 a1 m0 m1) as an ATJR trace file
// (docs/specs/01b-shared-contracts.md §8). Stamps are this process's monotonic clock: simulated
// gateway and matcher times, never CME measurements. The owner thread only encodes and enqueues;
// one writer thread does the file I/O.
// Orders and cancels are recorded; g0 is when a frame arrived and g1 when it left a forwarding
// hold.
class StageTrace {
public:
  struct Identity {
    atlas::wire::Id run{}, host{}, boot{};
    std::uint32_t producer = 0;
    std::uint64_t prefix = 0;
    atlas::wire::Hash config_hash{};
  };
  StageTrace(const std::filesystem::path &file, Identity identity, std::function<SimTime()> clock);
  ~StageTrace() { finish(); }

  // Append one stage now, with an edge from its direct cause. Returns the node's ID.
  atlas::wire::Id node(atlas::wire::StageCode stage, const atlas::wire::Id &child,
                       const atlas::wire::Id &request, std::optional<atlas::wire::Id> cause = {},
                       std::optional<atlas::wire::ChannelCut> cut = {},
                       std::string rejected = {},       // non-empty: refused, with this reason
                       std::optional<SimTime> at = {}); // when it happened, if not now

  // Drain the queue and stop. Returns records lost to a full queue or a file error: any loss makes
  // the trace incomplete.
  std::uint64_t finish();

private:
  void append(atlas::wire::JournalPayload payload, atlas::wire::Id id, std::uint64_t sequence);
  atlas::wire::Id next_id();

  static constexpr std::uint32_t kQueue = 16'384; // trace_descriptors in scenarios/shared
  Identity identity_;
  std::function<SimTime()> clock_;
  std::uint64_t sequence_ = 0, ids_ = 0;
  std::atomic<std::uint32_t> queued_ = 0;
  std::atomic<std::uint64_t> lost_ = 0;
  std::ofstream out_; // writer thread only, after construction
  boost::asio::thread_pool writer_{1};
};

} // namespace marketlab
