// Production adapter: the ledger/risk engine behind the core-owned FinancialPortV1 seam.
//
// Purpose: implement the canonical atlas::execution::FinancialPort / FinanceState contract
// (execution/include/atlas/execution/financial_port.hpp, owned and versioned by the core/OMS
// workstream) on top of the internal engine atlas::execution::ledger::LedgerEngine. This file
// does NOT copy or redefine the canonical contract: it includes it and derives from it. The
// canonical header must be on the include path; the standalone build compiles this adapter
// only when ATLAS_CANONICAL_FINANCIAL_PORT_INCLUDE (or an in-tree execution/include) exists.
//
// Responsibilities of the adapter:
//   * translate canonical operations to internal ones (BindChildMapping + ReserveWave are
//     joined and cross-checked into one all-or-nothing internal reservation);
//   * bind every prepare to the base state's run, configuration/catalog/profile hashes,
//     expected revision and transaction byte budget;
//   * wrap each next state in LedgerFinanceState, whose digest() is the canonical
//     state-content digest and which records its provenance (base digest, key) so validate()
//     can prove a preparation extends exactly the given base;
//   * project internal deltas to the canonical FinancialDelta (absolute child economics,
//     parent contributions, reservation summaries, correction status, new deficits,
//     duplicate / quarantine / account-fence flags);
//   * return a pure duplicate as the unchanged base handle and revision;
//   * refuse account recovery fail-closed (see recover()).
//
// Ownership: ledger/risk workstream. Thread: core thread only; no callbacks, sockets, files
// or mutable shared state. All arithmetic stays exact (Rational / scale-8 Money).
#pragma once
#include <atlas/execution/financial_port.hpp>
#include <atlas/execution/ledger.hpp>

namespace atlas::execution {

// Static bindings fixed at initial(): checked against every FinancialContext.
struct LedgerPortBinding {
  ContentHash config_hash, catalog_hash, profile_hash;
};

// Canonical immutable finance state wrapping one internal ledger state.
class LedgerFinanceState final : public FinanceState {
public:
  // Provenance of a prepared state: the base it extends and the key it was staged under.
  struct Provenance {
    ContentHash base_digest;
    FinancialTxnKey key;
  };
  // Wrap an internal state; computes the canonical content digest once.
  LedgerFinanceState(ledger::LedgerHandle state, LedgerPortBinding binding,
                     std::optional<Provenance> provenance);
  // Monotone financial revision of the internal state.
  std::uint64_t revision() const noexcept override;
  // Canonical digest of the complete state content.
  ContentHash digest() const noexcept override;
  // Ledger-owned dispatch generation (advanced by correction fences).
  std::uint64_t dispatch_generation() const noexcept override;
  // Read-only internal state (projections and tests).
  const ledger::LedgerState &ledger() const noexcept { return *state_; }
  // Shared internal handle.
  const ledger::LedgerHandle &handle() const noexcept { return state_; }
  // Run-level hashes bound at initial().
  const LedgerPortBinding &binding() const noexcept { return binding_; }
  // Base digest/key this state was prepared from; empty for the initial state.
  const std::optional<Provenance> &provenance() const noexcept { return provenance_; }

private:
  ledger::LedgerHandle state_;
  LedgerPortBinding binding_;
  std::optional<Provenance> provenance_;
  ContentHash digest_;
};

// FinancialPortV1 implementation over the internal ledger engine.
class LedgerFinancialPort final : public FinancialPort {
public:
  // Build the initial canonical handle from the run configuration (see LedgerEngine::initial).
  static Result<FinanceStateHandle, FinancialError>
  initial(RunId run, LedgerPortBinding binding, std::shared_ptr<const Catalog> catalog,
          AccountLimits limits, Money futures_cash, Money broker_cash,
          std::map<InstrumentId, std::int64_t> futures_positions,
          std::map<InstrumentId, std::int64_t> broker_positions,
          std::vector<ledger::LinearRiskRow> rows = {});
  // Stage canonical ops on a private copy of the internal base state.
  Result<PreparedFinance, FinancialError> prepare(const FinanceStateHandle &base,
                                                  const FinancialTxnKey &key,
                                                  std::uint64_t expected_revision,
                                                  std::span<const FinanceOperation> ops,
                                                  const FinancialContext &context) const override;
  // Prove the preparation extends exactly `base` (type, revision, digest, key, provenance).
  c::Check validate(const PreparedFinance &prepared, const FinanceStateHandle &base) const override;
  // Planner account view of both wallets at one revision (never summed).
  c::AccountRiskSnapshot snapshot(const FinanceStateHandle &base) const override;
  // Fail-closed: the producer contract for an account-wide joined recovery is unavailable.
  Result<PreparedFinance, FinancialError>
  recover(const FinanceStateHandle &base,
          const ValidatedFinancialRecovery &recovery) const override;
  // The canonical delta of a prepared result; never publishes it.
  const FinancialDelta &describe(const PreparedFinance &prepared) const override;
  // Internal state behind a canonical handle, or nullptr for a foreign implementation.
  static const LedgerFinanceState *inspect(const FinanceStateHandle &handle) noexcept;
};
} // namespace atlas::execution
