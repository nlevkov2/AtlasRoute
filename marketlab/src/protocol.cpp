#include "marketlab/protocol.hpp"

#include <type_traits>

namespace marketlab::wire {
namespace {

struct Writer {
    std::vector<std::uint8_t>& out;
    void uint(std::uint64_t v, int bytes) {
        for (int i = 0; i < bytes; ++i) out.push_back(static_cast<std::uint8_t>(v >> (8 * i)));
    }
    void u8(std::uint8_t v) { uint(v, 1); }
    void u16(std::uint16_t v) { uint(v, 2); }
    void u32(std::uint32_t v) { uint(v, 4); }
    void u64(std::uint64_t v) { uint(v, 8); }
    void i64(std::int64_t v) { uint(static_cast<std::uint64_t>(v), 8); }
    void id(const Id128& v) { out.insert(out.end(), v.begin(), v.end()); }
};

struct Reader {
    std::span<const std::uint8_t> in;
    std::size_t pos = 0;
    std::uint64_t uint(int bytes) {
        std::uint64_t v = 0;
        for (int i = 0; i < bytes; ++i) v |= static_cast<std::uint64_t>(in[pos++]) << (8 * i);
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(uint(1)); }
    std::uint16_t u16() { return static_cast<std::uint16_t>(uint(2)); }
    std::uint32_t u32() { return static_cast<std::uint32_t>(uint(4)); }
    std::uint64_t u64() { return uint(8); }
    std::int64_t i64() { return static_cast<std::int64_t>(uint(8)); }
    Id128 id() {
        Id128 v;
        for (auto& b : v) b = in[pos++];
        return v;
    }
};

// Fixed body sizes, indexed like Body.
constexpr std::size_t kBodyBytes[] = {
    4,                             // Connect
    20,                            // SessionReady
    16 + 4 + 1 + 1 + 8 + 8,        // NewOrder
    16,                            // CancelOrder
    16,                            // OrderStatus
    12,                            // ReplayReports
    0,                             // Heartbeat
    8 + 16 + 2 + 2 + 8,            // Reject
    16 + 16 + 4 + 1 + 1 + 1 + 8 * 4,  // ExecutionReport
};
static_assert(std::size(kBodyBytes) == std::variant_size_v<Body>);

void put(Writer& w, const Connect& m) { w.u32(m.account); }
void put(Writer& w, const SessionReady& m) {
    w.u64(m.next_inbound_sequence); w.u64(m.last_outbound_sequence); w.u32(m.heartbeat_ms);
}
void put(Writer& w, const NewOrder& m) {
    w.id(m.client_order_id); w.u32(m.instrument);
    w.u8(static_cast<std::uint8_t>(m.side)); w.u8(static_cast<std::uint8_t>(m.tif));
    w.i64(m.price); w.i64(m.qty);
}
void put(Writer& w, const CancelOrder& m) { w.id(m.client_order_id); }
void put(Writer& w, const OrderStatus& m) { w.id(m.client_order_id); }
void put(Writer& w, const ReplayReports& m) { w.u64(m.from_sequence); w.u32(m.count); }
void put(Writer&, const Heartbeat&) {}
void put(Writer& w, const Reject& m) {
    w.u64(m.ref_sequence); w.id(m.client_order_id);
    w.u16(static_cast<std::uint16_t>(m.code)); w.u16(m.detail); w.u64(m.expected_sequence);
}
void put(Writer& w, const ExecutionReport& m) {
    w.id(m.client_order_id); w.id(m.exec_id); w.u32(m.instrument);
    w.u8(static_cast<std::uint8_t>(m.exec_type)); w.u8(static_cast<std::uint8_t>(m.state));
    w.u8(static_cast<std::uint8_t>(m.side));
    w.i64(m.last_price); w.i64(m.last_qty); w.i64(m.cum_qty); w.i64(m.leaves_qty);
}

// Each get() returns false when an enum field is out of range.
bool get(Reader& r, Connect& m) { m.account = r.u32(); return true; }
bool get(Reader& r, SessionReady& m) {
    m.next_inbound_sequence = r.u64(); m.last_outbound_sequence = r.u64(); m.heartbeat_ms = r.u32();
    return true;
}
bool get(Reader& r, NewOrder& m) {
    m.client_order_id = r.id(); m.instrument = r.u32();
    const auto side = r.u8(), tif = r.u8();
    m.side = static_cast<Side>(side); m.tif = static_cast<Tif>(tif);
    m.price = r.i64(); m.qty = r.i64();
    return side <= 1 && tif <= 1;
}
bool get(Reader& r, CancelOrder& m) { m.client_order_id = r.id(); return true; }
bool get(Reader& r, OrderStatus& m) { m.client_order_id = r.id(); return true; }
bool get(Reader& r, ReplayReports& m) { m.from_sequence = r.u64(); m.count = r.u32(); return true; }
bool get(Reader&, Heartbeat&) { return true; }
bool get(Reader& r, Reject& m) {
    m.ref_sequence = r.u64(); m.client_order_id = r.id();
    const auto code = r.u16();
    m.code = static_cast<RejectCode>(code); m.detail = r.u16(); m.expected_sequence = r.u64();
    return code >= 1 && code <= static_cast<std::uint16_t>(RejectCode::SnapshotRequired);
}
bool get(Reader& r, ExecutionReport& m) {
    m.client_order_id = r.id(); m.exec_id = r.id(); m.instrument = r.u32();
    const auto et = r.u8(), st = r.u8(), side = r.u8();
    m.exec_type = static_cast<ExecType>(et); m.state = static_cast<OrderState>(st);
    m.side = static_cast<Side>(side);
    m.last_price = r.i64(); m.last_qty = r.i64(); m.cum_qty = r.i64(); m.leaves_qty = r.i64();
    return et <= static_cast<std::uint8_t>(ExecType::Status) &&
           st <= static_cast<std::uint8_t>(OrderState::Expired) && side <= 1;
}

template <std::size_t I = 0>
bool decode_body(std::size_t index, Reader& r, Body& out) {
    if constexpr (I < std::variant_size_v<Body>) {
        if (index != I) return decode_body<I + 1>(index, r, out);
        std::variant_alternative_t<I, Body> body{};
        const bool ok = get(r, body);
        out = body;
        return ok;
    } else {
        return false;
    }
}

}  // namespace

std::vector<std::uint8_t> encode(const Message& m) {
    const std::size_t index = m.body.index();
    const auto total = static_cast<std::uint32_t>(kHeaderBytes + kBodyBytes[index]);
    std::vector<std::uint8_t> out;
    out.reserve(total);
    Writer w{out};
    w.u32(total);
    w.u16(kVersion);
    w.u16(static_cast<std::uint16_t>(index + 1));
    w.id(m.header.run_id);
    w.u64(m.header.session_epoch);
    w.u64(m.header.sequence);
    w.u32(m.header.segment_id);
    std::visit([&w](const auto& body) { put(w, body); }, m.body);
    return out;
}

std::optional<std::uint32_t> peek_length(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 4) return std::nullopt;
    Reader r{bytes};
    return r.u32();
}

DecodeResult decode(std::span<const std::uint8_t> frame) {
    DecodeResult result;
    if (frame.size() < kHeaderBytes) { result.error = DecodeError::Truncated; return result; }
    Reader r{frame};
    const std::uint32_t total = r.u32();
    if (total > kMaxFrameBytes) { result.error = DecodeError::TooLarge; return result; }
    if (total < kHeaderBytes || total != frame.size()) {
        result.error = DecodeError::BadLength;
        return result;
    }
    if (r.u16() != kVersion) { result.error = DecodeError::UnsupportedVersion; return result; }
    const std::uint16_t type = r.u16();
    Header& h = result.message.header;
    h.run_id = r.id();
    h.session_epoch = r.u64();
    h.sequence = r.u64();
    h.segment_id = r.u32();
    if (type == 0 || type > std::variant_size_v<Body>) {
        result.error = DecodeError::UnknownType;
        return result;
    }
    const std::size_t index = type - 1u;
    if (total - kHeaderBytes != kBodyBytes[index]) {
        result.error = DecodeError::BadBodyLength;
        return result;
    }
    if (!decode_body(index, r, result.message.body)) result.error = DecodeError::BadEnum;
    return result;
}

}  // namespace marketlab::wire
