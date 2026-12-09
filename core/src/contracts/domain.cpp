// Boundary validation for owned operational records. These checks establish that
// fixtures can express complete events, conservative reservations and honest evidence;
// they deliberately perform no book mutation, matching, scheduling or ledger posting.
#include <algorithm>
#include <atlas/contracts/observability.hpp>
#include <map>
#include <set>
namespace atlas::contracts {
// Construct a stable owned code/path/detail failure without publishing a partial record.
Check invalid(std::string code, std::string path, std::string detail) {
  return Check::failure({std::move(code), std::move(path), std::move(detail)});
}
// Subtract only compatible monotonic/logical stamps, checking widened signed overflow.
Interval local_interval(const ClockStamp &a, const ClockStamp &b) {
  if (!a.host.valid() || !a.boot.valid() || !a.clock_id || !a.epoch.value() || a.host != b.host ||
      a.boot != b.boot || a.clock_id != b.clock_id || a.epoch != b.epoch || a.domain != b.domain ||
      (a.domain != ClockDomain::local_monotonic && a.domain != ClockDomain::virtual_logical))
    return {{}, {}, MeasurementKind::inferred, "UNAVAILABLE", "INCOMPATIBLE_CLOCK"};
  // Widen subtraction before narrowing: INT64_MIN cannot be negated in i64.
  const __int128 delta = static_cast<__int128>(b.value_ns) - a.value_ns;
  if (delta < INT64_MIN || delta > INT64_MAX)
    return {{}, {}, MeasurementKind::inferred, "UNAVAILABLE", "OVERFLOW"};
  if (delta < 0)
    return {{}, {}, MeasurementKind::inferred, "INVALID", "NONMONOTONIC_CLOCK"};
  return {DurationNs(static_cast<std::int64_t>(delta)), 0,
          a.domain == ClockDomain::virtual_logical ? MeasurementKind::virtual_simulated
                                                   : MeasurementKind::observed_local,
          "EXACT", ""};
}
// Apply recorded mappings and summed error bounds while retaining negative apparent delays.
Interval mapped_interval(const ClockStamp &a, const ClockStamp &b, const ClockMapping &ma,
                         const ClockMapping &mb) {
  const auto applies = [](const ClockStamp &s, const ClockMapping &m) {
    return s.domain == ClockDomain::local_monotonic && s.host == m.monotonic.host &&
           s.boot == m.monotonic.boot && s.clock_id == m.monotonic.clock_id &&
           s.epoch == m.monotonic.epoch && m.realtime.domain == ClockDomain::utc_realtime &&
           m.version && m.id.valid() && s.mapping && *s.mapping == m.id &&
           m.valid_from <= s.value_ns && s.value_ns <= m.valid_until;
  };
  if (!applies(a, ma) || !applies(b, mb) || ma.timescale != mb.timescale ||
      ma.leap_smear != mb.leap_smear)
    return {{}, {}, MeasurementKind::observed_cross_clock, "UNAVAILABLE", "MAPPING_REQUIRED"};
  const __int128 start =
      static_cast<__int128>(ma.realtime.value_ns) + a.value_ns - ma.monotonic.value_ns;
  const __int128 finish =
      static_cast<__int128>(mb.realtime.value_ns) + b.value_ns - mb.monotonic.value_ns;
  const __int128 delta = finish - start;
  const unsigned __int128 uncertainty = static_cast<unsigned __int128>(ma.offset_error_ns) +
                                        ma.drift_error_ns + mb.offset_error_ns + mb.drift_error_ns;
  if (delta < INT64_MIN || delta > INT64_MAX || uncertainty > UINT64_MAX)
    return {{}, {}, MeasurementKind::observed_cross_clock, "UNAVAILABLE", "OVERFLOW"};
  return {DurationNs(static_cast<std::int64_t>(delta)), static_cast<std::uint64_t>(uncertainty),
          MeasurementKind::observed_cross_clock, "MAPPED",
          delta < 0 ? "NEGATIVE_APPARENT_DIFFERENCE" : ""};
}
// Test a committed full-event cut against one same-epoch watermark, including message ordinal.
bool covers(const ChannelCut &a, const ChannelCut &b) noexcept {
  if (!a.channel.value() || !a.epoch.value() || !a.packet.value() || !a.event_ordinal ||
      !b.packet.value() || !b.event_ordinal || a.channel != b.channel || a.epoch != b.epoch)
    return false;
  return std::pair(a.packet.value(), a.message_ordinal) >=
             std::pair(b.packet.value(), b.message_ordinal) &&
         a.event_ordinal >= b.event_ordinal;
}
// Enforce operation-specific presence, rank bounds, native quantity and contextual price units.
Check validate(const BookDelta &v, bool zero) {
  if (!v.instrument.valid() || !v.sequence.value() || !v.definition_version ||
      (v.domain != BookDomain::explicit_book && v.domain != BookDomain::disseminated_implied) ||
      (v.side != Side::buy && v.side != Side::sell))
    return invalid("DOMAIN", "/book_delta", "identity, domain, side or version");
  const auto action = static_cast<unsigned>(v.action);
  if (action < 1 || action > 7)
    return invalid("DOMAIN", "/book_delta/action", "unknown operation");
  const bool rank = action <= 4, price = action == 1 || action == 2 || action == 6 || action == 7,
             qty = action == 1 || action == 2 || action == 6;
  if (v.rank.has_value() != rank || v.price.has_value() != price || v.quantity.has_value() != qty)
    return invalid("OPERATION_FIELDS", "/book_delta", "unused fields must be absent");
  if (v.rank && (*v.rank == 0 || *v.rank > 10))
    return invalid("RANK", "/book_delta/rank", "one-based rank outside retained envelope");
  if (v.price && v.price->unit != v.instrument)
    return invalid("UNIT_MISMATCH", "/book_delta/price", "price belongs to another instrument");
  if (v.quantity && (*v.quantity < 0 || (!zero && *v.quantity == 0)))
    return invalid("QUANTITY", "/book_delta/quantity", "source does not permit this value");
  return true;
}
// Validate an entire bounded event and final authoritative boundary before any future publication.
Check validate(const CompleteMarketEvent &v, const AdmittedBounds &bounds) {
  if (!v.run.valid() || !v.config.value() || !v.channel.value() || !v.epoch.value() || !v.ordinal ||
      v.validity != Validity::valid || v.catalog.run != v.run || v.catalog.config != v.config ||
      !v.catalog.catalog.value())
    return invalid("EVENT_IDENTITY", "/event", "invalid run/config/catalog/channel cut");
  if (v.ordered_records.empty() || v.ordered_records.size() > bounds.records_per_event ||
      v.encoded_bytes > bounds.event_bytes || v.instrument_cuts.size() > bounds.instruments ||
      v.observations.empty())
    return invalid("EVENT_BOUND", "/event", "incomplete or oversized event");
  const auto packet_ok = [&](const MessageKey &k) {
    return k.packet.run == v.run && k.packet.channel == v.channel && k.packet.reset == v.epoch &&
           k.packet.sequence.value() > 0;
  };
  if (!packet_ok(v.first) || !packet_ok(v.last) ||
      std::pair(v.first.packet.sequence.value(), v.first.ordinal) >
          std::pair(v.last.packet.sequence.value(), v.last.ordinal))
    return invalid("EVENT_CUT", "/event", "message keys outside event scope");
  const auto *end = std::get_if<EventEnd>(&v.ordered_records.back());
  if (!end || !end->authoritative || end->epoch != v.epoch || end->event_ordinal != v.ordinal ||
      end->first.packet.sequence != v.first.packet.sequence ||
      end->first.ordinal != v.first.ordinal ||
      end->last.packet.sequence != v.last.packet.sequence || end->last.ordinal != v.last.ordinal)
    return invalid("EVENT_END", "/event", "authoritative final boundary required");
  std::map<InstrumentId, std::uint64_t> sequences;
  std::map<std::tuple<InstrumentId, BookDomain, Side>, std::vector<std::pair<std::uint16_t, Price>>>
      ranks;
  for (std::size_t i = 0; i < v.ordered_records.size(); ++i) {
    const auto &r = v.ordered_records[i];
    if (std::holds_alternative<UnknownMaterial>(r) ||
        (i + 1 < v.ordered_records.size() && std::holds_alternative<EventEnd>(r)))
      return invalid("MATERIAL_EVENT", "/event/records", "unknown material or premature end");
    if (const auto *d = std::get_if<BookDelta>(&r)) {
      auto check = validate(*d);
      if (!check)
        return check;
      auto &prior = sequences[d->instrument];
      if (prior && d->sequence.value() < prior)
        return invalid("INSTRUMENT_SEQUENCE", "/event/records", "sequence regressed");
      prior = d->sequence.value();
      if (d->rank && d->price)
        ranks[{d->instrument, d->domain, d->side}].push_back({*d->rank, *d->price});
    }
    if (const auto *t = std::get_if<Trade>(&r)) {
      if (!t->instrument.valid() || !t->sequence.value() || t->native_quantity <= 0 ||
          t->price.unit != t->instrument)
        return invalid("TRADE", "/event/records", "invalid native trade");
      auto &prior = sequences[t->instrument];
      if (prior && t->sequence.value() < prior)
        return invalid("INSTRUMENT_SEQUENCE", "/event/records", "sequence regressed");
      prior = t->sequence.value();
    }
  }
  // This checks ordered rank fixtures without inventing a mutable pre-event book.
  // Crossed opposite sides remain observable; only within-side ordering is checked.
  for (const auto &[key, levels] : ranks)
    for (std::size_t i = 1; i < levels.size(); ++i)
      if (levels[i - 1].first < levels[i].first) {
        const bool buy = std::get<2>(key) == Side::buy;
        if ((buy && levels[i - 1].second.coefficient <= levels[i].second.coefficient) ||
            (!buy && levels[i - 1].second.coefficient >= levels[i].second.coefficient))
          return invalid("PRICE_ORDER", "/event/records", "nonmonotonic side prices");
      }
  std::set<InstrumentId> seen;
  for (const auto &c : v.instrument_cuts)
    if (!seen.insert(c.instrument).second || !sequences.contains(c.instrument) ||
        sequences[c.instrument] != c.sequence.value())
      return invalid("INSTRUMENT_CUT", "/event/instrument_cuts",
                     "cut does not describe final sequence");
  if (seen.size() != sequences.size())
    return invalid("INSTRUMENT_CUT", "/event/instrument_cuts", "missing final instrument sequence");
  return true;
}
Result<std::vector<ResourceConsumption>, ValidationError>
normalize_resources(std::vector<ResourceConsumption> input) {
  if (input.size() > 64)
    return Result<std::vector<ResourceConsumption>, ValidationError>::failure(
        {"RESOURCE_BOUND", "/consumption", "maximum 64 rows"});
  std::sort(input.begin(), input.end(), [](const auto &a, const auto &b) { return a.key < b.key; });
  std::vector<ResourceConsumption> out;
  for (const auto &row : input) {
    if (native_steps(row.lots_per_bundle) <= 0)
      return Result<std::vector<ResourceConsumption>, ValidationError>::failure(
          {"RESOURCE_QUANTITY", "/consumption", "positive native steps required"});
    if (!out.empty() && out.back().key == row.key) {
      if (out.back().lots_per_bundle.index() != row.lots_per_bundle.index())
        return Result<std::vector<ResourceConsumption>, ValidationError>::failure(
            {"UNIT_MISMATCH", "/consumption", "same resource has different native domains"});
      auto sum =
          checked_add(native_steps(out.back().lots_per_bundle), native_steps(row.lots_per_bundle));
      if (!sum)
        return Result<std::vector<ResourceConsumption>, ValidationError>::failure(
            {"OVERFLOW", "/consumption", "source multiplicity exceeds i64"});
      std::visit(
          [&](const auto &q) {
            using T = std::decay_t<decltype(q)>;
            out.back().lots_per_bundle = T::make(sum.value()).value();
          },
          row.lots_per_bundle);
    } else
      out.push_back(row);
  }
  return out;
}
// Reject illegal quanta, stale sources, invalid provenance bounds and additive opaque-origin modes.
Check validate(const CandidateView &v, const AdmittedBounds &b) {
  if (!v.target.valid() || native_steps(v.target_quantum) == 0 || v.displayed.unit != v.target ||
      v.limit.unit != v.target || !v.conflict.valid() || !v.policy_version ||
      v.composition_depth > b.local_depth || v.consumption.size() > b.resources ||
      v.sources.empty())
    return invalid("CANDIDATE", "/candidate", "identity, legal bundle or bounds");
  if (v.recipe.has_value() != v.recipe_version.has_value() ||
      (v.recipe && (!v.recipe->value() || !*v.recipe_version)) ||
      (v.kind == OpportunityKind::local_derived && !v.recipe) ||
      static_cast<unsigned>(v.kind) < 1 || static_cast<unsigned>(v.kind) > 3 ||
      static_cast<unsigned>(v.actionability) < 1 || static_cast<unsigned>(v.actionability) > 3)
    return invalid("CANDIDATE_RECIPE", "/candidate",
                   "derived recipes require explicit registered identity/version; direct/opaque "
                   "absence is optional");
  // The composition chain is construction identity. Rows of composition depth <= 1
  // carry none; a composed row (depth >= 2, necessarily local) names exactly one
  // registered recipe per level with the outer recipe first, so two compositions that
  // share an outer recipe never collide.
  const bool chain_ok =
      v.composition_depth <= 1
          ? v.composed_recipes.empty()
          : v.kind == OpportunityKind::local_derived && v.recipe &&
                v.composed_recipes.size() == v.composition_depth &&
                v.composed_recipes.front() == *v.recipe &&
                std::none_of(v.composed_recipes.begin(), v.composed_recipes.end(),
                             [](const RecipeId &recipe) { return !recipe.value(); });
  if (!chain_ok)
    return invalid("CANDIDATE_COMPOSITION", "/candidate/composed_recipes",
                   "depth <= 1 rows carry no chain; composed rows list one registered recipe "
                   "per level, outer first");
  if (v.opaque_origins &&
      (v.kind != OpportunityKind::disseminated_implied || !v.consumption.empty()))
    return invalid("OPAQUE_MODE", "/candidate", "opaque liquidity is a conflict alternative");
  std::set<InstrumentId> instruments;
  for (const auto &c : v.consumption) {
    if (native_steps(c.lots_per_bundle) == 0 || !c.key.instrument.valid() || !c.key.lineage_epoch ||
        c.key.known_source_domain == 0 || c.key.price.unit != c.key.instrument)
      return invalid("RESOURCE", "/candidate/consumption", "invalid source consumption");
    instruments.insert(c.key.instrument);
  }
  if (instruments.size() > b.primitive_sources)
    return invalid("SOURCE_BOUND", "/candidate/consumption", "too many distinct instruments");
  for (const auto &view : v.sources)
    if (!view.instrument.valid() || !view.catalog.value() || !view.lineage_epoch || !view.version ||
        !covers(view.cut, view.cut) || view.known_depth > b.mbp_levels ||
        view.validity != Validity::valid || view.coverage.status == Coverage::unavailable)
      return invalid("STALE_INPUT", "/candidate/sources", "dirty source cannot be actionable");
  return true;
}
// Check exact parent conservation and preserve private uncertainty/public holds in lifecycle
// states.
Check validate(const ParentProjection &p) {
  auto used = add_values(p.confirmed, p.maximum_still_fillable);
  if (!used)
    return invalid("PROGRESS", "/parent", "progress unit/overflow");
  auto total = add_values(used.value(), p.unspent_grants);
  if (!total || total.value().unit != p.admitted.unit || total.value().amount > p.admitted.amount ||
      p.confirmed.amount < Rational{} || p.maximum_still_fillable.amount < Rational{} ||
      p.unspent_grants.amount < Rational{})
    return invalid("PARENT_CONSERVATION", "/parent",
                   "confirmed + unresolved + grants exceeds admission");
  bool private_resolved = true,
       public_resolved = p.reconciliation == WaveReconciliation::reconciled;
  for (const auto &c : p.children) {
    if (c.filled < 0 || c.original < 0 || c.filled > c.original || c.leaves < 0 ||
        c.leaves > c.original - c.filled || c.maximum_still_fillable < 0 ||
        c.maximum_still_fillable > c.original - c.filled)
      return invalid("CHILD_QUANTITY", "/parent/children", "inconsistent native quantities");
    if (c.certainty == ExecutionCertainty::unknown &&
        c.maximum_still_fillable < c.original - c.filled)
      return invalid("UNKNOWN_RESERVE", "/parent/children",
                     "unknown fillable quantity must remain reserved");
    private_resolved = private_resolved && c.lifecycle == ChildLifecycle::terminal &&
                       c.certainty != ExecutionCertainty::unknown;
    public_resolved = public_resolved && c.reconciliation == WaveReconciliation::reconciled;
  }
  if (p.lifecycle == ParentLifecycle::paused && (!private_resolved || !public_resolved))
    return invalid("PAUSE_UNRESOLVED", "/parent/lifecycle",
                   "PAUSED requires terminal children and reconciled holds");
  if (p.lifecycle == ParentLifecycle::terminal && (!private_resolved || !p.outcome))
    return invalid("TERMINAL_UNRESOLVED", "/parent/lifecycle",
                   "terminal outcome requires private certainty");
  return true;
}
// Check mandate identity, named progress, schedule clocks and participation limits before
// admission.
Check validate(const ParentSpec &p) {
  if (static_cast<unsigned>(p.mandate) < 1 || static_cast<unsigned>(p.mandate) > 3 ||
      static_cast<unsigned>(p.schedule.algorithm) < 1 ||
      static_cast<unsigned>(p.schedule.algorithm) > 4 || static_cast<unsigned>(p.completion) < 1 ||
      static_cast<unsigned>(p.completion) > 2 ||
      (p.direction != Side::buy && p.direction != Side::sell) || !p.exposure_basis.value() ||
      !p.schedule.calendar.value())
    return invalid("PARENT_ENUM", "/parent",
                   "unknown mandate, schedule, completion, side or registry reference");
  for (const auto &limit : {p.limits.lifetime_fees, p.limits.cash, p.limits.margin, p.limits.gross})
    if (!limit.unit.value() || limit.coefficient < 0)
      return invalid("PARENT_LIMIT", "/parent/limits",
                     "nonnegative explicitly denominated limits required");
  if (p.limits.residual_tolerance.unit != p.target.unit ||
      p.limits.residual_tolerance.amount < Rational{} || !p.limits.participation_basis.value())
    return invalid("PARENT_LIMIT", "/parent/limits",
                   "residual and participation basis must be explicit");
  if (!p.run.valid() || !p.client.valid() || p.client_instruction_id.empty() ||
      p.allowed_instruments.empty() || p.allowed_instruments.size() > 128 ||
      p.target.amount <= Rational{} || p.target.unit != p.exposure_basis ||
      p.schedule.maximum_wave.unit != p.target.unit || p.schedule.maximum_wave.amount <= Rational{})
    return invalid("PARENT_SPEC", "/parent", "mandatory target, units and instruments");
  if ((p.mandate == Mandate::close_instrument || p.mandate == Mandate::execute_listed_strategy) &&
      !p.instrument)
    return invalid("MANDATE", "/parent/instrument", "named instrument required");
  auto interval = local_interval(p.schedule.start, p.schedule.end);
  auto deadline = local_interval(p.schedule.end, p.schedule.deadline);
  if (!interval.value || !deadline.value)
    return invalid("SCHEDULE_CLOCK", "/parent/schedule", "mixed clocks or invalid interval");
  if ((p.schedule.algorithm == ScheduleAlgorithm::static_vwap ||
       p.schedule.algorithm == ScheduleAlgorithm::adaptive_vwap) &&
      (!p.schedule.benchmark || !p.schedule.volume_profile))
    return invalid("BENCHMARK", "/parent/schedule",
                   "VWAP requires benchmark and frozen volume library");
  if (p.limits.participation_cap < Rational{} ||
      p.limits.participation_cap > Rational::make(1).value())
    return invalid("PARTICIPATION", "/parent/limits", "cap outside [0,1]");
  return true;
}
// Separate exhaustive stated-universe proof from budget-limited or stale proposals.
Check validate(const PlanningResult &r) {
  const bool exhaustive = r.status == SearchStatus::optimal_in_stated_universe ||
                          r.status == SearchStatus::infeasible_in_stated_universe;
  if (exhaustive && (!r.exhaustive || r.remaining_search_work))
    return invalid("SEARCH_STATUS", "/result", "proof status requires exhaustive stated domain");
  if ((r.status == SearchStatus::feasible_budget_limit ||
       r.status == SearchStatus::optimal_in_stated_universe) &&
      !r.incumbent_validated)
    return invalid("SEARCH_STATUS", "/result",
                   "feasible status requires an exactly validated incumbent, including an "
                   "admissible zero plan");
  if (r.proxy && (!r.proxy->mode_id || r.proxy->share_steps.value() == 0))
    return invalid("PROXY_SELECTION", "/result/proxy",
                   "a selected positive proxy mode requires nonzero identity and share steps");
  if ((r.status == SearchStatus::infeasible_in_stated_universe ||
       r.status == SearchStatus::no_feasible_found_within_budget) &&
      r.incumbent_validated)
    return invalid("SEARCH_STATUS", "/result",
                   "no-feasible classifications cannot also assert an incumbent");
  return true;
}
// Validate complete posting rows and exact currency residual conservation without ledger mutation.
Check validate(const EconomicExecutionGroup &g) {
  if (!g.execution.valid() || !g.child.valid() || !g.version || g.target_quantity <= 0 ||
      g.cumulative_target_quantity < g.target_quantity || g.target_leaves < 0 ||
      g.postings.empty() || g.postings.size() > 128 || g.nonposting_views.size() > 128 ||
      g.settlements.size() > 64 || g.cumulative_fees.size() > 8)
    return invalid("ECONOMIC_GROUP", "/group", "identity, native quantities or row bounds");
  for (const auto &p : g.postings)
    if (p.position.steps == 0 || p.position.instrument != p.price.instrument ||
        !p.price.allocation_policy.value() || p.posting_role.empty())
      return invalid("POSTING_LEG", "/group/postings",
                     "missing posting role or mismatched instrument");
  for (const auto &s : g.settlements) {
    auto rounded = from_scaled(s.posted.coefficient, 8);
    if (!rounded || s.exact.unit != s.posted.unit || s.residual.unit != s.exact.unit)
      return invalid("SETTLEMENT", "/group/settlements", "currency mismatch");
    auto sum = add(rounded.value(), s.residual.amount);
    if (!sum || sum.value() != s.exact.amount)
      return invalid("SETTLEMENT", "/group/settlements", "exact != posted + signed residual");
  }
  return true;
}
// Check run-qualified sealed DAG references and acyclicity without assuming artifact arrival order.
Check validate_trace(const std::vector<TraceNode> &nodes, const std::vector<TraceEdge> &edges,
                     Completeness complete) {
  std::map<TraceId, std::size_t> index;
  std::vector<std::size_t> degree(nodes.size());
  std::vector<std::vector<std::size_t>> next(nodes.size());
  for (std::size_t i = 0; i < nodes.size(); ++i) {
    const auto &n = nodes[i];
    if (!n.id.valid() || !n.run.valid() || !n.producer.value() || !n.sequence.value() || !n.stage ||
        n.stage > 60 || n.host != n.stamp.host || n.boot != n.stamp.boot ||
        !index.emplace(n.id, i).second)
      return invalid("TRACE_NODE", "/trace/nodes", "invalid/duplicate identity or clock owner");
  }
  for (const auto &e : edges) {
    if (!index.contains(e.source) || !index.contains(e.destination)) {
      if (complete == Completeness::complete)
        return invalid("TRACE_REFERENCE", "/trace/edges", "unresolved sealed reference");
      continue;
    }
    auto a = index[e.source], b = index[e.destination];
    if (nodes[a].run != nodes[b].run)
      return invalid("TRACE_RUN", "/trace/edges", "cross-run causal link");
    next[a].push_back(b);
    ++degree[b];
  }
  std::vector<std::size_t> ready;
  for (std::size_t i = 0; i < degree.size(); ++i)
    if (!degree[i])
      ready.push_back(i);
  std::size_t visited = 0;
  while (!ready.empty()) {
    auto i = ready.back();
    ready.pop_back();
    ++visited;
    for (auto j : next[i])
      if (--degree[j] == 0)
        ready.push_back(j);
  }
  if (visited != nodes.size())
    return invalid("TRACE_CYCLE", "/trace/edges", "sealed causal graph is cyclic");
  return true;
}
// Check packet/message half-open byte ranges and refuse exact claims for unavailable plaintext.
Check validate(const ByteAssociation &a, const PacketRef &p) {
  if (a.packet.capture != p.capture || a.packet.packet_ordinal != p.ordinal ||
      p.captured_length > p.original_length || p.payload_offset > p.captured_length ||
      (a.packet.begin < a.packet.end && a.packet.begin < p.payload_offset) ||
      a.packet.begin >= a.packet.end || a.packet.end > p.captured_length ||
      a.message_span.begin >= a.message_span.end || a.message_begin < a.message_span.begin ||
      a.message_end > a.message_span.end || a.message_begin >= a.message_end ||
      a.message_end - a.message_begin != a.packet.end - a.packet.begin)
    return invalid("BYTE_RANGE", "/association", "invalid half-open packet/message range");
  if (a.encrypted && a.quality == CorrelationQuality::exact)
    return invalid("ENCRYPTED_MAPPING", "/association", "plaintext exact mapping unavailable");
  if ((a.overlap || p.captured_length < p.original_length) &&
      a.quality == CorrelationQuality::exact)
    return invalid("ASSOCIATION_QUALITY", "/association",
                   "conflict/truncation cannot claim exact association");
  return true;
}
// Keep correlation cardinality and identity evidence independent of price/time proximity.
Check validate(const Correlation &c) {
  const bool left = !c.private_events.empty(), right = !c.public_events.empty();
  if (!c.group.valid() || (!left && !right) || c.reason.empty())
    return invalid("CORRELATION", "/correlation",
                   "identity, participants and explanation required");
  if (c.quality == CorrelationQuality::unmatched) {
    if (left && right)
      return invalid("CORRELATION_CARDINALITY", "/correlation",
                     "unmatched relation cannot claim both matched populations");
    return true;
  }
  if (!left || !right || c.observable_fields.empty())
    return invalid("CORRELATION_FIELDS", "/correlation",
                   "paired relation requires both sides and observable fields");
  const auto field = [&](const char *name) {
    return std::find(c.observable_fields.begin(), c.observable_fields.end(), name) !=
           c.observable_fields.end();
  };
  if (c.quality == CorrelationQuality::exact && !(field("execution_id") || field("event_id") ||
                                                  (field("order_id") && field("transact_time"))))
    return invalid("CORRELATION_QUALITY", "/correlation",
                   "price/size/time proximity cannot establish exact identity");
  if (c.quality == CorrelationQuality::ambiguous && c.private_events.size() < 2 &&
      c.public_events.size() < 2)
    return invalid("CORRELATION_CARDINALITY", "/correlation",
                   "ambiguity requires multiple observable candidates");
  if (static_cast<unsigned>(c.quality) < 1 || static_cast<unsigned>(c.quality) > 5)
    return invalid("CORRELATION_QUALITY", "/correlation", "unknown quality");
  return true;
}
// Refuse successful/captured-complete claims when modes, seals or unresolved tails do not support
// them.
Check validate(const RunResult &r) {
  if (!r.run.valid() ||
      (r.qualification == QualificationMode::correctness_only &&
       r.packets == Completeness::complete) ||
      (r.qualification == QualificationMode::overhead_control &&
       (r.packets == Completeness::complete || r.traces == Completeness::complete)))
    return invalid("QUALIFICATION", "/result", "mode cannot claim captured completeness");
  if (r.success && (r.lifecycle != RunLifecycle::sealed || !r.unresolved_children.empty() ||
                    (r.qualification == QualificationMode::captured_qualification &&
                     (r.packets != Completeness::complete || r.traces != Completeness::complete))))
    return invalid("RESULT_INCOMPLETE", "/result",
                   "success requires sealed/drained qualified boundaries");
  for (const auto &a : r.artifacts)
    if (!a.sealed || a.first_watermark > a.last_watermark || a.privacy.empty() ||
        a.retention_policy.empty())
      return invalid("ARTIFACT_SEAL", "/result/artifacts", "immutable seal/retention required");
  return true;
}
} // namespace atlas::contracts

// Dispatch boundary helpers are separate from runtime I/O and financial reducers.
#include <atlas/contracts/dispatch.hpp>
namespace atlas::contracts {
// Check current authorization/fence equality before a future I/O owner starts a new frame.
bool may_start_child_frame(const DispatchToken &a, const DispatchToken &c, bool stopped) noexcept {
  return !stopped && a.run.valid() && a.boot.valid() && a.reservation.valid() && a.parent_version &&
         a.dispatch_fence_generation && a.run == c.run && a.boot == c.boot &&
         a.parent_version == c.parent_version && a.reservation == c.reservation &&
         a.dispatch_fence_generation == c.dispatch_fence_generation;
}
// Validate attempted/successful stream ranges independently of exchange acknowledgement.
Check validate(const TransportOutcome &o, const SendAttempt &a) {
  if (o.attempt != a.id || a.intended_begin >= a.intended_end)
    return invalid("SEND_ATTEMPT", "/transport", "attempt identity or intended stream range");
  const bool none = o.kind == TransportOutcomeKind::rejected_before_send ||
                    o.kind == TransportOutcomeKind::zero_bytes_sent;
  if (none && (o.successful_range || o.byte_cursor != a.intended_begin))
    return invalid("SEND_RANGE", "/transport", "no-byte outcome cannot claim successful bytes");
  if (o.successful_range) {
    auto [begin, end] = *o.successful_range;
    if (begin != a.intended_begin || begin >= end || end > a.intended_end || o.byte_cursor != end)
      return invalid("SEND_RANGE", "/transport", "successful write range/cursor disagree");
  }
  if (o.kind == TransportOutcomeKind::partial_possibly_sent &&
      (!o.successful_range || o.byte_cursor >= a.intended_end))
    return invalid("PARTIAL_SEND", "/transport", "partial bytes remain possibly sent");
  if (o.kind == TransportOutcomeKind::frame_submitted &&
      (!o.successful_range || o.byte_cursor != a.intended_end))
    return invalid("FRAME_SUBMIT", "/transport", "submission requires full frame range");
  return true;
}
} // namespace atlas::contracts

namespace atlas::contracts {
// Classify equivalent A/B logical payloads; equal keys with different bytes are integrity faults.
DuplicateClassification compare_observations(const CanonicalPacketKey &a,
                                             const CanonicalPacketKey &b,
                                             std::span<const std::uint8_t> aa,
                                             std::span<const std::uint8_t> bb) noexcept {
  if (a.run != b.run || a.channel != b.channel || a.reset != b.reset || a.sequence != b.sequence)
    return DuplicateClassification::different_key;
  return std::equal(aa.begin(), aa.end(), bb.begin(), bb.end())
             ? DuplicateClassification::equivalent
             : DuplicateClassification::integrity_failure;
}
} // namespace atlas::contracts
