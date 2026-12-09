// Ticker plant composition and candidate-view publication into the core.
//
// Purpose and responsibilities
//   * TickerService compiles the immutable ticker universe for one receiver owner and owns
//     the real `implied::TickerPlant`. On the core thread it ingests every committed
//     receiver application of that owner (`on_receiver`, synchronous withdrawal before
//     publication), runs bounded refresh slices, installs the core's committed source-hold
//     overlay (`on_holds`) and the journaled lifecycle clock (`on_lifecycle_time`).
//   * CandidatePublisher turns the plant's current immutable snapshot into the core's
//     trusted `MarketUpdate.candidates`. For every live core parent and every allowed
//     instrument the plant supports, it builds the parent context the plant requires
//     (run, parent and decision version, named target, side, basis, remaining whole target
//     lots, frozen admission reference prices) and calls `implied::project_for_parent`.
//     The best projected action per target is published; a target whose action disappeared
//     is published as `invalidated`, so the core supersedes dependent jobs. Nothing here
//     authorizes, reserves or sizes an order: the core's acceptance gate and the ledger
//     remain the only authorities, and they revalidate against current candidate views.
//
// Generic plumbing
//   Targets come from the parents' allowed instruments and the plant's compiled universe,
//   never from a hard-coded instrument list, so a second segment's direct coverage (when the
//   ticker compiles it) flows through unchanged. Several TickerServices may be composed;
//   the publisher asks each plant that compiles a target.
//
// Admission reference prices (Pref)
//   The plant needs a frozen per-parent reference vector to compute exact friction. The
//   publisher freezes it once per parent, at the first projection after admission, from
//   the plant's own published direct rows (best row per instrument, parent side first). It
//   is engine-observed public data only, and is exported with the parent's first decision.
//
// Ownership and threads: core thread only. Bounds: one candidate per target; the parent
// table is bounded by the core's live-parent limit.
#pragma once
#include <atlas/engine/config.hpp>
#include <atlas/engine/market_feed.hpp>
#include <atlas/execution/core_state.hpp>
#include <atlas/implied/planner_projection.hpp>
#include <atlas/implied/ticker_plant.hpp>
#include <map>
#include <memory>
#include <set>
#include <span>

namespace atlas::engine {

// Identity of the run the plant is compiled for.
struct TickerRunIdentity {
  RunId run;
  BootId boot;
  ConfigEpoch config;
  ContentHash config_hash;
  ProducerId producer;
  // The receiver's catalog reference (run, config, epoch, content hash of the ORIGINAL
  // catalog): the plant checks receiver generations against it.
  CatalogRef catalog;
};

// One receiver owner of a plant: its admitted allowlist (from the receiver binding) and
// the catalog layout channel it publishes. For a native DOCUMENTED_SUBSET owner the layout
// channel is the owner's native `source` channel (101 -> 1, 102 -> 2); unset means the
// owner channel is itself the layout channel (LAB_EXTENSION). It becomes the plant's
// explicit `implied::OwnerBinding::layout_channel`; the owner epoch is deliberately not
// bound (it may advance on receiver recovery).
struct TickerOwnerScope {
  ChannelId owner;
  std::optional<ChannelId> layout_channel;
  std::vector<InstrumentId> allowlist;
};

// The catalog layout channel a receiver owner publishes, from the bundle's native
// bindings: the `source` channel of the native binding whose incremental channel is
// `owner`, or nullopt when the owner has no native binding (LAB_EXTENSION channel).
std::optional<ChannelId> native_layout_channel(const SharedContractBundle &bundle, ChannelId owner);

// The named support selection of a ticker config at the run's matcher depth.
Result<implied::SupportSelection, std::string>
support_selection(const std::string &name, const Catalog &catalog, unsigned matching_depth);

class TickerService {
public:
  // Compile the configured support selection over the owners' allowlists (each narrowed
  // to the config's instruments when given), each bound to its layout channel, against
  // the original catalog, and create one plant serving every owner.
  // `matching_depth` is the run's matcher composition depth (scenario `native_depth`).
  static Result<std::unique_ptr<TickerService>, std::string>
  create(std::shared_ptr<const Catalog> catalog, const TickerRunIdentity &identity,
         const TickerConfig &config, std::span<const TickerOwnerScope> owners,
         unsigned matching_depth);

  // Ingest one committed application of this service's owner, then refresh to completion
  // within `budget` work units per call (bounded by the plant's admitted fairness slice).
  implied::PlantEffects on_receiver(CoreSeq applied_at, const OwnerApplication &application,
                                    const market_data::BookStore &store);
  // Run refresh slices until no continuation remains (each slice is bounded by the plant).
  implied::RefreshOutcome refresh(CoreSeq applied_at, std::uint32_t max_slices);
  // Install a committed hold overlay revision.
  implied::PlantEffects on_holds(CoreSeq applied_at, const implied::HoldOverlay &overlay);
  // Advance the lifecycle (UTC) clock used by cutoff gates.
  implied::PlantEffects on_lifecycle_time(CoreSeq applied_at, std::int64_t utc_ns);

  // Receiver owners whose applications this plant ingests.
  const std::vector<ChannelId> &owners() const noexcept { return owners_; }
  bool serves(ChannelId owner) const noexcept {
    return std::find(owners_.begin(), owners_.end(), owner) != owners_.end();
  }
  unsigned matching_depth() const noexcept { return matching_depth_; }
  const std::string &selection() const noexcept { return selection_; }
  implied::TickerPlant &plant() noexcept { return *plant_; }
  const implied::TickerPlant &plant() const noexcept { return *plant_; }

private:
  TickerService() = default;
  std::vector<ChannelId> owners_;
  unsigned matching_depth_ = 1;
  std::string selection_;
  std::unique_ptr<implied::TickerPlant> plant_;
};

// One published candidate with its projection evidence (for export/projections).
struct PublishedCandidate {
  ParentId parent;
  contracts::CandidateView view;
  std::uint64_t publication_revision = 0;
  ContentHash projection_digest;
};

class CandidatePublisher {
public:
  explicit CandidatePublisher(std::uint64_t job_prefix) : job_prefix_(job_prefix) {}
  // Project every live parent through the plants and return the change against what was
  // last published, as core inputs in order: first one input withdrawing (by construction
  // key) every row that disappeared, changed or was retracted by its plant, then one input
  // installing the fresh rows. Empty when nothing changed. The oldest live parent of each
  // (target, side) is projected and the ticker's best executable row of each construction
  // is published. A named parent is projected as TARGET_INSTRUMENT; a parent over several
  // allowed instruments (basis target) as one TARGET_EXPOSURE mandate per plant.
  std::vector<execution::MarketUpdate> update(std::vector<TickerService *> plants,
                                              const execution::CoreState &state);
  // Forget targets the core already dropped (a receiver withdrawal applied through the
  // bridge), so their next fresh row is published again.
  void forget(std::span<const InstrumentId> targets);
  // Fail-closed guard over a receiver gap: an instrument the receiver withdrew by
  // instrument scope (a book or trade row it could not apply) has lost book state that
  // only a recovery installation restores, even if a later commit shows it VALID/LIVE
  // again. It gets no candidate until `release_owner` for its owner.
  void quarantine(ChannelId owner, std::span<const InstrumentId> targets);
  // A successful recovery installation of `owner` rebuilt its books from a baseline.
  void release_owner(ChannelId owner);
  // Quarantined targets with the owner that withdrew them.
  const std::map<InstrumentId, ChannelId> &quarantined() const noexcept { return quarantined_; }
  // Candidates as last published, by construction key.
  const std::map<execution::CandidateKey, PublishedCandidate> &published() const noexcept {
    return published_;
  }
  // Frozen admission reference prices of one parent, if frozen yet.
  const std::vector<AllocatedPrice> *references(const ParentId &parent) const noexcept;

private:
  // TARGET_EXPOSURE projection of one multi-instrument parent (see update()).
  void project_exposure(std::span<TickerService *const> plants, const ParentId &id,
                        const execution::ParentRow &parent, const Rational &open,
                        std::set<std::pair<InstrumentId, Side>> &owned,
                        std::map<execution::CandidateKey, PublishedCandidate> &next);
  // Freeze Pref for `parent` from the plant's current direct rows.
  void freeze(const ParentId &parent, Side side, const implied::PlantSnapshot &snapshot);
  std::uint64_t job_prefix_ = 0, job_counter_ = 0;
  std::map<ParentId, std::vector<AllocatedPrice>> references_;
  std::map<execution::CandidateKey, PublishedCandidate> published_;
  std::map<execution::CandidateKey, std::string> signatures_;
  std::map<InstrumentId, ChannelId> quarantined_;
  // Each plant's last seen publication (owned copy) for `withdrawn_actions`.
  std::map<const TickerService *, implied::PlantSnapshot> previous_;
};

// Stable signature of a candidate's decision-relevant fields (change detection).
std::string candidate_signature(const contracts::CandidateView &view);

} // namespace atlas::engine
