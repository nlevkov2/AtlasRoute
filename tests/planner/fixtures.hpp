// Shared fixtures for the planner suites: hand-built PlanningJobs over the LAB S&P 500
// denomination family (ES/MES/NES delivering 100/10/1 atoms of LAB:SP500:NANO, catalog
// basis 201, substitution profile LAB:SP500_DENOMINATIONS) plus small helpers.
//
// Purpose: give every planner test the same explicit, independently readable inputs.
// Frictions are the spec §8.6 invented per-contract values unless a test overrides them;
// they are arithmetic fixtures, not fee estimates. Each candidate consumes one primitive
// resource at its own price level unless a test adds shared keys. No core runtime,
// finance double or gateway is involved: these are pure planner calculations.
#pragma once
#include <atlas/contracts/common.hpp>
#include <atlas/planner/denomination_planner.hpp>
#include <ostream>
#include <stdexcept>

namespace atlas {
// Print exact rationals in Boost.Test diagnostics (found by argument-dependent lookup).
inline std::ostream &operator<<(std::ostream &out, const Rational &value) {
  return out << value.numerator() << '/' << value.denominator();
}
// Print registry identities (currency, basis, fee policy) in Boost.Test diagnostics.
template <class Tag> std::ostream &operator<<(std::ostream &out, const RegistryId<Tag> &value) {
  return out << value.value();
}
} // namespace atlas

namespace atlas::planner::test {
namespace c = atlas::contracts;

// Unwrap a Result in fixtures (throws so the test reports the construction failure).
template <class R> auto must(R &&result) {
  if (!result)
    throw std::runtime_error("fixture construction failed");
  return std::move(result.value());
}
// Exact rational literal.
inline Rational q(std::int64_t numerator, std::int64_t denominator = 1) {
  return must(Rational::make(numerator, denominator));
}
// Typed opaque id from a small prefix/counter pair.
template <class T> T make_id(std::uint64_t prefix, std::uint64_t counter) {
  return must(T::generated(prefix, counter));
}
// Money coefficient (fixed 10^-8 scale) of a whole number of US cents.
inline std::int64_t cents(std::int64_t value) { return value * 1'000'000; }

inline const BasisId kNano{201};
inline const CurrencyId kUsd{1};
inline const FactorId kNanoFactor{201};

// One denomination's static description for a fixture job.
struct Leg {
  InstrumentId instrument;
  std::int64_t progress_per_bundle{}; // nano atoms per bundle
  std::int64_t friction_cents{};      // per-bundle price friction (spec invented value)
  std::int64_t capacity{};            // advertised lots at the resource and maximum_bundles
  std::int64_t limit{700000};         // OrderLimit coefficient (price scale 2)
  std::int64_t quantum{1};            // native contracts per bundle
  FeePolicyId fee_policy{9};
};

inline const InstrumentId kEs = make_id<InstrumentId>(0x1b, 1);
inline const InstrumentId kMes = make_id<InstrumentId>(0x1c, 1);
inline const InstrumentId kNes = make_id<InstrumentId>(0x1d, 1);

// The spec's three denominations with $2.60/$0.30/$0.05 per-contract friction.
inline std::vector<Leg> spec_legs(std::int64_t capacity = 1000) {
  return {{kEs, 100, 260, capacity}, {kMes, 10, 30, capacity}, {kNes, 1, 5, capacity}};
}

// Resource key of a leg's single price level (lineage epoch 1, known source domain 1).
inline c::PrimitiveResourceKey key_of(const Leg &leg) {
  return {leg.instrument, 1, Side::buy, {leg.limit, leg.instrument}, 1};
}

// Buy candidate for one leg in the nano basis.
inline c::CandidateView candidate(const Leg &leg) {
  c::CandidateView v;
  v.target = leg.instrument;
  v.side = Side::buy;
  v.limit = {leg.limit, leg.instrument};
  v.displayed = {leg.limit, leg.instrument};
  v.target_quantum = must(ContractQty::make(leg.quantum));
  v.maximum_bundles = must(BundleCount::make(leg.capacity));
  v.delivered_exposure = {{q(leg.progress_per_bundle), kNano}};
  v.delivered_progress = {q(leg.progress_per_bundle), kNano};
  v.fee_policy = leg.fee_policy;
  v.friction_policy = "SPEC_8_6_INVENTED_FIXTURE";
  v.predicted_friction = {cents(leg.friction_cents), kUsd};
  v.consumption = {{key_of(leg), must(ContractQty::make(leg.quantum))}};
  v.conflict = make_id<c::ConflictId>(0x66, leg.instrument.bytes()[0]);
  v.kind = c::OpportunityKind::direct;
  v.actionability = c::Actionability::lab_native;
  return v;
}

// Planning job: one grant of `grant` nano atoms over the given legs, each leg's resource
// advertised at its capacity (in lots = capacity x quantum).
inline c::PlanningJob job_for(const std::vector<Leg> &legs, std::int64_t grant,
                              std::uint64_t budget = 10000) {
  c::PlanningJob job;
  job.id = make_id<JobId>(0x77, 1);
  job.parent = make_id<ParentId>(0x78, 1);
  job.parent_version = 3;
  job.grant.id = make_id<GrantId>(0x79, 1);
  job.grant.parent = job.parent;
  job.grant.config_version = 2;
  job.grant.state = c::GrantState::in_planning;
  job.grant.amount = {q(grant), kNano};
  job.grant.consumed = {q(0), kNano};
  job.grant.returned = {q(0), kNano};
  job.budget.nodes = budget;
  for (const auto &leg : legs) {
    job.actions.push_back(candidate(leg));
    job.resources.push_back({key_of(leg), {}, must(ContractQty::make(leg.capacity * leg.quantum))});
  }
  return job;
}

// Fee policy charging `per_contract_cents` per contract with an optional per-child minimum.
inline FeePolicy fee_policy(std::uint32_t id, std::int64_t per_contract_cents,
                            std::int64_t minimum_cents = 0) {
  FeePolicy fee;
  fee.id = FeePolicyId{id};
  fee.currency = kUsd;
  fee.minimum = q(minimum_cents, 100);
  fee.per_unit = q(per_contract_cents, 100);
  fee.minimum_notional = q(0);
  fee.posting_scale = 2;
  fee.rounding = Rounding::nearest_ties_even;
  fee.cumulative = true;
  return fee;
}

// Planner configuration binding every given instrument to fee policy `fee` (default: the
// zero-fee policy 9, so the spec frictions are the whole comparable cost).
inline DenominationPlannerConfig config_for(const std::vector<InstrumentId> &instruments,
                                            const FeePolicy &fee = fee_policy(9, 0)) {
  DenominationPlannerConfig config;
  for (const auto &instrument : instruments)
    config.instruments.push_back({instrument, fee, q(1), 700100, std::nullopt});
  ExposureBasis nano;
  nano.id = kNano;
  nano.label = "LAB:SP500:NANO";
  nano.factors = {kNanoFactor};
  nano.direction = {q(1)};
  nano.progress_functional = {q(1)};
  config.bases.push_back(nano);
  return config;
}

// Bundle count selected for a job ordinal, or zero when the ordinal is not selected.
inline std::int64_t bundles_of(const c::PlanningResult &result, std::uint32_t ordinal) {
  for (const auto &s : result.selected)
    if (s.action_ordinal == ordinal)
      return s.bundles.value();
  return 0;
}
} // namespace atlas::planner::test
