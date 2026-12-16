// Pure financial posting/fee policy calculations for the core-owned ledger (ledger-risk §§3-4).
//
// Purpose and ownership:
//   * Selects which *implemented* posting policy governs an instrument in a wallet, and
//     refuses every product whose cash semantics are not implemented (options premiums,
//     FX currency postings, quantity replacement) before any authorization occurs.
//   * Computes the existing LAB cumulative fee F(q) (RETAIN_CUMULATIVE_CHARGES_V1), the
//     exact monotone remaining fee bound and the looser planner affine bound.
//   * Computes the existing broker cumulative-consideration cent rounding increment
//     (posted = R(T+v) - R(T)) and its signed exact residual.
//   * Supplies the structured refusal vocabulary (ledger-risk §13.3) and exact text.
//
// Architecture role: stateless helpers used by risk.cpp and ledger.cpp. Nothing here owns or
// mutates balances; the only mutable financial state is LedgerState, installed by the core.
// Thread ownership: none (pure functions over immutable catalog definitions).
//
// Units: native quantities are i64 steps in the instrument QuantityDomain; fee and settlement
// results are exact whole-currency Rationals (USD 0.01 == 1/100), converted to the fixed
// 10^-8 Money coefficient only explicitly. Rounding uses the catalog's declared posting scale and
// rule (LAB: cents, nearest ties-to-even); no floating point, saturation or implicit scale.
//
// Failure behaviour: every arithmetic/representation failure is returned as a refusal with code
// OVERFLOW/UNIT_MISMATCH/...; callers must not publish partial results.
//
// Explicit exclusions: no option premium (LAB_PREMIUM_UPFRONT_V1 is a *proposed* policy),
// no FX base/quote posting, no automatic currency conversion, no futures principal/variation
// settlement. Those are reported as UNSUPPORTED_FINANCIAL_POLICY, never approximated.
#pragma once
#include <atlas/contracts/execution.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace atlas::execution::ledger {
namespace c = atlas::contracts;

// Existing pinned policy identities preserved from correction accounting (ledger-risk §§4.2-4.3).
inline constexpr std::string_view kFuturesCashPolicy = "FEES_ONLY_NO_SETTLEMENT_V1";
inline constexpr std::string_view kFeeRetentionPolicy = "RETAIN_CUMULATIVE_CHARGES_V1";
inline constexpr std::string_view kCorrectionPolicy = "ECONOMIC_REVERSAL_PAUSE_V1";
// Existing simulator broker behaviour, named here so a binary can advertise it explicitly.
inline constexpr std::string_view kBrokerSettlementPolicy = "BROKER_CUMULATIVE_CONSIDERATION_V1";
// Conservative independent-fill interval envelope used by risk.cpp (ledger-risk §9.3).
inline constexpr std::string_view kRiskEnvelopePolicy = "INDEPENDENT_FILL_INTERVAL_ENVELOPE_V1";
// Proposed/required extensions that are NOT implemented by this binary (§§4.5, 4.6, 8.5).
inline constexpr std::string_view kPremiumPolicyProposed = "LAB_PREMIUM_UPFRONT_V1";
inline constexpr std::string_view kFxPolicyRequired = "LAB_FX_CURRENCY_POSTINGS_V1";
inline constexpr std::string_view kQuantityReplacementRequired = "QUANTITY_REPLACEMENT_V1";

enum class Retryability : std::uint8_t {
  retryable = 1,           // a later state (fills, releases, new data) may admit it
  not_retryable = 2,       // the request itself is invalid or unsupported
  after_reconciliation = 3 // blocked by a freeze/deficit/correction until reconciled
};

// Structured refusal/fault row (ledger-risk §13.3). Expected values are exact decimal or
// rational strings; `revision` is the financial revision the decision was evaluated against.
struct FinancialRefusal {
  std::string code, path, scope, row, unit, requested_or_worst, available_or_limit;
  Retryability retryability = Retryability::not_retryable;
  std::uint64_t revision{};
};
// A refusal with every limiting row found, so the API can list all applicable limits.
struct LedgerError {
  FinancialRefusal primary;
  std::vector<FinancialRefusal> rows;
};

enum class PostingRole : std::uint8_t { none = 1, broker_consideration = 2 };
// The selected, implemented posting/fee policy for one instrument in one wallet.
struct PostingPolicy {
  std::string_view id;
  c::AccountScope scope{};
  PostingRole role{};
  const FeePolicy *fee = nullptr;
  const CurrencySpec *currency = nullptr;
};

// Render an exact rational as a terminating decimal when possible, otherwise "n/d".
std::string exact_text(Rational value);
// Stable wallet scope label used in refusal/deficit rows.
std::string_view scope_name(c::AccountScope scope) noexcept;
// Build a refusal with exact requested/limit strings; helper for every module.
FinancialRefusal refusal(std::string code, std::string path, std::string scope, std::string row,
                         std::string unit, Rational requested, Rational limit,
                         Retryability retryability, std::uint64_t revision);

// Select the implemented posting policy for `spec` in `scope`, or refuse with
// UNSUPPORTED_FINANCIAL_POLICY / FEE_POLICY_MISMATCH. Wallet mismatches (a fund in the
// futures wallet, a future in the broker wallet) are SETTLEMENT_POLICY_MISMATCH.
Result<PostingPolicy, FinancialRefusal>
select_posting_policy(const Catalog &catalog, const InstrumentSpec &spec, c::AccountScope scope);
// The policy identities this binary advertises as implemented and tested.
std::vector<std::string_view> implemented_policies();

// Existing cumulative fee F(q) in exact whole currency units for q native historical steps:
// F(0)=0; F(q>0)=round(max(minimum, per_unit*q*quantity_step), posting_scale, rule).
Result<Rational> cumulative_fee(const FeePolicy &fee, const InstrumentSpec &spec,
                                std::int64_t native_steps) noexcept;
// The same F(q) as a scale-8 Money coefficient (the representation carried on the wire).
Result<std::int64_t> cumulative_fee_money(const FeePolicy &fee, const InstrumentSpec &spec,
                                          std::int64_t native_steps) noexcept;
// Exact monotone maximum of unpaid incremental fees: F(charged_q + more) - F(charged_q).
Result<Rational> remaining_fee_bound(const FeePolicy &fee, const InstrumentSpec &spec,
                                     std::int64_t charged_steps,
                                     std::int64_t additional_steps) noexcept;
// Looser planner affine fee bound min + per_unit*q*step + one minor unit (§4.3); zero for q=0.
Result<Rational> affine_fee_bound(const FeePolicy &fee, const InstrumentSpec &spec,
                                  std::int64_t native_steps) noexcept;

// Round an exact amount to the currency posting scale with nearest ties-to-even.
Result<Rational> round_minor_unit(Rational amount, unsigned posting_scale) noexcept;
// One cumulative broker settlement increment (§4.4). All amounts whole currency units.
struct CumulativeSettlement {
  Rational exact_delta, posted_delta, residual_delta;
};
// carry/fill are unsigned exact consideration; sign is -1 for buys (cash out), +1 for sells.
Result<CumulativeSettlement> broker_settlement_increment(Rational carry, Rational fill, Side side,
                                                         unsigned posting_scale) noexcept;
// Exact unsigned entry value |n| * step * multiplier * |price| contribution of one posting.
Result<Rational> exact_consideration(const InstrumentSpec &spec, std::int64_t signed_steps,
                                     Rational price) noexcept;
} // namespace atlas::execution::ledger
