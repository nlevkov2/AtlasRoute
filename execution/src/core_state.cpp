// Committed core root helpers: session ordering, canonical decision digest and derived
// P/U/G aggregation (core-oms spec §2.1, §6.1, §12.2). Engine/core workstream.
// The digest covers every decision-relevant table in deterministic key order plus the
// finance-supplied digest; outbox/events are included so replay compares effects too.
#include "archive_types.hpp"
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

// U = sum over the parent's children of U_child * progress_per_native (exact).
// The key of a view from its construction fields.
CandidateKey candidate_key(const c::CandidateView &view) {
  return {view.target, view.side, view.kind, view.recipe ? view.recipe->value() : 0u,
          view.composition_depth};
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

void erase_target_views(CoreState &state, const InstrumentId &target) {
  auto it = state.candidates.lower_bound(first_key(target));
  while (it != state.candidates.end() && it->first.target == target)
    it = state.candidates.erase(it);
}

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
  return sha256({reinterpret_cast<const char *>(w.out.data()), w.out.size()});
}
} // namespace atlas::execution
