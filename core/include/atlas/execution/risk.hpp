// Pure account-wide pre-trade risk envelope (ledger-risk §9; core-oms §7.2 support bound).
//
// Purpose and ownership:
//   Given the committed account (actual positions, recorded wallet cash, charged fees) and
//   EVERY independently fillable commitment (live, UNKNOWN, receipt-unposted and proposed
//   children across both wallets), compute the conservative envelope and every violated
//   limit row. The function is deterministic and side-effect free; the core (through
//   LedgerEngine::prepare) is the only caller that turns an envelope into a reservation.
//
// Independence model (the central safety rule):
//   Each commitment's fill fraction ranges independently over [0, 1] of its remaining
//   maximum. Separate child orders are NEVER treated as correlated, even when a planner
//   submitted them as a balanced wave. A native listed strategy child is one commitment
//   whose leaf vector moves together (atomic native fill under the selected profile).
//   * Linear row h:   upper = h*p + sum(max(0, h*r_i)),  lower = h*p + sum(min(0, h*r_i)).
//   * Leaf interval:  lo = p + sum(min(0, r_ij)), hi = p + sum(max(0, r_ij)),
//                     U = max(|lo|, |hi|); margin_upper = sum(margin_per_step * U),
//                     gross_upper = sum(|reference * multiplier * step| * U).
//   Sum-of-component-maxima may overestimate a correlated strategy's portfolio maximum; it
//   is safe and grants no inter-instrument or futures/broker offset (ledger-risk §9.3).
//
// Wallet rule (§9.4): for each (wallet, currency):
//   recorded_cash - D - F - R >= margin_upper (futures collateral currency) or >= 0 (others).
//   D = remaining cash debit bound, F = unpaid incremental fees, R = settlement rounding
//   allowance. No pending sale proceeds, other-wallet cash or unrealized P&L funds anything.
//
// Legacy limit mapping: the existing single-currency AccountLimits (margin/fee/gross caps)
// keep their per-wallet interpretation from CorrectionAccounting; they are applied to each
// wallet's own currency and never summed across wallets or currencies.
//
// Units: positions/vectors are signed i64 native steps; money values are exact whole
// currency units (Rational). All arithmetic is checked; failure returns OVERFLOW.
// Thread ownership: none. Exclusions: no options stress model, no FX conversion rows, no
// nonlinear vertex sets (callers must refuse POSTING_BOUND_UNAVAILABLE for those products).
#pragma once
#include <atlas/core/config.hpp>
#include <atlas/execution/financial_policy.hpp>
#include <map>
#include <optional>

namespace atlas::execution::ledger {
// One signed leaf change in native leaf steps.
struct LeafChange {
  InstrumentId instrument;
  std::int64_t steps{};
};
// One independently fillable commitment at its full remaining maximum.
struct CommitmentVector {
  ChildId child;
  ParentId parent;
  c::AccountScope scope{};
  std::vector<LeafChange> maximum_change; // atomic leaf vector at full remaining fill
  CurrencyId currency;
  Rational maximum_debit, maximum_unpaid_fee, rounding_allowance; // >= 0, whole currency
  Rational maximum_progress;                                      // parent basis units
  std::optional<InstrumentId> covered_sale_instrument;            // broker inventory claim
  std::int64_t covered_sale_steps{};
};
// A named linear scenario/factor row over native positions, both signs checked.
struct LinearRiskRow {
  std::string row_id, scenario, unit;
  std::map<InstrumentId, Rational> coefficients; // per native step of each instrument
  Rational positive_limit, negative_limit;       // both nonnegative magnitudes
};
// Recorded actual wallet balances (cash already includes the debit of charged fees).
struct WalletBalance {
  c::AccountScope scope{};
  CurrencyId currency;
  Rational recorded_cash, charged_fees;
};
using PositionKey = std::pair<c::AccountScope, InstrumentId>;
struct RiskInput {
  const Catalog *catalog = nullptr;
  std::map<PositionKey, std::int64_t> positions;
  std::vector<WalletBalance> wallets;
  std::vector<CommitmentVector> commitments;
  std::vector<LinearRiskRow> rows;
  AccountLimits limits; // legacy per-wallet caps in their own currency
  std::uint64_t revision{};
};
struct LeafEnvelope {
  c::AccountScope scope{};
  InstrumentId instrument;
  std::int64_t current{}, lo{}, hi{}, worst_absolute{};
};
struct WalletEnvelope {
  c::AccountScope scope{};
  CurrencyId currency;
  Rational recorded_cash, charged_fees, debit, unpaid_fees, allowance, held_margin, margin_upper,
      gross_upper, available;
};
struct RowBound {
  std::string row_id, scenario, unit;
  Rational current, upper, lower, positive_limit, negative_limit;
};
struct RiskEnvelope {
  std::vector<LeafEnvelope> leaves;
  std::vector<WalletEnvelope> wallets;
  std::vector<RowBound> rows;
  std::vector<FinancialRefusal> violations; // empty == admissible
};

// Compute the complete envelope. A failed Result means the inputs could not be evaluated
// (unknown instrument, unit mismatch, overflow) — never that a limit was breached.
Result<RiskEnvelope, FinancialRefusal> evaluate(const RiskInput &input);
// Support bounds of one linear row over independent commitments (exposed for oracle tests).
Result<std::pair<Rational, Rational>> support_bounds(const LinearRiskRow &row,
                                                     const std::map<PositionKey, std::int64_t> &p,
                                                     const std::vector<CommitmentVector> &r);
// Convert existing factor-coefficient scenario rows into native-instrument linear rows using
// each catalog factor's dated instrument; unknown factors are refused, never dropped.
Result<std::vector<LinearRiskRow>, FinancialRefusal>
linear_rows(const Catalog &catalog, const std::vector<c::ScenarioRiskRow> &rows);
} // namespace atlas::execution::ledger
