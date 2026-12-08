#pragma once
#include "marketlab/broker.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/live_kernel.hpp"
#include "marketlab/scenario.hpp"

#include <filesystem>
#include <map>
#include <memory>
#include <optional>

namespace marketlab {

// The whole exchange without sockets or clocks: every segment, its market-data channel, the
// background market and the script. State changes only through the functions below, each given its
// logical time, so the same inputs in the same order always produce the same bytes (spec §9.2).
// Single owner thread.
class Exchange {
public:
  struct Endpoint {
    Endpoint(const atlas::SharedContractBundle &shared, std::uint32_t id,
             const std::map<std::string, std::string> &definitions,
             std::shared_ptr<FuturesAccount> account, const NativeOptions &native,
             FundMarket *fund);
    Segment segment;
    std::unique_ptr<MarketDataPublisher> publisher;
    std::function<void(const Packets &)> feed; // unset: packets only enter the digest
    void publish();
  };

  // The fractional broker and its fund. The fund's quotes publish on `channel`'s endpoint.
  struct Broker {
    Broker(const atlas::SharedContractBundle &shared, const atlas::InstrumentSpec &spec,
           InstrumentRules rules, FundMarket::FuturePrice price);
    std::uint32_t endpoint, channel;
    FundMarket fund;
    BrokerGateway gateway;
  };

  // `background` applies only without a scenario, which carries its own setting.
  Exchange(const atlas::SharedContractBundle &shared, const std::filesystem::path &bundle_file,
           std::uint64_t seed, bool background, std::optional<Scenario> scenario = {},
           bool gross_cap = true);

  std::map<std::uint32_t, Endpoint> &endpoints() { return endpoints_; }
  Broker &broker() { return *broker_; }
  Gateway &gateway(std::uint32_t id);
  bool background() const { return generator_.has_value(); }
  const std::vector<ScenarioEvent> &script() const { return script_; }

  void open(SimTime now);             // definitions, then the background opening book
  Frames committed(std::uint32_t id); // after each gateway frame: publish, then its fences
  void step(SimTime now);             // one background step
  void scripted(std::uint32_t index, SimTime now); // one scenario event
  void seal(SimTime now); // stop order admission and the market, end working orders, publish

  // Reports no client frame asked for, by endpoint. Unset: they only enter the digest.
  std::function<void(std::uint32_t endpoint, Frames)> on_reports;
  // Faults act outside this class. Unset: ignored, as in a replay.
  std::function<void(const Fault &)> on_fault;
  // Simulator truth as JSON lines: hidden match sources, background orders, faults. Restricted: it
  // must never reach the engine.
  void truth(std::function<void(const std::string &)> sink);
  const PublicFeedProfile &feeds() const { return feeds_; }

  // Live run: make the open the kernel's first event, then schedule the script and the 1 ms steps
  // at absolute deadlines. Late steps still run at their logical time; the kernel counts them. Call
  // before any socket is started. `kernel` must outlive the run.
  void start(LiveKernel &kernel, LiveKernel::Clock clock);

  // Apply one journaled input, discarding the gateway's replies.
  void replay(const JournalEntry &entry);

  // Digest of every report frame and market-data packet produced so far, per endpoint, as JSON.
  std::string digests() const;
  // Identity of this run's inputs, as JSON: the header of its input journal.
  const std::string &identity() const { return identity_; }

private:
  void publish();
  void at(SimTime now);            // logical time of everything published from here on
  void settle_broker(SimTime now); // after the fund's quotes or state may have changed
  void schedule_step(LiveKernel &kernel, SimTime due);

  std::unique_ptr<Broker> broker_; // before the endpoints, which publish its fund
  std::map<std::uint32_t, Endpoint> endpoints_;
  std::optional<BackgroundGenerator> generator_;
  std::vector<ScenarioEvent> script_;
  std::map<std::string, std::pair<std::uint32_t, OrderHandle>> scripted_; // endpoint and handle
  std::string identity_;
  PublicFeedProfile feeds_;
  bool sealed_ = false;
  std::function<void(const std::string &)> truth_;
};

} // namespace marketlab
