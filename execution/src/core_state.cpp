// Committed core root helpers: session ordering, canonical decision digest and derived
// P/U/G aggregation (core-oms spec §2.1, §6.1, §12.2). Engine/core workstream.
// The digest covers every decision-relevant table in deterministic key order plus the
// finance-supplied digest; outbox/events are included so replay compares effects too.
#include "archive_types.hpp"
#include <algorithm>
#include <atlas/execution/grants.hpp>

namespace atlas::execution {

// Lexicographic order over all SessionKey components.
bool SessionOrder::operator()(const SessionKey &a, const SessionKey &b) const noexcept {
  return std::tie(a.run, a.endpoint, a.segment, a.session, a.epoch) <
         std::tie(b.run, b.endpoint, b.segment, b.session, b.epoch);
}
// Equality of every SessionKey component.
bool same_session(const SessionKey &a, const SessionKey &b) noexcept {
  return std::tie(a.run, a.endpoint, a.segment, a.session, a.epoch) ==
         std::tie(b.run, b.endpoint, b.segment, b.session, b.epoch);
}

// A child is unresolved while it may fill, is uncertain, or lacks economic proof.
bool child_unresolved(const ChildRow &child) noexcept {
  return child.lifecycle != c::ChildLifecycle::terminal || child.unresolved != 0;
}

// The key of a view from its construction fields, including the composition chain.
CandidateKey candidate_key(const c::CandidateView &view) {
  CandidateKey key{view.target, view.side, view.kind, view.recipe ? view.recipe->value() : 0u,
                   view.composition_depth};
  key.composed.reserve(view.composed_recipes.size());
  for (const auto &recipe : view.composed_recipes)
    key.composed.push_back(recipe.value());
  return key;
}

// 64-bit FNV-1a over every key field in declaration order (the chain length first, so
// chains of different lengths never share a prefix encoding).
std::size_t CandidateKeyHash::operator()(const CandidateKey &key) const noexcept {
  std::uint64_t h = 1469598103934665603ull;
  const auto mix = [&h](std::uint64_t value, int bytes) {
    for (int i = 0; i < bytes; ++i) {
      h ^= (value >> (8 * i)) & 0xFFu;
      h *= 1099511628211ull;
    }
  };
  for (auto byte : key.target.bytes())
    mix(byte, 1);
  mix(static_cast<std::uint64_t>(key.side), 1);
  mix(static_cast<std::uint64_t>(key.kind), 1);
  mix(key.recipe, 4);
  mix(key.composition_depth, 4);
  mix(key.composed.size(), 8);
  for (auto recipe : key.composed)
    mix(recipe, 4);
  return static_cast<std::size_t>(h);
}

// Whether `view` names any instrument of the sorted, unique `instruments` as its target,
// a consumed primitive resource or a source book. Recipe and composed rows consume
// instruments other than their target.
bool view_references_any(const c::CandidateView &view, std::span<const InstrumentId> instruments) {
  const auto named = [&](const InstrumentId &id) {
    return std::binary_search(instruments.begin(), instruments.end(), id);
  };
  if (named(view.target))
    return true;
  for (const auto &use : view.consumption)
    if (named(use.key.instrument))
      return true;
  for (const auto &source : view.sources)
    if (named(source.instrument))
      return true;
  return false;
}

namespace {
// Smallest key of `target`: keys order by target first, then side, kind, recipe, depth,
// all of which value-initialize to their minimum.
CandidateKey first_key(const InstrumentId &target) {
  CandidateKey key{};
  key.target = target;
  return key;
}
} // namespace

std::vector<std::shared_ptr<const c::CandidateView>> target_views(const CoreState &state,
                                                                  const InstrumentId &target) {
  std::vector<std::shared_ptr<const c::CandidateView>> views;
  for (auto it = state.candidates.lower_bound(first_key(target));
       it != state.candidates.end() && it->first.target == target; ++it)
    views.push_back(it->second);
  return views;
}

bool has_target_view(const CoreState &state, const InstrumentId &target) {
  auto it = state.candidates.lower_bound(first_key(target));
  return it != state.candidates.end() && it->first.target == target;
}

// Drop every view that depends on an invalidated instrument (as target, consumed
// resource or source book) together with its install generation. A full scan: views are
// keyed by target, and a recipe/composed row's sources are not part of its key.
std::vector<CandidateKey> erase_dependent_views(CoreState &state,
                                                std::span<const InstrumentId> instruments) {
  std::vector<CandidateKey> erased;
  for (auto it = state.candidates.begin(); it != state.candidates.end();)
    if (view_references_any(*it->second, instruments)) {
      erased.push_back(it->first);
      state.candidate_generations.erase(it->first);
      it = state.candidates.erase(it);
    } else
      ++it;
  return erased;
}

// The public-source reason an action may not be authorized, or empty. Defense in depth
// behind view erasure and job supersession: it holds even if a stale view survived.
std::string source_refusal(const CoreState &state, const c::CandidateView &view,
                           std::uint64_t captured_generation,
                           std::optional<std::uint64_t> installed_generation) {
  const auto withdrawn_after = [&](const InstrumentId &instrument) {
    auto found = state.source_withdrawals.find(instrument);
    if (found == state.source_withdrawals.end())
      return false;
    // Invalidated after the job froze its snapshot, or after this view was installed
    // (an install in the invalidating update itself follows the invalidation, so equal
    // generations are fresh).
    return found->second > captured_generation ||
           (installed_generation && found->second > *installed_generation);
  };
  if (withdrawn_after(view.target))
    return "SOURCE_INVALIDATED";
  for (const auto &use : view.consumption)
    if (withdrawn_after(use.key.instrument))
      return "SOURCE_INVALIDATED";
  for (const auto &source : view.sources) {
    if (withdrawn_after(source.instrument))
      return "SOURCE_INVALIDATED";
    // A dirty or unavailable source book can never back an actionable child.
    if (source.validity != c::Validity::valid || source.coverage.status == c::Coverage::unavailable)
      return "SOURCE_UNAVAILABLE";
  }
  return {};
}

// U = sum over the parent's children of U_child * progress_per_native (exact).
Rational unresolved_progress(const CoreState &state, const ParentRow &parent) {
  Rational total;
  for (const auto &id : parent.children) {
    auto found = state.children.find(id);
    if (found == state.children.end() || found->second->unresolved == 0)
      continue;
    auto steps = Rational::make(found->second->unresolved);
    auto part = steps ? multiply(steps.value(), found->second->progress_per_native) : steps;
    auto sum = part ? add(total, part.value()) : part;
    if (!sum)
      throw std::overflow_error("unresolved progress");
    total = sum.value();
  }
  return total;
}

// G = remainder of the parent's single live grant, if any.
Rational unspent_grant(const CoreState &state, const ParentRow &parent) {
  if (!parent.live_grant)
    return {};
  auto found = state.grants.find(*parent.live_grant);
  if (found == state.grants.end())
    return {};
  const auto &grant = found->second->grant;
  if (grant.state != c::GrantState::available && grant.state != c::GrantState::in_planning)
    return {};
  return grant_remainder(grant);
}

// Canonical digest over all decision-relevant committed state.
ContentHash digest(const CoreState &state) {
  archive::Writer w;
  using archive::io;
  // Digest layout tag: bumped with every change of the hashed fields so digests of
  // different layouts never compare equal by accident (2 = T10b: candidate install
  // generations, source withdrawals, per-child fence coverage and terminal-report flag).
  std::uint16_t layout = kStateDigestLayout;
  io(w, layout);
  auto lifecycle = state.lifecycle;
  io(w, lifecycle);
  auto seq = state.last_core_seq;
  io(w, seq);
  auto effective = state.effective_ns;
  io(w, effective);
  auto events = state.api_event_seq;
  io(w, events);
  for (auto counter :
       {state.ids.parent, state.ids.child, state.ids.grant, state.ids.job, state.ids.wave,
        state.ids.reservation, state.ids.command, state.ids.activation, state.ids.effect})
    io(w, counter);
  auto finance = state.finance ? state.finance->digest() : ContentHash{};
  io(w, finance);
  // Rows are hashed through their field lists in key order.
  for (const auto &[id, row] : state.parents)
    archive::put(w, *row);
  for (const auto &[id, row] : state.children)
    archive::put(w, *row);
  for (const auto &[id, row] : state.waves)
    archive::put(w, *row);
  for (const auto &[id, row] : state.grants)
    archive::put(w, *row);
  for (const auto &[id, row] : state.jobs)
    archive::put(w, *row);
  for (const auto &[key, row] : state.sessions) {
    auto k = key;
    io(w, k);
    auto applied = row->applied;
    io(w, applied);
    std::uint8_t flags = static_cast<std::uint8_t>(row->ready | (row->frozen << 1) |
                                                   (row->gap << 2) | (row->resume_owed << 3));
    io(w, flags);
    auto resume_through = row->resume_through;
    io(w, resume_through);
    auto window = static_cast<std::uint64_t>(row->window.size());
    io(w, window);
  }
  for (const auto &[id, row] : state.activations)
    archive::put(w, row);
  for (const auto &[generation, fence] : state.fences) {
    archive::put(w, fence.request);
    auto fs = fence.state;
    io(w, fs);
  }
  for (const auto &[conflict, wave] : state.component_locks) {
    archive::put(w, conflict);
    archive::put(w, wave);
  }
  auto keys = static_cast<std::uint64_t>(state.idempotency.size());
  io(w, keys);
  for (const auto &[key, entry] : state.idempotency) {
    archive::put(w, key.key);
    archive::put(w, entry.semantics);
    auto status = entry.outcome.http_status;
    io(w, status);
  }
  for (const auto &[key, armed] : state.timers.entries()) {
    auto kind = key.kind;
    io(w, kind);
    auto entity = key.entity;
    io(w, entity);
    auto generation = armed.generation;
    io(w, generation);
    auto deadline = armed.deadline_ns;
    io(w, deadline);
  }
  auto outbox = static_cast<std::uint64_t>(state.outbox.size());
  io(w, outbox);
  for (const auto &effect : state.outbox) {
    auto id = effect.id;
    io(w, id);
  }
  std::uint8_t flags =
      static_cast<std::uint8_t>(state.stop_latched | (state.writer_failed << 1) |
                                (state.account_fenced << 2) | (state.new_run_barrier << 3));
  io(w, flags);
  for (const auto &reason : state.account_fence_reasons)
    archive::put(w, reason);
  auto lease = state.worker_lease;
  io(w, lease);
  auto lease_generation = state.worker_lease_generation;
  io(w, lease_generation);
  auto correction = state.correction_generation;
  io(w, correction);
  // Source invalidation and view install generations decide later gate outcomes, so
  // replay compares them (the install map also pins the set of current view keys).
  auto withdrawals = static_cast<std::uint64_t>(state.source_withdrawals.size());
  io(w, withdrawals);
  for (const auto &[instrument, generation] : state.source_withdrawals) {
    archive::put(w, instrument);
    auto value = generation;
    io(w, value);
  }
  auto installs = static_cast<std::uint64_t>(state.candidate_generations.size());
  io(w, installs);
  for (const auto &[key, generation] : state.candidate_generations) {
    archive::put(w, key);
    auto value = generation;
    io(w, value);
  }
  return sha256({reinterpret_cast<const char *>(w.out.data()), w.out.size()});
}
} // namespace atlas::execution
