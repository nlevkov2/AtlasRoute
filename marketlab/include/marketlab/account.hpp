#pragma once
#include <atlas/core/config.hpp>
#include <atlas/wire/codec.hpp>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace marketlab {

// One accepted client order. Futures orders are IOC, so they are terminal by the time anything
// outside their own command can observe them. Broker orders can keep working.
struct ClientOrder {
  atlas::wire::NewOrder request;
  std::uint64_t command_seq = 0;
  atlas::wire::OrderState state;
  std::uint32_t endpoint = 0;
  atlas::wire::Id session{};
  std::optional<atlas::wire::Fence> fence; // set once its trades are public
};

// Authoritative cash, positions, fees and order history of one account of a run (spec §9.1, §9.8).
class Account {
public:
  static constexpr std::size_t kCapacity = 65'536; // accepted children, and economic identities

  Account(atlas::wire::Id id, std::string scope, atlas::Money cash)
      : id(id), scope_(std::move(scope)), currency_(cash.unit.value()), cash_(cash.coefficient) {}
  virtual ~Account() = default;

  // Whether one more order with at most `executions` fills fits both capacities.
  bool admits(std::uint64_t executions) const {
    return orders.size() < kCapacity &&
           executions_.size() + corrections_.size() + executions <= kCapacity;
  }
  bool executions_full() const { return executions_.size() + corrections_.size() >= kCapacity; }
  // Applies postings, rounded settlements and the order's fee change.
  void post(const atlas::wire::EconomicGroup &group, atlas::wire::MoneyRecord fee_change);

  // Undo a posted group's positions and settlements, not its fees. Throws std::runtime_error if it
  // was already corrected or if undoing it would leave the broker short.
  void reverse(const atlas::wire::EconomicGroup &group, const atlas::wire::Id &correction,
               std::optional<atlas::wire::Id> replacement);

  std::uint64_t revision() const { return revision_; }
  // Canonical AccountRecovery JSON (contracts/account-recovery-v1.schema.json) for the whole
  // account at this instant; `cut` names the requesting session's position in it.
  std::string snapshot_json(const atlas::wire::Id &run_id, const atlas::wire::Hash &config_hash,
                            const atlas::wire::RecoveryCut &cut) const;

  const atlas::wire::Id id;
  std::map<atlas::wire::Id, ClientOrder> orders; // by child ID, unique across endpoints

protected:
  bool futures() const { return scope_ == "FUTURES"; }
  std::int64_t position(const atlas::wire::Id &instrument) const;

  std::string scope_; // FUTURES or BROKER
  std::uint32_t currency_;
  std::int64_t cash_, fees_ = 0;                      // 1e-8 currency units, like atlas::Money
  std::map<atlas::wire::Id, std::int64_t> positions_; // signed native steps by instrument

private:
  struct Executed {
    atlas::wire::Id execution, child;
    std::uint32_t version;
  };
  struct Corrected {
    atlas::wire::Id correction, prior;
    std::uint32_t version;
    std::optional<atlas::wire::Id> replacement;
  };
  std::vector<Corrected> corrections_;
  std::uint64_t revision_ = 1;
  std::vector<Executed> executions_;
};

// The futures account, shared by every futures endpoint of a run. Cash changes only by fees: the
// LAB has no settlement cycle to realize trading gains.
class FuturesAccount : public Account {
public:
  // Starts with `start`'s futures cash and contract positions.
  FuturesAccount(atlas::wire::Id id, std::shared_ptr<const atlas::Catalog> catalog,
                 const atlas::AccountSnapshot &start, atlas::AccountLimits limits);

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

private:
  std::shared_ptr<const atlas::Catalog> catalog_;
  atlas::AccountLimits limits_;
};

// The fractional broker's account: exact cash and held shares, independent of the futures account.
// Working orders reserve what they could still use: a buy its limit value, unpaid fees and one cent
// for rounding; a sell its shares.
class BrokerAccount : public Account {
public:
  // Starts with `start`'s broker cash and share positions.
  BrokerAccount(atlas::wire::Id id, const atlas::AccountSnapshot &start);

  std::int64_t free_cash() const; // 1e-8 currency units
  std::int64_t free_shares(const atlas::wire::Id &instrument) const;

  struct Working {
    std::int64_t cash = 0;   // reserved by a buy
    std::int64_t shares = 0; // reserved by a sell
  };
  std::map<atlas::wire::Id, Working> working; // by child ID
};

} // namespace marketlab
