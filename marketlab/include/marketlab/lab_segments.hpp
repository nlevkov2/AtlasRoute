#pragma once
#include "marketlab/gateway.hpp"
#include "marketlab/segment_engine.hpp"

#include <memory>

namespace marketlab {

// Built-in LAB setup until scenario manifests exist (spec §9.3/§9.10). LAB IDs, not CME IDs.
// Prices are scaled by 100: ES ticks are 0.25 points (25), CL ticks are 0.01 USD (1).
// shortcut: hard-coded catalog; replace with the run manifest loader.
namespace lab {
inline constexpr std::uint32_t kEquitySegment = 1;
inline constexpr std::uint32_t kEnergySegment = 2;
inline constexpr std::uint32_t kES = 1001;
inline constexpr std::uint32_t kCL = 2001;   // CL month 1
inline constexpr std::uint32_t kCL2 = 2002;  // CL month 2
inline constexpr std::uint32_t kCL3 = 2003;  // CL month 3
inline constexpr std::uint32_t kCL12 = 2101;  // calendar spread: +CL1 -CL2, quoted CL1 - CL2
inline constexpr std::uint32_t kCL23 = 2102;  // calendar spread: +CL2 -CL3
inline constexpr std::uint32_t kClientAccount = 1;
inline constexpr wire::Id128 kDefaultRunId{0x41, 0x52};  // "AR"

inline const InstrumentRules kEsRules{25, 1, 1'000, 100'000, 2'000'000};
inline const InstrumentRules kClRules{1, 1, 1'000, -50'000, 50'000};       // negative prices allowed
inline const InstrumentRules kClSpreadRules{1, 1, 1'000, -10'000, 10'000};

inline std::vector<EngineInstrument> catalog(std::uint32_t segment_id) {
    if (segment_id == kEquitySegment) return {{kES, kEsRules, {}}};
    return {{kCL, kClRules, {}},
            {kCL2, kClRules, {}},
            {kCL3, kClRules, {}},
            {kCL12, kClSpreadRules, {{kCL, 1}, {kCL2, -1}}},
            {kCL23, kClSpreadRules, {{kCL2, 1}, {kCL3, -1}}}};
}
}  // namespace lab

// One segment: its matching engine and gateway. Not movable: the gateway references the engine.
struct Segment {
    Segment(GatewayConfig config, std::vector<EngineInstrument> instruments)
        : engine(std::move(instruments)), gateway(config, engine) {}
    Segment(const Segment&) = delete;
    Segment& operator=(const Segment&) = delete;

    SegmentEngine engine;
    SegmentGateway gateway;
};

inline std::unique_ptr<Segment> make_lab_segment(std::uint32_t segment_id, const wire::Id128& run_id,
                                                 GatewayConfig base = {}) {
    base.run_id = run_id;
    base.segment_id = segment_id;
    base.account = lab::kClientAccount;
    return std::make_unique<Segment>(base, lab::catalog(segment_id));
}

}  // namespace marketlab
