// CoreTransaction staging and nonthrowing installation (core-oms spec §7.3).
// Engine/core workstream; core thread only. See transaction.hpp for the atomicity
// contract: all fallible work (row clones, id allocation, finance prepare/validate,
// effect/event/timer staging) happens before commit(); commit() moves one pointer.
#include <atlas/execution/transaction.hpp>

namespace atlas::execution {

// Throw a stable pre-commit refusal.
void require(bool condition, const char *code, const char *detail) {
  if (!condition)
    throw Refusal{code, detail};
}
// Checked rational arithmetic that refuses the transaction on overflow.
Rational radd(Rational a, Rational b) { return exact(add(a, b)); }
Rational rsub(Rational a, Rational b) { return exact(subtract(a, b)); }
Rational rmul(Rational a, Rational b) { return exact(multiply(a, b)); }
Rational rint(std::int64_t value) { return exact(Rational::make(value)); }

// Copy the committed root once; rows stay shared until cloned by a mutation.
CoreTransaction::CoreTransaction(const std::shared_ptr<const CoreState> &base,
                                 const RuntimePolicyV1 &policy, const FinancialPort &finance,
                                 const CoreInput &input, std::uint64_t admission,
                                 std::int64_t effective_ns)
    : base_(base), next_(std::make_shared<CoreState>(*base)), policy_(policy), finance_(finance),
      input_(input), admission_(admission), effective_ns_(effective_ns) {
  next_->last_core_seq = admission + 1;
  next_->effective_ns = effective_ns;
}

namespace {
// Look up a shared row in a map keyed by an opaque id.
template <class Map, class Id>
auto find_row(const Map &map, const Id &id) -> decltype(map.begin()->second.get()) {
  auto found = map.find(id);
  return found == map.end() ? nullptr : found->second.get();
}
// Return the transaction's mutable copy of a published row, cloning it on first touch.
// The clone is a fresh non-const allocation owned by `staged`; the staged root's map
// then aliases it read-only. The base root keeps its own pointer, so older snapshots
// never observe the mutation (snapshot isolation).
template <class Row, class Map, class Staged, class Id>
Row &stage_row(Map &published, Staged &staged, const Id &id) {
  if (auto mine = staged.find(id); mine != staged.end())
    return *mine->second;
  auto found = published.find(id);
  require(found != published.end(), "UNKNOWN_ROW", "row not present in staged root");
  auto fresh = std::make_shared<Row>(*found->second);
  // Record the owner before re-pointing the root so an allocation failure in emplace
  // leaves the staged root unchanged; the shared_ptr assignment itself cannot throw.
  staged.emplace(id, fresh);
  found->second = std::move(fresh);
  return *staged.find(id)->second;
}
// Insert a brand-new row (refusing identity reuse) as a transaction-owned mutable
// object aliased read-only by the staged root.
template <class Row, class Map, class Staged, class Id>
Row &insert_row(Map &published, Staged &staged, const Id &id, Row row) {
  require(id.valid() && !published.contains(id), "IDENTITY_REUSE", "row identity already exists");
  auto fresh = std::make_shared<Row>(std::move(row));
  auto owner = staged.emplace(id, fresh).first;
  try {
    published.emplace(id, std::move(fresh));
  } catch (...) {
    staged.erase(owner); // keep the owner table and the staged root consistent
    throw;
  }
  return *owner->second;
}
} // namespace

const ParentRow *CoreTransaction::find_parent(const ParentId &id) const {
  return find_row(next_->parents, id);
}
const ChildRow *CoreTransaction::find_child(const ChildId &id) const {
  return find_row(next_->children, id);
}
const WaveRow *CoreTransaction::find_wave(const WaveId &id) const {
  return find_row(next_->waves, id);
}
const GrantRow *CoreTransaction::find_grant(const GrantId &id) const {
  return find_row(next_->grants, id);
}
const JobRow *CoreTransaction::find_job(const JobId &id) const { return find_row(next_->jobs, id); }
// Session rows are keyed by the full SessionKey.
const SessionRow *CoreTransaction::find_session(const SessionKey &key) const {
  auto found = next_->sessions.find(key);
  return found == next_->sessions.end() ? nullptr : found->second.get();
}
ParentRow &CoreTransaction::parent(const ParentId &id) {
  return stage_row<ParentRow>(next_->parents, staged_parents_, id);
}
ChildRow &CoreTransaction::child(const ChildId &id) {
  return stage_row<ChildRow>(next_->children, staged_children_, id);
}
WaveRow &CoreTransaction::wave(const WaveId &id) {
  return stage_row<WaveRow>(next_->waves, staged_waves_, id);
}
GrantRow &CoreTransaction::grant(const GrantId &id) {
  return stage_row<GrantRow>(next_->grants, staged_grants_, id);
}
JobRow &CoreTransaction::job(const JobId &id) {
  return stage_row<JobRow>(next_->jobs, staged_jobs_, id);
}
// Stage the session row for a key, creating an empty one on first touch.
SessionRow &CoreTransaction::session(const SessionKey &key) {
  if (next_->sessions.contains(key))
    return stage_row<SessionRow>(next_->sessions, staged_sessions_, key);
  SessionRow row;
  row.key = key;
  auto fresh = std::make_shared<SessionRow>(std::move(row));
  auto owner = staged_sessions_.emplace(key, fresh).first;
  try {
    next_->sessions.emplace(key, std::move(fresh));
  } catch (...) {
    staged_sessions_.erase(owner);
    throw;
  }
  return *owner->second;
}
ParentRow &CoreTransaction::insert(ParentRow row) {
  auto id = row.id;
  return insert_row(next_->parents, staged_parents_, id, std::move(row));
}
ChildRow &CoreTransaction::insert(ChildRow row) {
  auto id = row.id;
  return insert_row(next_->children, staged_children_, id, std::move(row));
}
WaveRow &CoreTransaction::insert(WaveRow row) {
  auto id = row.id;
  return insert_row(next_->waves, staged_waves_, id, std::move(row));
}
GrantRow &CoreTransaction::insert(GrantRow row) {
  auto id = row.grant.id;
  return insert_row(next_->grants, staged_grants_, id, std::move(row));
}
JobRow &CoreTransaction::insert(JobRow row) {
  auto id = row.id;
  return insert_row(next_->jobs, staged_jobs_, id, std::move(row));
}

namespace {
// Allocate from the per-domain counter; the domain code is folded into the prefix so
// equal counters in different domains still have distinct byte identities.
template <class Id>
Id allocate(std::uint64_t prefix, std::uint64_t domain, std::uint64_t &counter) {
  require(prefix != 0 && prefix < (std::uint64_t{1} << 56), "ID_PREFIX",
          "invalid manifest id prefix");
  auto id = Id::generated((prefix << 8) | domain, counter);
  require(bool(id) && counter != UINT64_MAX, "ID_EXHAUSTED", "identity counter exhausted");
  ++counter;
  return id.value();
}
} // namespace
ParentId CoreTransaction::new_parent() {
  return allocate<ParentId>(policy_.id_prefix, 1, next_->ids.parent);
}
ChildId CoreTransaction::new_child() {
  return allocate<ChildId>(policy_.id_prefix, 2, next_->ids.child);
}
GrantId CoreTransaction::new_grant() {
  return allocate<GrantId>(policy_.id_prefix, 3, next_->ids.grant);
}
JobId CoreTransaction::new_job() { return allocate<JobId>(policy_.id_prefix, 4, next_->ids.job); }
WaveId CoreTransaction::new_wave() {
  return allocate<WaveId>(policy_.id_prefix, 5, next_->ids.wave);
}
ReservationId CoreTransaction::new_reservation() {
  return allocate<ReservationId>(policy_.id_prefix, 6, next_->ids.reservation);
}
CommandId CoreTransaction::new_command() {
  return allocate<CommandId>(policy_.id_prefix, 7, next_->ids.command);
}
ActivationId CoreTransaction::new_activation() {
  return allocate<ActivationId>(policy_.id_prefix, 8, next_->ids.activation);
}

// Prepare finance against the staged handle. On refusal nothing in the staged root
// changes, so callers may catch the Refusal and stage an alternative outcome (for
// example returning a grant) within the same transaction.
const FinancialDelta &CoreTransaction::finance(std::vector<FinanceOperation> ops) {
  require(!ops.empty(), "FINANCE_EMPTY");
  const auto &base = next_->finance;
  require(bool(base), "FINANCE_UNBOUND", "no financial authority handle");
  FinancialTxnKey key;
  key.run = policy_.run;
  key.boot = policy_.boot;
  key.input = input_.id;
  key.commit_step = commit_seq();
  key.kind = finance_op_kind(ops.front());
  // The semantic digest binds the input id, step and prepare ordinal within the input.
  std::string material =
      input_.id.hex() + ":" + std::to_string(commit_seq()) + ":" + std::to_string(prepare_count_);
  key.semantic = sha256(material);
  FinancialContext context{policy_.config_hash, policy_.catalog_hash, policy_.profile_hash,
                           effective_ns_};
  auto prepared = finance_.prepare(base, key, base->revision(), ops, context);
  if (!prepared)
    throw Refusal{prepared.error().code, prepared.error().detail};
  auto checked = finance_.validate(prepared.value(), base);
  if (!checked)
    throw Refusal{checked.error().code, checked.error().detail};
  auto &value = prepared.value();
  require(bool(value.next) && value.base_revision == base->revision() &&
              value.next->revision() == value.new_revision &&
              value.new_revision >= value.base_revision,
          "FINANCE_REVISION", "prepared finance does not extend the staged base");
  last_delta_ = finance_.describe(value);
  finance_fenced_.insert(last_delta_.fenced_parents.begin(), last_delta_.fenced_parents.end());
  // A duplicate classification posts nothing, so it must not advance the revision;
  // otherwise replayed originals would create revision churn without economics.
  require(!last_delta_.duplicate || value.new_revision == value.base_revision,
          "FINANCE_DUPLICATE_REVISION", "duplicate financial classification advanced the revision");
  // Staging the next handle is not a commit: it becomes visible only with the root.
  if (value.new_revision != value.base_revision || value.next != base)
    finance_changed_ = true;
  next_->finance = value.next;
  ++prepare_count_;
  return last_delta_;
}

// Stage a committed effect into the retained outbox with commit sequence and ordinal.
std::uint64_t CoreTransaction::effect(EffectBody body) {
  require(next_->outbox.size() < 4096, "OUTBOX_CAPACITY", "committed outbox full");
  Effect e{next_->ids.effect++, commit_seq(), ordinal_++, std::move(body)};
  effects_.push_back(e.id);
  next_->outbox.push_back(std::move(e));
  return effects_.back();
}

// Stage a public event with the next API event sequence (bounded retention).
void CoreTransaction::event(std::string kind, std::optional<ParentId> parent,
                            std::optional<ChildId> child, std::string detail) {
  PublicEvent e{++next_->api_event_seq, commit_seq(), std::move(kind), parent, child,
                std::move(detail)};
  next_->events.push_back(std::move(e));
  while (next_->events.size() > policy_.public_events)
    next_->events.pop_front();
}

// Arm a staged timer; overflow refuses the transaction rather than drop a deadline.
void CoreTransaction::arm(TimerKind kind, const std::array<std::uint8_t, 16> &entity,
                          std::int64_t deadline_ns) {
  auto id =
      next_->timers.arm({kind, entity}, deadline_ns, (policy_.id_prefix << 8) | 9, policy_.timers);
  require(bool(id), "TIMER_CAPACITY", "timer registry exhausted");
}
// Cancel a staged timer generation.
void CoreTransaction::disarm(TimerKind kind, const std::array<std::uint8_t, 16> &entity) {
  next_->timers.cancel({kind, entity});
}

// Install the staged root: a pointer move plus release of the mutable row owners, so it
// cannot fail. Afterwards nothing can reach a published row through a non-const path.
std::shared_ptr<const CoreState> CoreTransaction::commit() noexcept {
  staged_parents_.clear();
  staged_children_.clear();
  staged_waves_.clear();
  staged_grants_.clear();
  staged_jobs_.clear();
  staged_sessions_.clear();
  return std::move(next_);
}
} // namespace atlas::execution
