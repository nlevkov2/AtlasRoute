// MBP rank reduction, trading-status application and immutable generation publication.
//
// Purpose and responsibilities
//   Implement `BookStore`: the rank-addressed insert/change/delete reduction, the
//   snapshot full-replacement path, trading-status application with its permission
//   gates, per-domain view versioning, the crossed-state flag and the bounded
//   immutable publication of `MarketGeneration`.
//
// Role in the architecture
//   Pure core-owned state. It receives already normalized operations with resolved
//   identities and exact prices, so it performs no decoding, no catalog lookup and no
//   transport work. Its only output is a transaction or a scoped fault.
//
// Ownership and assumptions
//   * `stage` copies the touched instruments into the transaction and mutates only
//     that copy. The scratch table is updated inside `commit`, after every check has
//     passed, which is what makes a rejected event leave no half-applied row.
//   * Rank arithmetic is one-based on the wire and zero-based internally; every
//     conversion is explicit and bounds-checked before it indexes a level array.
//   * `tail_known_empty` is a proof obligation, not a convenience default: it is only
//     preserved when the side was never depth capped, and it is cleared the moment a
//     capped side drops its deepest retained level.
//   * Recovery installation keeps a complete copy of the pre-recovery table. Between
//     `begin_recovery` and `finish_recovery` the scratch table is the candidate state
//     and nothing may be published from it; `commit` and `invalidate` refuse while a
//     recovery is open, so a reader can never lease a half-installed snapshot.
#include <algorithm>
#include <atlas/core/config.hpp>
#include <atlas/market_data/book_store.hpp>
#include <set>
#include <utility>

namespace atlas::market_data {
namespace {

// Build a fault scoped to one instrument side and rank.
BookFault fault(BookError error, std::string field,
                std::optional<InstrumentId> instrument = std::nullopt,
                std::optional<contracts::BookDomain> domain = std::nullopt,
                std::optional<Side> side = std::nullopt,
                std::optional<std::uint16_t> rank = std::nullopt) {
  return {error, std::move(field), instrument, domain, side, rank};
}

// Return whether `levels` is strictly ordered best-first for `side`.
//
// Buy prices strictly descend and sell prices strictly ascend, so a repeated price on
// one side is an ordering failure rather than an aggregation opportunity.
bool strictly_ordered(const BookSide &state) {
  for (std::size_t i = 1; i < state.levels.size(); ++i) {
    const auto previous = state.levels[i - 1].price.coefficient;
    const auto current = state.levels[i].price.coefficient;
    if (state.side == Side::buy ? !(previous > current) : !(previous < current))
      return false;
  }
  return true;
}

// Return whether every level of a side carries a positive quantity and the side's own
// instrument price key. A level whose price names a different instrument could be read
// at the wrong scale.
bool levels_well_formed(const BookSide &state, InstrumentId instrument) {
  for (const auto &level : state.levels.values())
    if (level.quantity <= 0 || level.price.unit != instrument)
      return false;
  return true;
}

// Append one canonical field to a digest buffer in length-prefixed form, so two
// different projections cannot produce the same digest bytes.
void append_field(std::string &buffer, std::string_view value) {
  buffer += std::to_string(value.size());
  buffer += ':';
  buffer += value;
  buffer += ';';
}

// Append one integer field in minimal decimal spelling.
void append_field(std::string &buffer, long long value) {
  append_field(buffer, std::to_string(value));
}

// Build the canonical state projection digest of one instrument table.
//
// This is a named projection rather than object memory: it includes identity, versions,
// trading state, permissions, validity, synchronization, report baselines and the four
// sides with their knowledge flags, and deliberately excludes receive times and
// pointers so replay can reproduce it exactly.
ContentHash state_digest(const std::vector<InstrumentState> &instruments,
                         const contracts::ChannelCut &cut, std::uint64_t lineage) {
  std::string buffer;
  append_field(buffer, "atlas-md-receiver-state/1");
  append_field(buffer, static_cast<long long>(cut.channel.value()));
  append_field(buffer, static_cast<long long>(cut.epoch.value()));
  append_field(buffer, static_cast<long long>(cut.packet.value()));
  append_field(buffer, static_cast<long long>(cut.message_ordinal));
  append_field(buffer, static_cast<long long>(cut.event_ordinal));
  append_field(buffer, static_cast<long long>(lineage));
  for (const auto &instrument : instruments) {
    append_field(buffer, instrument.instrument.hex());
    append_field(buffer, static_cast<long long>(instrument.definition_version));
    // A never-updated baseline is spelled 0; a positive baseline is its own value.
    append_field(buffer, static_cast<long long>(
                             instrument.report_baseline ? instrument.report_baseline->value() : 0));
    append_field(buffer, static_cast<long long>(instrument.trading_state));
    append_field(buffer, static_cast<long long>(instrument.order_permission ? 1 : 0));
    append_field(buffer, static_cast<long long>(instrument.implication_permission ? 1 : 0));
    append_field(buffer, static_cast<long long>(instrument.validity));
    append_field(buffer, static_cast<long long>(instrument.synchronization));
    append_field(buffer, static_cast<long long>(instrument.explicit_version));
    append_field(buffer, static_cast<long long>(instrument.implied_version));
    for (const auto &side : instrument.sides) {
      append_field(buffer, static_cast<long long>(side.domain));
      append_field(buffer, static_cast<long long>(side.side));
      append_field(buffer, static_cast<long long>(side.depth_limit));
      append_field(buffer, static_cast<long long>(side.levels.size()));
      for (const auto &level : side.levels.values()) {
        append_field(buffer, static_cast<long long>(level.price.coefficient));
        append_field(buffer, static_cast<long long>(level.quantity));
      }
      append_field(buffer, side.tail_known_empty ? "KNOWN_EMPTY" : "UNKNOWN");
    }
    append_field(buffer, instrument.explicit_crossed || instrument.implied_crossed ? "1" : "0");
  }
  return sha256(buffer);
}

// Recompute one instrument's per-domain crossed flags.
//
// A cross is observable state, not an error: the best buy and best sell of the same
// domain may overlap and the store must neither repair nor hide it.
void refresh_crossed(InstrumentState &state) {
  const auto crossed = [&](contracts::BookDomain domain) {
    const auto &buy = state.sides[side_index(domain, Side::buy)];
    const auto &sell = state.sides[side_index(domain, Side::sell)];
    if (buy.levels.size() == 0 || sell.levels.size() == 0)
      return false;
    return buy.levels[0].price.coefficient >= sell.levels[0].price.coefficient;
  };
  state.explicit_crossed = crossed(contracts::BookDomain::explicit_book);
  state.implied_crossed = crossed(contracts::BookDomain::disseminated_implied);
}

} // namespace

// Return the stable spelling used in journals, evidence and tests.
const char *book_error_name(BookError error) noexcept {
  switch (error) {
  case BookError::none:
    return "NONE";
  case BookError::rank_absent:
    return "RANK_ABSENT";
  case BookError::rank_hole:
    return "RANK_HOLE";
  case BookError::side_order:
    return "SIDE_ORDER";
  case BookError::nonpositive_size:
    return "NONPOSITIVE_SIZE";
  case BookError::price_move_at_rank:
    return "PRICE_MOVE_AT_RANK";
  case BookError::price_mismatch:
    return "PRICE_MISMATCH";
  case BookError::depth:
    return "DEPTH";
  case BookError::unsupported_operation:
    return "UNSUPPORTED_OPERATION";
  case BookError::numeric:
    return "NUMERIC";
  case BookError::unknown_instrument:
    return "UNKNOWN_INSTRUMENT";
  case BookError::report_continuity:
    return "REPORT_CONTINUITY";
  case BookError::retention_exhausted:
    return "RETENTION_EXHAUSTED";
  case BookError::stale_transaction:
    return "STALE_TRANSACTION";
  }
  return "BOOK_UNKNOWN";
}

// Return the fixed index of one (domain, side) pair in `InstrumentState::sides`.
std::size_t side_index(contracts::BookDomain domain, Side side) noexcept {
  // EXPLICIT-BUY, EXPLICIT-SELL, DISSEMINATED_IMPLIED-BUY, DISSEMINATED_IMPLIED-SELL.
  const std::size_t domain_offset = domain == contracts::BookDomain::explicit_book ? 0 : 2;
  return domain_offset + (side == Side::buy ? 0 : 1);
}

// Construct a store for one owning incremental channel; see the header contract.
Result<std::unique_ptr<BookStore>, BookFault>
BookStore::create(Settings settings, std::vector<InstrumentAdmission> instruments) {
  using Failure = Result<std::unique_ptr<BookStore>, BookFault>;
  // At least two publishable generations are required so a reader can hold the
  // previous generation while the next one is published.
  if (settings.generations < 2 || settings.generations > 64)
    return Failure::failure(fault(BookError::retention_exhausted, "/limits/immutable_generations"));
  if (settings.leases == 0 || settings.leases > 256)
    return Failure::failure(fault(BookError::retention_exhausted, "/limits/reader_leases"));
  if (instruments.empty() || instruments.size() > 128)
    return Failure::failure(fault(BookError::depth, "/instruments"));

  auto store = std::unique_ptr<BookStore>(new BookStore());
  store->settings_ = settings;
  // The table is ordered by serialized InstrumentId so every projection, digest and
  // export has one deterministic order.
  std::sort(instruments.begin(), instruments.end(),
            [](const auto &a, const auto &b) { return a.instrument < b.instrument; });
  for (const auto &admission : instruments) {
    if (!admission.instrument.valid())
      return Failure::failure(fault(BookError::unknown_instrument, "/instruments/instrument_id"));
    if (admission.explicit_depth == 0 || admission.explicit_depth > kMaxBookLevels ||
        admission.implied_depth > kMaxBookLevels)
      return Failure::failure(fault(BookError::depth, "/instruments/depth", admission.instrument));
    InstrumentState state;
    state.instrument = admission.instrument;
    state.definition_version = admission.definition_version;
    // Every allowlisted instrument exists from the start, INVALID and UNSYNCHRONIZED:
    // an instrument absent from the table is a different fact from an empty one.
    for (const auto domain :
         {contracts::BookDomain::explicit_book, contracts::BookDomain::disseminated_implied})
      for (const auto side : {Side::buy, Side::sell}) {
        auto &slot = state.sides[side_index(domain, side)];
        slot.domain = domain;
        slot.side = side;
        slot.depth_limit = domain == contracts::BookDomain::explicit_book ? admission.explicit_depth
                                                                          : admission.implied_depth;
        // Before any baseline is established nothing beyond zero levels is proved.
        slot.tail_known_empty = false;
      }
    if (!store->index_.emplace(admission.instrument.bytes(), store->scratch_.size()).second)
      return Failure::failure(
          fault(BookError::unknown_instrument, "/instruments", admission.instrument));
    store->scratch_.push_back(std::move(state));
  }
  return store;
}

// Return the read-only scratch state of one instrument.
const InstrumentState *BookStore::state(InstrumentId instrument) const noexcept {
  const auto found = index_.find(instrument.bytes());
  return found == index_.end() ? nullptr : &scratch_[found->second];
}

// Begin the next lineage so versions from the previous lineage cannot revive.
Result<bool, BookFault> BookStore::advance_lineage() {
  // Counter exhaustion requests a stop rather than wrapping a lineage identity.
  if (lineage_epoch_ == UINT64_MAX)
    return Result<bool, BookFault>::failure(fault(BookError::numeric, "/lineage_epoch"));
  ++lineage_epoch_;
  return true;
}

// Replace the entire owner scope's report baselines.
Result<bool, BookFault>
BookStore::replace_baselines(const std::vector<std::pair<InstrumentId, std::uint32_t>> &baselines) {
  using Failure = Result<bool, BookFault>;
  // The supplied map must name every allowlisted instrument exactly once; omitting an
  // untouched instrument would silently keep a stale baseline.
  if (baselines.size() != scratch_.size())
    return Failure::failure(fault(BookError::report_continuity, "/native_report_baselines"));
  std::set<std::array<std::uint8_t, 16>> seen;
  for (const auto &[instrument, value] : baselines) {
    const auto found = index_.find(instrument.bytes());
    if (found == index_.end() || !seen.insert(instrument.bytes()).second)
      return Failure::failure(
          fault(BookError::unknown_instrument, "/native_report_baselines", instrument));
    auto &state = scratch_[found->second];
    if (value == 0) {
      // Zero is NEVER_UPDATED. Internally that is an absent baseline, never
      // InstrumentSeq(0), because an incremental report of zero is always invalid.
      state.report_baseline.reset();
    } else {
      auto sequence = InstrumentSeq::make(value);
      if (!sequence)
        return Failure::failure(
            fault(BookError::numeric, "/native_report_baselines/last_report_sequence", instrument));
      state.report_baseline = sequence.value();
    }
  }
  return true;
}

// Stage one complete event against the current generation.
Result<BookTransaction, BookFault> BookStore::stage(const StagedEvent &event) {
  using Failure = Result<BookTransaction, BookFault>;
  // Collect the post-state of exactly the touched instruments, keyed for lookup, so
  // each row sees the effect of the previous rows of the same event.
  std::map<std::array<std::uint8_t, 16>, InstrumentState> touched;
  const auto load = [&](InstrumentId instrument) -> InstrumentState * {
    const auto found = index_.find(instrument.bytes());
    if (found == index_.end())
      return nullptr;
    auto [slot, inserted] = touched.emplace(instrument.bytes(), scratch_[found->second]);
    (void)inserted;
    return &slot->second;
  };

  // Report continuity is checked for the whole event before any row is applied.
  //
  // For prior baseline r and n rows on one instrument the report set must be exactly
  // r+1..r+n with no repeat and no hole, so a reordered but contiguous set is accepted
  // and a hole or regression fails the event with no commit.
  //
  // A recovery installation is deliberately exempt from the r+1..r+n rule: a snapshot's
  // rows are covered state *at* the installed baseline rather than newly received
  // reports, so each row carries that instrument's own baseline sequence. Dropping rows
  // at or below the cut as covered state is the specification's installation rule, and
  // treating them as new reports would reject every correct installation. Replayed
  // successors after the cut are ordinary events and are checked normally.
  //
  // The set is every report number the event consumes for the instrument: book rows and
  // trade-summary rows together, because `RptSeq` is one per-instrument revision over
  // both (§6.4) and the publisher numbers a trade before the book rows it causes (trade
  // r+1, book r+2). Checking book rows alone refused every public trade event, and left a
  // trade-only event's numbers unchecked.
  std::map<std::array<std::uint8_t, 16>, std::vector<std::uint64_t>> reports;
  for (const auto &operation : event.operations) {
    const auto found = index_.find(operation.instrument.bytes());
    if (found == index_.end())
      return Failure::failure(
          fault(BookError::unknown_instrument, "/operations/instrument_id", operation.instrument));
    reports[operation.instrument.bytes()].push_back(operation.sequence.value());
  }
  // A recovery snapshot carries state, not trades: trade rows there would be history
  // presented as covered state, so they refuse the installation.
  if (event.recovery_installation && !event.trade_reports.empty())
    return Failure::failure(fault(BookError::report_continuity, "/trade_reports",
                                  event.trade_reports.front().instrument));
  for (const auto &trade : event.trade_reports) {
    if (!index_.contains(trade.instrument.bytes()))
      return Failure::failure(
          fault(BookError::unknown_instrument, "/trade_reports/instrument_id", trade.instrument));
    reports[trade.instrument.bytes()].push_back(trade.sequence.value());
  }
  for (auto &[key, numbers] : reports) {
    const auto &state = scratch_[index_.at(key)];
    const std::uint64_t baseline = state.report_baseline ? state.report_baseline->value() : 0;
    if (event.recovery_installation) {
      // Every installed row must name exactly its instrument's installed baseline; a
      // row at any other sequence is not the state at this cut.
      for (const auto number : numbers)
        if (number != baseline)
          return Failure::failure(fault(BookError::report_continuity, "/RptSeq", state.instrument,
                                        std::nullopt, std::nullopt, std::nullopt));
      continue;
    }
    std::sort(numbers.begin(), numbers.end());
    for (std::size_t i = 0; i < numbers.size(); ++i)
      if (numbers[i] != baseline + i + 1)
        return Failure::failure(fault(BookError::report_continuity, "/RptSeq", state.instrument,
                                      std::nullopt, std::nullopt, std::nullopt));
  }

  // Statuses are applied first, atomically at event commit.
  for (const auto &status : event.statuses) {
    if (status.scope.empty())
      // Unknown scope must fence the owning group, not silently apply to nothing.
      return Failure::failure(fault(BookError::unknown_instrument, "/statuses/scope"));
    for (const auto &instrument : status.scope) {
      auto *state = load(instrument);
      if (!state)
        return Failure::failure(
            fault(BookError::unknown_instrument, "/statuses/scope", instrument));
      // EXPIRED cannot reopen within the same immutable lifecycle.
      if (state->trading_state == TradingState::expired &&
          status.normalized != TradingState::expired)
        return Failure::failure(
            fault(BookError::unsupported_operation, "/statuses/normalized_state", instrument));
      const bool changed = state->trading_state != status.normalized ||
                           state->order_permission != status.order_permission ||
                           state->implication_permission != status.implication_permission;
      state->trading_state = status.normalized;
      state->raw_state = status.raw_state;
      state->halt_reason = status.halt_reason;
      // OPEN enables permissions only when the source status allows them; the catalog
      // and capability gates were already applied by the reducer. Every other state
      // disables both.
      const bool open = status.normalized == TradingState::open;
      state->order_permission = open && status.order_permission;
      state->implication_permission = open && status.implication_permission;
      if (changed) {
        // A state change is a view change in both domains, because actionability of
        // each domain depends on it. Last depth is preserved diagnostically.
        ++state->explicit_version;
        ++state->implied_version;
      }
    }
  }

  // Then instrument rows, in the order the reducer normalized them.
  for (const auto &operation : event.operations) {
    auto *state = load(operation.instrument);
    if (!state)
      return Failure::failure(
          fault(BookError::unknown_instrument, "/operations/instrument_id", operation.instrument));
    if (operation.domain == contracts::BookDomain::local_derived)
      // No native row populates the local-derived domain.
      return Failure::failure(fault(BookError::unsupported_operation, "/operations/domain",
                                    operation.instrument, operation.domain, operation.side));
    auto &side = state->sides[side_index(operation.domain, operation.side)];
    const auto refuse = [&](BookError error, const char *field) {
      return Failure::failure(fault(error, field, operation.instrument, operation.domain,
                                    operation.side, operation.rank));
    };
    // Every row must carry its own instrument's price key.
    if (operation.price && operation.price->unit != operation.instrument)
      return refuse(BookError::numeric, "/price/unit");

    switch (operation.action) {
    case contracts::BookOperation::insert_rank: {
      if (!operation.rank || !operation.price || !operation.quantity)
        return refuse(BookError::unsupported_operation, "/insert/fields");
      if (*operation.quantity <= 0)
        return refuse(BookError::nonpositive_size, "/insert/quantity");
      if (side.depth_limit == 0 || *operation.rank == 0 || *operation.rank > side.depth_limit)
        return refuse(BookError::depth, "/insert/rank");
      const std::size_t at = static_cast<std::size_t>(*operation.rank) - 1;
      // An insert beyond the first free position would leave an unexplained hole.
      if (at > side.levels.size())
        return refuse(BookError::rank_hole, "/insert/rank");
      BoundedVector<BookLevel, kMaxBookLevels> next;
      for (std::size_t i = 0; i < at; ++i)
        if (!next.try_push(side.levels[i]))
          return refuse(BookError::depth, "/insert/levels");
      if (!next.try_push(BookLevel{*operation.price, *operation.quantity}))
        return refuse(BookError::depth, "/insert/levels");
      // Deeper levels shift down; the deepest retained level drops when the side is
      // full, which makes the newly hidden tail unknown.
      bool dropped = false;
      for (std::size_t i = at; i < side.levels.size(); ++i) {
        if (next.size() == side.depth_limit) {
          dropped = true;
          break;
        }
        if (!next.try_push(side.levels[i]))
          return refuse(BookError::depth, "/insert/levels");
      }
      side.levels = next;
      if (dropped)
        side.tail_known_empty = false;
      break;
    }
    case contracts::BookOperation::change_rank: {
      if (!operation.rank || !operation.quantity)
        return refuse(BookError::unsupported_operation, "/change/fields");
      if (*operation.quantity <= 0)
        return refuse(BookError::nonpositive_size, "/change/quantity");
      if (*operation.rank == 0 || *operation.rank > side.levels.size())
        return refuse(BookError::rank_absent, "/change/rank");
      auto &level = side.levels[static_cast<std::size_t>(*operation.rank) - 1];
      // A present price must equal the level's price: a price move is delete plus
      // insert, never a change at the same rank.
      if (operation.price && operation.price->coefficient != level.price.coefficient)
        return refuse(BookError::price_move_at_rank, "/change/price");
      level.quantity = *operation.quantity;
      break;
    }
    case contracts::BookOperation::delete_rank: {
      if (!operation.rank)
        return refuse(BookError::unsupported_operation, "/delete/fields");
      if (*operation.rank == 0 || *operation.rank > side.levels.size())
        return refuse(BookError::rank_absent, "/delete/rank");
      const std::size_t at = static_cast<std::size_t>(*operation.rank) - 1;
      // A supplied nonnull old price must match; a nonnull old quantity is accepted as
      // metadata and does not control deletion.
      if (operation.price && operation.price->coefficient != side.levels[at].price.coefficient)
        return refuse(BookError::price_mismatch, "/delete/price");
      if (operation.quantity && *operation.quantity < 0)
        return refuse(BookError::numeric, "/delete/quantity");
      const bool was_capped = side.levels.size() == side.depth_limit;
      BoundedVector<BookLevel, kMaxBookLevels> next;
      for (std::size_t i = 0; i < side.levels.size(); ++i)
        if (i != at && !next.try_push(side.levels[i]))
          return refuse(BookError::depth, "/delete/levels");
      side.levels = next;
      // A newly exposed tail stays unknown when the side was depth capped; a fully
      // known shallow side keeps its proved known-empty suffix.
      if (was_capped)
        side.tail_known_empty = false;
      break;
    }
    case contracts::BookOperation::clear_side: {
      // Internal normalized clear is used by validated snapshot construction and the
      // legacy fixtures; it is not an additional native action code.
      side.levels = {};
      side.tail_known_empty = true;
      break;
    }
    case contracts::BookOperation::upsert_price: {
      // Snapshot rows are a full replacement grouped and sorted by declared rank, not
      // synthetic incremental insert reports.
      if (!operation.price || !operation.quantity)
        return refuse(BookError::unsupported_operation, "/upsert/fields");
      if (*operation.quantity <= 0)
        return refuse(BookError::nonpositive_size, "/upsert/quantity");
      if (side.levels.size() >= side.depth_limit)
        return refuse(BookError::depth, "/upsert/levels");
      if (!side.levels.try_push(BookLevel{*operation.price, *operation.quantity}))
        return refuse(BookError::depth, "/upsert/levels");
      break;
    }
    case contracts::BookOperation::delete_price:
    case contracts::BookOperation::delete_from_rank:
      // Neither is produced by this native subset; admitting them silently would make
      // a normalized operation look like a native capability.
      return refuse(BookError::unsupported_operation, "/operations/action");
    }

    // Validate the staged side again after the operation: ordering, positive
    // quantities and the correct instrument key must all still hold.
    if (!strictly_ordered(side))
      return refuse(BookError::side_order, "/levels/order");
    if (!levels_well_formed(side, operation.instrument))
      return refuse(BookError::numeric, "/levels");
    if (side.levels.size() > side.depth_limit)
      return refuse(BookError::depth, "/levels/depth_limit");
    // The row changed its own domain's content, so that domain's view version advances.
    if (operation.domain == contracts::BookDomain::explicit_book)
      ++state->explicit_version;
    else
      ++state->implied_version;
  }

  // Advance the report baselines this event establishes. Status-only instruments are
  // absent from `instrument_cuts` and are never assigned a fake revision.
  for (const auto &cut : event.instrument_cuts) {
    auto *state = load(cut.instrument);
    if (!state)
      return Failure::failure(
          fault(BookError::unknown_instrument, "/instrument_cuts", cut.instrument));
    const std::uint64_t baseline = state->report_baseline ? state->report_baseline->value() : 0;
    // A cut may only advance a baseline; a regression is a failure even when the
    // underlying prices happen to agree.
    if (cut.sequence.value() <= baseline)
      return Failure::failure(
          fault(BookError::report_continuity, "/instrument_cuts/sequence", cut.instrument));
    // Outside an installation the cut must be exactly the last number of the contiguous
    // set checked above (baseline + n), so a baseline can never move past a number no
    // row of this event consumed.
    if (!event.recovery_installation) {
      const auto found = reports.find(cut.instrument.bytes());
      if (found == reports.end() || cut.sequence.value() != baseline + found->second.size())
        return Failure::failure(
            fault(BookError::report_continuity, "/instrument_cuts/sequence", cut.instrument));
    }
    state->report_baseline = cut.sequence;
  }
  // Conversely every instrument that consumed report numbers must advance its baseline
  // to their end, or the next event would be checked against a stale baseline.
  if (!event.recovery_installation)
    for (const auto &[key, numbers] : reports) {
      (void)numbers;
      const bool advanced = std::any_of(
          event.instrument_cuts.begin(), event.instrument_cuts.end(),
          [&key](const contracts::InstrumentCut &cut) { return cut.instrument.bytes() == key; });
      if (!advanced)
        return Failure::failure(fault(BookError::report_continuity, "/instrument_cuts",
                                      scratch_[index_.at(key)].instrument));
    }

  BookTransaction transaction;
  transaction.cut_ = event.cut;
  transaction.staged_against_ = generation_counter_;
  transaction.recovery_installation_ = event.recovery_installation;
  for (auto &[key, state] : touched) {
    (void)key;
    refresh_crossed(state);
    transaction.changed_.push_back(state);
  }
  return transaction;
}

// Publish a staged transaction as one immutable generation.
Result<std::shared_ptr<const MarketGeneration>, BookFault>
BookStore::commit(BookTransaction transaction, CoreSeq core_sequence,
                  contracts::ClockStamp commit_stamp, bool restore_availability) {
  using Failure = Result<std::shared_ptr<const MarketGeneration>, BookFault>;
  // While a recovery installation is open the scratch table is a candidate, not
  // published state; publishing from it would expose a provisional snapshot.
  if (recovery_backup_)
    return Failure::failure(fault(BookError::stale_transaction, "/recovery_open"));
  // A transaction staged against a superseded generation is refused rather than
  // applied out of order.
  if (transaction.staged_against_ != generation_counter_)
    return Failure::failure(fault(BookError::stale_transaction, "/transaction"));
  // Retention exhaustion prevents the next publication instead of evicting a
  // generation a reader may still hold.
  if (retained_.size() >= settings_.generations) {
    // Drop only generations no reader holds any more, oldest first; `use_count` of one
    // means this store is the sole owner.
    const auto removable =
        std::remove_if(retained_.begin(), retained_.end(),
                       [this](const std::shared_ptr<const MarketGeneration> &generation) {
                         return generation != current_ && generation.use_count() == 1;
                       });
    retained_.erase(removable, retained_.end());
    if (retained_.size() >= settings_.generations)
      return Failure::failure(fault(BookError::retention_exhausted, "/immutable_generations"));
  }
  if (generation_counter_ == UINT64_MAX)
    return Failure::failure(fault(BookError::numeric, "/generation_counter"));

  // A recovery installation begins a new lineage before the generation is built, so
  // the published lineage epoch is the new one.
  if (transaction.recovery_installation_) {
    auto advanced = advance_lineage();
    if (!advanced)
      return Failure::failure(advanced.error());
  }

  // Apply the transaction to the scratch table only now that every check has passed.
  // Every index is resolved before anything is written, so an unknown instrument
  // cannot leave the table half updated.
  std::set<std::size_t> touched;
  for (const auto &state : transaction.changed_) {
    const auto found = index_.find(state.instrument.bytes());
    if (found == index_.end())
      return Failure::failure(
          fault(BookError::unknown_instrument, "/transaction", state.instrument));
    touched.insert(found->second);
  }
  for (const auto &state : transaction.changed_)
    scratch_[index_.at(state.instrument.bytes())] = state;
  if (restore_availability) {
    // Availability returns for the whole owner at once, inside this same generation.
    // An instrument whose validity or synchronization changes gets new view versions
    // in both domains, because a reader holding the old version must see the change.
    // Trading permissions are deliberately untouched: VALID/LIVE describes the data,
    // not whether the market is open.
    for (std::size_t i = 0; i < scratch_.size(); ++i) {
      auto &state = scratch_[i];
      if (state.validity == contracts::Validity::valid &&
          state.synchronization == contracts::SynchronizationState::live)
        continue;
      state.validity = contracts::Validity::valid;
      state.synchronization = contracts::SynchronizationState::live;
      ++state.explicit_version;
      ++state.implied_version;
      touched.insert(i);
    }
  }
  // The published change set is the post-commit state of every touched instrument, in
  // table order, so view references carry the versions readers will actually lease.
  transaction.changed_.clear();
  for (const auto index : touched)
    transaction.changed_.push_back(scratch_[index]);

  auto generation = std::make_shared<MarketGeneration>();
  generation->run = settings_.run;
  generation->config = settings_.config;
  generation->config_hash = settings_.config_hash;
  generation->catalog = settings_.catalog;
  generation->channel = settings_.channel;
  generation->epoch = settings_.epoch;
  generation->cut = transaction.cut_;
  generation->lineage_epoch = lineage_epoch_;
  generation->core_sequence = core_sequence;
  generation->commit_stamp = commit_stamp;
  generation->instruments = scratch_;
  // Only the changed instruments' views are referenced; readers lease the whole table
  // but refresh only what changed.
  for (const auto &state : transaction.changed_)
    for (const auto domain :
         {contracts::BookDomain::explicit_book, contracts::BookDomain::disseminated_implied}) {
      const auto &side = state.sides[side_index(domain, Side::buy)];
      contracts::BookViewRef view;
      view.instrument = state.instrument;
      view.domain = domain;
      view.catalog = settings_.catalog.catalog;
      view.lineage_epoch = lineage_epoch_;
      view.version = domain == contracts::BookDomain::explicit_book ? state.explicit_version
                                                                    : state.implied_version;
      view.cut = transaction.cut_;
      view.known_depth = static_cast<std::uint16_t>(side.levels.size());
      view.validity = state.validity;
      // Coverage records whether the absence beyond retained depth is proved.
      view.coverage.status =
          side.tail_known_empty ? contracts::Coverage::complete : contracts::Coverage::partial;
      view.coverage.scope = "NATIVE_RETAINED_DEPTH";
      view.coverage.searched_levels = static_cast<std::uint32_t>(side.levels.size());
      generation->changed_views.push_back(view);
    }
  // Channel validity and synchronization come from the aggregate instrument state: a
  // generation is actionable only when every instrument is LIVE and VALID.
  generation->validity = contracts::Validity::valid;
  generation->synchronization = contracts::SynchronizationState::live;
  for (const auto &state : scratch_) {
    if (state.validity != contracts::Validity::valid)
      generation->validity = state.validity == contracts::Validity::invalid
                                 ? contracts::Validity::invalid
                                 : contracts::Validity::stale;
    if (state.synchronization != contracts::SynchronizationState::live)
      generation->synchronization = state.synchronization;
  }
  generation->available = generation->validity == contracts::Validity::valid &&
                          generation->synchronization == contracts::SynchronizationState::live;
  generation->state_digest = state_digest(scratch_, transaction.cut_, lineage_epoch_);

  ++generation_counter_;
  current_ = generation;
  retained_.push_back(generation);
  // A successful publication supersedes any fence: the new generation carries its own
  // validity, which already reflects the withdrawal the fence stood in for.
  fenced_ = false;
  return std::shared_ptr<const MarketGeneration>(generation);
}

// Latch the owner unavailable in place; see the header.
void BookStore::fence(contracts::Validity validity,
                      contracts::SynchronizationState synchronization) noexcept {
  fenced_ = true;
  fence_validity_ = validity;
  fence_synchronization_ = synchronization;
}

// Withdraw availability for a scope and publish the invalidation.
Result<std::shared_ptr<const MarketGeneration>, BookFault>
BookStore::invalidate(const std::vector<InstrumentId> &scope, contracts::Validity validity,
                      contracts::SynchronizationState synchronization, CoreSeq core_sequence,
                      contracts::ClockStamp commit_stamp) {
  using Failure = Result<std::shared_ptr<const MarketGeneration>, BookFault>;
  // The reducer aborts an open recovery before it invalidates; an invalidation that
  // arrived while one was open would otherwise be mixed into the candidate table.
  if (recovery_backup_)
    return Failure::failure(fault(BookError::stale_transaction, "/recovery_open"));
  // Every named instrument is resolved before any state changes, so an unknown
  // identity refuses the invalidation without leaving part of the scope withdrawn.
  for (const auto &instrument : scope)
    if (!index_.contains(instrument.bytes()))
      return Failure::failure(fault(BookError::unknown_instrument, "/scope", instrument));
  // An empty scope invalidates the whole owning channel, which is the conservative
  // outcome whenever a fault's instrument scope is unknown.
  if (scope.empty()) {
    for (auto &state : scratch_) {
      state.validity = validity;
      state.synchronization = synchronization;
      // Last depth is preserved diagnostically; only availability is withdrawn.
      ++state.explicit_version;
      ++state.implied_version;
    }
  } else {
    for (const auto &instrument : scope) {
      const auto found = index_.find(instrument.bytes());
      if (found == index_.end())
        return Failure::failure(fault(BookError::unknown_instrument, "/scope", instrument));
      auto &state = scratch_[found->second];
      state.validity = validity;
      state.synchronization = synchronization;
      ++state.explicit_version;
      ++state.implied_version;
    }
  }
  // An invalidation publishes the previous diagnostic cut: it establishes no new cut.
  BookTransaction transaction;
  transaction.cut_ = current_ ? current_->cut : contracts::ChannelCut{};
  transaction.staged_against_ = generation_counter_;
  for (const auto &instrument : scope) {
    const auto found = index_.find(instrument.bytes());
    if (found != index_.end())
      transaction.changed_.push_back(scratch_[found->second]);
  }
  if (scope.empty())
    transaction.changed_ = scratch_;
  auto published = commit(std::move(transaction), core_sequence, commit_stamp);
  // A withdrawal must never be lost. When the generation cannot be published (retention
  // or leases exhausted), the fence latches the owner unavailable in place and the
  // failure is still returned so the caller can follow the stop/recovery policy. The
  // scratch rows already carry the withdrawn state for the next publication.
  if (!published)
    fence(validity, synchronization);
  return published;
}

// Begin one recovery installation over a private copy of the table; see the header.
Result<bool, BookFault>
BookStore::begin_recovery(const StagedEvent &snapshot,
                          const std::vector<std::pair<InstrumentId, std::uint32_t>> &baselines) {
  using Failure = Result<bool, BookFault>;
  if (recovery_backup_)
    return Failure::failure(fault(BookError::stale_transaction, "/recovery_open"));
  if (!snapshot.recovery_installation)
    return Failure::failure(fault(BookError::unsupported_operation, "/recovery_installation"));
  recovery_backup_ = scratch_;
  // Every early return below restores the pre-recovery table first, so the caller
  // never has to know how far the replacement got.
  const auto refuse = [this](BookFault failure) {
    scratch_ = std::move(*recovery_backup_);
    recovery_backup_.reset();
    return Failure::failure(std::move(failure));
  };
  auto replaced = replace_baselines(baselines);
  if (!replaced)
    return refuse(replaced.error());
  // Full-scope replacement: every side of every allowlisted instrument starts empty at
  // the cut, including instruments and sides the snapshot does not mention. This is
  // what removes liquidity that a nonempty side had before and the snapshot no longer
  // shows. Snapshot rows below re-populate exactly what the cut contains.
  for (auto &state : scratch_)
    for (auto &side : state.sides)
      side.levels = {};
  auto staged = stage(snapshot);
  if (!staged)
    return refuse(staged.error());
  for (const auto &state : staged.value().changed())
    scratch_[index_.at(state.instrument.bytes())] = state;
  for (auto &state : scratch_) {
    for (auto &side : state.sides)
      // A complete snapshot proves a side's absence beyond its rows only when the rows
      // did not reach the retained depth: a full side may hide deeper levels, and a
      // side with no retained depth proves nothing at all.
      side.tail_known_empty = side.levels.size() < side.depth_limit;
    refresh_crossed(state);
  }
  return true;
}

// Apply one staged successor event to the recovery copy without publishing it.
Result<bool, BookFault> BookStore::apply_scratch(BookTransaction transaction) {
  using Failure = Result<bool, BookFault>;
  if (!recovery_backup_)
    return Failure::failure(fault(BookError::stale_transaction, "/recovery_closed"));
  for (const auto &state : transaction.changed_)
    if (!index_.contains(state.instrument.bytes()))
      return Failure::failure(
          fault(BookError::unknown_instrument, "/transaction", state.instrument));
  for (const auto &state : transaction.changed_)
    scratch_[index_.at(state.instrument.bytes())] = state;
  return true;
}

// Publish the recovery copy as one generation under a new lineage; see the header.
Result<std::shared_ptr<const MarketGeneration>, BookFault>
BookStore::finish_recovery(const contracts::ChannelCut &final_cut, CoreSeq core_sequence,
                           contracts::ClockStamp commit_stamp, bool available,
                           const std::vector<InstrumentId> &quarantined) {
  using Failure = Result<std::shared_ptr<const MarketGeneration>, BookFault>;
  if (!recovery_backup_)
    return Failure::failure(fault(BookError::stale_transaction, "/recovery_closed"));
  auto backup = std::move(*recovery_backup_);
  recovery_backup_.reset();
  const auto lineage = lineage_epoch_;
  // Every instrument gets its post-installation state in the installing generation
  // itself: VALID/LIVE when every owner gate passes, otherwise STALE/SNAPSHOT_PENDING
  // (coherent but not actionable), and INVALID for a quarantined instrument. View
  // versions advance in both domains because content, state or validity changed
  // relative to whatever a reader last leased, and the new lineage makes any version
  // from the old lineage unrecognisable.
  for (auto &state : scratch_) {
    const bool barred = std::any_of(quarantined.begin(), quarantined.end(),
                                    [&](const InstrumentId &id) { return id == state.instrument; });
    if (barred) {
      state.validity = contracts::Validity::invalid;
      state.synchronization = contracts::SynchronizationState::unsynchronized;
    } else if (available) {
      state.validity = contracts::Validity::valid;
      state.synchronization = contracts::SynchronizationState::live;
    } else {
      state.validity = contracts::Validity::stale;
      state.synchronization = contracts::SynchronizationState::snapshot_pending;
    }
    ++state.explicit_version;
    ++state.implied_version;
  }
  BookTransaction transaction;
  transaction.cut_ = final_cut;
  transaction.staged_against_ = generation_counter_;
  transaction.recovery_installation_ = true;
  transaction.changed_ = scratch_;
  auto published = commit(std::move(transaction), core_sequence, commit_stamp);
  if (!published) {
    // The publication was refused, so the installation never happened: the table and
    // lineage return to their pre-recovery values.
    scratch_ = std::move(backup);
    lineage_epoch_ = lineage;
    return Failure::failure(published.error());
  }
  return published;
}

// Discard the recovery copy and restore the table exactly as it was before.
void BookStore::abort_recovery() noexcept {
  if (!recovery_backup_)
    return;
  scratch_ = std::move(*recovery_backup_);
  recovery_backup_.reset();
}

} // namespace atlas::market_data
