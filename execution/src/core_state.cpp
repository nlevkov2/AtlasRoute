// Committed core root helpers: session ordering, canonical decision digest and derived
// P/U/G aggregation (core-oms spec §2.1, §6.1, §12.2). Engine/core workstream.
// The digest covers every decision-relevant table in deterministic key order plus the
// finance-supplied digest, the current candidate views by content and the committed
// outbox by full effect content, so replay compares pending effects too. The bounded
// public event queue is a projection output and is covered only through its sequence
// counter (api_event_seq), not by content.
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

// Canonical digest over all decision-relevant committed state. Every table is hashed
// with a count prefix so adjacent tables can never alias one another's encodings, and
// every value through its full canonical archive encoding (layout 4: candidate views,
// per-session applied report hashes, full outbox effects and full idempotent outcomes).
ContentHash digest(const CoreState &state) {
  archive::Writer w;
  using archive::io;
  // Writes one value through its canonical archive encoding (takes a copy: io is
  // symmetric and needs a mutable reference).
  const auto put = [&w](auto value) { io(w, value); };
  const auto count = [&put](std::size_t n) { put(static_cast<std::uint64_t>(n)); };
  // Digest layout tag, bumped with every change of the hashed fields so digests of
  // different layouts never compare equal by accident. 2 = T10b (install generations,
  // source withdrawals, per-child fences); 3 = T10c (count prefixes on every table,
  // market generation, public cuts, fragments, quarantine, fence generation,
  // instructions, safety keys, timer counter, restart/drain state, session recovery
  // fields and blocked-wave reasons); 4 = T10d (candidate view content, session
  // applied-report hashes, full outbox effect bodies, full idempotency keys and
  // outcomes, and the id/arm ordinal of every armed timer).
  put(kStateDigestLayout);
  put(state.lifecycle);
  put(state.last_core_seq);
  put(state.effective_ns);
  put(state.api_event_seq);
  for (auto counter : {state.ids.parent, state.ids.child, state.ids.grant, state.ids.job,
                       state.ids.wave, state.ids.reservation, state.ids.command,
                       state.ids.activation, state.ids.effect, state.ids.timer})
    put(counter);
  put(state.finance ? state.finance->digest() : ContentHash{});
  // Rows are hashed through their field lists in key order.
  count(state.parents.size());
  for (const auto &[id, row] : state.parents)
    archive::put(w, *row);
  count(state.children.size());
  for (const auto &[id, row] : state.children)
    archive::put(w, *row);
  count(state.waves.size());
  for (const auto &[id, row] : state.waves)
    archive::put(w, *row);
  count(state.grants.size());
  for (const auto &[id, row] : state.grants)
    archive::put(w, *row);
  count(state.jobs.size());
  for (const auto &[id, row] : state.jobs)
    archive::put(w, *row);
  count(state.sessions.size());
  for (const auto &[key, row] : state.sessions) {
    put(key);
    put(row->incarnation);
    put(row->applied);
    put(static_cast<std::uint8_t>(row->ready | (row->frozen << 1) | (row->gap << 2) |
                                  (row->resume_owed << 3)));
    put(row->resume_through);
    // Buffered positions and the proof each may follow (frames are hashed by content).
    count(row->window.size());
    for (const auto &[seq, pending] : row->window) {
      put(seq);
      put(pending.hash);
      put(pending.previous);
    }
    put(row->window_bytes);
    put(row->gap_first);
    put(row->gap_last);
    put(row->replay_attempts);
    put(row->replay_request);
    put(row->failed_report);
    // Content hash of every applied position: a re-delivered position is a duplicate
    // only when its hash matches, otherwise a conflict that freezes the session.
    count(row->applied_hashes.size());
    for (const auto &[seq, hash] : row->applied_hashes) {
      put(seq);
      put(hash);
    }
  }
  count(state.activations.size());
  for (const auto &[id, row] : state.activations)
    archive::put(w, row);
  put(state.fence_generation);
  count(state.fences.size());
  for (const auto &[generation, fence] : state.fences) {
    archive::put(w, fence.request);
    put(fence.state);
  }
  count(state.component_locks.size());
  for (const auto &[conflict, wave] : state.component_locks) {
    archive::put(w, conflict);
    archive::put(w, wave);
  }
  count(state.idempotency.size());
  for (const auto &[key, entry] : state.idempotency) {
    // Every key component (layout 3 hashed only the client's key string, so entries of
    // different clients, operations or resources under one string could alias).
    put(key.epoch);
    archive::put(w, key.client);
    put(key.operation);
    archive::put(w, key.resource);
    archive::put(w, key.key);
    archive::put(w, entry.semantics);
    // The whole recorded outcome is what a retried key replays to its client.
    archive::put(w, entry.outcome);
    put(entry.safety);
  }
  put(state.safety_keys_used);
  count(state.instructions.size());
  for (const auto &[key, parent] : state.instructions) {
    archive::put(w, key.first);
    archive::put(w, key.second);
    archive::put(w, parent);
  }
  count(state.timers.entries().size());
  for (const auto &[key, armed] : state.timers.entries()) {
    put(key.kind);
    put(key.entity);
    put(armed.generation);
    put(armed.deadline_ns);
    // The id is what a recorded firing must match to be current, and the arm ordinal
    // orders firings that share a deadline. (The registry's generation/id/ordinal
    // counters surface in the next armed entry, so they are covered from that commit.)
    put(armed.id);
    put(armed.ordinal);
  }
  // Committed, not yet delivered effects in commit order, by full content.
  count(state.outbox.size());
  for (const auto &effect : state.outbox)
    archive::put(w, effect);
  put(static_cast<std::uint8_t>(state.stop_latched | (state.writer_failed << 1) |
                                (state.account_fenced << 2) | (state.new_run_barrier << 3)));
  count(state.account_fence_reasons.size());
  for (const auto &reason : state.account_fence_reasons)
    archive::put(w, reason);
  count(state.prior_run_unresolved.size());
  for (const auto &child : state.prior_run_unresolved)
    archive::put(w, child);
  put(state.worker_lease);
  put(state.worker_lease_generation);
  put(state.drain_deadline_ns);
  put(state.correction_generation);
  // Public market state: generation, committed cuts (reconciliation proofs) and the
  // gate's source-invalidation and view-install generations.
  put(state.market_generation);
  count(state.public_cuts.size());
  for (const auto &[key, cut] : state.public_cuts) {
    put(key.first);
    put(key.second);
    archive::put(w, cut);
  }
  count(state.source_withdrawals.size());
  for (const auto &[instrument, generation] : state.source_withdrawals) {
    archive::put(w, instrument);
    put(generation);
  }
  count(state.candidate_generations.size());
  for (const auto &[key, generation] : state.candidate_generations) {
    archive::put(w, key);
    put(generation);
  }
  // Current candidate views by content (prices, quantities, capacity, sources): the gate
  // and planning snapshots decide on them, so a view differing only in content must
  // change the digest. A null view (never installed) hashes as an absence marker.
  count(state.candidates.size());
  for (const auto &[key, view] : state.candidates) {
    archive::put(w, key);
    put(static_cast<std::uint8_t>(view != nullptr));
    if (view)
      archive::put(w, *view);
  }
  // Pending economic-group fragments (assembly state decides later postings).
  count(state.fragments.size());
  for (const auto &[execution, fragment] : state.fragments) {
    archive::put(w, execution);
    archive::put(w, fragment.child);
    put(fragment.version);
    put(fragment.whole);
    put(fragment.parts);
    put(fragment.bytes);
  }
  count(state.quarantine.size());
  for (const auto &record : state.quarantine) {
    put(record.core_seq);
    archive::put(w, record.code);
    put(record.frame_hash);
  }
  return sha256({reinterpret_cast<const char *>(w.out.data()), w.out.size()});
}
} // namespace atlas::execution
