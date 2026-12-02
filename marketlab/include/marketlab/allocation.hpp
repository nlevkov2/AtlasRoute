#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace marketlab {

using AllocQty = std::int64_t;
using AllocHandle = std::uint64_t;

// Allocation profile for one price level (spec §9.4 "Allocation stages"). Stages run in this
// order and each passes its unallocated quantity on: TOP, FIFO share, pro-rata, leveling, FIFO
// residual. All quantities are in lots of `lot` units. Values are LAB settings, not CME parameters.
struct AllocationProfile {
  bool top = false;
  AllocQty top_min_lots = 3;        // TOP only if its displayed quantity is at least this
  AllocQty top_cap_lots = 40;       // cumulative TOP entitlement over the order's life
  std::uint32_t fifo_share_pct = 0; // K: this share of the stage quantity first, FIFO, rounded up
  bool pro_rata = false;
  AllocQty pro_rata_min_lots = 2;       // smaller provisional allocations become zero
  AllocQty pro_rata_threshold_lots = 0; // O: orders smaller than this are not in pro-rata
  bool leveling = false;

  static AllocationProfile F() { return {}; }
  static AllocationProfile C() {
    AllocationProfile p;
    p.pro_rata = true;
    return p;
  }
  static AllocationProfile A() {
    AllocationProfile p;
    p.top = true;
    p.pro_rata = true;
    return p;
  }
  static AllocationProfile O(AllocQty threshold_lots) {
    AllocationProfile p;
    p.top = true;
    p.pro_rata = true;
    p.pro_rata_threshold_lots = threshold_lots;
    return p;
  }
  static AllocationProfile K() { // LAB K test: 40% FIFO share, pro-rata min 2, leveling
    AllocationProfile p;
    p.fifo_share_pct = 40;
    p.pro_rata = true;
    p.leveling = true;
    return p;
  }
};

enum class AllocStage : std::uint8_t { Top, FifoShare, ProRata, Leveling, Fifo };

struct AllocOrder {
  AllocHandle handle;
  AllocQty qty; // displayed quantity available at this level (no hidden reserve modeled yet)
  bool top;     // this side's TOP order
  AllocQty top_used = 0; // TOP quantity already received over the order's life
};

struct Allocation {
  AllocHandle handle;
  AllocQty qty;
  AllocStage stage;
};

// Allocate `quantity` across one level's orders, given in time priority (earliest first).
// Every allocation is a whole multiple of `lot`, never exceeds an order's quantity, and the total
// is min(quantity rounded down to lots, level total). Deterministic; no hidden state.
std::vector<Allocation> allocate(std::span<const AllocOrder> orders, AllocQty quantity,
                                 const AllocationProfile &profile, AllocQty lot);

} // namespace marketlab
