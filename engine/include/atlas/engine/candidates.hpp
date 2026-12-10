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
//     (run, parent and decision version, named target or exposure basis, side, remaining
//     lots or progress, frozen admission reference prices) and calls
//     `implied::project_for_parent`. The best executable row of each construction is
//     published. A row is withdrawn by construction key (so the core supersedes jobs that
//     captured it) when it disappears, when any instrument it depends on (target, consumed
//     resource or source book) is quarantined, or when a decision-relevant field changes
//     (`decision_signature`: consumption keys, limit, quantum, conflict, actionability,
//     progress). A change of capacity, friction or source cuts only is installed in place:
//     the core's gate revalidates the newer view exactly (same resources, limit not worse,
//     enough capacity) when the plan comes back. Nothing here authorizes, reserves or sizes
//     an order: the core's acceptance gate and the ledger remain the only authorities.
//
// Generic plumbing
//   Targets come from the parents' allowed instruments and the plant's compiled universe,
//   never from a hard-coded instrument list, so a second segment's direct coverage (when the
//   ticker compiles it) flows through unchanged. Several TickerServices may be composed;
//   the publisher asks each plant that compiles a target.
//
// Admission reference prices (Pref)
//   The plant needs a frozen per-parent reference vector to compute exact friction
//   (signed lots x multiplier x (price - Pref)). Per master spec, Pref is the catalog's
//   admission reference: each instrument's `FinancialAdmission.reference` anchor value
//   (LAB:ES/MES/NES 7000, LAB:CL 70), never a live quote, so it cannot be biased by the
//   side or the timing of the first projection and every compiled instrument has one (the
//   host refuses startup otherwise). The table covers every instrument the plants compile;
//   it is frozen per parent at its first projection and exported as `parent.references`.
//
// Ownership and threads: core thread only. Bounds: one candidate per construction of
// each (target, side), projected for the oldest live parent of that (target, side); the
// parent table is bounded by the core's live-parent limit.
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

// Admission reference prices (Pref) of `instruments`: each instrument's catalog
// `FinancialAdmission.reference` anchor value (exact quote units), sorted by instrument.
// Refused when an instrument is not in the catalog, its reference names no anchor, or the
// anchor belongs to another instrument.
Result<std::vector<AllocatedPrice>, std::string>
admission_references(const CatalogData &catalog, std::span<const InstrumentId> instruments);

// Every instrument any of `plants` compiles, sorted and unique (the Pref table's scope).
std::vector<InstrumentId> compiled_instruments(std::span<TickerService *const> plants);

// Whether a parent is a basis target, projected as TARGET_EXPOSURE: several allowed
// instruments, or a single one whose own catalog exposure basis (as compiled by the first
// plant that compiles it) is not the parent's basis, e.g. a single-member substitution
// profile. A named target in its own basis is not.
bool is_basis_target(std::span<TickerService *const> plants, const contracts::ParentSpec &spec);

class CandidatePublisher {
public:
  // `references` is the run's Pref table (admission_references over every compiled
  // instrument). Without one no parent is projected (fail closed).
  explicit CandidatePublisher(std::uint64_t job_prefix,
                              std::vector<AllocatedPrice> references = {});
  // Project every live parent through the plants and publish the change (see publish()).
  // The oldest live parent of each (target, side) is projected and the ticker's best
  // executable row of each construction is offered. A named parent in its target's own
  // basis is projected as TARGET_INSTRUMENT; a parent over several allowed instruments,
  // or in a basis other than its single target's (a basis target, including a
  // single-member substitution profile), as one TARGET_EXPOSURE mandate per plant.
  std::vector<execution::MarketUpdate> update(std::vector<TickerService *> plants,
                                              const execution::CoreState &state);
  // Diff a freshly projected candidate set against the last publication and return the
  // core inputs in order: one input withdrawing (by construction key) every row that is
  // gone, blocked by a quarantined instrument, or changed in a decision-relevant field,
  // then one input installing new rows and in-place refreshes (same decision fields,
  // newer capacity/friction/source cuts). Empty when nothing changed.
  std::vector<execution::MarketUpdate>
  publish(std::map<execution::CandidateKey, PublishedCandidate> next);
  // Forget rows the core already dropped because `instruments` were withdrawn by the
  // receiver (rows whose target, consumed resource or source book is one of them), so
  // their next fresh row is published again.
  void forget(std::span<const InstrumentId> instruments);
  // Fail-closed guard over a receiver gap: an instrument the receiver withdrew by
  // instrument scope (a book or trade row it could not apply) has lost book state that
  // only a recovery installation restores, even if a later commit shows it VALID/LIVE
  // again. No row that depends on it (as target, consumed resource or source book) is
  // offered until `release_owner` for its owner.
  void quarantine(ChannelId owner, std::span<const InstrumentId> instruments);
  // A successful recovery installation of `owner` rebuilt its books from a baseline.
  void release_owner(ChannelId owner);
  // Quarantined instruments with the owner that withdrew them.
  const std::map<InstrumentId, ChannelId> &quarantined() const noexcept { return quarantined_; }
  // Whether `view` depends on a quarantined instrument (target, consumption or source).
  bool blocked(const contracts::CandidateView &view) const;
  // Candidates as last published, by construction key.
  const std::map<execution::CandidateKey, PublishedCandidate> &published() const noexcept {
    return published_;
  }
  // Frozen admission reference prices of one live parent, if frozen yet.
  const std::vector<AllocatedPrice> *references(const ParentId &parent) const noexcept;
  // Parents whose Pref was frozen since the last call, in freeze order (for export).
  std::vector<ParentId> take_frozen();

private:
  // TARGET_EXPOSURE projection of one basis-target parent (see update()).
  void project_exposure(std::span<TickerService *const> plants, const ParentId &id,
                        const execution::ParentRow &parent, const Rational &open,
                        std::set<std::pair<InstrumentId, Side>> &owned,
                        std::map<execution::CandidateKey, PublishedCandidate> &next);
  // Freeze the run's Pref table for `parent` once (no-op without a table).
  void freeze(const ParentId &parent);
  // Last published decision-relevant and full signatures of one row.
  struct Signatures {
    std::string decision, full;
  };
  std::uint64_t job_prefix_ = 0, job_counter_ = 0;
  std::shared_ptr<const std::vector<AllocatedPrice>> table_;
  std::map<ParentId, std::shared_ptr<const std::vector<AllocatedPrice>>> references_;
  std::vector<ParentId> frozen_;
  std::map<execution::CandidateKey, PublishedCandidate> published_;
  std::map<execution::CandidateKey, Signatures> signatures_;
  std::map<InstrumentId, ChannelId> quarantined_;
};

// Every published field of a candidate, including capacity, friction and source book
// versions/cuts (detects in-place refreshes).
std::string candidate_signature(const contracts::CandidateView &view);
// The fields whose change invalidates a plan made over the old view: identity (target,
// side, kind, recipe, depth), limit, quantum, conflict, actionability, opacity, delivered
// progress, consumed resource keys with lots per bundle, and source book instruments and
// lineages. Mirrors what the core gate requires to be unchanged.
std::string decision_signature(const contracts::CandidateView &view);

} // namespace atlas::engine
