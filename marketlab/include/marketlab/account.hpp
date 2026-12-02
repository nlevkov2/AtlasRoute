#pragma once
#include <atlas/core/config.hpp>
#include <atlas/wire/codec.hpp>

#include <map>
#include <memory>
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

  // Starts with `start`'s futures cash and contract positions.
  FuturesAccount(atlas::wire::Id id, std::shared_ptr<const atlas::Catalog> catalog,
                 const atlas::AccountSnapshot &start, atlas::AccountLimits limits);

  // Whether one more order of `quantity` lots (at most that many fills) fits both capacities.
  bool admits(std::uint64_t quantity) const {
    return orders.size() < kCapacity && executions_.size() + quantity <= kCapacity;
  }
  // Why filling `quantity` lots completely would break a financial limit, or nullptr. `signed_lots`
  // is positive for a buy and `order_fee` the order's fee when fully filled. Every constituent is
  // charged on its own net position, with no offset between instruments. An order that lowers a
  // charge is never refused for that charge; each charge is convex in the filled quantity, so
  // checking the full fill also bounds every partial one.
  // Stress rows bound |coefficient * net factor exposure| in USD. Factor exposure is in native
  // contracts, so a coefficient is USD per contract. The account's rows and those of the order's
  // instrument and legs apply.
  const char *financial_refusal(const atlas::InstrumentSpec &spec, std::int64_t signed_lots,
                                std::int64_t order_fee) const;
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
  std::shared_ptr<const atlas::Catalog> catalog_;
  atlas::AccountLimits limits_;
  std::uint32_t currency_;
  std::int64_t cash_, fees_ = 0; // 1e-8 currency units, like atlas::Money
  std::uint64_t revision_ = 1;
  std::vector<Executed> executions_;
  std::map<atlas::wire::Id, std::int64_t> positions_; // signed lots by instrument
};

} // namespace marketlab
