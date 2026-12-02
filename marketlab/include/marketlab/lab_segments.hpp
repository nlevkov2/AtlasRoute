#pragma once
#include "marketlab/gateway.hpp"
#include "marketlab/segment_engine.hpp"

#include <atlas/core/config.hpp>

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

// Every instrument on `endpoint` this engine can match: FIFO futures outrights and SP calendar
// spreads with unit legs and one tick band. Orders for other instruments are rejected.
// shortcut: other families, matching policies and tick tables are not admitted; extend this with
// the engine support they need.
std::vector<EngineInstrument> engine_instruments(const atlas::Catalog &catalog,
                                                 std::uint32_t endpoint);

// One segment: its matching engine and gateway. Not movable: the gateway references the engine.
struct Segment {
  Segment(GatewayConfig config, std::shared_ptr<const atlas::Catalog> catalog)
      : engine(engine_instruments(*catalog, config.endpoint)),
        gateway(std::move(config), std::move(catalog), engine) {}
  Segment(const Segment &) = delete;
  Segment &operator=(const Segment &) = delete;

  SegmentEngine engine;
  SegmentGateway gateway;
};

// Gateway settings from the shared bundle. LAB binding of the Connect hashes: config_hash is the
// shared bundle root and catalog_hash the foundation bundle root.
GatewayConfig gateway_config(const atlas::SharedContractBundle &bundle, std::uint32_t endpoint);

} // namespace marketlab
