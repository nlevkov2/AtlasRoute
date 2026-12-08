#pragma once
#include "marketlab/md_publisher.hpp"

#include <atlas/core/catalog.hpp>

#include <map>
#include <optional>
#include <span>
#include <vector>

namespace marketlab {

// One channel's futures market in CME MDP 3.0 bytes (schema 1 version 13, spec §9.7), rebuilt only
// from the LAB packets of the same committed events. Templates: SecurityStatus 30, book 46, trade
// summary 48, snapshot 52, future 54 and spread 56 definitions. Byte layout: cme-mdp3-v13.json.
//
// Prices are scaled by DisplayFactor, as CME does. Instruments keep LAB identities: the exchange is
// XLAB and SecurityID is the local ID. The fund is not a CME product and is left out. What LAB
// packets do not say is null, or 0 where CME allows no null: order counts and aggressor sides.
// Times are UTC nanoseconds given by the caller. Single owner thread.
class CmePublisher {
public:
  static constexpr std::size_t kMaxPacket = 1'420; // the largest in the reference captures

  // `catalog` must outlive the publisher.
  CmePublisher(const atlas::Catalog &catalog, std::uint32_t channel);

  // Incremental feed: apply one LAB packet, in sequence. Returns the CME packets of the event it
  // completes; none if the event shows nothing CME carries.
  Packets apply(std::span<const std::uint8_t> packet, std::uint64_t utc);
  // One loop of the instrument definition feed, and one of the snapshot feed. Each loop restarts
  // its own packet sequence at 1. A snapshot names the last incremental packet it includes.
  Packets definitions(std::uint64_t utc) const;
  Packets snapshot(std::uint64_t utc) const;

private:
  struct Instrument {
    const atlas::InstrumentSpec *spec = nullptr;
    std::string asset;
    char algorithm = 0;
    int implied_levels = 0;
    bool shows_implied = false;
    std::map<Price, std::uint64_t> depth[2][2]; // [explicit, implied][buy, sell]
    std::optional<std::uint8_t> status;         // unset: not traded in this run
    std::uint32_t sequence = 0;                 // RptSeq
    std::uint64_t updated = 0;
  };
  struct Entry {
    std::uint32_t security;
    std::uint32_t sequence;
    std::int64_t price;
    std::uint64_t quantity;
    std::uint8_t level, action;
    char type;
  };
  struct Event {
    std::vector<const Instrument *> statuses;
    std::vector<Entry> trades, quotes, implied;
  };
  void book(Instrument &i, const atlas::wire::BookDelta &b);
  Packets finish(std::uint64_t utc);

  std::uint32_t channel_;
  std::map<atlas::wire::Id, Instrument> instruments_;
  std::uint32_t sequence_ = 0; // of the incremental feed
  Event event_;
};

} // namespace marketlab
