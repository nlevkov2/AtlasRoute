# AtlasRoute ticker plant and basic local implied computation

**Status:** implementation specification; proposed new engine work, not an implementation or acceptance record.  
**Inspected:** 8 December 2026.  
**Source repository:** `/Users/natelevkov/AtlasRoute/AtlasRoute`.  
**Revision:** `28851d76a8f7f675be217d8d5a0a397785c086b6`, branch `market-data-receiver`, commit subject “Implement market-data receiver with recovery, journaling, replay, and regression coverage”. The source working tree was clean at inspection. No branch switch is required.  
**Deliverable:** `docs/specs/ticker-plant.md`. The similarly named repository under `Documents/ChatGPT` is not the implementation source.

## 1. Authority, outcome, and scope

The [master specification](../AtlasRoute_Engineering_Specification.md), particularly §§5.2, 8.2–8.5, 8.9, 11.1, and 13, defines the eventual platform. This document defines its next ticker-plant/basic-implied increment. It also uses [the receiver specification](02-market-data-receiver.md), [shared contracts](01b-shared-contracts.md), [catalog integration update](catalog-contract-integration-update.md), and the actual headers and reducers at the revision above. Where older specifications describe code as future work, the implementation inventory below takes precedence for what already exists. Normative “must” statements specify work to perform; they do not claim that work has passed tests.

The outcome is one core-owned ticker plant that consumes **the receiver's already reconstructed MBP state**, preserves explicit and disseminated-implied domains, maintains a separately owned local-derived candidate set, and supplies coherent owned market inputs to a future planner. There is no second decoder, A/B arbitrator, rank reducer, snapshot installer, exchange order book, or shadow trade-driven depletion pipeline.

The increment includes exact reference compilation, shallow legal IN/OUT valuation, integer source bundles, split-level quantities, provenance, conservative capacity and conflict handling, immediate invalidation, bounded refresh, planner projection, and replay/instrumentation hooks. It does not implement a planner, OMS, risk authority, ledger, gateway, scheduler, or matcher. Those interfaces are fully defined here without requiring additional workstream specifications.

The initial coverage in §3 is deliberately smaller than the master’s final release. Depth-two search, broader ratios, strips, exceptional rates, options, FX, denominations, and fractional proxies remain required platform work. Completing this document or its initial increment does not satisfy the master’s broad-implied, deeper-ticker, integrated-allocation, financial-state, or end-to-end qualification gates.

### 1.1 Exchange facts versus project rules

The following primary sources were consulted on 8 December 2026. No source bytes were retained for this document, so no new source hash or evidence registration is claimed.

| Source | Scoped fact used here |
|---|---|
| [CME Implied Orders](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457095346) | Distinguishes IN and OUT; implied bids do not match implied offers; some executable crossed/ratio interest is suppressed from dissemination; matching-state permission matters. |
| [CME MBP implied book](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457422235) | Explicit implied bid/offer entries; MBP changes and deletions update depth, while trade blocks do not; event completion may follow in another packet. |
| [CME MBO book management](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457605721) | Implied book information is absent from MBOFD. MBP is not an order-identity source. |
| [CME implied intercommodity ratio spreads](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457092911) | Fixed contract ratios, side-directed rounding, and product-specific price conversions/allocation. The crack-spread OUT examples adjust the spread when rounding the arriving leg. This is scoped evidence, not a rule for every ratio family. |

Everything below concerning the selected CL LAB instruments, recipe list, work limits, conflict serialization, cross refusal, and off-grid refusal is a **pinned AtlasRoute/LAB design**, not an assertion of current CME product enablement. Existing `RuleEvidence` records retain their original scope and dates. Do not promote `UNKNOWN`, `HISTORICAL`, or `DECLARED` evidence because an algebraic identity or a local test succeeds. `exchange_evidence`, `local_support`, and `execution_profile` remain independent.

## 2. Verified existing implementation and integration dependencies

### 2.1 What exists

“Verified existing” in this table means inspected source behavior. It is not a new execution of tests or cross-workstream approval.

| Existing source | Reuse and actual boundary |
|---|---|
| `core/include/atlas/core/{identity,numeric,quantity,ticks,catalog,config}.hpp` and corresponding sources | Strong IDs/epochs, reduced i64 rationals with checked 128-bit intermediates, exact scaled conversion, native quantity variants, tick grids, immutable validated catalog, run/configuration bounds. |
| `core/include/atlas/contracts/{common,market,candidate,execution,execution_v2,financial}.hpp` | `BookViewRef`, `ChannelCut`, `PublicationFence`, coverage, candidate/resource rows, planning jobs/results, holds/reservations, native economic groups and correction projections. These are contracts/validators, not an implied engine. |
| `core/src/contracts/{domain,financial}.cpp` | Resource normalization sums repeated positive consumption, rejects domain mismatches, and never nets exposure against resources. Candidate validation checks shape/freshness fields. Affine evaluation and last-leg/equal-shift allocation helpers are pure arithmetic. They do not discover capacity, inspect current owner fences, prove all recipes, or reserve liquidity. |
| `market_data/include/atlas/market_data/reference_resolver.hpp`, `src/reference_resolver.cpp` | Immutable native wire-map/definition projection; exact price/quantity conversion; identity includes owning incremental channel. Catalog-only quote/allocation policies are not verified merely by decoding a native definition. |
| `market_data/include/atlas/market_data/book_store.hpp`, `src/book_store.cpp` | Core-owned complete-event MBP transactions; four separate sides per instrument; immutable `MarketGeneration`; per-domain versions; validity/synchronization; recovery lineage; bounded distinct-generation retention; a nonallocating availability fence. |
| `market_data/include/atlas/market_data/{receiver,owner_runtime}.hpp` and corresponding sources | `ReducerOutput` separates commits, availability-only generations, invalidations, verified definitions, canonical trades, faults and recovery requests. `OwnerRuntime` owns the reducer/store/recovery lifecycle. |
| `scenarios/catalog-contract-v2/foundation/{catalog,rules,profiles}.json` | 98 instruments, 76 declared recipes, nine profiles. Definitions and recipe directions are data, not proof of engine support. The `publisher/foundation` copy is a separately bound artifact, not an interchangeable filename. |
| `marketlab/src/{segment_engine,gateway}.cpp` | Independent simulator matching/allocation code, useful for identifying integration expectations. It must not be linked into client valuation or used as its reference oracle. Its native route universe can exceed the client's declared 13 recipes. |
| Receiver tests/evidence and CMake targets | Existing decoder/state/recovery/runtime/review/IO/trace/live/reference test infrastructure and independent consumer hooks. None is a ticker-plant acceptance result. |

There is no inspected `implied/` implementation providing the behavior specified here. New work includes the adapter, reference compiler, local valuation, dirty graph, resource/conflict projection, provenance, planner market-input binding, and the tests described below.

### 2.2 Receiver findings that integration must preserve or qualify

The authoritative status record is [the receiver evidence index](../../evidence/market-data-receiver/README.md), together with `market_data/README.md`. At this checkpoint it reports revision-three fixes for reactor-blocking recovery, shutdown races, successor overflow, auxiliary snapshot tail evidence, recovery freshness gates, definition quarantine, withdrawal under retention exhaustion, owner-scoped loss, snapshot coverage, journal-finalization failures, and binary/build identities. Integration must exercise those paths; it must not resurrect their earlier behavior.

The recorded revision-three debug/release results are 43/43 tests. Its sanitizer run stopped after 41/43, before live/reference tests; contract checks, fuzz smoke, TSan, and repeated live qualification were not completed for that revision. Native Linux x86-64 concurrency qualification and the earlier emulation exit-hang assessment remain open. These are repository-recorded results, not reruns performed for this specification.

The evidence index also records unfulfilled shared-contract/native-recovery, simulator V2 recovery binding, exporter/registry, and acceptance gates; the committed source still binds native recovery V1 and can report `RECOVERY_LEGACY_MODE_V1`. The runner's fixture identities are not its measured executable/build identities. Do not edit evidence to manufacture readiness. Full-channel live recovery and full trading readiness are downstream integration exits, not prerequisites to writing this specification or developing pure tests against valid fixtures.

Additional interface qualifications found by source inspection:

1. `BookStore::current()` returns a `shared_ptr<const MarketGeneration>` without a counted acquire/release API. The declared lease setting is not a public lease broker; arbitrary `shared_ptr` copies are not bounded by it. Distinct retained generations are bounded by publication checks. This increment adds a **consumer-side bounded snapshot broker**, and must not describe an unimplemented receiver lease counter as enforcement.
2. `BookStore::available()` includes a mutable fence that can be latched when a new invalid generation cannot be allocated. An old generation’s embedded `available=true` cannot override that fence. Only the core thread reads the store and translates this into owned availability tokens.
3. `changed_views` currently emits one reference per instrument/domain using the **buy side's** level count and tail knowledge. It does not express both sides' knowledge, synchronization, permission, or cross flags. The adapter must copy these from `InstrumentState`/`BookSide`, not infer sell coverage from that reference.
4. `MarketGeneration` does not contain the full observation/cause graph described by the earlier receiver specification. Obtain cause associations from the applied receiver/journal effects; retain an explicit missing-cause quality if unavailable. Do not synthesize observation IDs.
5. Existing catalog validation gives additional source/exposure/quote proof to v2 recipes with IDs at least 27. Earlier recipes, notably OUT recipe 7 with an `OUTRIGHT` quote policy, still require the compiler proofs in §5. `Catalog::create` alone is not a complete implication license.
6. The native subset does not implement independent implied ON/OFF security events or intrarun UDS/economic mutation. Such inputs remain unavailable with the receiver's scoped error until the receiver/reference contract is extended. This ticker plant cannot infer the missing permission.

These dependencies constrain executable integration claims. They do not block the specification, reference tests, or adapter development. This task does not change shared registries, producer artifacts, or receiver code.

## 3. Initial construction coverage

### 3.1 Exact selected universe

Use a new internal support label `BASIC_CL_DEPTH1_V1` (a descriptive capability name, **not** a registered `ProfileId`). It selects existing profile **1 / FUTURES_BASE**, local composition depth one, explicit MBP leaves only, and five retained price levels per side by default. The compiler must resolve actual versions and hashes from the admitted bundle; it must not hardcode version one for every definition. In the inspected v2 catalog, CL M01–M04 and strategy counters 48–53 have definition version 2, while counter 85 has version 1.

Let `A=LAB:CL:M01`, `B=LAB:CL:M02`, `C=LAB:CL:M03`, `D=LAB:CL:M04`, `S12=LAB:SP:LAB` (alias `LAB:CL:CAL:M01_M02`), `S23=LAB:CL:CAL:M02_M03`, and `R=LAB:RATIO:LAB`. These aliases are documentation labels; serialized `InstrumentId` is identity. All have the catalog's CL multiplier 1000 USD per quote point, contract step/lot quantum one, native price scale two, and 0.01 LAB tick. Check these facts at compile/admission time.

| Existing recipe IDs | Target and admitted direction | Source transactions for one bundle | Target quantum |
|---|---|---|---:|
| 1 | BUY SP | buy A 1, sell B 1 | 1 |
| 2 | BUY SD | buy A 1, sell B 1 | 1 |
| 3 | BUY AQ | sell A 1, buy B 1 | 1 |
| 4 | BUY BF | buy A 1, sell B 2, buy C 1 | 1 |
| 5 | BUY CF | buy A 1, sell B 1, sell C 1, buy D 1 | 1 |
| 6 | BUY R | buy A 2, sell B 1 | 1 |
| 7 | BUY A, ratio OUT | buy R 1, buy B 1 | **2** |
| 27, 28 | BUY, SELL S23 IN | BUY: buy B 1, sell C 1; SELL reverses both | 1 |
| 47, 48 | BUY, SELL B OUT | BUY: buy S23 1, buy C 1; SELL reverses both | 1 |
| 49, 50 | BUY, SELL C OUT | BUY: buy B 1, sell S23 1; SELL reverses both | 1 |

This is exactly **13 declared recipes** and 11 involved instruments (A–D, SP/SD/AQ/BF/CF/R, S23). The initial executable direct/disseminated candidate projection is limited to these instruments and their supported economics. Other receiver instruments remain observable; unsupported target valuation returns a capability/coverage reason. The plant never disables their receiver reconstruction.

Recipes 1–7 are BUY records. No SELL record or missing OUT direction is created by reversing signs in memory. Table formulas for other sides in §6 explain arithmetic and future tests; only a direction present in the admitted legal-recipe/profile intersection can be executable. Initial ratio OUT is executable only when its exact target price and allocation satisfy the target grid (§6.4); off-grid cases remain analytical.

The support manifest must list exclusions: EA recipe 8, strips 9–11, AI 12, mixed ticks 13–15, options 16–25, basket 26, BF-from-direct-calendars 31–32, and all other undeclared selections. A full-profile request requiring those results fails `UNSUPPORTED_CONSTRUCTION`; an explicitly admitted partial analytic request reports `PARTIAL` with exclusions. It never calls the whole FUTURES_BASE universe complete.

### 3.2 Extension order and eventual scope

1. Add explicit missing legal directions and short SA/FS/EA/basket support. Preserve average quotation versus quantity ratios, direct versus implied allocation, and quantity/quote-ratio differences. Do not reuse the proportional-cash OUT compiler for a nonproportional policy.
2. Add the declared BF-from-two-direct-calendars recipes 31–32 with `JOINT_CALENDAR_SOURCE_ECONOMICS`, spread-only publication, and a joint allocation proof. They are depth **one**, despite having strategy sources. They cannot be implemented as two independently allocated calendar fills whose intermediate exposure merely cancels.
3. Add depth-two DAG compilation and monotone k-best search, origin-diverse retention, cycle/self-support refusal, and scaled legal sub-bundles (§7.4). A `FUTURES_DEEP` label never licenses implicit closure. Resolve the actual profile lists: the inspected profile 2 native list is not identical to profile 1's OUT/calendar list.
4. Add long/26-leg strips with bounded frontiers, average/group/settlement policies, and memory-cutoff tests; no universal four-leg limit may enter shared representations.
5. Add all exceptional mixed-tick patterns, off-grid private precision and source improvement under the catalog integration rules; AB no-implication negatives, legacy PK separately, AI same-tick/leg-count/no-recursion gates; option shapes, RFQ activation, UDS barriers, cabinet, variable ticks and protection; both FX triangles and exact report/settlement residuals. Extend receiver formats/permissions where necessary rather than guessing unsupported native fields.
6. Connect denominations, fractional proxies, deeper LAB native matching, schedules, and independent network execution to the same planner/core/ledger pipeline. Preserve all required master §8.3/§13 gates and its depth-one versus depth-two experiment.

Each extension needs a versioned capability selection, financial allocation proof, independent vectors, invalidation dependencies, bounds, and native integration evidence. A broad catalog is preserved unchanged; an unsupported local feature is never silently rewritten into a supported family.

## 4. Architecture, ownership, and immutable views

### 4.1 Owners

| State | Sole mutable owner | Other consumers |
|---|---|---|
| Socket/decode/arbitration/recovery and MBP scratch/publication | Existing I/O roles and core-owned `OwnerRuntime`/`BookStore` | Plant reads immutable publications through the core adapter only. |
| Catalog, effective policies and compiled legal reference set | Core/reference owner; immutable after run admission | Plant/compiler, planner jobs, and risk receive const references or owned projections. |
| Latest per-owner generation table, gate serials, anchor cache, dirty recipes, local candidate staging/publication, market provenance | Core-owned ticker plant | Strategies get owned snapshots; planner gets owned bounded jobs. |
| Reservation state, known-source holds, opaque locks, wave reconciliation and account/parent risk | Single core ledger/risk authority | Plant gets an immutable `HoldOverlay`; it cannot release or mutate reservations. |
| Parent/grant/job lifecycle and final proposal validation | Core/OMS | Worker returns proposals only. |
| Actual native fills, source choice, gateway sequencing | Independent marketlab/session owners | Engine observes public/private protocols, never hidden order IDs/truth. |
| Journal/trace storage | Existing asynchronous writer | Plant emits bounded owned records; no synchronous disk access. |

All plant mutators run on the same core thread as receiver effects, private reports, commands, and timers. Do not create a second plant book-owner thread. The planner worker has no `BookStore*`, mutable plant pointer, or reference into receiver scratch. No SPSC lane may have multiple producers.

### 4.2 Receiver acquisition and coherent cuts

The integration adapter executes after **each applied core input** to an owner runtime and before callbacks or authorization:

1. Union scope from `ReducerOutput.invalidations`, availability generations, changed views, verified-definition/conflict results, and lineage changes. Withdraw all affected local rows/jobs synchronously, including when there is no new market generation. A nonempty invalidation cannot be lost because `commits` is empty.
2. Read that owner's final `store.current()` and `store.available()` on the core thread. Observe `fenced()` and its reason state. Fold all effects of this application, including any withdrawal/restoration within it, into an incremented plant gate serial. Intermediate publications remain receiver/journal evidence, but callbacks see only the final coherent state of this core application.
3. Copy/retain at most one current const generation per owner inside the core adapter. Copy all necessary rows and side metadata into the bounded plant snapshot, then release superseded generations. Do not retain every generation in a worker job. The complete current table, not only `changed_views`, supplies source row truth; changed sets are a refresh hint validated by version comparison.
4. Publish the new direct/disseminated projection plus an immediate derived withdrawal/coverage update. Budgeted refresh then builds fresh local rows against frozen input labels and publishes only completed recipe batches.

A receiver generation is coherent at one **owner channel** complete-event cut. It is not a globally simultaneous exchange snapshot. A plant snapshot has one core `CoreSeq` and a sorted vector of owner cuts: the latest accepted complete state for each selected owner as of that core application. Cross-owner observations are a core-ordered composite with declared causality, not an invented common exchange timestamp. Native constructions in this increment remain within one segment/owner; cross-segment economic substitutions belong to planning and risk, with independent partial-fill treatment.

An immutable snapshot stays useful for diagnostics after withdrawal, but is not permission to trade. Every core use checks current gate serial/state, catalog/configuration, definitions, resource lineage, permissions, holds and relevant view versions. Workers cannot perform that live check; they return stamped proposals that the core revalidates before all-or-nothing reservation.

### 4.3 Logical API/type definitions (new unless identified as existing)

These are contract signatures and field definitions, not implementation code. Use bounded containers/pools in the eventual implementation. Names in this subsection are proposed internal C++ types; they are not wire IDs or approved schema registrations.

| Type | Required fields and semantics |
|---|---|
| `OwnerStamp` | `ChannelId owner`, `ChannelEpoch epoch`, `ChannelCut cut`, `uint64 availability_serial`, `uint64 lineage`, `Validity`, `SynchronizationState`, `bool currently_available`, `CoreSeq applied_at`, structured reason. Serial starts at one; any withdrawal, restoration, fence or owner replacement advances it without allocation. |
| `SideKnowledge` | Existing `BookDomain`, **resting** `Side`, retained ceiling, occupied count, `tail_known_empty`; per-side receiver coverage and searched level count. Read the actual side, never the opposite side's `BookViewRef.known_depth`. |
| `ViewStamp` | Existing `BookViewRef` plus `OwnerStamp`, definition version/fingerprint, effective matching-policy ID, capability/settings revision, state/permission fields, side knowledge. `BookViewRef` is reused, not replaced. Its domain version is the content token; a channel cut can advance without changing this domain. |
| `FactorDelta` | Sorted sparse `SparseEntry<FactorId>` using existing `Rational`; factor units and dated instrument are from the catalog. Maximum 32 distinct factors/sources in the admitted general representation. Never encode `FactorId` by casting it to `BasisId`. |
| `CompiledBasicRecipe` | Existing recipe ID/version and target/side/quantum; target/source definition tokens; signed exposure identity; source quantities and source **transaction** sides; normalized quote kernel; allocation policy/precision; profile/evidence gates; reverse dependencies; publication policy; immutable compiled-content hash. |
| `AllocationWitness` | Actual source slices `(instrument, transaction side, native lots, exact quote, primitive key)`; predicted target and canonical leaf economic prices/quantities; quote identity; source-limit inequalities; posting/nonposting roles; policy IDs and precision results. Prediction, never a private fill. |
| `OpportunityRecord` | Existing `CandidateView`, `FactorDelta per_bundle`, `AllocationWitness`, eligibility/reasons, source/target stamps, exact per-bundle friction inputs, canonical key, provenance references. Diagnostic rows may lack a valid executable candidate and must explicitly carry `eligible=false`. |
| `OpaqueCapacity` | Target/side/native price/quantity, domain view stamp, conflict component and its revision; no invented primitive key or consumption vector. |
| `PlantSnapshot` | Run/boot/config/catalog identity and hashes; `CoreSeq`; monotone plant publication revision; sorted owner stamps; three separately tagged opportunity collections; resource versions; opaque rows; side knowledge; per-recipe and aggregate coverage; current hold revision; provenance/digest. |
| `HoldOverlay` | Run/catalog reference, monotone revision, existing `SourceHold` rows for known predictions, opaque/component locks, wave and reconciliation phase, outstanding source-lineage bridges, current resource/depletion fences. Produced by risk/core. |
| `ActionConstraints` | Stable snapshot action ordinal, legal minimum bundles, maximum native order quantity, lot quantum, target endpoint/segment, component mode (`KNOWN` or a single opaque alternative), allocation/economics metadata and provenance key. |
| `PlanningMarketInputs` | Existing `PlanningJob` market fields plus owned `ActionConstraints`, owner/availability/hold/component revisions, factor vectors, exact friction metadata, and snapshot digest. The core fills parent/grant/risk/account/dispatch fields; the plant does not manufacture them. |
| `RefreshOutcome` | Published revision, per-recipe coverage, actual `WorkBudget` counts plus label/check counts, whether deterministic continuation remains, and reason counts. |
| `RevalidationOutcome` | Accept/reject, exact current replacement market rows if recomputed, changed dependency tokens, and reason; grants/reservations are not mutated by this function. |

Required operations:

| Signature | Contract |
|---|---|
| `compile(catalog, catalog_ref, effective_settings, support_selection, bounds) -> CompiledUniverse or ValidationError` | Cold, atomic, deterministic; no partially usable graph on failure. |
| `on_receiver(core_application, reducer_output, final_owner_state) -> PlantEffects` | Core only; synchronously withdraw before refresh/callbacks; reconcile final publication and nonallocating gates. |
| `on_holds(HoldOverlay) -> PlantEffects` | Core only; reject old/wrong-run revisions; immediately withdraw affected capacity and update locks. |
| `invalidate(scope, cause, core_seq) -> PlantEffects` | Nonallocating synchronous gate change plus bounded dirty marking. Applies even if snapshot publication fails. |
| `refresh(budget, continuation_key) -> RefreshOutcome` | Core only, deterministic bounded slices; input-change restart rules in §8. |
| `acquire_snapshot(selection) -> bounded owned handle or SNAPSHOT_POOL_EXHAUSTED` | Core broker only. No receiver scratch span escapes. Worker/API copies are pool-accounted. |
| `project_for_parent(snapshot, immutable_parent_context) -> PlanningMarketInputs or refusal` | Only admitted capabilities/actions and exact mandate progress; no authorization. |
| `revalidate(selected_actions, submitted_tokens, current_context) -> RevalidationOutcome` | Core only; check entire selected portfolio and its shared capacities/modes, not just each row independently. |
| `release_snapshot(handle)` | Generation-checked pool acknowledgement; stale/double release is a fault, not reclamation of a live job. |

Use existing `OwnedEnvelope`, `PoolHandle`, `Result<...,ValidationError>`, IDs, quantities, and clock/cause types at boundaries. New wrappers are additive local interfaces initially; a shared-schema change requires coordinated implementation/versioning. Do not silently add fields to existing on-wire `CandidateView`, `PlanningJob`, `Reservation` or ATJR records.

### 4.4 Shared-contract interpretation and coordination

`CandidateView.side` means **target aggressor side**: BUY consumes asks. `RecipeSource.side` is a source transaction side. `PrimitiveResourceKey.side` means **resting book side**: a BUY A source consumes A's SELL resource. This mapping must appear in the header comments and fixtures.

Unprojected plant records express native target completion: `target_quantum=q`, signed factor delta `sign(side)*q*a[target]`, and target-basis quantity `sign(side)*q`. For the executable parent-bound `CandidateView`, populate `delivered_exposure` as catalog `Exposure` coordinates in the approved parent basis, and `delivered_progress` as nonnegative progress **per legal bundle**. Initially only exact named-target mandates are projected; one matching-side bundle advances q target lots. Future approved substitution mappings recompute these fields from full factors. They must never sum calendar deltas to obtain progress zero. The sparse factor vector in the companion remains the authoritative multivariate quantity.

`CandidateView.predicted_friction` is an estimate per bundle excluding quantity-dependent fee nonlinearities; §6.5 defines its exact companion inputs. `maximum_bundles` is individual conservative residual capacity, not an additive promise across actions. The existing validator must still pass for every row offered to a planner; local checks additionally enforce the semantics in this document.

The shared-contract/execution owners must coordinate: these side/progress/friction interpretations; companion action constraints and opaque holds; capability/version fields missing from `BookViewRef`; any future factor-vector shared representation; and versioned journal/export additions. Existing enum numbers, schemas and fixture bytes remain unchanged by this specification. No new numeric registrations are assigned here.

## 5. Reference validation and legal recipe compilation

### 5.1 Admission sequence

1. Load the exact immutable bound bundle with existing loaders. Validate hashes, namespaces, unique identities, catalog epoch, calendars/lifecycle, source layout, quantity domains, positive multiplier/divisor, ticks/bounds, policies, anchors, and configured arithmetic magnitudes. Do not substitute the similarly named legacy or publisher catalog.
2. Resolve profile selection and scenario matching overrides by exact `MatchingPolicyId` and artifact identity. An algorithm letter is insufficient. Verify the native endpoint/segment/channel binding and selected owner allowlist for target, sources, and definition closure.
3. Intersect target `legal_recipes`, existing `RecipeSpec.side/direction`, profile `native_recipes`, allowed constructions, local support selection, and configured depth. Keep displayed eligibility separate; a non-displayed OUT can remain a permitted LAB native target. Every selected required recipe outside support is an admission error. An explicitly analytic partial selection records each omission.
4. Require exact current definition versions for every target/source and verified native fingerprints for required native instruments. Receiver-ready and engine-trading-ready gates remain external and independent. Static catalog `diagnostic_state=OPEN` or an eligibility bool never substitutes for a live verified definition and status.
5. Compile the exposure and quote/allocation proofs below for **all 13 recipes**, including IDs below 27. Compare generated results against the declared recipe and quote policy. Reject any inconsistent source, weight, side, quantity or anchor; do not repair a catalog silently.
6. Allocate dense internal instrument/recipe slots in serialized-ID/recipe-ID order, reverse adjacency for every definition/permission/source/target dependency, and static potential-origin conflict scopes. Slots are process-local indices, never serialized IDs.

The runtime gate is the conjunction of valid/live available inputs, OPEN state and order/implication permissions, matching definition/catalog/policy/capability versions, LAB profile permission, lifecycle before cutoff, supported allocation, legal grid/bundles, and unfenced source capacity. Eligibility `UNKNOWN` remains unknown for imported securities. The initial LAB profile uses its explicitly configured `lab_implied_eligibility`; it does not infer actual CME flags. In FUTURES_DISABLED, direct order permission may remain available while implication is disabled.

### 5.2 Exposure proof

Flatten each definition over dated leaf factors while preserving its declared leg/group order separately. For futures in the initial CL set, one leaf lot has one native-contract factor coordinate. Contract multiplier is used for valuation, not to change a signed contract ratio. General exposures may instead require approved economic-unit conversions; do not invent them from product names.

For target side sign `s=+1` BUY or `-1` SELL, positive source quantities `n[j]`, source signs `s[j]`, and declared quantum q, prove exactly:

```text
sum_j s[j] * n[j] * a[source[j]] = s * q * a[target].
```

Check native domain, integral quantities, per-source lot quantum, positive q divisible by the target lot quantum, maximum/minimum order constraints, definition closure, same segment/currency, and supported multiplier relationships. Quantities are native step counts; applying `QuantitySpec.step` is an explicit economic-unit conversion, not a second multiplication by the lot quantum.

Repeated same-side source occurrences can share an economic coefficient after exact addition, but keep their pricing contribution mapping and positive consumption. Do not net opposite source transactions. Initial declared recipes contain no opposite-use/self-source case; reject target self-support and unsupported opposing uses with `SELF_SUPPORT`/`OPPOSING_SOURCE_USE`. Existing catalog restrictions on repeated source *records* remain in force; the engine must still normalize repeated **primitive resources**, for example from multiplicity or future expanded DAGs.

### 5.3 Quote kernels and legality

For initial IN affine policies, normalize `Q=(c+sum(w[j]*P[j]))/D` from the catalog and verify every source identity and side. The initial IN constants are zero and weights are signed quantity ratios, including AQ's reversed signs. Do not infer this equality for EA or other broader families. All 13 selected recipes must resolve target and sources to the same owning incremental channel (the inspected CL fixture uses channel 1 / energy); refuse a different initial binding rather than applying an owner-local conflict fallback to cross-owner native sources.

For explicit source-book OUT policies in recipes 47–50, use their declared v2 affine policy. Recipe 7's `OUTRIGHT` policy is a **target quotation classification**, not an equation for its two sources. Derive `(P[R]+P[B])/2` by solving the validated strategy identity `R=2*A-B`; require its equal-multiplier/proportional economics, q=2, source sides and allocation policy to match the declaration. Record this as a compiled inverse kernel with the existing recipe/policy identity; do not invent a policy ID or evaluate an empty outright formula as zero.

Only invert a strategy affine policy when its relevant target weight is nonzero, side mapping is proved, and quantity/quotation/multiplier conversion and allocation are licensed. All other inversion requests fail `UNSUPPORTED_QUOTE_INVERSE`. No unrestricted search over algebraically equivalent payoff vectors is permitted.

Each derivation is acyclic even though the global IN/OUT instrument graph has cycles. Initial depth is `1+max(explicit input depth 0)=1`. A directly resting strategy book is a primitive input; its underlying exposure legs are not recursively consumed resources. Disseminated and local-derived rows are never recipe inputs in this increment.

### 5.4 Static change ownership

Leg ratios, multipliers, tick policy, quantity steps, anchor sets, holdings, effective scenario policies or quote/allocation definitions are immutable for a run. A material change withdraws the dependent component and old jobs immediately, then requires the reference owner's run/configuration/catalog barrier and fresh compilation. Same identity/version with changed economics is an integrity fault and quarantine, not a refresh. Repeated equivalent definitions update provenance without economic mutation.

Future additive option UDS follows the master’s affected-component fence/new-catalog-epoch exception only after receiver/reference support exists. A creation acknowledgement, symbol, or catalog entry alone never enables its recipes.

## 6. Exact financial and quantity rules

### 6.1 Numeric domains

Use the existing `Rational` operations and checked integer helpers. Convert `Price.coefficient` at the owning instrument's `PricingSpec.scale` to rational **whole quote units** exactly once. Use `QuantitySpec.step` explicitly when converting native steps to economic quantity. Money is fixed at 10^-8 currency units. No floating-point price, currency, exposure, quantity, comparison, or capacity is permitted.

Reduction, cross-cancellation, division, sign normalization, multiplication, addition, and scaled conversion must propagate representational overflow. No saturation, epsilon comparison, truncation-to-zero substitute for floor, or arbitrary precision fallback in production. Cold admission checks a conservative coefficient/price/quantity envelope; runtime failures still produce explicit scoped errors. Negative prices and zero prices are legal when within catalog bounds. Zero native source size is not a positive resource or an implicit delete.

Arithmetic semantic order is fixed: exact source conversions → legal integer quantities → quote/allocation identity → exact friction/value → display/limit rounding or refusal → explicit currency posting. Rounding an intermediate leg average or weighted contribution changes the identity and is prohibited.

### 6.2 IN and OUT price equations

In these equations `ask(X)`/`bid(X)` name X's resting SELL/BUY price; candidate BUY/SELL names the arriving target. A source BUY consumes ask, a source SELL consumes bid. For several lots at distinct levels, replace each repeated occurrence by its actual weighted source slice (§7).

For `S=A-B`:

```text
ask(S) = ask(A) - bid(B)             bid(S) = bid(A) - ask(B)
ask(A) = ask(S) + ask(B)             bid(A) = bid(S) + bid(B)
ask(B) = ask(A) - bid(S)             bid(B) = bid(A) - ask(S)
```

SD uses its declared signs, which are the same in this LAB catalog. AQ is `-A+B`: its BUY requires A bid and B ask, and its quote is `-bid(A)+ask(B)`. Do not infer AQ's signs from an SP family shortcut.

For `F=A-2*B+C`, IN BUY is `ask(A)-2*bid(B)+ask(C)`. For `Cnd=A-B-C+D`, IN BUY is `ask(A)-bid(B)-bid(C)+ask(D)`. For `R=2*A-B`, IN BUY is `2*ask(A)-bid(B)`, and BUY A OUT consumes one R ask plus one B ask, delivering two A with theoretical per-A quote `(ask(R)+ask(B))/2`. These equations describe target **quote** per target contract, while all source quantities remain integers.

A generalized source label with requirement n and slice quantities `k[l]` uses `Pbar=sum(k[l]*P[l])/n`. In `Q=(c+sum(w[j]*Pbar[j]))/D`, w is the quoted coefficient, not an instruction to consume w lots. In initial proportional IN kernels, `w=sign*n`; in the ratio OUT inverse, D=2 while consumption is one R and one B. The average is valuation only; retain each source slice and its own limit for allocation/provenance.

### 6.3 Allocation and multiplier rules

Initial IN recipes consume outright levels. The allocation witness preserves each consumed native lot at its exact source price. A split B leg remains two economic lots/prices, never a rounded synthetic single fill. The quote identity is checked from those slices, and the delivered target leg vector must equal the declared target quantum. Resting-source price limits are inclusive: a source BUY transaction consumes a resting seller, whose fill must be >= its ask limit; a source SELL consumes a resting buyer, whose fill must be <= its bid limit. Equality holds for the basic source-preserving constructions. The arriving target's own BUY maximum/SELL minimum is checked independently. No resting source may be made worse to create a target quote.

For initial OUT with a directly resting strategy source, preserve the known outright source prices and solve the strategy identity for the target leg. Example: one R at 42 and one B at 98 imply two A at 70; `(2*70)-98=42`. The two A may share that exact allocated price only if allowed by the target policy, scale, bounds, and grid. Full matched participants must balance by dated factor; target exposure and source resource usage are separate checks.

A direct strategy source is one primitive MBP resource. Its decomposition is an economic allocation witness, not consumption of the displayed outright books underlying its payoff. For OUT prediction, allocate the **actual strategy-source quote** jointly with the known outright sources, rather than using an independent last-leg anchor allocation that breaks their limits. No leg posting generated by a predicted witness enters the ledger.

Direct outright candidate pricing uses the native level. For initial direct `SIGNED_LEGS` strategies, the common-reference scalar value can be computed from their proportional quote identity (proved below); optional predicted leg prices use the declared existing anchor hierarchy: latest applicable canonical public trade, otherwise a valid noncrossed explicit midpoint, otherwise the catalog frozen reference, selected in that order at the snapshot's core cut. Freeze chosen anchors in the witness. Last trades come only from receiver `CanonicalTrade`, not hidden simulator state, future scenarios, or recovery-fabricated history. A correction or lost benchmark coverage can invalidate a trade anchor; use the next declared fallback. No default per-instrument tick-age expiry is invented. If exact allocation violates private scale/bounds/grid and no exception applies, mark that prediction unsupported; do not snap individual leg allocations. The exact scalar friction for the initial proportional strategy is anchor-independent and remains available. Actual private allocations can differ from this public prediction and are validated by ledger/risk.

For a general affine target, weights, contract ratios, currency conversion, multiplier and allocation must all be applied independently. A scalar shortcut is allowed only after proving for every leg i that `ratio[i]*multiplier[i]=K*weight[i]/D` in one currency. Then `sum_i ratio[i]*multiplier[i]*P[i]=K*(Q-c/D)`. Initial CL signed-affine strategies have K=1000 and c=0. Otherwise value is evaluated from actual allocated leaf quantities/prices; unavailable conversion/allocation returns an explicit unsupported result. Equal product names or equal numerical quotes are no proof.

Extension constraints are already decided: average strip quote is `sum(P)/N` with one contract per maturity; its equal-multiplier scalar K is **N*M**, not M. Direct SA assigns the quoted average to each leg under `SA_DIRECT`; FS uses its frozen-settlement allocation; implied SA/FS preserves actual consumed source economics and any reporting average is nonposting. For `E=3*A-2*B-C` with quote `A-B-C`, source quantity is `(3,2,1)` while quote weights are `(1,-1,-1)`; no single K exists, so general OUT/value requires its own policy. Settlement-relative c is in the numerator and must not be added after division. These rules do not mark the deferred families executable in this increment.

### 6.4 Display, executable price, limit and private precision

Keep distinct fields for exact theoretical quote, outward displayed estimate, legal native target order limit, predicted economic allocation prices, exact friction, and actual reported execution prices.

Use `displayed_tick(theory, target.bands, target_aggressor_side)`: BUY ask rounds by mathematical ceiling; SELL bid by mathematical floor. Tick bands are half-open with explicit origins; use the destination band's legal grid at a boundary. Buy maximum user guards use `guard_tick(...,BUY)` to snap **down**; sell minimum guards snap **up**. An explicit submitted order limit must already satisfy `order_entry_tick` and price bounds; it is never silently repaired. Check the displayed/limit coefficient fits the target scale exactly.

Direct/disseminated native MBP levels already have validated native prices. Their displayed and limit values equal the observed native level. Initial local IN and ordinary calendar OUT grid-exact values similarly use theory as limit. **For recipe 7, if theory differs from the legal outward tick, do not claim an executable allocation.** Publish an analytical diagnostic with the rounded display estimate and `OFF_GRID_OUT_ALLOCATION_UNSUPPORTED`; omit it from planner actions. Do not round two target lots separately to make them fit, silently give the strategy source a different price, or use private off-tick permission from an unrelated strategy. Grid-exact ratio OUT remains supported.

This conservative initial refusal is necessary because the selected target policy has no private off-tick exception and this increment does not implement a rule for redistributing OUT rounding improvement. Broader OUT execution must implement the target-owned/recipe-owned catalog policy, including the existing mixed-tick source-improvement fixtures where applicable; that work must validate source limits, source grids, target price, exact conservation and native matching parity. A legal display or native limit alone is not an allocation proof. The documented CME crack-spread rounding behavior is not generalized to the synthetic ratio automatically.

If rounding leaves the supported price domain, the candidate is unavailable (`PRICE_DOMAIN`), not clipped to the boundary. Private `AllocatedPrice` uses exact rationals and the applicable policy's `private_scale`; only an explicitly applicable `allow_private_off_tick` policy may bypass an outright order-entry grid. Posting and nonposting prices must stay tagged separately.

### 6.5 Friction, fees, progress and postings

For a parent with frozen admission reference vector `Pref`, predicted price friction in currency c per bundle is:

```text
price_friction[c] = sum_l signed_target_leaf_lots[l] * multiplier[l]
                              * (allocated_price[l] - Pref[l]).
```

Signed lots include target side and actual contract multiplicities; per-lot slices remain distinct. SELL at a better price produces negative friction. For initial proportional direct CL strategies this equals `sign(side)*q*1000*(Q-Qref)` with the appropriately derived Qref. For ratio OUT it uses q=2 A, not one bundle or one R contract. Raw displayed quote is never universally treated as cash.

Retain exact `ExactSettlement` friction inputs and per-currency values in the companion record. `CandidateView.predicted_friction` is the single initial USD price-friction estimate rounded by **ceiling** to the 10^-8 Money grid when exact conversion is impossible; ceiling is conservative even for negative costs. The companion flags any such projection. No rounded estimate may be used for an exact feasibility proof. If a future candidate has incomparable currencies without an approved conversion, refuse parent projection.

Fees use the native **target contract quantity** `q*x`, not bundle count or the number of economic leaf postings. The initial corpus fee policy 1 charges cumulative USD 1 per target contract, cent posting, nearest/ties-to-even, minimum zero. General minimum/cumulative fees are nonlinear across order quantities: the future planner/risk computes the exact total under `FeePolicy`, using a conservative reservation bound; it must not multiply a per-bundle minimum repeatedly. The `friction_policy` descriptor is an internal versioned calculation name and refers to these exact inputs. Actual fees are incremental differences of cumulative charges from private reports.

Mandate mapping is core-owned. Named listed-strategy completion counts target lots even when its signed leg sum is zero; closing requires the held named instrument; exposure substitution requires an approved basis with `g(d)=1`. Future parent binding must reject reverse/negative-progress or nonparallel substitutes unless its declared scenario/tolerance policy explicitly permits them. Positions, currency quantities and scenario risk remain authoritative independently of scalar progress.

The inspected v2 corpus pins `FEES_ONLY_NO_SETTLEMENT_V1` for futures cash, `ECONOMIC_REVERSAL_PAUSE_V1` for corrections, and `RETAIN_CUMULATIVE_CHARGES_V1` for correction fees. Friction or futures notional must **not** be posted as cash merely because it was calculated. Ledger ownership applies complete `NativeEconomicGroup`/execution lineage under those policies, counts strategy summaries and canonical legs once, and treats reporting views as nonposting. The plant cannot modify balances or parent confirmed progress.

### 6.6 Worked exact-arithmetic examples

Each example is a constructed test input within the LAB grids, not a market observation or test result. Assume valid definitions, OPEN permission, live owners, noncrossed surrounding markets, no holds, enough omitted counterpart depth to avoid a locked combined quote, and the stated source quantities.

**Calendar:** A ask 100 for 5 and B bid 98.20 for 3 give SP BUY quote 1.80, quantum one, capacity three bundles. Keys are A/explicit/**SELL**/100/lineage and B/explicit/**BUY**/98.20/lineage. The delivered vector is `(1,-1)` per bundle. Against reference legs 99 and 98, price friction is `1000*((100-99)-(98.20-98))=800 USD` per SP; fee adds 1 USD per target lot. Neither the 1.80 displayed spread nor 1800 USD is the common-reference friction.

**Butterfly with split B:** A ask 100, C ask 97, B bids one at 98.20 and three at 98.10. The best two-B bundle consumes one at each level and quotes `100-98.20-98.10+97=0.70`. It has separate B keys and capacity one. Another bundle consumes two B at 98.10 and quotes 0.80, capacity one. They can jointly consume B `(1 at 98.20,3 at 98.10)` for two BF if A/C allow it. A hypothetical two-at-98.20 tuple is invalid, charged as examined, and must not stop enumeration. A fictitious average B level 98.15 must never become a primitive resource.

**Ratio IN and OUT:** Two A asks at 70 and one B bid at 98 give R ask 42. Separately, R ask 42 for 3 and B ask 98 for 2 give BUY A OUT `(42+98)/2=70`, q=2, two available bundles, four delivered A. Requesting three A can use only one such bundle plus a separately feasible one-A action, or leave residual one. It cannot consume 1.5 R, deliver four against a three-lot grant, or round a two-lot bundle to one. Price-friction quantities and the USD 1/contract fee both use delivered A quantity: two bundles incur USD 4 target fees, not USD 2.

**Off-grid ratio OUT:** R ask 42.01 and B ask 98.02 imply `140.03/2=70.015`. The displayed BUY estimate is 70.02; q remains two. This increment publishes an analytical result and zero executable bundles under `OFF_GRID_OUT_ALLOCATION_UNSUPPORTED`. It does not claim that retaining source quotes and posting two A at 70.02 conserves economics.

**Negative rounding:** theoretical ask -1.005 on a 0.01 grid displays -1.00; theoretical bid -1.005 displays -1.01. A BUY maximum guard -1.005 snaps to -1.01; a SELL minimum guard snaps to -1.00. Display and guard rounding have different purposes. If an executable allocation cannot support the rounded quote, it stays analytical.

**Repeated resources:** a future expanded derivation uses three lots of key r and another branch uses two lots of the same r. Normalize to five lots per bundle; b[r]=11 gives capacity two. Do not use `min(floor(11/3),floor(11/2))=3`, and do not erase consumption because exposure later cancels. This is a resource-utility vector, not permission to add an undeclared derivation.

**Deferred average/value vector:** three strip source prices 70, 71, 72 yield average quote 71 and quantity vector `(1,1,1)`. At M=1000 the economic notional expression is 213000, and K=3000 times quote, not 71000. Direct SA prices each leg at 71 under its policy; source-preserving implied allocation keeps 70/71/72. Neither is an instruction to post futures notional as cash.

## 7. Primitive resources, capacity, and valuation algorithm

### 7.1 Resource identity and provenance

Reuse existing `PrimitiveResourceKey`:

```text
(InstrumentId, known_source_domain, resting Side, Price, lineage_epoch)
```

The initial known-source domain maps explicitly to existing `BookDomain::explicit_book` (numeric value 1) under the shared contract interpretation. It is not a feed path, market segment, order ID or newly registered domain. If additional known domains are introduced, coordinate their mapping with shared-contract consumers first. Disseminated implied and local-derived labels must never be relabeled as explicit leaves.

Every key is qualified externally by run/catalog/owner binding. Price retains its own instrument and scaled coefficient. Rank, book view version, observed quantity, quote timestamp, and physical A/B path are **not** resource identity. A rank shift preserves the key. A same-lineage delete/recreate at the same price preserves the reconciliation identity. A recovery/reset retires the old lineage; a new lineage does not cancel old holds (§9).

`ResourceVersion` carries this key, existing `BookViewRef`, and conservative available native quantity. Preserve the unadjusted receiver quantity in companion diagnostics; the `available` supplied to the planner is **residual after known holds**, at the stamped hold revision. Never subtract the same holds again inside planning. Revalidation uses the raw current quantity and current total holds and checks the selected portfolio once.

Provenance must retain target/native domain, recipe path/version, definitions/native fingerprints, quote/allocation/profile versions, primitive slices and their multiplicities, owner cuts/lineage/domain versions, permission and capability stamps, hold/component revisions, coverage, source events and actual observed cause links. A direct candidate's primitive origin is its target level. A local candidate's origins are its explicit source levels. A disseminated candidate's observed level is known but its originating resting resources are opaque. No simulator resting-order handle, synthetic hidden order ID, or future event may enter the plant.

The three candidate projections are concrete:

| Kind | Shared candidate fields | Capacity/quotation contract |
|---|---|---|
| Direct | `kind=direct`, `opaque_origins=false`, recipe/version absent, depth 0; one explicit target-level primitive consumption equal to the target lot quantum; target explicit view in `sources`. | One record per searched native level/side; theoretical/display/limit equal that level; q is target lot quantum, with target minimum/maximum constraints in the companion. |
| Disseminated implied | `kind=disseminated_implied`, `opaque_origins=true`, recipe/version absent, depth 0; empty primitive consumption; actual target disseminated view in `sources`. | q is target lot quantum; maximum bundles is observed native quantity divided by q and capped by native order maximum; component lock/opaque mode may reduce action eligibility to zero. Depth0 means no client composition, not exchange generation zero. Target price/value policy is known, originating allocations are explicitly unknown. |
| Local derived | `kind=local_derived`, `opaque_origins=false`, declared recipe/version present, depth 1; exact positive source-level consumption; all explicit source views in `sources`. | q is declared recipe quantum; capacity is the joint source minimum in §7.2; exact kernel/allocation witness and target gates are mandatory. Target definition/permission/native cross dependencies are additional companion stamps, never omitted because `sources` lists only consumed books. |

Policy version is nonzero and resolves to the frozen compiled financial-settings revision; evidence/profile references come from actual admitted artifacts. Actionability class and current eligibility are populated under §8.1. Direct/opaque target-allocation predictions may be incomplete because native origins are unknown, but initial proportional target quote/value remains exact; their records explicitly distinguish this from a source-preserving local witness. Final allocated prices always come from qualified private reports.

A normalized strategy view exposes these tagged alternatives and coverage separately. At each target/side it may display the best eligible legal price and the **maximum individual native target quantity** `max(q[d]*maximum_bundles[d])` among equal-price alternatives as a conservative indicative size, with an `ALTERNATIVE_CAPACITY` label and the underlying rows. It must not sum direct, opaque and local capacities, or sum overlapping local rows into a new MBP level. The planner consumes alternatives/resources, not this display size. No local aggregate is fed back into receiver books or used as an additional primitive source.

### 7.2 Capacity and integer bundle domains

For each primitive key r let `B[r]` be the current raw MBP native steps and `H[r]` all current known-source holds. If `B-H<0`, residual capacity is zero **and a depletion-deficit reason is retained**; this is not authority to reduce H. Component locks may make all new-wave capacity unavailable even when residual is positive.

For normalized positive consumption c per bundle:

```text
b[r] = max(0, B[r] - H[r])
individual_bundle_cap = min_r floor(b[r] / c[d,r])
native_child_cap = floor(target.maximum_native_order_steps / q[d])
maximum_bundles = min(individual_bundle_cap, native_child_cap)
minimum_positive_bundles = ceil(target.minimum_native_order_steps / q[d])
selected target quantity = q[d] * integer_bundle_count.
```

Apply target lot quantum and source slice divisibility in native steps before these operations. A single chosen action's zero count is always a no-action option; any positive count must meet its declared minimum. A capacity below the positive minimum produces no executable action. MBP aggregate quantities can exceed a per-order maximum; do not reject the public book for that reason. Limit child quantity at projection/revalidation instead. All products/sums are checked.

For a selected known-origin portfolio:

```text
sum_d c[d,r] * x[d] + H[r] <= B[r]  for every primitive r.
```

Individual maximums cannot be summed when resources overlap. Direct A ask and an OUT path involving a directly resting spread may have different predicted resources, but possible native origin choice still requires component serialization. There is no reservation during discovery; only core/risk reserves an accepted entire portfolio.

### 7.3 Basic split-level enumeration

For each recipe source requirement n, construct its ordered retained explicit level list from the frozen generation and correct resting side. Search the first `min(configured_search_depth, retained_count)` levels. For n=1, each positive eligible level produces one label. For n>1, enumerate bounded integer count vectors `(k[0],...,k[L-1])`, with nonnegative counts in legal source lot steps, `sum(k)=n`, and each k <= residual capacity at that level. Enumerate count vectors directly; do not enumerate and deduplicate permutations of individual lots. A label contains exact cost/quote contribution and every positive primitive slice. There is no averaging of capacity.

Canonical ordering of a source's labels is side-adjusted exact contribution to the target quote, followed by lexicographic normalized primitive consumptions. For initial kernels this ordering is monotone; negative coefficients use the appropriate source side and contribution sign. Exhaustive enumeration remains correct regardless of the price ordering.

Enumerate the small recipe's Cartesian product in deterministic mixed-radix tuple order after sorting the labels. For every tuple, including rejected tuples:

1. Charge one tuple examination and the actual sparse/numeric work.
2. Merge all positive primitive consumptions with checked addition. Implement the hot-path normalization in `resource_model.cpp` over preallocated spans/fixed scratch, preserving the exact sort/add/domain-check semantics of existing `normalize_resources`. The current vector-returning helper may allocate, so use it only at cold/reference boundaries, not once per live tuple. Aggregate repeated keys before testing residual capacity. If temporary duplicate rows could exceed 64, accumulate in the bounded keyed scratch table first; never silently truncate rows or pass an oversized vector to the existing helper.
3. Recheck exact exposure, target q, source/target definition tokens, state/permissions, source/target crossed gate, policy application, and complete source stamps. A label stale during a later slice invalidates the whole pending recipe, not only that tuple.
4. Evaluate exact quote from actual split prices, allocation witness, source-limit inequalities, target/private precision, and source/domain resource limits. Compute individual capacity. Invalid tuples do not terminate the loop; another origin may be legal.
5. Canonicalize the candidate by target/side, q, exact quote and limit, normalized consumption vector, allocation/witness economics, profile/actionability, and recipe/policy semantics. Merge truly equivalent duplicates by keeping one deterministic representative plus all bounded provenance alternatives; **do not add their capacities**. Distinct policies or source vectors remain separate even at identical prices.
6. Retain each feasible origin alternative while within candidate and byte bounds. Sort published actions by target ID, side, side-adjusted exact quote, exact friction, normalized resource vector, recipe ID/version, and deterministic tuple ordinal. Never use hash-container iteration or pointer addresses as a tie breaker.

When every tuple is exhausted, commit this recipe's full new rows and coverage atomically. Before then, none of its pre-change local rows is actionable. Partial completed **other recipes** may be published with aggregate PARTIAL coverage. A later continuation continues the pending tuple cursor only if all frozen dependency tokens still match.

Initial source multiplicity is at most two and there are at most four source instruments per recipe; five searched levels yield at most 15 labels for a two-lot source, 375 tuples for BF and 625 for CF. The actual tuple bound is computed from admitted counts/capacity; malformed changes cannot cause unbounded enumeration. These are topology calculations, not measured runtimes.

No price-only dominance/truncation is used initially: retain all feasible tuples up to the stated bounds. If a byte/candidate limit prevents retaining the full output, publish a deterministic retained prefix **only at that recipe's completed boundary**, mark its coverage PARTIAL and name `CANDIDATE_LIMIT`/`BYTE_LIMIT`. Never call it optimal or complete. A feasible retained row remains usable if its own inputs are current. Missing output after a budget cutoff means unknown coverage, not no liquidity.

### 7.4 Future depth-two and scalable search requirements

The extension must compile finite acyclic derivation instances, not run unrestricted IN/OUT closure. Replacing source requirement n by a child with quantum qchild scales the outer bundle by `qchild/gcd(n,qchild)`; use a checked LCM over all substitutions, then multiply all source consumption and target quantum consistently. A sub-bundle is never fractional. Flatten and sum repeated leaf resources even when they arise through multiple child paths. Reject a derivation that depends on its own target or a descendant needed to support its own price, or exceeds 32 sources/64 resources/depth two. Preserve repeated multiplicity; topology deduplication cannot net opposing consumption.

Large monotone affine instances may use the master's k-best heap of immutable label-index tuples. Charge label construction, invalid tuples, visited tests, neighbor pushes, tuple storage and sparse/allocation work. Popping K valid candidates does not prove maximum capacity; retain origin-diverse alternatives and use only a proved resource/risk-aware dominance rule. A nonlinear kernel lacking a monotonicity proof uses a separately bounded exhaustive algorithm for its admitted small universe or is rejected. No claim of `5^26` exhaustive traversal is acceptable.

For m label dimensions, direct enumeration is proportional to their size product; per-candidate sparse work is additional. Heap examination of B tuples has approximately `O(B*m*log(B*m))` queue operations and full-tuple construction/storage can require `O(B*m^2)` work and `O(B*m^2)` index storage. These are charged against actual budgets. The engine and independent simulator must not share candidate-search code or identical client cutoffs.

## 8. State dimensions, invalidation, and deterministic publication

### 8.1 Orthogonal availability checks

All these dimensions must survive projection independently:

| Dimension | Required behavior |
|---|---|
| Receiver validity | Only VALID input is actionable; STALE/INVALID remains diagnostic. |
| Synchronization | Only LIVE owner/input is actionable. GAP_DETECTED, SNAPSHOT_PENDING, APPLYING_SUCCESSORS, FAILED and UNSYNCHRONIZED are unavailable. |
| Current owner gate | Consult the current core-owned availability stamp; old immutable embedded availability cannot authorize use. |
| Definition/reference | Exact catalog/config/hash, definition/fingerprint, quote/allocation/effective-policy versions and lifecycle must agree. Missing definition is not a zero-price instrument. |
| Trading state | OPEN and order permission are required for native target execution; source implication/order permissions and target implication permission are additionally required for local construction. A valid HALTED/CLOSED book stays visible and nontradable. |
| Eligibility/profile | Enforce live definition eligibility and selected LAB construction/native depth separately from displayed eligibility and client depth. UNKNOWN imported eligibility is not enabled. |
| Crossed/locked | Preserve source domain flags and the plant's combined quote flags; use the explicit refusal rule below. |
| Side depth | Empty with proved known tail, retained prefix with unknown tail, and unpublished implied domain are distinct. Unknown depth is not zero. |
| Computation coverage | COMPLETE, PARTIAL or UNAVAILABLE in a named/hash-bound universe, independently of book validity. |
| Outstanding commitments | Current hold revision, component lock/mode and public reconciliation gates must permit a new wave. |

An executable direct candidate does not require local recipe support, but does require target/native permission, supported target economics, and component availability. An opaque disseminated candidate requires a live supported native target/profile and known quantity; unknown origins are handled by §9, not filled with fabricated leaves. `Actionability::lab_native` identifies a configured class, not current eligibility. Use `native_verified` only for independently established exact exchange capability; this increment does not assign it to imported data by inference. Analytical-only rows cannot enter planner actions or child authorization.

### 8.2 Crossed quote policy

The receiver currently flags same-domain bid >= ask, so locked prices are included. Preserve both explicit and implied flags exactly; never delete a level or move a price to remove a flag. Compute a separate plant combined envelope from present valid/permission-eligible explicit and disseminated quotes, then completed numerically eligible local rows, without adding their quantities. If its best bid >= best ask, mark that target `COMBINED_CROSSED` and withhold all new native actions for that target under the initial conservative policy. Local rows remain analytical diagnostics with their original kind and origin.

For source selection, an explicit crossed/locked domain or a crossed native explicit/disseminated envelope blocks its use as a local source. Compute candidate values first, then target combined gates in one staged publication; do not iteratively remove local rows until an artificial uncrossed equilibrium appears. Initial recipes have no local inputs, so there is no recursive price/eligibility fixed point. A source cross withdrawal dirties all recipes depending on that source; a target-only cross changes eligibility without changing primitive identity.

This is a LAB safety policy from the receiver's default downstream contract. It does not claim crossed implied quotes can never execute on CME. A future less conservative policy requires explicit matching/allocation tests and a versioned capability. Missing/suppressed implied sides do not prove absence of executable native paths.

### 8.3 Dirty-state reducer

Per recipe, use internal states `DISABLED`, `UNAVAILABLE_INPUT`, `DIRTY`, `REFRESHING`, `READY_COMPLETE`, `READY_PARTIAL`, `FAULTED`. These are new local states, not renumberings of shared enums. Store a monotone dependency revision and frozen refresh token. Reverse dependencies include source levels **and source/target states, definitions, policies, permissions, lifecycle, anchors used for economics, holds and lineage**.

| Trigger | Immediate transition before callbacks | Refresh/publication |
|---|---|---|
| Startup / no coherent baseline | UNAVAILABLE_INPUT; no actions | Wait for all required source/target definitions and receiver gates. |
| Price/quantity insert/change/delete/clear, including a worse retained level | Invalidate affected candidates and jobs; DIRTY | Rebuild labels/capacity from final immutable generation. Quantity-only updates may optimize capacity, but recompute newly feasible/previously invalid labels too. |
| Status/permission/eligibility closes or cutoff expires | UNAVAILABLE_INPUT; gate new authorization | Preserve diagnostics; no refresh can grant permission. A lifecycle timer is ordered/journaled by core. |
| Reopen/permission restoration | DIRTY if data remains VALID/LIVE; otherwise UNAVAILABLE_INPUT | Fresh evaluation before local actions. OPEN alone repairs neither depth nor holds. |
| Gap/ingress fault/unknown material/definition quarantine | UNAVAILABLE_INPUT in affected reverse closure; cancel pending refresh tokens | Follow receiver recovery. No stale row reuse during the A/B repair window. |
| Receiver availability-only change or nonallocating fence | Same withdrawal as above, even at unchanged cut | Restore only after current gates and fresh dependency stamps pass. |
| Recovery/new owner epoch/lineage | Retire affected resource versions; UNAVAILABLE_INPUT; retain old-lineage holds/locks | Rebuild from coherent final installation; exact snapshot evidence and risk reconciliation decide release. |
| Material static definition/policy/config change | FAULTED/quarantine pending barrier; invalidate all old jobs | New compiled universe and configuration/catalog identities; no in-place reinterpretation. |
| Hold acquisition/increase/component lock | Immediately withdraw affected executable capacity | Recompute residual labels/capacities; no price change needed. |
| Hold release/rebase with valid proof | DIRTY; increment hold/component revisions | Newly free capacity appears only in fresh publication. |
| Public trade-only event | Advance observed cut/provenance; update applicable anchor/benchmark state | No MBP quantity mutation. Reprice only candidates dependent on a changed anchor, or reconciliation coverage. |
| Equivalent definition / unrelated owner event | Retain numeric rows if all dependency tokens unchanged | Advance composite core cut/provenance only as needed. |
| Work/retention/publication exhaustion | Dirty rows stay unavailable; independent ready/direct rows remain usable if gates pass | Mark coverage PARTIAL/UNAVAILABLE, record exact bound, continue/retry fairly. |
| Numeric/invariant error | FAULTED affected recipe/component; no invalid row publication | Structured fault; static corruption/global ownership failure stops new admission. |

Invalidation is synchronous and bounded by admitted graph size; recomputation is budgeted. Publication failure cannot suppress an availability withdrawal: a preallocated scalar/bitset fence makes the component unavailable even if all snapshot slots are leased. Parent/job invalidation notifications follow the same core application before callbacks or proposal acceptance.

When a source changes during refresh, discard **all** provisional rows for that recipe, advance its dependency revision, release its temporary labels, and restart from latest inputs when scheduled. Never mix pre-change and post-change tuple labels. Coalesce multiple pending dirty events to the latest revision; do not append an unbounded refresh job per tick. Unaffected recipes retain their numerical versions. A trade-only channel cut is not automatically a different resource capacity.

### 8.4 Coverage and version rules

The universe digest includes run/config/catalog/settings and support-selection identities, target/side/recipe set, searched depth, composition depth, financial/cross policies and retention algorithm version. Hash canonical field encoding, never native struct padding. Dynamic source/hold tokens belong in the snapshot/input digest, not in a misleading stable “full market” universe label.

For new internal decision digests, pin canonicalization as follows: SHA-256 of UTF-8 `ATLAS_TICKER_CANONICAL_V1` followed by one LF byte and the canonical JSON value. Object keys are lexicographically sorted UTF-8 bytes; arrays use the explicit sorted/declared orders in this document; no insignificant whitespace or trailing LF is added. Signed/unsigned integers and scaled coefficients are canonical decimal **strings** without leading zeros; reduced rationals are objects with string keys/values `d` and `n`, positive denominator; IDs/hashes use existing lowercase encodings; enums use their stable symbolic names; booleans are JSON booleans and absence is JSON null. Strings preserve original Unicode without normalization, encode non-control characters directly in UTF-8, escape quote/backslash, and encode U+0000–001F with lowercase `\u00xx` escapes. Include all decision-relevant fields in the corresponding type tables: the universe projection includes static reference/profile/support/policy/bound fields, while the input/output projections additionally include ordered owner/view/hold/component/anchor tokens, resources, actions, witnesses, eligibility, work/coverage and provenance references. Exclude the digest field itself, heap addresses/pool storage locations, wall-clock processing durations, and presentation text; retained clock inputs that determine deadlines/lifecycle remain decision fields. A named projection version fixes the field set; additions change that version and its universe identity. Continue using existing exact-byte artifact hashes for original catalog/config files; this internal projection is not a substitute for those identities or a new registered wire schema.

`CoverageRecord.scope` must state the domain, for example selected 13 recipes at depth one and first five explicit levels, with exclusions/partial reasons. COMPLETE means every admitted tuple was evaluated and all feasible distinct rows retained **within that stated searched universe**. It does not promise full-depth, deeper, broader-family, or exchange-global completeness. Keep receiver side knowledge separately: a fully searched five-level prefix can be COMPLETE in the searched universe while the underlying book tail is unknown. An empty result is proved empty only in that universe with complete valid inputs and completed evaluation.

A recipe not yet refreshed after invalidation is UNAVAILABLE. Completed current recipes plus pending ones yield aggregate PARTIAL. Bounds with a completed retained subset yield READY_PARTIAL. Report examined tuple/label counts, retained/rejected counts, and exact remaining work when known. If remaining work cannot be counted within the budget, set existing `remaining` to a documented **lower bound**, include `REMAINING_UNKNOWN`, and expose `remaining_is_exact=false` in the companion; zero must not be read as exhaustion in that case.

Revalidation compares run/boot/config/catalog hashes, parent/grant versions supplied by core, capability/profile/policy revisions, availability and component/hold revisions, target/source definitions, owner epochs/lineages, resource keys and all price/quantity constraints. Equal domain versions and unchanged gates/holds are a fast path. A newer owner cut or generation can be accepted only by exact re-evaluation of every selected action and shared-resource sum at the current coherent cut; never accept merely because quantities are larger. Core recomputation may replace stamps/capacity and improves neither a user's guard nor quantity without explicit proposal revalidation. A changed lineage/catalog/permission token always rejects the old job rather than rewriting its identity.

All generated revisions/IDs stop on overflow; they never wrap. Required receiver per-domain counter-wrap guards/qualification belong to the receiver owner. The adapter rejects zero/nonmonotone or unrepresentable tokens and fences the owner if they appear.

## 9. Opaque conflicts, holds, and public depletion/recovery fences

### 9.1 Conflict components and native origin uncertainty

Conflict components express **possible shared liquidity**, not correlated exposure factors. Build an undirected potential-origin graph from the admitted native target/source universe, including instruments whose native target can consume those resources. Join direct and known-origin local alternatives with any opaque implied alternatives that could use them. Price levels and sides remain primitive resources; the conflict graph conservatively spans their possible replacement levels so a rank/price update cannot split an unresolved wave away from its hold.

The client 13-recipe list is not proof of the simulator's complete native source universe. The initial integration therefore uses **one conservative liquidity component per owning incremental channel**, including all native targets in that owner, unless an authoritative complete capability declaration proves smaller origin components. This is an explicit overapproximation of unknown overlap, recorded as `ORIGIN_SCOPE_OWNER_FALLBACK`; it is not a claim that all instruments on a channel actually share resources. Same-factor instruments on independent proven-disjoint native universes need not conflict. Independent owners/segments continue concurrently. A future finer partition must cover every native path, including undisplayed and client-unsupported paths, and must preserve old outstanding locks if components merge or split.

Generate valid `ConflictId` values only from the actual assigned producer prefix and monotone run-local counter, in deterministic component order; journal the assignment and canonical member digest. No ID value is specified or registered by this document. A topology revision qualifies every component. Catalog/owner changes cannot cause an old lock to disappear by assigning a new ID.

A wave may select either:

* a feasible portfolio of **known-origin** direct/local actions, subject to shared-resource sums; or
* **one** opaque disseminated candidate in that component, capped by its observed aggregate quantity.

It may not add the opaque quantity to any known-origin portfolio or sum several opaque levels/candidates in that component in the initial mode. This sacrifices depth conservatively. Extending to a proved opaque prefix requires a separate bounded mode with explicit aggregate constraints. A disseminated candidate has `opaque_origins=true`, empty `consumption`, its real native source view and the component mode in `ActionConstraints`; it never gets fictitious underlying resources.

Do not force an opaque component hold into existing `SourceHold` by fabricating a `PrimitiveResourceKey`. `HoldOverlay` has a separate component-lock row `(ConflictId, topology_revision, WaveId, ReservationId, mode, phase)`. The future reservation integration must maintain this companion together with existing known `SourceHold` rows in the same core transaction. Any shared reservation schema extension is coordinated, additive work.

### 9.2 Reservation and hold lifecycle

Only core/risk changes these phases. The plant consumes the committed result in application order.

| Phase / trigger | Required hold and gate behavior |
|---|---|
| Proposal, before reservation | No state mutation; revalidate all actions, modes and capacities at one core cut. |
| `RESERVED` | Acquire entire selected known-resource quantities plus component lock(s), or the opaque component mode lock, all-or-nothing with financial risk reservation. Increment hold revision. One unresolved wave per parent **and** per conflict component across parents. |
| Definitively unsent authorization revoked | Release only after dispatch ownership/send cursor proves no bytes could have started, following core/IO fence acknowledgement. Plant refreshes capacity from the resulting overlay. |
| Sending / working / partial / cancel requested / uncertain | Keep full conservative source holds and locks. Partial writes or unknown execution certainty retain maximum still-fillable quantity. A request, elapsed timeout, disconnect, or optimistic leaves estimate releases nothing. |
| Private terminal, certainty resolved, any economic fill | Enter `PRIVATE_RESOLVED_PUBLIC_PENDING`; retain the wave's entire original predicted source hold set and component locks until public proof. Keeping the full set rather than partially shrinking it is the initial conservative choice. |
| All children definitively terminal with zero fills/economic effects | May release without a public depletion fence only when the session/ledger contract proves no source mutation/effect is pending. Otherwise remain pending and request reconciliation. |
| Full private and public proof | Rebase component from current immutable receiver state, retire consumed-prediction holds, release the component lock in one core transaction, advance hold/component revisions, then dirty/refresh the affected actions. |
| Public proof precedes private terminal | Retain proof/cuts but release nothing until private certainty and complete final mutation/fence association are established. |
| Correction/bust/replacement or newly ambiguous report | Reacquire/retain conservative component gate, invalidate affected candidates/jobs; ledger executes its correction/reconciliation policy. Do not reverse resource holds by arithmetically “adding back” predicted fills. |

Two different parents cannot bypass the component lock. Independent components/parents may reserve concurrently in the single core application order with one account-wide risk authority. A selected portfolio can contain multiple native children within one wave; risk must model their independent partial fills even if their forecast resource plan is jointly feasible. A native target order does not promise to execute the predicted recipe. Actual source choice may be opaque for **any** native child, including one predicted from a direct level. This is why the component lock persists beyond private completion.

### 9.3 Public proof and exact fence comparison

Reuse `PublicationFence` and existing `covers(ChannelCut,ChannelCut)`. A qualifying proof must associate the actual wave/child/economic executions and **all** their final public mutations with a watermark vector in the selected canonical state sources. A fence carries sequencing, not hidden prices or source order identities. The gateway workstream supplies the actual association under its LAB protocol; an arbitrary later current cut has no such association.

Release requires all of:

1. Every child in the wave has resolved execution certainty and final economic execution groups/accounting revisions are known. Include partial fills, terminal IOC residuals, and any correction still pending.
2. The final accumulated publication-fence vector covers every public mutation of those executions. For each required owner, the receiver has **committed** through the exact complete-event cut. Receiving bytes, highest sequence observed, an auxiliary advertised cut or receipt prefix is insufficient.
3. `covers` is used only for identical owner channel/epoch. Include message ordinal and event ordinal: two events in one packet are not the same watermark. Same-epoch ordinary commits can cover a properly associated fence, but do not masquerade as snapshot-installation evidence.
4. All affected receiver data/definitions/gates are coherent enough to rebase. If actual source choice is opaque, invalidate/rebase the entire component from its current public state instead of assuming the predicted leaves were consumed.

A recovery snapshot is an alternative proof **only** when the receiver supplies actual successful installation coverage and a documented causal-after association to the wave/final mutations. The adapter carries snapshot ID/source kind/installed cut and lineage, distinct from an ordinary generation cut. The inspected receiver's `snapshot_covered_through` behavior must remain distinct from ordinary commits. Installing a snapshot after wall-clock receipt of a fill is not a causal proof. Across channel reset/epoch change, do not numerically compare epochs; retain a lineage bridge/lock until the recovery/session owner provides the explicit causal-after reconciliation proof.

If a fence or causal-after snapshot facility is unavailable, the component stays blocked for new waves with `PUBLIC_RECONCILIATION_REQUIRED`; core requests the supported snapshot/status path. A bounded escalation timer can request cancel/status/recovery and surface blocked state, but can never release holds itself. This is an execution integration dependency, not an invitation to invent a watermark or infer one from trade price/size/time.

An equal-price deletion/recreation or quantity increase before proof does not replenish consumed capacity. Old-lineage holds remain in the risk authority until reconciliation even though no new candidate uses their old keys. Once proof is complete, discard the prediction and use the **actual remaining public book**, which may reflect depletion, cancellation, and genuinely new liquidity. Do not subtract the consumed hold again after rebasing.

Corrections use existing `ChildProjectionV2`, `ParentProjectionV2` and execution lineage. A bust may reverse economic progress without reopening historical terminal leaves. Correction/public gates require their own final associated fences/snapshot and explicit core resume policy. Receiver availability restoration does not resume a parent or post a ledger correction.

### 9.4 Hold example

At generation v, an A ask resource shows 10. Wave W reserves 4 predicted lots; its component locks. A private terminal fill arrives before public depletion, while the receiver still shows 10. The plant must not offer 10 again: diagnostic residual is at most 6, and the component admits **no second wave**. A same-price delete/recreate or a new generation showing 12 does not release W.

If the final fence requires channel event `(packet 200,message 3,event 80)`, a commit at `(200,1,79)` does not cover it. Once the complete required cut commits, W's children are privately resolved, and the component rebase passes, use the then-current book quantity (for example 6, or 8 if real replacement interest arrived) with W's retired hold removed. Never use `10-4` as permanent truth after an opaque native fill, and never count `current_quantity+4` as restored liquidity.

## 10. Interfaces to core/OMS, ledger/risk, gateway, and planner

### 10.1 Core/OMS

Core supplies assigned run/boot/producer identities, `CoreSeq` application order, immutable configuration/catalog/capabilities, the final owner publications/effects, canonical trades, applied lifecycle timers, parent/grant context and committed hold overlays. It consumes scoped plant invalidations before strategy callbacks, snapshot/coverage readiness, and revalidation results. Stop/cancel/status/private-report handling has reserved capacity and priority over bounded refresh slices.

The plant never creates a parent, spends a grant, changes confirmed/maximum-fillable progress, or authorizes dispatch. Core maintains one outstanding job per parent and one unresolved wave per parent/component. A stale/no-feasible market projection returns a structured cause; OMS returns/retries grants under its bounded lifecycle policy. The plant reports improvements/availability transitions so existing grants can wake; it does not create a job on every tick or suppress future grants indefinitely.

At core acceptance of a worker result: verify parent/grant/deadline/dispatch state; call plant portfolio revalidation; pass exact current market inputs to account risk; commit all reservations/locks and child IDs atomically; then create `AuthorizedChild` under current `DispatchToken`. A failure at any step creates no partial hold set or partially committed grant. Snapshot ownership is acknowledged/released on completion or supersession.

Applying the accepted wave's own hold overlay withdraws capacity for **future** proposals; it does not retroactively cancel that already committed reservation or its children. Core distinguishes the accepted wave/reservation from superseded unreserved jobs. A later external market/permission/stop change follows OMS/dispatch fencing for unsent children and retains holds for anything possibly sent. The plant never interprets its own residual-capacity withdrawal as proof that a live reservation vanished.

### 10.2 Ledger/risk

Risk owns `Reservation`, existing `SourceHold`, component-lock companions, all cash/margin/inventory/fee limits, scenario rows, parent conservation and correction/public reconciliation. It publishes each hold revision before any subsequent market/planning use. The plant supplies exact resource coefficients, factor vectors, quote/allocation witnesses, capabilities and conservative residual observations; they are predictions, not ledger postings.

Risk checks selected actions jointly, all outstanding children across segments/broker, and every partial-fill support bound in master §8.9: `h*p + sum(max(0,h*r[i]))`, with both signs/scenarios as required. Native strategy legs may be correlated only under their atomic profile; independent children are separate corners. Preserve conservative constituent gross/margin even if net exposure cancels. Negative price/friction cannot make margin negative. Core maintains `confirmed + maximum_still_fillable + unspent_grants <= admitted progress`; the plant cannot certify account feasibility from capacity alone.

Risk exposes a read-only decision/proof record to the plant when holds are released or a component rebased. The record identifies reservation/wave, terminal certainty/accounting revisions, every qualifying fence or snapshot association, old/new lineage and resulting hold revision. Wrong-run, stale, contradictory or missing proof retains the gate and raises a structured error.

### 10.3 Gateway/session workstream

The submitted native action is only target instrument, side, legal target quantity, legal limit, TIF IOC, child/run/session identity and dispatch authorization. Use existing endpoint/segment mapping and `AuthorizedChild`; there is no alternative venue selection across market segment gateways. Do not send a client recipe, primitive resource vector, or predicted leg orders as an atomic execution instruction. No client-managed multi-leg execution is introduced.

The session supplies connection/send certainty, terminal lifecycle, duplicate-safe reports, complete `NativeEconomicGroup`/correction lineage, and the LAB publication-fence or causal snapshot facility. It may include nonposting allocation views; those cannot duplicate economic fills. Lack of a fill guarantee or change in price after snapshot is normal: native matching can partially fill/reject at the permitted limit. The risk authority retains maximum possible fill exposure and public holds accordingly. A connection loss disables new authorization for its target session without destroying independent receiver books.

Do not extend gateway wire payloads privately to convey plant internals. New public reconciliation/capability fields require shared schema/codec/producer/consumer coordination and independent byte vectors. Existing unfinished release gates remain recorded dependencies; this document creates no approval requirement for writing or reviewing the specification itself.

### 10.4 Future planner interface

The planner receives `PlanningMarketInputs` as a bounded owned projection, reusing `PlanningJob.actions/resources`, immutable parent/grant/profile/account/risk inputs and the companion constraints/provenance. It cannot read back into mutable plant or receiver objects. Initial mandates are exact named outright/strategy targets; future equivalent classes/fund proxies extend parent projection rather than replacing resource rules.

Each action is one fixed-price source bucket or integer recipe bundle: target/side, q, maximum/minimum bundles, exact per-bundle factor/progress, limit, fee/value inputs, positive primitive coefficients or opaque mode, source/version stamps, and coverage. Action ordinal is stable only within `(snapshot digest,job ID)`; returning an ordinal from another snapshot is invalid. `PlanningResult.selected` uses existing `SelectedAction` bundle counts. It cannot substitute raw native quantity for bundle count.

Core selects at most 12 native choices per job, preserving at least one best-price eligible row per admitted target/mode when the choice bound allows. Fill remaining slots by the deterministic full ordering in §7.3; do not claim this maximizes origin diversity or executable quantity. If any eligible action is omitted, mark the job universe PARTIAL with `PLANNER_CHOICE_LIMIT` and its exact selected-universe digest. The later planner may improve selection with proved resource-aware methods. A job from a partial discovery universe cannot claim full-market optimality/infeasibility even if its search exhausts all selected actions.

Search status remains the existing `SearchStatus` vocabulary, separate from discovery coverage. Any incumbent must satisfy shared resources, modes, lot quanta, prices, grants and risk exactly. The plant supplies no “optimal” flag. Before dispatch core revalidates the entire portfolio at its current cut; compatible children may be combined only if legal quantity limits, most restrictive prices, reservations and provenance are preserved. Combining paths never forces the venue to choose those paths.

## 11. Bounds, overload, errors, and invariants

### 11.1 Concrete configuration

Use existing `AdmittedBounds` maxima without silently raising them. The basic selection is a stricter support envelope within the full platform representation. Effective configuration is frozen, hashed and included in replay.

| Dimension | Initial/default rule |
|---|---|
| Receiver instruments/depth | Existing 128 instruments / 10 retained MBP levels per side; plant does not change receiver retention. |
| Basic actionable instruments/recipes | Exact 11 instruments / 13 recipe records in §3; depth one; explicit leaves only. |
| Searched source levels | 5 per side; configurable 1–5 initially. Unknown tail is retained as knowledge, not treated empty. |
| General representational bounds | Existing 256 recipes, depth <=2, 32 source instruments, 64 normalized resources/candidate, 26 definition legs, 8192 retained candidates. Deferred support still requires its capability implementation. |
| Initial multiplicity/arity | At most 2 source lots in one requirement and 4 source instruments per basic recipe. Larger selected kernels are rejected as unsupported, not truncated. |
| Refresh slice | At most 4096 tuple examinations and 4096 source-label states; at most 65536 pushes/continuation entries and 262144 scalar/sparse check steps per refresh call. Separate counters apply; the first exhausted bound ends the slice. |
| Core fairness | Yield to the core dispatcher after at most 64 examined tuples or 256 scalar/sparse steps, whichever occurs first. Private/control queues get service before another slice. No unbounded inner allocation/normalization loop bypasses these charges. |
| Pending work | One dirty/continuation slot per admitted recipe; deterministic recipe-ID round robin, one bounded batch per core continuation turn; updates coalesce to latest dependency revision. |
| Candidate retention | 8192 across all three actionable collections, plus at most one last diagnostic state per admitted target/side/recipe. Diagnostic provenance uses bounded references, not an unbounded historical candidate list. |
| Plant snapshots | At most 4 outstanding external owned snapshot handles; current plus staging publications use separately accounted slots. A job copies the small selected market projection, not all receiver generations. |
| Whole-engine pool | Existing `pool_bytes=134217728` is a hard admission ceiling unless the run explicitly validates another bound. Receiver, plant, snapshot/job and trace allocations must be included in the combined byte ledger; it is not 128 MiB separately for every new module. |
| Planner integration | Existing <=12 native choices, 64 active parents, 256 active children, 256 nominal wave atoms, 10000 search nodes are separate planner/OMS bounds; discovery work does not consume or redefine that search budget. |

Admission calculates actual `sizeof`/alignment/container-capacity costs for fixed tables, reverse adjacency, labels, temporary sparse rows, current/staging candidates, snapshot handles, job copies and trace queues, combined with existing receiver reservations. Refuse an impossible fixed allocation with `MEMORY_ADMISSION`. Allocate all hot-path storage at admission; no general unbounded `std::vector` growth, per-event heap allocation or filesystem/JSON parsing is permitted in valuation. Public logical vector types in this document do not waive bounds.

Counts and byte limits are independent: 8192 candidates each with every maximum-sized companion need not fit the default pool simultaneously. Compute and advertise the admitted effective retention envelope and byte reserve; reject a configuration requiring all maxima when its fixed reservation does not fit. A legal run reaching its admitted runtime candidate/frontier byte cap degrades derived coverage explicitly instead of overallocating. It must not silently lower a documented depth/leg bound or grow the pool.

Raw receiver MBP copying is `O(N*L)` at the bounded selected owner scope. Dirty marking is `O(recipes+dependency edges)` worst case. Small basic Cartesian work is bounded by admitted label products; sparse proof/normalization adds at most the admitted source/resource work per tuple. Measure actual charged work and core service delay; bounded counts are not a hard real-time VM guarantee.

Companion/provenance bounds are also explicit: at most 66 domain-view dependency stamps per candidate (two domains for 32 distinct sources plus target), 64 primitive/allocation slice rows, 256 compiled derivation-node references, and 128 causal root references to shared journal graph nodes. Initial basic records need substantially fewer. Do not inline all physical observations of an event into every candidate; refer to its canonical event/provenance node, where the receiver retains the original many-to-many evidence. Equivalent-candidate provenance alternatives use at most 16 path references; if that bound is exceeded, retain a canonical equivalent executable representative with `PROVENANCE_ALTERNATIVES_LIMIT` and PARTIAL derivation coverage, without claiming all alternative paths were retained. If mandatory origin/definition/allocation provenance itself does not fit, withhold the candidate with `PROVENANCE_BOUND`; never truncate its resource or financial proof. Diagnostic status rows are capped at `2*(instruments+recipes)` with one latest reason/count aggregate per key. All these objects count against the same admitted byte ledger.

### 11.2 Overload/failure policy

Direct/disseminated receiver projection and private/control processing continue when local refresh is deferred. Drop/restart superseded *provisional derivations*, never canonical receiver events or private reports. A pending recipe stays unavailable; bounded retained current recipes remain usable only while their stamps/gates still pass. Fair continuation prevents a cheap hot recipe from permanently excluding another dirty recipe.

If no free immutable plant publication slot exists, latch the affected nonallocating gate and expose `SNAPSHOT_POOL_EXHAUSTED`. Never evict a leased snapshot or advertise an old actionable one as fresh. Slow readers cannot prevent live invalidation; their handles can be superseded by core, but are reclaimed only after proper ownership acknowledgement. A worker timeout does not prove that it released its storage or that an order was unsent.

Trace/journal enqueue failure follows the run's existing mode policy: captured qualification stops new dispatch/admission and records incomplete evidence while cancel/status/private reconciliation continues. Correctness-only/overhead modes keep their explicit quality and safety policy; no mode fabricates complete captures. A core ownership violation, nonmonotone identity, corrupt static universe, or failed accounting invariant fences new trading in the relevant/global scope. Recoverable tuple illegality is a counted rejection, not process corruption.

### 11.3 Error vocabulary

Return existing `ValidationError{code,path,detail}` plus companion scope/cause/core-cut fields. New names below are **proposed internal reason codes**, not registered wire errors. Reuse an existing equivalent code where applicable and coordinate serialized additions.

| Class | Examples | Effect |
|---|---|---|
| Admission/reference | `UNSUPPORTED_CONSTRUCTION`, `RECIPE_EXPOSURE`, `RECIPE_QUOTE`, `DEFINITION_MISSING`, `DEFINITION_CONFLICT`, `OWNER_MISMATCH`, `PROFILE_MISMATCH`, `UNSUPPORTED_QUOTE_INVERSE`, `MEMORY_ADMISSION` | Atomic admission refusal, or runtime scoped quarantine/barrier for a material change. |
| Current input | `OWNER_UNAVAILABLE`, `STALE_INPUT`, `PERMISSION_DISABLED`, `LIFECYCLE_CUTOFF`, `COMBINED_CROSSED`, `UNKNOWN_DEPTH`, `SOURCE_VERSION_CHANGED` | Withdraw actionable rows/jobs; diagnostic state retained. UNKNOWN_DEPTH alone does not invalidate a known current prefix. |
| Tuple/financial | `INSUFFICIENT_SOURCE`, `ILLEGAL_QUANTUM`, `SOURCE_LIMIT`, `PRICE_DOMAIN`, `ALLOCATION_PRECISION`, `OFF_GRID_OUT_ALLOCATION_UNSUPPORTED`, `OVERFLOW`, `UNIT_MISMATCH`, `SELF_SUPPORT`, `OPPOSING_SOURCE_USE` | Reject tuple or mark analytical; static/arithmetic integrity faults fence the affected compiled kernel rather than publish approximation. |
| Capacity/reconciliation | `COMPONENT_BUSY`, `OPAQUE_MODE_CONFLICT`, `HOLD_REVISION_CHANGED`, `DEPLETION_DEFICIT`, `PUBLIC_RECONCILIATION_REQUIRED`, `FENCE_EPOCH_MISMATCH` | No new wave/action until exact revalidation or qualified reconciliation. Holds are preserved. |
| Coverage/resources | `WORK_BUDGET`, `LABEL_LIMIT`, `CANDIDATE_LIMIT`, `BYTE_LIMIT`, `SNAPSHOT_POOL_EXHAUSTED`, `PLANNER_CHOICE_LIMIT`, `REMAINING_UNKNOWN` | Explicit PARTIAL/UNAVAILABLE coverage; bounded retry/continuation. Not a no-liquidity proof. |

Paths identify exact target/recipe/source/resource fields. Do not expose hidden simulator data in detail strings. If fault scope cannot be resolved, fence the entire owner rather than guessing an instrument. Wrong-run/epoch/pool-generation results are rejected with no mutation.

### 11.4 Mandatory invariants

1. A public market row comes only from the receiver's accepted immutable state; no half-event or provisional recovery row is exposed.
2. No actionable local candidate survives any changed dependency, owner fence, definition/permission withdrawal, hold revision or lineage retirement.
3. Three opportunity kinds, current eligibility, evidence/actionability class and coverage remain distinguishable at every boundary.
4. Every offered local candidate has a licensed declared recipe, exact exposure proof, legal whole bundle, exact quote/allocation proof, source-limit proof and bounded provenance.
5. Resource consumption is positive and additive. Exposure cancellation, rank/version changes, equal-price recreation and opaque forecasts cannot replenish held capacity.
6. Selected known portfolios satisfy every shared-resource inequality; opaque mode is exclusive; unresolved waves serialize per parent/component.
7. Private terminal state, OPEN state, a later observed sequence, a timer or a new lineage alone cannot release a public hold.
8. All proposed children remain native target orders; predictions cannot instruct or share the matcher implementation.
9. Partial coverage cannot be reported as full-universe optimality/infeasibility, and unknown tails cannot be reported as empty.
10. Mutable market/account state has one core owner; immutable readers have bounded ownership; arithmetic and counter failure cannot wrap or approximate into an actionable result.

## 12. Proposed files, build integration, and comments

All entries below are proposed files/edits for implementation. This specification creates none of the implementation files.

| File(s) | Purpose / owner |
|---|---|
| `implied/include/atlas/implied/types.hpp` | Public additive plant wrappers, stamps, knowledge, factor/economic/provenance companions, hold overlay and bounded snapshot contract. Imports existing shared types. No mutable receiver/ledger internals. |
| `implied/include/atlas/implied/reference_compiler.hpp`, `implied/src/reference_compiler.cpp` | Cold legal recipe/profile resolution, exposure/quote/allocation proof, immutable graph and conflict scopes. Ticker/reference owner. |
| `implied/include/atlas/implied/receiver_adapter.hpp`, `implied/src/receiver_adapter.cpp` | Core-only `ReducerOutput`/final-owner-state ingestion, side knowledge, availability/fence serials, canonical trade anchors, snapshot coverage evidence. Coordinates receiver/core ports. |
| `implied/include/atlas/implied/resource_model.hpp`, `implied/src/resource_model.cpp` | Primitive keys, positive normalization/capacity, hold overlays, opaque/component constraints and lineage bridges. Ticker owner; risk owns hold mutation. |
| `implied/include/atlas/implied/basic_valuation.hpp`, `implied/src/basic_valuation.cpp` | Exact labels, split-level enumeration, quote/allocation witnesses, candidate canonicalization and bounded retention. No simulator dependency. |
| `implied/include/atlas/implied/ticker_plant.hpp`, `implied/src/ticker_plant.cpp` | Core-owned dirty reducer, composite publications, fences, continuation and snapshot broker. |
| `implied/include/atlas/implied/planner_projection.hpp`, `implied/src/planner_projection.cpp` | Parent-bound actions/progress/friction, choice coverage and current-portfolio revalidation. Coordinates core/planner/risk. |
| `implied/include/atlas/implied/trace_adapter.hpp`, `implied/src/trace_adapter.cpp` | Bounded plant stage/assertion/provenance records and replay/export adapters. Coordinates trace owner. |
| `implied/CMakeLists.txt` | `atlas_implied` / alias `atlas::implied`, tests and standalone-header checks. |
| `tests/implied/{reference_compiler,basic_valuation,ticker_state,resource_holds,planner_projection,replay}.cpp` | Focused independent input/output tests and fake-core integration. |
| `tests/contracts/ticker_consumer.cpp` | Public-header/contract consumer: acquire owned input, project and reject stale result without access to mutable receiver state. |
| `tests/reference/test_ticker_plant.py` | Python `Fraction` oracle with independently structured enumeration and known answers; no production C++ algorithm calls. |
| `scenarios/ticker-plant/vectors/` | Versioned independent arithmetic, state, holds/fences, cutoff, lineage and coverage fixtures with expected outcomes and derivation notes. |
| `tools/test_ticker_replay.py` | Compare full versus incremental reducer outputs and deterministic replay; never send orders. |
| `evidence/ticker-plant/README.md` | Future evidence index: exact revision/build/manifests, commands, outcomes, failures and remaining gates; initially no invented pass rows. |

Add `add_subdirectory(implied)` to the root **after** `market_data`, where `atlas_target` and existing libraries are defined. Link `atlas_implied` publicly to `atlas::operational` and `atlas::market_data`, and to existing trace/queue targets only where their headers/contracts require them. `atlas::market_data` already depends on `atlas::trace`; do not add a dependency from receiver/shared financial libraries back to implied. No plant target links `marketlab`, socket transport, API server or future execution implementation. Split a trace adapter target later if needed to keep pure valuation testable. Keep JSON/config parsing private at cold boundaries.

Use existing C++20, warning-as-error, pinned Linux toolchain and sanitizer setup through `atlas_target`. Register CTest names `implied-reference-compiler`, `implied-basic`, `ticker-state`, `ticker-holds`, `ticker-planner-contract`, `ticker-replay`, `ticker-consumer`, and `ticker-python-reference`; names are proposed test names, not passing claims. Compile every new public header independently. Link Boost.Test only to tests, not the runtime library. Independent Python tests use existing pinned dependencies and standard-library exact fractions.

Shared-file coordination must be explicit in implementation changes: root CMake with build owner; `candidate.hpp`/`execution.hpp`/`execution_v2.hpp` interpretations and any additive companions with execution/shared-contract owners; receiver final-gate/snapshot proof ports with receiver owner; schema/codec/journal/export changes with trace/API/data owners; native capabilities/allocation/fences with simulator/gateway owner. Prefer additive companion headers over changing a frozen ABI/schema. Any required generated schema change uses the existing generator and compatibility checks, not manual edits to generated includes. Preserve existing work, legacy artifacts and independent matcher behavior.

**Comment requirements:** every new/modified implementation `.cpp` and substantive header must begin with a detailed purpose/ownership comment explaining responsibilities, architectural position, mutating thread, input/output lifetime, invariants, limits, and failure scope. Every function, including private helpers and test utilities with nontrivial behavior, needs a purpose comment above it. Inline comments must explain non-obvious reasoning: side reversal, split multiplicity, quote-versus-quantity separation, rounding direction, lineage bridging, gate-before-publication ordering, public-proof release and safe/unsafe pruning. Comments must describe why a choice preserves an invariant, not merely narrate syntax. These are implementation acceptance requirements.

## 13. Instrumentation and replay hooks

Reuse `ClockStamp`, `CausalRef`, run/host/boot/owner sequences, `WorkBudget`, existing journal envelopes and the asynchronous writer. Define symbolic plant stages: receiver-view accepted, local invalidation applied, refresh started/yielded/restarted/completed, candidate publication, parent projection, portfolio revalidation, hold-overlay applied, component blocked/rebased and snapshot acquired/released. Numeric stage/payload/file registrations are future coordinated work; none are assigned here. Do not append new payloads to closed receiver schemas without versioned dispatch.

Each record must identify core application order, plant publication/dependency revision, run/config/catalog/support/settings digests, owner cuts/availability serials/lineages, changed recipe/resource scope, causes, eligibility and coverage, actual work counts, input/output digest, and explicit reason/missing-quality fields. Candidate provenance references source event/view nodes, not a single “last tick”. One decision can depend on multiple views/events and cause several children; preserve the causal DAG via core job/reservation/child links.

Counters/gauges include:

* retained direct/disseminated/local rows; eligible/analytical/rejected counts by reason;
* dirty queue size, oldest dirty age, per-recipe restarts/starvation, examined labels/tuples, failed tuples, allocation/numeric rejects, remaining/unknown work and coverage transitions;
* resource/hold deficits, opaque-mode conflicts, component lock duration, private-resolved/public-pending age, lineage bridges and blocked escalation;
* publication/snapshot pool bytes/high-water marks, active handles, refused acquisitions, generation retention and writer drops;
* unchanged-version fast-path acceptance, exact newer-view revalidation, stale-result rejection, projection choice omissions, and oldest grant age supplied by OMS.

Measure receipt/final-required-byte → receiver commit → invalidation → local publication → strategy receipt with same-host clock domains, separating assembly, queue, budget waiting and computation. Report direct and normalized paths separately. Keep counts, tails, missing rates, coverage/workload and saturation; do not exclude degraded observations to improve latency. The master’s affected-implied p99 below 1 ms at its specified base workload is a **measurement target**, not a claim or new hard guarantee. A 13-recipe basic run does not stand in for its 16-recipe/depth-two or 256-dirty/26-leg stress cases.

Replay inputs are the recorded core-ordered receiver applications/publications or the existing receiver journal reconstructed through fresh owner runtimes, exact configuration/catalog/capability artifacts, canonical trade/anchor changes, applied lifecycle/continuation timers, hold-overlay/reconciliation proof changes, core job/result selection events and actual deterministic work allocations. Record whether a plant trace begins from an initial baseline or an incomplete mid-run prefix. Receiver packet-only replay without core holds/timers/results cannot reproduce trading decisions and must be labeled incomplete.

Reducer replay has sockets and dispatch disabled. Reproduce the same canonical resource vectors, exact rationals, candidates, eligibility/coverage, component phases and output digests at each publication; local wall-clock execution durations are remeasured, not expected to be identical. Compare frozen continuation budgets/order as well as final values. Snapshots in a replay are legitimate recorded input/proof, never hidden truth. Full recomputation tests independently rebuild from the same current immutable views/holds and compare against incremental state. Journal loss/truncation fails completeness rather than inserting guessed missing transitions.

## 14. Dependency-ordered implementation chunks

| Chunk | Deliverable and prerequisites | Exit evidence |
|---|---|---|
| T1 — freeze local contracts and admission | Public wrappers/side and progress semantics, exact 13-recipe support manifest, bytes/work configuration and source-version inventory. Reuses current contracts; shared changes listed explicitly. | Header/consumer compilation, closed negative admission vectors, actual memory accounting and no schema/ID drift. |
| T2 — coherent receiver adapter | Depends on T1. Final-owner/gate ingestion, per-side knowledge, composite cuts, bounded snapshot ownership, immediate nonallocating withdrawal and cause/snapshot-proof ports. | Fake-core complete-event/availability/fence/retention/independent-owner vectors; no receiver scratch pointer escapes. |
| T3 — reference and financial kernels | Depends on T1; can use immutable fixtures before T2 integration. All selected recipe proofs including inverse recipe 7, native steps, quote/quantity/multiplier separation, allocation/precision and exact friction. | Independent known answers, wrong policy/side/version rejection, grid-exact/off-grid ratio distinction and no assumed direction expansion. |
| T4 — resources and shallow valuation | Depends on T2/T3. Primitive keys, split labels, exhaustive small Cartesian instances, capacity, duplicates and opaque alternatives. | Exhaustive Python parity for all 13 records; shared/repeated/split source vectors; deterministic full retention and explicit cutoff. |
| T5 — incremental state and overload | Depends on T4. Dirty graph, staged publications, continuations, cross/lifecycle/definition/permission/lineage handling and fair work slices. | Full-recompute parity after every transition; forced byte/work/lease exhaustion; direct/private/control progress under refresh pressure. |
| T6 — reservation/planner/session contracts | Depends on T5. Parent-bound owned job projection, action constraints, portfolio revalidation, hold overlays and full private/public proof reducer with fake OMS/risk/session owners. | No double-use before fences, wrong-epoch rejection, correction/UNKNOWN tests, native-target-only consumer and stale-grant/result tests. Live session integration remains conditional on actual gateway/recovery capabilities. |
| T7 — observability/replay/build qualification | Hooks accompany T1–T6; this chunk completes export/replay and evidence. | CTest/reference/sanitizer/fuzz/memory/work evidence on recorded revision; exact replay; scoped receiver integration negatives; honestly recorded external gates. |
| Follow-on — broad/deeper completion | Explicit extension sequence §3.2, matching capabilities and financial proofs. | Master §13 broad-family/native execution and deeper/long-strip gates; not satisfied by T1–T7 alone. |

Each chunk remains independently reviewable with runnable pure fixtures. Integration does not wait for three unwritten specifications; the ports in §10 and existing contracts are the proposed boundary. Missing release/qualification dependencies constrain their corresponding live acceptance exits and are recorded with owner and proof needed, not treated as a reason to omit financial/state decisions.

## 15. Independent test vectors and objective acceptance

No test run, approval, retained-source hash or new registered identity is asserted by this document. Tests below are required implementation outputs.

### 15.1 Known-answer vectors

Use an independent Python `Fraction` oracle with a different enumeration strategy (for small depth, enumerate all bounded source-lot count assignments and prove exposure/limits directly). It may read immutable catalog inputs but must not invoke production kernels, parse C++ expected outputs into answers, or call simulator search. Store rational answers and independent derivation notes. Test both exact financial identities and state transitions; encoder/decoder round trips alone are insufficient.

| Vector | Inputs | Required answer |
|---|---|---|
| V01 calendar | §6.6 A ask 100x5, B bid 98.20x3 | BUY SP 1.80, q1, cap3, two correctly sided primitive keys; friction USD 800 before fee against 99/98 references. |
| V02 reverse calendar/AQ | A bid 99.90, B ask 98.30; and AQ BUY with same inputs | Mathematical SP bid 1.60; AQ BUY -1.60. Executable SP SELL is absent when no declared SELL recipe exists. No automatic license from the formula. |
| V03 second calendar OUT | S23 ask1.10x4, C ask97x6; B ask98.20x3, S23 bid1.00x2 | Recipe47 BUY B=98.10 cap4; recipe49 BUY C=97.20 cap2. Reverse-side records 48/50 use reversed transaction sides and independent bid/ask values. |
| V04 split BF | §6.6 split B case with sufficient A/C | Distinct 0.70 split and 0.80 homogeneous-lower alternatives; joint B usage constrained to (1,3), no phantom average level. |
| V05 condor | A ask100, B bid98.20, C bid97.10, D ask95.50, each size2 | BUY CF exact0.20, q1, cap2, four sources with no leg dropped. |
| V06 ratio | R42x3, B98x2 | BUY A OUT 70, q2, max2 bundles/four A, native target fee USD4 for two bundles; odd requested residual preserved. |
| V07 off-grid ratio | R42.01, B98.02 | Theory70.015, display70.02; analytical/refused execution with exact reason, no fabricated price improvement. |
| V08 repeated key | Consumption entries r3 and r2, B[r]=11 | Normalized r5, cap2. Opposing exposure does not erase r. Mixed native variants on same key reject. |
| V09 rounding | -1.005 on0.01; origin/variable-band boundary fixture | Ask -1.00, bid -1.01, buy guard -1.01, sell guard -1.00; boundary uses destination grid; upper-domain escape refuses. |
| V10 quantity vs quote | Deferred EA `(3,-2,-1)`, weights `(1,-1,-1)`; strip 70/71/72 | EA consumes 3/2/1; no proportional scalar OUT proof; strip quote71, three leaf lots, K=3000 for M=1000. Mark deferred capability, not basic execution. |
| V11 resource identity | Same level shifts ranks; quantity update; delete/recreate at equal price; then recovery | Same key across first three in one lineage, changed resource version/capacity; new lineage key after recovery, old hold bridge still blocks. |
| V12 private/public | §9.4 reservation4 on public10, private fill before depletion, packed event fence | No second wave before full vector; packet-equal/message-earlier cut insufficient; final rebase uses actual public remaining quantity and removes hold once. |
| V13 opaque | Direct and local alternatives share component with opaque quantity 5 | Known portfolio OR one opaque candidate, never their sum; no fabricated primitive origins or bogus opaque `SourceHold` key. |
| V14 exact bounds | Near i64 rational/scale limits, zero denominator, negative quantity, large MBP aggregate | Explicit overflow/domain refusal before publication; no saturation; aggregate over per-order max remains observable, child cap enforced separately. |
| V15 missing direction/profile | Select recipe outside target `legal_recipes`, profile native list, or basic 13 | Required selection refuses; explicit analytic partial mode names exclusion. `FUTURES_DEEP` does not supply profile 1's missing OUT list by name. |

### 15.2 State, concurrency, and replay tests

* Drive real `BookStore`/`OwnerRuntime` fixtures for a multi-instrument complete event spanning packets. No consumer sees intermediate A-only changes or a provisional snapshot. A/B duplicates and trade-only messages cause no additional resource depletion.
* Hold an old immutable generation with embedded `available=true`, exhaust receiver publication retention, latch its owner fence, and attempt acquisition/revalidation from the old row. All actionable paths must refuse while bytes remain unchanged. Repeat for plant snapshot exhaustion. Instrument actual externally owned handle counts rather than relying on the receiver's declared lease limit.
* Construct asymmetric buy/sell depth/tail metadata and an absent GBI domain. Sell knowledge must come from the sell side; no GBI must mean unavailable/unpublished feed scope, not zero locally implied capacity.
* Exhaustively test VALID/HALTED, VALID/PREOPEN, INVALID/OPEN, UNKNOWN state, implication permission off with direct order permission on, cutoff, definition conflict/quarantine and stale capability/recipe/allocation versions. Recovery may restore data but cannot enable permission or release holds.
* Preserve explicit, implied and combined crossed/locked flags; test direct-versus-implied and local-versus-native crosses. No quantity/price repair or removal of the original domain. Reopen/cross resolution requires a fresh eligibility publication.
* After every price/size/delete/clear/status/hold/anchor/definition/recovery change, compare incremental current results and coverage with an independent full recomputation. Force a source change midway through a tuple batch and prove no mixed-label or pre-change row is offered.
* Force every tuple/label/check/push/byte/candidate/snapshot cutoff including zero remaining budget, all-invalid prefix tuples, and a later feasible disjoint tuple. Charge rejected work, preserve deterministic continuation, service private/control input between bounded slices, and never publish false COMPLETE or no-liquidity.
* Exercise distinct origin alternatives at equal price, exact canonical duplicates, partial candidate retention and 12-choice projection cutoff. Repeated identical run inputs and budgets must produce byte-identical canonical candidate/resource/coverage digests.
* Try two parents on one conflict component, independent owners, partial fills, ambiguous send, cancel request versus fill, terminal zero-fill proof, public-before-private, missing fence, multi-channel vector, wrong epoch, causal-after snapshot and old-lineage holds. Only an actual qualifying proof releases capacity. Ordinary commit coverage is never recorded as a snapshot installation.
* Use v2 correction projections to bust/replace an execution after terminal status. Parent economic progress changes only in the ledger; historical leaves do not reopen; pending correction/public reconciliation prevents new wave use. Duplicate reports/proofs are idempotent.
* Exercise stale parent/grant/job/action ordinal, wrong run/boot/config/catalog, revoked capability, newer prices, quantity reduction/increase, session unavailable and component topology merge/split. Unchanged-version fast path and permitted exact newer-view revalidation must agree on feasibility. The core cannot reserve a partially checked portfolio.
* Replay a sealed core/receiver/hold journal with all sends disabled. Compare every logical plant publication and coverage transition, not only final top-of-book. Missing core inputs/journal tail yields incomplete replay; no hidden simulator state is used.

### 15.3 Acceptance gates

| Gate | Objective requirement |
|---|---|
| Existing-source reuse | Receiver remains the only MBP reconstruction owner. Plant targets link no marketlab matcher and use no source scenario future events/truth. Source revision/build/config identities recorded. |
| Scope honesty | Exactly the 13 selected records are supported; every included direction/quantum has independent positive and negative vectors. Deferred families/deeper scope are explicitly partial/unsupported and master release gates remain open. |
| Financial correctness | All V01–V15 answers and independently generated small-universe comparisons agree exactly; quote, native quantities, multiplier/value, private allocation, fee and posting semantics are checked separately. No floating-point finance or off-grid silent repair. |
| Coherent state | Multi-instrument atomic views, availability-only effects/fences, asymmetric side knowledge, validity/permission/cross gates and all invalidation transitions pass. No old candidate becomes usable through a held lease. |
| Resource safety | All shared/repeated/split constraints and opaque-mode exclusions hold; rank/version/lineage transitions cannot replenish unresolved liquidity; holds release only once with complete private/public proof. |
| Planner contract | Public consumer builds; jobs own all necessary market data/constraints; every returned selection can be revalidated with no invented rule/quantity/resource/ownership decision. Core/risk remains the sole authorizer. |
| Bounds and overload | Actual allocation accounting stays within admitted bytes/handles; exact work charges and yielding are demonstrated at every forced cutoff; accurate direct/private/control paths continue under derived overload or fail explicitly. |
| Determinism/evidence | Incremental/full-recompute parity and non-sending replay agree at every publication; immutable artifact/config digests, failures, coverage, missing evidence and original provenance are retained. New registry/producer capabilities are claimed only after actual delivery. |
| Qualification | Run appropriate existing receiver regressions plus new tests on recorded debug/release and ASan/UBSan configurations; native x86-64 TSan for ownership/handoff, fuzz the new public/config/input boundaries, and measure memory/work/core-service bounds. Existing incomplete receiver qualification is not inherited as a pass. |

Report commands, revision/build identity, exact fixture/artifact hashes actually computed, test counts, failures/timeouts, platform/emulation limitations, and unresolved external dependencies in the future evidence index. Performance reports include workload shape/fan-out, source levels, charged work, coverage and dropped/missing evidence. Do not present the master latency targets as achieved before measurement. Live integrated acceptance waits for real receiver/recovery/session/fence capabilities; pure implementation readiness does not.

## 16. Implementer completeness check

Before implementation review closes, verify this specification against the current shared headers and record any coordinated extension explicitly. The review must be able to answer, from the document and admitted catalog alone:

* Which owner publishes each mutable state; which immutable cut and current availability token every consumer uses; and how a withdrawal works without a free publication slot.
* Which exact recipe/direction is legal; how signed exposure differs from quoted coefficients, contract multipliers and actual source/target quantities; and why recipe7 delivers two whole target lots.
* Which exact rational is theoretical, displayed, submitted, privately allocated, used for friction, or posted; which rounding applies at every boundary; and why off-grid basic OUT is refused.
* Which primitive keys and multiplicities are consumed, including repeated and split levels; how residual capacity accounts for existing holds; and which opaque modes cannot be added.
* Which event immediately invalidates a candidate/job; which state permits fresh publication; which versions can be revalidated; and which static/lineage changes require rejection or a barrier.
* Which private/public proof releases a wave, including packed events, multiple owners, unknown actual origins, correction state, causal-after snapshots and epoch changes.
* What the future planner receives, which constraints accompany existing shared records, who reserves risk/dispatch, what exact bound/cutoff means, and how replay proves the same decisions without network sending.

The chosen initial rules, refusal cases, ownership and transitions above are normative. No implementer is expected to invent missing pricing, rounding, resource identity, hold-release, invalidation or state-ownership policy. Broader/deeper features require the explicit extension work and proofs in §3.2/§7.4; they are preserved platform obligations rather than assumed implementations.
