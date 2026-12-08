#pragma once
#include "marketlab/order_book.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

// LAB order-entry wire protocol (spec §9.6). Little-endian, length-prefixed, versioned.
// This is a laboratory protocol, not iLink/FIXP.
namespace marketlab::wire {

inline constexpr std::uint16_t kVersion = 1;
inline constexpr std::size_t kHeaderBytes = 44;
inline constexpr std::uint32_t kMaxFrameBytes = 64 * 1024;

using Id128 = std::array<std::uint8_t, 16>;  // run IDs, client order IDs, execution IDs

// Header on the wire: u32 total_length, u16 version, u16 type, 128-bit run ID,
// u64 session_epoch, u64 directional_sequence, u32 segment_id. Length and type are
// derived from the body when encoding, so they are not stored here.
struct Header {
    Id128 run_id{};
    std::uint64_t session_epoch = 0;
    std::uint64_t sequence = 0;  // 0 for unsequenced session messages (Connect, SessionReady, Heartbeat)
    std::uint32_t segment_id = 0;
};

struct Connect { std::uint32_t account; };
struct SessionReady {
    std::uint64_t next_inbound_sequence;  // next client sequence the gateway expects
    std::uint64_t last_outbound_sequence;  // highest report sequence sent so far; replay from here
    std::uint32_t heartbeat_ms;
};
struct NewOrder {
    Id128 client_order_id;
    std::uint32_t instrument;
    Side side;
    Tif tif;
    Price price;
    Qty qty;
};
struct CancelOrder { Id128 client_order_id; };
struct OrderStatus { Id128 client_order_id; };
struct ReplayReports { std::uint64_t from_sequence; std::uint32_t count; };
struct Heartbeat {};

enum class RejectCode : std::uint16_t {
    Malformed = 1,
    UnsupportedVersion,
    WrongSession,      // run ID, session epoch or segment ID mismatch
    NotConnected,
    BadAccount,
    SequenceGap,       // expected_sequence says what the gateway still needs
    StaleSequence,     // sequence already consumed
    Throttled,
    WrongSegment,      // instrument not traded on this segment
    DuplicateClientOrderId,
    UnknownOrder,
    TooLateToCancel,
    BookReject,        // detail holds marketlab::RejectReason
    SnapshotRequired,  // replay history no longer retained
};
struct Reject {
    std::uint64_t ref_sequence;
    Id128 client_order_id;  // zero when not order-specific
    RejectCode code;
    std::uint16_t detail;
    std::uint64_t expected_sequence;
};

enum class ExecType : std::uint8_t { New, Trade, Canceled, Expired, Status };
enum class OrderState : std::uint8_t { Working, Filled, Canceled, Expired };
struct ExecutionReport {
    Id128 client_order_id;
    Id128 exec_id;
    std::uint32_t instrument;
    ExecType exec_type;
    OrderState state;
    Side side;
    Price last_price;  // 0 unless exec_type == Trade
    Qty last_qty;
    Qty cum_qty;
    Qty leaves_qty;
};

// Wire type = variant index + 1. Append new types at the end only.
using Body = std::variant<Connect, SessionReady, NewOrder, CancelOrder, OrderStatus,
                          ReplayReports, Heartbeat, Reject, ExecutionReport>;

struct Message {
    Header header;
    Body body;
};

enum class DecodeError : std::uint8_t {
    None,
    Truncated,           // fewer bytes than a header
    BadLength,           // total_length disagrees with the frame size or is below the header
    TooLarge,
    UnsupportedVersion,  // checked before the body is interpreted
    UnknownType,
    BadBodyLength,
    BadEnum,
};

struct DecodeResult {
    DecodeError error = DecodeError::None;
    Message message{};
};

std::vector<std::uint8_t> encode(const Message& message);

// Decode exactly one complete frame.
DecodeResult decode(std::span<const std::uint8_t> frame);

// Stream reassembly helper: the declared frame length once 4 bytes are available.
std::optional<std::uint32_t> peek_length(std::span<const std::uint8_t> bytes);

}  // namespace marketlab::wire
