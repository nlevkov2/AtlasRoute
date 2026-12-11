// LAB adapter for immutable catalog definitions, allocation policies and endpoint bindings.
// Legacy algorithm-letter overrides remain confined to v1 runs; v2 selects exact
// policy IDs and explicit instrument sets so duplicate T/K letters are unambiguous.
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

// Return this simulator binary's implemented, tested publisher selection. These
// code-owned facts grant no engine decoder/service support and still require
// exact audited source/layout artifacts and the selected publisher's test record.
atlas::CompiledRunCapabilities publisher_capabilities();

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
  std::map<std::uint32_t, atlas::MatchingPolicyId> matching_policies = {};
  std::vector<atlas::InstrumentId> selected_instruments = {};
  // Trade the catalog's options and option strategies too. Off by default: they add books and
  // definitions to their segment's market data.
  bool options = false;
  // Trade FX spot and link books too, and convert between each pair's future, spot and link
  // (spec §9.4 FX triangle). Off by default for the same reason.
  bool fx = false;
};

// Add the conversion routes of every catalog FX triangle whose three books `engine` holds.
void add_fx_routes(const atlas::Catalog &catalog, SegmentEngine &engine);

// Allocation stages of a catalog matching policy. LMM stages marked options_only are left out
// unless `option` is set. Throws if a parameter has no exact representation here.
AllocationProfile allocation_profile(const atlas::MatchingPolicy &policy, bool option);

// Every instrument on `endpoint` this build trades: funds, futures outrights with one tick band,
// and SP, SD, AQ, BF, CF, RATIO, EA, SA and FS strategies on them. Implied matching follows the
// catalog: IN where a profile of the strategy has its native recipe, OUT where that profile allows
// it, except for SA, FS, EA and GD. Orders for other instruments are rejected.
// With `options.options`: also options (tick bands included) and the option pairs, SA and GD.
// Their implied routes need activation where the recipe says so, their matching policy keeps its
// options-only stages, and a cabinet price off the instrument's smallest tick is no implied source.
// shortcut: FX spot and link instruments are not admitted; extend this with the engine support
// they need.
std::vector<EngineInstrument> engine_instruments(const atlas::Catalog &catalog,
                                                 std::uint32_t endpoint,
                                                 const NativeOptions &options = {});

// One segment: its matching engine and gateway. Not movable: the gateway references the engine.
struct Segment {
  // Construct one owner and explicitly compile selected v2 calendar-source recipes.
  Segment(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog,
          std::shared_ptr<FuturesAccount> account, const NativeOptions &native = {})
      : engine(engine_instruments(*catalog, config.endpoint, native), native.depth,
               native.reverse_ties),
        // Resolve a selected gateway owner without creating a missing service.
        gateway(std::move(config), catalog, engine, std::move(account)),
        activation(*catalog, engine) {
    gateway.activation = &activation;
    if (native.fx && native.depth > 0)
      add_fx_routes(*catalog, engine);
    if (catalog->definitions().contract_version == 2)
      engine.before_commit = [this](std::uint32_t id, const OrderRequest &request,
                                    const EngineResult &result) {
        gateway.validate_match(id, request, result);
      };
    if (catalog->definitions().contract_version == 2 && native.depth > 0)
      for (const auto &recipe : catalog->definitions().recipes)
        if (recipe.direction == atlas::Composition::bf_from_calendars &&
            recipe.side == atlas::Side::buy && engine.has(local_id(recipe.target))) {
          const auto *target = catalog->find(recipe.target);
          const auto *front = catalog->find(target->legs.front().instrument);
          engine.add_calendar_recipe(
              local_id(recipe.target), local_id(recipe.sources[0].instrument),
              local_id(recipe.sources[1].instrument), reference_price(*catalog, *front),
              recipe.allocation_policy.value());
        }
  }
  Segment(const Segment &) = delete;
  Segment &operator=(const Segment &) = delete;

  SegmentEngine engine;
  SegmentGateway gateway;
  OptionActivation activation;
};

// The identities messages bind to, as in scenarios/shared/market-snapshot.json: the CONFIGURATION
// artifact of the shared bundle and the CATALOG artifact of the foundation bundle.
atlas::ContentHash config_hash(const atlas::SharedContractBundle &bundle);
// Read the immutable nested financial catalog byte identity.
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
               FundMarket *fund = nullptr, const OptionActivation *activation = nullptr);

// The manifest channel carrying a segment's market data; throws if there is none.
const atlas::ChannelBinding &channel_binding(const atlas::SharedContractBundle &bundle,
                                             std::uint32_t segment);

// Gateway settings from the shared bundle.
GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint);

} // namespace marketlab
