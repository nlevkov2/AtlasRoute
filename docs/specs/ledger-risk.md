# AtlasRoute authoritative ledger, position accounting, reservations, and pre-trade risk

**Status:** implementation specification; no implementation, integration approval, or qualification result is asserted.  
**Research date:** 8 December 2026, America/Chicago.  
**Source repository:** `/Users/natelevkov/AtlasRoute/AtlasRoute`. The separate `/Users/natelevkov/Documents/ChatGPT/AtlasRoute` draft workspace was not used as implementation evidence.  
**Inspected HEAD:** `28851d76a8f7f675be217d8d5a0a397785c086b6`, branch `market-data-receiver`; initial `git status --short` was empty. No branch change is required.  
**Master:** [AtlasRoute Engineering Specification](../AtlasRoute_Engineering_Specification.md), dated 29 November 2026; inspected exact-byte SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. This is an observed input identity, not a hash for any future artifact.  
**Assigned deliverable:** `docs/specs/ledger-risk.md` only.

## 1. Scope, authority, and delivery boundary

Implement one core-owned financial authority for the single LAB account. It owns effective instrument positions, separate wallet/currency balances, charged fees, exact settlement residuals, execution lineage, parent financial progress, outstanding financial commitments, and admission decisions. Its changes commit with OMS lifecycle, grants, reservations, and dispatch eligibility in one authoritative core transition. The planner, ticker plant, gateway adapter, API, and analytical views never maintain independently writable balances or progress.

The master §§5.3–5.4, 8.4, 8.6–8.9, 9.1, 9.4, 9.6–9.8, and 13 govern this module. Existing [shared contracts](01b-shared-contracts.md), [financial ownership rules](../contracts/ownership.md), [catalog integration specification](catalog-contract-integration-update.md), and [v2 migration guide](../contracts/catalog-contract-v2-migration.md) supply the concrete compatibility baseline. Read older documents in light of the inspected source: some describe interfaces as future work that now have partial implementations. No assigned worktree or `engine-integration-contracts.md` is needed to implement this boundary.

“Authoritative” has two scopes:

* Inside `atlas-engine`, the core ledger is the sole financial state used for authorization and published account/progress projections.
* Across the protocol boundary, MarketLab owns actual accepted orders and executed economics. The engine is a conservative client estimate until those facts reconcile. An engine reservation cannot make a simulator order atomic with another child or undo a match.

Preserve simulation-only operation, bounded C++20 reducers, exact arithmetic, asynchronous journal enqueue, reserved safety controls, and stop-and-reconcile restart. There is no production transport, credit network, automatic currency funding, exchange margin estimate, or automatic resubmission after a crash.

### 1.1 Initial integration and complete product scope

| Stage | Required behavior and boundary |
| --- | --- |
| Initial futures vertical path | USD futures wallet; direct futures and supported native listed strategies; actual allocated legs; fees-only cash; all partial-fill risk; reservations; duplicate/bust/price-correction handling; cross-segment authority; public depletion coverage; replay and reconciliation. Start with existing CL and ES/MES/NES fixtures. |
| Broker/proxy integration | Independent broker wallet, covered fractional sells, persistent DAY orders, cumulative consideration and fees, shared parent progress across futures/broker, maturity/scenario tolerances, cancel races and stale holdings. |
| Product extensions in the master release | Options premiums and conservative stress, grouped/strip allocation, mixed private precision, FX report/economic/currency separation, multiple currencies and quantity-correction extensions. Use the same ledger and transaction mechanism. |

The staged sequence is an implementation dependency order. It does not remove the master’s options/rates/FX/broker acceptance scope. A binary must advertise its selected tested policies; an unsupported product is refused before authorization. A future required extension must not be described as implemented because its types, matcher, or fixture exists.

### 1.2 Policy labels used here

* **Existing policy:** an inspected implementation or established master/LAB policy to preserve.
* **Required behavior:** a consequence of the master’s safety or financial requirements.
* **Proposed decision:** a concrete default where the repository does not finish the decision. It is implementable and has explicit review implications in §15. It is not a claim of approval.

## 2. Existing implementation inventory and gaps

Paths in this inventory are relative to the inspected repository. These are source observations, not newly run test results.

| Existing path/surface | Actual implementation and reuse | Missing work for this specification |
| --- | --- | --- |
| `core/include/atlas/core/numeric.hpp`, `core/src/numeric.cpp` | Reduced signed-i64 `Rational`, checked 128-bit intermediates, exact scaling, floor/ceil and nearest/ties-to-even. | Preflight complete transition bounds; propagate representational failures without partial publication. No alternate money arithmetic. |
| `core/include/atlas/core/quantity.hpp` | Distinct `ContractQty`, `BundleCount`, `ShareQty`, `SpotReportQty`, `PositionQty`, `Price`, `OrderLimit`, `Money`, `Progress`, `Exposure`, `AllocatedPrice`, `ExactSettlement`, `SettlementPosting`; `Money` is fixed `10^-8`. `settle` retains exact-minus-posted residual. | Wallet qualification, currency vectors, cumulative rounding accounts, immutable posting audit records, and risk resource envelopes. |
| `core/include/atlas/core/catalog.hpp`, catalog/config loaders | Immutable economics, quantity step/quantum, multipliers, price and private allocation scales, fee/margin/stress/gross/guard policies, frozen anchors, exposure/progress mappings, fund scenarios and holdings. | Runtime selection must prove each admitted economic posting policy is implemented. Do not infer premium or FX cash behavior from `SettlementKind`. |
| `core/include/atlas/contracts/financial.hpp`, `core/src/contracts/financial.cpp` | Pure affine quote/equal-shift/last-leg allocation helpers and target-policy binding. No side effects. | Product posting preparation and bounds; retain these helpers for their licensed policies. They are not a general settlement engine. |
| `core/include/atlas/contracts/execution.hpp`, `execution_v2.hpp`, `core/src/contracts/execution_v2.cpp` | Owned parent/grant/job/result/reservation/authorization/report types and validators; orthogonal cancellation and certainty; v2 historical/economic quantities; wallet/currency snapshots; original/current lineage. | Full OMS/reservation/risk reducers and coherent ledger integration. Scalar `Reservation.cash/margin/fees`, `ParentLimits`, and `AccountLimits` are insufficient for a general currency vector. |
| `core/include/atlas/execution/correction_accounting.hpp`, `core/src/execution/correction_accounting.cpp` | `CorrectionAccounting` owns frozen child/parent mappings, original/current execution heads, hashes, pending corrections/fragments, retained fees, positions, progress, risk-deficit flags, pause/reconcile/resume, and checkpoint validation. Staged copies protect many local mutations. Defaults: 65,536 records, 32 MiB conservative retention accounting. | Reuse and integrate, rather than introduce another posting reducer. Today each instance has one `Money` currency and wallet, its own parent/grant maps, coarse financial checks, and no joint OMS/reservation commit. `consume` can install staging before a subsequent posting call. These are not a whole-core transaction guarantee. |
| Same correction owner’s validation | Futures scope requires empty settlements. Broker verifies consideration from exact posting prices/step/multiplier. Price replacement preserves target quantity, position vector, historical cumulative/leaves, and cumulative fees. | General multi-currency, premium options, grouped/nonlinear FX validation, arbitrary partial/quantity replacement, and aggregate account scenario risk. Current accepted quote shapes are primarily average/affine/relative/mixed-affine; grouped and FX types alone do not establish posting support. |
| `core/src/execution/gateway_recovery.cpp` | Joins v2 native gateway lineage to independently retained engine mappings, rebuilds recorded economics and fees, checks hashes and balances, preserves terminal history, fences corrected parents. | Account-wide multi-session consistent cut, both wallets in one core install, missing-report financial holds, currency vectors, reservation/public-hold restoration. Current join expects one balance/fee currency and complete matching child maps. |
| `core/include/atlas/wire/records.hpp`, codec, `protocol/lab-v1.json` | Stable child/execution IDs; distinct report sequence; hashed `EconomicGroup`, execution fragments, correction association, publication fence, recovery chunks. Wire groups carry no trusted engine progress. | No silent body/semantic changes. New required capabilities and projection/checkpoint fields need schema/version registration and producer/consumer vectors. |
| `marketlab/src/gateway.cpp` | Native target execution groups post allocated leaf quantities/prices. Strategy summaries/reporting allocations are `views`. Futures fee uses target native quantity times quantity step. V2 futures financial proposals precede book/account commit. Corrections reprice only single-posting executions in the current simulator control. | Producer extension for option premiums/FX monetary semantics and richer corrections; client cannot claim these from matcher family coverage. |
| `marketlab/include/marketlab/account.hpp`, `marketlab/src/account.cpp` | Run-wide futures account shared by endpoints, independent broker account, exact positions/cash/fee lineage. Futures cash fees-only. V2 corrections retain fees and stage recorded position/settlement changes. | Simulator remains independently implemented. Engine must not link its account/matching implementation to obtain financial truth. |
| `marketlab/src/broker.cpp` | 0.001-share steps, cent prices, limit DAY, partial/working fills, cumulative per-order cent consideration, incremental cumulative fees, cash/share holds, cancel/expiry reports. Buy reserves remaining limit value plus unpaid fee plus one cent; sell reserves inventory and separate fee cash. | Client mirrors conservative policy independently. Do not change broker cumulative rounding into per-fill independent rounding. Retained correction rows must be consumed exactly. |
| `market_data/include/atlas/market_data/{book_store,receiver,recovery,owner_runtime}.hpp` and sources | Core-owned immutable `MarketGeneration`, staged complete events, lineage, `available()` fence, committed cuts, all-or-nothing recovery installation, ordered runtime inputs/timers. No ledger or source-reservation mutation in BookStore. | Source-hold adapter, conflict serialization, private/public coverage proof, and causally later wave snapshots. Pointer presence is not availability. |
| `core/include/atlas/contracts/dispatch.hpp`, `domain.cpp`; queues/trace | Pure dispatch-token/cursor validation, bounded queue/pool contracts, stop/fence and causal vocabulary. | Core-to-I/O outbox and exact acknowledgement integration. Validation helpers do not send or cancel orders. |
| `tests/contracts/correction_accounting.cpp`, `tests/reference/{test_arithmetic,test_economics,test_catalog_v2}.py`, `tests/shared`, `marketlab/tests` | Existing fixtures/tests for fees-only cash, retained fees, effective/historical progress, price/bust lineage, duplicate recovery, broker cash, target allocation binding and mathematical economics. | Extend independently with §17 cases; do not count source inspection as a passing test run. |
| `scenarios/catalog-contract-v2/foundation/fees-margin.json` | LAB fee policy 1: USD 1 per native economic unit, minimum zero; policy 2: minimum USD 0.01, USD 0.005/share, minimum notional USD 1, cumulative cent ties-even. Margin cap USD 250,000. | These are fixture settings, not production fees. Denomination frictions in master examples are separate invented comparison inputs. |

The root CMake target `atlas::execution` currently comprises correction accounting and gateway recovery. There is no complete engine OMS/planner/risk service hidden behind the contract declarations. Existing v1 example artifacts may still appear within a v2 package; select the artifact’s own schema/version, not its enclosing directory name.

During final authoring checks, unrelated untracked `docs/specs/core-oms.md`, `docs/specs/order-gateway-client.md`, and `docs/specs/ticker-plant.md` appeared while HEAD remained unchanged. They were preserved; this inventory describes the inspected implementation at HEAD and does not treat those new specifications as implemented services.

No `AGENTS.md` was found in this source repository or its checked parent locations. No repository evidence confirmed Miguel’s ownership or an implemented multi-currency module; §14 defines the nonduplicating seam without assigning him work.

## 3. Exact units, signs, and economic meanings

### 3.1 Unit registry

| Value | Unit and representation | Rules |
| --- | --- | --- |
| Native order/fill quantity | Nonnegative i64 steps in the instrument’s `QuantityDomain`; wire u64 narrows only after range check. | Contract count, share steps, and spot base steps are different. Every positive quantity meets instrument minimum/maximum and legal quantum; partial reports follow their explicit report policy. |
| Legal action | `BundleCount` times `target_quantum`. | `x` bundles producing two contracts has order quantity `2*x`; fees/progress use two contracts, resource consumption uses per-bundle coefficients. |
| Position | Signed i64 native steps keyed by wallet, instrument and domain. | Buy positive; sell negative. Synthetic strategy summary positions are not additional holdings. |
| Public/order price | Signed coefficient at instrument `pricing.scale`. | Convert to whole quote units explicitly. Negative futures/strategy prices are supported where bounds permit. Fund and option positivity is a selected policy, not a universal integer restriction. |
| Allocated private price | Reduced `Rational` whole quote units with leaf instrument and allocation policy. | May be off the leaf order-entry tick only under a policy licensed for the actual target/recipe; must meet private precision and bounds. |
| Money | Signed i64 coefficient at fixed scale 8, explicit `CurrencyId`; e.g. USD 1 = 100,000,000; USD 0.01 = 1,000,000. | Currency posting precision is a policy distinct from storage precision. Never store cents directly as Money coefficients. |
| Exact monetary amount | `ExactSettlement` rational whole currency units. | Must carry currency and wallet. Conversion to Money is explicit; unsupported exact scale fails rather than truncates. |
| Exposure | Rational in a named basis/factor unit, e.g. dated futures contracts or nano exposure atoms. | Equal numeric values with different bases cannot be added. A fund scenario factor is not a fungible futures position. |
| Progress | Nonnegative rational in the frozen parent basis. | Confirmed economic execution of the mandate; not price, not gross legs, and not report `CumQty` copied from a gateway. |
| Margin/stress/gross | Money or exact currency-valued rows with explicit output currency; inventory caps remain native steps. | No accidental sum of USD, CAD, shares, index points, and lots. |
| Rounding residual | Signed exact currency amount `exact - whole_currency(posted)`. | Positive means the exact credit exceeds posted credit, or an exact debit is less negative than the posted debit. Residual is not spendable cash. |

All scalar arithmetic uses existing checked helpers. Reduced-i64 rational range is an admitted representation bound even when a larger mathematical rational exists. No saturation, unchecked signed negation of `INT64_MIN`, floating money, epsilon comparison, implicit scale conversion, or fallback double is permitted. Cumulative sums and every intermediate bound are checked. Equality of raw storage does not establish unit equality.

### 3.2 Position and price accounting

For leaf `j`, let signed native steps be `n[j]`, physical units per step `s[j]`, allocated price `P[j]` in quote units, and multiplier `m[j]` in currency per quote unit per physical unit. Its exact signed entry-value contribution is:

```text
entry_value[j] = n[j] * s[j] * m[j] * P[j]
position_after[j] = position_before[j] + n[j]
```

Entry value is an auditable cost/valuation measure. The cash policy below decides whether consideration is posted. “Cash-settled” lifecycle metadata and frozen settlement reference anchors do not themselves produce a cash event.

Authoritative positions equal initial native leaf holdings plus all active execution-head posting vectors and separately identified supported account adjustments. Net only identical wallet/instrument/domain positions. ES, MES and NES remain separate holdings; maturity and settlement identity remain separate; strategy gross legs never disappear because their factor delta sums to zero. Option positions remain options, with no inferred futures delta substitution. Fund shares remain broker inventory.

Store posting lots at their actual allocated prices; split lots of the same leaf at different prices remain distinct audit entries. A derived average must use signed/absolute quantity semantics appropriate to its stated purpose. An average price for a net-zero position is unavailable, not zero or division by zero.

**Proposed analytical cost-basis policy:** if realized/unrealized reporting is requested, derive deterministic FIFO matches within each wallet/instrument from the active corrected execution tape, ordered by original economic commit core sequence and posting ordinal. A replacement occupies its origin’s tape position. Recompute affected matches on correction; retain original historical tape separately. Starting lots require explicit dated cost anchors for complete P&L. Missing initial cost makes that P&L component unavailable. These are derived views of one ledger, never a second inventory store or cash authority. Initial risk integration need not offer a realized/unrealized split to post positions correctly.

At supplied marks, analytical active-trade valuation is `sum(n*s*m*(mark-P))`, plus explicitly valued initial lots. Record mark source/time/version. Price corrections change this view, including realized components; they do not settle P&L under the selected futures policy.

### 3.3 Rounding rules

1. Evaluate quantity conversions, quote identities, allocated economics, progress and scenario rows exactly before rounding.
2. Display asks round upward; bids downward. Buy guards round downward; sell guards upward. Traverse variable tick bands using their origins and boundary rules; a final submitted limit is already legal. Negative values use mathematical floor/ceil, not truncation toward zero.
3. Private allocation validates its own policy/scale and economic identity. Do not snap it to an unrelated outright tick.
4. Existing LAB currency/fee policies use their declared step and rounding, including cent nearest/ties-to-even where selected. Preserve `exact = posted + residual` for every settlement row.
5. Bounds round against admission: maximum debits/fees/margin upward, available credit and capacity downward. Never round down a worst-case progress/exposure bound to pass a limit.
6. Preserve each original posted row and its exact residual. Bust reverses those stored values; do not re-round the original under today’s marks, policy, or cumulative accumulator.
7. Grouping is policy: broker consideration and fees are cumulative per child; FX LAB currency settlements are separately rounded per economic conversion group unless a selected product policy explicitly defines cumulative grouping. The grouping key is persisted and versioned.

The rounding residual ledger stores both active effective residuals and historical reversal/correction rows. It may accumulate a rational amount larger than one minor unit across many independent groups. Do not sweep it to cash automatically. A future sweep must be a new identified settlement transaction with a reviewed policy.

## 4. Cash, fee, margin, and product policies

### 4.1 Wallet/currency separation

One account contains `FUTURES` and `BROKER` wallet scopes. A balance key is `(RunId, AccountId, AccountScope, CurrencyId)`. Currency equality does not permit a transfer between wallets. Each currency has recorded cash, committed debit/fee holds, and, where applicable, collateral capacity requirements. No expected sale proceeds, unrealized P&L, other-wallet balance, forecast FX conversion, or pending credit funds another child.

Default LAB starting cash is USD 1,000,000 in each wallet, with zero holdings unless a fixture seeds identical authoritative/client native holdings. Covered-sell/close fixtures require those seeded holdings. Loading a new run must not inherit or erase an unresolved old run implicitly.

For wallet/currency `k`:

```text
cash[k] = initial_cash[k]
          + sum(active recorded rounded settlement postings[k])
          + supported separately identified account cash adjustments[k]
          - charged retained fees[k]
```

Fee expenditure is a separate positive total but its debit appears once in cash. Reservations are encumbrances, not cash postings. Margin is a capacity requirement, not a purchase or fee debit. All authoritative projections derive from this equation and the same execution heads.

### 4.2 Futures: existing fees-only policy

Preserve `FEES_ONLY_NO_SETTLEMENT_V1` for the initial futures run. Ordinary futures/strategy economic groups require `settlements=[]`. Buying or selling a future changes positions/entry-price records and fees, with no principal, automatic realized P&L, variation-margin, or maturity settlement cash. Bust removes active position/entry economics; price correction replaces entry prices; neither creates a futures principal refund/debit. Retained fees remain charged.

LAB margin per ES/MES/NES lot is USD 10,000/1,000/100; CL-equivalent lots use USD 5,000. Other instruments need explicit nonnegative margin and stress rows plus gross caps and price bounds in the selected manifest. Strategy resource charges are conservative constituent charges. No cross-instrument or futures/broker margin credit is inferred. Account margin cap is USD 250,000, with tighter parent limits allowed.

The policy intentionally omits a real futures settlement cycle. CME describes daily cash settlement variation and product-dependent money rounding. That primary reference explains the distinction; it does not replace the established LAB model or its rounding with clearing behavior. [CME, Money Calculations for CME-cleared Futures and Options, 11 June 2015](https://www.cmegroup.com/clearing/files/CME-Money-Calculations-Futures-and-Options.pdf).

### 4.3 Cumulative fees: existing retained-charge policy

Preserve `RETAIN_CUMULATIVE_CHARGES_V1`. For each child, fee currency and selected fee policy, let `q` be historical native filled steps converted once through the instrument step. Existing cumulative fee is:

```text
F(0) = 0
F(q>0) = round_fee(max(minimum_fee, per_unit_fee * q * quantity_step))
incremental_debit = F(new_historical_q) - fee_already_charged
```

For each original economic group, validate its cumulative fee against the frozen policy and charge only the incremental difference. Fee-vector currency keys must be unique in the existing carrier; multiple components in one currency are aggregated under the frozen declared policy rather than presented as ambiguous duplicate counters. The monotone cumulative counter belongs to the child; it does not reset for a fragment, fill, wave, reconnect, or correction. A replacement group repeats the referenced group’s original cumulative fee facts and adds no fee. Bust does not refund historical charges or reduce the counter used by later original fills. A separately authorized fee adjustment would need its own identity and versioned policy; it is unsupported in the initial path.

There is no per-leg fee merely because a strategy has many posting rows. Existing policy 1 charges native target units, not absolute constituent sum or bundle count. A future per-leg fee profile must explicitly name that basis and upper bound. Multiple fee currencies require per-currency cumulative counters, never an untyped sum as in the current scalar helper.

For positive broker quantity `y` shares, existing LAB `F(y)` is `round_cent(max(0.01, 0.005*y))`. Planner interval feasibility uses a conservative affine bound, e.g. `0.01 + 0.005*y + 0.01` USD for the fee alone. Zero is a separate no-fee domain. Core authorization may tighten to the exact monotone cumulative maximum `F(q_hist+q_max)-F(q_hist)`, retaining a separate settlement-rounding allowance. Log which bound was used; never charge the affine allowance as an actual fee.

### 4.4 Broker consideration: existing cumulative settlement policy

LAB fund orders are limit DAY, price step USD 0.01, share step 0.001, positive minimum order notional USD 1.00, buys and covered sells only. A small later fill need not itself meet the original order’s minimum notional. Native partial fills may be as small as one supported share step.

For a child’s cumulative unsigned exact traded consideration `T`, persist cumulative rounded consideration `R(T)` and the exact accumulator. For a new fill with exact unsigned value `v`:

```text
cash_sign = -1 for buy; +1 for sell
posted_delta = cash_sign * (R(T+v) - R(T))
exact_delta = cash_sign * v
residual_delta = exact_delta - posted_delta
```

Thus total uncorrected consideration rounds once per child, not once per fill. An individual fill’s residual may exceed half a cent: it carries the difference between two cumulative rounding errors. Their cumulative residual remains within half a cent in the uncorrected child stream. Existing broker holds use one full cent for incremental settlement uncertainty. Sells reserve fee cash separately; expected proceeds do not cover even their own fee at authorization.

On correction, post the exact difference between the stored old and explicitly supplied replacement settlement rows. Current MarketLab correction recomputes a repriced group’s cent settlement independently. Consequently, a corrected stream need not equal a hypothetical recomputation of the whole child’s cumulative rounding. Preserve the reported rows and residuals; do not redistribute earlier cents across other fills. Recovery compares actual recorded settlements, not a newly generated ideal aggregate. This compatibility behavior requires a dedicated multi-fill correction test.

Maintain the original historical consideration carry used to validate later original fills separately from effective corrected settlement totals. The current broker does not rewind its working order’s `value/paid` accumulator on a correction. A bust or price correction therefore does not authorize the client to restart that cumulative accumulator at effective economic quantity/value. Persist both the producer-compatible historical carry and active settlement rows, with their distinct purposes; neither is a second cash balance.

### 4.5 Options premiums: proposed explicit extension

The master requires premium and option-position accounting. Current universal empty futures settlement vectors do not implement that requirement. Add a selected `LAB_PREMIUM_UPFRONT_V1` posting policy for the master’s option fixtures. It uses allocated option leaf prices, actual signed leaf contracts, step and multiplier:

```text
exact_premium_cash[currency] = -sum(option_signed_units * multiplier * allocated_premium)
```

Round per atomic economic group/currency to its configured minor unit with LAB ties-even, preserving the exact residual. Post option inventory and premium cash with fees atomically. Validate nonnegative option premiums/product bounds, short/gross caps and conservative stress rows. For an atomic listed option strategy, aggregate its proven simultaneous leaf premiums within the same wallet/currency; separately fillable children receive no expected-premium offset. A nonposting GD/SA summary never creates another premium.

Option financial policy is explicit metadata separate from futures cash policy. The old v2 `scope==futures => settlements.empty()` validator and producer must be extended together; simply weakening the check would permit fabricated futures principal. Require pure futures rows empty, option premium rows licensed, and mixed policy groups validated by posting role. Premium-style and futures-style option margining differ in actual markets, so do not derive the policy from the word “option.” [CME, A Primer on Margining Styles for Options](https://www.cmegroup.com/education/articles-and-reports/a-primer-on-margining-styles-for-options).

Automatic exercise, assignment, physical delivery and variation settlement are outside the selected LAB execution profiles. Their absence must be explicit: fence/cancel before configured product expiry, and require a new reviewed event policy before a run can cross such an event. Expiry does not silently delete held positions. Supporting these additional facilities is not a prerequisite to the master’s intraday options fixtures.

### 4.6 FX: required currency postings and proposed funding policy

Use the master’s distinct non-inverted and inverted policies. Preserve three quantities independently: report base-currency steps; exact normalized economic contract-equivalent quantity/progress; and exact base/quote settlement amounts. Do not compute economic cash from a rounded `LastQty` or compute leaves from an unrounded notional.

For spot base purchase of exact economic base amount `B` at quote-per-base price `P`, post `+B` base and `-B*P` quote; a base sale reverses both signs. Each rounded currency posting is paired with exact-minus-posted residual. Futures legs retain fees-only behavior. The FX-link policy must explicitly enumerate its futures and spot obligations, contract currency, report currency, settlement currency, inversion, side reversal, and quote transform; the displayed spread quote alone is not a cash multiplier. Native report inventory, if retained as an instrument position, is a diagnostic position domain, not a second copy of settled currency assets in spendable/risk totals.

For the LAB FX profile: 125,000 EUR and 100,000 CAD contract sizes; price scale 8; spot report step one base unit; minimum positive order 1,000 base units; residual-cancel threshold 1,000. Implied spot notional and spot `LastQty` round upward; futures/link contracts round downward; report leaves subtract rounded report quantity. Currency settlement separately rounds exact computed amounts to cents, ties-even. These thresholds and settlement rounding are LAB decisions.

**Proposed funding decision:** no automatic FX conversion, borrowing, or negative uncollateralized currency cash. Seed required debit currencies explicitly. An atomic conversion may post simultaneous credit/debit currencies but each debit must have its own prefunded/approved resource hold; no other order can spend its expected credits. A supported actual correction can reveal a negative balance and must still post, then freeze admission. Cross-currency risk summaries may use immutable reviewed adverse conversion rows; they cannot turn a converted estimate into spendable currency. Missing/stale conversion inputs block new affected valuation-dependent risk, not report posting.

CME’s FX Spot+ reference distinguishes rounded report quantities/leaves from economic amounts. It motivates this separation without asserting that LAB cent settlement or minimums reproduce CME credit/settlement facilities. [CME FX Spot Plus — Futures](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457317709/CME%2BFX%2BSpot%2BPlus%2B-%2BFutures).

## 5. Core-owned records and interfaces

The following are required logical fields and operations, not implementation code or a second package of financial primitives. Reuse the existing ID/unit types and records wherever their meaning suffices. Register material extensions through the existing contract/schema machinery.

### 5.1 Ownership model

`CoreState` is one published root at a `CoreSeq`. It contains the account financial state, canonical parent/child/grant/job/wave records, reservations, execution lineage/dedup history, private input cursors, public hold coverage, dispatch fence generation, bounded outbox, and projection cursor. Mutable access is confined to the core thread. Reactor and worker threads exchange owned envelopes or generation-checked pool handles.

`ParentAccounting`, `FrozenChildMapping`, `AccountingEntry`, and correction pending/applied state remain the accounting representation. Integrate their storage with canonical core parent/grant state. There must be one parent accounting record across futures and broker. Do not instantiate two independently mutating correction owners each claiming the same parent, then sum their progress in the API. Wallet views may partition execution rows, but reference the same parent and grant identities.

Extract/adapt existing correction validation/rebuild/application into staging helpers used by this root. Preserve its semantics, hashes, retained fees, pause policy and fixtures. A standalone `CorrectionAccounting` facade may remain for existing probes/tests, but production core calls must stage into the enclosing transaction. No callback may commit ledger state before the OMS stage succeeds.

| Required logical record | Fields and ownership |
| --- | --- |
| `FinancialState` | Run/account/config/catalog identities; accounting policy versions; monotone financial revision; balance map by wallet/currency; signed leaf positions; active and historical settlement/residual/fee records; effective execution heads; immutable initial state. Core only. |
| `FinancialPostingPolicy` | Immutable ID/version/hash; eligible instrument/target/recipe kinds; wallet; settlement roles (`NONE`, `BROKER_CONSIDERATION`, `OPTION_PREMIUM`, `FX_BASE`, `FX_QUOTE`); position role; currency sources; quantity/price/multiplier conversion; per-child/per-group rounding key, step and rule; fee basis/currency; permitted correction shapes; finite price/quantity debit-bound method. Catalog validation rejects missing/overlapping applicability. It supplies pure preparation/bound logic, never mutable cash. |
| `ExecutionKey` | Run, account, wallet scope, `ExecutionId`; immutable child/target owner binding. Endpoint/session/report sequence are provenance, not a way to post the same economic identity again. |
| `PostingRecord` | Posting ID derived from execution head/role/ordinal, parent/child, signed position or cash/fee/residual delta, all units, allocated price/policy, origin and active-head refs, source report/hash, commit sequence, reversal/replacement linkage. Never overwrite original rows. |
| `FinancialProgressRecord` | Parent/basis; original historical target steps; effective target steps and rational progress; frozen mapping version; origin/head/correction refs; historical and effective factor vectors; parent accounting revision. One delta per original or correction transition. |
| `ChildFinancialState` | Frozen child mapping and accepted semantics; wallet/currencies; original quantity; native historical counter; economic quantity; posted-original historical counter; latest validated leaves/certainty; cumulative fees by currency; cumulative exact/rounded consideration; receipt/staging completeness; reservation reference. |
| `UnpostedExecutionHold` | Child and missing historical quantity interval or conservative prior bound, native-report evidence cut, unposted maximum progress, financial and scenario envelope, pending group/hash refs. Retains capacity between an ahead-of-group terminal/fill report and actual complete posting. |
| `RiskEnvelope` | Current account revision/cut; all live child remaining and unposted economic vectors; native legal domains; price/economic posting bounds; per-wallet/currency debit and fee bounds; margin/gross/inventory/scenario/parent rows; policy versions and proof mode. |
| `ReservationRecord` | Existing `Reservation` identity/parent/wave/children/holds plus versioned wallet/currency vectors, per-child maximum quantities/progress, grant consumption, inventory close claims, envelope refs, financial status, source-hold status, authorizations/outbox refs, retained-release evidence. |
| `LiquidityHold` | Primitive key/native steps, source view/cut/lineage, conflict component and mode, child/wave attribution, predicted versus opaque origin status, live/consumed/public-covered phase, required fence/snapshot evidence. |
| `ReconciliationRecord` | Attempt/cut/session vector/account revision, requested coverage, complete history status/hashes, observed differences, quarantine reason, dispatch-fence ack, installed result and explicit-resume requirement. |
| `FinancialDelta` | Checked sparse position/cash/fee/residual/progress changes; expected revision; execution lineage changes and dedup decisions; parent/child/grant/hold consequences; read dependencies; required outbox/journal/projection capacity. Ephemeral staged proposal, not another balance store. |

### 5.2 Concrete API contract

All mutating operations below execute on the core owner and participate in §6. “Stage” functions return an owned plan or a structured refusal; they expose no mutations or sends. Call names are proposed internal APIs and need not be virtual classes.

| Operation | Input → output; obligations |
| --- | --- |
| `Ledger.stage_execution` | Ordered validated complete original group, source envelope and root view → `FinancialDelta` or duplicate/no-op/quarantine. Uses frozen engine mapping and actual posting rows. |
| `Ledger.stage_correction` | Association and/or replacement counterpart → pending-stage/fence change, or one reverse-plus-replace delta. Uses existing correction machinery. |
| `OMS.stage_report` | Native report, transport/session ordering and root → lifecycle/certainty/leaves/unposted-hold changes. A summary report never manufactures a fill posting. |
| `Risk.evaluate` | Root plus proposed normalized children and all existing remaining/unposted obligations → exact validated envelope or list of limiting/refusal rows. Pure, bounded, deterministic. |
| `Risk.stage_reserve` | Revalidated `PlanningResult`, current grant and concrete child intents → all-or-nothing reservation, grant consumption/return, mappings and authorized outbox entries. |
| `Risk.stage_resolution` | Fill, definitive no-send, terminal/recovery evidence → conversion of commitments into actuals and/or bounded release; re-evaluate all account and parent rows. |
| `Liquidity.stage_public_commit` | Available complete `MarketGeneration` or verified recovery-installation evidence plus fences → hold coverage changes and rebase/invalidation requests. No financial cash/progress posting. |
| `Core.prepare_transition` | One admitted ordered input plus current root → complete `PreparedTransition` including all participating deltas and reserved publication resources. |
| `Core.commit_transition` | Prepared transition against unchanged expected root/generation → one nonthrowing publication, sequence advance and owned effects. Failure before publication leaves prior business state intact. |
| `Core.apply_transport` | `TransportOutcome`/`FenceAck` → certainty, unsent/live reservation and stop state; no unsupported release. |
| `Core.reconcile_account` | Complete versioned account/replay cuts plus retained mappings/reservations → validated candidate installation or freeze/quarantine. |
| `Core.resume_parent` | Explicit authorized resume, reconciled parent, current time/readiness/risk → ACTIVE or stable refusal. Uses the existing correction resume policy. |
| `Core.snapshot` | Requested coherent cut → immutable financial/OMS/API projection with policy versions, deficits, uncertainty and public holds. Read only. |

No API/gateway field can set `confirmed_progress`, account cash, a fee debit, or a reservation directly. `EconomicExecutionGroup.exact_progress`, where present in an old engine-facing fixture, is validated against the frozen mapping; wire `EconomicGroup` has no progress field to trust.

## 6. One authoritative transition and failure atomicity

### 6.1 Transaction protocol

For each dequeued report, command, timer, market commit notification, worker result or transport result:

1. **Order and retain input.** Establish its core sequence candidate and retain its owned raw/canonical input plus producer/owner sequence. Perform transport duplicate/gap checks independently of economic dedup. A known economic duplicate may still close a transport gap without changing money.
2. **Preflight.** Reserve bounded scratch, identity/lineage entries, publication/projection slots, journal descriptors and any new child outbox capacity. Admission never sends to discover whether storage will fit. External facts use the reserved report/recovery lane, not ordinary admission capacity.
3. **Stage all consequences.** On private scratch, derive the financial delta using existing correction logic, OMS historical/economic state, parent progress and factors, grants, financial/source holds, dispatch generation, deficits, readiness, idempotency result and public events. Check every arithmetic operation and unit.
4. **Validate the complete candidate.** Rebuild/check positions, balances and fee/progress invariants against lineage; evaluate all current and remaining/proposed child risks; verify grant/hold conservation and cursor/identity compatibility. Known external financial facts are not rejected because they reveal a risk deficit.
5. **Publish once.** Install the complete candidate root or prevalidated bounded mutation set without allocation or recoverable failure. Ledger, OMS, progress, grant ownership, reservations, dedup markers and event cursor become visible at the same cut. Increase financial revision once if effective financial state changed; a pending correction may change dispatch/core state without increasing financial revision. Duplicates change neither financial revision nor semantic business state.
6. **Emit effects after commit.** Publish immutable projections, writer descriptors and authorized outbox work. I/O can start a child only after its reservation/mapping/authorization is committed. An unavailable consumer delays effects; it must not roll back a commitment that may already be visible elsewhere.

A single core writer removes the need for a distributed lock, but not the need for transaction staging. A ledger commit followed by an OMS update that can fail is forbidden. Calling `CorrectionAccounting.original()` on the live owner and later discovering an OMS slot, price check or projection overflow is forbidden. Pending fragments/correction associations and their freeze changes are committed coherently too.

The prepared state records all expected revisions. Core execution is serialized; any stale plan or changed dependency is revalidated or discarded before publication. Counter overflow requires an explicit barrier; counters never wrap to reuse authority.

### 6.2 Reservation and dispatch publication

`Risk.stage_reserve` creates all children of a wave with final native quantity, price/TIF, accepted semantics, session/wallet, grant mapping, source holds and financial envelope. It atomically consumes only the selected grant portion and returns/reactivates the unused portion once. Reserve all children across all segments and the broker, or none.

Reserve bounded outbox slots during preparation. Commit makes the entire wave’s children authorized; actual sends remain independent. If child B cannot later enqueue/send after child A starts, retain A and all possibly sent obligations. Only a proven never-started B can release its financial commitment, with its grant effect and lifecycle committed together. The unused target becomes demand eligible for later scheduling only when parent/wave reconciliation permits it.

`DispatchToken` remains the existing run/boot/parent-version/reservation/fence tuple. Add a checked reservation generation or immutable authorization lookup where needed; do not invalidate an already sent order because unrelated account revision advanced. Financial revision is required to revalidate a proposal, not permission to erase live authority. I/O checks current authorization and the monotone dispatch fence immediately before first byte. Reserve cancel/status controls independently. Finish an already partial frame or close the connection; never interleave cancellation bytes within it.

### 6.3 Failures and actual facts

* Invalid admission/proposal: refuse with no child, balance, grant debit or source hold installed. A separate observation/rejection event is allowed.
* Malformed/conflicting private input: retain/quarantine, do not advance its financial application cursor, preserve prior economics/holds, and commit a freeze/gap condition through reserved fault capacity.
* Valid external fill/correction exceeding a limit: post all verified economics atomically and commit a named deficit. Clip no position, fee, residual, negative balance, or excess progress. Fence new authorization and manage outstanding orders.
* Report retention/pool exhaustion: backpressure/close the reliable input as necessary, retain conservative unresolved obligations and replay/status requirement, freeze admissions. An unposted fact must be visible as uncertainty. No partial financial apply or silent report loss.
* Journal enqueue/trace failure: use an allocation-free latched stop fence, preserve control/report management, mark run/journal incomplete. Asynchronous enqueue is not durable commit. No synchronous disk flush on the routing path.
* Crash: no automatic journal-tail resubmission. Reconcile old effects before a fresh run/boot authorization barrier. Replay of an incomplete journal cannot claim complete reconstructed state.

The ability to refuse an external fact due to unavailable storage is an inability to complete reconciliation, not an economic rejection or successful account state. Reserve sufficient future-report budget before admitting new commitments (§13).

## 7. Economic identity, complete groups, and exactly-once posting

### 7.1 Identity domains

The canonical economic identity is `(run, execution_id)` for the master’s one-account run. Its account, wallet scope, child and target are permanent owner qualifications, not additional namespaces permitting reuse. The fully qualified internal `ExecutionKey` retains those owner fields, and a run-wide identity index must reject a different owner for an existing `(run, execution_id)`, including across wallet partitions. Stable IDs remain unique across segments, sessions and reconnects. `group_version` participates in the immutable content and correction reference; the initial implementation does not permit posting a second version under the same execution ID. Current replacements use a fresh execution ID and may retain group version 1, as the simulator does.

Apply the same run-wide owner-binding check to correction IDs before delegating to wallet-partitioned semantic-digest handling. A changed wallet/account cannot turn a previously seen correction into another reversal.

Transport keys are independently `(run, endpoint/session, session epoch, directional report sequence)`, with connection incarnation for byte provenance. A replay wrapper’s sequence or new `ReportId` does not change the economic key. Command idempotency, original execution identity, correction identity and public volume identity are separate tables with separate semantics.

Hash the complete immutable `wire::encode(EconomicGroup)` body as existing correction accounting does. Validate full bytes, owner and policy before posting. All posting legs, settlements, residuals, cumulative fees, views and any original embedded fence are included. A later publication fence arrives as a separate association; never edit the retained group bytes to attach it and then call the modified body an economic duplicate.

| Encounter | Required result |
| --- | --- |
| New original economic key with complete valid next historical fill | Stage and post once; retain body/hash and origin/head. |
| Same key and same complete content, including after later correction/recovery | Financial/progress/fee no-op. Never reactivate a superseded head. |
| Same key with different content/version/owner | `EXECUTION_IDENTITY_CONFLICT`; quarantine and freeze relevant financial authority. |
| Same report sequence with different payload | Transport integrity failure, even if a nested execution happens to be known. |
| Same execution in a new outer sequence/session | Economic duplicate; transport cursor may advance after validation. |
| New original with historical cumulative gap | Stage bounded input and require replay/status; do not infer the missing price or charge a cumulative fee as a second original fill. |
| New low-cumulative or suspected replacement group without association | Quarantine and fence; never post it as additional demand. Existing cumulative heuristic may classify quarantine, but cannot prove correction ownership. |

Retain identity tombstones, original hashes, complete origin/current economics and applied correction digests for the run. Never evict history to make an old duplicate financially new. Exhaustion stops new admission before required history would be lost.

### 7.2 Posting group completeness

Fragment staging is keyed by economic key/version, with frozen child, whole hash, count and per-index bytes. Validate `0 <= index < count <= 64`, fragment size, aggregate bytes and nonconflicting duplicate bytes. A duplicate fragment is a no-op; different bytes under one index are a conflict. Decode only after every fragment is present and whole-body hash/length match. Staging never publishes a subset of legs or fees.

Complete group validation checks:

1. Run/account/session/endpoint ownership, frozen child semantics, selected catalog/definition/allocation versions, positive native quantity and domain.
2. Exact target/leaf quantity identity including signed ratios, repeated/split leaf lots and legal native target quanta. Aggregate leaf positions for identity, preserve separate price rows for economics.
3. Correct private price bounds/precision and target-policy binding; actual quote/allocation economic identity using its specific policy. A displayed average, affine weight or FX inverse cannot substitute for the position ratio.
4. Settlement role/currency/wallet, exact-versus-posted/residual equation, selected grouping/rounding policy and cumulative state. Pure futures settlement rows remain forbidden under fees-only policy.
5. Cumulative original quantity continuity and policy-derived incremental fees, independently of economic quantities after busts.
6. Frozen engine progress and factor/scenario delta; no gateway-supplied parent identity or progress is trusted.
7. Exact accounting and all resulting deficits. A structurally valid authoritative fact that violates a parent risk/price expectation is posted and flagged; an incoherent or unlicensed economic representation is quarantined for authoritative reconciliation. Neither path clips the report.

### 7.3 Strategy summaries and allocated legs

`postings` are the only position-bearing representation. `settlements` are the only explicit execution cash-bearing representation. Incremental cumulative fees supply the fee debit once. `views` and the target quantity/quote are summary/allocation information, not extra positions, cash or fees.

Buying one BF `[+1,-2,+1]` posts that leaf vector and one target unit of strategy progress; it does not post an additional BF holding or four units of progress. A three-leg SA at average 71 can post source economics at 70/71/72 while showing 71/71/71 as a nonposting allocation view. A GD quote is the signed sum of group averages; preserve group structure when valuing its premiums. Mixed-tick split middle fills retain both prices and quantities; lack of an outright public print does not invalidate a complete private allocation.

Do not require private execution/public trade one-to-one matching to decide ledger identity. Public trades are for market/participation/reconciliation evidence; they never post client balances or fees. A public correction adjusts the separate canonical benchmark-volume ledger unless and until a private economic correction establishes client financial changes.

## 8. Progress, grants, and correction state machines

### 8.1 Frozen mandate mapping

Freeze one mapping at authorization and persist it with the accepted semantics:

| Mandate | Economic progress and constraints |
| --- | --- |
| `CLOSE_INSTRUMENT` | Reduction in the named held instrument in its admitted direction and native quantity basis. Reserve actual held close rights; no substitution, crossing through zero, or reuse of inventory promised elsewhere. |
| `EXECUTE_LISTED_STRATEGY` | Executed native lots of the named strategy times the declared progress mapping; preserve the signed definition vector. Zero net factor delta does not mean zero progress. |
| `TARGET_EXPOSURE` | Approved signed direction `d`, rational functional `g` with `g(d)=1`; exact substitutes deliver nonnegative progress `e` with exposure `e*d`. Frozen fund nominal mapping and scenario error are handled separately. |

Per-native-step progress must include quantity step exactly once. For LAB OIL_FUND, `h0=0.0003` CL-equivalent/share and step `0.001` share, so progress per native step is `0.0000003 = 3/10,000,000`. The illustrative `0.02` unit/share example in the master is a separate arithmetic profile, not this fund’s mapping.

Track historical progress from distinct original fills and effective confirmed progress from active lineage heads. A bust reduces confirmed progress but not historical activity or terminal native counters. Price-only correction leaves quantity/progress fixed. Full position and scenario vectors, not just progress, feed risk.

### 8.2 Parent conservation and missing execution groups

For ordinary reconciled receipts:

```text
C = effective confirmed economic progress
M = maximum additional progress that unresolved commitments can still confirm
G = unspent AVAILABLE/IN_PLANNING grant remainder
C + M + G <= admitted target A
residual = max(0, A-C)
excess_progress = max(0, C-A)             # expose a deficit, never hide it
```

`M` includes remaining venue-fillable quantity and any reported/possibly executed quantity whose complete economics have not posted. It excludes already confirmed progress and public-only source holds. Normal assertions require nonnegative values and exact basis equality. Valid external corrections/fills can break the inequality; commit the fact and a deficit/freeze instead of rejecting reality.

A native terminal report may arrive before its complete economic group. Persist the terminal observation and its historical quantity, but **do not release its unposted financial allowance or create grants from it**. `ChildProjectionV2.maximum_still_fillable` may correctly be zero for a definitively terminal venue order; an additional versioned `unposted_execution_quantity/progress` and `financial_complete` projection is required. Parent admission uses the sum of both uncertainty classes. Do not silently redefine terminal leaves or mislabel a missing economic receipt as a live venue order.

Example: order 10, groups posted for 2, terminal native history says 6 and leaves 0. Venue-fillable is 0; unposted historical allowance is 4, so additional financial progress allowance is 4. Only the definitive unfilled 4 is releasable; the missing filled 4 retains price/fee/cash/exposure capacity until its groups arrive. If the terminal history itself is untrusted because of a gap, retain the last conservative total allowance (up to the original unaccounted quantity), not the smaller reported number.

Keep `posted_original_historical <= native_historical <= original`, subject to explicit correction-extension rules; `economic_filled` is independently reconstructed from active heads. Bust does not turn `original-economic_filled` into new venue leaves. Receipt-ahead holds are removed atomically with the corresponding actual posting, not one core turn earlier.

### 8.3 Grant ownership

Use the existing grant states and fields. For one grant, `amount = consumed + returned + still_unspent`; consumed means authority allocated once to committed children, returned means never-authorized remainder, and neither can be counted again as unspent. A committed child’s later canceled remainder is a **released commitment**, not a second return of already consumed grant fields. Record that resolution separately with reservation/child/reason/cut. The scheduler derives new permissible demand from current `C`, `M`, and `G`; it does not subtract historical consumed grants forever or reactivate an old consumed grant.

Grant creation uses the master’s cumulative schedule target: `max(0, scheduled_cumulative-C-M-G)`. Quantize only the schedule release target; preserve rational fractional fill progress. Repeated timers or worker results cannot release the same capacity twice. Jobs carry grant/parent/config/account versions and dispatch generation. Superseded/no-feasible results reactivate or return unspent grant authority once with bounded retry. A qualifying market improvement must be able to wake an existing grant.

All costs, fees, committed parent exposure and inventory are cumulative across waves according to their named limit horizons. A new bin is not a fresh financial budget. Persistent DAY children stay in `M` and all risk rows across bins, deadlines, pauses and client disconnects.

### 8.4 Posting and correction states

| State/event | Atomic result |
| --- | --- |
| Original group incomplete | Stage fragments; retain original allowance; no financial posting. |
| Complete next original | Add immutable origin/active head and incremental fee; update positions, cash/residuals, progress, OMS receipt state and holds once. |
| Replacement-first or association-first | `PENDING_GROUP`; retain old active economics, stage counterpart, invalidate unsent work, revoke only uncommitted grants and require reconciliation/resume. |
| Complete valid bust | Reverse stored active position/settlement/residual rows once; retain historical fees/counters; active head becomes absent; update progress/deficits and pause/fence in the same transition. |
| Complete valid replacement | Reverse stored prior and apply replacement within one delta; no transient double positions or half-reversed cash; no new historical fill or fee. |
| Correction identity duplicate | Check stored digest before active-head requirement; no-op even if a newer correction has superseded that head. |
| Unknown prior, stale active head under a new correction ID, bad owner/hash or conflicting identity | Preserve current economics; quarantine/recover, retain commitments; no second reversal. |
| Complete correction, children/fences not reconciled | `RECONCILING`, resume required; terminal/cancel semantics remain monotone. |
| Fence ack plus validated private/public reconciliation and no deficit/pending counterpart | `RECONCILED`; a pause-requested active parent can become PAUSED. |
| Explicit eligible resume | Recheck deadline, positive residual, limits, data/profile/session/capture state; activate once. No automatic scheduling from the correction callback. |

Use existing `ECONOMIC_REVERSAL_PAUSE_V1`. Corrected terminal FILLED with positive residual becomes terminal FAILED_WITH_RESIDUAL, retaining cancellation and native history. Terminal and CANCEL_REQUESTED parents cannot reactivate through correction resume. A new instruction is needed for terminal residual demand. A fully executed price-only correction creates no replacement demand.

### 8.5 Partial busts and quantity/allocation corrections

Existing v2 supports bust of a complete original partial-fill group, and equal-quantity/vector replacement. E.g. originals 2 then 3 contracts allow busting the two-contract group independently. It does not currently license replacing part of one five-contract group with three contracts, nor arbitrary quantity changes despite wire reason enum names.

**Required extension:** add an explicit capability/schema policy `QUANTITY_REPLACEMENT_V1` alongside the existing correction policy, using the same lineage staging and reverse-plus-replace machinery. A partial bust names one active group and supplies the complete retained remainder economics as a replacement. Preserve original historical counters/cumulative fill stamps separately from the replacement’s effective quantity. Persist active economic target quantity and posting vector; effective progress changes by the mapping of the new quantity minus the old. Fees remain the original historical cumulative facts under retained-charge policy. Never manufacture retroactive original execution IDs or infer a proportional price allocation for a nonuniform group.

The extension must validate exact retained lots/prices/settlements, effective legal target quanta, target/owner mapping, and native historical/leaves invariance. Allocation-only changes must preserve target effective quantity and approved total exposure; economic values may change only under a licensed allocation policy. An authoritative quantity increase can expose overfill/insufficient cash and must produce a deficit. Missing or unrepresentable replacement economics freeze for reconciliation; do not guess cents or reopen venue quantity.

This requires versioned projection/recovery semantic changes and simulator fixtures before capability enablement. The initial futures binary refuses that unsupported correction shape into quarantine and preserves all old economics/holds; it does not pretend to have applied a valid smaller quantity. Completion of the extension is required before advertising arbitrary partial-bust/quantity-correction support. The implementation order does not block authoring or the initial supported bust path.

FIX’s primary specification similarly distinguishes execution cancellation/correction from order cancellation and references the current corrected execution in a correction chain. AtlasRoute uses its own pinned LAB identifiers and terminal-history rules, rather than claiming FIX compatibility. [FIX Trading Community, Application Layer: Trade, August 2019, execution-report section](https://www.fixtrading.org/wp-content/uploads/download-manager-files/FIX-Latest-Specification-Trade.pdf).

## 9. Account-wide pre-trade risk

### 9.1 Risk universe and independent fills

Evaluate current account state plus **every** remaining, receipt-unposted, and proposed child across energy, equity, rates, FX and the broker, regardless of parent or session. Include AUTHORIZED/QUEUED not-yet-sent orders: committed authority can still begin sending. UNKNOWN children retain the full maximum unaccounted envelope. Other-wallet cash is not available, but its economic exposure participates in common account factor rows.

For one fixed scenario and linear row `h`, let `p` be the current effective account vector and `r[i]` each independent child’s maximum remaining change. Its fill fraction can independently range from zero to its legal maximum:

```text
upper(h) = h*p + sum(max(0, h*r[i]))
lower(h) = h*p + sum(min(0, h*r[i]))
upper(h) <= positive_limit
lower(h) >= -negative_limit
```

This is the exact support bound for linear rows over independent proportional fill intervals. Check both signs and all factor/scenario rows. Native listed strategy leaves may be correlated within each atomic native fill under the selected profile. Separate child orders, including futures and fund, are never correlated merely because the planner submitted a balanced final wave. When cash or economics depend on price/allocation, use a validated interval/envelope for every allowed partial-price outcome, not a single predicted execution price.

If one child can execute alternative economic vectors not proportional to one `r`, use a finite validated set of child vertices and `max(0, max_vertex(h*r))` or a proved conservative enclosing polytope. FX rounding/price-dependent quantities need this treatment. Do not apply the simple formula to an unproved nonlinear mapping. Bound expansion/refusal is explicit and deterministic.

The worker may use these rows to find a candidate. The core recomputes or exactly revalidates them at authorization against its current complete account and obligations. A newer available market generation may be accepted after exact checks; an account revision match alone is not enough to authorize stale sources.

### 9.2 Required limits and horizons

| Limit | Required check before commitment and after facts |
| --- | --- |
| Quantity | Instrument min/max, domain, step/quantum; legal action bundles; child original quantity; parent wave envelope and account child/parent capacities. |
| Price | Marketable-limit IOC for selected futures/options, DAY for fund; legal native tick and guard; correct buy/sell snap; product bounds; actual private allocation-policy price bounds and full economic limit mapping. A strategy quote guard alone is not a bound on every leaf’s debit unless proven. |
| Fee | Exact policy plus conservative remaining fee maxima per child/currency, summed with retained charged fees; parent lifetime fee cap and applicable wallet/account cap. No wave reset or assumed refund. |
| Cash | Per-wallet/currency nonnegative spendable amount after actual cash, margin encumbrance where applicable, all remaining debit and fee bounds and rounding allowances. No unfilled sale/premium/FX credit. |
| Margin | LAB conservative constituent requirement including current holdings and all independent fill states, below wallet/account cap and available futures collateral cash; parent requirement too. Negative price does not reduce a nonnegative margin parameter. |
| Stress | Both signs of account and applicable instrument/parent rows in every selected scenario, in explicit output currencies. Options use conservative reviewed shock/stress rows, not an unmodeled delta shortcut. |
| Inventory | Absolute per-instrument native caps, close rights, broker covered-sale quantities; all independently fillable sellers. No expected buy creates available shares or close inventory. |
| Gross | Conservative frozen-reference absolute value and constituent contract counts where specified; no inter-instrument portfolio credit. Reference price magnitude is nonnegative even for negative-price fixtures. |
| Exposure | Full dated factor/currency vector, scenario rows, exact class restrictions and substitute versions; do not use progress as a surrogate. |
| Parent | `C+M+G`, schedule grant, cumulative tracking and transient envelopes, allowed instruments/mandate, lifetime debit/fees and peak/current margin/gross limits, price, participation and deadline. |
| Participation | Canonical observed eligible volume at a declared cut in native lots/share steps or explicit basket mapping. Include confirmed participation plus all remaining/proposed maximum participating quantities. Forecast volume grants nothing. |
| Operational | Current run/boot/fence, session credits/queues, data/capability/profile state, conflict locks, report/journal/storage headroom, readiness and one unresolved wave per parent. |

**Proposed limit interpretation:** fees and cash expenditure are lifetime budgets; inventory/margin/stress/exposure/gross are current-plus-potential usage caps, with historical peak usage retained for audit. Parent cash expenditure is cumulative actual cash debits including fees plus remaining maximum debits; credits/refunds do not replenish that budget. A price correction adds only any new incremental debit to lifetime expenditure, not a second copy of the replacement’s entire purchase. Amendments cannot lower a budget below consumed expenditure. This conservative choice requires API/schema documentation; do not silently reinterpret the legacy scalar `lifetime_expenditure` as raw futures notional.

Limits name wallet/currency, horizon, basis and scope. Existing single-currency `AccountLimits` maps explicitly to its legacy wallet interpretation. A new account-wide fee/gross cap across wallets/currencies requires declared aggregation/valuation rows; absent rows never imply currency equality. The USD 250,000 futures margin cap is not two independently spendable per-segment caps.

**Proposed parent margin/gross attribution:** use each parent’s active posted leaf contribution vector plus all of its remaining/unposted/proposed children, with the same conservative interval calculations as the account. Do not offset that vector against another parent’s activity. Initial account positions remain in account risk; named initial close inventory is separately bound for CLOSE_INSTRUMENT rights. This parent activity envelope can conservatively charge a close parent even when the account’s net requirement falls; expose this interpretation in capabilities and enforce the declared parent cap rather than silently granting closing credit. Track historical peak separately. A different parent attribution policy requires an explicit versioned choice and tests.

### 9.3 Conservative margin and gross under arbitrary partial fills

For each leaf `j`, in native steps, form independent position interval:

```text
lo[j] = p[j] + sum(min(0, r[i,j]))
hi[j] = p[j] + sum(max(0, r[i,j]))
U[j] = max(abs(lo[j]), abs(hi[j]))
margin_upper = sum(margin_per_step[j] * U[j])
gross_upper = sum(abs(reference[j] * multiplier[j] * step[j]) * U[j])
```

Use appropriately broadened per-child vertices where necessary. This sum-of-component-maxima may overestimate the maximum simultaneous portfolio requirement when a native atomic strategy links legs; it is safe and preserves no inter-instrument margin offsets. Check per-instrument caps using `U`. A tighter exact corner calculation is optional only with an independently tested proof and the same policy; it is not required for initial integration.

Do not sum “incremental margin improvements” calculated separately against the same `p`: multiple individually closing children can jointly cross zero and increase margin. The account envelope is recomputed from the entire commitment set. `held_margin` for actual positions and `margin_upper` are derived views; `additional_margin_hold = margin_upper-held_margin >= 0`. These quantities are not independent cash debits.

Reservations retain the native contribution vectors needed to reconstruct this envelope. Per-reservation scalar margin displays may show a conservative standalone bound, but the account aggregate is the computed envelope, not the sum of arbitrarily allocated marginal credits. Releasing one reservation recomputes the remaining envelope atomically. No module writes a separately cached “free margin” balance.

### 9.4 Cash, fees and inventory envelope

For each wallet/currency, compute maximum remaining cash debit `D`, unpaid fees `F`, and settlement rounding allowance `R`. For the futures collateral currency require:

```text
recorded_cash - D - F - R >= margin_upper
margin_upper <= configured_margin_cap
```

For currencies with no margin requirement, use zero on the right. Resource policies may separate collateral and spendable cash, but the initial policy uses the same actual futures wallet cash as the existing account. Do not subtract actual held margin a second time after using `margin_upper`. Retained fees are already in recorded cash; reserve only unpaid incremental fees.

Broker buy `D` uses remaining shares at the accepted limit. Incremental cumulative settlement rounding can deviate by up to one cent from the remaining exact total, so retain the existing cent allowance while unresolved. Broker sell `D` includes no expected credit and still holds unpaid fee cash plus allowance. A partially filled child uses historical fee quantity and its recorded cumulative settlement carry. A limit amendment is a new child after terminal confirmation; it cannot lower an old order’s hold.

For covered sales in instrument `j`, `sum(all remaining covered-sale steps plus unposted sale allowance) <= recorded held steps`, with actual posted inventory and holds updated together. Pending buys cannot supply those shares. For CLOSE_INSTRUMENT, reserve exclusive named close rights and include any other same-direction reduction that could consume those holdings; while close rights exist, authorization must prevent an independently fillable sequence from crossing zero before satisfying them. A general exposure sell cannot consume inventory already committed to a close parent. Starting shorts use the symmetric rule. Corrections can expose uncovered claims; post the fact, retain claims and freeze rather than fabricate inventory.

For premiums and FX, prove debit bounds from all admitted leaf/price/rounding outcomes. A cheap displayed strategy quote is insufficient if allocation anchors permit an unbounded debit. Refuse `POSTING_BOUND_UNAVAILABLE` until finite economic bounds are available. Fees with unknown currency/rate are likewise unreservable.

### 9.5 Deficits and freeze scope

Persist each breach as `{scope, row_id, scenario, unit, observed/worst value, limit, excess, originating transition, current revision}`. Corrections may legitimately create negative broker inventory/cash, excess parent progress, or risk above the cap. These remain visible facts, never clamped zeros.

Account-wide financial integrity/policy failure, an unbounded unknown obligation, incomplete account recovery, or any actual account deficit fences all new account authorization. A bounded session disconnect/gap can isolate its affected segment/parents/conflict component while independent components continue **only** if the complete account envelope still includes its full possible obligations and no account-level fence exists. Do not accidentally apply independent per-segment risk budgets. Existing correction pending/recovery fences are conservatively account-wide during integration; narrowing them needs a documented proof of isolation.

Cancels/status/replay/receipt processing remain available in every freeze. **Proposed default:** do not automatically authorize a new “risk reducing” trade during a discovered deficit. A trade can reduce one row while worsening cash or another independent corner. Resolve/cancel/reconcile, then use an explicitly admitted instruction under a reviewed exception policy if needed; no blanket bypass is part of this module.

## 10. Reservation lifecycle and conservation

Financial and liquidity holds have separate release evidence. A reservation can be financially resolved while its public source hold remains. Neither a single enum nor a canceled order flag is sufficient to represent both.

### 10.1 State transitions

| Event | Financial/quantity commitment | Primitive/conflict hold | Grant/dispatch result |
| --- | --- | --- | --- |
| Proposal evaluated | None; scratch only. | None. | Grant remains owned by its job. |
| Atomic authorization | Full conservative maximum across all children. | Full selected known-origin vector or exclusive opaque mode; conflict locks acquired. | Grant selected portion consumed; mappings/children/outbox committed; token issued. |
| Queued, frame not started | Full hold. | Full hold. | Remains authorizable unless fenced; queue delay is not a release. |
| Rejected before first byte / proven zero-byte final outcome | Release only the child proven never started and never otherwise accepted; mark unsent terminal coherently. | Release corresponding never-used origin allowance if no possible matching effect. | Invalidate authorization; record released commitment once. |
| Partial write or failed-unknown send | Full remaining unaccounted maximum retained. | Full conflicting origin allowance retained. | UNKNOWN; finish frame or close; status/replay and cancel escalation. |
| Ack/working | Retain accepted remaining bounds. | Retain; no source identity is inferred from ack. | Lifecycle/certainty changes only. |
| Complete partial fill | Actual positions/cash/fee/progress replace the corresponding allowance; retain remaining and unposted envelopes. | Filled portion becomes consumed-public-pending; retain remaining selected hold. For opaque actual origin, keep/rebase component conservatively. | No extra grant; parent `C` increases as `M` falls within one transition. |
| Cancel requested/pending/rejected | No financial release. | No release. | Controls progress; original order can still fill. |
| Timeout/deadline/heartbeat loss/holdings stale | No release; preserve maximum quantity, fees, cash, inventory and scenarios. | No release. | Fence affected new work; visible blocked state and bounded escalation. |
| Definitive private reject/cancel/IOC expiry/DAY expiry with complete history | Release only proven unfilled remaining capacity; actual financial postings stay; unresolved receipt gaps stay held. | Release proven unused portion only where source semantics allow; consumed portion waits for public coverage. Opaque mode remains locked until rebase. | No venue leaves resurrected; unmet target can be scheduled later after wave reconciliation. |
| Public fence received | No financial release from the fence itself. | Record requirements only. | Wake coverage checks. |
| All relevant public mutations covered and component revalidated/rebased | Financial state unchanged. | Retire covered consumed holds and conflict lock; new baseline becomes usable. | Wave can become RECONCILED; next wave eligible. |
| Bust/correction | Stored reverse/replace financial delta; retain every independently live/UNKNOWN reservation. | Do not restore historical displayed liquidity or release old holds because economics reversed. | Pause/reconcile/resume policy in §8. |

An unsent release requires evidence from the I/O owner’s current connection/attempt/fence cursor and a committed authorization revocation. A local queue-full response is not proof that an older attempt never started. Repeated release evidence is idempotent. After first-byte uncertainty, `ZERO_BYTES_SENT` for a different retry cannot erase the original possibly-sent attempt. Do not retry `NewOrder` with a fresh child ID to resolve transport uncertainty.

### 10.2 Conservation obligations

For each child, retain separate counters for original authorization, original historical posted quantity, effective economic quantity, definitively never-filled/canceled quantity, venue-fillable bound, and unposted/unknown allowance. In the ordinary uncorrected complete-history case:

```text
original = posted_historical + definitively_unfilled + venue_remaining
effective_economic = posted_historical
unposted_allowance = 0
```

With receipts ahead of groups, move the missing historical quantity into unposted allowance without reducing total risk commitment. With busts, effective quantity changes independently; historical and definitive venue termination remain fixed. Use exact native-domain accounting before mapping to progress.

At every committed root:

* Every dispatchable child references exactly one active reservation and frozen parent/grant mapping; every live/UNKNOWN/unposted child contributes to the account envelope.
* Cash/fee/inventory holds are the checked sum of active child requirements by their proper keys; margin/gross/scenario bounds reconstruct from that same set (§9), with no orphan “free capacity” cache.
* An original fill consumes its allowance once, a duplicate consumes nothing, and a correction changes actual economics without pretending to consume a new authorization.
* Source quantity is partitioned into never-used/live, consumed-uncovered, and covered/retired quantities according to known-origin policy. Retiring a hold is not a credit to public book quantity.
* Committed grant authority does not count simultaneously as unspent grant and child progress allowance.
* Expired tokens/outbox entries cannot begin a frame after reservation release. The release transaction and dispatch-generation change share the cut.
* Financially resolved/public-pending waves retain bounded records and conflict locks. Completed private execution alone is not the next-wave gate.

### 10.3 Bounded escalation and persistent commitments

Use manifest-configured report timeout/retry/cancel/status intervals and bounded retry counts. Preserve existing session LAB defaults: one-second heartbeat, uncertainty after three missed intervals; no shorter local timer fabricates terminal state. A parent with a delayed DAY child is `BLOCKED_UNKNOWN_CHILD` or `WAITING_FOR_RECONCILIATION`, with reason, since-time, last control request and retry state.

After bounded escalation exhaustion, remain visibly blocked/frozen, retain all commitments, and require explicit session/account recovery or run termination. “Retry exhausted” is a stop reason, not an order outcome. Closing the API connection, the schedule horizon ending, or a stale fund publication never cancels a broker order. DAY expiry requires the broker’s explicit terminal evidence and complete financial history.

## 11. Primitive liquidity, opaque conflicts, and public depletion

### 11.1 Keys, capacities and conflict components

Use existing `PrimitiveResourceKey = {instrument, known_source_domain, side, price, lineage_epoch}` and `ResourceVersion` with view/cut/quantity. Rank, a new BookView version, or an equal-price delete/reinsert is not replenishment identity. A candidate’s consumption is native source steps per legal bundle. Normalize repeated keys by addition; algebraic exposure cancellation cannot cancel consumption. Split prices remain distinct keys.

For selected bundles `x[a]`, check all primitive resources at the current available generation:

```text
sum(consumption[a,r] * x[a]) + uncovered_existing_hold[r] <= public_available[r]
delivered_target_steps[a] = target_quantum[a] * x[a]
```

Treat unavailable/deeper unobserved quantity as unknown, not zero or usable capacity. Before accepting a newer generation, validate source policy/side/lineage, current availability and remaining capacity again. A decrease below a retained hold blocks reuse; it does not erase that hold. Partial public depletion can cause temporary double conservatism while a full hold remains, which is acceptable until coverage resolves it.

Serialize one unresolved wave per parent and per **shared primitive/opaque conflict component**, not merely per economic factor. A wave spanning components locks all of them atomically in stable component-ID order. Correlated ES and CL risk does not by itself imply shared market liquidity. Conversely, two paths sharing one A-B level conflict even if their final exposures differ.

An opaque disseminated-implied candidate is an exclusive alternative mode to a known-origin portfolio in its conflict component, never additive capacity. No hidden-origin inference from simulator validation truth is allowed. If catalog/recipe changes merge components with active waves, fence new use of the merged scope until all old locks reconcile; do not grant a second unresolved wave under a new component ID. Catalog additions must preserve this lock lineage.

### 11.2 Actual native source uncertainty

AtlasRoute submits the native target order, not its predicted source legs. The matcher can choose another legal source/price allocation. The planner’s primitive vector therefore limits predicted capacity but is not evidence of actual depletion. The default policy treats native implied/opaque matching origin as unknown unless a declared public contract proves the actual known-origin consumption.

For an unknown-origin fill, retain the component lock and invalidate affected candidate usability. After coverage, rebuild/rebase the whole component’s direct/disseminated/local candidate baseline from authoritative public state. Never subtract only the predicted primitive path and call the remainder safe. Rebase may use current complete public generations if they provably cover every required mutation; otherwise request a causally later snapshot covering the full component/owner scope. Do not mutate BookStore’s public prices/quantities to reflect a private prediction.

### 11.3 Coverage proof and recovery

Store the LAB `PublicationFence` child/terminal-report association and watermark vector. Only actual installed **incremental owner** complete-event cuts can satisfy a public mutation requirement. Require same run/owner/epoch and `contracts::covers` semantics, including packet and message ordinal plus coherent event-end identity. Two events in one packet are different cuts. A heartbeat, highest received packet, definition/snapshot-stream receipt cursor, `SnapshotComplete` arrival, or inferred public trade match cannot satisfy a required incremental mutation cut.

For a wave, union every child’s required watermarks and any covered-effect associations. Private history must be complete through each terminal report before the vector is final. Keep the conflict lock until **all** required channels cover it and component state is VALID/LIVE/available with valid instrument permissions. Missing watermark or absent channel is missing evidence, not an empty satisfied vector. Proven zero-effect terminal orders can be released without a trade fence only through an explicit complete-history no-match proof.

A recovery snapshot releases holds only when its installed coherent state is demonstrably after the relevant committed matches/publication obligations. It must carry the exact owner scope, request/attempt identity, cut, policy/version/hash and causal coverage relation, then replay buffered successors through the required fixed target. Snapshot receipt time or a numerically larger epoch is insufficient. Across a channel reset, require explicit old-effect coverage mapping or a causally requested post-wave snapshot and reconciliation barrier; `covers` must never numerically order epochs.

A new recovery lineage invalidates old candidates, but does not automatically forgive old liquidity debt. Retain a component-level bridge to old-lineage holds until the coverage proof retires them and one new baseline installs. On successful coverage, remove the overlay hold once and use the authoritative public quantity already installed; do not add the filled/busted quantity back to it.

The current receiver’s `OwnerRuntime`, `ReceiverReducer`, `BookStore.available()` and installed recovery result supply the observation/installation seam. The ledger/risk module consumes immutable generation and recovery evidence. It does not implement another book or recovery reducer. A failed recovery/availability fence keeps holds intact even if a diagnostic `current()` pointer remains.

### 11.4 Current external recovery/version gate

At inspected HEAD, [ownership.md](../contracts/ownership.md#market-data-receiver-boundary-spec-10) records proposed `atlas-contracts/3.0.0` / `atlas-native-market-snapshot/2` recovery bindings and review requirements. Committed source still binds recovery mode V1; full-channel ALRC installation remains blocked as `RECOVERY_LEGACY_MODE_V1`, and the receiver runner reports `engine_trading_ready=false`. Do not claim this specification clears that gate.

Required integration is a producer/receiver-agreed exact snapshot aggregate and wave coverage evidence. Until enabled, applicable native recovery cannot release holds or resume admission. Complete normal public fence/cut coverage and isolated LAB fixtures can exercise the module independently; they do not qualify missing recovery support. Record actual selected wire/package/payload identities separately and obtain required owner review at integration (§15).

## 12. Fractional proxy uncertainty and cumulative parent safety

Use the frozen `SubstitutionProfile`, at most two protected maturity factors, reviewed finite scenarios, `h0>0`, and broker quantity step. No caller-supplied coefficient silently overrides the catalog. For an admitted target direction `d`, cumulative completed factor changes `v[f,w]`, cumulative nominal progress `e`, and proposed proxy shares `y`:

```text
0 <= y
e_new = e + h0*y <= authorized_progress
abs(v[f,w] + H[f,w]*y - e_new*d[f]) <= cumulative_tolerance[f]
```

Use direction-adjusted signed changes consistently for sells as well as buys. Current `e`/`v` include all active economic fills across prior waves and both wallets; corrections rebuild them from the same execution lineage. Never reset tolerance per slice, compute error against the final target before completion, or replace scenario exposure by the nominal coefficient alone.

At fixed futures allocation and broker price/depth mode, intersect every scenario/factor inequality with cash, covered inventory, quantity/depth, participation, min-notional and parent limits. A zero coefficient makes a row either always true or infeasible. Dividing by a negative coefficient reverses the inequality. Snap the final positive interval inward to the 0.001-share grid. Evaluate zero separately; zero does not pay the minimum fee or meet a minimum-positive order domain. Largest feasible `y` maximizes nominal progress for that fixed mode; compare completed feasible alternatives by comparable friction.

Completed-wave cumulative feasibility is insufficient for asynchronous children. For every factor/scenario, use augmented parent error `z = v - e*d` as the current row and child changes `delta_v - delta_e*d`, then apply both-sign support bounds from §9 against the named **transient tolerance**. Do this over all remaining/proposed children, including persistent broker DAY and receipt-unposted fills. Native futures and broker fills can arrive in either order, at unequal fractions; check those corners. If the profile’s transient envelope cannot contain an independently filling hedge, refuse that wave or size it smaller; do not promise synchronized fills.

Stale/inconsistent holdings pause new proxy use; retain already working proxy obligations with their frozen coefficients/scenarios and require reconciliation for any unsupported material change. A run/catalog barrier is required for a new holdings scenario set. The broker continues managing existing orders while the planner is paused. Price improvement cannot by itself fix scenario basis uncertainty. Completion reports exact nominal residual, per-scenario factor error, cash/fees and any remaining commitments.

## 13. Resource bounds, refusal reasons, and overload

### 13.1 Default bounded envelope

Reuse master/config bounds. Additional limits below are **proposed implementation defaults**, not claims that existing headers enforce them. The validated manifest exposes actual values and precomputes memory/retention feasibility before admitting a run.

| Resource | Bound and required behavior |
| --- | --- |
| Instruments/parents/active children | Existing 128 / 64 / 256. Private-resolved/public-pending waves still consume unresolved-wave resources. Retained terminal identities have a separate history budget. |
| Choices/wave | Existing 12 native choices plus one proxy, 256 nominal atoms, 10,000 search nodes. A legal indivisible bundle exceeding the wave envelope is refused unless a larger validated envelope is selected. |
| Unresolved waves | At most 64, further limited by child capacity and one per parent/conflict component. A wave can contain multiple independently sent children. |
| Source rows | Existing 64 normalized primitive rows per candidate. Proposed max 64 rows per concrete child; split/reject a merged child exceeding it. Max 16,384 active/live/consumed hold rows for 256 children. Rows change phase rather than being duplicated on every partial fill. |
| Strategy/posting rows | Existing catalog strategy legs up to 26; existing wire group caps 128 postings, 128 nonposting views, 64 settlements, 8 cumulative fee entries. Preserve repeated split rows within these limits or use a reviewed new carrier. |
| Currencies/wallets | Initial USD only; proposed extension at most 8 distinct currencies across the account and two wallet scopes, at most 16 balance keys. Selected policies must fit currency/fee/settlement carrier limits. |
| Risk rows/scenarios | Proposed 256 named scalar rows total before sign expansion, at most 8 finite scenarios; at most two protected proxy factors. Master fund uses three explicit scenarios. Pre-expand and validate all required row/scenario combinations; no truncation. |
| Accounting identity/history | Existing correction default 65,536 records and 32 MiB conservative retained-byte budget per configured accounting partition. A single root coordinates aggregate bounds; splitting wallets cannot double-admit one shared parent or spend aggregate pool twice. No active-run eviction. |
| Fragment/group staging | Existing maximum 64 fragments, each <=60,000 bytes; configured aggregate byte budget also applies. Proposed 1 MiB per complete staged financial/recovery aggregate unless the selected existing schema imposes a tighter bound. Check advertised sizes before allocation. |
| Transport/replay | Existing frame <=65,536 bytes; gateway queue 4,096; retained reports 65,536 per session; replay batches <=1,024. Account history retention is different from session report retention. |
| Queues/pools | Reuse shared lane/pool configuration: ordinary private input 4,096 descriptors, safety/control 256, jobs/results 64, trace 16,384 where selected. Actual pool bytes and reserved report/recovery/fault headroom are validated independently of descriptor counts. |
| Checkpoint/projection | Bounded serialized chunks, total bytes, identity counts and reader leases. An immutable snapshot cannot pin unlimited obsolete roots. API subscriber overflow disconnects/resnapshots without mutating financial state. |

Bound computation includes byte sizes, checked count products, temporary old/new heads, pending associations, dedup hashes and worst required publication payloads. Do not confuse the correction owner’s conservative retained-byte formula with just encoded payload size or resident memory. Copying the whole history per fill is acceptable only as an initial bounded correctness strategy; measure it and move to bounded staged sparse changes/COW pages if needed without weakening atomicity.

### 13.2 Future receipt capacity is a reservation resource

Before authorizing a child, reserve enough retained identity/byte capacity for its maximum permitted future original groups. Without a stronger enforced producer contract, worst-case groups equal remaining native steps divided by the minimum legal fill quantum, rounded upward. A 0.001-share broker fill can produce one execution per step over its DAY lifetime; displayed depth at one instant does not bound that lifetime count. Include fragment/settlement/fee rows and a configured finite correction/recovery allowance.

The producer and consumer must agree on maximum corrections/record growth or the run must stop new admissions sufficiently early to preserve emergency history capacity. Proposed default correction headroom is eight associations per admitted original lineage; this is a LAB workload limit, not permission to ignore a ninth actual correction. An over-limit actual event causes explicit capacity freeze/recovery/incomplete-run handling with retained raw evidence. No implementation can promise bounded storage and unlimited correction history simultaneously.

New admission reserves conservative future-receipt slots; actual groups convert reserved slots to retained history. Terminal complete-history reconciliation returns unused slots once. Historical identity retention is not released with financial margin. Large fractional orders may be refused or divided into later reconciled waves to fit this budget; do not advertise share precision while silently omitting possible fill records. A larger envelope needs validated memory and producer/replay support.

### 13.3 Stable refusal and fault vocabulary

Return structured `{code, field/path, scope, resource/row, unit, requested_or_worst, available_or_limit, retryability, core_cut, revision}`. Expected values are exact decimal/rational strings. Use existing codes when applicable; register new detailed reasons in the error/schema registry and map them to the existing wire `risk_refused`/`capacity_exceeded` envelope as necessary. Do not renumber released enums silently.

| Class | Required specific reasons |
| --- | --- |
| Units/policy | `UNIT_MISMATCH`, `OVERFLOW`, `INVALID_QUANTITY`, `INVALID_PRICE`, `UNSUPPORTED_FINANCIAL_POLICY`, `SETTLEMENT_POLICY_MISMATCH`, `FEE_POLICY_MISMATCH`, `ALLOCATION_POLICY_BINDING`, `POSTING_BOUND_UNAVAILABLE` |
| Financial | `INSUFFICIENT_WALLET_CASH`, `FEE_LIMIT`, `MARGIN_LIMIT`, `STRESS_LIMIT`, `GROSS_LIMIT`, `INVENTORY_LIMIT`, `UNCOVERED_SELL`, `CLOSE_INVENTORY_COMMITTED`, `PARENT_PROGRESS_LIMIT`, `PARENT_EXPENDITURE_LIMIT`, `TRACKING_TOLERANCE`, `TRANSIENT_TOLERANCE`, `PARTICIPATION_LIMIT` |
| Operational | `STALE_PLAN`, `PARENT_VERSION_MISMATCH`, `GRANT_UNAVAILABLE`, `DISPATCH_FENCED`, `DEADLINE_REACHED`, `SESSION_NOT_READY`, `PROFILE_STALE`, `BOOK_UNAVAILABLE`, `SOURCE_CAPACITY`, `CONFLICT_COMPONENT_BUSY`, `PUBLIC_DEPLETION_PENDING`, `RECONCILIATION_REQUIRED` |
| History/integrity | Existing `EXECUTION_IDENTITY_CONFLICT`, `CORRECTION_IDENTITY_CONFLICT`, `CORRECTION_STALE_HEAD`, `EXECUTION_HISTORY_GAP`, `RECOVERY_HISTORY_MISSING`, `ACCOUNTING_RETENTION_EXHAUSTED`; new bounded outbox/receipt/pool and financial-incomplete reasons as needed. |

Refusal of a plan is different from budget-limited search finding none, definitive infeasibility in a stated candidate universe, or unavailable data/history. Preserve `SearchStatus` and coverage. The API uses existing 422/409/412/503 and problem-details semantics according to the operation; a financial refusal is never an invented successful terminal child. List all applicable limits at admission, and deterministic limiting rows on refusal.

## 14. Component boundaries, including Miguel’s proposed work

### 14.1 Ticker plant and planner

Ticker plant supplies immutable `MarketGeneration`/`BookViewRef`, current `available()` state, source quantities and lineage, capability/permission changes, canonical eligible public trades, complete-event cuts and verified installed-recovery evidence. A small adapter converts those inputs into the existing candidate/resource contracts and §11 coverage evidence. Ticker plant owns market book truth; core financial/source-overlay holds never rewrite it. A source invalidation fences dependent authorizations through the core before new sends.

Planner receives existing `PlanningJob` with owned immutable account/risk/commitment snapshots, policies, references, grant, candidate/resource cuts, frozen proxy scenarios and dispatch metadata. Include wallet/currency vectors and all existing independent-child risk rows. Its result is a proposal with chosen bundles/native quantities, proxy mode, predicted progress/friction, coverage/work counts and an exact feasibility witness sufficient for revalidation. It cannot debit funds, hold inventory, return a grant by itself, or send. Core uses actual reports, not predicted origins/cost, for the ledger.

### 14.2 OMS and gateway

OMS and ledger share canonical child/parent/progress records through `PreparedTransition`. OMS owns lifecycle/cancellation/certainty semantics; accounting owns derivation of economic quantities/positions/fees/cash and frozen progress mapping; risk owns the derived commitment envelope. These are responsibilities within one core-owned state, not independently mutable services.

Gateway adapter owns framing, session/report ordering, replay/status/recovery requests, decoding and I/O send facts. It carries immutable group bytes and publication fences to the core with original identity/cursors. It never manufactures parent progress or estimates cash from `CumQty*AvgPx`. An order-state fee summary is a cross-check; only complete original economic groups charge increments. Missing summary/group agreement triggers reconciliation, not a second fee.

Account snapshots use `AccountSnapshotRequest`, chunked recovery, exact cut and complete lineage. Across futures endpoints, they refer to the same run-wide futures account, not four balances to add. Snapshot requests/readiness must provide the cross-session cut guarantee described in §16. One broker account snapshot is independent but joined at one engine core installation.

### 14.3 API

Use existing `CoreCommand` application, idempotency and immutable projections. Only core admits/amends/resumes a parent. API timeouts do not revoke it. Matching idempotency keys return the stored committed outcome before current risk/ETag checks; different semantics conflict. Fill reports do not alter the configuration ETag.

Snapshot/status/events expose by wallet/currency: recorded cash, held cash/fees, margin requirement/envelope, available capacity, exact/native positions, cumulative fees, rounding residuals, policy IDs, account/parent revision and core cut. Expose historical/economic progress, unposted financial allowance, venue-fillable/UNKNOWN state, remaining grants, deficits, reservation state, public-depletion pending scope and resume requirement. Do not publish a scalar `cash` that adds futures and broker or converts currencies without labeling a derived valuation.

Read projections and SSE are derived from one cut and cursor. API reads cannot observe a fill’s position change before its progress/hold consumption. Slow subscribers resnapshot; they never become financial state owners. Amend only PAUSED with terminal children and reconciled public holds, preserving original immutable identity/mapping rules and lifetime consumed budgets.

### 14.4 Nonduplicating boundary with Miguel’s proposed multi-currency work

Ownership is unconfirmed. This specification requires behavior; it neither asserts Miguel has implemented it nor assigns his work. The seam to discuss/review is:

| This ledger/risk module owns | A prospective reusable multi-currency contribution may supply |
| --- | --- |
| Core-owned `(wallet,currency)` balance/hold tables; transaction commit; execution/fee identity; posting and correction lineage; parent progress; authoritative reservation/admission and reconciliation. | Exact currency metadata/precision validation, typed currency-vector helpers, explicit conversion quote/direction policy, per-currency rounding/bound utilities, immutable FX funding/stress input contracts and serialization. |
| Applying complete base/quote/fee deltas once and deriving spendable currency and scenario risk. | Pure `prepare_currency_postings`/`bound_currency_debits` functionality producing existing `SettlementPosting`-based owned deltas, with no retained mutable balance. |
| Unified snapshots/checkpoints and the only API balance projection. | Versioned additions to shared currency/snapshot schemas and independent reference vectors, coordinated with their existing owners. |

Do not build a second wallet service, balance cache with write authority, FX-only ledger, reservation authority, or competing correction/progress reducer. If Miguel’s eventual work already covers a pure helper here, consume it behind this seam and remove the duplicate proposed helper. If it proposes mutable ownership, reconcile the ownership before integration; the master’s core ownership remains the default. Initial USD futures integration uses a one-currency implementation of this exact seam and does not depend on that work existing. Multi-currency behavior remains required for enabling the FX extension.

## 15. Proposed decisions and external integration/version requirements

### 15.1 Decisions requiring recorded review, not authoring prerequisites

| Proposed choice | Justification | Review implications |
| --- | --- | --- |
| Root transaction integrating existing correction owner | Prevents partial money/OMS/progress commits and duplicate parent authorities. | Core/OMS and execution owners review storage/staging and facade compatibility; API/data review cut semantics. |
| Parent lifetime cash budget counts debits without refund replenishment; margin/gross are usage caps | Avoids budget reuse through reversals while retaining usable risk capacity semantics. | API/execution owners document horizon/fields; fixtures must distinguish notional from cash. |
| FIFO analytical lot matching | Deterministic corrected cost views without changing cash or position authority. | Accounting/report owner reviews labels and seeded cost completeness. It is not tax accounting. |
| Upfront LAB option premiums | Satisfies master premium requirements with explicit finite economics. | Simulator/catalog/execution owners approve new policy and reject futures principal; retain separate option style metadata. |
| Prefunded FX debit currencies; no implicit conversion/credit | Safe per-currency admission, independent of external credit networks. | Shared economics/simulator owners review signs, inversion and seeding; coordinate Miguel seam without assuming ownership. |
| Conservative interval margin/gross, exact linear support rows | Bounds every independent fill state without portfolio offsets. | Execution/reference review; quantify conservatism, never weaken to net-wave checking for throughput. |
| Quantity-replacement capability | Handles within-group partial busts without rewriting historical fill counters. | Shared contract/simulator/core review semantics, schemas, recovery and independent bytes; initial capability remains off. |
| Additional memory/row/currency/correction budgets | Makes every staging/retention path bounded. | Core/transport/data review aggregate sizing, overload and future receipt budget; values may change only through validated manifest selection. |

These choices are explicit implementation defaults for review. No approval is recorded here. Existing fee-retention, futures-cash and correction-pause policies are preserved baseline behavior; stale “approval required” language in an earlier proposal is not evidence that this author obtained approval.

### 15.2 External dependency ledger

Before enabling an affected runtime capability, record separately:

1. **Shared contracts:** actual package/schema payload identities for wallet/currency reservation vectors, financial-completeness/unposted fields, root checkpoint, posting policies and quantity replacements. Existing `atlas-contracts/2.0.0` material catalog is distinct from receiver-proposed `3.0.0`, LAB wire version 1, catalog epoch, run/config identity, native recovery aggregate identity, and ATJR version. Reconcile the next version with the owner; do not invent an accepted version here.
2. **Simulator:** actual supported original/correction group shapes; option/FX posting policy; cumulative broker settlement/correction semantics; account-wide snapshot/cross-session cut; complete no-fill proof; fence scope/watermark and causally later snapshot guarantee; future-report/correction capacity contract.
3. **Receiver/ticker:** enabled normal coverage semantics, V2 aggregate review/binding and installed recovery evidence. A book snapshot cannot stand in for an account execution snapshot, or vice versa.
4. **Core/OMS/dispatch:** transaction staging, outbox capacity, mappings, grants, native report ordering, receipt-ahead holds and fence acknowledgements. A new unrelated account revision must not invalidate an in-flight frame ambiguously.
5. **API/data:** versioned coherent projections/events, exact unit strings, raw/private input journal envelopes, checkpoint/export schemas and derived analytics updates.
6. **Release evidence:** actual source revision/dirty status, exact final artifact lengths/hashes, generated schema/codec vectors, owner acknowledgements and measured tests. Generate hashes only from final bytes. Existing evidence logs are historical inputs, not passing results for this future implementation.

No synthetic hash, empty hash, fabricated fee schedule, assumed owner acceptance, or “tested” capability inferred from schema presence is admissible. Unchanged legacy artifacts/reducers retain their pinned meanings. Material financial semantics never silently relabel old journals as replayable under the new reducer.

## 16. Snapshots, reconciliation, freeze/resume, and replay

### 16.1 Coherent engine checkpoint

A checkpoint is an immutable core cut containing run/boot/config/catalog/policy identities, financial revision, current root sequence/API cursor, initial balances/holdings, all effective/historical execution content and hashes, original/current heads, charged fees and cumulative fee/consideration state, residual rows, correction digests/counterparts/fragments, frozen mappings, parents/grants/jobs/waves, live/unposted/UNKNOWN reservations, source holds/conflict locks, public cuts/fences/lineage bridges, private session cursors, outbox/send attempts, fence state and deficits/readiness.

Do not reconstruct cash from average price/notional, progress from gateway parent IDs, or UNKNOWN remaining quantity from economic fill totals. Verify the same accounting equations and capacities on restore before one installation. Restoring a checkpoint advances the authorization generation/boot barrier and cannot revive old dispatch tokens. It is evidence for reconciliation/replay, not permission for crash resubmission.

### 16.2 External account cut and join

Futures gateways share account state but have independently sequenced reports. A snapshot’s single requesting-session `RecoveryCut` is insufficient on its own to prove all sessions are covered. Require a snapshot transaction token carrying common MarketLab account revision and an inclusion vector of per-session command/report cuts for every account endpoint, plus accepted orders, full original/current execution lineage, corrections, balances and fee totals. Alternatively fence all account dispatch, request replay/status across every session, then obtain a documented stable account cut whose relation to those streams is provable. This is an external producer contract requirement, not a fabricated extension to current wire v1.

Broker snapshot has its own account revision/order cut. Obtain both under one reconciliation attempt and retain any later incoming reports in bounded successor queues. The engine installs one candidate containing both wallet cuts and a verified union of any successors. It need not pretend the separate processes executed both snapshots at one atomic market instant; it must prove no effect is omitted or applied twice and that all later inputs are ordered relative to the chosen cuts.

Join native child facts to retained engine child/parent mappings and semantic hashes. Validate every original/current economic body, lineage chain/head, correction digest, fee counter and native/economic quantity. Rebuild positions/cash/fees/residuals/progress from initial state and retained heads, compare exact external balances/positions, then rebuild reservations from remaining accepted/possibly-sent children. A retained source hold is reconciled separately with public evidence; account equality does not release it.

Missing history, unknown accepted child, unexplained cash/position difference, missing engine mapping, policy mismatch or replay retention loss leaves admission frozen. Do not overwrite only the balance row to “make it agree.” An unknown external child represents real unaccounted exposure: reserve a conservative envelope if a supported recovery contract permits it, otherwise freeze globally until its semantics/economics are established. A supported explicit account adjustment must carry stable identity, reason, exact deltas and audit evidence; arbitrary administrative balance edits are outside normal execution APIs.

### 16.3 Freeze and resume protocol

1. Latch affected admission/send fence; invalidate unsent proposals; revoke uncommitted grants once. Keep live/UNKNOWN/unposted financial and source holds.
2. Obtain I/O `FenceAck` with exact attempt/connection byte cursors. Finish or close partial frames and classify every possibly started child. Do not call a stop committed before this acknowledgement.
3. Replay/status/account reconcile private state with exact cuts. Process valid late fills/corrections throughout; stage their complete effects normally.
4. Satisfy public fence/snapshot coverage and rebase affected components. Validate current funds/inventory/fees/margin/scenarios/parent conservation and storage capacity. Required feed/capability/capture gates must also pass.
5. Clear only satisfied freeze causes. Persist reconciliation result and current revision; pending unrelated freeze reasons stay set. Correction-affected parents remain explicitly resume-required.
6. Explicit resume of a PAUSED parent checks residual, deadline/window, allowed policy/profile, current risk/participation, no unresolved wave/hold, and the reconciled fence generation. Recompute bounded schedule catch-up. Terminal or cancel-requested demand stays terminal/monotone.

A plain session reconnect/heartbeat is not resume. Time elapsed is never evidence that an order could no longer fill. New run epochs require cancellation/reset acknowledgement and reconciliation or explicit preserved failed-run state, with a hard identity fence.

### 16.4 Deterministic replay

Journal the total core input order, raw/canonical complete financial frames, fragment/correction arrivals, chosen A/B copies and complete market commits, transport outcomes and fence acks, timers, grants, worker result bytes/hash/work/coverage, commands/idempotency outcomes, policy/catalog/config identities, snapshot chunks/cuts and reconciliation decisions. Nondeterministic wall-clock reads, unordered iteration ties or hidden simulator truth cannot enter the reducer.

Replay uses the same staging/reducers with all network effects disabled. Compare canonical state and ordered delta digests at every financial transition and selected full checkpoints. Use original origin sequence/posting ordinal for lot tape order, stable sorted keys for serialization, and recorded input times. Duplicate inputs produce no second fee/progress/revision change. Packet-only replay missing worker/command/timer/private facts is explicitly incomplete. Historical journals select their original reducer/policies; migration reports changed semantics rather than claiming identical results.

## 17. Independent arithmetic, reference calculations, and acceptance

All amounts below are LAB/illustrative fixtures. Production fees, performance, final artifacts and passing test results are not inferred. Expected calculations use rational algebra independently of C++ allocation/accounting helpers; implement the oracle in Python `fractions.Fraction` and explicit integer ties-even rounding, with small exhaustive state enumeration. Oracle control flow must not call production reducers or merely deserialize their expected output.

The four external primary references linked in §§4 and 8 were consulted on 8 December 2026. They establish the limited economic/protocol distinctions stated there, not current production fees or LAB support. In particular, CME’s 2015 money-calculation document describes halfway rounding away from zero for its normal clearing calculation; the selected AtlasRoute broker/FX LAB ties-to-even policy remains deliberately unchanged. Retain fetched source bytes/hash only if actually acquired for an integration evidence package; no retained-source hash is asserted here.

### 17.1 Worked reference calculations

**A. Futures partial fills, fees and retained bust.** Start futures cash USD 1,000,000, CL position zero, multiplier 1,000, margin 5,000/lot, fee USD 1/target lot. Authorize five lots at 70.00. Initial maximum fee 5 and margin 25,000, so collateral capacity after those holds is 974,995; cash itself is still 1,000,000. Fill 2 @70.00 then 3 @70.01 with different execution IDs. Fee cumulative values 2 then 5 debit 2 then 3; cash is 999,995 and position +5. Signed entry value is `2*70*1000 + 3*70.01*1000 = 350030`. This is not a principal debit. A duplicate second group changes nothing. Bust the two-contract group: history remains 5, effective position/progress become 3, margin 15,000, cash remains 999,995, fees remain 5; terminal native leaves stay zero. The parent has residual 2 and requires reconciliation, with no automatic replacement order.

**B. Futures price-only correction.** Separate five-lot group @70 has signed entry value 350,000. Replace at 70.01: entry value becomes 350,050; fixed-reference gross at 70 remains 350,000; margin remains 25,000; valuation at mark 70 changes by `5*1000*(70-70.01)=-50`; futures cash delta is zero and fee remains 5. Replaying original, association or replacement after another correction must not roll the active head backward.

**C. Broker cash, fee and correction.** Buy 10 shares (10,000 native steps) with limit 25.10. Exact maximum consideration is 251, exact cumulative fee maximum 0.05, existing cent settlement allowance 0.01; core hold is 251.06. The looser planner affine fee bound is 0.07, producing an admissible planning cash bound 251.08 when combined with that same cent settlement allowance. Charge neither allowance. Actual fill 10 @25.00 posts consideration -250 and fee -0.05, cash `B0-250.05`. Price correction to 25.01 has net cash adjustment -0.10, cash `B0-250.15`; bust afterward restores only the active -250.10 consideration once, leaving `B0-0.05`. Futures cash is unaffected.

**D. Broker cumulative cent and fee rounding.** Within an admitted one-share buy child @25.00 (above the USD 1 minimum order notional), two successive partial fills each trade 0.001 share @25.00. Unsigned cumulative exact consideration is 0.025 then 0.050. Ties-even cents are 0.02 then 0.05, so cash settlement deltas are -0.02 then -0.03. Signed residuals are `-0.025-(-0.02)=-0.005`, then `-0.025-(-0.03)=+0.005`; total residual zero. Independently rounding each fill would incorrectly total -0.04. Cumulative minimum fee is 0.01 after both fills, so fee debits are 0.01 then 0, not 0.02. For a separate order reaching 2, 3 then 5 shares, raw fees 0.01, 0.015, 0.025 round to 0.01, 0.02, 0.02, so incremental charges are 0.01, 0.01, 0.00. These tests distinguish signed residuals, ties-even and cumulative charging.

**E. Strategy quantity, quote, fees and margin.** Buy two native BF lots `[+1,-2,+1]` at allocated prices 70/71/72. Post `[+2,-4,+2]`; signed price sum is zero, but strategy progress is 2 and gross leaf contracts are 8. With the illustrative CL charge 5,000/lot and no starting positions, margin is 40,000. Policy-1 fee is 2 per target quantity, not 8 and not a zero fee from net delta. A three-leg SA with leaf prices 70/71/72 quotes 71, yet signed entry value for one bought strip is `(70+71+72)*1000=213000`; its 71/71/71 reporting view adds nothing. In a premium option GD with three bought legs at 4 and three sold legs at 2, quote is 2 while net premium debit is `6*multiplier`. Apply no universal `quote*multiplier` shortcut.

**F. Legal bundle and shared liquidity.** `S=2*A-B`, OUT `S+B` delivers 2 A lots per bundle. Three proposed A lots cannot use 1.5 bundles; one bundle delivers 2 and leaves one unit for another legal action or residual. In the master’s shared-source example, A-B capacity 4, shallow A cost 99.70, deep A cost 99.60 with deep capacity 3, direct A cost 100. Five units use 3 deep, 1 shallow, 1 direct, cost `3*99.60+99.70+100=498.50` pre-fee. Three deep plus two shallow consumes 5 A-B against capacity 4 and must refuse. Two appearances of the same primitive in one bundle each consume a lot even when their exposure cancels.

**G. Independent fill corners.** Current linear factor 0, two independently fillable child changes +10 and -10, limits ±6. Fully filled net is 0, but support bounds are +10 and -10, so refuse. Exhaustively enumerate `(0,0),(1,0),(0,1),(1,1)` and legal intermediate fill steps; `(1,0)` violates. For margin, current position +5, two independent sell-6 children each seem to reduce `abs(position)` from 5 to 1. Together they can produce -7. Correct interval is `[-7,5]`, so margin upper uses 7 lots, not 5 or 1. With 5,000/lot it is 35,000.

**H. Persistent progress conservation.** Parent target 10, confirmed 2, broker child maximum unaccounted progress 5, unspent grant 1: `C+M+G=8`. At scheduled cumulative 10 the new grant is 2, not 8. A cancel request or heartbeat timeout changes none of those numbers. Another confirmed fill of progress 1 changes `C=3,M=4` atomically, preserving the sum. Only definitive unfilled resolution can reduce `M` further. Repeat timers and duplicate terminal evidence cannot release another 2.

**I. Fund uncertainty and cumulative tolerances.** The separate illustrative profile with 13.5 shares and nominal coefficient 0.02 gives progress 0.27, scenario range `[0.243,0.297]`, error magnitude 0.027, failing tolerance 0.01. For actual LAB OIL_FUND, 13.5 shares give nominal progress `13.5*0.0003=0.00405`; nominal dated factors `[0.0027,0.00135]`. Scenario `[0.00021,0.00009]` yields `[0.002835,0.001215]`, errors `[+0.000135,-0.000135]` from `progress*(2/3,1/3)`. The opposite scenario reverses them. Ten same-sign slices have cumulative magnitude 0.00135, failing a cumulative factor tolerance of 0.001 even though each slice passes it. The selected profile’s actual tolerance values remain manifest inputs; 0.001 here is an independent negative-test input.

**J. FX inversion and currency residual.** Buy 2 EUR/USD future-equivalent spot units, contract size 125,000 EUR, price 1.10001 USD/EUR: exact base +250,000 EUR, quote -275,002.50 USD, before fees; report and economic quantities are separately validated. For a noninteger spot test buy exact 1,000 EUR @1.100005: exact quote -1100.005; LAB ties-even cent posting is -1100.00 with residual -0.005 USD. Report steps 1,000 do not make that residual disappear. Inverted CAD fixture: futures price 0.7400 USD/CAD, inverse `50/37` CAD/USD. Two contracts represent 200,000 CAD and 148,000 USD. A spot **buy USD base** posts +148,000 USD/-200,000 CAD; the opposite direction posts the negative vector. Which native futures side corresponds is determined by the explicit inversion/side-reversal policy, not copied from the spot side label. For fractional exact base notional `148000+1/3`, LastQty rounds to 148001 while currency settlement rounds separately; never debit 148001 just because the report rounded up. A direct spot order’s own exact economic base quantity follows its selected policy rather than an invented futures mapping.

**K. Fee cash and sales.** Broker holds 1 share and free cash 0; proposed covered sale 1 @25.00 has positive expected proceeds but minimum fee 0.01 and cent hold. Refuse insufficient fee cash before sending. With two independent sell orders of 0.6 share each, refuse aggregate inventory 1.2 against 1 even if an independent buy of 0.5 share is proposed in the same wave.

**L. Private/public delay.** At public cut `(channel 1, epoch 1, packet 10, message 0)`, primitive size 4; authorize consumption 3. Private fills/terminal resolve first with required cut `(1,1,12,1)`. Financial state may be complete, but a new overlapping wave remains blocked at packet 12/message 0. After available complete commit through message 1 and all other required channels, rebase to the actual remaining public size, say 1, and retire the consumed hold once. Do not add 3 to that size. A reset to epoch 2 without a coverage bridge does not satisfy the epoch-1 fence.

### 17.2 Acceptance matrix

Every row requires exact expected states, ordered deltas, refusal/freeze reason, surviving holds, revisions/cursors and replay parity. Tests described here are requirements, not reported passes.

| ID | Required independent test |
| --- | --- |
| LR-01 Units | Parse/format all scales, cross-currency/basis/domain rejection, Money-cent factor, signed floor/ceil including negative prices, variable ticks, overflow/INT64_MIN, rational cancellation and unsupported private scale. No mutation on failure. |
| LR-02 Originals/duplicates | Multiple partial groups; duplicate outer report, new-sequence duplicate, replay batch, reconnect and post-checkpoint duplicate. Exactly one position/cash/fee/progress effect per origin. Conflicting bytes/version/child reuse freezes. |
| LR-03 Fragment assembly | Every fragment order, duplicates, missing piece, count/hash/index conflicts, max bounds and expiry. No partial leg/fee/cash effects; holds retained; checkpoint/replay mid-assembly. |
| LR-04 Receipt-ahead | Ack before/after fill; native terminal before groups; partial history gaps; terminal no-fill proof; group after cancel. Verify §8.2 example and no grants while unposted financial allowance remains. |
| LR-05 Futures cash | A/B examples; negative-price future; no principal/mark-derived cash; margin not a debit; reject nonempty pure-futures settlements under bound policy; verify fee-only bust. |
| LR-06 Fees | D example; first small fill minimum, same-order nonlinear threshold crossings, zero partial fee increments, cumulative fees after busted originals and later fills, multiple currencies, unknown/decreasing/mismatched policy counters. No fee per view/leg/replacement. |
| LR-07 Broker settlement | Partial varying-price cumulative cents; exact signed residuals; actual fill versus reserve limit; covered sells; minimum order notional versus tiny legal fill; multi-fill price correction preserves reported rows rather than recomputing all cents. |
| LR-08 Corrections | Association/group first, repeated chain, old duplicate after newer head, stale-head new ID, unknown reference, bad target/policy/hash, complete bust of an earlier partial fill, terminal/cancel-requested monotonicity and pending-fragment recovery. |
| LR-09 Deficits | Bust one side of a hedge; negative cash/covered inventory after authoritative correction; parent overfill; fee/gross/stress deficits. Commit complete actual economics, retain UNKNOWN/public holds, revoke only uncommitted grants, fence all required new authorization. |
| LR-10 Transaction faults | Inject failure after every prepare/stage step and just before publication: scratch, ID, byte, journal/projection/outbox capacity, arithmetic, OMS validation. Observe either old complete root or new complete root; no mixed financial/OMS/progress state. Test readers at each cut. |
| LR-11 Reservation | All-or-nothing multi-segment/broker wave; partial fills consume correct allowance; fee/cash/inventory conservation; repeated terminal/no-send release no-op; no orphan dispatch; re-evaluate margin envelope after each resolution. |
| LR-12 Send uncertainty | Zero bytes with current fence ack, partial frame, multiple attempts, send-before-cancel race, delayed ack/reject, disconnect/reconnect, report gap and timeout. No possibly-started reservation release or fresh-child retry. Controls remain usable under stop/overload. |
| LR-13 Independent corners | Exhaustive small native-step universes compare every position/fee/cash/scenario state against bounds, including G example, opposite children, current inventory, atomic strategy versus separate legs, unknown price vertices and rounding. Never check just net full-wave. |
| LR-14 Shared sources | F example, repeat multiplicities, split levels, rank changes, delete/reinsert same price, version-only updates, capacity decrease below hold, opaque-versus-known exclusion, component merge, multiple independent components. No hidden source oracle in client decisions. |
| LR-15 Depletion | Private terminal before delayed public depletion; multichannel fence, same-packet message ordinals, zero-output/missing stream, invalid BookStore availability, no-fill proof, stale/partial snapshot, lineage reset and successful causally later recovery. L example; no book credit from bust. |
| LR-16 Strategy economics | BF/CF ratio bundles; direct/implied SA; FS frozen settlement anchors; AB/PK distinction and nonzero affine constants; GD grouped premiums; mixed-tick split/private allocations; 26-leg strip; no summary/reporting-view double posting. |
| LR-17 Proxy | I example; cumulative same-sign errors; all asynchronous futures/broker corners; negative/zero interval coefficients, grid snapping, min notional, fee affine bound versus exact charges, sells, stale/changed holdings and persistent DAY over multiple bins/deadline/cancel. |
| LR-18 Options extension | Premium debit/credit, long/short/gross/stress, atomic group versus independent children, allocation bounds, fees once, premium correction/bust residual reversal; pure-futures empty-settlement rule still holds. Unsupported style/expiry behavior refuses/fences explicitly. |
| LR-19 FX extension | J example; both side directions, inversion, ceiling LastQty/floor futures, report leaves, exact economic progress, each currency debit, cumulative totals/residuals, fees in a third currency, absent funding/conversion row and price-dependent partial bounds. |
| LR-20 Quantity extension | Within-group partial bust/replacement with explicit retained economic rows, nonuniform price lots and residuals, quantity increase/overfill deficit, historical/native leaves unchanged. Capability/version mismatch quarantines without partial reversal. |
| LR-21 Recovery | Complete account lineage and session-vector cut, old/new report interleaving, missing mappings/unknown child, exact fees/positions/cash/residual comparison, both wallets, pending corrections, input retention loss, checkpoint identity mismatch and no automatic resubmit. |
| LR-22 API consistency | Snapshot plus subsequent events reconstruct later exact root; concurrent duplicate commands, amendments versus fills, pause/cancel versus send, ETag/idempotency precedence, slow subscribers and client timeout. No API-written balances/progress. |
| LR-23 Replay | Every adverse fixture replayed at each financial cut, with network disabled; compare canonical digests, heads, grants, holds, deficits and API events. Wrong policy/reducer/version and incomplete journal cannot claim parity. |
| LR-24 Bounds | Every count/byte/row/currency/fragment/future-receipt budget at bound and one beyond; no silent truncation/eviction. Cancel/status/private recovery headroom works under ordinary admission saturation. |
| LR-25 Integrated acceptance | Real external API and independent MarketLab sockets: simultaneous energy/equity, denominations/deeper implied, futures/fund schedule, partial DAY/cancel race, duplicate/correction and delayed public fault; exact final account/reconciliation plus source-to-child evidence. Additional rates/options/FX manifests use the same executable and root transaction. |

For corner tests, enumerate every legal native filled quantity for small children, not just binary corners when fee/rounding functions change within the interval. Compare the analytical support formula for linear rows to exhaustive maxima, and verify nonlinear resource bounds are conservative. Add generated adversarial cases with independent seeds and deterministic shrinking. Reference expected values must not be copied from production result JSON.

### 17.3 Verification and evidence expectations

Extend existing CTest/Boost contract and simulator tests and the independent Python arithmetic suite. Run the affected core/correction/contract/reference tests for each chunk, then shared consumers, replay/fault and socket/API integration when those components exist. Use ASan/UBSan and native supported TSan for the integrated owner/queue paths; emulation or unsupported sanitizer startup is not a passing native TSan result. Fuzz financial frame/group/recovery bounds and malformed unit/identity fields.

Benchmark reserve/revalidate/post/correct/checkpoint/reconcile with actual record counts and fan-out at the master’s base and stress envelopes. Report p50/p95/p99/p99.9 where supported, maxima, throughput, bytes/allocations, retention/queue high water, age of UNKNOWN/public holds, refusal reasons, journal/capture loss and simulator lateness. Targets are measurements to perform; none is asserted achieved here.

Full master qualification additionally requires actual artifact/capture completeness, source-to-child DAG and cloud evidence. Unit arithmetic, contract probes or a deterministic local run cannot qualify missing network/capture behavior. Preserve qualification mode labels and separate synthetic economics from real-market claims.

## 18. Instrumentation and implementation plan

### 18.1 Financial event and metric contract

Reuse existing trace stages (`revalidation`, reservation accept/reject, fill, correction, cancellation, child terminal, public fence satisfied, journal/session enqueue, stop/fence ack) and add versioned financial detail records rather than overloading a price/latency field. Each authoritative transition records input/causal IDs, core cut, previous/new financial revision, parent/child/wave/reservation, origin/head/correction/hash, policy versions, exact sparse deltas, fee cumulative/increment, residuals, before/after remaining quantities and reason/coverage evidence.

Required gauges/counters include per-wallet/currency cash/held debit/unpaid fee/margin capacity, current/envelope gross/stress, parent conservation slack/excess, original/economic quantities, unposted holds, dedup/no-op/conflict counts, pending fragments/corrections and ages, UNKNOWN children and maximum exposure, financial/public hold age, conflict lock duration, reconciliation attempts/results/differences, deficit rows, reservation refusal by reason, capacity headroom, future-receipt slots, overflow/refusal counts and replay mismatch cut. Financial values retain units; metric cardinality is bounded by admitted instruments/parents/rows and archived per-entity detail rather than unbounded execution-ID labels.

Keep report-arrival, core-commit, private-terminal and public-coverage timestamps separate. Derived public/private latency must preserve exact/ambiguous/missing correlation, not assume one print per posting. No secrets or hidden simulator origin IDs enter trading inputs. Oracle validation artifacts may contain hidden truth, separately labeled and inaccessible to decisions.

### 18.2 Dependency-ordered implementation chunks

Each chunk includes focused tests and explicit compatibility evidence. No chunk creates a second financial authority.

| Chunk | Work and dependency | Reviewable exit |
| --- | --- | --- |
| L1 — Contract and baseline characterization | Inventory current fields/policies, freeze this specification’s unit/limit interpretations, add coherent-root/delta/reservation-vector and unposted-hold contracts. Depends only on current master/contracts. | Owned fake consumers compile; independent units/cash/fee/bust/price/summary examples are explicit; required external version changes recorded without invented approval. |
| L2 — Transactional accounting integration | Adapt existing correction validation/rebuild/apply and gateway recovery to stage under core transaction; unify parent/grant mapping across wallet partitions; implement ledger/progress audit and immutable projections. Depends L1. | LR-01–10 supported subset; every stage-failure injection leaves complete root; existing correction semantics remain compatible. |
| L3 — Reservation/risk and send seam | Concrete native children, complete account support rows/envelopes, cash/fee/inventory/parent checks, outbox/dispatch/release/future-receipt budget and receipt-ahead holds. Depends L2 and OMS/transport contracts, using fake I/O initially. | LR-11–13/24; independent partial-state exhaustive oracle; all-or-none wave and unknown send conservation. |
| L4 — Liquidity and initial futures vertical path | Ticker/candidate adapter, conflict locks, known/opaque source accounting, private/public fences and recovery evidence seam; actual futures reports across two endpoints. Depends L3 and existing receiver normal commits; recovery enablement gated separately. | LR-14–16 futures subset, A/B/E/F/L examples, repeated waves never reuse uncovered depletion. Explicit receiver recovery limitation retained until resolved. |
| L5 — Broker, grants and proxy | Cumulative broker settlement/fee carry, covered sales and DAY obligations, one parent across wallets, cumulative/transient scenarios and schedule feedback. Depends L3/L4, broker/scheduler inputs. | LR-06/07/17 and asynchronous corner oracle; exact I example; no tolerance/bin reset or premature DAY release. |
| L6 — Options and multi-currency FX | Selected posting policies, reusable currency seam coordinated with Miguel proposal, grouped premium and FX economic bounds/sign/rounding, producer/schema/recovery extensions. Depends L2/L3 and actual reviewed external policy carriers. | LR-18/19 plus shared policy binding; old pure futures model unchanged; exact per-currency reconciliation and independent arithmetic. |
| L7 — Quantity corrections and full reconciliation | Extend same lineage machinery for within-group partial bust/quantity/allocation capability; multi-session account cuts; complete root checkpoint and replay integration. Can develop quantity extension after L2; full exit depends L4–L6 and producer support. | LR-20/21/23, correction/dedup history and both-wallet installation; no automatic restart sends. |
| L8 — API/qualification/performance | Coherent API events, errors/caps, instrumentation, combined faults and full master acceptance evidence. Depends all applicable preceding product chunks and external API/capture integration. | LR-22–25, actual focused/integration/sanitizer logs, independent expected outputs and final artifact identities. Document unmet external gates honestly. |

Keep initial futures integration usable before subsequent product policy enablement, with exact capability refusal for the latter. The complete master release remains L1–L8 with every selected product family’s gates, not just a USD-futures demo.

### 18.3 File purposes, ownership, and comment requirements

Proposed file placement follows the existing `core` execution target instead of creating a parallel ledger package. Exact filenames can be reconciled with OMS/planner work while preserving this split:

| File/group | Purpose and mutation owner |
| --- | --- |
| Existing `core/include/atlas/core/{numeric,quantity,catalog,config}.hpp` | Reuse financial primitives and immutable definitions. Add only coordinated metadata/type extensions, never a second Money/Rational implementation. Shared-contract owner. |
| Existing `core/include/atlas/contracts/{execution,execution_v2,financial,dispatch}.hpp` and schema registry | Versioned owned input/output/projection/validation contracts. No mutable ledger service or simulator dependency. Shared execution contract owner with affected reviewers. |
| Existing `core/include/atlas/execution/correction_accounting.hpp`, `core/src/execution/{correction_accounting,gateway_recovery}.cpp` | Preserve lineage/fee/cash/correction semantics; expose/use staged helpers and compatibility facade, validated recovery join. Core/execution owner. |
| Proposed `core/include/atlas/execution/ledger.hpp`, `core/src/execution/ledger.cpp` | Core transaction participant and authoritative posting/progress/settlement views using the existing correction machinery. No standalone balance/parent copies. Core owner. |
| Proposed `core/include/atlas/execution/risk.hpp`, `core/src/execution/risk.cpp` | Pure risk envelope/support calculations and reservation staging against complete root. Exact constraints/capacity refusals. Execution/risk owner; core alone installs changes. |
| Proposed `core/include/atlas/execution/reservations.hpp`, `core/src/execution/reservations.cpp` | Reservation lifecycle, close rights, financial/source holds, conflict locks and release evidence. Core-owned state. |
| Core/OMS transaction and market adapter files | Root prepare/commit, bounded outbox/fence and immutable generation/coverage adapter. Coordinate with existing OMS/receiver ownership; do not move mutable money to reactors. |
| `tests/contracts`, proposed `tests/execution`, `tests/reference`, `marketlab/tests` | Independent unit/transition/fault/arithmetic versus producer integration tests. Simulator truth remains in independent validation, not engine code. |

Every new or materially changed source/header must begin with a detailed file-purpose/ownership header describing responsibilities, architecture role, mutation/thread ownership, imported policy/version assumptions, units, bounds/failure behavior and explicit exclusions. Put a purpose comment above **every function**, including internal helpers and test/oracle helpers, stating its effect or calculation and relevant ownership/units. Inline comments must explain non-obvious reasoning: sign inversion, cumulative fee/cent carry, support-bound independence, atomic strategy correlation, retained historical counters/fees, rounding direction, old-head dedup precedence, and why a hold cannot release. Comments must describe the actual invariant and rationale, not merely restate the statement below them.

## 19. Final safety review checklist

This specification’s final implementation review must explicitly answer each item with source/test evidence:

1. **Optimistic offsets:** no separate-child net hedge, pending proceeds, futures/broker cash transfer, unrealized P&L, per-segment budget duplication, nominal-only proxy coefficient, or individually closing-margin credit can authorize an unsafe corner. Verify both-sign/scenario support and global margin/inventory envelope.
2. **Unit confusion:** distinguish bundles/target lots/leaf lots, share steps/shares, FX report/economic/settlement quantities, quote weights/quantity ratios, scale-8 Money/cents, entry notional/cash/margin, and nominal progress/full factor vectors. Every limit and delta is keyed and dimensioned.
3. **Duplicate postings:** one economic key and active lineage; summary/views/public prints are nonposting; fragments post only as a complete group; cumulative fees charge increments; original/correction/replacement duplicates and recovery never replay an old head as new activity.
4. **Premature release:** no cancel request, timeout, reconnect, deadline, API disconnect, stale holdings, private terminal with missing groups, or received-but-uncovered fence frees obligations. Old lineages/epochs and opaque origins require explicit public coverage/rebase. New broker bins retain DAY commitments.
5. **Partial financial commit:** prepare all financial/OMS/progress/grant/reservation/cursor changes, preflight every count/byte/publication slot, then publish once. Known external deficits post atomically; malformed/incomplete facts quarantine with holds. No live ledger facade call followed by a fallible OMS step.
6. **Ownership and compatibility:** one core root, one parent/grant accounting authority across wallets, reusable existing correction/arithmetic machinery, no competing Miguel balance module, actual external policy/version agreements recorded separately, no fabricated fees/hashes/approvals/test results.

The authoring review applied these checks to the policy equations and worked examples. Runtime correctness, external acceptance and passing tests remain implementation evidence to produce.
