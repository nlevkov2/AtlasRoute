// Authoritative simulator wallets, historical children and versioned execution lineage.
// V2 corrections apply one atomic recorded settlement/position delta and retain
// charged fees. Futures entry notional, valuation and margin never synthesize cash.
// Legacy account recovery/behavior remains available only for explicitly v1 runs.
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

  // Pin one authoritative wallet identity, scope and starting actual cash.
  Account(atlas::wire::Id id, std::string scope, atlas::Money cash)
      : id(id), scope_(std::move(scope)), currency_(cash.unit.value()), cash_(cash.coefficient) {}
  // Release owned account history after all gateway owners have stopped.
  virtual ~Account() = default;

  // Whether one more order with at most `executions` fills fits both capacities.
  bool admits(std::uint64_t executions) const {
    return (!version_two_ || (orders.size() + 1) * 2048 + retained_bytes_ < retained_limit_) &&
           orders.size() < kCapacity &&
           executions_.size() + corrections_.size() + executions <= kCapacity;
  }
  // Test retained identity admission without evicting reversal or deduplication history.
  bool executions_full() const { return executions_.size() + corrections_.size() >= kCapacity; }
  // Applies postings, rounded settlements and the order's fee change.
  void post(const atlas::wire::EconomicGroup &group, atlas::wire::MoneyRecord fee_change);

  // Undo a posted group's positions and settlements, not its fees. Throws std::runtime_error if it
  // was already corrected or if undoing it would leave the broker short.
  void reverse(const atlas::wire::EconomicGroup &group, const atlas::wire::Id &correction,
               std::optional<atlas::wire::Id> replacement);

  // Enable the v2 accounting contract only before this account has admitted activity.
  void use_version_two(std::size_t byte_limit = 33554432);
  // Atomically reverse/replace one active lineage head; identical redelivery is a no-op.
  bool correct(const atlas::wire::EconomicGroup &prior,
               const std::optional<atlas::wire::EconomicGroup> &replacement,
               const atlas::wire::Id &correction);
  // Effective native activity excludes busted heads; historical OrderState remains monotone.
  std::uint64_t economic_quantity(const atlas::wire::Id &child) const;
  // Return actual recorded cash only; this is simulator truth, never a notional measure.
  std::int64_t cash_balance() const { return cash_; }
  // Return separately retained fee expenditure in the wallet's posting units.
  std::int64_t fee_total() const { return fees_; }
  // Read the accounting version that invalidates stale planning and recovery views.
  std::uint64_t revision() const { return revision_; }
  // Canonical AccountRecovery JSON (contracts/account-recovery-v1.schema.json) for the whole
  // account at this instant; `cut` names the requesting session's position in it.
  std::string snapshot_json(const atlas::wire::Id &run_id, const atlas::wire::Hash &config_hash,
                            const atlas::wire::RecoveryCut &cut) const;

  const atlas::wire::Id id;
  std::map<atlas::wire::Id, ClientOrder> orders; // by child ID, unique across endpoints

protected:
  // Identify the wallet policy domain; broker purchase cash remains separate.
  bool futures() const { return scope_ == "FUTURES"; }
  // Read a recorded native position, treating an absent row as exact zero.
  std::int64_t position(const atlas::wire::Id &instrument) const;

  std::string scope_; // FUTURES or BROKER
  std::uint32_t currency_;
  bool version_two_ = false;
  std::size_t retained_bytes_ = 0;
  std::size_t retained_limit_ = 33554432;
  std::int64_t cash_, fees_ = 0;                      // 1e-8 currency units, like atlas::Money
  std::map<atlas::wire::Id, std::int64_t> positions_; // signed native steps by instrument

private:
  struct Executed {
    atlas::wire::Id execution, child;
    std::uint32_t version;
  };
  struct Lineage {
    atlas::wire::EconomicGroup original;
    std::optional<atlas::wire::EconomicGroup> active;
    std::vector<atlas::wire::Id> corrections;
  };
  struct Head {
    atlas::wire::Id origin{};
    atlas::wire::Hash hash{};
    std::uint32_t version{};
  };
  std::map<atlas::wire::Id, Lineage> lineages_;
  std::map<atlas::wire::Id, Head> heads_;
  struct Corrected {
    atlas::wire::Id correction, prior;
    std::uint32_t version;
    std::optional<atlas::wire::Id> replacement;
    atlas::wire::Id child{};
    std::uint16_t reason = 1;
    atlas::wire::Hash digest{};
    atlas::wire::Hash prior_hash{};
    std::optional<atlas::wire::Hash> replacement_hash{};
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
  // `premium`: cash the order pays at its limit when it fills completely (options), reserved
  // from the cash check.
  const char *financial_refusal(const atlas::InstrumentSpec &spec, std::int64_t signed_lots,
                                std::int64_t order_fee, std::int64_t premium = 0) const;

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

  // Subtract outstanding broker cash reservations from actual spendable wallet cash.
  std::int64_t free_cash() const; // 1e-8 currency units
  // Subtract possibly fillable broker sell reservations from recorded held shares.
  std::int64_t free_shares(const atlas::wire::Id &instrument) const;

  struct Working {
    std::int64_t cash = 0;   // reserved by a buy
    std::int64_t shares = 0; // reserved by a sell
  };
  std::map<atlas::wire::Id, Working> working; // by child ID
};

} // namespace marketlab
