// Handwritten bounded primitive, frame and semantic validation for LAB v1. Field
// order comes from the reviewed registry expansion; framing and financial semantics
// remain explicit here. Native SBE and runtime session/recovery reducers are absent.
#include <algorithm>
#include <atlas/wire/codec.hpp>
#include <bit>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>
namespace atlas::wire {
namespace {
struct Failure {
  Error error;
};
// Throw only inside a pure boundary; public entry points convert to explicit errors.
void require(bool ok, Error error = Error::domain) {
  if (!ok)
    throw Failure{error};
}
// Reject all-zero identities/hashes without relying on host object representation.
template <std::size_t N> bool nonzero(const std::array<std::uint8_t, N> &v) {
  return std::any_of(v.begin(), v.end(), [](auto b) { return b != 0; });
}
// Enum admission is explicit; pre-existing Task 1A enum ordinals are never reused.
void code(std::uint64_t value, std::uint64_t maximum) { require(value > 0 && value <= maximum); }
// Native wire quantities use u64 storage but cannot exceed signed financial limits.
void quantity(std::uint64_t value, bool positive = false) {
  require(value <= static_cast<std::uint64_t>(INT64_MAX) && (!positive || value > 0));
}
// Unchanged types have primitive validation; these overloads add record semantics.
template <class T> void semantic(const T &) {}
// Enforce MoneyRecord domain relationships after primitive validation and before exposing the
// record.
void semantic(const MoneyRecord &v) { require(v.currency_id > 0); }
// Enforce ChannelCut domain relationships after primitive validation and before exposing the
// record.
void semantic(const ChannelCut &v) {
  require(v.channel_id && v.channel_epoch && v.packet_sequence && v.event_ordinal);
}
// Enforce Fence domain relationships after primitive validation and before exposing the record.
void semantic(const Fence &v) {
  require(!v.watermarks.value.empty());
  std::set<std::uint32_t> channels;
  for (const auto &c : v.watermarks.value)
    require(channels.insert(c.channel_id).second);
}
// Enforce RecoveryCut domain relationships after primitive validation and before exposing the
// record.
void semantic(const RecoveryCut &v) { require(v.session_epoch && v.account_revision); }
// Enforce SessionLimits domain relationships after primitive validation and before exposing the
// record.
void semantic(const SessionLimits &v) {
  require(v.heartbeat_interval_ns && v.missed_intervals && v.new_rate && v.new_burst &&
          v.control_rate && v.control_burst && v.command_capacity && v.retained_reports &&
          v.replay_max_records && v.replay_max_records <= 1024 && v.max_frame_bytes >= 44 &&
          v.max_frame_bytes <= 65536);
}
// Enforce SessionReady domain relationships after primitive validation and before exposing the
// record.
void semantic(const SessionReady &v) { require(v.next_command_seq && v.catalog_epoch); }
// Enforce NewOrder domain relationships after primitive validation and before exposing the record.
void semantic(const NewOrder &v) {
  require(v.catalog_epoch && v.definition_version);
  code(v.side, 2);
  code(v.order_type, 1);
  code(v.tif, 2);
  quantity(v.quantity, true);
}
// Enforce ReplayReports domain relationships after primitive validation and before exposing the
// record.
void semantic(const ReplayReports &v) {
  require(v.first_report_seq && v.last_report_seq >= v.first_report_seq && v.max_records &&
          v.max_records <= 1024);
}
// Enforce Heartbeat domain relationships after primitive validation and before exposing the record.
// Heartbeat tokens are arbitrary u64 values; a present zero echo is not an absent token.
void semantic(const Heartbeat &) {}
// Enforce Reject domain relationships after primitive validation and before exposing the record.
void semantic(const Reject &v) {
  code(v.reason, 20);
  if (v.original_command_seq)
    require(*v.original_command_seq > 0);
}
// Enforce OrderState domain relationships after primitive validation and before exposing the
// record.
void semantic(const OrderState &v) {
  quantity(v.original, true);
  quantity(v.filled);
  quantity(v.leaves);
  require(v.filled <= v.original && v.leaves <= v.original - v.filled);
  code(v.lifecycle, 3);
  code(v.cancel_state, 5);
  require((v.lifecycle == 3) == v.terminal_reason.has_value());
  if (v.lifecycle == 3) {
    require(v.leaves == 0);
    code(*v.terminal_reason, 7);
  }
}
// Enforce OrderReport domain relationships after primitive validation and before exposing the
// record.
void semantic(const OrderReport &v) {
  if (v.original_command_seq)
    require(*v.original_command_seq > 0);
}
// Enforce ExecutionFragment domain relationships after primitive validation and before exposing the
// record.
void semantic(const ExecutionFragment &v) {
  require(v.group_version && v.fragment_count && v.fragment_count <= 64 &&
          v.fragment_index < v.fragment_count && !v.fragment.value.empty());
}
// Enforce Correction domain relationships after primitive validation and before exposing the
// record.
void semantic(const Correction &v) {
  require(v.prior_group_version);
  code(v.reason, 4);
}
// Validate nested report bodies after Reader is defined; nested replay is forbidden.
void original_body(const OriginalReport &v);
// Enforce OriginalReport domain relationships after primitive validation and before exposing the
// record.
void semantic(const OriginalReport &v) {
  require(v.wire_sequence && v.type >= 8 && v.type <= 20 && v.type != 12 && v.type != 15 &&
          v.type != 17 && v.type != 19);
  original_body(v);
}
// Enforce ReplayBatch domain relationships after primitive validation and before exposing the
// record.
void semantic(const ReplayBatch &v) {
  require(v.first_original_seq && v.last_original_seq >= v.first_original_seq &&
          !v.records.value.empty());
  std::uint64_t prior = 0;
  for (const auto &r : v.records.value) {
    require(r.wire_sequence >= v.first_original_seq && r.wire_sequence <= v.last_original_seq &&
            r.wire_sequence > prior);
    prior = r.wire_sequence;
  }
}
// Enforce RecoveryRequired domain relationships after primitive validation and before exposing the
// record.
void semantic(const RecoveryRequired &v) { code(v.reason, 20); }
// Enforce PublicationFence domain relationships after primitive validation and before exposing the
// record.
void semantic(const PublicationFence &v) { require(v.terminal_report_seq); }
// Enforce UDSLeg domain relationships after primitive validation and before exposing the record.
void semantic(const UDSLeg &v) {
  code(v.side, 2);
  quantity(v.ratio, true);
}
// Enforce CreateUDS domain relationships after primitive validation and before exposing the record.
void semantic(const CreateUDS &v) {
  require(v.group_id && v.legs.value.size() >= 2);
  code(v.shape, 10);
}
// Enforce RFQAcknowledgement domain relationships after primitive validation and before exposing
// the record.
void semantic(const RFQAcknowledgement &v) {
  code(v.activation_state, 3);
  code(v.clock_domain, 4);
  if (v.wait_until && v.active_until)
    require(*v.wait_until <= *v.active_until);
}
// Enforce RecoverySnapshotChunk domain relationships after primitive validation and before exposing
// the record.
void semantic(const RecoverySnapshotChunk &v) {
  require(v.chunk_count && v.chunk_count <= 1024 && v.chunk_index < v.chunk_count &&
          !v.content.value.empty());
}
// Enforce PostingLeg domain relationships after primitive validation and before exposing the
// record.
void semantic(const PostingLeg &v) { require(v.position_change && v.policy_id); }
// Enforce Settlement domain relationships after primitive validation and before exposing the
// record.
void semantic(const Settlement &v) {
  require(v.currency_id == v.rounded.currency_id);
  auto amount = from_scaled(v.rounded.amount, 8);
  require(bool(amount));
  auto sum = add(amount.value(), v.residual);
  require(bool(sum) && sum.value() == v.exact);
}
// Enforce AllocationView domain relationships after primitive validation and before exposing the
// record.
void semantic(const AllocationView &v) {
  require(v.policy_id && v.signed_quantity);
  code(v.role, 3);
}
// Enforce EconomicGroup domain relationships after primitive validation and before exposing the
// record.
void semantic(const EconomicGroup &v) {
  require(v.group_version && !v.postings.value.empty());
  quantity(v.target_quantity, true);
  quantity(v.cumulative_target_quantity);
  quantity(v.target_leaves);
  require(v.cumulative_target_quantity >= v.target_quantity);
}
// Enforce SourceTime domain relationships after primitive validation and before exposing the
// record.
void semantic(const SourceTime &v) {
  require(v.source_clock_id && v.clock_epoch);
  code(v.domain, 4);
}
// Enforce DefinitionChunk domain relationships after primitive validation and before exposing the
// record.
void semantic(const DefinitionChunk &v) {
  require(v.count && v.count <= 1024 && v.index < v.count && !v.JSON_bytes.value.empty());
}
// Enforce BookDelta domain relationships after primitive validation and before exposing the record.
void semantic(const BookDelta &v) {
  require(v.definition_version && v.instrument_sequence);
  code(v.domain, 2);
  code(v.side, 2);
  code(v.action, 7);
  const bool rank = v.action <= 4,
             priced = v.action == 1 || v.action == 2 || v.action == 6 || v.action == 7,
             qty = v.action == 1 || v.action == 2 || v.action == 6;
  require(v.rank.has_value() == rank && v.price.has_value() == priced &&
          v.quantity.has_value() == qty);
  if (v.rank)
    require(*v.rank > 0 && *v.rank <= 10);
  if (v.quantity)
    quantity(*v.quantity, true); // LAB source semantics forbid zero insert/change/upsert.
}
// Enforce Trade domain relationships after primitive validation and before exposing the record.
void semantic(const Trade &v) {
  require(v.definition_version && v.instrument_sequence);
  quantity(v.quantity, true);
  code(v.quantity_domain, 3);
  code(v.volume_role, 3);
}
// Enforce SecurityStatus domain relationships after primitive validation and before exposing the
// record.
void semantic(const SecurityStatus &v) {
  require(v.instrument_id || v.product_group_id);
  if (v.product_group_id)
    require(*v.product_group_id > 0);
  code(v.normalized_state, 6);
  require(v.permission_bits <= 7 && v.capability_version);
  if (v.activation_state)
    code(*v.activation_state, 3);
}
// Enforce EventEnd domain relationships after primitive validation and before exposing the record.
void semantic(const EventEnd &v) { require(v.catalog_epoch); }
// Enforce SnapshotChunk domain relationships after primitive validation and before exposing the
// record.
void semantic(const SnapshotChunk &v) {
  require(v.count && v.count <= 1024 && v.index < v.count && !v.content.value.empty());
}
// Enforce RecoveryReject domain relationships after primitive validation and before exposing the
// record.
void semantic(const RecoveryReject &v) { code(v.reason, 20); }
// Enforce ClockStamp domain relationships after primitive validation and before exposing the
// record.
void semantic(const ClockStamp &v) {
  require(v.clock_id && v.clock_epoch);
  code(v.domain, 4);
}
// Enforce TraceNode domain relationships after primitive validation and before exposing the record.
// Validate a closed entity-reference namespace independently of its 16-byte identity.
void semantic(const EntityRef &v) { code(v.kind, 11); }
void semantic(const TraceNode &v) {
  require(v.producer_id && v.owner_sequence);
  code(v.stage, 60);
  code(v.outcome, 9);
  if (v.core_sequence)
    require(*v.core_sequence > 0);
}
// Enforce TraceEdge domain relationships after primitive validation and before exposing the record.
void semantic(const TraceEdge &v) {
  require(v.source != v.destination);
  code(v.kind, 8);
  code(v.quality, 5);
}
// Enforce ClockMapping domain relationships after primitive validation and before exposing the
// record.
void semantic(const ClockMapping &v) {
  require(v.monotonic.domain == 1 && v.realtime.domain == 2 &&
          v.monotonic.host_id == v.realtime.host_id && v.monotonic.boot_id == v.realtime.boot_id &&
          v.valid_from <= v.valid_until && v.mapping_version && !v.timescale.value.empty());
}
// Enforce Health domain relationships after primitive validation and before exposing the record.
void semantic(const Health &v) {
  require(v.producer_id && v.health_sequence);
  code(v.state, 4);
  code(v.upload_state, 4);
  code(v.clock_quality, 4);
  if (!v.capture_drops)
    require(!v.unavailable_reason.value.empty());
  if (v.captured_length && v.original_length)
    require(*v.captured_length <= *v.original_length);
}
// Enforce JournalInput domain relationships after primitive validation and before exposing the
// record.
// Physical journal fragments preserve one logical owner sequence and record ID.
void semantic(const JournalFragment &v) {
  require(v.group_version && v.count && v.count <= 1024 && v.index < v.count &&
          v.logical_type == 1 && !v.fragment.value.empty());
}
void semantic(const JournalInput &v) {
  auto result = validate_journal_json(v.schema_kind, v.canonical_json.value);
  require(bool(result), Error::json);
}
// Enforce Dequeue domain relationships after primitive validation and before exposing the record.
void semantic(const Dequeue &v) {
  require(v.core_sequence && v.producer_id && v.owner_sequence &&
          (v.applied_at.domain == 1 || v.applied_at.domain == 4));
}
// Enforce Timer domain relationships after primitive validation and before exposing the record.
void semantic(const Timer &v) {
  require(v.scheduled.host_id == v.fired.host_id && v.scheduled.boot_id == v.fired.boot_id &&
          v.scheduled.clock_id == v.fired.clock_id &&
          v.scheduled.clock_epoch == v.fired.clock_epoch && v.scheduled.domain == v.fired.domain);
}
// Enforce ChosenCopy domain relationships after primitive validation and before exposing the
// record.
void semantic(const ChosenCopy &v) {
  require(v.channel_id && v.channel_epoch && v.packet_sequence &&
          !v.all_observations.value.empty());
  require(std::find(v.all_observations.value.begin(), v.all_observations.value.end(),
                    v.chosen_observation) != v.all_observations.value.end());
}
// Enforce WorkerResult domain relationships after primitive validation and before exposing the
// record.
void semantic(const WorkerResult &v) {
  code(v.status, 6);
  if (v.status <= 2)
    require(v.remaining == 0);
}
#include "wire_fields.inc"
struct Writer {
  Bytes bytes;
  std::size_t limit{65536};
  // Grow only within a verified logical-record limit, never by native struct copies.
  void raw(std::span<const std::uint8_t> data) {
    require(data.size() <= limit - bytes.size(), Error::length);
    bytes.insert(bytes.end(), data.begin(), data.end());
  }
  // Emit a fixed-width integer using logical shifts; signed values use bit_cast.
  template <class T>
    requires std::is_integral_v<T>
  void operator()(T v) {
    if constexpr (std::is_same_v<T, bool>) {
      (*this)(static_cast<std::uint8_t>(v));
    } else {
      using U = std::make_unsigned_t<T>;
      auto u = std::bit_cast<U>(v);
      for (std::size_t i = 0; i < sizeof(T); ++i)
        bytes.push_back(static_cast<std::uint8_t>(u >> (8 * i)));
      require(bytes.size() <= limit, Error::length);
    }
  }
  // Emit identity/hash bytes in canonical serialized order.
  template <std::size_t N> void operator()(const std::array<std::uint8_t, N> &v) {
    require(nonzero(v));
    raw(v);
  }
  // Emit Task 1A's reduced rational, retaining positive denominator semantics.
  void operator()(const Rational &v) {
    (*this)(v.numerator());
    (*this)(v.denominator());
  }
  // Optional fields always carry a strict 0/1 presence tag.
  template <class T> void operator()(const std::optional<T> &v) {
    (*this)(std::uint8_t(v.has_value()));
    if (v)
      (*this)(*v);
  }
  // UTF-8 text has its field-specific u16 byte bound and no NUL.
  template <std::size_t N> void operator()(const Text<N> &v) {
    require(v.value.size() <= N && valid_utf8(v.value), Error::utf8);
    (*this)(static_cast<std::uint16_t>(v.value.size()));
    raw({reinterpret_cast<const std::uint8_t *>(v.value.data()), v.value.size()});
  }
  // Blob lengths use u32, independently of the outer frame envelope.
  template <std::size_t N> void operator()(const Blob<N> &v) {
    require(v.value.size() <= N, Error::length);
    (*this)(static_cast<std::uint32_t>(v.value.size()));
    raw(v.value);
  }
  // Repeating groups have explicit u16 counts and bounded owned storage.
  template <class T, std::size_t N> void operator()(const List<T, N> &v) {
    require(v.value.size() <= N, Error::capacity);
    (*this)(static_cast<std::uint16_t>(v.value.size()));
    for (const auto &x : v.value)
      (*this)(x);
  }
  // Generated traversal expands record order; it never writes through this const view.
  template <class T>
    requires(!std::is_integral_v<T>)
  void operator()(const T &v) {
    semantic(v);
    fields(*this, const_cast<T &>(v));
  }
};
struct Reader {
  std::span<const std::uint8_t> bytes;
  std::size_t offset{};
  // Obtain only verified bytes; each nested field shares this same bounded view.
  std::span<const std::uint8_t> take(std::size_t n) {
    require(n <= bytes.size() - offset, Error::length);
    auto out = bytes.subspan(offset, n);
    offset += n;
    return out;
  }
  // Decode fixed integers without alignment assumptions or implementation-defined casts.
  template <class T>
    requires std::is_integral_v<T>
  void operator()(T &v) {
    if constexpr (std::is_same_v<T, bool>) {
      std::uint8_t x{};
      (*this)(x);
      require(x <= 1);
      v = x != 0;
    } else {
      using U = std::make_unsigned_t<T>;
      U u{};
      auto data = take(sizeof(T));
      for (std::size_t i = 0; i < sizeof(T); ++i)
        u = static_cast<U>(u | (static_cast<U>(data[i]) << (8 * i)));
      v = std::bit_cast<T>(u);
    }
  }
  // Zero identities/hashes are invalid references, not optional values.
  template <std::size_t N> void operator()(std::array<std::uint8_t, N> &v) {
    auto data = take(N);
    std::copy(data.begin(), data.end(), v.begin());
    require(nonzero(v));
  }
  // Reject noncanonical rationals even when their mathematical value is representable.
  void operator()(Rational &v) {
    std::int64_t n{}, d{};
    (*this)(n);
    (*this)(d);
    auto x = Rational::make(n, d);
    require(bool(x) && x.value().numerator() == n && x.value().denominator() == d);
    v = x.value();
  }
  // Presence is exact and cannot accept nonzero flags as true.
  template <class T> void operator()(std::optional<T> &v) {
    std::uint8_t tag{};
    (*this)(tag);
    require(tag <= 1);
    if (tag) {
      T x{};
      (*this)(x);
      v = std::move(x);
    }
  }
  // Check byte length and availability before constructing a string.
  template <std::size_t N> void operator()(Text<N> &v) {
    std::uint16_t n{};
    (*this)(n);
    require(n <= N, Error::length);
    auto data = take(n);
    v.value.assign(reinterpret_cast<const char *>(data.data()), data.size());
    require(valid_utf8(v.value), Error::utf8);
  }
  // Check length against both field and enclosing frame before any allocation.
  template <std::size_t N> void operator()(Blob<N> &v) {
    std::uint32_t n{};
    (*this)(n);
    require(n <= N, Error::length);
    auto data = take(n);
    v.value.assign(data.begin(), data.end());
  }
  // Every supported element occupies at least one byte; this guards corrupt counts
  // before reserve, and nested readers enforce their own stronger field lengths.
  template <class T, std::size_t N> void operator()(List<T, N> &v) {
    std::uint16_t n{};
    (*this)(n);
    require(n <= N && n <= bytes.size() - offset, Error::capacity);
    v.value.reserve(n);
    for (std::uint16_t i = 0; i < n; ++i) {
      T x{};
      (*this)(x);
      v.value.push_back(std::move(x));
    }
  }
  // Never expose a partially read or semantically rejected record to the caller.
  template <class T>
    requires(!std::is_integral_v<T>)
  void operator()(T &v) {
    fields(*this, v);
    semantic(v);
  }
};
// Select a closed variant tag before interpreting its body; unknown financial types fail.
template <std::size_t I = 0, class Variant>
void read_variant(Reader &r, std::uint16_t type, Variant &out) {
  if constexpr (I < std::variant_size_v<Variant>) {
    if (type == I + 1) {
      std::variant_alternative_t<I, Variant> v{};
      r(v);
      out = std::move(v);
    } else
      read_variant<I + 1>(r, type, out);
  } else
    throw Failure{Error::type};
}
// Decode original report content under the same material v1 rules as live delivery.
void original_body(const OriginalReport &v) {
  Reader r{v.body.value};
  GatewayPayload payload;
  read_variant(r, v.type, payload);
  require(r.offset == r.bytes.size(), Error::trailing);
}
// Write one selected owned payload through the reviewed field traversal.
template <class Variant> void write_variant(Writer &w, const Variant &v) {
  std::visit([&](const auto &x) { w(x); }, v);
}
// Patch an already reserved little-endian u32 length, independent of host endian.
void length(Bytes &bytes, std::size_t at, std::size_t n) {
  require(n <= 65536, Error::length);
  for (unsigned i = 0; i < 4; ++i)
    bytes[at + i] = static_cast<std::uint8_t>(n >> (8 * i));
}
// Validate declared lengths before waiting for a complete input buffer.
std::optional<Error> prefix(std::span<const std::uint8_t> b, std::size_t at, std::size_t minimum,
                            std::size_t maximum, std::size_t &n) {
  if (b.size() < at + 4)
    return Error::need_more;
  n = 0;
  for (unsigned i = 0; i < 4; ++i)
    n |= static_cast<std::size_t>(b[at + i]) << (8 * i);
  if (n < minimum || n > maximum)
    return Error::length;
  if (b.size() < n)
    return Error::need_more;
  return std::nullopt;
}
// Translate boundary exceptions, including allocation failure, to an explicit error.
template <class F> Result<Bytes, Error> encoded(F fn, std::size_t limit = 65536) {
  try {
    Writer w;
    w.limit = limit;
    fn(w);
    return std::move(w.bytes);
  } catch (const Failure &f) {
    return Result<Bytes, Error>::failure(f.error);
  } catch (const std::bad_alloc &) {
    return Result<Bytes, Error>::failure(Error::capacity);
  }
}
// A complete body's unused bytes are material errors in v1.
void exhausted(const Reader &r) { require(r.offset == r.bytes.size(), Error::trailing); }
// Gateway sentinel exception is confined to connect/ready/handshake rejection.
void gateway_identity(const GatewayFrame &v) {
  require(v.endpoint_id >= 1 && v.endpoint_id <= 5);
  auto tag = v.payload.index() + 1;
  if (tag == 1 || tag == 2)
    require(v.wire_sequence == 0);
  else if (tag != 8)
    require(v.wire_sequence > 0);
  if (tag != 1 && !(tag == 8 && v.wire_sequence == 0))
    require(v.session_epoch > 0);
}
// Recovery cuts must belong to the header channel/reset epoch, including after_cut.
void recovery_identity(const RecoveryFrame &v) {
  require(v.channel_id && v.channel_epoch);
  std::visit(
      [&](const auto &p) {
        const ChannelCut *cut = nullptr;
        if constexpr (requires { p.cut; })
          cut = &p.cut;
        else if constexpr (requires { p.after_cut; }) {
          if (p.after_cut)
            cut = &*p.after_cut;
        }
        if (cut)
          require(cut->channel_id == v.channel_id && cut->channel_epoch == v.channel_epoch,
                  Error::scope);
      },
      v.payload);
}
} // namespace
const char *error_name(Error e) noexcept {
  switch (e) {
  case Error::none:
    return "FRAME_READY";
  case Error::need_more:
    return "NEED_MORE";
  case Error::length:
    return "LENGTH";
  case Error::version:
    return "VERSION";
  case Error::type:
    return "TYPE";
  case Error::domain:
    return "DOMAIN";
  case Error::utf8:
    return "UTF8";
  case Error::trailing:
    return "TRAILING";
  case Error::integrity:
    return "INTEGRITY";
  case Error::capacity:
    return "CAPACITY";
  case Error::crc:
    return "CRC32C";
  case Error::scope:
    return "SCOPE";
  case Error::json:
    return "TYPED_JSON";
  }
  return "INVALID_ERROR";
}
bool valid_utf8(std::string_view text) noexcept {
  for (std::size_t i = 0; i < text.size();) {
    auto a = static_cast<std::uint8_t>(text[i++]);
    if (a == 0)
      return false;
    if (a < 128)
      continue;
    unsigned count = 0;
    std::uint32_t value = 0, minimum = 0;
    if (a >= 0xc2 && a <= 0xdf) {
      count = 1;
      value = a & 31U;
      minimum = 0x80;
    } else if (a >= 0xe0 && a <= 0xef) {
      count = 2;
      value = a & 15U;
      minimum = 0x800;
    } else if (a >= 0xf0 && a <= 0xf4) {
      count = 3;
      value = a & 7U;
      minimum = 0x10000;
    } else
      return false;
    if (count > text.size() - i)
      return false;
    for (unsigned j = 0; j < count; ++j) {
      auto b = static_cast<std::uint8_t>(text[i++]);
      if ((b & 0xc0) != 0x80)
        return false;
      value = (value << 6) | (b & 63U);
    }
    if (value < minimum || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff))
      return false;
  }
  return true;
}
Result<Bytes, Error> encode(const GatewayFrame &v) {
  return encoded([&](Writer &w) {
    gateway_identity(v);
    w(std::uint32_t(0));
    w(std::uint16_t(1));
    w(static_cast<std::uint16_t>(v.payload.index() + 1));
    w(v.run_id);
    w(v.session_epoch);
    w(v.wire_sequence);
    w(v.endpoint_id);
    write_variant(w, v.payload);
    length(w.bytes, 0, w.bytes.size());
  });
}
Decoded<GatewayFrame> decode_gateway(std::span<const std::uint8_t> bytes) {
  std::size_t n{};
  if (auto e = prefix(bytes, 0, 44, 65536, n))
    return {*e, 0, {}};
  try {
    Reader r{bytes.first(n)};
    std::uint32_t len{};
    std::uint16_t version{}, type{};
    r(len);
    r(version);
    require(version == 1, Error::version);
    r(type);
    GatewayFrame v;
    r(v.run_id);
    r(v.session_epoch);
    r(v.wire_sequence);
    r(v.endpoint_id);
    read_variant(r, type, v.payload);
    exhausted(r);
    gateway_identity(v);
    return {Error::none, n, std::move(v)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
Result<Bytes, Error> encode(const MarketDatagram &v, std::size_t mtu) {
  return encoded([&](Writer &w) {
    require(mtu >= 50 && mtu <= 65507 && v.channel_id && v.channel_epoch && v.packet_sequence &&
            !v.messages.empty() && v.messages.size() <= UINT16_MAX);
    w.raw(std::array<std::uint8_t, 4>{'A', 'L', 'M', 'D'});
    w(std::uint32_t(0));
    w(std::uint16_t(1));
    w(std::uint16_t(0));
    w(v.run_id);
    w(v.channel_id);
    w(v.channel_epoch);
    w(v.packet_sequence);
    w(static_cast<std::uint16_t>(v.messages.size()));
    for (const auto &m : v.messages) {
      require(m.event_ordinal > 0);
      auto start = w.bytes.size();
      w(std::uint32_t(0));
      w(static_cast<std::uint16_t>(m.payload.index() + 1));
      w(std::uint16_t(0));
      w(m.event_ordinal);
      write_variant(w, m.payload);
      length(w.bytes, start, w.bytes.size() - start);
    }
    require(w.bytes.size() <= mtu, Error::length);
    length(w.bytes, 4, w.bytes.size());
  });
}
Decoded<MarketDatagram> decode_market(std::span<const std::uint8_t> bytes, std::size_t mtu) {
  if (mtu < 50 || mtu > 65507)
    return {Error::length, 0, {}};
  std::size_t n{};
  if (auto e = prefix(bytes, 4, 50, mtu, n))
    return {*e, 0, {}};
  try {
    require(std::equal(bytes.begin(), bytes.begin() + 4,
                       std::array<std::uint8_t, 4>{'A', 'L', 'M', 'D'}.begin()),
            Error::type);
    Reader r{bytes.first(n), 4};
    std::uint32_t len{};
    std::uint16_t version{}, flags{}, count{};
    r(len);
    r(version);
    require(version == 1, Error::version);
    r(flags);
    require(flags == 0);
    MarketDatagram v;
    r(v.run_id);
    r(v.channel_id);
    r(v.channel_epoch);
    r(v.packet_sequence);
    r(count);
    require(v.channel_id && v.channel_epoch && v.packet_sequence && count &&
            count <= (n - 50) / 16);
    v.messages.reserve(count);
    for (std::uint16_t i = 0; i < count; ++i) {
      std::uint32_t size{};
      std::uint16_t type{}, mf{};
      r(size);
      require(size >= 16 && size - 4 <= r.bytes.size() - r.offset, Error::length);
      Reader m{r.take(size - 4)};
      m(type);
      m(mf);
      require(mf == 0);
      MarketMessage message;
      m(message.event_ordinal);
      require(message.event_ordinal > 0);
      read_variant(m, type, message.payload);
      exhausted(m);
      v.messages.push_back(std::move(message));
    }
    exhausted(r);
    return {Error::none, n, std::move(v)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
Result<Bytes, Error> encode(const RecoveryFrame &v) {
  return encoded([&](Writer &w) {
    recovery_identity(v);
    w.raw(std::array<std::uint8_t, 4>{'A', 'L', 'R', 'C'});
    w(std::uint32_t(0));
    w(std::uint16_t(1));
    w(static_cast<std::uint16_t>(v.payload.index() + 1));
    w(v.run_id);
    w(v.channel_id);
    w(v.channel_epoch);
    w(v.request_id);
    write_variant(w, v.payload);
    length(w.bytes, 4, w.bytes.size());
  });
}
Decoded<RecoveryFrame> decode_recovery(std::span<const std::uint8_t> bytes) {
  std::size_t n{};
  if (auto e = prefix(bytes, 4, 56, 65536, n))
    return {*e, 0, {}};
  try {
    require(std::equal(bytes.begin(), bytes.begin() + 4,
                       std::array<std::uint8_t, 4>{'A', 'L', 'R', 'C'}.begin()),
            Error::type);
    Reader r{bytes.first(n), 4};
    std::uint32_t len{};
    std::uint16_t version{}, type{};
    r(len);
    r(version);
    require(version == 1, Error::version);
    r(type);
    RecoveryFrame v;
    r(v.run_id);
    r(v.channel_id);
    r(v.channel_epoch);
    r(v.request_id);
    read_variant(r, type, v.payload);
    exhausted(r);
    recovery_identity(v);
    return {Error::none, n, std::move(v)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
Result<Bytes, Error> encode(const EconomicGroup &v) {
  return encoded([&](Writer &w) { w(v); });
}
Decoded<EconomicGroup> decode_group(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > 65536)
    return {Error::length, 0, {}};
  try {
    Reader r{bytes};
    EconomicGroup v;
    r(v);
    exhausted(r);
    return {Error::none, bytes.size(), std::move(v)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
// Encode/decode the logical input body before/after checked physical fragmentation.
Result<Bytes, Error> encode_journal_input(const JournalInput &v) {
  return encoded([&](Writer &w) { w(v); }, 33554432);
}
Decoded<JournalInput> decode_journal_input(std::span<const std::uint8_t> bytes) {
  if (bytes.size() > 33554432)
    return {Error::length, 0, {}};
  try {
    Reader r{bytes};
    JournalInput input;
    r(input);
    exhausted(r);
    return {Error::none, bytes.size(), std::move(input)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
std::uint32_t crc32c(std::span<const std::uint8_t> bytes) noexcept {
  std::uint32_t crc = 0xffffffff;
  for (auto b : bytes) {
    crc ^= b;
    for (unsigned i = 0; i < 8; ++i)
      crc = (crc >> 1) ^ ((crc & 1) ? 0x82f63b78U : 0U);
  }
  return crc ^ 0xffffffff;
}
Result<Bytes, Error> encode(const JournalHeader &v) {
  return encoded([&](Writer &w) {
    code(v.kind, 2);
    require(v.producer_id);
    w.raw(std::array<std::uint8_t, 4>{'A', 'T', 'J', 'R'});
    w(std::uint16_t(1));
    w(v.kind);
    w(v.run_id);
    w(v.host_id);
    w(v.boot_id);
    w(v.producer_id);
    w(v.config_hash);
  });
}
Decoded<JournalHeader> decode_journal_header(std::span<const std::uint8_t> bytes) {
  if (bytes.size() < 92)
    return {Error::need_more, 0, {}};
  try {
    require(std::equal(bytes.begin(), bytes.begin() + 4,
                       std::array<std::uint8_t, 4>{'A', 'T', 'J', 'R'}.begin()),
            Error::type);
    Reader r{bytes.first(92), 4};
    std::uint16_t version{};
    r(version);
    require(version == 1, Error::version);
    JournalHeader v;
    r(v.kind);
    code(v.kind, 2);
    r(v.run_id);
    r(v.host_id);
    r(v.boot_id);
    r(v.producer_id);
    require(v.producer_id);
    r(v.config_hash);
    return {Error::none, 92, v};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  }
}
Result<Bytes, Error> encode(const JournalRecord &v) {
  return encoded([&](Writer &w) {
    require(v.owner_sequence);
    w(std::uint32_t(0));
    w(std::uint16_t(1));
    w(static_cast<std::uint16_t>(v.payload.index() + 1));
    w(v.owner_sequence);
    w(v.record_id);
    w(std::uint32_t(0));
    write_variant(w, v.payload);
    length(w.bytes, 32, w.bytes.size() - 36);
    length(w.bytes, 0, w.bytes.size() + 4);
    w(crc32c(w.bytes));
  });
}
Decoded<JournalRecord> decode_journal_record(std::span<const std::uint8_t> bytes) {
  std::size_t n{};
  if (auto e = prefix(bytes, 0, 40, 65536, n))
    return {*e, 0, {}};
  try {
    Reader r{bytes.first(n)};
    std::uint32_t len{}, payload_len{};
    std::uint16_t version{}, type{};
    r(len);
    r(version);
    require(version == 1, Error::version);
    r(type);
    JournalRecord v;
    r(v.owner_sequence);
    require(v.owner_sequence);
    r(v.record_id);
    r(payload_len);
    require(payload_len == n - 40, Error::length);
    Reader body{r.take(payload_len)};
    read_variant(body, type, v.payload);
    exhausted(body);
    std::uint32_t crc{};
    r(crc);
    require(crc == crc32c(bytes.first(n - 4)), Error::crc);
    return {Error::none, n, std::move(v)};
  } catch (const Failure &f) {
    return {f.error, 0, {}};
  } catch (const std::bad_alloc &) {
    return {Error::capacity, 0, {}};
  }
}
Result<bool, Error> validate_order(const NewOrder &o, std::uint32_t endpoint,
                                   const Catalog &catalog) {
  try {
    semantic(o);
    auto id = InstrumentId::parse(id_hex(o.instrument_id));
    require(bool(id));
    auto spec = catalog.find(id.value());
    require(spec && spec->endpoint.value() == endpoint, Error::scope);
    require(spec->catalog_epoch.value() == o.catalog_epoch &&
                spec->definition_version == o.definition_version,
            Error::scope);
    require(o.quantity >= static_cast<std::uint64_t>(spec->quantity.minimum) &&
            o.quantity <= static_cast<std::uint64_t>(spec->quantity.maximum) &&
            o.quantity % static_cast<std::uint64_t>(spec->quantity.lot_quantum) == 0);
    auto tif = o.tif == 1 ? TimeInForce::ioc : TimeInForce::day;
    require(std::find(spec->time_in_force.begin(), spec->time_in_force.end(), tif) !=
            spec->time_in_force.end());
    auto p = from_scaled(o.limit_price, spec->pricing.scale);
    require(bool(p));
    auto rounded = order_entry_tick(p.value(), spec->pricing.bands);
    require(bool(rounded) && rounded.value() == p.value());
    return true;
  } catch (const Failure &f) {
    return Result<bool, Error>::failure(f.error);
  }
}
ChunkAssembly::ChunkAssembly(std::size_t count, std::size_t bytes)
    : max_count_(count), max_bytes_(bytes) {}
Result<bool, Error> ChunkAssembly::add(Id id, std::uint16_t index, std::uint16_t count, Hash hash,
                                       std::span<const std::uint8_t> content,
                                       std::span<const std::uint8_t> metadata) {
  if (max_count_ == 0 || max_count_ > 1024 || max_bytes_ == 0 || max_bytes_ > 33554432)
    return Result<bool, Error>::failure(Error::capacity);
  if (!nonzero(id) || !nonzero(hash) || !count || count > max_count_ || index >= count ||
      content.empty() || metadata.size() > 65536)
    return Result<bool, Error>::failure(Error::domain);
  if (parts_.empty()) {
    id_ = id;
    hash_ = hash;
    metadata_.assign(metadata.begin(), metadata.end());
    parts_.resize(count);
  }
  if (id != id_ || hash != hash_ || count != parts_.size() ||
      !std::equal(metadata.begin(), metadata.end(), metadata_.begin(), metadata_.end()))
    return Result<bool, Error>::failure(Error::integrity);
  auto &part = parts_[index];
  if (part) {
    if (!std::equal(content.begin(), content.end(), part->begin(), part->end()))
      return Result<bool, Error>::failure(Error::integrity);
    return true;
  }
  if (content.size() > max_bytes_ - bytes_)
    return Result<bool, Error>::failure(Error::capacity);
  part = Bytes(content.begin(), content.end());
  bytes_ += content.size();
  return true;
}
Result<Bytes, Error> ChunkAssembly::complete() const {
  if (parts_.empty() || std::any_of(parts_.begin(), parts_.end(), [](const auto &p) { return !p; }))
    return Result<Bytes, Error>::failure(Error::need_more);
  Bytes result;
  result.reserve(bytes_);
  for (const auto &p : parts_)
    result.insert(result.end(), p->begin(), p->end());
  auto hash = sha256({reinterpret_cast<const char *>(result.data()), result.size()});
  if (hash.bytes != hash_)
    return Result<Bytes, Error>::failure(Error::integrity);
  return result;
}
} // namespace atlas::wire
