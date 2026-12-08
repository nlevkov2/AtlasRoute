#pragma once
#include "marketlab/fund_market.hpp"
#include "marketlab/gateway.hpp"
#include "marketlab/md_publisher.hpp"
#include "marketlab/segment_engine.hpp"

#include <atlas/core/config.hpp>

#include <map>
#include <memory>
#include <string_view>

namespace marketlab {

// Book-local instrument number: the counter half of a catalog InstrumentId. Throws
// std::invalid_argument unless the ID was generated with the catalog's producer prefix 1.
std::uint32_t local_id(const atlas::InstrumentId &id);

// Catalog instrument by alias (e.g. "LAB:CL:M01"); throws if it does not exist.
const atlas::InstrumentSpec &instrument(const atlas::Catalog &catalog, std::string_view alias);

// Frozen catalog reference price as a scaled book price.
Price reference_price(const atlas::Catalog &catalog, const atlas::InstrumentSpec &spec);

// What a run may change about native matching without touching the frozen catalog.
struct NativeOptions {
  unsigned depth = 1; // composition depth of implied matching
  // Matching algorithm by local instrument ID, instead of the one the catalog assigns.
  std::map<std::uint32_t, atlas::MatchingAlgorithm> matching = {};
  bool reverse_ties = false; // sensitivity run: the opposite implied comparator order
};

// Allocation stages of a catalog matching policy. LMM stages marked options_only are left out
// unless `option` is set. Throws if a parameter has no exact representation here.
AllocationProfile allocation_profile(const atlas::MatchingPolicy &policy, bool option);

// Every instrument on `endpoint` this build trades: funds, futures outrights with one tick band,
// and SP, SD, AQ, BF, CF, RATIO, EA, SA and FS strategies on them. Implied matching follows the
// catalog: IN where a profile of the strategy has its native recipe, OUT where that profile allows
// it, except for SA, FS and EA. Orders for other instruments are rejected.
// shortcut: other families and tick tables are not admitted; extend this with the engine support
// they need.
std::vector<EngineInstrument> engine_instruments(const atlas::Catalog &catalog,
                                                 std::uint32_t endpoint,
                                                 const NativeOptions &options = {});

// One segment: its matching engine and gateway. Not movable: the gateway references the engine.
struct Segment {
  Segment(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
          std::shared_ptr<FuturesAccount> account, const NativeOptions &native = {})
      : engine(engine_instruments(*catalog, config.endpoint, native), native.depth,
               native.reverse_ties),
        gateway(std::move(config), std::move(catalog), engine, std::move(account)) {}
  Segment(const Segment &) = delete;
  Segment &operator=(const Segment &) = delete;

  SegmentEngine engine;
  SegmentGateway gateway;
};

// The identities messages bind to, as in scenarios/shared/market-snapshot.json: the CONFIGURATION
// artifact of the shared bundle and the CATALOG artifact of the foundation bundle.
atlas::ContentHash config_hash(const atlas::SharedContractBundle &bundle);
atlas::ContentHash catalog_hash(const atlas::SharedContractBundle &bundle);

// The run's futures account with the manifest's authoritative cash, contract positions and limits;
// share it between segments. `gross_cap` false leaves out the account gross exposure cap, which is
// a provisional safeguard; every other limit stays.
std::shared_ptr<FuturesAccount> make_account(const atlas::SharedContractBundle &bundle,
                                             bool gross_cap = true);

// The broker account with the manifest's authoritative cash and share positions.
std::shared_ptr<BrokerAccount> make_broker_account(const atlas::SharedContractBundle &bundle);

// A named random stream of the run manifest. Throws unless it is PCG32 version 1.
const atlas::PrngStream &random_stream(const atlas::SharedContractBundle &bundle,
                                       std::string_view name);

// Trace identity of the manifest's market host.
StageTrace::Identity trace_identity(const atlas::SharedContractBundle &bundle);

// Publisher for an endpoint's manifest channel, also carrying `fund` if the catalog puts it there.
// `definitions` comes from load_definitions().
std::unique_ptr<MarketDataPublisher>
make_publisher(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint,
               SegmentEngine &engine, const std::map<std::string, std::string> &definitions,
               FundMarket *fund = nullptr);

// The manifest channel carrying a segment's market data; throws if there is none.
const atlas::ChannelBinding &channel_binding(const atlas::SharedContractBundle &bundle,
                                             std::uint32_t segment);

// Gateway settings from the shared bundle.
GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint);

} // namespace marketlab
