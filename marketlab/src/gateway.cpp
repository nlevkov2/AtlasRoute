// LAB gateway owner: sequence admission, retained reports and economic publication.
// V2 financial preflight stages matching/book changes and account arithmetic before
// any accepted-order, ledger or public-book mutation. Rejections preserve earlier
// committed events and never reinterpret futures entry notional as cash settlement.
#include "marketlab/gateway.hpp"

#include "marketlab/digest.hpp"
#include "marketlab/lab_segments.hpp"

#include <algorithm>
#include <atlas/contracts/financial.hpp>
#include <stdexcept>

namespace marketlab {

namespace wire = atlas::wire;
using wire::ReasonCode;

namespace {
constexpr std::int64_t kNs = 1'000'000'000;
constexpr std::size_t kHeaderBytes = 44;
constexpr std::size_t kSnapshotChunk = 60'000;
static_assert(wire::kRecoverySnapshotBytes / kSnapshotChunk < wire::kRecoverySnapshotChunks);

// Hash exact encoded bytes without applying semantic JSON normalization.
wire::Hash hash_of(std::span<const std::uint8_t> bytes) {
  return atlas::sha256({reinterpret_cast<const char *>(bytes.data()), bytes.size()}).bytes;
}

// Require complete codec output; serialization failure cannot become a successful report.
template <class T, class E> T must(atlas::Result<T, E> r, const char *what) {
  if (!r)
    throw std::logic_error(what);
  return r.value();
}

// Request IDs are transport identities; the order semantics exclude them.
bool same_order(const wire::NewOrder &a, const wire::NewOrder &b) {
  return a.instrument_id == b.instrument_id && a.catalog_epoch == b.catalog_epoch &&
         a.definition_version == b.definition_version && a.side == b.side &&
         a.order_type == b.order_type && a.tif == b.tif && a.quantity == b.quantity &&
         a.limit_price == b.limit_price;
}

// Convert a closed wire reason/stage enum to its declared numeric tag.
constexpr auto code(auto value) { return static_cast<std::uint16_t>(value); }

// Why a command was refused, or empty when the replies are reports.
std::string refusal(const Frames &replies) {
  const auto d = wire::decode_gateway(replies.front());
  const auto *r = d ? std::get_if<wire::Reject>(&d.frame->payload) : nullptr;
  return r ? r->detail.value : std::string{};
}
} // namespace

// Pin command rate and burst capacity in integer nanosecond token units.
Gateway::TokenBucket::TokenBucket(std::int64_t per_second, std::int64_t burst)
    : per_second_(per_second), burst_(burst), nano_tokens_(burst * kNs) {
  if (per_second <= 0 || burst <= 0)
    throw std::invalid_argument("TokenBucket: rate and burst must be positive");
}

// Spend an admitted integer token credit at monotonic owner time.
bool Gateway::TokenBucket::take(SimTime now) {
  if (now > last_) {
    const std::int64_t cap = burst_ * kNs;
    // Clamp elapsed time first so the multiply cannot overflow on long idle gaps.
    const std::int64_t elapsed = std::min<std::int64_t>(now - last_, cap / per_second_ + 1);
    nano_tokens_ = std::min(cap, nano_tokens_ + elapsed * per_second_);
    last_ = now;
  }
  if (nano_tokens_ < kNs)
    return false;
  nano_tokens_ -= kNs;
  return true;
}

// Pin session identities, retained account ownership and bounded command credits.
Gateway::Gateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                 std::shared_ptr<Account> account, std::string_view capabilities)
    : config_(std::move(config)), catalog_(std::move(catalog)), account_(std::move(account)),
      capabilities_(capabilities),
      new_order_credits_(config_.limits.new_rate, config_.limits.new_burst),
      control_credits_(config_.limits.control_rate, config_.limits.control_burst) {
  if (!catalog_ || !account_ || config_.endpoint == 0 || config_.producer_prefix == 0 ||
      config_.limits.heartbeat_interval_ns == 0 || config_.limits.missed_intervals == 0 ||
      config_.limits.retained_reports == 0 || config_.limits.replay_max_records == 0 ||
      config_.recovery_bytes > wire::kRecoverySnapshotBytes)
    throw std::invalid_argument("GatewayConfig: missing catalog, identity or limits");
  if (catalog_->definitions().contract_version == 2)
    account_->use_version_two(config_.recovery_bytes);
}

// Allocate a nonreused producer-scoped identity or refuse exhausted counter space.
wire::Id Gateway::next_id() {
  // Run-wide uniqueness across endpoints sharing the market prefix: endpoint in the top byte.
  const std::uint64_t counter = (static_cast<std::uint64_t>(config_.endpoint) << 56) | next_id_++;
  return must(atlas::CommandId::generated(config_.producer_prefix, counter), "ID space").bytes();
}

// Encode and retain one sequenced logical report before transport delivery.
std::vector<std::uint8_t> Gateway::send(wire::GatewayPayload payload) {
  const bool ready = std::holds_alternative<wire::SessionReady>(payload);
  const auto type = static_cast<std::uint16_t>(payload.index() + 1);
  const wire::GatewayFrame frame{config_.run_id, 1, ready ? 0 : ++last_outbound_, config_.endpoint,
                                 std::move(payload)};
  auto bytes = must(wire::encode(frame), "gateway produced an invalid frame");
  digest_ = chain(digest_, bytes);
  // Reports. Replay batches and account snapshots are answered afresh, never replayed.
  if (type >= 8 && type != 12 && type != 20) {
    last_report_ = last_outbound_;
    retained_.push_back(
        {last_outbound_,
         type,
         {{bytes.begin() + static_cast<std::ptrdiff_t>(kHeaderBytes), bytes.end()}}});
    if (retained_.size() > config_.limits.retained_reports) {
      evicted_through_ = retained_.front().wire_sequence;
      retained_.pop_front();
    }
  }
  last_send_ = now_;
  return bytes;
}

// Encode a bounded typed command rejection without matching or posting economics.
std::vector<std::uint8_t> Gateway::reject(ReasonCode reason, std::string detail,
                                          std::uint64_t command_seq,
                                          std::optional<wire::Id> request,
                                          std::optional<wire::Id> child) {
  return send(wire::Reject{request, child, command_seq, code(reason), {std::move(detail)}});
}

// Refuse startup identity/configuration mismatch before session readiness.
std::vector<std::uint8_t> Gateway::refuse_handshake(ReasonCode reason, std::string detail,
                                                    std::uint64_t epoch) {
  must_close_ = true;
  auto bytes = must(
      wire::encode(wire::GatewayFrame{config_.run_id, epoch, 0, config_.endpoint,
                                      wire::Reject{{}, {}, {}, code(reason), {std::move(detail)}}}),
      "handshake reject");
  digest_ = chain(digest_, bytes);
  return bytes;
}

// Compute the catalog fee at historical cumulative quantity with exact rounding.
std::int64_t Gateway::cumulative_fee(const atlas::InstrumentSpec &spec,
                                     std::uint64_t quantity) const {
  if (quantity == 0)
    return 0;
  const auto &fees = catalog_->definitions().fees;
  const auto f = std::find_if(fees.begin(), fees.end(),
                              [&](const auto &p) { return p.id == spec.admission.fee_policy; });
  if (f == fees.end())
    throw std::logic_error("catalog fee policy missing");
  const auto lots =
      must(atlas::multiply(
               must(atlas::Rational::make(static_cast<std::int64_t>(quantity)), "fee quantity"),
               spec.quantity.step), // shares, for a share-step quantity
           "fee quantity");
  const auto raw = std::max(f->minimum, must(atlas::multiply(f->per_unit, lots), "fee overflow"));
  const auto scale = must(atlas::from_scaled(1, f->posting_scale), "fee scale");
  return must(atlas::to_scaled_exact(
                  must(atlas::round_to_step(raw, scale, f->rounding), "fee rounding"), 8),
              "fee representation");
}

// Serialize retained native lifecycle/history separately from corrected economics.
std::vector<std::uint8_t> Gateway::order_report(const ClientOrder &o,
                                                std::optional<std::uint64_t> command_seq,
                                                std::optional<wire::Id> request) {
  return send(
      wire::OrderReport{next_id(), o.request.child_id, request, command_seq, o.state, o.fence});
}

// Resolve the immutable catalog settlement reference in exact whole quote units.
atlas::Rational SegmentGateway::anchor_price(const atlas::InstrumentSpec &leg) const {
  // Catalog policy LAST_TRADE_MIDPOINT_FROZEN_REFERENCE.
  const OrderBook &book = engine_.book(local_id(leg.id));
  const unsigned scale = leg.pricing.scale;
  if (book.last_trade())
    return must(atlas::from_scaled(*book.last_trade(), scale), "last trade");
  if (book.best_bid() && book.best_ask())
    return must(
        atlas::divide(must(atlas::from_scaled(*book.best_bid() + *book.best_ask(), scale), "mid"),
                      must(atlas::Rational::make(2), "two")),
        "mid");
  return must(atlas::from_scaled(reference_price(*catalog_, leg), scale), "reference");
}

// Propose exact frozen-reference direct allocations under the bound catalog rule.
std::vector<atlas::Rational> SegmentGateway::direct_leg_prices(const atlas::InstrumentSpec &spec,
                                                               const atlas::Rational &price) const {
  const auto &data = catalog_->definitions();
  const auto policy = std::find_if(data.allocations.begin(), data.allocations.end(),
                                   [&](const auto &p) { return p.id == spec.direct_allocation; });
  const auto quote = std::find_if(data.quotes.begin(), data.quotes.end(),
                                  [&](const auto &q) { return q.id == spec.quote_policy; });
  if (policy == data.allocations.end() || quote == data.quotes.end())
    throw std::logic_error("catalog quote or allocation policy missing");
  const std::size_t n = spec.legs.size();
  // SA direct keeps its tag rule (every leg at the strategy price) in v2 too: its v2 policies
  // say EXISTING_TAG_RULE, and solving the last leg would move it off the quote.
  if (policy->tag == atlas::AllocationTag::sa_direct)
    return std::vector(n, price);
  if (policy->tag == atlas::AllocationTag::grouped) {
    // GD (LAB, spec §9.4): every group but the first at its fair reference, the average of its
    // legs' anchors; the first solved from the signed identity; a group's price on each of its
    // legs, inside that leg's premium bounds.
    const auto *grouped = std::get_if<atlas::GroupedQuote>(&quote->parameters);
    if (!grouped || grouped->groups.empty())
      throw std::logic_error("grouped allocation needs a grouped quote");
    const auto share = [&](const atlas::DefinitionGroup &g) { // of the group price in the quote
      return must(atlas::divide(must(atlas::Rational::make(
                                         g.sign * static_cast<std::int64_t>(g.leg_ordinals.size())),
                                     "group"),
                                g.divisor),
                  "group");
    };
    std::vector<atlas::Rational> prices(n);
    auto rest = price;
    for (std::size_t k = grouped->groups.size(); k-- > 0;) {
      const auto &group = grouped->groups[k];
      atlas::Rational value;
      if (k == 0) {
        value = must(atlas::divide(rest, share(group)), "group price");
      } else {
        for (const auto ordinal : group.leg_ordinals)
          value = must(
              atlas::add(value, anchor_price(*catalog_->find(spec.legs.at(ordinal).instrument))),
              "group reference");
        value = must(atlas::divide(value, must(atlas::Rational::make(static_cast<std::int64_t>(
                                                   group.leg_ordinals.size())),
                                               "group")),
                     "group reference");
        rest = must(atlas::subtract(rest, must(atlas::multiply(value, share(group)), "group")),
                    "group");
      }
      for (const auto ordinal : group.leg_ordinals) {
        const auto &pricing = catalog_->find(spec.legs.at(ordinal).instrument)->pricing;
        if ((pricing.lower && value < *pricing.lower) || (pricing.upper && value > *pricing.upper))
          throw std::runtime_error("ALLOCATION_BOUNDS: group premium");
        prices[ordinal] = value;
      }
    }
    return prices;
  }
  if (catalog_->definitions().contract_version == 2 && n) {
    const atlas::AffineQuote *affine = std::get_if<atlas::AffineQuote>(&quote->parameters);
    const auto *relative = std::get_if<atlas::SettlementRelativeQuote>(&quote->parameters);
    const auto *mixed = std::get_if<atlas::MixedTickQuote>(&quote->parameters);
    const auto *average = std::get_if<atlas::AverageQuote>(&quote->parameters);
    if (relative)
      affine = &relative->affine;
    if (mixed)
      affine = &mixed->affine;
    if (affine || average) {
      std::vector<atlas::Rational> anchors, weights;
      for (const auto &leg : spec.legs) {
        const auto *leaf = catalog_->find(leg.instrument);
        const bool frozen =
            policy->leg_price_rule == atlas::LegPriceRule::equal_shift_frozen ||
            policy->leg_price_rule == atlas::LegPriceRule::anchor_all_but_last_frozen;
        if (frozen) {
          const auto reference =
              std::find_if(data.anchors.begin(), data.anchors.end(),
                           [&](const auto &a) { return a.id == leaf->admission.settlement; });
          if (reference == data.anchors.end())
            throw std::runtime_error("ALLOCATION_ECONOMICS: missing frozen settlement");
          anchors.push_back(reference->value);
        } else
          anchors.push_back(anchor_price(*leaf));
        if (average)
          weights.push_back(atlas::Rational::make(1).value());
        else {
          const auto at = std::find(affine->sources.begin(), affine->sources.end(), leg.instrument);
          if (at == affine->sources.end())
            throw std::runtime_error("ALLOCATION_ECONOMICS: missing source weight");
          weights.push_back(
              affine->weights.at(static_cast<std::size_t>(at - affine->sources.begin())));
        }
      }
      const auto constant = affine ? affine->constant : atlas::Rational{};
      const auto divisor = affine ? affine->divisor : average->divisor;
      auto prices =
          policy->leg_price_rule == atlas::LegPriceRule::equal_shift_frozen
              ? atlas::contracts::allocate_equal_shift(price, constant, divisor, weights, anchors,
                                                       relative != nullptr)
              : atlas::contracts::allocate_affine_last(price, constant, divisor, weights, anchors);
      if (!prices)
        throw std::runtime_error(std::string("ALLOCATION_ECONOMICS: ") +
                                 atlas::numeric_error_name(prices.error()));
      return prices.value();
    }
  }

  const auto add = [](const atlas::Rational &a, const atlas::Rational &b) {
    return must(atlas::add(a, b), "leg price");
  };
  const auto anchor = [&](const atlas::ReferenceId &id) {
    const auto a = std::find_if(data.anchors.begin(), data.anchors.end(),
                                [&](const auto &x) { return x.id == id; });
    if (a == data.anchors.end())
      throw std::logic_error("catalog settlement anchor missing");
    return a->value;
  };
  const auto settlement = [&](const atlas::DefinitionLeg &leg) {
    return anchor(catalog_->find(leg.instrument)->admission.settlement);
  };
  std::vector<atlas::Rational> prices;
  const auto *relative = std::get_if<atlas::SettlementRelativeQuote>(&quote->parameters);
  if (policy->tag == atlas::AllocationTag::fs_settlement ||
      (policy->tag == atlas::AllocationTag::settlement_relative && relative)) {
    // Frozen settlements, all moved by the same amount. FS: so that they average to the trade
    // price. Settlement-relative (LAB reading): the strategy's own anchor is its quote when every
    // leg is at settlement, and weights over the divisor turn the legs' moves into its move.
    atlas::Rational sum, weights;
    for (const auto &leg : spec.legs) {
      prices.push_back(settlement(leg));
      sum = add(sum, prices.back());
    }
    const auto count = must(atlas::Rational::make(static_cast<std::int64_t>(n)), "strip leg count");
    auto shift = must(atlas::subtract(price, must(atlas::divide(sum, count), "average")), "shift");
    if (relative) {
      shift = price;
      for (const auto &id : relative->anchors)
        shift = must(atlas::subtract(shift, anchor(id)), "shift");
      for (const auto &w : relative->affine.weights)
        weights = add(weights, w);
      shift = must(
          atlas::divide(must(atlas::multiply(shift, relative->affine.divisor), "shift"), weights),
          "shift");
    }
    for (auto &p : prices)
      p = add(p, shift);
    return prices;
  }
  const auto *affine = std::get_if<atlas::AffineQuote>(&quote->parameters);
  const auto *average = std::get_if<atlas::AverageQuote>(&quote->parameters);
  const auto *mixed = std::get_if<atlas::MixedTickQuote>(&quote->parameters);
  if (mixed)
    affine = &mixed->affine;
  if (policy->tag !=
          (mixed ? atlas::AllocationTag::mixed_tick : atlas::AllocationTag::signed_legs) ||
      (!affine && !average))
    throw std::logic_error("direct allocation policy not supported");
  // Anchor every leg but the last and solve the quote identity for that one. Mixed-tick strategies
  // have no last-trade fallback (spec §8.4), so their anchors are the frozen settlements (LAB).
  const auto weight = [&](const atlas::InstrumentId &leg) {
    if (average)
      return atlas::Rational::make(1).value();
    const auto at = std::find(affine->sources.begin(), affine->sources.end(), leg);
    return affine->weights.at(static_cast<std::size_t>(at - affine->sources.begin()));
  };
  auto rest = must(atlas::multiply(price, average ? average->divisor : affine->divisor), "quote");
  for (std::size_t k = 0; k + 1 < n; ++k) {
    prices.push_back(mixed ? settlement(spec.legs[k])
                           : anchor_price(*catalog_->find(spec.legs[k].instrument)));
    rest = must(atlas::subtract(
                    rest, must(atlas::multiply(prices[k], weight(spec.legs[k].instrument)), "leg")),
                "leg");
  }
  prices.push_back(must(atlas::divide(rest, weight(spec.legs[n - 1].instrument)), "leg"));
  return prices;
}

// Build complete postings and nonposting representations without external side effects.
wire::EconomicGroup SegmentGateway::execution_group(const ClientOrder &o,
                                                    const atlas::InstrumentSpec &spec,
                                                    const Execution &e,
                                                    wire::Id execution_id) const {
  const std::int64_t signed_qty =
      o.request.side == code(wire::SideCode::buy_value) ? e.qty : -e.qty;
  const std::uint32_t policy =
      e.allocation_policy ? e.allocation_policy
                          : (e.implied ? spec.implied_allocation : spec.direct_allocation).value();
  const auto unscaled = [](const atlas::Rational &p, const atlas::InstrumentSpec &of) {
    return must(atlas::multiply(p, must(atlas::from_scaled(1, of.pricing.scale), "scale")),
                "execution price");
  };
  const auto price = unscaled(e.exact, spec);

  wire::EconomicGroup g;
  g.execution_id = execution_id;
  g.child_id = o.request.child_id;
  g.group_version = 1;
  g.instrument_id = o.request.instrument_id;
  g.target_quantity = static_cast<std::uint64_t>(e.qty);
  g.target_price = price;
  g.cumulative_target_quantity = o.state.filled;
  g.target_leaves = o.state.original - o.state.filled;
  g.cumulative_fees.value.push_back({spec.currency.value(), cumulative_fee(spec, o.state.filled)});

  if (spec.legs.empty()) {
    for (const auto &l : e.legs) // split over adjacent ticks
      g.postings.value.push_back(
          {o.request.instrument_id, l.signed_qty, unscaled(l.price, spec), policy});
    if (e.legs.empty())
      g.postings.value.push_back({o.request.instrument_id, signed_qty, price, policy});
    if (spec.kind == atlas::InstrumentKind::fx_spot)
      fx_settlements(g, spec, e, signed_qty < 0, price);
  } else {
    if (e.implied) { // preserve the actual source economics
      for (const auto &l : e.legs)
        for (const auto &leg : spec.legs)
          if (local_id(leg.instrument) == l.instrument)
            g.postings.value.push_back({leg.instrument.bytes(), l.signed_qty,
                                        unscaled(l.price, *catalog_->find(leg.instrument)),
                                        policy});
    } else {
      const auto prices = direct_leg_prices(spec, price);
      for (std::size_t k = 0; k < spec.legs.size(); ++k)
        g.postings.value.push_back({spec.legs[k].instrument.bytes(),
                                    signed_qty * spec.legs[k].signed_contract_ratio, prices[k],
                                    policy});
    }
    g.views.value.push_back({0, o.request.instrument_id, signed_qty, price, policy,
                             static_cast<std::uint8_t>(wire::AllocationRoleCode::summary_value)});
    // An implied strip may also be reported at one price per leg. The view never posts.
    const auto &allocations = catalog_->definitions().allocations;
    const auto a = std::find_if(allocations.begin(), allocations.end(),
                                [&](const auto &p) { return p.id.value() == policy; });
    if (e.implied && a != allocations.end() && a->reporting_view)
      for (const auto &leg : spec.legs)
        g.views.value.push_back({0, leg.instrument.bytes(), signed_qty * leg.signed_contract_ratio,
                                 price, a->reporting_view->value(),
                                 static_cast<std::uint8_t>(wire::AllocationRoleCode::leg_value)});
  }

  // Option premium (spec §9.4): each allocated option position pays its price times the
  // multiplier, as one cash amount rounded to the cent. The v2 futures ledger is fees-only.
  if (catalog_->definitions().contract_version != 2) {
    atlas::Rational paid;
    for (const auto &p : g.postings.value) {
      const auto *leg = catalog_->find(
          must(atlas::InstrumentId::parse(atlas::id_hex(p.instrument_id)), "posting"));
      if (leg->kind == atlas::InstrumentKind::option)
        paid = must(
            atlas::subtract(
                paid, must(atlas::multiply(
                               must(atlas::multiply(p.allocated_price, leg->multiplier), "premium"),
                               must(atlas::Rational::make(p.position_change), "premium")),
                           "premium")),
            "premium");
    }
    if (paid != atlas::Rational{}) {
      const auto cents = must(atlas::round_to_step(paid, must(atlas::from_scaled(1, 2), "cent"),
                                                   atlas::Rounding::nearest_ties_even),
                              "cents");
      const std::uint32_t currency = spec.currency.value();
      g.settlements.value.push_back({currency,
                                     paid,
                                     {currency, must(atlas::to_scaled_exact(cents, 8), "cents")},
                                     must(atlas::subtract(paid, cents), "residual")});
    }
  }
  return g;
}
// FX spot (spec §9.4): the base and quote amounts of one fill, each exact and rounded to the cent
// with its signed residual. The exact base amount of a converted fill is the notional of its whole
// contracts, which the reported quantity rounds up.
void SegmentGateway::fx_settlements(wire::EconomicGroup &g, const atlas::InstrumentSpec &spec,
                                    const Execution &e, bool sell,
                                    const atlas::Rational &price) const {
  const atlas::FxQuote *fx = nullptr;
  for (const auto &q : catalog_->definitions().quotes) {
    if (const auto *n = std::get_if<atlas::NonInvertedFxQuote>(&q.parameters))
      fx = &n->parameters;
    else if (const auto *i = std::get_if<atlas::InvertedFxQuote>(&q.parameters))
      fx = &i->parameters;
    if (fx && fx->spot == spec.id)
      break;
    fx = nullptr;
  }
  if (!fx)
    throw std::logic_error("FX spot without a triangle policy");
  auto base = must(atlas::Rational::make(e.qty), "spot quantity");
  if (e.fx_contracts != 0) {
    base = must(atlas::multiply(must(atlas::Rational::make(e.fx_contracts), "contracts"),
                                fx->contract_size),
                "contract notional");
    if (fx->contract_currency != fx->base) // sized in the quote currency
      base = must(atlas::divide(base, price), "contract notional");
  }
  const auto zero = atlas::Rational{};
  const auto quote = must(atlas::multiply(base, price), "consideration");
  const auto cent = must(atlas::from_scaled(1, 2), "cent");
  for (const auto &[currency, amount] :
       {std::pair{fx->base, sell ? must(atlas::subtract(zero, base), "base") : base},
        std::pair{fx->quote, sell ? quote : must(atlas::subtract(zero, quote), "quote")}}) {
    const auto cents =
        must(atlas::round_to_step(amount, cent, atlas::Rounding::nearest_ties_even), "cents");
    const std::int64_t rounded = must(atlas::to_scaled_exact(cents, 8), "cents");
    g.settlements.value.push_back({currency.value(),
                                   amount,
                                   {currency.value(), rounded},
                                   must(atlas::subtract(amount, cents), "residual")});
  }
}
// Legacy execution path retains its original serialization and posting order.
std::vector<std::uint8_t> SegmentGateway::execution(const ClientOrder &order,
                                                    const atlas::InstrumentSpec &spec,
                                                    const Execution &execution,
                                                    std::int64_t fee_change) {
  return post(execution_group(order, spec, execution, next_id()), fee_change);
}

// Commit validated position, settlement and fee changes with retained execution identity.
std::vector<std::uint8_t> Gateway::post(const wire::EconomicGroup &g, std::int64_t fee_change) {
  const auto body = must(wire::encode(g), "economic group");
  account_->post(cash_view(g), {g.cumulative_fees.value.at(0).currency_id, fee_change});
  last_group_ = g;
  if (body.size() > 60'000)
    throw std::logic_error(
        "economic group needs fragmentation"); // unreachable: at most 128 postings and views
  return send(wire::ExecutionFragment{
      next_id(), g.child_id, g.execution_id, g.group_version, 0, 1, hash_of(body), {body}});
}

// The group as the account posts it. FX spot amounts are reported in the group and carried as the
// spot position, but move no cash.
// shortcut: the account holds one currency; post them when value-date delivery is modelled.
wire::EconomicGroup Gateway::cash_view(wire::EconomicGroup g) const {
  const auto id = atlas::InstrumentId::parse(atlas::id_hex(g.instrument_id));
  const auto *spec = id ? catalog_->find(id.value()) : nullptr;
  if (spec && spec->kind == atlas::InstrumentKind::fx_spot)
    g.settlements.value.clear();
  return g;
}

// Validate a complete session frame before credit, matching or account mutation.
Frames Gateway::on_frame(std::span<const std::uint8_t> frame, SimTime now,
                         std::optional<SimTime> observed) {
  now_ = now;
  traced_.reset();
  Frames out;
  const auto d = wire::decode_gateway(frame);
  if (!d || d.consumed != frame.size()) {
    must_close_ = true; // malformed framing or material body: no sequence can be trusted after it
    return out;
  }
  const wire::GatewayFrame &f = *d.frame;
  if (std::holds_alternative<wire::Connect>(f.payload)) {
    handle_connect(f, out);
    return out;
  }
  if (!connected_) {
    out.push_back(
        refuse_handshake(ReasonCode::session_not_ready_value, "connect first", f.session_epoch));
    return out;
  }
  if (f.run_id != config_.run_id || f.endpoint_id != config_.endpoint || f.session_epoch != 1) {
    must_close_ = true;
    out.push_back(reject(ReasonCode::integrity_fault_value,
                         "run, endpoint or session epoch mismatch", f.wire_sequence));
    return out;
  }
  last_inbound_ = now;

  if (f.wire_sequence > next_inbound_) {
    out.push_back(reject(ReasonCode::sequence_gap_value,
                         "expected " + std::to_string(next_inbound_), f.wire_sequence));
    return out;
  }
  const wire::Hash hash = hash_of(frame);
  if (f.wire_sequence < next_inbound_) {
    const std::uint64_t age = next_inbound_ - f.wire_sequence; // 1 = newest applied
    if (age <= inbound_hashes_.size() && inbound_hashes_[inbound_hashes_.size() - age] == hash)
      return out; // exact duplicate delivery
    must_close_ = true;
    out.push_back(reject(ReasonCode::integrity_fault_value, "sequence reused or too old to verify",
                         f.wire_sequence));
    return out;
  }
  ++next_inbound_;
  if (trace_) {
    const auto begin = [&](const wire::Id &child, const wire::Id &request) {
      traced_ = {child, request,
                 trace_->node(wire::StageCode::g0_value, child, request, {}, {}, {}, observed)};
    };
    if (const auto *order = std::get_if<wire::NewOrder>(&f.payload))
      begin(order->child_id, order->request_id);
    else if (const auto *cancel = std::get_if<wire::CancelOrder>(&f.payload))
      begin(cancel->child_id, cancel->request_id);
  }
  inbound_hashes_.push_back(hash);
  if (inbound_hashes_.size() > config_.limits.command_capacity)
    inbound_hashes_.pop_front();

  std::visit(
      [&](const auto &m) {
        using M = std::decay_t<decltype(m)>;
        if constexpr (std::is_same_v<M, wire::Heartbeat>) {
          if (!m.echo_id)
            out.push_back(send(wire::Heartbeat{next_heartbeat_++, m.heartbeat_id}));
        } else if constexpr (requires { handle(std::uint64_t{}, m, out); }) {
          auto &credits = std::is_same_v<M, wire::NewOrder> ? new_order_credits_ : control_credits_;
          if (!credits.take(now_)) {
            std::optional<wire::Id> child;
            if constexpr (std::is_same_v<M, wire::NewOrder> || std::is_same_v<M, wire::CancelOrder>)
              child = m.child_id;
            out.push_back(reject(ReasonCode::capacity_exceeded_value, "message credits exhausted",
                                 f.wire_sequence, m.request_id, child));
          } else {
            handle(f.wire_sequence, m, out);
          }
        } else {
          must_close_ = true;
          out.push_back(reject(ReasonCode::invalid_request_value, "gateway-to-client message",
                               f.wire_sequence));
        }
      },
      f.payload);
  if (traced_)
    stage(wire::StageCode::a0_value, refusal(out));
  return out;
}

void Gateway::handle(std::uint64_t seq, const wire::RFQ &m, Frames &out) {
  out.push_back(reject(ReasonCode::unsupported_definition_value, "not supported by this build", seq,
                       m.request_id));
}
void Gateway::handle(std::uint64_t seq, const wire::CreateUDS &m, Frames &out) {
  out.push_back(reject(ReasonCode::unsupported_definition_value, "not supported by this build", seq,
                       m.request_id));
}

// Validate exact run/config/session ownership before admitting client commands.
void Gateway::handle_connect(const wire::GatewayFrame &f, Frames &out) {
  const auto &m = std::get<wire::Connect>(f.payload);
  auto refuse = [&](ReasonCode r, const char *why) {
    out.push_back(refuse_handshake(r, why, f.session_epoch));
  };
  if (connected_) {
    must_close_ = true;
    out.push_back(reject(ReasonCode::invalid_request_value, "already connected", next_inbound_));
    return;
  }
  if (f.run_id != config_.run_id || f.endpoint_id != config_.endpoint)
    return refuse(ReasonCode::wrong_segment_value, "run or endpoint mismatch");
  if (m.config_hash != config_.config_hash || m.catalog_hash != config_.catalog_hash)
    return refuse(ReasonCode::config_mismatch_value, "configuration or catalog hash mismatch");
  if (m.credential.value != config_.credential)
    return refuse(ReasonCode::session_not_ready_value, "credential refused");
  if (!session_id_) {
    if (m.requested_epoch != 0)
      return refuse(ReasonCode::session_not_ready_value, "no session to resume");
    session_id_ = m.session_id;
    client_id_ = m.client_id;
  } else if (m.requested_epoch != 1 || m.session_id != *session_id_ || m.client_id != *client_id_) {
    return refuse(ReasonCode::session_not_ready_value, "resume the existing session");
  }
  connected_ = true;
  last_inbound_ = now_;
  out.push_back(send(wire::SessionReady{*session_id_, account_->id, next_inbound_, last_report_,
                                        catalog_->definitions().epoch.value(),
                                        atlas::sha256(capabilities_).bytes, config_.limits}));
}

// Validate and atomically reverse or replace the latest client economic lineage head.
Frames Gateway::correct(SimTime now, std::optional<atlas::Rational> price) {
  if (!last_group_)
    throw std::runtime_error("no client execution to correct on this endpoint");
  now_ = now;
  traced_.reset();
  const wire::EconomicGroup prior = *last_group_;
  wire::EconomicGroup next = prior;
  if (price) {
    if (prior.postings.value.size() != 1)
      throw std::runtime_error("only single-instrument executions can be repriced");
    const auto *spec =
        catalog_->find(must(atlas::InstrumentId::parse(atlas::id_hex(prior.instrument_id)), "ID"));
    next.execution_id = next_id();
    next.target_price = next.postings.value[0].allocated_price = *price;
    // FX spot (LAB): the exact base amount stands, also for a converted fill, and the quote
    // amount is that base at the new rate.
    const bool fx = spec->kind == atlas::InstrumentKind::fx_spot;
    for (auto &s : next.settlements.value) { // cash for shares, rounded to the cent on its own
      if (fx && &s == &next.settlements.value.front())
        continue;
      const auto shares =
          fx ? must(atlas::subtract(atlas::Rational{}, next.settlements.value.front().exact),
                    "base")
             : must(atlas::multiply(
                        must(atlas::Rational::make(-prior.postings.value[0].position_change),
                             "steps"),
                        spec->quantity.step),
                    "shares");
      s.exact = must(atlas::multiply(shares, *price), "consideration");
      const auto cents = must(atlas::round_to_step(s.exact, must(atlas::from_scaled(1, 2), "cent"),
                                                   atlas::Rounding::nearest_ties_even),
                              "cents");
      s.rounded.amount = must(atlas::to_scaled_exact(cents, 8), "cents");
      s.residual = must(atlas::subtract(s.exact, cents), "residual");
    }
  }
  const wire::Id correction = next_id();
  if (catalog_->definitions().contract_version == 2) {
    if (price) {
      const auto *spec = catalog_->find(
          must(atlas::InstrumentId::parse(atlas::id_hex(next.instrument_id)), "correction target"));
      const auto legal = atlas::legal_tick(*price, spec->pricing.bands);
      if ((spec->pricing.lower && *price < *spec->pricing.lower) ||
          (spec->pricing.upper && *price >= *spec->pricing.upper))
        throw std::runtime_error("ALLOCATION_BOUNDS: corrected entry price");
      if (!atlas::to_scaled_exact(*price, spec->pricing.allocation_scale) || !legal ||
          !legal.value())
        throw std::runtime_error("ALLOCATION_PRECISION: corrected entry price");
    }
    std::optional<wire::Bytes> body;
    if (price)
      body = must(wire::encode(next), "replacement group");
    account_->correct(prior, price ? std::optional(next) : std::nullopt, correction);
    Frames out;
    out.push_back(send(wire::Correction{
        next_id(), prior.child_id, correction, prior.execution_id, prior.group_version,
        price ? std::optional(next.execution_id) : std::nullopt,
        code(price ? wire::CorrectionReasonCode::price_adjustment_value
                   : wire::CorrectionReasonCode::trade_bust_value)}));
    last_group_ = price ? std::optional(next) : std::nullopt;
    if (price)
      out.push_back(send(wire::ExecutionFragment{next_id(),
                                                 next.child_id,
                                                 next.execution_id,
                                                 next.group_version,
                                                 0,
                                                 1,
                                                 hash_of(*body),
                                                 {*body}}));
    return out;
  }
  account_->reverse(cash_view(prior), correction,
                    price ? std::optional(next.execution_id) : std::nullopt);
  Frames out;
  out.push_back(send(
      wire::Correction{next_id(), prior.child_id, correction, prior.execution_id,
                       prior.group_version, price ? std::optional(next.execution_id) : std::nullopt,
                       code(price ? wire::CorrectionReasonCode::price_adjustment_value
                                  : wire::CorrectionReasonCode::trade_bust_value)}));
  last_group_.reset();
  if (price)
    out.push_back(post(next, 0));
  return out;
}

// Fault: one more execution for a child whose terminal report was already sent.
Frames Gateway::late_group(SimTime now) {
  if (!last_group_)
    throw std::runtime_error("no client execution to repeat on this endpoint");
  now_ = now;
  traced_.reset();
  wire::EconomicGroup next = *last_group_;
  const auto *spec =
      catalog_->find(must(atlas::InstrumentId::parse(atlas::id_hex(next.instrument_id)), "ID"));
  next.execution_id = next_id();
  next.cumulative_target_quantity += next.target_quantity;
  next.target_leaves = 0;
  const std::int64_t fee = cumulative_fee(*spec, next.cumulative_target_quantity);
  const std::int64_t fee_change = fee - next.cumulative_fees.value.at(0).amount;
  next.cumulative_fees.value.at(0).amount = fee;
  Frames out;
  out.push_back(post(next, fee_change));
  return out;
}

// Deduplicate accepted child identity before matching or changing account state.
bool Gateway::known_child(std::uint64_t seq, const wire::NewOrder &m, Frames &out) {
  const auto existing = account_->orders.find(m.child_id);
  if (existing == account_->orders.end())
    return false;
  if (existing->second.endpoint == config_.endpoint && same_order(existing->second.request, m))
    out.push_back(order_report(existing->second, seq, m.request_id)); // idempotent duplicate
  else
    out.push_back(reject(ReasonCode::integrity_fault_value, "child ID reused with different terms",
                         seq, m.request_id, m.child_id));
  return true;
}

const atlas::InstrumentSpec *Gateway::order_instrument(std::uint64_t seq, const wire::NewOrder &m,
                                                       Frames &out) {
  const auto refuse = [&](ReasonCode r, const char *why) -> const atlas::InstrumentSpec * {
    out.push_back(reject(r, why, seq, m.request_id, m.child_id));
    return nullptr;
  };
  if (stopped_)
    return refuse(ReasonCode::session_not_ready_value, "the run is ending");
  const auto id = atlas::InstrumentId::parse(atlas::id_hex(m.instrument_id));
  const atlas::InstrumentSpec *spec = id ? catalog_->find(id.value()) : nullptr;
  if (!spec)
    return refuse(ReasonCode::unsupported_definition_value, "unknown instrument");
  if (spec->endpoint.value() != config_.endpoint)
    return refuse(ReasonCode::wrong_segment_value, "instrument belongs to another endpoint");
  if (m.catalog_epoch != spec->catalog_epoch.value() ||
      m.definition_version != spec->definition_version)
    return refuse(ReasonCode::unsupported_definition_value, "stale definition");
  const auto tif =
      m.tif == code(wire::TIFCode::ioc_value) ? atlas::TimeInForce::ioc : atlas::TimeInForce::day;
  if (std::find(spec->time_in_force.begin(), spec->time_in_force.end(), tif) ==
      spec->time_in_force.end())
    return refuse(ReasonCode::unsupported_tif_value, "time in force not permitted");
  return spec;
}

// Retain one admitted child and its canonical semantic identity before reporting acceptance.
ClientOrder &Gateway::accept(std::uint64_t seq, const wire::NewOrder &m,
                             const atlas::InstrumentSpec &spec) {
  return account_->orders[m.child_id] =
             ClientOrder{m,
                         seq,
                         {m.quantity,
                          0,
                          m.quantity,
                          static_cast<std::uint8_t>(wire::GatewayLifecycleCode::accepted_value),
                          {},
                          static_cast<std::uint8_t>(wire::CancellationCode::none_value),
                          {spec.currency.value(), 0}},
                         config_.endpoint,
                         *session_id_,
                         {}};
}

// Record irreversible native child termination without reopening corrected demand.
void Gateway::terminal(const ClientOrder &o) {
  if (o.state.filled > 0)
    unfenced_.push_back({o.request.child_id, last_outbound_,
                         traced_ && traced_->child == o.request.child_id
                             ? std::optional(traced_->node)
                             : std::nullopt});
}

SegmentGateway::SegmentGateway(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
                               SegmentEngine &engine, std::shared_ptr<FuturesAccount> account)
    : Gateway(std::move(config), std::move(catalog), account,
              "marketlab-v1:IOC:OUTRIGHT,SP,SD,AQ,BF,CF,RATIO,EA,SA,FS"),
      engine_(engine), futures_(std::move(account)) {}

// Start, or report, the implication lifecycle of one instrument (spec §9.4).
void SegmentGateway::handle(std::uint64_t seq, const wire::RFQ &m, Frames &out) {
  const auto refuse = [&](ReasonCode r, const char *why) {
    out.push_back(reject(r, why, seq, m.request_id));
  };
  const auto id = atlas::InstrumentId::parse(atlas::id_hex(m.instrument_id));
  const atlas::InstrumentSpec *spec = id ? catalog_->find(id.value()) : nullptr;
  if (stopped_)
    return refuse(ReasonCode::session_not_ready_value, "the run is ending");
  if (!spec || !activation || !engine_.has(local_id(spec->id)) ||
      !activation->covers(local_id(spec->id)))
    return refuse(ReasonCode::unsupported_definition_value, "instrument not matched by this build");
  const auto status = activation->rfq(local_id(spec->id), now_);
  if (!status)
    return refuse(ReasonCode::not_open_value, "an option of the group is not open");
  const bool timed = status->state != OptionActivation::State::Inactive;
  out.push_back(send(wire::RFQAcknowledgement{
      m.request_id, m.instrument_id, static_cast<std::uint8_t>(status->state),
      timed ? std::optional(status->wait_until) : std::nullopt,
      timed ? std::optional(status->active_until) : std::nullopt,
      static_cast<std::uint8_t>(wire::ClockDomainCode::virtual_logical_value)}));
}

// Resolve a recognized option shape over existing legs to its definition (spec §9.4). Equivalent
// requests get the first one's definition ID. An eligible creation in an OPEN group starts the
// automatic RFQ; outside OPEN it activates nothing. Futures legs, nested legs and unrecognized
// shapes are refused.
// shortcut: definitions are bounded by the catalog. A shape the catalog does not list is refused
// instead of compiled into a new instrument; add additive compilation if runs need unlisted ones.
void SegmentGateway::handle(std::uint64_t seq, const wire::CreateUDS &m, Frames &out) {
  const auto refuse = [&](ReasonCode r, const char *why) {
    out.push_back(reject(r, why, seq, m.request_id));
  };
  static const std::map<std::uint16_t, atlas::Family> kShapes{
      {code(wire::UDSShapeCode::option_calendar_value), atlas::Family::option_calendar},
      {code(wire::UDSShapeCode::vertical_value), atlas::Family::vertical},
      {code(wire::UDSShapeCode::diagonal_value), atlas::Family::diagonal},
      {code(wire::UDSShapeCode::straddle_value), atlas::Family::straddle},
      {code(wire::UDSShapeCode::strangle_value), atlas::Family::strangle},
      {code(wire::UDSShapeCode::double_value), atlas::Family::double_pair},
      {code(wire::UDSShapeCode::guts_value), atlas::Family::guts},
      {code(wire::UDSShapeCode::risk_reversal_value), atlas::Family::risk_reversal},
      {code(wire::UDSShapeCode::sa_value), atlas::Family::sa},
      {code(wire::UDSShapeCode::gd_value), atlas::Family::gd}};
  const auto shape = kShapes.find(m.shape);
  if (stopped_)
    return refuse(ReasonCode::session_not_ready_value, "the run is ending");
  if (shape == kShapes.end() || !activation || m.legs.value.empty())
    return refuse(ReasonCode::unsupported_definition_value, "shape not recognized by this build");
  std::map<atlas::InstrumentId, std::int64_t> legs; // signed ratios
  for (const auto &leg : m.legs.value) {
    const auto id = atlas::InstrumentId::parse(atlas::id_hex(leg.instrument_id));
    const atlas::InstrumentSpec *spec = id ? catalog_->find(id.value()) : nullptr;
    const bool buy = leg.side == code(wire::SideCode::buy_value);
    if (!spec || spec->kind != atlas::InstrumentKind::option || !engine_.has(local_id(spec->id)) ||
        (!buy && leg.side != code(wire::SideCode::sell_value)) || leg.ratio == 0 ||
        leg.ratio > 1'000 ||
        !legs.emplace(spec->id, buy ? static_cast<std::int64_t>(leg.ratio)
                                    : -static_cast<std::int64_t>(leg.ratio))
             .second)
      return refuse(ReasonCode::unsupported_definition_value,
                    "legs must be distinct existing options of this endpoint");
  }
  for (const auto &s : catalog_->definitions().instruments) {
    if (s.family != shape->second || s.endpoint.value() != config_.endpoint ||
        s.legs.size() != legs.size() || !engine_.has(local_id(s.id)) ||
        !activation->covers(local_id(s.id)) ||
        !std::all_of(s.legs.begin(), s.legs.end(), [&](const auto &l) {
          const auto at = legs.find(l.instrument);
          return at != legs.end() && at->second == l.signed_contract_ratio;
        }))
      continue;
    const wire::Id definition =
        uds_.try_emplace(local_id(s.id), m.client_definition_id).first->second;
    activation->rfq(local_id(s.id), now_); // refused outside OPEN: created, not activated
    out.push_back(send(wire::UDSAcknowledgement{m.request_id, definition, s.id.bytes(), false}));
    return;
  }
  refuse(ReasonCode::unsupported_definition_value, "shape is not a listed definition");
}

// Validate and reduce this typed gateway command within its session/account boundary.
void SegmentGateway::handle(std::uint64_t seq, const wire::NewOrder &m, Frames &out) {
  if (activation)
    activation->advance(now_);
  auto refuse = [&](ReasonCode r, const char *why) {
    out.push_back(reject(r, why, seq, m.request_id, m.child_id));
  };
  if (known_child(seq, m, out))
    return;
  const atlas::InstrumentSpec *spec = order_instrument(seq, m, out);
  if (!spec)
    return;
  if (!engine_.has(local_id(spec->id)))
    return refuse(ReasonCode::unsupported_definition_value, "instrument not matched by this build");
  const Side side = m.side == code(wire::SideCode::buy_value) ? Side::Buy : Side::Sell;
  const OrderRequest request{config_.endpoint, side, m.limit_price, static_cast<Qty>(m.quantity),
                             m.tif == code(wire::TIFCode::ioc_value) ? Tif::Ioc : Tif::Day};
  switch (engine_.book(local_id(spec->id)).validate(request)) {
  case RejectReason::None:
    break;
  case RejectReason::InvalidQuantity:
  case RejectReason::QuantityAboveMax:
    return refuse(ReasonCode::invalid_quantity_value, "quantity outside the instrument's limits");
  case RejectReason::InvalidPrice:
  case RejectReason::PriceOutsideBand:
    return refuse(ReasonCode::invalid_price_value, "price off tick or outside the guard band");
  case RejectReason::NotOpen:
    break; // trading state is the engine's, checked next
  }
  if (engine_.state(local_id(spec->id)) != TradingState::open)
    return refuse(ReasonCode::not_open_value, "instrument is not open");
  if (!wire::validate_order(m, config_.endpoint, *catalog_))
    return refuse(ReasonCode::invalid_request_value, "order fails the shared contract");
  // A spot order counts base units; each of its fills takes a resting order or a source level.
  const std::uint64_t fills = spec->quantity.domain == atlas::QuantityDomain::spot_base_step
                                  ? std::min<std::uint64_t>(m.quantity, engine_.resting_orders())
                                  : m.quantity;
  if (!account_->admits(fills))
    return refuse(ReasonCode::capacity_exceeded_value, "account capacity reached");
  // Options (spec §9.4): reserve the premium the order pays at its limit, rounded up. One quote
  // unit of a strategy is `divisor` premium units (an average of three legs pays for all three).
  // The fill then debits what it actually costs (execution_group), except under v2.
  std::int64_t premium = 0;
  const auto *unit = spec->legs.empty() ? spec : catalog_->find(spec->legs.front().instrument);
  if (unit->kind == atlas::InstrumentKind::option) {
    const auto paid =
        must(atlas::multiply(
                 must(atlas::multiply(must(atlas::from_scaled(side == Side::Buy ? m.limit_price
                                                                                : -m.limit_price,
                                                              spec->pricing.scale),
                                           "premium"),
                                      unit->multiplier),
                      "premium"),
                 must(atlas::Rational::make(
                          must(atlas::checked_mul(request.qty, engine_.divisor(local_id(spec->id))),
                               "premium")),
                      "premium")),
             "premium");
    if (paid > atlas::Rational{})
      premium = must(atlas::to_scaled_exact(
                         must(atlas::round_to_step(paid, must(atlas::from_scaled(1, 8), "unit"),
                                                   atlas::Rounding::ceil),
                              "premium"),
                         8),
                     "premium");
  }
  if (const char *why =
          futures_->financial_refusal(*spec, side == Side::Buy ? request.qty : -request.qty,
                                      cumulative_fee(*spec, m.quantity), premium))
    return refuse(ReasonCode::risk_refused_value, why);

  std::unique_ptr<SegmentEngine> staged;
  EngineResult prepared;
  std::vector<wire::EconomicGroup> proposals;
  const bool v2 = catalog_->definitions().contract_version == 2;
  // A direct grouped (GD) fill can solve a group premium outside its legs' bounds: price it on
  // staged books under either contract, so a refusal leaves nothing matched.
  const auto &allocations = catalog_->definitions().allocations;
  const bool grouped = std::any_of(allocations.begin(), allocations.end(), [&](const auto &a) {
    return a.id == spec->direct_allocation && a.tag == atlas::AllocationTag::grouped;
  });
  if (v2 || grouped) {
    try {
      auto candidate = engine_.stage_submit(local_id(spec->id), request);
      staged = std::move(candidate.first);
      prepared = std::move(candidate.second);
      ClientOrder preview;
      preview.request = m;
      preview.state.original = m.quantity;
      FuturesAccount account_preview = *futures_;
      for (std::size_t k = 0; k < prepared.executions.size(); ++k) {
        const auto &execution = prepared.executions[k];
        preview.state.filled += static_cast<std::uint64_t>(execution.qty);
        const auto provisional = must(atlas::ExecutionId::generated(
                                          config_.producer_prefix,
                                          (std::uint64_t(config_.endpoint) << 56) | (next_id_ + k)),
                                      "execution identity")
                                     .bytes();
        auto group = execution_group(preview, *spec, execution, provisional);
        if (!v2)
          continue;
        validate_execution_group(group, *spec);
        const auto encoded = wire::encode(group);
        if (!encoded || encoded.value().size() > 60000)
          throw std::runtime_error("ALLOCATION_PRECISION: execution frame capacity");
        const auto fee = cumulative_fee(*spec, preview.state.filled);
        account_preview.post(group,
                             {spec->currency.value(), fee - preview.state.cumulative_fee.amount});
        preview.state.cumulative_fee.amount = fee;
        proposals.push_back(std::move(group));
      }
      for (const auto &fill : prepared.resting_fills) {
        const auto instrument_id = atlas::InstrumentId::generated(1, fill.instrument).value();
        const auto *source = catalog_->find(instrument_id);
        const auto price =
            must(atlas::from_scaled(fill.fill.price, source->pricing.scale), "source price");
        if ((source->pricing.lower && price < *source->pricing.lower) ||
            (source->pricing.upper && price >= *source->pricing.upper))
          throw std::runtime_error("ALLOCATION_BOUNDS: source execution price");
      }
    } catch (const std::exception &error) {
      out.push_back(
          reject(ReasonCode::invalid_price_value, error.what(), seq, m.request_id, m.child_id));
      return;
    }
  }
  ClientOrder &o = accept(seq, m, *spec);
  out.push_back(order_report(o, seq, m.request_id));

  stage(wire::StageCode::g1_value);
  stage(wire::StageCode::o0_value);
  const EngineResult r = staged ? prepared : engine_.submit(local_id(spec->id), request);
  if (staged)
    engine_.install(std::move(*staged));
  stage(wire::StageCode::o1_value);
  if (!r.accepted() || r.rested != 0)
    throw std::logic_error("validated IOC order was rejected or rested");
  if (on_match)
    on_match(o, r, now_);
  std::size_t execution_index = 0;
  for (const Execution &e : r.executions) {
    o.state.filled += static_cast<std::uint64_t>(e.qty);
    o.state.leaves = o.state.original - o.state.filled;
    const std::int64_t fee = cumulative_fee(*spec, o.state.filled);
    if (catalog_->definitions().contract_version == 2) {
      auto group = proposals.at(execution_index++);
      group.execution_id = next_id();
      out.push_back(post(group, fee - o.state.cumulative_fee.amount));
    } else
      out.push_back(execution(o, *spec, e, fee - o.state.cumulative_fee.amount));
    o.state.cumulative_fee.amount = fee;
  }
  o.state.leaves = 0;
  o.state.lifecycle = static_cast<std::uint8_t>(wire::GatewayLifecycleCode::terminal_value);
  o.state.terminal_reason =
      code(r.cancelled > 0 ? wire::TerminalReasonCode::ioc_remainder_cancelled_value
                           : wire::TerminalReasonCode::filled_value);
  out.push_back(order_report(o, seq, m.request_id));
  terminal(o);
}

// Validate and reduce this typed gateway command within its session/account boundary.
void SegmentGateway::handle(std::uint64_t seq, const wire::CancelOrder &m, Frames &out) {
  // IOC orders are terminal before any cancel can arrive.
  const bool known = find_order(m.child_id) != nullptr;
  out.push_back(reject(known ? ReasonCode::cancel_rejected_value : ReasonCode::unknown_child_value,
                       known ? "order already terminal" : "unknown order", seq, m.request_id,
                       m.child_id));
}

// Validate and reduce this typed gateway command within its session/account boundary.
void Gateway::handle(std::uint64_t seq, const wire::OrderStatus &m, Frames &out) {
  if (!m.child_id) {
    for (const auto &[child, o] : account_->orders)
      if (o.endpoint == config_.endpoint)
        out.push_back(order_report(o, o.command_seq, m.request_id));
    if (!out.empty())
      return;
  } else if (const ClientOrder *o = find_order(*m.child_id)) {
    out.push_back(order_report(*o, o->command_seq, m.request_id));
    return;
  }
  out.push_back(
      reject(ReasonCode::unknown_child_value, "unknown order", seq, m.request_id, m.child_id));
}

// Validate and reduce this typed gateway command within its session/account boundary.
void Gateway::handle(std::uint64_t seq, const wire::ReplayReports &m, Frames &out) {
  if (m.first_report_seq <= evicted_through_) {
    out.push_back(
        send(wire::RecoveryRequired{m.request_id, code(ReasonCode::snapshot_required_value), {}}));
    return;
  }
  const std::size_t limit = std::min<std::size_t>(m.max_records, config_.limits.replay_max_records);
  wire::ReplayBatch batch{m.request_id, m.first_report_seq, m.last_report_seq, {}, true};
  std::size_t bytes = kHeaderBytes + 64; // batch fields and list prefix, rounded up
  for (const auto &r : retained_) {
    if (r.wire_sequence < m.first_report_seq || r.wire_sequence > m.last_report_seq)
      continue;
    bytes += r.body.value.size() + 16;
    if (batch.records.value.size() == limit || bytes > config_.limits.max_frame_bytes) {
      batch.complete = false; // the client asks again from the last received sequence + 1
      break;
    }
    batch.records.value.push_back(r);
  }
  if (batch.records.value.empty())
    out.push_back(reject(ReasonCode::invalid_request_value, "no reports in the requested range",
                         seq, m.request_id));
  else
    out.push_back(send(std::move(batch)));
}

// Validate and reduce this typed gateway command within its session/account boundary.
void Gateway::handle(std::uint64_t seq, const wire::AccountSnapshotRequest &m, Frames &out) {
  if (m.after_report_seq && *m.after_report_seq > last_report_) {
    out.push_back(reject(ReasonCode::invalid_request_value, "requested report is in the future",
                         seq, m.request_id));
    return;
  }
  const wire::RecoveryCut cut{*session_id_, 1, seq, last_report_, account_->revision()};
  const std::string json = account_->snapshot_json(config_.run_id, config_.config_hash, cut);
  if (json.size() > config_.recovery_bytes) {
    out.push_back(
        send(wire::RecoveryRequired{m.request_id, code(ReasonCode::capacity_exceeded_value), {}}));
    return;
  }
  const wire::Id id = next_id();
  const wire::Hash whole = atlas::sha256(json).bytes;
  const auto count =
      static_cast<std::uint16_t>((json.size() + kSnapshotChunk - 1) / kSnapshotChunk);
  for (std::uint16_t k = 0; k < count; ++k) {
    const std::string part = json.substr(k * kSnapshotChunk, kSnapshotChunk);
    out.push_back(send(wire::RecoverySnapshotChunk{
        m.request_id, id, cut, k, count, whole, {{part.begin(), part.end()}}}));
  }
}

// Find this endpoint’s retained child without borrowing a different endpoint’s ownership.
const ClientOrder *Gateway::find_order(const wire::Id &child) const {
  const auto it = account_->orders.find(child);
  return it != account_->orders.end() && it->second.endpoint == config_.endpoint ? &it->second
                                                                                 : nullptr;
}

// Record this causal gateway stage with the current owner identity and rejection context.
void Gateway::stage(wire::StageCode stage, std::string rejected) {
  if (traced_)
    traced_->node = trace_->node(stage, traced_->child, traced_->request, traced_->node, {},
                                 std::move(rejected));
}

std::function<void()> Gateway::submission() const {
  if (!traced_)
    return {};
  return [trace = trace_, traced = *traced_] {
    trace->node(wire::StageCode::a1_value, traced.child, traced.request, traced.node);
  };
}

// Record a complete-event publication stage and its existing channel cut.
void Gateway::published(wire::StageCode stage, const wire::ChannelCut &cut) {
  for (auto &u : unfenced_)
    if (u.node)
      u.node = trace_->node(stage, u.child, account_->orders.at(u.child).request.request_id, u.node,
                            cut);
}

// Preserve the v1 single-channel helper without changing wire bytes.
Frames Gateway::fence(const wire::ChannelCut &cut) {
  return fence(std::vector<wire::ChannelCut>{cut});
}

// Complete a private/public association only after every selected format commits.
Frames Gateway::fence(const std::vector<wire::ChannelCut> &cuts) {
  Frames out;
  for (const auto &[child, report, node] : unfenced_) {
    if (drop_fences_ > 0) {
      --drop_fences_;
      continue;
    }
    auto &order = account_->orders.at(child);
    order.fence = wire::Fence{next_id(), {cuts}};
    out.push_back(send(wire::PublicationFence{child, report, *order.fence}));
  }
  unfenced_.clear();
  return out;
}

// Apply heartbeat deadlines and session liveness without inventing exchange fills.
Frames Gateway::on_timer(SimTime now) {
  now_ = now;
  Frames out;
  if (!connected_)
    return out;
  const auto interval = static_cast<SimTime>(config_.limits.heartbeat_interval_ns);
  if (now - last_inbound_ >= interval * config_.limits.missed_intervals) {
    connected_ = false; // uncertainty: the client must reconnect and reconcile
    return out;
  }
  if (now - last_send_ >= interval)
    out.push_back(send(wire::Heartbeat{next_heartbeat_++, {}}));
  return out;
}

// Mark transport uncertainty while retaining accepted commands and economic history.
void Gateway::on_disconnect() {
  connected_ = false;
  must_close_ = false;
}

} // namespace marketlab

namespace marketlab {
// Prove proposal conservation, private precision and supported price domains before commit.
void SegmentGateway::validate_execution_group(const wire::EconomicGroup &group,
                                              const atlas::InstrumentSpec &spec) const {
  if (!group.settlements.value.empty())
    throw std::runtime_error("SETTLEMENT_POLICY_MISMATCH: futures execution");
  if (group.target_quantity == 0 || group.target_quantity > INT64_MAX)
    throw std::runtime_error("ALLOCATION_ECONOMICS: target quantity");
  std::map<atlas::InstrumentId, std::int64_t> positions;
  std::map<atlas::InstrumentId, atlas::Rational> values, quantities;
  const auto &allocations = catalog_->definitions().allocations;
  for (const auto &posting : group.postings.value) {
    const auto instrument_id =
        must(atlas::InstrumentId::parse(atlas::id_hex(posting.instrument_id)), "posting identity");
    const auto *leaf = catalog_->find(instrument_id);
    if (!leaf || posting.position_change == 0 || posting.position_change == INT64_MIN)
      throw std::runtime_error("ALLOCATION_ECONOMICS: posting reference");
    const auto &price = posting.allocated_price;
    if ((leaf->pricing.lower && price < *leaf->pricing.lower) ||
        (leaf->pricing.upper && price >= *leaf->pricing.upper))
      throw std::runtime_error("ALLOCATION_BOUNDS: allocated leg price");
    const auto allocation =
        std::find_if(allocations.begin(), allocations.end(),
                     [&](const auto &a) { return a.id.value() == posting.policy_id; });
    if (allocation == allocations.end() ||
        !atlas::to_scaled_exact(price, allocation->private_scale))
      throw std::runtime_error("ALLOCATION_PRECISION: private allocation");
    if (!atlas::contracts::allocation_applies_to(*catalog_, spec.id,
                                                 atlas::AllocationPolicyId(posting.policy_id)))
      throw std::runtime_error(
          "ALLOCATION_POLICY_BINDING: policy not declared for execution target");
    const auto legal = atlas::legal_tick(price, leaf->pricing.bands);
    if ((!legal || !legal.value()) && !allocation->allow_private_off_tick)
      throw std::runtime_error("ALLOCATION_PRECISION: unpermitted off-tick private price");
    positions[instrument_id] =
        must(atlas::checked_add(positions[instrument_id], posting.position_change),
             "posting quantity overflow");
    const auto quantity =
        must(atlas::Rational::make(posting.position_change < 0 ? -posting.position_change
                                                               : posting.position_change),
             "posting quantity");
    values[instrument_id] =
        must(atlas::add(values[instrument_id],
                        must(atlas::multiply(price, quantity), "posting valuation")),
             "posting valuation");
    quantities[instrument_id] =
        must(atlas::add(quantities[instrument_id], quantity), "posting quantity");
  }
  const auto &first = spec.flattened_exposure.front();
  const auto sign =
      __int128(positions[first.instrument]) * first.signed_contract_ratio < 0 ? -1 : 1;
  for (const auto &leaf : spec.flattened_exposure) {
    const auto expected =
        must(atlas::checked_mul(static_cast<std::int64_t>(group.target_quantity) * sign,
                                leaf.signed_contract_ratio),
             "target exposure");
    if (positions[leaf.instrument] != expected)
      throw std::runtime_error("ALLOCATION_ECONOMICS: target posting exposure");
    positions.erase(leaf.instrument);
  }
  for (const auto &[key, quantity] : positions) {
    (void)key;
    if (quantity)
      throw std::runtime_error("ALLOCATION_ECONOMICS: extraneous posting");
  }
  const auto price_of = [&](atlas::InstrumentId id) {
    if (!quantities.contains(id))
      throw std::runtime_error("ALLOCATION_ECONOMICS: missing allocated source");
    return must(atlas::divide(values.at(id), quantities.at(id)), "allocated source average");
  };
  if (spec.legs.empty()) {
    if (price_of(spec.id) != group.target_price)
      throw std::runtime_error("ALLOCATION_ECONOMICS: outright price average");
    return;
  }
  const auto &quotes = catalog_->definitions().quotes;
  const auto q = std::find_if(quotes.begin(), quotes.end(),
                              [&](const auto &p) { return p.id == spec.quote_policy; });
  const atlas::AffineQuote *affine = std::get_if<atlas::AffineQuote>(&q->parameters);
  const auto *average = std::get_if<atlas::AverageQuote>(&q->parameters);
  const auto *relative = std::get_if<atlas::SettlementRelativeQuote>(&q->parameters);
  if (const auto *mixed = std::get_if<atlas::MixedTickQuote>(&q->parameters))
    affine = &mixed->affine;
  if (relative)
    affine = &relative->affine;
  std::vector<atlas::Rational> weights, prices;
  atlas::Rational constant, divisor;
  if (average) {
    divisor = average->divisor;
    for (auto source : average->sources) {
      weights.push_back(atlas::Rational::make(1).value());
      prices.push_back(price_of(source));
    }
  } else if (affine) {
    constant = affine->constant;
    divisor = affine->divisor;
    weights = affine->weights;
    for (std::size_t n = 0; n < affine->sources.size(); ++n) {
      auto price = price_of(affine->sources[n]);
      if (relative) {
        const auto anchor = std::find_if(
            catalog_->definitions().anchors.begin(), catalog_->definitions().anchors.end(),
            [&](const auto &a) { return a.id == relative->anchors[n]; });
        price = must(atlas::subtract(price, anchor->value), "settlement-relative allocation");
      }
      prices.push_back(price);
    }
  } else
    throw std::runtime_error("ALLOCATION_ECONOMICS: unsupported quote proposal");
  const auto evaluated = atlas::contracts::evaluate_affine(constant, divisor, weights, prices);
  if (!evaluated || evaluated.value() != group.target_price)
    throw std::runtime_error("ALLOCATION_ECONOMICS: quote identity");
}
} // namespace marketlab

namespace marketlab {
// Synthetic participants must not bypass financial refusal by avoiding the client gateway.
void SegmentGateway::validate_match(std::uint32_t instrument, const OrderRequest &request,
                                    const EngineResult &result) const {
  if (!result.accepted())
    return;
  const auto *spec = catalog_->find(atlas::InstrumentId::generated(1, instrument).value());
  ClientOrder order;
  order.request.instrument_id = spec->id.bytes();
  order.request.child_id = atlas::ChildId::generated(config_.producer_prefix, 1).value().bytes();
  order.request.side = static_cast<std::uint8_t>(
      request.side == Side::Buy ? wire::SideCode::buy_value : wire::SideCode::sell_value);
  order.state.original = static_cast<std::uint64_t>(request.qty);
  for (const auto &execution : result.executions) {
    order.state.filled += static_cast<std::uint64_t>(execution.qty);
    auto group = execution_group(order, *spec, execution, order.request.child_id);
    validate_execution_group(group, *spec);
    if (!wire::encode(group))
      throw std::runtime_error("ALLOCATION_PRECISION: synthetic execution frame");
  }
}
} // namespace marketlab
