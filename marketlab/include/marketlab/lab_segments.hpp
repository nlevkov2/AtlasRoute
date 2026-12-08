#pragma once
#include "marketlab/gateway.hpp"

#include <memory>
#include <unordered_map>

namespace marketlab {

// Built-in LAB setup until scenario manifests exist (spec §9.3/§9.10). LAB IDs, not CME IDs.
// Prices are scaled by 100: ES ticks are 0.25 points (25), CL ticks are 0.01 USD (1).
// shortcut: hard-coded two-segment catalog; replace with the run manifest loader.
namespace lab {
inline constexpr std::uint32_t kEquitySegment = 1;
inline constexpr std::uint32_t kEnergySegment = 2;
inline constexpr std::uint32_t kES = 1001;
inline constexpr std::uint32_t kCL = 2001;
inline constexpr std::uint32_t kClientAccount = 1;
inline constexpr wire::Id128 kDefaultRunId{0x41, 0x52};  // "AR"

inline const InstrumentRules kEsRules{25, 1, 1'000, 100'000, 2'000'000};
inline const InstrumentRules kClRules{1, 1, 1'000, -50'000, 50'000};  // negative prices allowed
}  // namespace lab

// One segment: its matching books and gateway. Not movable: the gateway references the books.
struct Segment {
    Segment(GatewayConfig config, std::unordered_map<std::uint32_t, OrderBook> initial_books)
        : books(std::move(initial_books)), gateway(config, books) {}
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    std::unordered_map<std::uint32_t, OrderBook> books;
    SegmentGateway gateway;
};

inline std::unique_ptr<Segment> make_lab_segment(std::uint32_t segment_id, const wire::Id128& run_id,
                                                 GatewayConfig base = {}) {
    base.run_id = run_id;
    base.segment_id = segment_id;
    base.account = lab::kClientAccount;
    std::unordered_map<std::uint32_t, OrderBook> books;
    if (segment_id == lab::kEquitySegment) books.emplace(lab::kES, OrderBook(lab::kEsRules));
    else books.emplace(lab::kCL, OrderBook(lab::kClRules));
    return std::make_unique<Segment>(base, std::move(books));
}

}  // namespace marketlab
