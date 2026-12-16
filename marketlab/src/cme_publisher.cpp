// Encode the six pinned SBE templates from complete LAB events and frozen catalog
// definitions. V2 delivery streams use continuous independent sequence counters,
// exact allowlists/effective matching policies and native incremental recovery
// cuts. This publisher does not implement or authorize an engine-native decoder.
#include "marketlab/cme_publisher.hpp"

#include "marketlab/lab_segments.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string_view>

namespace marketlab {

namespace wire = atlas::wire;

namespace {
using Bytes = std::vector<std::uint8_t>;
constexpr std::int64_t kNullPrice = std::numeric_limits<std::int64_t>::max();
constexpr std::int32_t kNullInt = std::numeric_limits<std::int32_t>::max();
constexpr std::int64_t kUnit = 1'000'000'000; // CME decimals have exponent -9
constexpr std::uint8_t kNullSettlement = 0x80;
// MatchEventIndicator bits
constexpr std::uint8_t kLastTrade = 1, kLastQuote = 4, kLastImplied = 16, kEndOfEvent = 128;
constexpr std::size_t kPacketHeader = 12, kMessageHeader = 10, kIndicator = 8;

// Little-endian fields in declaration order; `size` fails loudly if a block's length is wrong.
struct Writer {
  Bytes out;
  // Append one fixed-width integer in little-endian wire order, preserving signed bits.
  template <class T> Writer &put(T value) {
    const auto v = static_cast<std::uint64_t>(value);
    for (std::size_t k = 0; k < sizeof(T); ++k)
      out.push_back(static_cast<std::uint8_t>(v >> (8 * k)));
    return *this;
  }
  // Write a bounded fixed-width character field and pad its unused suffix with NULs.
  Writer &text(std::string_view s, std::size_t width) {
    if (s.size() > width)
      throw std::logic_error("CME text field is too short for " + std::string(s));
    out.insert(out.end(), s.begin(), s.end());
    out.resize(out.size() + width - s.size());
    return *this;
  }
  // Encode the standard three-byte dimensions after proving the u8 count fits.
  Writer &group(std::uint16_t block, std::size_t count) {
    if (count > 255)
      throw std::logic_error("CME group is too long");
    return put(block).put(static_cast<std::uint8_t>(count));
  }
  // The second group of book and trade messages, always empty: no order-level data.
  Writer &no_orders(std::uint16_t block) { return put(block).text("", 5).put(std::uint8_t{0}); }
  // Prove the authored fixed block consumed exactly its pinned byte width.
  void size(std::size_t expected) const {
    if (out.size() != expected)
      throw std::logic_error("CME block has the wrong length");
  }
};

// Frame one SBE message with explicit schema/version and total byte length.
Bytes message(std::uint16_t block, std::uint16_t id, const Bytes &body) {
  Writer w;
  w.put(static_cast<std::uint16_t>(kMessageHeader + body.size()))
      .put(block)
      .put(id)
      .put(std::uint16_t{1})   // schema
      .put(std::uint16_t{13}); // version
  w.out.insert(w.out.end(), body.begin(), body.end());
  return w.out;
}

// Fills packets in order, continuing from `sequence`.
Packets pack(const std::vector<Bytes> &messages, std::uint32_t &sequence, std::uint64_t utc) {
  Packets out;
  auto next = sequence;
  for (const auto &m : messages) {
    if (kPacketHeader + m.size() > CmePublisher::kMaxPacket)
      throw std::logic_error("CME message exceeds a packet");
    if (out.empty() || out.back().size() + m.size() > CmePublisher::kMaxPacket) {
      if (next == std::numeric_limits<std::uint32_t>::max())
        throw std::overflow_error("NATIVE_SEQUENCE_EXHAUSTED");
      out.push_back(Writer{}.put(++next).put(utc).out);
    }
    out.back().insert(out.back().end(), m.begin(), m.end());
  }
  sequence = next;
  return out;
}

// Convert scaled book units to SBE decimal mantissas with overflow refusal.
std::int64_t mantissa(std::int64_t value) {
  std::int64_t out = 0;
  if (__builtin_mul_overflow(value, kUnit, &out))
    throw std::logic_error("value does not fit a CME decimal");
  return out;
}
// Require exact representability at the native nine-decimal exponent.
std::int64_t decimal(const atlas::Rational &value) {
  const auto v = atlas::multiply(value, atlas::Rational::make(kUnit).value());
  if (!v || v.value().denominator() != 1)
    throw std::logic_error("value does not fit a CME decimal");
  return v.value().numerator();
}
// Narrow native quantity only after proving the signed SBE field range.
std::int32_t quantity(std::uint64_t value) {
  if (value >= static_cast<std::uint64_t>(kNullInt))
    throw std::logic_error("quantity does not fit a CME field");
  return static_cast<std::int32_t>(value);
}
// Convert the frozen UTC representation to the native trade-date unit.
std::uint16_t trade_date(std::uint64_t utc) {
  return static_cast<std::uint16_t>(utc / 86'400'000'000'000ULL);
}

// "YYYY-MM-DDTHH:MM:SSZ", already validated by the catalog.
std::uint64_t utc_ns(const std::string &t) {
  using namespace std::chrono;
  const auto n = [&](std::size_t at, std::size_t width) { return std::stoi(t.substr(at, width)); };
  const sys_days day = year{n(0, 4)} / month{static_cast<unsigned>(n(5, 2))} /
                       std::chrono::day{static_cast<unsigned>(n(8, 2))};
  const auto at = day + hours{n(11, 2)} + minutes{n(14, 2)} + seconds{n(17, 2)};
  return static_cast<std::uint64_t>(duration_cast<nanoseconds>(at.time_since_epoch()).count());
}

// Map normalized LAB trading permissions to the supported native status subset.
std::uint8_t status_code(std::uint8_t normalized) {
  switch (static_cast<wire::TradingStateCode>(normalized)) {
  case wire::TradingStateCode::closed_value:
    return 4;
  case wire::TradingStateCode::preopen_value:
    return 21;
  case wire::TradingStateCode::open_value:
    return 17;
  case wire::TradingStateCode::halted_value:
    return 2;
  case wire::TradingStateCode::expired_value:
    return 18;
  default:
    return 20;
  }
}

// Resolve a supported LAB strategy family to its native definition subtype.
std::string_view subtype(atlas::Family family) {
  switch (family) {
  case atlas::Family::sp:
  case atlas::Family::mixed_sp:
    return "SP";
  case atlas::Family::sd:
    return "SD";
  case atlas::Family::aq:
    return "AQ";
  case atlas::Family::bf:
  case atlas::Family::mixed_bf:
  case atlas::Family::mixed_calendars:
    return "BF";
  case atlas::Family::cf:
    return "CF";
  case atlas::Family::ratio:
    return "RATIO"; // LAB code
  case atlas::Family::ea:
    return "EA";
  case atlas::Family::sa:
    return "SA";
  case atlas::Family::fs:
    return "FS";
  case atlas::Family::ab:
    return "AB";
  case atlas::Family::pk:
    return "PK";
  case atlas::Family::ai:
    return "AI";
  default:
    throw std::logic_error("strategy family has no CME subtype here");
  }
}

// FIX UnderlyingProduct, as in the reference captures.
std::uint8_t underlying(const std::string &group) {
  return group == "ENERGY" ? 16 : group == "EQUITY" ? 5 : group == "RATES" ? 14 : 12; // 12: other
}
} // namespace

// Preserve legacy construction while making every v2 behavior explicitly selected.
CmePublisher::CmePublisher(const atlas::Catalog &catalog, std::uint32_t channel)
    : CmePublisher(catalog, channel, Options{}) {}

// Resolve only selected futures definitions; policy letters come from exact IDs.
CmePublisher::CmePublisher(const atlas::Catalog &catalog, std::uint32_t channel, Options options)
    : channel_(channel), options_(std::move(options)) {
  cut_.channel_id = options_.incremental_channel ? options_.incremental_channel : channel;
  // Both modes take the incremental channel's manifest epoch. Every committed manifest
  // binds epoch 1, so mode V1's released epoch-one bytes stay identical. Mode V2 also
  // requires the admitted owner context, and its owner epoch must be the same manifest
  // fact: the two arrive by separate paths, so a disagreement means a miswired caller
  // and is refused here rather than producing a cut the aggregate would contradict.
  cut_.channel_epoch = options_.epoch;
  if (options_.recovery_mode == atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v2) {
    if (!options_.owner || options_.owner->channel_epoch == 0 ||
        options_.owner->owner_channel_id != cut_.channel_id ||
        options_.owner->channel_epoch != options_.epoch)
      throw std::invalid_argument(
          "RECOVERY_CONTRACT_UNAVAILABLE: mode V2 requires the admitted native owner context");
  }
  const auto &data = catalog.definitions();
  for (const auto &s : data.instruments) {
    const bool strategy =
        s.kind == atlas::InstrumentKind::strategy || s.kind == atlas::InstrumentKind::futures_uds;
    if (s.layout_channel.value() != channel ||
        (!strategy && s.kind != atlas::InstrumentKind::future))
      continue;
    if (options_.incremental_channel &&
        std::find(options_.allowlist.begin(), options_.allowlist.end(), s.id) ==
            options_.allowlist.end())
      continue;
    Instrument i;
    i.spec = &s;
    i.asset = strategy ? catalog.find(s.legs.at(0).instrument)->product : s.product;
    const auto override = options_.matching_policies.find(local_id(s.id));
    const auto policy_id =
        override == options_.matching_policies.end() ? s.matching_policy : override->second;
    const auto policy = std::find_if(data.matching.begin(), data.matching.end(),
                                     [&](const auto &p) { return p.id == policy_id; });
    if (policy == data.matching.end())
      throw std::invalid_argument("catalog has no such matching policy");
    i.algorithm = "FACOKQST"[static_cast<std::size_t>(policy->algorithm)];
    for (const auto &profile : data.profiles)
      if (std::find(s.profiles.begin(), s.profiles.end(), profile.id) != s.profiles.end())
        i.implied_levels = std::max(i.implied_levels, static_cast<int>(profile.implied_levels));
    // GBI advertises the implied price levels the LAB source publishes (the profile's), not the
    // route depth `native_depth`: profile 8 composes at depth 1 yet publishes two levels.
    instruments_.emplace(s.id.bytes(), std::move(i));
  }
  if (options_.incremental_channel && instruments_.size() != options_.allowlist.size())
    throw std::invalid_argument(
        "CHANNEL_ALLOWLIST: native definition unsupported or source-mismatched");
}

// Advance the instrument-native RptSeq domain, refusing exhaustion before wrap.
std::uint32_t next_report(std::uint32_t &sequence);

// Apply one source packet; only its final event-end produces native delivery.
Packets CmePublisher::apply(std::span<const std::uint8_t> packet, std::uint64_t utc) {
  const auto d = wire::decode_market(packet);
  if (!d || d.frame->channel_id != channel_)
    throw std::logic_error("CmePublisher: not a valid packet of this channel");
  Packets out;
  for (const auto &m : d.frame->messages) {
    const auto find = [&](const wire::Id &id) -> Instrument * {
      const auto i = instruments_.find(id);
      return i == instruments_.end() ? nullptr : &i->second;
    };
    if (const auto *s = std::get_if<wire::SecurityStatus>(&m.payload)) {
      if (Instrument *i = find(s->instrument_id.value())) {
        i->status = status_code(s->normalized_state);
        i->updated = utc;
        event_.statuses.push_back(i);
      }
    } else if (const auto *t = std::get_if<wire::Trade>(&m.payload)) {
      if (Instrument *i = find(t->instrument_id)) {
        i->updated = utc;
        event_.trades.push_back(
            {local_id(i->spec->id), next_report(i->sequence), t->price, t->quantity, 0, 0, '2'});
      }
    } else if (const auto *b = std::get_if<wire::BookDelta>(&m.payload)) {
      if (Instrument *i = find(b->instrument_id)) {
        i->updated = utc;
        book(*i, *b);
      }
    } else if (std::holds_alternative<wire::EventEnd>(m.payload)) {
      auto done = finish(utc);
      out.insert(out.end(), std::make_move_iterator(done.begin()),
                 std::make_move_iterator(done.end()));
    }
  }
  return out;
}

// Refuse RptSeq exhaustion independently of packet sequence exhaustion.
std::uint32_t next_report(std::uint32_t &sequence) {
  if (sequence == UINT32_MAX)
    throw std::overflow_error("NATIVE_REPORT_SEQUENCE_EXHAUSTED");
  return ++sequence;
}

// LAB names prices; CME names one-based levels, and inserting or deleting one shifts those below.
void CmePublisher::book(Instrument &i, const wire::BookDelta &b) {
  const bool implied = b.domain != static_cast<std::uint8_t>(wire::BookDomainCode::explicit_value),
             sell = b.side != static_cast<std::uint8_t>(wire::SideCode::buy_value);
  i.shows_implied |= implied; // the opening event clears every book side that will be published
  auto &side = i.depth[implied][sell];
  auto &out = implied ? event_.implied : event_.quotes;
  const auto add = [&](auto at, std::uint8_t action) {
    const auto rank = sell ? std::distance(side.begin(), at) : std::distance(at, side.end()) - 1;
    out.push_back({local_id(i.spec->id), next_report(i.sequence), at->first, at->second,
                   static_cast<std::uint8_t>(rank + 1), action,
                   implied ? (sell ? 'F' : 'E') : (sell ? '1' : '0')});
  };
  if (b.action == static_cast<std::uint8_t>(wire::BookOperationCode::clear_side_value)) {
    while (!side.empty()) {
      add(side.begin(), 2);
      side.erase(side.begin());
    }
    return;
  }
  const auto at = side.find(b.price.value());
  if (!b.quantity) {
    if (at == side.end())
      throw std::logic_error("CmePublisher: deleted level is unknown");
    add(at, 2);
    side.erase(at);
  } else if (at == side.end()) {
    add(side.emplace(*b.price, *b.quantity).first, 0);
  } else {
    at->second = *b.quantity;
    add(at, 1);
  }
}

// Encode buffered records with one final event-end marker and advance the native cut.
Packets CmePublisher::finish(std::uint64_t utc) {
  std::vector<Bytes> messages;
  std::vector<std::size_t> indicators; // where each message keeps its event flags
  for (const Instrument *i : event_.statuses) {
    Writer w;
    w.put(utc)
        .text(i->spec->group, 6)
        .text(i->asset, 6)
        .put(static_cast<std::int32_t>(local_id(i->spec->id)))
        .put(trade_date(utc))
        .put(std::uint8_t{0})
        .put(*i->status)
        .put(static_cast<std::uint8_t>(*i->status == 2 ? 5 : 0)) // halt: unknown reason
        .put(std::uint8_t{0})
        .size(30);
    messages.push_back(message(30, 30, w.out));
    indicators.push_back(kMessageHeader + 26);
  }
  const auto entries = [&](const std::vector<Entry> &list, bool trade, std::uint8_t last) {
    constexpr std::size_t kEntry = 32;
    constexpr std::size_t kFit =
        (kMaxPacket - kPacketHeader - kMessageHeader - 11 - 3 - 8) / kEntry;
    for (std::size_t from = 0; from < list.size(); from += kFit) {
      const std::size_t count = std::min(kFit, list.size() - from);
      Writer w;
      w.put(utc)
          .put(static_cast<std::uint8_t>(from + count == list.size() ? last : 0))
          .text("", 2)
          .group(kEntry, count);
      for (std::size_t k = from; k < from + count; ++k) {
        const Entry &e = list[k];
        w.put(mantissa(e.price))
            .put(quantity(e.quantity))
            .put(static_cast<std::int32_t>(e.security))
            .put(e.sequence)
            .put(trade ? 0 : kNullInt) // number of orders
            .put(e.level)              // of a trade: no aggressor side
            .put(e.action);
        if (trade)
          w.put(std::numeric_limits<std::uint32_t>::max()).text("", 2); // no trade entry ID
        else
          w.put(static_cast<std::uint8_t>(e.type)).put(kNullInt).text("", 1);
      }
      w.no_orders(trade ? 16 : 24);
      messages.push_back(message(11, trade ? 48 : 46, w.out));
      indicators.push_back(kMessageHeader + kIndicator);
    }
  };
  entries(event_.trades, true, kLastTrade);
  entries(event_.quotes, false, kLastQuote);
  entries(event_.implied, false, kLastImplied);
  event_ = {};
  if (messages.empty())
    return {};
  // Refuse the event domain before allocating packet sequence numbers or changing
  // the actionable cut; a failed final event must not leave a partially advanced cut.
  if (cut_.event_ordinal == UINT64_MAX)
    throw std::overflow_error("NATIVE_EVENT_SEQUENCE_EXHAUSTED");
  messages.back()[indicators.back()] |= kEndOfEvent;
  auto packets = pack(messages, sequence_, utc);
  cut_.packet_sequence = sequence_;
  ++cut_.event_ordinal;
  cut_.message_ordinal = 0;
  cut_packet_messages_ = 0;
  // Native messages include their own byte length; the final cut is the last
  // complete message in the last packet, rather than the source LAB ordinal.
  for (std::size_t at = 12; at < packets.back().size();) {
    const auto &packet = packets.back();
    at += static_cast<std::size_t>(packet[at]) + (static_cast<std::size_t>(packet[at + 1]) << 8);
    ++cut_packet_messages_;
    if (at < packet.size())
      ++cut_.message_ordinal;
  }
  return packets;
}

// Encode one frozen allowlisted definition loop using the effective matching policies.
Packets CmePublisher::definitions(std::uint64_t utc) const {
  std::vector<const Instrument *> listed;
  for (const auto &[id, i] : instruments_)
    if (i.status)
      listed.push_back(&i);
  std::vector<Bytes> messages;
  for (const Instrument *i : listed) {
    const auto &s = *i->spec;
    const bool spread = !s.legs.empty();
    const unsigned scale = s.pricing.scale;
    std::int64_t factor = kUnit; // 10^-scale
    for (unsigned k = 0; k < scale; ++k)
      factor /= 10;
    const auto step = s.pricing.bands.front().step;
    const auto tick = atlas::multiply(step, atlas::Rational::make(kUnit / factor).value()).value();
    const std::string &alias = s.aliases.front();
    const std::string &maturity = s.lifecycle.maturity;

    Writer w;
    w.put(static_cast<std::uint8_t>(i == listed.back() ? kEndOfEvent : 0))
        .put(static_cast<std::uint32_t>(listed.size()))
        .text("A", 1)
        .put(i->updated)
        .put(*i->status)
        .put(static_cast<std::int16_t>(cut_.channel_id))
        .put(static_cast<std::uint8_t>(s.segment.value()))
        .put(underlying(s.group))
        .text("XLAB", 4)
        .text(s.group, 6)
        .text(i->asset, 6)
        // Two catalog aliases are longer than CME's 20 characters.
        .text(alias.size() <= 20 ? alias : "LAB:ID:" + std::to_string(local_id(s.id)), 20)
        .put(static_cast<std::int32_t>(local_id(s.id)))
        .text("FUT", 6)
        .text(spread ? "FMXXXX" : "FXXXXX", 6)
        .put(static_cast<std::uint16_t>(std::stoi(maturity.substr(0, 4))))
        .put(static_cast<std::uint8_t>(std::stoi(maturity.substr(5, 2))))
        .put(static_cast<std::uint8_t>(std::stoi(maturity.substr(8, 2))))
        .put(std::uint8_t{255}) // week
        .text("USD", 3);
    const char user_defined = s.kind == atlas::InstrumentKind::futures_uds ? 'Y' : 'N';
    const auto traded = [&] {
      w.put(static_cast<std::uint8_t>(i->algorithm))
          .put(static_cast<std::uint32_t>(s.quantity.lot_quantum))
          .put(static_cast<std::uint32_t>(s.quantity.maximum))
          .put(decimal(tick))
          .put(factor);
    };
    const auto unknown = [&] { // reference price to price variation
      w.put(kNullPrice).put(kNullSettlement).put(kNullInt).put(kNullInt);
      w.put(kNullPrice).put(kNullPrice).put(kNullPrice);
    };
    if (spread) {
      w.text(subtype(s.family), 5).put(static_cast<std::uint8_t>(user_defined));
      traded();
      w.put(std::uint8_t{255}) // display format
          .put(kNullPrice)     // price ratio
          .put(std::int8_t{127})
          .text("CTRCT", 30);
      unknown();
      w.text("\xff\xff", 2) // fractions
          .put(std::uint16_t{65535})
          .text("", 5 + 6 + 6)
          .put(std::numeric_limits<std::uint64_t>::max())
          .text("", 35)
          .size(255);
    } else {
      w.text("USD", 3);
      traded();
      w.text("\xff\xff\xff", 3) // fractions, display format
          .text("", 30)         // unit of measure
          .put(decimal(s.multiplier));
      unknown();
      w.put(kNullInt) // decay
          .put(std::uint16_t{65535})
          .put(kNullInt) // original size, multiplier, unit, flow schedule
          .put(kNullInt)
          .put(std::int8_t{127})
          .put(std::int8_t{127})
          .put(decimal(atlas::multiply(step, s.multiplier).value()))
          .put(static_cast<std::uint8_t>(user_defined))
          .put(std::uint16_t{65535})
          .put(std::numeric_limits<std::uint64_t>::max())
          .size(224);
    }
    w.group(9, 1).put(std::uint8_t{7}).put(utc_ns(s.lifecycle.cutoff_utc)); // last eligible trade
    w.group(4, i->shows_implied ? 2 : 1)
        .text("GBX", 3)
        .put(static_cast<std::int8_t>(MarketDataPublisher::kDisplayedLevels));
    if (i->shows_implied)
      w.text("GBI", 3).put(static_cast<std::int8_t>(i->implied_levels));
    const bool negative = s.pricing.lower && s.pricing.lower->numerator() < 0;
    w.group(4, 1).put(1u | (negative ? 1u << 10 : 0u) |
                      (s.lab_implied_eligibility ? 1u << 19 : 0u));
    w.group(5, 0); // lot rules
    if (spread) {
      w.group(18, s.legs.size());
      for (const auto &leg : s.legs) {
        const auto ratio = leg.signed_contract_ratio;
        if (ratio < -127 || ratio > 127)
          throw std::logic_error("leg ratio does not fit a CME field");
        w.put(static_cast<std::int32_t>(local_id(leg.instrument)))
            .put(static_cast<std::uint8_t>(ratio > 0 ? 1 : 2))
            .put(static_cast<std::int8_t>(ratio > 0 ? ratio : -ratio))
            .put(kNullPrice)
            .put(kNullInt);
      }
    }
    messages.push_back(message(spread ? 255 : 224, spread ? 56 : 54, w.out));
  }
  std::uint32_t sequence = 0;
  return pack(messages, options_.incremental_channel ? definition_sequence_ : sequence, utc);
}

// Freeze native book state at the last complete incremental cut for one auxiliary loop.
Packets CmePublisher::snapshot(std::uint64_t utc) const {
  std::vector<Bytes> messages;
  const auto total = static_cast<std::uint32_t>(std::count_if(
      instruments_.begin(), instruments_.end(), [](const auto &i) { return i.second.status; }));
  for (const auto &[id, i] : instruments_) {
    if (!i.status)
      continue;
    Writer w;
    w.put(sequence_)
        .put(total)
        .put(static_cast<std::int32_t>(local_id(i.spec->id)))
        .put(i.sequence)
        .put(utc)
        .put(i.updated)
        .put(trade_date(utc))
        .put(*i.status)
        .put(kNullPrice)
        .put(kNullPrice)
        .put(kNullPrice)
        .size(59);
    std::size_t count = 0;
    for (const auto &domain : i.depth)
      count += domain[0].size() + domain[1].size();
    w.group(22, count);
    for (int implied = 0; implied < 2; ++implied)
      for (int sell = 0; sell < 2; ++sell) {
        std::int8_t level = 0;
        const auto add = [&](const auto &l) {
          w.put(mantissa(l.first))
              .put(quantity(l.second))
              .put(kNullInt)
              .put(++level)
              .put(std::uint16_t{65535})
              .put(std::uint8_t{255})
              .put(kNullSettlement)
              .put(static_cast<std::uint8_t>(implied ? (sell ? 'F' : 'E') : (sell ? '1' : '0')));
        };
        const auto &side = i.depth[implied][sell];
        if (sell)
          std::for_each(side.begin(), side.end(), add);
        else
          std::for_each(side.rbegin(), side.rend(), add); // best first
      }
    messages.push_back(message(59, 52, w.out));
  }
  std::uint32_t sequence = 0;
  return pack(messages, options_.incremental_channel ? snapshot_sequence_ : sequence, utc);
}

// Build the versioned native recovery aggregate for mode V2; see the header contract.
std::string CmePublisher::native_aggregate(std::string_view source_json,
                                           const wire::Id &snapshot_id) const {
  const auto &owner = *options_.owner;
  const auto source = nlohmann::json::parse(source_json);
  // Restore the native cut: the source reply names the LAB delivery domain.
  const nlohmann::json native_cut{{"channel_id", cut_.channel_id},
                                  {"channel_epoch", std::to_string(cut_.channel_epoch)},
                                  {"packet_sequence", std::to_string(cut_.packet_sequence)},
                                  {"message_ordinal", cut_.message_ordinal},
                                  {"event_ordinal", std::to_string(cut_.event_ordinal)}};
  // Freeze the full owner allowlist: recovery establishes one coherent channel
  // baseline, so every allowlisted instrument appears exactly once with a definition,
  // a status and a report baseline, including the untouched empty ones.
  std::map<std::string, const atlas::InstrumentSpec *> scope;
  std::map<std::string, std::uint32_t> baselines;
  for (const auto &[key, instrument] : instruments_) {
    (void)key;
    // An instrument that was never activated has no published status, so this owner
    // boundary cannot yet produce a complete coherent aggregate for the whole scope.
    if (!instrument.status)
      return {};
    const auto hex = instrument.spec->id.hex();
    scope.emplace(hex, instrument.spec);
    baselines.emplace(hex, instrument.sequence);
  }
  if (scope.empty())
    return {};

  // Index the source rows by instrument so the owner scope drives the output order
  // rather than the source's own ordering.
  std::map<std::string, nlohmann::json> definitions, states;
  for (const auto &row : source.at("definitions"))
    definitions.emplace(row.at("instrument").at("id").get<std::string>(), row);
  for (const auto &row : source.at("states"))
    states.emplace(row.at("instrument_id").get<std::string>(), row);

  nlohmann::json definition_array = nlohmann::json::array();
  nlohmann::json state_array = nlohmann::json::array();
  nlohmann::json baseline_array = nlohmann::json::array();
  for (const auto &[hex, spec] : scope) {
    (void)spec;
    const auto definition = definitions.find(hex);
    const auto state = states.find(hex);
    // Preserve immutable economics and the full empty-instrument scope: a missing
    // source definition or status is an incomplete boundary, not an omission.
    if (definition == definitions.end() || state == states.end())
      return {};
    definition_array.push_back(definition->second);
    state_array.push_back(state->second);
    // Zero is NEVER_UPDATED. It is a U32S decimal string, not a positive counter.
    baseline_array.push_back(
        {{"instrument_id", hex}, {"last_report_sequence", std::to_string(baselines.at(hex))}});
  }

  // Depth rows are ordered by InstrumentId, then BUY before SELL, then best-first
  // price. Each row's sequence is replaced with that instrument's native baseline, and
  // a row for a never-updated instrument cannot exist.
  const auto depth_array = [&](const char *name) -> std::optional<nlohmann::json> {
    std::vector<nlohmann::json> rows;
    for (const auto &row : source.at(name)) {
      const auto hex = row.at("instrument_id").get<std::string>();
      const auto baseline = baselines.find(hex);
      if (baseline == baselines.end() || baseline->second == 0)
        return std::nullopt;
      auto copy = row;
      copy["instrument_sequence"] = std::to_string(baseline->second);
      rows.push_back(std::move(copy));
    }
    std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) {
      const auto left = a.at("instrument_id").template get<std::string>();
      const auto right = b.at("instrument_id").template get<std::string>();
      if (left != right)
        return left < right;
      const auto left_side = a.at("side").template get<std::string>();
      const auto right_side = b.at("side").template get<std::string>();
      if (left_side != right_side)
        return left_side == "BUY";
      // Best first: a buy side descends in price, a sell side ascends.
      const auto left_price = std::stoll(a.at("price").template get<std::string>());
      const auto right_price = std::stoll(b.at("price").template get<std::string>());
      return left_side == "BUY" ? left_price > right_price : left_price < right_price;
    });
    nlohmann::json out = nlohmann::json::array();
    for (auto &row : rows)
      out.push_back(std::move(row));
    return out;
  };
  const auto direct = depth_array("direct_depth");
  const auto implied = depth_array("implied_depth");
  if (!direct || !implied)
    return {};

  // Spec 02 §8.4.2: the count is message_ordinal + 1 only when the cut is the last
  // complete message of its packet. Check it against the packet as sent; refuse otherwise.
  const auto message_count = cut_.message_ordinal + 1;
  if (cut_packet_messages_ != message_count)
    return {};
  nlohmann::json aggregate{{"schema_version", "atlas-native-market-snapshot/2"},
                           {"format_version", 2},
                           {"snapshot_id", atlas::id_hex(snapshot_id)},
                           {"run_id", atlas::id_hex(owner.run_id)},
                           {"config_hash", atlas::hash_hex({owner.config_hash})},
                           {"catalog_hash", atlas::hash_hex({owner.catalog_hash})},
                           {"run_manifest_sha256", atlas::hash_hex({owner.run_manifest_sha256})},
                           {"shared_bundle_root", atlas::hash_hex({owner.shared_bundle_root})},
                           {"native_layout_sha256", atlas::hash_hex({owner.native_layout_sha256})},
                           {"cut", native_cut},
                           {"cut_packet_message_count", message_count},
                           {"definitions", std::move(definition_array)},
                           {"states", std::move(state_array)},
                           {"direct_depth", *direct},
                           {"implied_depth", *implied},
                           {"native_report_baselines", std::move(baseline_array)}};
  // Validate the new aggregate against the trusted schema and semantics before it is
  // sent, so a malformed aggregate never reaches a receiver.
  const auto encoded = aggregate.dump();
  const std::span<const std::uint8_t> view{reinterpret_cast<const std::uint8_t *>(encoded.data()),
                                           encoded.size()};
  wire::NativeSnapshotContext context;
  context.run_id = owner.run_id;
  context.config_hash = owner.config_hash;
  context.catalog_hash = owner.catalog_hash;
  context.run_manifest_sha256 = owner.run_manifest_sha256;
  context.shared_bundle_root = owner.shared_bundle_root;
  context.native_layout_sha256 = owner.native_layout_sha256;
  auto validated = wire::validate_native_market_snapshot(view, context, cut_);
  if (!validated)
    return {};
  return validated.value();
}

// Reuse the frozen source state and unchanged ALRC carrier, replacing every cut
// and instrument sequence with its native domain before hashing/chunking again.
Packets CmePublisher::recover(std::span<const std::uint8_t> bytes, MarketDataPublisher &source) {
  const auto decoded = wire::decode_recovery(bytes);
  if (!decoded || decoded.consumed != bytes.size() ||
      decoded.frame->channel_id != cut_.channel_id ||
      decoded.frame->channel_epoch != cut_.channel_epoch)
    return {};
  const auto *request = std::get_if<wire::SnapshotRequest>(&decoded.frame->payload);
  if (!request)
    return {};
  const bool mode_v2 =
      options_.recovery_mode == atlas::contracts::NativeRecoveryMode::lab_alrc_native_cut_v2;
  auto output = [&](wire::RecoveryPayload payload) {
    auto frame =
        wire::encode(wire::RecoveryFrame{decoded.frame->run_id, cut_.channel_id, cut_.channel_epoch,
                                         decoded.frame->request_id, std::move(payload)});
    if (!frame)
      throw std::logic_error("invalid native recovery frame");
    return frame.value();
  };
  // A request on another channel or epoch is not addressed to this owner and gets no
  // reply (the server then closes the connection). A request on this channel and epoch
  // but naming another run gets an explicit reject in both modes, so a client can tell
  // a wrong run from a lost reply. Mode V2 compares the admitted owner's run here; mode
  // V1 forwards the run and lets the LAB source's silence produce the same reject below.
  if (mode_v2 && decoded.frame->run_id != options_.owner->run_id)
    return {output(
        wire::RecoveryReject{static_cast<std::uint16_t>(wire::ReasonCode::config_mismatch_value),
                             {"request outside this run"}})};
  if (cut_.event_ordinal == 0 ||
      (request->after_cut && request->after_cut->event_ordinal > cut_.event_ordinal))
    return {output(
        wire::RecoveryReject{static_cast<std::uint16_t>(wire::ReasonCode::session_not_ready_value),
                             {"native cut unavailable"}})};
  auto query = *decoded.frame;
  auto &scope = std::get<wire::SnapshotRequest>(query.payload);
  if (scope.scope.value.empty())
    for (const auto &[id, instrument] : instruments_) {
      (void)instrument;
      scope.scope.value.push_back(id);
    }
  for (const auto &id : scope.scope.value)
    if (!instruments_.contains(id))
      return {output(wire::RecoveryReject{
          static_cast<std::uint16_t>(wire::ReasonCode::unsupported_definition_value),
          {"instrument outside native allowlist"}})};
  scope.after_cut.reset();
  // The LAB source and the native owner have independent epoch domains, so both halves
  // of the source identity are remapped rather than only the channel; the native cut is
  // restored afterwards, below, when the aggregate is rewritten. Mode V1 addresses the
  // source by its own live identity. Mode V2 addresses it by the admitted owner context,
  // and first checks that context against the live source: both sides of that check
  // are in the source LAB domain, so no native epoch is compared with a LAB epoch. A
  // mismatch is a run-configuration fault and is refused explicitly, instead of
  // surfacing as the source's silence.
  query.channel_id = channel_;
  query.channel_epoch = source.cut().channel_epoch;
  if (mode_v2) {
    if (options_.owner->source_lab_channel_id != source.cut().channel_id ||
        options_.owner->source_lab_epoch != source.cut().channel_epoch)
      return {output(
          wire::RecoveryReject{static_cast<std::uint16_t>(wire::ReasonCode::config_mismatch_value),
                               {"source LAB identity differs from the admitted owner"}})};
    query.channel_id = options_.owner->source_lab_channel_id;
    query.channel_epoch = options_.owner->source_lab_epoch;
  }
  const auto encoded = wire::encode(query);
  if (!encoded)
    return {};
  std::string json;
  wire::Id snapshot_id{};
  for (const auto &reply : source.recover(encoded.value())) {
    const auto frame = wire::decode_recovery(reply);
    if (!frame)
      throw std::logic_error("invalid source recovery");
    if (const auto *reject = std::get_if<wire::RecoveryReject>(&frame.frame->payload))
      return {output(*reject)};
    if (const auto *chunk = std::get_if<wire::SnapshotChunk>(&frame.frame->payload)) {
      snapshot_id = chunk->snapshot_id;
      json.append(reinterpret_cast<const char *>(chunk->content.value.data()),
                  chunk->content.value.size());
    }
  }
  // The source answers nothing to a request it does not own (another run). Refuse that
  // here, ahead of both mode paths: either path would otherwise parse an empty document
  // and throw, ending the live run instead of rejecting one client.
  if (json.empty())
    return {output(
        wire::RecoveryReject{static_cast<std::uint16_t>(wire::ReasonCode::config_mismatch_value),
                             {"request outside this run"}})};
  if (mode_v2) {
    // Mode V2 rewrites the whole aggregate: the native cut, the frozen owner context,
    // the cut packet's message count and explicitly named report baselines in which
    // zero is NEVER_UPDATED. No raw source `instrument_cuts` survives.
    json = native_aggregate(json, snapshot_id);
    if (json.empty())
      return {output(wire::RecoveryReject{
          static_cast<std::uint16_t>(wire::ReasonCode::recovery_incomplete_value),
          {"native aggregate incomplete at this owner boundary"}})};
  } else {
    // Mode V1 executes its unchanged output path, replacing only the cut and the
    // instrument sequences. Its baseline-zero issue is retained as a negative
    // compatibility fixture rather than being silently repaired here.
    auto document = nlohmann::json::parse(json);
    document["cut"] = {{"channel_id", cut_.channel_id},
                       {"channel_epoch", std::to_string(cut_.channel_epoch)},
                       {"packet_sequence", std::to_string(cut_.packet_sequence)},
                       {"message_ordinal", cut_.message_ordinal},
                       {"event_ordinal", std::to_string(cut_.event_ordinal)}};
    for (const char *name : {"instrument_cuts", "direct_depth", "implied_depth"})
      for (auto &row : document[name]) {
        auto id =
            atlas::InstrumentId::parse(row["instrument_id"].get<std::string>()).value().bytes();
        row["instrument_sequence"] = std::to_string(instruments_.at(id).sequence);
      }
    json = document.dump();
  }
  const auto hash = atlas::sha256(json).bytes;
  constexpr std::size_t width = 60000;
  const auto count = static_cast<std::uint16_t>((json.size() + width - 1) / width);
  Packets replies;
  for (std::uint16_t index = 0; index < count; ++index) {
    auto part = json.substr(index * width, width);
    replies.push_back(output(
        wire::SnapshotChunk{snapshot_id, cut_, index, count, hash, {{part.begin(), part.end()}}}));
  }
  replies.push_back(output(wire::SnapshotComplete{snapshot_id, cut_, hash}));
  return replies;
}

} // namespace marketlab
