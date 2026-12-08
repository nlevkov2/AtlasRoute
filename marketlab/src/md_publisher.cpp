#include "marketlab/md_publisher.hpp"

#include "marketlab/digest.hpp"

#include <atlas/core/config.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <fstream>
#include <iterator>
#include <stdexcept>

namespace marketlab {

namespace wire = atlas::wire;
using Json = nlohmann::json; // sorted keys: dump() is the canonical compact form

namespace {
constexpr std::size_t kDatagramHeader = 50;
constexpr std::size_t kDefinitionChunk = 1'024;
constexpr std::size_t kSnapshotChunk = 60'000;

constexpr std::uint8_t code(auto value) { return static_cast<std::uint8_t>(value); }

template <class T, class E> T must(atlas::Result<T, E> r, const char *what) {
  if (!r)
    throw std::logic_error(what);
  return r.value();
}

wire::Hash hash_of(std::string_view bytes) { return atlas::sha256(bytes).bytes; }

std::uint8_t side_code(Side s) {
  return code(s == Side::Buy ? wire::SideCode::buy_value : wire::SideCode::sell_value);
}

// Permission bits: order admission, implication, proxy reference valid. None unless OPEN.
std::uint16_t permissions(const PublishedInstrument &i, atlas::TradingState state) {
  if (state != atlas::TradingState::open)
    return 0;
  return static_cast<std::uint16_t>(0b101 | (i.implied ? 0b010 : 0));
}

atlas::TradingState current(const PublishedInstrument &i) {
  return i.state ? i.state() : atlas::TradingState::open;
}

wire::TradingStateCode state_code(atlas::TradingState state) {
  switch (state) {
  case atlas::TradingState::closed:
    return wire::TradingStateCode::closed_value;
  case atlas::TradingState::preopen:
    return wire::TradingStateCode::preopen_value;
  case atlas::TradingState::open:
    return wire::TradingStateCode::open_value;
  case atlas::TradingState::halted:
    return wire::TradingStateCode::halted_value;
  case atlas::TradingState::expired:
    return wire::TradingStateCode::expired_value;
  case atlas::TradingState::unknown:
    break;
  }
  return wire::TradingStateCode::unknown_value;
}
const char *state_name(atlas::TradingState state) {
  static constexpr const char *kNames[] = {"UNKNOWN", "CLOSED", "PREOPEN",
                                           "OPEN",    "HALTED", "EXPIRED"};
  return kNames[static_cast<std::size_t>(state)];
}

wire::SecurityStatus status(const PublishedInstrument &i, atlas::TradingState state,
                            std::uint64_t version, std::optional<std::uint8_t> activation) {
  return {i.id.bytes(),
          {},
          code(state_code(state)),
          code(state_code(state)),
          permissions(i, state),
          activation,
          version};
}
std::optional<std::uint8_t> activation(const PublishedInstrument &i) {
  return i.activation ? std::optional(i.activation()) : std::nullopt;
}

Json id_json(const atlas::InstrumentId &id) { return id.hex(); }
} // namespace

std::map<std::string, std::string> load_definitions(const std::filesystem::path &catalog_file,
                                                    const atlas::ContentHash &expected) {
  std::ifstream in(catalog_file, std::ios::binary);
  const std::string bytes{std::istreambuf_iterator<char>(in), {}};
  if (!in || atlas::sha256(bytes) != expected)
    throw std::runtime_error("catalog file does not match the bundle: " + catalog_file.string());
  std::map<std::string, std::string> out;
  const Json catalog = Json::parse(bytes);
  for (const auto &i : catalog.at("instruments"))
    out.emplace(i.at("id").get<std::string>(), i.dump());
  return out;
}

MarketDataPublisher::MarketDataPublisher(ChannelConfig config,
                                         std::vector<PublishedInstrument> instruments)
    : config_(config) {
  if (config_.channel == 0 || config_.epoch == 0 || instruments.empty())
    throw std::invalid_argument("MarketDataPublisher: missing channel identity or instruments");
  for (auto &i : instruments) {
    if (!i.book || !i.id.valid() || i.definition_json.empty())
      throw std::invalid_argument("MarketDataPublisher: incomplete instrument");
    states_.push_back({std::move(i), {}, {}, 0, atlas::TradingState::open, 1});
  }
  cut_.channel_id = config_.channel;
  cut_.channel_epoch = config_.epoch;
}

// Split one event's records into datagrams; EventEnd closes the event and moves the cut.
Packets MarketDataPublisher::emit(std::vector<wire::MarketPayload> records) {
  const std::uint64_t ordinal = cut_.event_ordinal + 1;
  records.push_back(
      wire::EventEnd{static_cast<std::uint32_t>(records.size()), config_.catalog_epoch});
  Packets out;
  wire::MarketDatagram datagram{
      config_.run_id, config_.channel, config_.epoch, cut_.packet_sequence + 1, {}};
  std::size_t size = kDatagramHeader;
  auto flush = [&] {
    out.push_back(must(wire::encode(datagram, kMaxDatagram), "invalid market datagram"));
    digest_ = chain(digest_, out.back());
    cut_.message_ordinal = static_cast<std::uint32_t>(datagram.messages.size() - 1);
    cut_.packet_sequence = datagram.packet_sequence++;
    datagram.messages.clear();
    size = kDatagramHeader;
  };
  for (auto &r : records) {
    const wire::MarketDatagram single{
        config_.run_id, config_.channel, config_.epoch, datagram.packet_sequence, {{ordinal, r}}};
    const std::size_t bytes =
        must(wire::encode(single, kMaxDatagram), "invalid market record").size() - kDatagramHeader;
    if (size + bytes > kMaxDatagram)
      flush();
    size += bytes;
    datagram.messages.push_back({ordinal, std::move(r)});
  }
  flush();
  cut_.event_ordinal = ordinal;
  return out;
}

Packets MarketDataPublisher::open() {
  if (cut_.event_ordinal != 0)
    throw std::logic_error("MarketDataPublisher: channel already open");
  std::vector<wire::MarketPayload> records;
  for (const auto &s : states_) {
    const std::string &json = s.spec.definition_json;
    const auto count =
        static_cast<std::uint16_t>((json.size() + kDefinitionChunk - 1) / kDefinitionChunk);
    for (std::uint16_t k = 0; k < count; ++k) {
      const std::string part = json.substr(k * kDefinitionChunk, kDefinitionChunk);
      records.push_back(wire::DefinitionChunk{
          s.spec.id.bytes(), k, count, hash_of(json), {{part.begin(), part.end()}}});
    }
  }
  for (auto &s : states_) {
    s.published = current(s.spec);
    s.activation = activation(s.spec);
    records.push_back(status(s.spec, s.published, s.capability_version, s.activation));
    for (const auto domain :
         {wire::BookDomainCode::explicit_value, wire::BookDomainCode::disseminated_implied_value})
      if (domain == wire::BookDomainCode::explicit_value || s.spec.implied_depth)
        for (const Side side : {Side::Buy, Side::Sell}) // gives an empty book a sequence to cut at
          records.push_back(wire::BookDelta{s.spec.id.bytes(),
                                            s.spec.definition_version,
                                            ++s.sequence,
                                            code(domain),
                                            side_code(side),
                                            code(wire::BookOperationCode::clear_side_value),
                                            {},
                                            {},
                                            {}});
  }
  return emit(std::move(records));
}

void MarketDataPublisher::update(State &s, wire::BookDomainCode domain, Depth after,
                                 std::vector<wire::MarketPayload> &records) {
  Depth &shown = domain == wire::BookDomainCode::explicit_value ? s.displayed : s.displayed_implied;
  for (const Side side : {Side::Buy, Side::Sell}) {
    const auto &before = shown[static_cast<std::size_t>(side)];
    const auto &now = after[static_cast<std::size_t>(side)];
    auto delta = [&](wire::BookOperationCode op, Price price, std::optional<std::uint64_t> qty) {
      records.push_back(wire::BookDelta{s.spec.id.bytes(),
                                        s.spec.definition_version,
                                        ++s.sequence,
                                        code(domain),
                                        side_code(side),
                                        code(op),
                                        {},
                                        price,
                                        qty});
    };
    for (const auto &[price, qty] : before)
      if (!now.contains(price))
        delta(wire::BookOperationCode::delete_price_value, price, {});
    for (const auto &[price, qty] : now)
      if (const auto old = before.find(price); old == before.end() || old->second != qty)
        delta(wire::BookOperationCode::upsert_price_value, price, static_cast<std::uint64_t>(qty));
  }
  shown = std::move(after);
}

Packets MarketDataPublisher::publish() {
  if (cut_.event_ordinal == 0)
    throw std::logic_error("MarketDataPublisher: open the channel first");
  std::vector<wire::MarketPayload> records;
  bool changed = false;
  const auto trade_id =
      [this] { // the channel's third part of the ID space, after gateway and snapshot
        const std::uint64_t counter =
            (static_cast<std::uint64_t>(config_.channel) << 56) | (1ULL << 54) | next_trade_++;
        return must(atlas::CommandId::generated(config_.producer_prefix, counter), "trade ID")
            .bytes();
      };
  for (auto &s : states_) { // before any book record of the same event
    const auto active = activation(s.spec);
    if (const auto now = current(s.spec); now != s.published || active != s.activation) {
      changed = true;
      s.published = now;
      s.activation = active;
      records.push_back(status(s.spec, now, ++s.capability_version, active));
    }
  }
  for (auto &s : states_) {
    if (!s.spec.book->has_changes())
      continue;
    changed = true;
    for (const auto &t : s.spec.book->take_changes().trades)
      records.push_back(wire::Trade{
          s.spec.id.bytes(),
          s.spec.definition_version,
          ++s.sequence,
          trade_id(),
          t.price,
          static_cast<std::uint64_t>(t.qty),
          code(s.spec.domain),
          wire::SourceTime{1, 1, code(wire::ClockDomainCode::virtual_logical_value), now_},
          {},
          code(wire::VolumeRoleCode::canonical_native_value)});
    Depth now;
    for (const auto &l : s.spec.book->levels()) // best first per side
      if (auto &side = now[static_cast<std::size_t>(l.side)]; side.size() < kDisplayedLevels)
        side.emplace(l.price, l.qty);
    update(s, wire::BookDomainCode::explicit_value, std::move(now), records);
  }
  if (!changed)
    return {};
  for (auto &s : states_) // any source book can move an implied price
    if (s.spec.implied_depth) {
      Depth now;
      for (const Side resting : {Side::Buy, Side::Sell})
        for (const auto &level :
             s.spec.implied_depth(resting == Side::Buy ? Side::Sell : Side::Buy))
          now[static_cast<std::size_t>(resting)].insert(level);
      update(s, wire::BookDomainCode::disseminated_implied_value, std::move(now), records);
    }
  if (records.empty())
    return {};
  return emit(std::move(records));
}

std::string MarketDataPublisher::snapshot_json(const wire::Id &snapshot_id,
                                               const std::vector<const State *> &scope) const {
  Json definitions = Json::array(), states = Json::array(), depth = Json::array(),
       implied = Json::array(), cuts = Json::array();
  for (const State *s : scope) {
    definitions.push_back({{"capability_version", "1"},
                           {"instrument", Json::parse(s->spec.definition_json)},
                           {"source_namespace", "LAB"}});
    const bool open = s->published == atlas::TradingState::open;
    states.push_back({{"capability_version", std::to_string(s->capability_version)},
                      {"implication_permission", open && s->spec.implied},
                      {"instrument_id", id_json(s->spec.id)},
                      {"normalized_state", state_name(s->published)},
                      {"order_permission", open},
                      {"proxy_reference_valid", open},
                      {"raw_state", state_name(s->published)}});
    if (s->activation)
      states.back()["activation_state"] =
          std::array{"INACTIVE", "WAITING", "ACTIVE"}.at(*s->activation - 1U);
    const std::string sequence = std::to_string(s->sequence);
    cuts.push_back({{"instrument_id", id_json(s->spec.id)}, {"instrument_sequence", sequence}});
    const auto levels = [&](const Depth &displayed, const char *domain, Json &out) {
      for (const Side side : {Side::Buy, Side::Sell})
        for (const auto &[price, qty] : displayed[static_cast<std::size_t>(side)])
          out.push_back({{"action", "UPSERT_PRICE"},
                         {"definition_version", std::to_string(s->spec.definition_version)},
                         {"domain", domain},
                         {"instrument_id", id_json(s->spec.id)},
                         {"instrument_sequence", sequence},
                         {"price", std::to_string(price)},
                         {"quantity", std::to_string(qty)},
                         {"side", side == Side::Buy ? "BUY" : "SELL"}});
    };
    levels(s->displayed, "EXPLICIT", depth);
    levels(s->displayed_implied, "DISSEMINATED_IMPLIED", implied);
  }
  return Json{{"format_version", 1},
              {"snapshot_id", atlas::id_hex(snapshot_id)},
              {"run_id", atlas::id_hex(config_.run_id)},
              {"config_hash", atlas::hash_hex({config_.config_hash})},
              {"catalog_hash", atlas::hash_hex({config_.catalog_hash})},
              {"cut",
               {{"channel_id", cut_.channel_id},
                {"channel_epoch", std::to_string(cut_.channel_epoch)},
                {"packet_sequence", std::to_string(cut_.packet_sequence)},
                {"message_ordinal", cut_.message_ordinal},
                {"event_ordinal", std::to_string(cut_.event_ordinal)}}},
              {"definitions", std::move(definitions)},
              {"states", std::move(states)},
              {"direct_depth", std::move(depth)},
              {"implied_depth", std::move(implied)},
              {"instrument_cuts", std::move(cuts)}}
      .dump();
}

Packets MarketDataPublisher::recover(std::span<const std::uint8_t> request) {
  const auto d = wire::decode_recovery(request);
  if (!d || d.consumed != request.size() || d.frame->run_id != config_.run_id ||
      d.frame->channel_id != config_.channel || d.frame->channel_epoch != config_.epoch)
    return {};
  const auto *m = std::get_if<wire::SnapshotRequest>(&d.frame->payload);
  if (!m)
    return {};
  auto frame = [&](wire::RecoveryPayload payload) {
    return must(wire::encode(wire::RecoveryFrame{config_.run_id, config_.channel, config_.epoch,
                                                 d.frame->request_id, std::move(payload)}),
                "invalid recovery frame");
  };
  auto reject = [&](wire::ReasonCode reason, const char *why) {
    return Packets{frame(wire::RecoveryReject{static_cast<std::uint16_t>(reason), {why}})};
  };
  if (cut_.event_ordinal == 0)
    return reject(wire::ReasonCode::session_not_ready_value, "channel not open");
  if (m->after_cut && m->after_cut->event_ordinal > cut_.event_ordinal)
    return reject(wire::ReasonCode::invalid_request_value, "requested cut is in the future");
  std::vector<const State *> scope;
  for (const auto &s : states_)
    if (m->scope.value.empty() || std::find(m->scope.value.begin(), m->scope.value.end(),
                                            s.spec.id.bytes()) != m->scope.value.end())
      scope.push_back(&s);
  if (!m->scope.value.empty() && scope.size() != m->scope.value.size())
    return reject(wire::ReasonCode::unsupported_definition_value, "instrument not on this channel");

  // Snapshot IDs use their own half of the channel's counter space (gateway IDs use the other).
  const std::uint64_t counter =
      (static_cast<std::uint64_t>(config_.channel) << 56) | (1ULL << 55) | next_snapshot_++;
  const wire::Id id =
      must(atlas::CommandId::generated(config_.producer_prefix, counter), "snapshot ID").bytes();
  const std::string json = snapshot_json(id, scope);
  const wire::Hash whole = hash_of(json);
  const auto count =
      static_cast<std::uint16_t>((json.size() + kSnapshotChunk - 1) / kSnapshotChunk);
  Packets out;
  for (std::uint16_t k = 0; k < count; ++k) {
    const std::string part = json.substr(k * kSnapshotChunk, kSnapshotChunk);
    out.push_back(
        frame(wire::SnapshotChunk{id, cut_, k, count, whole, {{part.begin(), part.end()}}}));
  }
  out.push_back(frame(wire::SnapshotComplete{id, cut_, whole}));
  return out;
}

} // namespace marketlab
