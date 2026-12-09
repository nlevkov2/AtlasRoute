// Receiver -> core market-input bridge. See receiver_bridge.hpp for the translation
// rules; this file only applies them. Engine/core workstream; core thread, pure.
#include <algorithm>
#include <atlas/execution/receiver_bridge.hpp>

namespace atlas::execution {

// Collect valid committed cuts and the union of withdrawn instruments.
std::optional<MarketUpdate> market_update_from(const market_data::RuntimeOutput &output,
                                               std::span<const InstrumentId> channel_scope) {
  MarketUpdate update;
  for (const auto &generation : output.reducer.commits)
    if (generation && generation->validity == contracts::Validity::valid)
      update.committed_cuts.push_back(generation->cut);
  for (const auto &change : output.reducer.invalidations) {
    if (change.available)
      continue;
    const auto &scope = change.instruments.empty()
                            ? std::vector<InstrumentId>(channel_scope.begin(), channel_scope.end())
                            : change.instruments;
    update.invalidated.insert(update.invalidated.end(), scope.begin(), scope.end());
  }
  // Canonical order keeps the journaled input identical across live and replay.
  std::sort(update.invalidated.begin(), update.invalidated.end());
  update.invalidated.erase(std::unique(update.invalidated.begin(), update.invalidated.end()),
                           update.invalidated.end());
  if (update.committed_cuts.empty() && update.invalidated.empty())
    return std::nullopt;
  return update;
}
} // namespace atlas::execution
