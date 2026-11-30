#include "marketlab/md_protocol.hpp"

#include "marketlab/le_bytes.hpp"

namespace marketlab::md {
namespace {

using le::Reader;
using le::Writer;

constexpr std::size_t kMessageHeaderBytes = 4;
constexpr std::size_t kBodyBytes[] = {
    4 + 4 + 8 * 4 + 8,       // Definition
    4 + 8 + 1,               // Status
    4 + 8 + 1 + 8 + 8 + 4,   // BookDelta
    4 + 8 + 1 + 8 + 8 + 4,   // Trade
    8,                       // EventEnd
    8,                       // SnapshotCut
};
static_assert(std::size(kBodyBytes) == std::variant_size_v<Message>);

void put(Writer& w, const Definition& m) {
    w.u32(m.instrument); w.u32(m.segment);
    w.i64(m.tick); w.i64(m.lot_step); w.i64(m.min_price); w.i64(m.max_price);
    for (char c : m.symbol) w.u8(static_cast<std::uint8_t>(c));
}
void put(Writer& w, const Status& m) {
    w.u32(m.instrument); w.u64(m.rpt_seq); w.u8(static_cast<std::uint8_t>(m.state));
}
void put(Writer& w, const BookDelta& m) {
    w.u32(m.instrument); w.u64(m.rpt_seq); w.u8(static_cast<std::uint8_t>(m.side));
    w.i64(m.price); w.i64(m.qty); w.u32(m.orders);
}
void put(Writer& w, const Trade& m) {
    w.u32(m.instrument); w.u64(m.rpt_seq); w.u8(static_cast<std::uint8_t>(m.aggressor));
    w.i64(m.price); w.i64(m.qty); w.u32(m.orders);
}
void put(Writer& w, const EventEnd& m) { w.u64(m.event_id); }
void put(Writer& w, const SnapshotCut& m) { w.u64(m.channel_sequence); }

bool get(Reader& r, Definition& m) {
    m.instrument = r.u32(); m.segment = r.u32();
    m.tick = r.i64(); m.lot_step = r.i64(); m.min_price = r.i64(); m.max_price = r.i64();
    for (char& c : m.symbol) c = static_cast<char>(r.u8());
    return m.tick > 0 && m.lot_step > 0;
}
bool get(Reader& r, Status& m) {
    m.instrument = r.u32();
    m.rpt_seq = r.u64();
    const auto s = r.u8();
    m.state = static_cast<TradingState>(s);
    return s == 1 || s == 2;
}
bool get(Reader& r, BookDelta& m) {
    m.instrument = r.u32(); m.rpt_seq = r.u64();
    const auto side = r.u8();
    m.side = static_cast<Side>(side);
    m.price = r.i64(); m.qty = r.i64(); m.orders = r.u32();
    return side <= 1 && m.qty >= 0;
}
bool get(Reader& r, Trade& m) {
    m.instrument = r.u32(); m.rpt_seq = r.u64();
    const auto side = r.u8();
    m.aggressor = static_cast<Side>(side);
    m.price = r.i64(); m.qty = r.i64(); m.orders = r.u32();
    return side <= 1 && m.qty > 0;
}
bool get(Reader& r, EventEnd& m) { m.event_id = r.u64(); return true; }
bool get(Reader& r, SnapshotCut& m) { m.channel_sequence = r.u64(); return true; }

template <std::size_t I = 0>
bool decode_message(std::size_t index, Reader& r, Message& out) {
    if constexpr (I < std::variant_size_v<Message>) {
        if (index != I) return decode_message<I + 1>(index, r, out);
        std::variant_alternative_t<I, Message> m{};
        const bool ok = get(r, m);
        out = m;
        return ok;
    } else {
        return false;
    }
}

}  // namespace

std::size_t encoded_size(const Message& m) { return kMessageHeaderBytes + kBodyBytes[m.index()]; }

std::vector<std::uint8_t> encode(const Packet& p) {
    std::size_t total = kPacketHeaderBytes;
    for (const auto& m : p.messages) total += encoded_size(m);
    std::vector<std::uint8_t> out;
    out.reserve(total);
    Writer w{out};
    w.u32(kMagic);
    w.u16(kVersion);
    w.u16(p.header.channel);
    w.u64(p.header.sequence);
    w.i64(p.header.sending_time);
    w.u16(static_cast<std::uint16_t>(total));
    w.u16(static_cast<std::uint16_t>(p.messages.size()));
    for (const auto& m : p.messages) {
        w.u16(static_cast<std::uint16_t>(encoded_size(m)));
        w.u16(static_cast<std::uint16_t>(m.index() + 1));
        std::visit([&w](const auto& body) { put(w, body); }, m);
    }
    return out;
}

DecodeResult decode(std::span<const std::uint8_t> bytes) {
    DecodeResult result;
    if (bytes.size() < kPacketHeaderBytes) { result.error = DecodeError::Truncated; return result; }
    Reader r{bytes};
    if (r.u32() != kMagic) { result.error = DecodeError::BadMagic; return result; }
    if (r.u16() != kVersion) { result.error = DecodeError::UnsupportedVersion; return result; }
    result.packet.header.channel = r.u16();
    result.packet.header.sequence = r.u64();
    result.packet.header.sending_time = r.i64();
    const std::uint16_t length = r.u16();
    const std::uint16_t count = r.u16();
    if (length != bytes.size()) { result.error = DecodeError::BadLength; return result; }

    for (std::uint16_t i = 0; i < count; ++i) {
        if (bytes.size() - r.pos < kMessageHeaderBytes) { result.error = DecodeError::BadLength; return result; }
        const std::uint16_t msg_length = r.u16();
        const std::uint16_t type = r.u16();
        if (type == 0 || type > std::variant_size_v<Message>) { result.error = DecodeError::UnknownType; return result; }
        // Exact sizes: this LAB version has no optional or appended fields.
        if (msg_length != kMessageHeaderBytes + kBodyBytes[type - 1u] ||
            bytes.size() - r.pos < kBodyBytes[type - 1u]) {
            result.error = DecodeError::BadLength;
            return result;
        }
        Message m;
        if (!decode_message(type - 1u, r, m)) { result.error = DecodeError::BadEnum; return result; }
        result.packet.messages.push_back(m);
    }
    if (r.pos != bytes.size()) result.error = DecodeError::BadLength;
    return result;
}

}  // namespace marketlab::md
