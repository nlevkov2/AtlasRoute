// Simulator adapters for legacy and manifest-bound shared scenarios. Owned shared
// events are converted only after strict admission; no JSON/parser-owned references
// survive. V2 defaults and future events remain restricted configuration/truth.
#pragma once
#include "marketlab/background_generator.hpp"
#include "marketlab/lab_segments.hpp"

#include <atlas/contracts/scenario.hpp>
#include <atlas/core/catalog.hpp>
#include <atlas/core/config.hpp>

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace marketlab {

// An injected fault (spec §9.10). It acts on transports and publication outside the exchange state,
// so a replay of the journal does not need it.
struct Fault {
  enum class Kind : std::uint8_t {
    Feed,            // A/B path settings of a channel until the next change
    Disconnect,      // drop an endpoint's connection
    Outage,          // refuse connections to an endpoint for `duration`
    ReportDelay,     // delay an endpoint's outgoing frames by `delay`
    ReportDuplicate, // send its next `count` writes twice
    ReportDrop,      // lose its next `count` outgoing writes
    PartialWrite,    // cut its next outgoing write in half and drop the connection
    ForwardingHold,  // hold its incoming frames for `delay` before they apply
    StaleHoldings,   // freeze (or resume) the fund's public record
    Stall,           // block the whole simulator for `duration`
    FenceDrop,       // never fence the endpoint's next `count` terminal children
    LateGroup,       // repeat its latest execution after the terminal report
  };
  Kind kind = Kind::Feed;
  std::uint32_t endpoint = 0; // or the channel of a Feed fault
  std::string name;           // as written in the script
  bool path_a = false, path_b = false;
  SimTime delay = 0, jitter = 0, duration = 0;
  std::uint32_t loss_bp = 0, count = 0;
  bool stale = false;
};

// How the WebSocket stream and REST snapshot show the public market.
struct PublicFeedProfile {
  bool conflated = false; // one merged update per interval, without event or packet identities
  SimTime interval = 100'000'000;
  SimTime delay = 0, jitter = 0; // of every WebSocket message
};

// One scripted exchange event, at a time relative to the market open.
struct ScenarioEvent {
  enum class Kind : std::uint8_t { Place, Cancel, State, Fault, Correct, Rfq };
  SimTime time = 0;
  Kind kind = Kind::Place;
  std::optional<atlas::Rational> price; // Correct: new quote in whole units; unset busts the trade
  std::string ref;                      // Place, Cancel: the script's name for the order
  std::uint32_t endpoint = 0;           // Place, State, Rfq
  std::uint32_t instrument = 0;         // Place, State, Rfq: book-local ID
  OrderRequest order{};                 // Place
  atlas::TradingState state{};          // State
  marketlab::Fault fault{};             // Fault
};

// A scripted market (spec §9.3): background settings plus place, cancel and trading-state events.
// JSON format marketlab-scenario/1, described in scenarios/marketlab/README.md. This is the
// simulator's own file: the frozen v1 fault-script and workload contracts admit no events.
struct Scenario {
  atlas::ContentHash hash{}; // of the file bytes
  bool background = false;
  NativeOptions native;
  PublicFeedProfile feeds;
  GeneratorConfig generator;
  std::vector<ScenarioEvent> events; // file order, which breaks time ties
  std::vector<std::pair<atlas::InstrumentId, std::uint32_t>> background_instruments;
};

// Convert a manifest-bound shared scenario using only the selected compiled capabilities.
Scenario load_shared_scenario(const std::filesystem::path &file,
                              const atlas::SharedContractBundle &bundle, bool live_transport);
// Strict: unknown or missing keys, unknown instruments, illegal prices and quantities, reused order
// names and cancels without an earlier place all throw std::runtime_error naming the event.
Scenario load_scenario(const std::filesystem::path &file, const atlas::Catalog &catalog);

} // namespace marketlab
