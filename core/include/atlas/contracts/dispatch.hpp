// Pure dispatch/overload validation contracts. The runtime I/O owner must check
// authorization immediately before starting each frame and acknowledge exact cursors
// before stop commits. These helpers validate representations, not socket activity.
#pragma once
#include <atlas/contracts/execution.hpp>
namespace atlas::contracts {
// Fixed queue descriptor: larger typed owned envelopes live in the explicit pool.
struct LaneDescriptor {
  RunId run;
  BootId boot;
  ConfigEpoch config;
  ProducerId producer;
  OwnerSeq sequence;
  CommandId id;
  std::uint16_t type{}, payload_version{1};
  PoolHandle payload;
};
// A new child-order frame may begin only under the current run/boot/version/reservation/fence.
// Reserved cancel/status frames have separate control authorization; this child-risk
// gate must never be used to suppress outstanding-order management during a stop.
// Finishing an already partial frame is a distinct future transport obligation.
bool may_start_child_frame(const DispatchToken &authorization, const DispatchToken &current,
                           bool stop_requested) noexcept;
// Validate exact successful stream ranges versus certainty; no-byte attempts have
// absent ranges and partial/failed-unknown outcomes retain unresolved commitments.
Check validate(const TransportOutcome &outcome, const SendAttempt &attempt);
} // namespace atlas::contracts
