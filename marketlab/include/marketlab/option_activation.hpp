// RFQ-driven implication lifecycle of one segment's option strategies (spec §9.4):
// INACTIVE -> WAITING -> ACTIVE -> INACTIVE, with the wait and window of the strategy's catalog
// profile. LAB policies: an RFQ while waiting or active changes nothing; an RFQ for anything but a
// gated strategy activates nothing; any option of the strategy's catalog group leaving OPEN ends
// the activation, and an RFQ is refused while one is not OPEN.
#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/segment_engine.hpp"

#include <map>
#include <optional>

namespace marketlab {

class OptionActivation {
public:
  enum class State : std::uint8_t { Inactive = 1, Waiting = 2, Active = 3 }; // wire ActivationCode
  struct Status {
    State state = State::Inactive;
    SimTime wait_until = 0, active_until = 0; // set unless inactive
  };

  OptionActivation(const atlas::Catalog &catalog, SegmentEngine &engine);

  // Apply every transition due by `now`. Call before anything matches or an RFQ is answered.
  // shortcut: a deadline takes effect with the first exchange event at or after it, not on a timer
  // of its own, so in a market with no events its implied depth is published late. Give it a
  // journaled kernel timer if that matters.
  void advance(SimTime now);
  // nullopt: refused, an option of the group is not OPEN.
  std::optional<Status> rfq(std::uint32_t instrument, SimTime now);
  Status status(std::uint32_t instrument) const;
  // An option or option strategy of a group with an activation; only those take RFQs.
  bool covers(std::uint32_t instrument) const;

private:
  struct Entry {
    SimTime wait = 0, window = 0;
    std::vector<std::uint32_t> group; // every instrument that must be OPEN
    Status status;
  };
  bool open(const Entry &entry) const;

  SegmentEngine &engine_;
  std::map<std::uint32_t, Entry> strategies_;
};

} // namespace marketlab
