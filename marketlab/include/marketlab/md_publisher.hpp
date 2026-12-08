#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/md_protocol.hpp"

#include <array>
#include <vector>

namespace marketlab {

using Packets = std::vector<std::vector<std::uint8_t>>;  // encoded LAB market-data packets

struct PublishedInstrument {
    std::uint32_t instrument;
    std::array<char, 8> symbol;
    OrderBook* book;
};

// Turns committed book changes into LAB market-data packets for one channel (spec §9.7).
// Call publish() once per complete exchange event, after the event commits and before anything
// else touches the books. Single owner thread.
// shortcut: direct MBP and trades only, on the LAB channel; no CME SBE templates, implied MBP,
// display rules or publication fence yet. Add them with implied matching and Engineer A's
// pinned schema manifest.
class MarketDataPublisher {
public:
    MarketDataPublisher(std::uint16_t channel, std::uint32_t segment,
                        std::vector<PublishedInstrument> instruments);

    Packets definitions(SimTime now);  // one event: Definition + Status(Open) per instrument
    Packets publish(SimTime now);      // one event from pending changes; empty when none
    // Full image at the current channel sequence cut; packets carry sequence 0. Throws
    // std::logic_error if book changes are unpublished (not at an event boundary).
    Packets snapshot(SimTime now) const;

    std::uint64_t last_sequence() const { return last_sequence_; }

private:
    std::uint16_t channel_;
    std::uint32_t segment_;
    std::vector<PublishedInstrument> instruments_;
    std::vector<std::uint64_t> rpt_seq_;  // parallel to instruments_
    std::uint64_t last_sequence_ = 0;
    std::uint64_t last_event_ = 0;
};

}  // namespace marketlab
