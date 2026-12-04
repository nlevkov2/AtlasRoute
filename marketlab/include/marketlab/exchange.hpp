// Single-owner exchange orchestration and deterministic applied-input ordering.
// Shared v2 scenarios select endpoints, effective policies and background members
// explicitly; journal identities retain exact settings and artifact bindings.
#pragma once
#include "marketlab/broker.hpp"
#include "marketlab/cme_publisher.hpp"
#include "marketlab/lab_segments.hpp"
#include "marketlab/live_kernel.hpp"
#include "marketlab/scenario.hpp"
#include <atlas/contracts/native.hpp>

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
    // Bind one endpoint matcher, gateway and source LAB publisher to the same catalog.
    Endpoint(const atlas::SharedContractBundle &shared, std::uint32_t id,
             const std::map<std::string, std::string> &definitions,
             std::shared_ptr<FuturesAccount> account, const NativeOptions &native,
             FundMarket *fund);
    Segment segment;
    std::unique_ptr<MarketDataPublisher> publisher;
    std::function<void(const Packets &)> feed; // unset: packets only enter the digest
    // Publish one complete LAB event and invoke selected delivery adapters once.
    void publish(SimTime now);
    // Convert complete source packets under the frozen UTC mapping before delivery.
    void deliver(const Packets &packets, SimTime now);
    std::unique_ptr<CmePublisher> native;
    std::uint64_t utc_origin = 0;
    std::function<void(const Packets &)> native_feed;
  };

  // The fractional broker and its fund. The fund's quotes publish on `channel`'s endpoint.
  struct Broker {
    // Bind the fund market and its independent cash-settling broker gateway.
    Broker(const atlas::SharedContractBundle &shared, const atlas::InstrumentSpec &spec,
           InstrumentRules rules, FundMarket::FuturePrice price);
    std::uint32_t endpoint, channel;
    FundMarket fund;
    BrokerGateway gateway;
  };

  // `background` applies only without a scenario, which carries its own setting.
  Exchange(const atlas::SharedContractBundle &shared, const std::filesystem::path &bundle_file,
           std::uint64_t seed, bool background, std::optional<Scenario> scenario = {},
           bool gross_cap = true, const atlas::CompiledRunCapabilities *compiled = nullptr);

  // Expose selected endpoint owners; callers must use the exchange owner thread.
  std::map<std::uint32_t, Endpoint> &endpoints() { return endpoints_; }
  // Expose the independent fund/broker owner after construction admission.
  Broker &broker() { return *broker_; }
  // Resolve a selected gateway owner without creating a missing service.
  Gateway &gateway(std::uint32_t id);
  // Read the immutable admitted queue budget and effective native matching choices.
  std::size_t kernel_capacity() const { return kernel_capacity_; }
  // Read the immutable effective policies/depth used by all publication formats.
  const NativeOptions &native_options() const { return native_options_; }
  // Read the committed logical event time for format conversion; UTC never orders it.
  SimTime logical_time() const { return logical_time_; }
  // Report whether this immutable scenario enables deterministic background activity.
  bool background() const { return generator_.has_value(); }
  // Read validated array-ordered inputs without transferring mutable ownership.
  const std::vector<ScenarioEvent> &script() const { return script_; }

  // Commit definitions, trading states and opening liquidity before scripted input.
  void open(SimTime now); // definitions, then the background opening book
  // Publish an applied gateway event before issuing its per-format private fences.
  Frames committed(std::uint32_t id); // after each gateway frame: publish, then its fences
  // Apply one deterministic background step and commit resulting visible changes.
  void step(SimTime now); // one background step
  // Apply one validated array-index event without omitting invalid runtime outcomes.
  void scripted(std::uint32_t index, SimTime now); // one scenario event
  // Stop new admission and terminate working orders at one ordered boundary.
  void seal(SimTime now); // stop order admission and the market, end working orders, publish

  // Reports no client frame asked for, by endpoint. Unset: they only enter the digest.
  std::function<void(std::uint32_t endpoint, Frames)> on_reports;
  // Faults act outside this class. Unset: ignored, as in a replay.
  std::function<void(const Fault &)> on_fault;
  // Canonical native delivery is separate from LAB public-volume interpretation.
  std::function<void(std::uint32_t, const Packets &)> on_native;
  // Emit one owner-ordered auxiliary loop; replay invokes the same input boundary.
  void native_loop(std::uint32_t incremental, bool definitions, SimTime now);
  // Simulator truth as JSON lines: hidden match sources, background orders, faults. Restricted: it
  // must never reach the engine.
  void truth(std::function<void(const std::string &)> sink);
  // Read the immutable public-feed timing/conflation profile for this run.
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
  // Publish pending complete-event changes once after matching economics commit.
  void publish();
  // Set the current logical owner time for every subsequent event publication.
  void at(SimTime now); // logical time of everything published from here on
  // Reconcile broker working orders after authoritative fund liquidity or state changes.
  void settle_broker(SimTime now); // after the fund's quotes or state may have changed
  // Schedule the next background step on the same single-owner event kernel.
  void schedule_step(LiveKernel &kernel, SimTime due);

  // Retain canonical native packet digests independently for every delivery stream.
  void native_packets(std::uint32_t channel, const Packets &packets);
  std::map<std::uint32_t, atlas::wire::Hash> native_digests_;
  std::vector<atlas::contracts::NativeBinding> native_bindings_;
  std::unique_ptr<Broker> broker_; // before the endpoints, which publish its fund
  std::map<std::uint32_t, Endpoint> endpoints_;
  std::optional<BackgroundGenerator> generator_;
  std::vector<ScenarioEvent> script_;
  std::map<std::string, std::pair<std::uint32_t, OrderHandle>> scripted_; // endpoint and handle
  std::string identity_;
  SimTime logical_time_ = 0;
  bool version_two_ = false;
  std::size_t kernel_capacity_ = EventKernel::kDefaultCapacity;
  NativeOptions native_options_;
  PublicFeedProfile feeds_;
  bool sealed_ = false;
  std::function<void(const std::string &)> truth_;
};

} // namespace marketlab
