#pragma once
#include "marketlab/order_book.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <variant>
#include <vector>

// LAB market-data channel (spec §9.6 last paragraph, §9.7). Its own magic and version: this is
// not a CME SBE template and never carries LAB fields inside one. Little-endian.
//
// Packet header (28 bytes):
//   u32 magic "LMD1", u16 version, u16 channel, u64 sequence (0 = snapshot packet),
//   i64 sending_time (simulation ns), u16 packet_length (incl. header), u16 message_count
// Message: u16 length (incl. this 4-byte header), u16 type, fixed body.
// An exchange event may span packets; its last message is EventEnd.
namespace marketlab::md {

inline constexpr std::uint32_t kMagic = 0x31444D4C;  // "LMD1"
inline constexpr std::uint16_t kVersion = 1;
inline constexpr std::size_t kPacketHeaderBytes = 28;
inline constexpr std::size_t kMaxPacketBytes = 1'400;  // LAB setting, below a 1,500-byte MTU

enum class TradingState : std::uint8_t { Open = 1, Closed = 2 };

struct Definition {
    std::uint32_t instrument;
    std::uint32_t segment;
    Price tick;
    Qty lot_step;
    Price min_price;
    Price max_price;
    std::array<char, 8> symbol;  // NUL-padded LAB symbol
};
struct Status {
    std::uint32_t instrument;
    std::uint64_t rpt_seq;  // instrument's current rpt_seq (not advanced by Status itself)
    TradingState state;
};
struct BookDelta {  // direct MBP; qty 0 removes the level
    std::uint32_t instrument;
    std::uint64_t rpt_seq;  // per-instrument sequence over BookDelta and Trade
    Side side;
    Price price;
    Qty qty;
    std::uint32_t orders;
};
struct Trade {
    std::uint32_t instrument;
    std::uint64_t rpt_seq;
    Side aggressor;
    Price price;
    Qty qty;
    std::uint32_t orders;
};
struct EventEnd {
    std::uint64_t event_id;
};
struct SnapshotCut {  // first message of a snapshot: apply incrementals with sequence > cut
    std::uint64_t channel_sequence;
};

// Wire type = variant index + 1. Append new types at the end only.
using Message = std::variant<Definition, Status, BookDelta, Trade, EventEnd, SnapshotCut>;

struct PacketHeader {
    std::uint16_t channel = 0;
    std::uint64_t sequence = 0;
    std::int64_t sending_time = 0;  // simulation ns at publication
};

struct Packet {
    PacketHeader header;
    std::vector<Message> messages;
};

std::size_t encoded_size(const Message& m);
std::vector<std::uint8_t> encode(const Packet& packet);

enum class DecodeError : std::uint8_t { None, Truncated, BadMagic, UnsupportedVersion, BadLength, UnknownType, BadEnum };
struct DecodeResult {
    DecodeError error = DecodeError::None;
    Packet packet;
};
DecodeResult decode(std::span<const std::uint8_t> bytes);  // exactly one packet

}  // namespace marketlab::md
