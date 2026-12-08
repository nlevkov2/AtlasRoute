#pragma once
// Client side of the shared LAB v1 gateway wire, built only on the shared contract libraries.
#undef NDEBUG
#include "marketlab/lab_segments.hpp"

#include <cassert>
#include <cstdio>

namespace marketlab::test {
namespace wire = atlas::wire;

inline const atlas::SharedContractBundle &shared() {
  static const auto bundle =
      atlas::load_shared_bundle(ATLAS_SOURCE_DIR "/scenarios/shared/bundle.json");
  assert(bundle);
  return *bundle.value();
}
inline const std::shared_ptr<const atlas::Catalog> &catalog() {
  return shared().foundation->catalog;
}

inline wire::Id id(std::uint64_t counter) {
  return atlas::CommandId::generated(1, counter).value().bytes(); // engine producer prefix
}

inline wire::GatewayFrame decode(const std::vector<std::uint8_t> &bytes) {
  const auto d = wire::decode_gateway(bytes);
  assert(d && d.consumed == bytes.size());
  return *d.frame;
}
template <class T> T body(const std::vector<std::uint8_t> &bytes) {
  return std::get<T>(decode(bytes).payload);
}
inline wire::EconomicGroup group(const std::vector<std::uint8_t> &bytes) {
  const auto f = body<wire::ExecutionFragment>(bytes);
  assert(f.fragment_count == 1 && f.fragment_index == 0);
  assert(atlas::sha256(
             {reinterpret_cast<const char *>(f.fragment.value.data()), f.fragment.value.size()})
             .bytes == f.group_hash);
  const auto g = wire::decode_group(f.fragment.value);
  assert(g && g.frame->execution_id == f.execution_id && g.frame->child_id == f.child_id);
  return *g.frame;
}
inline std::uint16_t reason(const std::vector<std::uint8_t> &bytes) {
  return body<wire::Reject>(bytes).reason;
}
inline constexpr std::uint16_t code(wire::ReasonCode r) { return static_cast<std::uint16_t>(r); }

struct Client {
  std::uint32_t endpoint;
  std::uint64_t seq = 1;

  std::vector<std::uint8_t> encode(wire::GatewayPayload p, std::uint64_t epoch,
                                   std::uint64_t s) const {
    const auto r = wire::encode(
        wire::GatewayFrame{shared().configuration.run.bytes(), epoch, s, endpoint, std::move(p)});
    assert(r);
    return r.value();
  }
  std::vector<std::uint8_t> frame(wire::GatewayPayload p) { return encode(std::move(p), 1, seq++); }
  std::vector<std::uint8_t> connect(std::uint64_t epoch = 0) const {
    return encode(wire::Connect{id(900),
                                id(901),
                                epoch,
                                0,
                                config_hash(shared()).bytes,
                                catalog_hash(shared()).bytes,
                                {}},
                  epoch, 0);
  }
};

inline wire::NewOrder order(std::uint64_t child, const char *alias, Side side, Price price,
                            std::uint64_t qty) {
  const auto &s = instrument(*catalog(), alias);
  return {id(child + 100'000),
          id(child),
          s.id.bytes(),
          s.catalog_epoch.value(),
          s.definition_version,
          static_cast<std::uint8_t>(side == Side::Buy ? 1 : 2),
          1,
          1,
          qty,
          price};
}

inline std::unique_ptr<Segment>
segment(std::uint32_t endpoint, GatewayConfig config,
        std::shared_ptr<FuturesAccount> account = make_account(shared())) {
  config.endpoint = endpoint;
  return std::make_unique<Segment>(std::move(config), catalog(), std::move(account));
}
inline std::unique_ptr<Segment> segment(std::uint32_t endpoint) {
  return segment(endpoint, gateway_config(shared(), endpoint));
}
inline std::uint32_t local(const char *alias) { return local_id(instrument(*catalog(), alias).id); }
// Resting liquidity from a background participant.
inline void rest(Segment &s, const char *alias, Side side, Price price, Qty qty) {
  assert(s.engine.submit(local(alias), {99, side, price, qty, Tif::Day}).rested == qty);
}
} // namespace marketlab::test
