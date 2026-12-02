#pragma once
#include <atlas/wire/codec.hpp>

#include <map>
#include <optional>
#include <string>
#include <vector>

namespace marketlab {

// One accepted client order. Only IOC orders are accepted today, so it is terminal by the time
// anything outside its own command can observe it.
struct ClientOrder {
  atlas::wire::NewOrder request;
  std::uint64_t command_seq = 0;
  atlas::wire::OrderState state;
  std::uint32_t endpoint = 0;
  atlas::wire::Id session{};
  std::optional<atlas::wire::Fence> fence; // set once its trades are public
};

// Authoritative futures account shared by every futures endpoint of a run (spec §9.1, §9.6).
// Cash changes only by fees: the LAB has no settlement cycle to realize trading gains.
class FuturesAccount {
public:
  static constexpr std::size_t kCapacity = 65'536; // accepted children, and economic identities

  // `cash` is in 1e-8 currency units, like atlas::Money.
  FuturesAccount(atlas::wire::Id id, std::uint32_t currency, std::int64_t cash)
      : id(id), currency_(currency), cash_(cash) {}

  // Whether one more order of `quantity` lots (at most that many fills) fits both capacities.
  bool admits(std::uint64_t quantity) const {
    return orders.size() < kCapacity && executions_.size() + quantity <= kCapacity;
  }
  void post(const atlas::wire::EconomicGroup &group, atlas::wire::MoneyRecord fee_change);

  std::uint64_t revision() const { return revision_; }
  // Canonical AccountRecovery JSON (contracts/account-recovery-v1.schema.json) for the whole
  // account at this instant; `cut` names the requesting session's position in it.
  std::string snapshot_json(const atlas::wire::Id &run_id, const atlas::wire::Hash &config_hash,
                            const atlas::wire::RecoveryCut &cut) const;

  const atlas::wire::Id id;
  std::map<atlas::wire::Id, ClientOrder> orders; // by child ID, unique across endpoints

private:
  struct Executed {
    atlas::wire::Id execution, child;
    std::uint32_t version;
  };
  std::uint32_t currency_;
  std::int64_t cash_, fees_ = 0;
  std::uint64_t revision_ = 1;
  std::vector<Executed> executions_;
  std::map<atlas::wire::Id, std::int64_t> positions_; // signed lots by instrument
};

} // namespace marketlab
