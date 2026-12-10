// Engine-embedded market-data receiver: admitted binding, owner runtimes, reactor, journal.
//
// Purpose and responsibilities
//   Run the real `atlas::market_data` receiver inside the engine host. The class admits
//   the receiver companion binding against this binary's measured identity, builds one
//   `OwnerRuntime` per selected native owner (store, reducer, recovery coordinator,
//   timers), owns the `NativeReceiverIo` reactor (its own socket thread), records every
//   receiver input and effect into the receiver's versioned ATJR journal, and exposes a
//   bounded `turn()` that the host's core thread calls. Each turn:
//     1. checks the stop latch and the reactor's ingress-loss latch BEFORE anything is
//        published, applying a latched loss as one run-wide IngressFault to every owner;
//     2. drains at most `batch` market descriptors (journal, then apply);
//     3. services the recovery lane (ALRC frames and transport outcomes in order);
//     4. applies every expired owner timer (journal, then apply).
//   Every resulting owner application is handed, in application order, to the caller's
//   sink together with its physical linkage (channel, epoch, A/B path, receive ordinal,
//   observation id, CME packet sequence and sending time), so the host can drive the
//   ticker plant, the core bridge and the export from exactly the receiver's own output.
//
// Provenance
//   The owner construction, descriptor conversion and per-turn order are the same as the
//   standalone component runner (`market_data/src/main.cpp`), which is not a library;
//   they are reproduced here rather than changed there. Any change to the receiver's
//   runner contract must be mirrored (an extraction into the receiver library is the
//   intended follow-up and belongs to the receiver owner).
//
// Ownership and threads
//   Core thread only, except the reactor thread owned by NativeReceiverIo. The receiver
//   never sees simulator state: only datagrams on the admitted A/B endpoints and ALRC
//   replies on the admitted recovery endpoint.
//
// Clocks
//   Reactor and core stamps share one local monotonic clock instance (steady_clock;
//   clock id 3, epoch 1, LOCAL_MONOTONIC), so a datagram's application delay is a valid
//   same-clock difference. A CME packet's SendingTime is the publisher's clock and is
//   carried only as a labelled source stamp, never subtracted from engine time.
#pragma once
#include <atlas/market_data/config.hpp>
#include <atlas/market_data/io.hpp>
#include <atlas/market_data/owner_runtime.hpp>
#include <atlas/market_data/trace_adapter.hpp>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace atlas::engine {

// Physical/causal linkage of one owner application, for observability export.
struct MarketLinkage {
  enum class Kind : std::uint8_t {
    datagram = 1,
    timer = 2,
    ingress_fault = 3,
    recovery_frame = 4,
    recovery_transport = 5,
    barrier = 6
  };
  Kind kind = Kind::datagram;
  std::uint32_t channel = 0;
  std::uint64_t channel_epoch = 0;
  std::uint8_t path = 0; // 1 = A, 2 = B, 0 = not a datagram
  std::uint64_t receive_ordinal = 0;
  std::string observation; // receiver observation id (hex) for datagrams
  std::optional<std::uint32_t> packet_sequence;
  std::optional<std::uint64_t> sending_time_ns; // publisher SendingTime (source clock)
  std::uint64_t receiver_input_ordinal = 0;     // receiver journal input ordinal
  std::int64_t first_byte_ns = 0, final_byte_ns = 0, applied_ns = 0; // engine monotonic
};

// One owner runtime application, in receiver application order.
struct OwnerApplication {
  ChannelId owner;
  MarketLinkage linkage;
  market_data::RuntimeOutput output;
};

// Run-level evidence counters reported at seal.
//
// `unreadable` counts every popped descriptor (datagram or recovery lane) whose pool
// handle could not be read; `unreadable_recovery` is the recovery-lane subset. Neither is
// dropped silently: an unreadable datagram is latched as an ingress loss and applied
// as an IngressFault (so it also appears in `ingress_faults`), and both are recorded as
// HANDLE_UNREADABLE reactor faults (counted exactly in `MarketFeed::io_faults`).
// `unreleased` counts core releases the pool refused outright (RELEASE_REFUSED faults);
// a release that only met contention is deferred and retried by the reactor
// (`MarketFeed::release_stats`) and, if it still cannot complete at the seal, becomes a
// SLOT_LEAKED fault and an outstanding handle. `unowned` counts readable datagrams no
// selected owner claimed.
struct MarketEvidence {
  std::uint64_t datagrams = 0, unowned = 0, unreadable = 0, recovery_frames = 0,
                transport_events = 0, timers = 0, ingress_faults = 0;
  std::uint64_t unreadable_recovery = 0, unreleased = 0;
  std::uint64_t commits = 0, invalidations = 0, recovery_requests = 0, recoveries_ok = 0,
                recoveries_failed = 0;
  std::uint64_t acknowledged_loss_generation = 0;
};

// Result of sealing the receiver.
struct MarketSeal {
  market_data::SealResult io;
  market_data::SealVerdict verdict;
  MarketEvidence evidence;
  // Reactor faults of the whole run (ingress loss, unreadable handles, transport
  // failures, the seal's own DRAIN_INCOMPLETE), taken after the reactor sealed: the exact
  // total and per-error counts, and the first market_data::kRetainedIoFaults rows in
  // recording order.
  market_data::IoFaultSummary io_faults;
  // Core release deferrals of the whole run, taken after the reactor sealed (`pending`
  // is then 0: the seal released or recorded every deferred handle).
  market_data::NativeReceiverIo::ReleaseStats releases;
};

class MarketFeed {
public:
  using Sink = std::function<void(const OwnerApplication &)>;

  // Admit `binding` (which must name this executing binary/build), build every selected
  // owner and the reactor; opens no socket. `journal` empty = no receiver journal.
  static Result<std::unique_ptr<MarketFeed>, std::string>
  create(const std::filesystem::path &binding, const market_data::ReceiverCapabilities &caps,
         const std::filesystem::path &journal);
  // The same over an already admitted companion (assemble_core admits it once for the
  // core policy and the feed). `journal` empty = no receiver journal.
  static Result<std::unique_ptr<MarketFeed>, std::string>
  create(market_data::ReceiverAdmission admitted, const std::filesystem::path &journal);
  ~MarketFeed();

  // Apply the START barrier to every owner (arming freshness deadlines), then bind the
  // sockets and start the reactor.
  Result<bool, std::string> start(const Sink &sink);
  // One bounded core turn (see file comment). Returns whether any input was applied.
  bool turn(std::uint32_t batch, const Sink &sink);
  // Apply the STOP barrier, stop the reactor, drain bounded, seal the journal.
  MarketSeal stop(const Sink &sink);

  // Selected owners in binding order.
  const std::vector<ChannelId> &owners() const noexcept { return owner_ids_; }
  // The runtime of one owner (store, reducer) for read-only consumers on the core thread.
  const market_data::OwnerRuntime *runtime(ChannelId owner) const noexcept;
  // The admitted allowlist of one owner, used as the channel scope of a withdrawal.
  std::span<const InstrumentId> scope(ChannelId owner) const noexcept;
  // Admission result (binding, resolver, readiness reasons).
  const market_data::ReceiverAdmission &admission() const noexcept { return *admission_; }
  // Run-level counters so far, including `unreadable`, `unreadable_recovery`,
  // `unreleased`, `unowned` and `recovery_frames`, for the host's status export.
  const MarketEvidence &evidence() const noexcept { return evidence_; }
  // Reactor faults recorded so far: exact total and per-error counts, and only the first
  // `rows` rows copied (NativeReceiverIo::fault_summary; reading does not clear them).
  // All zero and empty before the reactor exists.
  market_data::IoFaultSummary io_faults(std::size_t rows) const;
  // Core release deferral counters so far (NativeReceiverIo::release_stats); zero before
  // the reactor exists.
  market_data::NativeReceiverIo::ReleaseStats release_stats() const;
  // Whether any datagram has been applied by an owner.
  bool received() const noexcept { return evidence_.datagrams > 0; }
  // Reactor-bound sockets (evidence).
  std::size_t bound_sockets() const noexcept;

private:
  MarketFeed() = default;
  struct Owner;
  // Build one selected owner's store, reducer, recovery coordinator and runtime.
  static Result<std::unique_ptr<Owner>, std::string>
  build_owner(const market_data::ReceiverAdmission &admission, ChannelId incremental);
  // Journal one owner output, count it and perform the sends it asks for.
  void settle(Owner &owner, OwnerApplication &application, const Sink &sink);
  // Apply a newly advanced ingress-loss latch to every owner as one IngressFault;
  // returns whether one was applied.
  bool apply_latch(const Sink &sink);
  // Return a popped descriptor's handle, counting a release the reactor refused.
  void release_handle(const contracts::PoolHandle &handle);
  std::unique_ptr<market_data::ReceiverAdmission> admission_;
  std::vector<std::unique_ptr<Owner>> owners_;
  std::vector<ChannelId> owner_ids_;
  std::unique_ptr<market_data::NativeReceiverIo> io_;
  std::unique_ptr<market_data::ReceiverTraceAdapter> adapter_;
  market_data::JournalSink journal_;
  MarketEvidence evidence_;
  std::vector<std::uint8_t> payload_;
  bool started_ = false, stopped_ = false;
};

// Engine-monotonic clock reading (steady_clock), shared with both reactors.
std::int64_t monotonic_ns() noexcept;

} // namespace atlas::engine
