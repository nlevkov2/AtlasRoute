#pragma once
#include "marketlab/background_generator.hpp"

#include <atlas/core/catalog.hpp>
#include <atlas/core/config.hpp>

#include <filesystem>
#include <string>
#include <vector>

namespace marketlab {

// One scripted exchange event, at a time relative to the market open.
struct ScenarioEvent {
  enum class Kind : std::uint8_t { Place, Cancel, State };
  SimTime time = 0;
  Kind kind = Kind::Place;
  std::string ref;              // Place, Cancel: the script's name for the order
  std::uint32_t endpoint = 0;   // Place, State
  std::uint32_t instrument = 0; // Place, State: book-local ID
  OrderRequest order{};         // Place
  atlas::TradingState state{};  // State
};

// A scripted market (spec §9.3): background settings plus place, cancel and trading-state events.
// JSON format marketlab-scenario/1, described in scenarios/marketlab/README.md. This is the
// simulator's own file: the frozen v1 fault-script and workload contracts admit no events.
struct Scenario {
  atlas::ContentHash hash{}; // of the file bytes
  bool background = false;
  unsigned native_depth = 1; // of every segment's implied matching, 0 to 2
  GeneratorConfig generator;
  std::vector<ScenarioEvent> events; // file order, which breaks time ties
};

// Strict: unknown or missing keys, unknown instruments, illegal prices and quantities, reused order
// names and cancels without an earlier place all throw std::runtime_error naming the event.
Scenario load_scenario(const std::filesystem::path &file, const atlas::Catalog &catalog);

} // namespace marketlab
