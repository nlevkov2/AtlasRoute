#pragma once
#include "marketlab/event_kernel.hpp"
#include "marketlab/order_book.hpp"

#include <atlas/wire/codec.hpp>

#include <array>
#include <filesystem>
#include <functional>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace marketlab {

using Packets = std::vector<std::vector<std::uint8_t>>; // encoded datagrams or recovery frames

struct ChannelConfig {
  atlas::wire::Id run_id{};
  std::uint32_t channel = 0;
  std::uint64_t epoch = 1;
  std::uint64_t catalog_epoch = 1;
  atlas::wire::Hash config_hash{}, catalog_hash{};
  std::uint64_t producer_prefix = 2;
};

struct PublishedInstrument {
  atlas::InstrumentId id;
  std::uint64_t definition_version = 1;
  std::string definition_json; // canonical InstrumentSpec JSON from the shared catalog
  bool implied = false;        // the engine matches implied routes into this instrument
  OrderBook *book = nullptr;
  // Implied liquidity to disseminate, best first, for an aggressor side. Unset: none is displayed.
  std::function<std::vector<std::pair<Price, Qty>>(Side aggressor)> implied_depth;
  // Current trading state. Unset: always OPEN.
  std::function<atlas::TradingState()> state;
  atlas::wire::QuantityDomainCode domain = atlas::wire::QuantityDomainCode::contract_value;
  // Option activation (1 INACTIVE, 2 WAITING, 3 ACTIVE) of a strategy an RFQ activates, carried in
  // its SecurityStatus and republished when it changes. Unset: the field is absent.
  std::function<std::uint8_t()> activation = {};
};

// Canonical InstrumentSpec JSON by instrument ID hex, read from the catalog file whose hash the
// bundle binds. Throws if the bytes differ from `expected`.
std::map<std::string, std::string> load_definitions(const std::filesystem::path &catalog_file,
                                                    const atlas::ContentHash &expected);

// Turns committed book changes into shared LAB market data for one channel (spec §9.7,
// docs/specs/01b-shared-contracts.md §7.4): ALMD datagrams of at most 1,200 bytes and ALRC recovery
// frames. Call publish() once per complete exchange event, after it commits. Single owner thread.
//
// Displays the best 10 explicit price levels per side as price operations; deeper levels are
// unknown to clients, not empty. Implied liquidity is disseminated
// separately where the catalog permits it; it may overlap explicit liquidity on other books.
// Recovery answers from the displayed state, so every snapshot is cut exactly at the last published
// event. Trades carry an ID of this channel and the exchange's logical time, set with time().
class MarketDataPublisher {
public:
  static constexpr std::size_t kDisplayedLevels = 10;
  static constexpr std::size_t kMaxDatagram = 1'200;

  MarketDataPublisher(ChannelConfig config, std::vector<PublishedInstrument> instruments);

  void time(SimTime now) { now_ = now; }
  // Opening event: every definition, its status and a cleared book side. Must be published first.
  Packets open();
  Packets
  publish(); // one event from pending book and state changes; empty when nothing visible changed

  // Answer one complete ALRC request frame with chunks plus SnapshotComplete, or a reject.
  // Empty means the request was malformed or not for this channel: close the connection.
  Packets recover(std::span<const std::uint8_t> request);

  const atlas::wire::ChannelCut &cut() const { return cut_; } // end of the last published event
  // Hash chain over every datagram produced, to compare a replay with its live run.
  const atlas::wire::Hash &output_digest() const { return digest_; }

private:
  using Depth = std::array<std::map<Price, Qty>, 2>; // by Side
  struct State {
    PublishedInstrument spec;
    Depth displayed;         // explicit
    Depth displayed_implied; // disseminated implied
    std::uint64_t sequence = 0;
    atlas::TradingState published = atlas::TradingState::open;
    std::optional<std::uint8_t> activation = {}; // as published
    std::uint64_t capability_version = 1;        // of the published state
  };

  Packets emit(std::vector<atlas::wire::MarketPayload> records);
  // Replace what one domain displays, appending only the differences.
  static void update(State &s, atlas::wire::BookDomainCode domain, Depth after,
                     std::vector<atlas::wire::MarketPayload> &records);
  std::string snapshot_json(const atlas::wire::Id &snapshot_id,
                            const std::vector<const State *> &scope) const;

  ChannelConfig config_;
  std::vector<State> states_;
  atlas::wire::ChannelCut cut_;
  atlas::wire::Hash digest_{};
  std::uint64_t next_snapshot_ = 1, next_trade_ = 1;
  SimTime now_ = 0;
};

} // namespace marketlab
