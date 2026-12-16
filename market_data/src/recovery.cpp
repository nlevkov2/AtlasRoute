// Definition and snapshot loop staging, ALRC assembly and baseline construction.
//
// Purpose and responsibilities
//   Implement `RecoveryCoordinator`. The file follows the three jobs in order: loop
//   staging for the two auxiliary streams, the ALRC attempt lifecycle, and turning a
//   validated aggregate or an anchored loop into a `BaselineCandidate`.
//
// Role in the architecture
//   Pure core-owned reducer. It performs no transport, opens no connection and
//   installs nothing: it returns owned request bytes and owned candidates, and the
//   core owner decides when a candidate becomes state.
//
// Ownership and assumptions
//   * Every loop check is applied before a row is retained, so a failed candidate
//     leaves nothing behind that a later message could complete.
//   * `wire::ChunkAssembly` already enforces conflicting duplicates, metadata equality
//     and the byte ceiling, and verifies the whole hash on completion. This file adds
//     the attempt binding, the per-attempt identity checks and the deadline.
//   * Bound checks precede every allocation: the chunk count, the content size and the
//     aggregate byte budget are all compared before bytes are copied.
#include <algorithm>
#include <atlas/core/config.hpp>
#include <atlas/market_data/recovery.hpp>
#include <nlohmann/json.hpp>
#include <set>
#include <utility>

namespace atlas::market_data {
namespace {

// The local chunk-assembly metadata the specification pins for this aggregate:
// UTF8(mode) length-prefixed as Text<64>, then the schema hash, then the existing
// binary ChannelCut, then the native payload version u16. Including all four means two
// replies that differ in mode, schema, cut or payload version can never be assembled
// into one aggregate even when their identity and hash agree.
std::vector<std::uint8_t> assembly_metadata(contracts::NativeRecoveryMode mode,
                                            const std::string &schema_sha256,
                                            const wire::ChannelCut &cut,
                                            std::uint16_t payload_version) {
  std::vector<std::uint8_t> out;
  const auto append = [&](const void *data, std::size_t size) {
    const auto *bytes = static_cast<const std::uint8_t *>(data);
    out.insert(out.end(), bytes, bytes + size);
  };
  const std::string name = contracts::native_recovery_mode_name(mode);
  // Length-prefixed Text<64>: the length is a u16 in explicit little-endian order.
  const auto length = static_cast<std::uint16_t>(name.size());
  out.push_back(static_cast<std::uint8_t>(length & 0xff));
  out.push_back(static_cast<std::uint8_t>(length >> 8));
  append(name.data(), name.size());
  auto schema = parse_hash(schema_sha256);
  if (schema)
    append(schema.value().bytes.data(), schema.value().bytes.size());
  const auto put = [&](std::uint64_t value, std::size_t width) {
    for (std::size_t i = 0; i < width; ++i)
      out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
  };
  put(cut.channel_id, 4);
  put(cut.channel_epoch, 8);
  put(cut.packet_sequence, 8);
  put(cut.message_ordinal, 4);
  put(cut.event_ordinal, 8);
  put(payload_version, 2);
  return out;
}

// Build a fault with its narrowest known scope.
RecoveryFault fault(RecoveryError error, std::string field,
                    std::optional<contracts::AttemptId> attempt = std::nullopt,
                    std::optional<InstrumentId> instrument = std::nullopt) {
  return {error, std::move(field), attempt, instrument};
}

// Convert the shared wire cut projection into the typed contract cut.
Result<contracts::ChannelCut, RecoveryFault> typed_cut(const wire::ChannelCut &cut) {
  using Failure = Result<contracts::ChannelCut, RecoveryFault>;
  auto epoch = ChannelEpoch::make(cut.channel_epoch);
  auto packet = PacketSeq::make(cut.packet_sequence);
  if (cut.channel_id == 0 || !epoch || !packet || cut.event_ordinal == 0)
    return Failure::failure(fault(RecoveryError::cut_coverage, "/cut"));
  return contracts::ChannelCut{ChannelId(cut.channel_id), epoch.value(), packet.value(),
                               cut.message_ordinal, cut.event_ordinal};
}

// Map a normalized status name to the typed trading state.
std::optional<TradingState> trading_state_of(std::string_view name) noexcept {
  if (name == "UNKNOWN")
    return TradingState::unknown;
  if (name == "CLOSED")
    return TradingState::closed;
  if (name == "PREOPEN")
    return TradingState::preopen;
  if (name == "OPEN")
    return TradingState::open;
  if (name == "HALTED")
    return TradingState::halted;
  if (name == "EXPIRED")
    return TradingState::expired;
  return std::nullopt;
}

// Native entry types of the four snapshot book sides.
std::optional<std::pair<contracts::BookDomain, Side>> snapshot_side(char type) noexcept {
  switch (type) {
  case '0':
    return std::make_pair(contracts::BookDomain::explicit_book, Side::buy);
  case '1':
    return std::make_pair(contracts::BookDomain::explicit_book, Side::sell);
  case 'E':
    return std::make_pair(contracts::BookDomain::disseminated_implied, Side::buy);
  case 'F':
    return std::make_pair(contracts::BookDomain::disseminated_implied, Side::sell);
  default:
    // Settlement, open interest and statistics rows are not retained book depth in
    // this subset, and no other entry type may silently become a level.
    return std::nullopt;
  }
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *recovery_error_name(RecoveryError error) noexcept {
  switch (error) {
  case RecoveryError::none:
    return "NONE";
  case RecoveryError::loop_incomplete:
    return "LOOP_INCOMPLETE";
  case RecoveryError::loop_key_change:
    return "LOOP_KEY_CHANGE";
  case RecoveryError::loop_duplicate:
    return "LOOP_DUPLICATE";
  case RecoveryError::loop_order:
    return "LOOP_ORDER";
  case RecoveryError::loop_count:
    return "LOOP_COUNT";
  case RecoveryError::bound_exceeded:
    return "BOUND_EXCEEDED";
  case RecoveryError::framing:
    return "FRAMING";
  case RecoveryError::chunk_conflict:
    return "CHUNK_CONFLICT";
  case RecoveryError::hash_mismatch:
    return "HASH_MISMATCH";
  case RecoveryError::aggregate_invalid:
    return "AGGREGATE_INVALID";
  case RecoveryError::scope_mismatch:
    return "SCOPE_MISMATCH";
  case RecoveryError::cut_coverage:
    return "CUT_COVERAGE";
  case RecoveryError::unanchored:
    return "UNANCHORED";
  case RecoveryError::mode_unavailable:
    return "RECOVERY_CONTRACT_UNAVAILABLE";
  case RecoveryError::attempt_timeout:
    return "ATTEMPT_TIMEOUT";
  case RecoveryError::attempts_exhausted:
    return "ATTEMPTS_EXHAUSTED";
  case RecoveryError::stale_reply:
    return "STALE_REPLY";
  case RecoveryError::counter_exhausted:
    return "COUNTER_EXHAUSTED";
  case RecoveryError::definition_conflict:
    return "DEFINITION_CONFLICT";
  }
  return "RECOVERY_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *snapshot_source_name(SnapshotSource value) noexcept {
  switch (value) {
  case SnapshotSource::alrc:
    return "ALRC";
  case SnapshotSource::native_sbe:
    return "NATIVE_SBE";
  }
  return "SNAPSHOT_SOURCE_UNKNOWN";
}

// Return the stable spelling used in journals, evidence and tests.
const char *attempt_state_name(AttemptState value) noexcept {
  switch (value) {
  case AttemptState::idle:
    return "IDLE";
  case AttemptState::awaiting:
    return "AWAITING";
  case AttemptState::staged:
    return "STAGED";
  case AttemptState::failed:
    return "FAILED";
  case AttemptState::exhausted:
    return "EXHAUSTED";
  }
  return "ATTEMPT_UNKNOWN";
}

// Generate the next run-local identity from the coordinator's assigned prefix.
template <class Id> Result<Id, RecoveryFault> RecoveryCoordinator::next_id() {
  if (id_counter_ == UINT64_MAX)
    return Result<Id, RecoveryFault>::failure(
        fault(RecoveryError::counter_exhausted, "/producer/counter"));
  ++id_counter_;
  auto id = Id::generated(id_prefix_, id_counter_);
  if (!id)
    return Result<Id, RecoveryFault>::failure(
        fault(RecoveryError::counter_exhausted, "/producer/prefix"));
  return id.value();
}

// Return the required owner scope in serialized InstrumentId order.
const std::vector<InstrumentId> &RecoveryCoordinator::scope() const {
  static const std::vector<InstrumentId> empty;
  const auto *allowlist = resolver_->allowlist(owner_);
  return allowlist ? *allowlist : empty;
}

// Construct a coordinator for one owning native group; see the header contract.
Result<std::unique_ptr<RecoveryCoordinator>, RecoveryFault> RecoveryCoordinator::create(
    std::shared_ptr<const NativeReferenceResolver> resolver, ChannelId owner, ChannelEpoch epoch,
    RunId run, contracts::NativeRecoveryMode mode, bool aggregate_schema_available,
    wire::NativeSnapshotContext context, Limits limits, std::uint64_t id_prefix) {
  using Failure = Result<std::unique_ptr<RecoveryCoordinator>, RecoveryFault>;
  if (!resolver || !resolver->allowlist(owner) || id_prefix == 0 || !run.valid())
    return Failure::failure(fault(RecoveryError::scope_mismatch, "/binding"));
  // Mode V2 requires its aggregate contract to be present. Until the P0 producer and
  // shared-contract work is supplied, admission fails rather than degrading to V1.
  if (mode == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2 && !aggregate_schema_available)
    return Failure::failure(fault(RecoveryError::mode_unavailable, "/recoveries/mode"));
  // The admitted recovery budget is well below the inherited representation ceiling,
  // and the retry cardinality is a policy constant rather than a tunable.
  if (limits.snapshot_bytes == 0 || limits.snapshot_bytes > 33554432 ||
      limits.snapshot_chunks == 0 || limits.snapshot_chunks > 1024 ||
      limits.definition_bytes == 0 || limits.definition_instruments == 0 ||
      limits.definition_instruments > 128 || limits.recovery_attempt_ns == 0 ||
      limits.recovery_attempt_ns > static_cast<std::uint64_t>(INT64_MAX) ||
      limits.recovery_attempts != 3)
    return Failure::failure(fault(RecoveryError::bound_exceeded, "/limits"));
  // Both retry delays are positive and nondecreasing.
  if (limits.retry_backoff_ns[0] == 0 || limits.retry_backoff_ns[1] < limits.retry_backoff_ns[0] ||
      limits.retry_backoff_ns[1] > static_cast<std::uint64_t>(INT64_MAX))
    return Failure::failure(fault(RecoveryError::bound_exceeded, "/timers/retry_backoff_ns"));

  auto coordinator = std::unique_ptr<RecoveryCoordinator>(new RecoveryCoordinator());
  coordinator->resolver_ = std::move(resolver);
  coordinator->owner_ = owner;
  coordinator->epoch_ = epoch;
  coordinator->run_ = run;
  coordinator->mode_ = mode;
  coordinator->aggregate_schema_available_ = aggregate_schema_available;
  coordinator->context_ = context;
  coordinator->limits_ = limits;
  coordinator->id_prefix_ = id_prefix;
  return coordinator;
}

// Offer one decoded definition message; see the header contract.
Result<std::vector<VerifiedDefinition>, RecoveryFault>
RecoveryCoordinator::offer_definition(const NativeDefinition &definition, const MessageKey &source,
                                      std::uint32_t delivery_sequence) {
  using Failure = Result<std::vector<VerifiedDefinition>, RecoveryFault>;
  const auto &required = scope();
  if (required.empty())
    return Failure::failure(fault(RecoveryError::scope_mismatch, "/scope"));
  // Verification happens first: an unverifiable definition is never retained, and a
  // conflicting one cannot enter a candidate loop.
  auto verified = resolver_->verify(definition, owner_, source);
  if (!verified) {
    abandon_definition_loop();
    // A material disagreement about an identified allowlisted instrument is a
    // definition conflict, distinct from an ordinary incomplete loop: the caller must
    // quarantine and invalidate that instrument rather than wait for the next loop. An
    // unknown identity cannot be scoped (and cannot enter the catalog), so it stays an
    // ordinary refusal.
    const auto kind = verified.error().error;
    const bool material =
        kind == ReferenceError::definition_conflict || kind == ReferenceError::owner_mismatch ||
        kind == ReferenceError::unsupported_material || kind == ReferenceError::numeric ||
        kind == ReferenceError::policy_mismatch || kind == ReferenceError::depth_mismatch ||
        kind == ReferenceError::leg_mismatch;
    if (material && verified.error().instrument)
      return Failure::failure(fault(RecoveryError::definition_conflict, verified.error().field,
                                    std::nullopt, verified.error().instrument));
    return Failure::failure(fault(RecoveryError::loop_incomplete, verified.error().field,
                                  std::nullopt, verified.error().instrument));
  }

  // While seeking, only the first required instrument with a matching nonnull
  // TotNumReports starts a candidate. Every other complete message is skipped with its
  // identity retained, because a partial loop is never usable.
  if (definition_loop_.seeking) {
    if (!definition.total_num_reports || *definition.total_num_reports != required.size() ||
        verified.value().instrument != required.front())
      return std::vector<VerifiedDefinition>{};
    definition_loop_ = DefinitionLoop{};
    definition_loop_.seeking = false;
    definition_loop_.total_reports = *definition.total_num_reports;
  } else {
    // A changed report count inside a candidate discards it: the loop's own metadata
    // must stay frozen until it completes.
    if (!definition.total_num_reports ||
        *definition.total_num_reports != definition_loop_.total_reports) {
      abandon_definition_loop();
      return Failure::failure(fault(RecoveryError::loop_count, "/TotNumReports"));
    }
    // Continuous delivery order: a gap inside a candidate discards it.
    if (definition_loop_.last_sequence && delivery_sequence != *definition_loop_.last_sequence &&
        delivery_sequence != *definition_loop_.last_sequence + 1) {
      abandon_definition_loop();
      return Failure::failure(fault(RecoveryError::loop_incomplete, "/delivery_sequence"));
    }
    // Reports must arrive in serialized InstrumentId order, with no duplicate.
    const auto expected = required.at(definition_loop_.rows.size());
    if (verified.value().instrument != expected) {
      abandon_definition_loop();
      return Failure::failure(fault(RecoveryError::loop_order, "/SecurityID", std::nullopt,
                                    verified.value().instrument));
    }
  }
  definition_loop_.last_sequence = delivery_sequence;
  // Bounded staging: the first reached bound discards the candidate rather than growing.
  definition_loop_.bytes += sizeof(VerifiedDefinition);
  if (definition_loop_.rows.size() >= limits_.definition_instruments ||
      definition_loop_.bytes > limits_.definition_bytes) {
    abandon_definition_loop();
    return Failure::failure(fault(RecoveryError::bound_exceeded, "/definition_loop"));
  }
  definition_loop_.rows.push_back(verified.value());

  // The final definition's MatchEventIndicator bit 7 closes the loop, and it may only
  // appear on the last required report.
  const bool final_marker = (definition.match_event_indicator & 0x80U) != 0;
  const bool last = definition_loop_.rows.size() == required.size();
  if (final_marker != last) {
    abandon_definition_loop();
    return Failure::failure(fault(RecoveryError::loop_incomplete, "/MatchEventIndicator"));
  }
  if (!last)
    return std::vector<VerifiedDefinition>{};
  // A provably complete loop: every expected instrument, in order, with the final
  // marker on the last report only.
  auto rows = std::move(definition_loop_.rows);
  definition_loop_ = DefinitionLoop{};
  return rows;
}

// Abandon the current definition candidate after its repair window expired.
void RecoveryCoordinator::abandon_definition_loop() { definition_loop_ = DefinitionLoop{}; }

// Abandon the current snapshot candidate after its repair window expired.
void RecoveryCoordinator::abandon_snapshot_loop() { snapshot_loop_ = SnapshotLoop{}; }

// Offer one decoded template-52 snapshot message; see the header contract.
Result<std::optional<BaselineCandidate>, RecoveryFault>
RecoveryCoordinator::offer_snapshot(const NativeSnapshotRefresh &refresh, const MessageKey &source,
                                    std::uint32_t delivery_sequence,
                                    const std::optional<IncrementalAnchor> &anchor) {
  using Failure = Result<std::optional<BaselineCandidate>, RecoveryFault>;
  (void)source;
  const auto &required = scope();
  if (required.empty())
    return Failure::failure(fault(RecoveryError::scope_mismatch, "/scope"));
  const auto *spec = resolver_->resolve(owner_, InstrumentNamespace::lab, refresh.security_id);
  if (!spec) {
    abandon_snapshot_loop();
    return Failure::failure(fault(RecoveryError::scope_mismatch, "/SecurityID"));
  }

  if (snapshot_loop_.seeking) {
    // The publisher emits instruments in catalog ID order, so a candidate starts only
    // at the first required instrument with the expected report count.
    if (refresh.total_num_reports != required.size() || spec->id != required.front())
      return std::optional<BaselineCandidate>{};
    snapshot_loop_ = SnapshotLoop{};
    snapshot_loop_.seeking = false;
    snapshot_loop_.transact_time = refresh.transact_time;
    snapshot_loop_.last_msg_seq_num_processed = refresh.last_msg_seq_num_processed;
    snapshot_loop_.total_reports = refresh.total_num_reports;
  } else {
    // The frozen loop metadata key is the owner epoch plus the transaction time, the
    // named incremental packet cut and the expected report count. A key change before
    // completion discards the candidate; partial loops are never concatenated.
    if (refresh.transact_time != snapshot_loop_.transact_time ||
        refresh.last_msg_seq_num_processed != snapshot_loop_.last_msg_seq_num_processed ||
        refresh.total_num_reports != snapshot_loop_.total_reports) {
      abandon_snapshot_loop();
      return Failure::failure(fault(RecoveryError::loop_key_change, "/TransactTime"));
    }
    if (snapshot_loop_.last_sequence && delivery_sequence != *snapshot_loop_.last_sequence &&
        delivery_sequence != *snapshot_loop_.last_sequence + 1) {
      abandon_snapshot_loop();
      return Failure::failure(fault(RecoveryError::loop_incomplete, "/delivery_sequence"));
    }
    // Strict serialized InstrumentId order with no duplicate instrument.
    const auto expected = required.at(snapshot_loop_.rows.size());
    if (spec->id != expected) {
      abandon_snapshot_loop();
      return Failure::failure(
          fault(RecoveryError::loop_order, "/SecurityID", std::nullopt, spec->id));
    }
  }
  snapshot_loop_.last_sequence = delivery_sequence;
  snapshot_loop_.bytes +=
      sizeof(NativeSnapshotRefresh) + refresh.entries.size() * sizeof(NativeSnapshotEntry);
  if (snapshot_loop_.rows.size() >= limits_.definition_instruments ||
      snapshot_loop_.bytes > limits_.snapshot_bytes) {
    abandon_snapshot_loop();
    return Failure::failure(fault(RecoveryError::bound_exceeded, "/snapshot_loop"));
  }
  // A duplicate instrument with changed content fails the candidate.
  const auto inserted = snapshot_loop_.rows.emplace(spec->id.bytes(), refresh);
  if (!inserted.second) {
    abandon_snapshot_loop();
    return Failure::failure(
        fault(RecoveryError::loop_duplicate, "/SecurityID", std::nullopt, spec->id));
  }
  if (snapshot_loop_.rows.size() != required.size())
    return std::optional<BaselineCandidate>{};

  // The loop is complete. Template 52 carries no event ordinal or message-ordinal cut,
  // so without an exact anchor the loop stays a nonactionable staged state candidate
  // and the caller must use ALRC. No timestamp subtraction or count of observed
  // post-gap ends can recover a missing ordinal.
  if (!anchor) {
    abandon_snapshot_loop();
    return Failure::failure(fault(RecoveryError::unanchored, "/cut/event_ordinal"));
  }
  auto candidate = build_sbe_candidate(*anchor);
  abandon_snapshot_loop();
  if (!candidate)
    return Failure::failure(candidate.error());
  return std::optional<BaselineCandidate>{candidate.value()};
}

// Turn one completed snapshot loop into a baseline candidate.
Result<BaselineCandidate, RecoveryFault>
RecoveryCoordinator::build_sbe_candidate(const IncrementalAnchor &anchor) {
  using Failure = Result<BaselineCandidate, RecoveryFault>;
  auto packet = PacketSeq::make(snapshot_loop_.last_msg_seq_num_processed);
  if (!packet || anchor.event_ordinal == 0 || anchor.cut_packet_message_count == 0 ||
      anchor.cut_packet_message_count > kMaxMessagesPerDatagram ||
      anchor.message_ordinal >= anchor.cut_packet_message_count)
    return Failure::failure(fault(RecoveryError::cut_coverage, "/anchor"));

  BaselineCandidate candidate;
  candidate.source = SnapshotSource::native_sbe;
  if (attempt_)
    candidate.attempt = *attempt_;
  // SBE carries no wire snapshot identity, so the receiver generates one for its own
  // normalized candidate rather than inventing an absent wire field.
  auto snapshot = next_id<contracts::SnapshotId>();
  if (!snapshot)
    return Failure::failure(snapshot.error());
  candidate.snapshot = snapshot.value();
  candidate.cut = {owner_, epoch_, packet.value(), anchor.message_ordinal, anchor.event_ordinal};
  candidate.cut_packet_message_count = anchor.cut_packet_message_count;
  candidate.loss_generation = loss_generation_;

  // One baseline per instrument of the full scope, with zero meaning NEVER_UPDATED, and
  // a full replacement of depth rather than synthetic incremental inserts.
  std::string projection;
  const auto append = [&projection](std::string_view value) {
    projection += std::to_string(value.size());
    projection += ':';
    projection += value;
    projection += ';';
  };
  append("atlas-md-native-sbe-candidate/1");
  for (const auto &instrument : scope()) {
    const auto row = snapshot_loop_.rows.find(instrument.bytes());
    if (row == snapshot_loop_.rows.end())
      return Failure::failure(
          fault(RecoveryError::scope_mismatch, "/states", std::nullopt, instrument));
    const auto &refresh = row->second;
    candidate.baselines.emplace_back(instrument, refresh.report_sequence);
    append(instrument.hex());
    append(std::to_string(refresh.report_sequence));
    // Trading state at the cut; successors override it in delivery order.
    StatusOperation status;
    status.scope = {instrument};
    status.raw_state = refresh.trading_status ? *refresh.trading_status : 0;
    // The snapshot's own status code normalizes through the same publisher convention
    // the incremental path uses; an unmodelled code is conservatively UNKNOWN here and
    // leaves both permissions disabled.
    switch (status.raw_state) {
    case 4:
      status.normalized = TradingState::closed;
      break;
    case 21:
      status.normalized = TradingState::preopen;
      break;
    case 17:
      status.normalized = TradingState::open;
      break;
    case 2:
      status.normalized = TradingState::halted;
      break;
    case 18:
      status.normalized = TradingState::expired;
      break;
    default:
      status.normalized = TradingState::unknown;
      break;
    }
    const bool open = status.normalized == TradingState::open;
    const auto *spec = resolver_->catalog().find(instrument);
    status.order_permission = open && spec != nullptr;
    status.implication_permission = open && spec != nullptr && spec->lab_implied_eligibility;
    candidate.statuses.push_back(status);
    append(std::to_string(static_cast<int>(status.normalized)));

    // Each instrument's ranked rows become a full replacement of its four sides. A
    // report-zero instrument may not carry positive depth.
    std::map<std::size_t, std::vector<BookOperation>> by_side;
    for (const auto &entry : refresh.entries) {
      const auto side = snapshot_side(entry.entry_type);
      if (!side)
        // A settlement, open-interest or statistics row is not retained book depth and
        // must not silently become a level.
        continue;
      if (!entry.price_mantissa || !entry.size || !entry.price_level)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/NoMDEntries", std::nullopt, instrument));
      if (refresh.report_sequence == 0 || *entry.size <= 0 || *entry.price_level <= 0)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/NoMDEntries", std::nullopt, instrument));
      auto price = resolver_->price(instrument, *entry.price_mantissa);
      auto quantity = resolver_->quantity(instrument, *entry.size);
      if (!price || !quantity)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/MDEntryPx", std::nullopt, instrument));
      auto sequence = InstrumentSeq::make(refresh.report_sequence);
      if (!sequence)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/RptSeq", std::nullopt, instrument));
      BookOperation operation;
      operation.instrument = instrument;
      operation.domain = side->first;
      operation.side = side->second;
      operation.action = contracts::BookOperation::upsert_price;
      operation.price = price.value();
      operation.quantity = quantity.value().value();
      operation.sequence = sequence.value();
      by_side[side_index(side->first, side->second)].push_back(std::move(operation));
    }
    // Rows are grouped by side and installed in declared rank order, which the
    // publisher emits best-first. No per-side clear is emitted here: the store's
    // `begin_recovery` empties all four sides of every scope instrument before these
    // rows are applied, so a side with no rows becomes an established empty side and an
    // instrument with no rows at all loses every obsolete level. Emitting clears only
    // for sides that have rows was exactly how stale liquidity used to survive.
    for (auto &[index, rows] : by_side) {
      for (auto &row : rows) {
        append(std::to_string(row.price->coefficient));
        append(std::to_string(*row.quantity));
        candidate.depth.push_back(row);
      }
      (void)index;
    }
  }
  // SBE has no wire whole hash, so the candidate is identified by the hash of the
  // receiver's own canonical projection, explicitly labelled NATIVE_SBE.
  append(std::to_string(candidate.cut.packet.value()));
  append(std::to_string(candidate.cut.message_ordinal));
  append(std::to_string(candidate.cut.event_ordinal));
  append(std::to_string(candidate.cut_packet_message_count));
  candidate.snapshot_sha256 = sha256(projection);
  return candidate;
}

// Begin one recovery attempt and return the ALRC request bytes to send.
Result<RecoveryCoordinator::Attempt, RecoveryFault>
RecoveryCoordinator::begin_attempt(std::uint64_t loss_generation,
                                   const std::optional<contracts::ChannelCut> &after_cut,
                                   const contracts::ClockStamp &now) {
  using Failure = Result<Attempt, RecoveryFault>;
  if (state_ == AttemptState::exhausted)
    return Failure::failure(fault(RecoveryError::attempts_exhausted, "/attempts"));
  // Only one installing attempt per owner is active.
  if (state_ == AttemptState::awaiting || state_ == AttemptState::staged)
    return Failure::failure(fault(RecoveryError::stale_reply, "/attempt", attempt_));
  if (attempts_used_ >= limits_.recovery_attempts) {
    state_ = AttemptState::exhausted;
    return Failure::failure(fault(RecoveryError::attempts_exhausted, "/attempts"));
  }
  auto attempt = next_id<contracts::AttemptId>();
  auto request = next_id<CommandId>();
  if (!attempt)
    return Failure::failure(attempt.error());
  if (!request)
    return Failure::failure(request.error());

  // The request scope is the full owner allowlist, which the server also accepts as an
  // empty scope. Naming it explicitly keeps the reply's scope check exact.
  wire::SnapshotRequest payload;
  for (const auto &instrument : scope())
    payload.scope.value.push_back(instrument.bytes());
  if (after_cut) {
    // An after_cut is supplied only when a complete recognized cut exists. The server
    // tests event-ordinal readiness rather than promising an exact-after reply, so the
    // returned coverage is independently enforced on arrival.
    payload.after_cut = wire::ChannelCut{after_cut->channel.value(), after_cut->epoch.value(),
                                         after_cut->packet.value(), after_cut->message_ordinal,
                                         after_cut->event_ordinal};
  }
  auto frame = wire::encode(wire::RecoveryFrame{run_.bytes(), owner_.value(), epoch_.value(),
                                                request.value().bytes(), std::move(payload)});
  if (!frame)
    return Failure::failure(fault(RecoveryError::framing, "/SnapshotRequest", attempt.value()));

  Attempt out;
  out.attempt = attempt.value();
  out.request = request.value();
  out.frame = frame.value();
  // The fixed total deadline covers connect, framing, assembly and validation; progress
  // and duplicates do not extend it.
  out.deadline = now;
  out.deadline.value_ns += static_cast<std::int64_t>(limits_.recovery_attempt_ns);
  out.ordinal = attempts_used_;

  attempt_ = attempt.value();
  request_ = request.value();
  deadline_ = out.deadline;
  loss_generation_ = loss_generation;
  state_ = AttemptState::awaiting;
  ++attempts_used_;
  // Fresh chunk staging per attempt: a late reply from a previous attempt is an
  // observation only and can never mix into the winner.
  assembly_ = std::make_unique<wire::ChunkAssembly>(
      limits_.snapshot_chunks, static_cast<std::size_t>(limits_.snapshot_bytes));
  staged_snapshot_.reset();
  staged_cut_.reset();
  staged_hash_.reset();
  staged_count_ = 0;
  staged_received_ = 0;
  complete_seen_ = false;
  return out;
}

// Offer one complete received ALRC application frame; see the header contract.
Result<std::optional<BaselineCandidate>, RecoveryFault>
RecoveryCoordinator::offer_recovery_frame(std::span<const std::uint8_t> frame,
                                          const contracts::ClockStamp &now) {
  using Failure = Result<std::optional<BaselineCandidate>, RecoveryFault>;
  if (state_ != AttemptState::awaiting || !attempt_ || !request_ || !assembly_)
    // A reply outside an in-flight attempt is an observation only.
    return Failure::failure(fault(RecoveryError::stale_reply, "/attempt"));
  // The fixed deadline is checked on every input, so a stream of progress cannot keep
  // an attempt alive past it.
  if (deadline_ && now.value_ns > deadline_->value_ns) {
    state_ = AttemptState::failed;
    return Failure::failure(fault(RecoveryError::attempt_timeout, "/deadline", attempt_));
  }
  // Framing is validated by the existing codec, which consumes exactly one verified
  // frame and handles every split and concatenated arrival identically.
  const auto decoded = wire::decode_recovery(frame);
  if (!decoded || decoded.consumed != frame.size())
    return Failure::failure(fault(RecoveryError::framing, "/ALRC", attempt_));
  const auto &envelope = *decoded.frame;
  // Run, owner, epoch and request identity must all match the in-flight attempt; a
  // reply naming another attempt or incarnation is a stale observation.
  if (envelope.run_id != run_.bytes() || envelope.channel_id != owner_.value() ||
      envelope.channel_epoch != epoch_.value() || envelope.request_id != request_->bytes())
    return Failure::failure(fault(RecoveryError::stale_reply, "/ALRC/request_id", attempt_));

  if (const auto *reject = std::get_if<wire::RecoveryReject>(&envelope.payload)) {
    (void)reject;
    // An explicit reject ends the attempt: the server can refuse when no native event
    // exists or the scope is unsupported.
    state_ = AttemptState::failed;
    return Failure::failure(fault(RecoveryError::aggregate_invalid, "/RecoveryReject", attempt_));
  }

  if (const auto *chunk = std::get_if<wire::SnapshotChunk>(&envelope.payload)) {
    // Count the aggregate bytes before copying: the chunk count and the content size
    // are both compared against the admitted budget first.
    if (chunk->count == 0 || chunk->count > limits_.snapshot_chunks ||
        chunk->index >= chunk->count || chunk->content.value.empty() ||
        chunk->content.value.size() > 60000)
      return Failure::failure(fault(RecoveryError::bound_exceeded, "/SnapshotChunk", attempt_));
    if (staged_snapshot_ &&
        (staged_snapshot_->bytes() != chunk->snapshot_id || staged_count_ != chunk->count))
      return Failure::failure(fault(RecoveryError::chunk_conflict, "/SnapshotChunk", attempt_));
    auto cut = typed_cut(chunk->cut);
    if (!cut)
      return Failure::failure(cut.error());
    if (staged_cut_ && *staged_cut_ != cut.value())
      return Failure::failure(fault(RecoveryError::chunk_conflict, "/SnapshotChunk/cut", attempt_));
    // Local assembly metadata binds mode, schema, cut and payload version, so two
    // replies that differ in any of them cannot be assembled together.
    const auto metadata =
        assembly_metadata(mode_, wire::native_market_snapshot_schema_sha256(), chunk->cut,
                          mode_ == contracts::NativeRecoveryMode::lab_alrc_native_cut_v2 ? 2 : 1);
    auto added = assembly_->add(chunk->snapshot_id, chunk->index, chunk->count, chunk->whole_hash,
                                chunk->content.value, metadata);
    if (!added)
      return Failure::failure(fault(added.error() == wire::Error::capacity
                                        ? RecoveryError::bound_exceeded
                                        : RecoveryError::chunk_conflict,
                                    "/SnapshotChunk", attempt_));
    auto snapshot = contracts::SnapshotId::parse(id_hex(chunk->snapshot_id));
    if (!snapshot)
      return Failure::failure(fault(RecoveryError::chunk_conflict, "/snapshot_id", attempt_));
    staged_snapshot_ = snapshot.value();
    staged_cut_ = cut.value();
    staged_hash_ = ContentHash{chunk->whole_hash};
    staged_count_ = chunk->count;
    ++staged_received_;
  } else if (const auto *complete = std::get_if<wire::SnapshotComplete>(&envelope.payload)) {
    // SnapshotComplete must match the same identity, cut and hash; it never installs on
    // its own, because arrival order is not completeness.
    auto cut = typed_cut(complete->cut);
    if (!cut)
      return Failure::failure(cut.error());
    if (!staged_snapshot_ || staged_snapshot_->bytes() != complete->snapshot_id || !staged_cut_ ||
        *staged_cut_ != cut.value() || !staged_hash_ || staged_hash_->bytes != complete->whole_hash)
      return Failure::failure(fault(RecoveryError::chunk_conflict, "/SnapshotComplete", attempt_));
    complete_seen_ = true;
  } else
    // A request echoed back is not a reply this attempt can use.
    return Failure::failure(fault(RecoveryError::framing, "/ALRC/payload", attempt_));

  // Install only when every chunk is held and the matching Complete arrived.
  if (!complete_seen_)
    return std::optional<BaselineCandidate>{};
  auto assembled = assembly_->complete();
  if (!assembled)
    return Failure::failure(fault(assembled.error() == wire::Error::integrity
                                      ? RecoveryError::hash_mismatch
                                      : RecoveryError::chunk_conflict,
                                  "/SnapshotComplete", attempt_));
  // The receiver runs the trusted aggregate validator itself: the producer's own
  // validation is not evidence to this consumer. Mode and expected schema come from the
  // immutable connection and admission context, not from the aggregate's JSON.
  if (mode_ != contracts::NativeRecoveryMode::lab_alrc_native_cut_v2) {
    state_ = AttemptState::failed;
    return Failure::failure(fault(RecoveryError::mode_unavailable, "/recoveries/mode", attempt_));
  }
  const wire::ChannelCut wire_cut{staged_cut_->channel.value(), staged_cut_->epoch.value(),
                                  staged_cut_->packet.value(), staged_cut_->message_ordinal,
                                  staged_cut_->event_ordinal};
  auto validated = wire::validate_native_market_snapshot(assembled.value(), context_, wire_cut);
  if (!validated) {
    state_ = AttemptState::failed;
    return Failure::failure(fault(validated.error() == wire::Error::scope
                                      ? RecoveryError::scope_mismatch
                                      : RecoveryError::aggregate_invalid,
                                  "/aggregate", attempt_));
  }
  auto candidate =
      build_alrc_candidate(validated.value(), *staged_snapshot_, *staged_hash_, *staged_cut_);
  if (!candidate) {
    state_ = AttemptState::failed;
    return Failure::failure(candidate.error());
  }
  state_ = AttemptState::staged;
  return std::optional<BaselineCandidate>{candidate.value()};
}

// Turn one validated ALRC aggregate into a baseline candidate.
Result<BaselineCandidate, RecoveryFault>
RecoveryCoordinator::build_alrc_candidate(const std::string &canonical,
                                          contracts::SnapshotId snapshot, ContentHash whole_hash,
                                          const contracts::ChannelCut &cut) {
  using Failure = Result<BaselineCandidate, RecoveryFault>;
  // Mode V1's legacy aggregate cannot represent a never-updated instrument, so a
  // full-scope native snapshot is rejected by its own trusted validator. That rejection
  // is the B1 defect and it stays reproducible: the receiver reports it rather than
  // installing unvalidated JSON.
  if (mode_ != contracts::NativeRecoveryMode::lab_alrc_native_cut_v2)
    return Failure::failure(fault(RecoveryError::mode_unavailable, "/recoveries/mode", attempt_));

  BaselineCandidate candidate;
  candidate.source = SnapshotSource::alrc;
  if (attempt_)
    candidate.attempt = *attempt_;
  candidate.snapshot = snapshot;
  candidate.snapshot_sha256 = whole_hash;
  candidate.cut = cut;
  candidate.loss_generation = loss_generation_;

  try {
    const auto document = nlohmann::json::parse(canonical);
    candidate.cut_packet_message_count =
        document.at("cut_packet_message_count").get<std::uint32_t>();
    // The aggregate's instrument scope must be exactly the full owner allowlist.
    const auto &required = scope();
    std::map<std::string, std::uint32_t> baselines;
    for (const auto &row : document.at("native_report_baselines")) {
      auto sequence = parse_u64(row.at("last_report_sequence").get<std::string>());
      if (!sequence || sequence.value() > UINT32_MAX)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/native_report_baselines", attempt_));
      baselines.emplace(row.at("instrument_id").get<std::string>(),
                        static_cast<std::uint32_t>(sequence.value()));
    }
    if (baselines.size() != required.size())
      return Failure::failure(
          fault(RecoveryError::scope_mismatch, "/native_report_baselines", attempt_));
    for (const auto &instrument : required) {
      const auto row = baselines.find(instrument.hex());
      if (row == baselines.end())
        return Failure::failure(
            fault(RecoveryError::scope_mismatch, "/native_report_baselines", attempt_, instrument));
      candidate.baselines.emplace_back(instrument, row->second);
    }

    // Statuses: one per instrument, with permissions coherent with the trading state.
    std::map<std::string, nlohmann::json> states;
    for (const auto &row : document.at("states"))
      states.emplace(row.at("instrument_id").get<std::string>(), row);
    for (const auto &instrument : required) {
      const auto row = states.find(instrument.hex());
      if (row == states.end())
        return Failure::failure(
            fault(RecoveryError::scope_mismatch, "/states", attempt_, instrument));
      const auto normalized =
          trading_state_of(row->second.at("normalized_state").get<std::string>());
      if (!normalized)
        return Failure::failure(
            fault(RecoveryError::aggregate_invalid, "/states", attempt_, instrument));
      StatusOperation status;
      status.scope = {instrument};
      status.normalized = *normalized;
      status.order_permission = row->second.at("order_permission").get<bool>();
      status.implication_permission = row->second.at("implication_permission").get<bool>();
      candidate.statuses.push_back(std::move(status));
    }

    // Depth: the aggregate's ranked rows per side. Every side not named here is
    // installed empty by the store's full-scope replacement.
    std::map<std::pair<std::string, std::size_t>, std::vector<BookOperation>> by_side;
    for (const char *array : {"direct_depth", "implied_depth"}) {
      const auto domain = std::string(array) == "direct_depth"
                              ? contracts::BookDomain::explicit_book
                              : contracts::BookDomain::disseminated_implied;
      for (const auto &row : document.at(array)) {
        const auto hex = row.at("instrument_id").get<std::string>();
        auto instrument = InstrumentId::parse(hex);
        if (!instrument)
          return Failure::failure(
              fault(RecoveryError::aggregate_invalid, "/instrument_id", attempt_));
        const auto side = row.at("side").get<std::string>() == "BUY" ? Side::buy : Side::sell;
        auto sequence = parse_u64(row.at("instrument_sequence").get<std::string>());
        auto quantity = parse_u64(row.at("quantity").get<std::string>());
        const auto price_text = row.at("price").get<std::string>();
        const bool negative = !price_text.empty() && price_text.front() == '-';
        auto magnitude = parse_u64(negative ? price_text.substr(1) : price_text);
        if (!sequence || !quantity || !magnitude ||
            magnitude.value() > static_cast<std::uint64_t>(INT64_MAX) ||
            quantity.value() > static_cast<std::uint64_t>(INT64_MAX))
          return Failure::failure(fault(RecoveryError::aggregate_invalid, "/price", attempt_));
        auto typed_sequence = InstrumentSeq::make(sequence.value());
        if (!typed_sequence)
          return Failure::failure(fault(RecoveryError::aggregate_invalid, "/instrument_sequence",
                                        attempt_, instrument.value()));
        BookOperation operation;
        operation.instrument = instrument.value();
        operation.domain = domain;
        operation.side = side;
        operation.action = contracts::BookOperation::upsert_price;
        operation.price = Price{negative ? -static_cast<std::int64_t>(magnitude.value())
                                         : static_cast<std::int64_t>(magnitude.value()),
                                instrument.value()};
        operation.quantity = static_cast<std::int64_t>(quantity.value());
        operation.sequence = typed_sequence.value();
        // The aggregate's prices are already exact coefficients at the catalog scale,
        // so only the domain and tick are rechecked here.
        auto domain_check =
            resolver_->check_price_domain(instrument.value(), *operation.price, true);
        if (!domain_check)
          return Failure::failure(
              fault(RecoveryError::aggregate_invalid, "/price", attempt_, instrument.value()));
        by_side[{hex, side_index(domain, side)}].push_back(std::move(operation));
      }
    }
    // As for native SBE candidates, the full-scope replacement is the store's
    // `begin_recovery` invariant, so only the aggregate's rows are carried here.
    for (auto &[key, rows] : by_side) {
      (void)key;
      for (auto &row : rows)
        candidate.depth.push_back(row);
    }
  } catch (const nlohmann::json::exception &) {
    return Failure::failure(fault(RecoveryError::aggregate_invalid, "/aggregate", attempt_));
  }
  // The cut packet's message count must be inside its admitted envelope and strictly
  // greater than the cut's own message ordinal.
  if (candidate.cut_packet_message_count == 0 ||
      candidate.cut_packet_message_count > kMaxMessagesPerDatagram ||
      candidate.cut.message_ordinal >= candidate.cut_packet_message_count)
    return Failure::failure(
        fault(RecoveryError::cut_coverage, "/cut_packet_message_count", attempt_));
  return candidate;
}

// Record that the attempt's fixed deadline expired, and return the retry delay.
std::optional<std::uint64_t> RecoveryCoordinator::expire_attempt() {
  state_ = AttemptState::failed;
  attempt_.reset();
  request_.reset();
  deadline_.reset();
  assembly_.reset();
  staged_snapshot_.reset();
  staged_cut_.reset();
  staged_hash_.reset();
  staged_count_ = 0;
  staged_received_ = 0;
  complete_seen_ = false;
  // After the third failure the episode is exhausted: diagnostics are kept and an
  // explicit operator or core restart is required rather than an automatic reconnect.
  if (attempts_used_ >= limits_.recovery_attempts) {
    state_ = AttemptState::exhausted;
    return std::nullopt;
  }
  // The first retry uses the first delay and the second uses the second; both are in
  // the active monotonic or virtual clock domain.
  return limits_.retry_backoff_ns[attempts_used_ == 1 ? 0 : 1];
}

// Return the full owner allowlist every request names, or nullptr if unresolved.
const std::vector<InstrumentId> *RecoveryCoordinator::scope_of() const noexcept {
  return resolver_->allowlist(owner_);
}

// Record a successful installation, which resets the episode counter.
void RecoveryCoordinator::installed() {
  state_ = AttemptState::idle;
  attempts_used_ = 0;
  attempt_.reset();
  request_.reset();
  deadline_.reset();
  assembly_.reset();
  staged_snapshot_.reset();
  staged_cut_.reset();
  staged_hash_.reset();
  staged_count_ = 0;
  staged_received_ = 0;
  complete_seen_ = false;
}

} // namespace atlas::market_data
