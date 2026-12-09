// Shared core assembly: the one place the engine derives its core policy and initial
// financial state from configuration.
//
// Purpose and responsibilities
//   `assemble_core` performs every admission and derivation that determines what the
//   core runtime is bound to, and nothing else:
//     * loads the shared contract bundle the simulator publishes under (and its catalog);
//     * admits the receiver companion (which must name this executing binary/build) and
//       checks that it describes the same run and catalog as the bundle;
//     * admits the gateway binding (one session per configured segment endpoint);
//     * builds the RuntimePolicyV1 (identities, config/catalog/profile hashes, public
//       channels the receiver owns, a route per admitted session instrument, the
//       configured and catalog schedule settings);
//     * builds the initial ledger state with the REAL LedgerFinancialPort::initial over
//       the run configuration's account limits and authoritative cash.
//   EngineHost::create() (live) and replay_core_journal() (send-disabled replay, see
//   replay.hpp) both call it, so a live run and its replay cannot be bound to different
//   policies or opening balances: any drift would show up as a replay BINDING mismatch or
//   a decision divergence, never silently.
//
// Side effects
//   None on the file system: it only reads the configured bundle and receiver companion.
//   It opens no socket, creates no directory and opens no journal or export file, so a
//   replay over an existing run directory leaves that directory untouched.
//
// Ownership: engine host workstream. Thread/role: any single thread; pure apart from the
// configured read-only inputs and the measurement of this binary's identity.
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/engine/commands.hpp>
#include <atlas/engine/config.hpp>
#include <atlas/execution/core_runtime.hpp>
#include <atlas/market_data/config.hpp>
#include <atlas/order_gateway/config.hpp>
#include <memory>
#include <string>

namespace atlas::engine {

// Everything the core is bound to, plus the admitted inputs the live host keeps using.
struct CoreAssembly {
  std::shared_ptr<const SharedContractBundle> bundle;
  std::shared_ptr<const Catalog> catalog;
  // Admitted receiver companion (binding, resolver, native source); the live host hands
  // it to MarketFeed, replay only reads the selected channels from it.
  std::unique_ptr<market_data::ReceiverAdmission> receiver;
  std::shared_ptr<order_gateway::ClientSettings> settings;
  // Final core policy, schedule settings already installed.
  execution::RuntimePolicyV1 policy;
  // Configured schedule plus the catalog's volume profiles (resolve_schedule).
  ScheduleConfig schedule;
  // Initial ledger state from LedgerFinancialPort::initial. An immutable shared handle:
  // the live binding and a replay binding may each hold a copy.
  execution::FinanceStateHandle initial_finance;
};

// Admit and derive the core binding for `config`. `invoked` is argv[0], the identity
// fallback when /proc/self/exe is unavailable. Refusals carry the same stable prefixes
// the host has always reported (SHARED_BUNDLE, CAPABILITY_UNAVAILABLE, RECEIVER,
// RUN_MISMATCH, CATALOG_MISMATCH, CONFIG, GATEWAY_ADMISSION, BUNDLE, LEDGER and the
// schedule codes).
Result<CoreAssembly, std::string> assemble_core(const EngineConfig &config,
                                                const std::string &invoked);

// This executing binary's SHA-256 as the receiver runner measures it (/proc/self/exe
// first, then `invoked`); none when neither can be read. Memoized per path for the
// process lifetime (a running image cannot change).
std::optional<ContentHash> measure_binary(const std::string &invoked);

} // namespace atlas::engine
