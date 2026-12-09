// Lazy, replay-exact option activation: transitions depend only on logical event times.
#include "marketlab/option_activation.hpp"

#include <algorithm>

namespace marketlab {

OptionActivation::OptionActivation(const atlas::Catalog &catalog, SegmentEngine &engine)
    : engine_(engine) {
  const auto spec_of = [&](std::uint32_t id) {
    return catalog.find(atlas::InstrumentId::generated(1, id).value());
  };
  const auto option = [&](const atlas::InstrumentSpec &s) {
    return s.kind == atlas::InstrumentKind::option ||
           std::any_of(s.legs.begin(), s.legs.end(), [&](const auto &l) {
             const auto *leg = catalog.find(l.instrument);
             return leg && leg->kind == atlas::InstrumentKind::option;
           });
  };
  for (const auto id : engine.instruments()) {
    const auto *spec = spec_of(id);
    if (!spec || !engine.gated(id))
      continue;
    Entry entry;
    for (const auto &p : catalog.definitions().profiles)
      if (std::find(spec->profiles.begin(), spec->profiles.end(), p.id) != spec->profiles.end()) {
        entry.wait = p.rfq_wait.value();
        entry.window = p.activation_window.value();
        break;
      }
    for (const auto other : engine.instruments())
      if (const auto *s = spec_of(other); s && option(*s) && s->group == spec->group)
        entry.group.push_back(other);
    strategies_.emplace(id, std::move(entry));
  }
}

bool OptionActivation::open(const Entry &entry) const {
  return std::all_of(entry.group.begin(), entry.group.end(),
                     [&](std::uint32_t id) { return engine_.state(id) == TradingState::open; });
}

void OptionActivation::advance(SimTime now) {
  for (auto &[id, entry] : strategies_) {
    Status &s = entry.status;
    if (s.state == State::Inactive)
      continue;
    if (!open(entry) || now >= s.active_until) {
      s = Status{};
      engine_.set_active(id, false);
    } else if (s.state == State::Waiting && now >= s.wait_until) {
      s.state = State::Active;
      engine_.set_active(id, true);
    }
  }
}

std::optional<OptionActivation::Status> OptionActivation::rfq(std::uint32_t instrument,
                                                              SimTime now) {
  advance(now);
  const auto it = strategies_.find(instrument);
  if (it == strategies_.end())
    return Status{};
  Entry &entry = it->second;
  if (entry.status.state != State::Inactive)
    return entry.status; // no extension
  if (!open(entry))
    return std::nullopt;
  entry.status = {State::Waiting, now + entry.wait, now + entry.wait + entry.window};
  if (entry.wait == 0)
    advance(now);
  return entry.status;
}

bool OptionActivation::covers(std::uint32_t instrument) const {
  return std::any_of(strategies_.begin(), strategies_.end(), [&](const auto &entry) {
    const auto &group = entry.second.group;
    return std::find(group.begin(), group.end(), instrument) != group.end();
  });
}

OptionActivation::Status OptionActivation::status(std::uint32_t instrument) const {
  const auto it = strategies_.find(instrument);
  return it == strategies_.end() ? Status{} : it->second.status;
}

} // namespace marketlab
