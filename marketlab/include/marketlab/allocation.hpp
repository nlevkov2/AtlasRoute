#pragma once
#include <cstdint>
#include <span>
#include <vector>

namespace marketlab {

using AllocQty = std::int64_t;
using AllocHandle = std::uint64_t;

// Allocation profile for one price level (spec §9.4 "Allocation stages"). Stages run in this
// order and each passes its unallocated quantity on: TOP, LMM, FIFO share, pro-rata, leveling, FIFO
// residual. All quantities are in lots of `lot` units. Values are LAB settings, not CME parameters.
struct AllocationProfile {
  bool top = false;
  AllocQty top_min_lots = 3;  // TOP only if its displayed quantity is at least this
  AllocQty top_cap_lots = 40; // cumulative TOP entitlement over the order's life
  // LMM stage: entry k is market maker k+1's entitlement of the stage quantity, in 1/10,000,
  // rounded down to lots but at least one lot each; the maker whose order is older comes first.
  std::vector<std::uint32_t> lmm_bp = {};
  std::uint32_t fifo_share_pct = 0; // K: this share of the stage quantity first, FIFO, rounded up
  bool pro_rata = false;
  AllocQty pro_rata_min_lots = 2;       // smaller provisional allocations become zero
  AllocQty pro_rata_threshold_lots = 0; // O: orders smaller than this are not in pro-rata
  bool leveling = false;
  // Futures FIFO: direct orders fill before implied ones at the same price. Otherwise implied
  // slices join the target level's stages, behind every direct order in time.
  bool direct_first = true;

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
  static AllocationProfile T() {
    AllocationProfile p;
    p.lmm_bp = {500, 600};
    return p;
  }
  static AllocationProfile S() {
    AllocationProfile p = T();
    p.top = true;
    return p;
  }
  static AllocationProfile Q(AllocQty threshold_lots) {
    AllocationProfile p = O(threshold_lots);
    p.lmm_bp = {500, 600};
    return p;
  }
  static AllocationProfile K() { // TOP, LMM, 40% FIFO share, pro-rata min 2, leveling
    AllocationProfile p = S();
    p.fifo_share_pct = 40;
    p.pro_rata = true;
    p.leveling = true;
    return p;
  }
};

enum class AllocStage : std::uint8_t { Top, Lmm, FifoShare, ProRata, Leveling, Fifo };

struct AllocOrder {
  AllocHandle handle;
  AllocQty qty;          // displayed quantity available at this level; hidden reserve never shares
  bool top;              // this side's TOP order
  AllocQty top_used = 0; // TOP quantity already received over the order's life
  unsigned maker = 0;    // LMM number, 0 for none
  AllocQty quantum = 0;  // legal bundle of an implied slice, a multiple of the lot; 0 means one lot
};

struct Allocation {
  AllocHandle handle;
  AllocQty qty;
  AllocStage stage;
};

// Allocate `quantity` across one level's orders, given in time priority (earliest first).
// Every allocation is a whole multiple of the order's quantum and never exceeds its quantity. When
// every quantum is one lot the total is min(quantity rounded down to lots, level total); a larger
// quantum is never split, so an indivisible remainder stays unallocated. Deterministic; no hidden
// state.
std::vector<Allocation> allocate(std::span<const AllocOrder> orders, AllocQty quantity,
                                 const AllocationProfile &profile, AllocQty lot);

} // namespace marketlab
