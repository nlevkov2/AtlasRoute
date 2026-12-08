#pragma once
// Small hand-written instrument set for engine, allocation, generator and market-data unit tests.
// The running simulator uses the shared catalog instead (lab_segments.hpp).
#include "marketlab/segment_engine.hpp"

#include <memory>

namespace marketlab {
namespace lab {
inline constexpr std::uint32_t kEquitySegment = 2, kEnergySegment = 1;
inline constexpr std::uint32_t kES = 1001, kCL = 2001, kCL2 = 2002, kCL3 = 2003;
inline constexpr std::uint32_t kCL12 = 2101, kCL23 = 2102; // calendar spreads: front - back

inline const InstrumentRules kEsRules{25, 1, 1'000, 100'000, 2'000'000};
inline const InstrumentRules kClRules{1, 1, 1'000, -50'000, 50'000};
inline const InstrumentRules kClSpreadRules{1, 1, 1'000, -10'000, 10'000};

inline std::vector<EngineInstrument> catalog(std::uint32_t segment_id) {
  if (segment_id == kEquitySegment)
    return {{kES, kEsRules, {}}};
  return {{kCL, kClRules, {}},
          {kCL2, kClRules, {}},
          {kCL3, kClRules, {}},
          {kCL12, kClSpreadRules, {{kCL, 1}, {kCL2, -1}}},
          {kCL23, kClSpreadRules, {{kCL2, 1}, {kCL3, -1}}}};
}
} // namespace lab

struct TestSegment {
  SegmentEngine engine;
};
inline std::unique_ptr<TestSegment> make_lab_segment(std::uint32_t segment_id) {
  return std::unique_ptr<TestSegment>(new TestSegment{SegmentEngine(lab::catalog(segment_id))});
}
} // namespace marketlab
