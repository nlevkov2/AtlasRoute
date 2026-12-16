// Single-owner live exchange delivery, including separate manifest-bound native
// incremental/definition/snapshot A/B flows. Admission precedes socket creation;
// auxiliary loops read frozen complete-event state and never mutate economics.
// Shared queue/failure accounting prevents incomplete sends from sealing cleanly.
#pragma once
#include "marketlab/cme_publisher.hpp"
#include "marketlab/exchange.hpp"
#include "marketlab/md_transport.hpp"
#include "marketlab/public_feeds.hpp"
#include "marketlab/tcp_server.hpp"
#include <atlas/contracts/native.hpp>

#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace marketlab {

// Simulator truth as a JSON-lines file readable only by its owner.
class TruthLog {
public:
  // Create an owner-private truth artifact without inheriting permissive file modes.
  explicit TruthLog(const std::filesystem::path &file);
  // Write a complete retained ALRC response before accepting the next request.
  void write(const std::string &line) { out_ << line << '\n'; }
  // Flush the owned output and refuse incomplete persistent evidence.
  void finish(); // throws if anything failed to reach the file

private:
  std::ofstream out_;
};

struct RunArtifact {
  std::string role; // JOURNAL, TRACE or TRUTH
  std::filesystem::path file;
};

// One running exchange: every socket of the run manifest around an Exchange, one LiveKernel
// ordering what reaches it, the injected faults, and the end of the run. Single io_context thread.
class LiveExchange {
public:
  struct Options {
    unsigned short port_offset = 0;
    bool ephemeral_ports = false; // any free port for every listener, for tests
  };
  // `journal`, `trace` and `truth` may be null and must outlive this object.
  LiveExchange(boost::asio::io_context &io, const atlas::SharedContractBundle &shared,
               Exchange &exchange, SegmentServer::Clock clock, InputJournal *journal,
               StageTrace *trace, TruthLog *truth, Options options);

  // Begin owner admission before sockets can introduce external inputs.
  void start();
  // End the run (spec §9.10): stop admission and the market as one ordered event, end working
  // orders, then wait up to `drain` for outgoing reports before closing everything. `done` is
  // called once, last. A second call closes immediately.
  void seal(SimTime drain, std::function<void()> done);

  // Resolve the actual selected TCP server for a known endpoint.
  SegmentServer &server(std::uint32_t endpoint) { return *servers_.at(endpoint); }
  // Resolve the actual A/B delivery owner for a registered stream ChannelId.
  ABFeed &feed(std::uint32_t channel) { return *feeds_.at(channel); }
  // Resolve the incremental stream’s selected ALRC recovery service.
  RecoveryServer &recovery(std::uint32_t channel) { return *recoveries_.at(channel); }
  // Expose the selected public HTTP/WebSocket services without enabling engine trading.
  PublicFeeds &public_feeds() { return *public_; }
  // Read the sole live input owner and its committed logical-time statistics.
  const LiveKernel &kernel() const { return kernel_; }
  std::function<void(const Packets &)> tap; // every published packet, before any feed fault

  // The run's result in the shared RunResult format, for writing after every artifact is complete.
  // Success means sealed with nothing outstanding and all reports written out.
  std::string result(const std::vector<RunArtifact> &artifacts, bool trace_complete) const;

private:
  // Describe current simulator delivery state without claiming packet capture qualification.
  std::string health(); // shared Health record
  // Apply ordered fault settings only to subsequently admitted transport work.
  void apply(const Fault &fault);
  // Wait within the seal deadline for outstanding report delivery before closing owners.
  void drained(SimTime until);
  // Cancel owner timers and close delivery services exactly once.
  void close();
  // Emit and reschedule one independent native auxiliary stream at a frozen UTC origin.
  void native_loop(std::uint32_t channel, bool definitions);

  boost::asio::io_context &io_;
  const atlas::SharedContractBundle &shared_;
  Exchange &exchange_;
  SegmentServer::Clock clock_;
  TruthLog *truth_;
  LiveKernel kernel_;
  boost::asio::steady_timer drain_;
  std::map<std::uint32_t, std::unique_ptr<SegmentServer>> servers_;
  std::map<std::uint32_t, std::unique_ptr<ABFeed>> feeds_;
  std::map<std::uint32_t, std::unique_ptr<RecoveryServer>> recoveries_;
  std::unique_ptr<PublicFeeds> public_;
  struct NativeStream {
    atlas::contracts::NativeBinding binding;
    CmePublisher *publisher = nullptr;
    std::unique_ptr<boost::asio::steady_timer> definition_timer, snapshot_timer;
  };
  std::map<std::uint32_t, NativeStream> native_;
  std::shared_ptr<FeedBudget> feed_budget_ = std::make_shared<FeedBudget>();
  std::function<void()> done_;
  std::uint64_t health_sequence_ = 0;
  bool sealing_ = false, sealed_ = false, closed_ = false, undelivered_ = false;
};

} // namespace marketlab
