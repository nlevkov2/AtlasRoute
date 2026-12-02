#include "marketlab/allocation.hpp"

#include <algorithm>
#include <stdexcept>

namespace marketlab {

std::vector<Allocation> allocate(std::span<const AllocOrder> orders, AllocQty quantity,
                                 const AllocationProfile &p, AllocQty lot) {
  if (lot <= 0 || quantity < 0 || p.fifo_share_pct > 100)
    throw std::invalid_argument("allocate: bad lot, quantity or FIFO share");
  std::vector<AllocQty> left(orders.size()); // per order, what it can still receive
  const auto quantum = [&](std::size_t i) { return orders[i].quantum ? orders[i].quantum : lot; };
  for (std::size_t i = 0; i < orders.size(); ++i) {
    if (orders[i].qty < 0 || quantum(i) <= 0 || quantum(i) % lot != 0 ||
        orders[i].qty % quantum(i) != 0 || orders[i].maker > 1'000)
      throw std::invalid_argument("allocate: order not in whole lots or bundles");
    left[i] = orders[i].qty;
  }
  AllocQty q = quantity / lot * lot;
  std::vector<Allocation> out;
  auto give = [&](std::size_t i, AllocQty n, AllocStage stage) {
    if (n <= 0)
      return;
    left[i] -= n;
    q -= n;
    out.push_back({orders[i].handle, n, stage});
  };
  auto fifo = [&](AllocQty budget, AllocStage stage) {
    for (std::size_t i = 0; i < orders.size() && budget > 0; ++i) {
      const AllocQty n = std::min(budget, left[i]) / quantum(i) * quantum(i);
      give(i, n, stage);
      budget -= n;
    }
  };

  // TOP: the side's TOP order at this level, if large enough, up to its remaining lifetime cap.
  if (p.top)
    for (std::size_t i = 0; i < orders.size(); ++i)
      if (orders[i].top && orders[i].qty >= p.top_min_lots * lot) {
        const AllocQty cap = std::max<AllocQty>(0, p.top_cap_lots * lot - orders[i].top_used);
        give(i, std::min({q, left[i], cap}), AllocStage::Top);
      }

  // LMM: every maker's entitlement is a share of the same stage quantity.
  if (!p.lmm_bp.empty() && q > 0) {
    const AllocQty stage_lots = q / lot;
    std::vector<unsigned> done;
    for (std::size_t first = 0; first < orders.size(); ++first) {
      const unsigned maker = orders[first].maker;
      if (maker == 0 || maker > p.lmm_bp.size() ||
          std::find(done.begin(), done.end(), maker) != done.end())
        continue;
      done.push_back(maker);
      AllocQty entitled =
          std::max<AllocQty>(1, static_cast<AllocQty>(static_cast<__int128>(stage_lots) *
                                                      p.lmm_bp[maker - 1] / 10'000)) *
          lot;
      for (std::size_t i = first; i < orders.size(); ++i)
        if (orders[i].maker == maker) {
          const AllocQty n = std::min({entitled, left[i], q});
          give(i, n, AllocStage::Lmm);
          entitled -= n;
        }
    }
  }

  // FIFO share (K): ceil(pct * stage quantity), in whole lots.
  if (p.fifo_share_pct > 0 && q > 0) {
    const AllocQty lots = q / lot;
    const AllocQty share = (lots * p.fifo_share_pct + 99) / 100 * lot;
    fifo(std::min(share, q), AllocStage::FifoShare);
  }

  // Pro-rata on displayed quantity: floor(Q * q_i / D), down to whole lots, zero below the minimum.
  std::vector<std::size_t> zero_in_pro_rata;
  if (p.pro_rata && q > 0) {
    std::vector<std::size_t> eligible;
    __int128 total = 0;
    for (std::size_t i = 0; i < orders.size(); ++i)
      if (left[i] > 0 && left[i] >= p.pro_rata_threshold_lots * lot) {
        eligible.push_back(i);
        total += left[i];
      }
    const AllocQty stage_q = q;
    for (const std::size_t i : eligible) {
      const auto provisional =
          static_cast<AllocQty>(static_cast<__int128>(stage_q) * left[i] / total);
      AllocQty n = std::min(provisional / quantum(i) * quantum(i), left[i]);
      if (n < p.pro_rata_min_lots * lot)
        n = 0;
      if (n == 0)
        zero_in_pro_rata.push_back(i);
      give(i, n, AllocStage::ProRata);
    }
  }

  // Leveling: one lot each to pro-rata participants that got nothing, larger orders first, then
  // time.
  if (p.leveling && q > 0) {
    std::stable_sort(zero_in_pro_rata.begin(), zero_in_pro_rata.end(),
                     [&](std::size_t a, std::size_t b) { return left[a] > left[b]; });
    for (const std::size_t i : zero_in_pro_rata) {
      if (q < lot)
        break;
      if (left[i] >= lot && quantum(i) == lot)
        give(i, lot, AllocStage::Leveling);
    }
  }

  fifo(q, AllocStage::Fifo); // residual
  return out;
}

} // namespace marketlab
