# Task 1C — Verification, Compatibility and Cross-Workstream Handoff

**Project:** AtlasRoute

**Status:** Overall technical direction and architecture approved; decomposition under review; implementation not authorized

**Date:** 30 November 2026

**Contract baseline proposed:** `atlas-contracts/1.0.0`, LAB wire version `1`

The requirements source is **AtlasRoute Engineering Specification, 29 November 2026**, SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. **M§n** refers to its section numbers. **[M]** identifies a master requirement, **[D]** a task-level design decision, and **[F]** a future runtime implementation obligation whose contract is defined now. Detailed choices are [D] unless labeled otherwise. The master prevails over a conflict; report it rather than silently changing a contract.

This document owns its detailed subtask scope. The [Task 1 overview](01-foundations.md) supplies shared authority, traceability, scope and open items. The three task documents preserve the full foundation requirements and eventual acceptance criteria. Cross-document links identify imported contracts, not permission to omit an owned deliverable. No application implementation is authorized by this document update.

## 1. Objectives, scope and non-goals

Comprehensively qualify the combined 1A/1B foundation, verify compatibility against every released subset, and deliver final cross-workstream handoff. Close every original A01–A14 criterion with reproducible evidence. Focused 1A/1B checks are prerequisites, not substitutes for this suite.

Implement independent test/oracle/fixture runners, schema/causal/byte validators, full sanitizer/fuzz/compatibility/reproducibility checks and acceptance evidence. Correct defects in their owning foundation component without changing scope or silently breaking a frozen contract.

No order matching, implied valuation, candidate search, denomination optimizer, risk reservation reducer, ledger posting reducer, schedules, live API server, sockets, capture agent, Terraform/deployment, SQL database or analytics UI is implemented in this task. No real CME credentials/connectivity, production order transport, iLink/FIXP certification, external credit/clearing, paid data dependency, speculative sharding, generic plugin framework or general optimization solver is introduced. [M: M§1, M§3, M§8.3, M§12.3]

Task 1 acceptance is **not** acceptance of Phase A market data, the master’s week-one network/capture gate, or any master release gate. Those remain mandatory later. [M: M§12.2, M§13.1]

## 2. Requirements and entry dependencies

Final qualification requires G1A and full G1B. Pin exact [Task 1A](01a-core-foundations.md) and [Task 1B](01b-shared-contracts.md) source/dependency/schema/configuration/fixture hashes and prior release baselines. Independent test/vector authoring and targeted regressions begin alongside corresponding implementation and need not wait for G1B.

The [overview R01–R17 matrix](01-foundations.md#3-requirements-and-dependency-traceability) preserves shared traceability. This task enforces exact independent mathematical/rule/protocol verification (M§13.2–13.3), honest timing/evidence semantics (M§10–11), and offline reproducibility (M§13.5). Representation checks do not claim an unimplemented matcher, HTTP service or GCP capture has run.

## 3. Dependency-ordered implementation plan and Gate G1C

**Entry:** the complete G1A/G1B artifacts are available for final qualification. Independent test/vector authoring begins earlier alongside its corresponding 1A/1B work; only the combined qualification gate waits for full G1B.

**Technical scope:** every fixture in [§4.1](#41-foundation-fixture-pack), every method in [§4.2](#42-verification-methods), all A01–A14 conditions in [§4.3](#43-objectively-verifiable-acceptance-criteria), complete [Task 1B §10](01b-shared-contracts.md#10-failure-semantics-and-invariants) invariant/failure representation coverage, and the final [§7](#7-cross-team-integration-and-handoff) cross-workstream bundle. This includes independent Python oracles/decoders, positive/negative schema and semantic validation, arbitrary framing/chunk splits, full error/boundary coverage, parser fuzzing, sanitizer matrix, queue stress, archive/causal validators, offline reproducibility and compatibility verification. The tests continue to verify contracts and pure foundation implementations, not unimplemented application services.

| Step | Deliverable | Dependency | Completion check |
|---|---|---|---|
| 1C.1 | Complete indexed fixture pack, independent mathematical/byte/trace validators and cross-language runner | Corresponding 1A/1B artifacts | Every [§4.1](#41-foundation-fixture-pack) case and [Task 1B §10](01b-shared-contracts.md#10-failure-semantics-and-invariants) failure representation covered; expected outputs/errors reviewed; all original positive/negative checks pass |
| 1C.2 | Full CI, ASan/UBSan, separate TSan, 1M queue transfer and fixed-duration fuzz/regression suite | Complete implementation/fixture targets | Every [§4.2](#42-verification-methods) threshold passes, including arbitrary fragmentation, wrong-version/length/null/group cases; no unresolved findings |
| 1C.3 | Compatibility and reproducibility audit against every released subset; final v1 compatibility baseline | G1A/G1B releases and 1C.1–1C.2 | No unreviewed unit/tag/schema/byte/semantic change; lock/config/fixture hashes and network-disabled results reproduce |
| 1C.4 | Acceptance evidence ledger, final consumer runs, reviewer acknowledgements and workstream handoff | 1C.1–1C.3 | All A01–A14 pass and all three workstreams accept their final boundaries and next integration responsibilities |

**Gate G1C / Task 1 complete:** the entire A01–A14 table passes against the final combined source revision and artifact hashes, not a selection of earlier successful runs. A failing inherited 1A/1B criterion blocks Task 1 completion and is fixed in its owning component with corresponding compatibility review. Task 1C may correct defects but cannot relax criteria, narrow the fixture universe or remove a codec/contract to obtain a pass.

## 4. Test and fixture strategy

### 4.1 Foundation fixture pack

Each case has a versioned manifest, input bytes/JSON, independently computed expected typed output or error, source/provenance, relevant R-IDs/M-sections and hashes. Include a fixture-index file so tests cannot silently stop discovering a case. Fixture authors record whether bytes were manually reviewed, independently generated or encoder-generated; encoder-generated round trips alone are insufficient.

| Fixture group | Required cases and objective expected values |
|---|---|
| Identity | Same sequence numbers on energy/equity are distinct; wrong run/epoch rejected; connection port reuse differs by incarnation; generated ID golden bytes |
| Arithmetic | `INT64_MIN/MAX`, overflow before scale, zero divisor, rational reduction, negative floor/ceil, tie-even both signs, unit mismatch, unsupported decimal precision |
| Pricing | Negative futures quote, distinct order/display rounding, variable-tick boundary crossing, off-grid exact private allocation and explicit cent residual |
| Denominations | ES/MES/NES 100:10:1; 27 and 127 progress representations; economics fixture frictions 0.95 and 3.55 for the master's selected combinations; do not run an allocator |
| Strategies | Calendar/BF/CF signs, ratio `2*A-B` with target quantum two; split B sources; SA three-leg average 70/71/72 → 71; distinct SA/FS policies; 26-leg serialization; 27-leg rejection |
| Grouped options | All eight pair-shape tags plus short SA/GD definitions; GD buy-SA-4/sell-SA-2 quote 2 and six-leg premium `6*multiplier`; activation timing records/nonextension; no recursive sources |
| Rates/AI negatives | Allocated prices finer than outright ticks; spread-only public prints; AB direct-only; AI >4/mixed tick invalid eligibility; futures UDS cannot gain implied capability |
| FX | Exact inverse 1/0.7400; two 100,000-CAD contracts → USD 148,000 base amount; distinct rounded report quantity/contract equivalent/currency settlement; sign reversal |
| Fund/progress | Exact nominal `(1/5000,1/10000)` contracts/share and `3/10000` progress/share; 0.001-share step; 13.5×0.02=0.27; 13.5×[0.018,0.022]=[0.243,0.297] exceeds ±0.01; separate cash/inventory domains |
| Schedules | Encode expected TWAP cumulative `[6,13,20,27]`, static VWAP releases `[2,6,10,9]`, rational fill progress and outstanding-grant terms; no scheduler implementation |
| Protocol | Hand-reviewed 44-byte header; every message tag; 0-byte through full-frame fragmentation, concatenation, extra trailing bytes, maximum lengths, corrupt counts, unknown version, wrong segment/quantity unit |
| Market/event | A/B duplicate equal/mismatch, two-packet complete event, no EventEnd, direct versus implied domains, snapshot cut/successors, overflow and publication vector with one lagging channel |
| Execution | Native summary plus posting legs plus nonposting allocation view; group fragmentation; duplicate/correction identities; private terminal/public pending; partial-send/cancel-pending/UNKNOWN combination |
| API | Master submission example normalized; same semantic request with reordered JSON; changed original If-Match conflicts; immutable snapshot/core cut and subsequent event cursors; precision/unknown-field errors |
| Evidence | Source→two views→one plan→multiple children; unsent child; TCP split/coalesced/retransmitted byte links; ambiguous trade join; missing source clock; rejected command with no OME stamps |

These are contract/economic validation cases, not assertions that future matchers or schedulers have executed the scenarios. Full family matching, source depletion and partial-fill safety require the independent runtime oracles/tests in later tasks. [M: M§13.2–13.3]

### 4.2 Verification methods

- Compile each public header in isolation and build three independent fixture consumers. Compile-fail checks demonstrate that Money cannot be added to Price, shares cannot be sent as ContractQty, and sequence domains cannot be interchanged accidentally.
- Compare arithmetic/rounding against Python Fraction/Decimal with deterministic boundary and randomized vectors. Avoid reimplementing the C++ algorithm in Python. Verify parse/format identity only in valid declared domains.
- Decode independently reviewed LAB bytes in both languages; require exact byte equality against golden encodings. Test all split points and randomized fragmentations, several frames/read and header/body size corruption. Native SBE conformance is explicitly not inferred from LAB codec tests.
- Validate positive and negative JSON/OpenAPI examples with pinned schema tools; C++ typed validation must agree on syntax and tested semantic errors. Schema alone cannot prove risk or payoff correctness.
- Fuzz pure binary framing/body/group decoders, decimal/rational parsing and config parsing with bounded allocation. Invalid input must yield an error or NEED_MORE without OOB access, undefined behavior, uncontrolled allocation or partial state commit. CI smoke runs each target for at least 60 seconds with a fixed recorded seed/corpus; retain minimized regressions.
- ASan/UBSan runs all ordinary tests. TSan runs the queue/pool ownership tests separately. A two-thread queue test transfers at least 1,000,000 numbered descriptors with a small ring to force wrap/full behavior, checking no loss/duplication/reordering. This verifies the wrapper/topology, not hard real-time performance.
- Exercise content hashing twice from independent consumers; change one material config byte and check identity changes. Change only request JSON formatting and verify semantic command identity stays equal. Corrupt one fixture hash and require failure.
- Export a small trace/byte-association bundle and validate referential integrity, acyclicity, half-open ranges, projection cuts, missing/null semantics and clock compatibility independently of any actual packet capture.

No nanosecond latency or throughput threshold is a Task 1 acceptance criterion. Record compiler, sizes/alignments, configured pool budget and test counts; optional microbenchmarks are informational. The master’s 10k/100k packet experiments and p99 targets require actual components/machines and remain later obligations. [M: M§13.4]

### 4.3 Objectively verifiable acceptance criteria

All items below remain unchanged and are required for eventual **Task 1 completion at G1C**, whether implementation is reviewed in one PR or several subtask PRs. An incremental 1A/1B release is not a waiver or a claim that the whole table has passed:

| ID | Pass condition | Evidence |
|---|---|---|
| A01 | Linux clean/provisioned build reproducible with pinned dependencies; network-disabled configure/build/test succeeds | Commands, lock hashes/image digest and CI log |
| A02 | Public targets compile in isolation and three separate workstream probes link without runtime implementation dependencies | Build artifacts/dependency graph |
| A03 | Numeric/type/rounding cases agree with independent exact oracle; no unchecked overflow or implicit financial-unit conversion | CTest/Python results and compile-fail cases |
| A04 | Immutable catalog and manifests represent every required family/policy category and all four segments/broker; invalid configs/bounds fail before publication | Indexed schema/semantic fixtures and error paths |
| A05 | LAB 44-byte header and all v1 payload tags decode/encode against independent bytes, including partial input and max bounds | Golden vector report and registry/hash |
| A06 | Native-layout capability honestly remains DECLARED until its separate byte audit; no native schema conformance claimed from LAB tests | Capability manifest and explicit next-task dependency |
| A07 | Complete-event, snapshot/watermark, report-group, lifecycle and grant records express every [Task 1B §10](01b-shared-contracts.md#10-failure-semantics-and-invariants) failure case | Positive/negative probes; no fake reducer readiness |
| A08 | OpenAPI covers every M§7 endpoint and shared decimal/ID/error/idempotency/ETag/cursor schemas; examples validate | Schema/reference validation report |
| A09 | Trace/clock/health/archive records preserve multi-parent DAG, unknown quality and many-to-many raw byte spans; truth fields absent from engine-facing schemas | Independent trace validator and schema boundary check |
| A10 | Queue wrapper passes full/wrap/1M ordered-transfer and TSan tests; stale ownership handles are refused | Sanitizer/test logs |
| A11 | ASan/UBSan suite and fixed-duration parser fuzz smoke pass with no unresolved findings | CI artifacts, seed/corpus IDs |
| A12 | Run fixtures are self-contained, deterministic, hash-verified and executable without CME, broker credentials or GCP | Offline fixture-run command and expected outputs |
| A13 | All three workstreams accept their contracts, v1 compatibility baseline, error semantics and next integration responsibilities | Review record/checklist in implementation PR |
| A14 | No trading service, matching/routing algorithm or cloud infrastructure was smuggled into this foundational implementation | Scope review and dependency diff |

Required developer commands, to be supplied by the implementation, are CMake configure/build/CTest through the named presets, `python -m unittest discover -s tests/reference`, schema/fixture validation through a single documented `tools/check_contracts` entry point, and a non-sending `atlas-contract-probe` command that validates a fixture bundle and emits normalized records. A failed check exits nonzero with stable error code/path; successful probes print their contract/config hashes and explicitly say `CONTRACT_ONLY`. They never claim trading readiness.

### 4.4 Acceptance ownership across subtasks

The table below allocates implementation and evidence responsibility; it does not replace or modify any A01–A14 pass condition. All criteria receive final combined verification in 1C. Evidence may be reused only when its source, dependency and artifact hashes still match the final baseline and its scope satisfies the complete criterion; affected checks are rerun after changes.

| Criterion | Deliverable/evidence established in 1A or 1B | Task 1C closure |
|---|---|---|
| A01 | 1A toolchain/locks/offline build for available targets; 1B extends targets | Reproduce the full combined offline build with exact pins |
| A02 | 1A primitive/reference consumers; 1B all public targets and three boundary probes | Compile every public header independently and verify the complete dependency graph/consumers |
| A03 | 1A numeric/type/rounding implementation and focused independent checks | Complete boundary/randomized oracle and compile-fail coverage |
| A04 | 1A immutable catalog/configuration and family metadata; 1B operational schema/artifact bindings | Complete all-family positive/negative and bound/error-path validation |
| A05 | 1B LAB registries/codecs and independent release vectors | Full byte, split/chunk, maximum-bound and malformed-input matrix |
| A06 | 1A capability metadata; 1B native-layout manifest schema/dependency statement | Audit honest DECLARED capability and absence of unsupported conformance claims |
| A07 | 1B event/recovery/execution/grant/lifecycle structures and focused examples | Cover every [Task 1B §10](01b-shared-contracts.md#10-failure-semantics-and-invariants) case with independent positive/negative probes |
| A08 | 1B complete OpenAPI/JSON schemas and focused examples | Complete endpoint/reference/normalization/error validation |
| A09 | 1B observability/health/archive contracts, exporter and representative integrity checks | Complete DAG, clocks, quality, byte-range and truth-boundary audit |
| A10 | 1B queue adapter, owner/pool handles and focused FIFO/full/wrap checks | Required 1M transfer, TSan and stale-handle coverage |
| A11 | 1A test/sanitizer/fuzz infrastructure; 1B adds its parser targets/corpora | Full ASan/UBSan, separate TSan and every fixed-duration fuzz smoke threshold |
| A12 | Self-contained 1A/1B fixtures and their hashes | Complete deterministic offline fixture runner, independent outputs and corruption checks |
| A13 | Affected-consumer acknowledgement on each incremental release | Final acceptance by all three workstreams, consolidated compatibility baseline and handoff record |
| A14 | Scope/dependency review in each subtask | Verify the full final change contains only the authorized foundation deliverables |

The fixture groups in [§4.1](#41-foundation-fixture-pack) are allocated similarly: 1A supplies financial/identity/definition/configuration cases; 1B supplies operational/protocol/API/evidence cases; 1C completes and jointly validates **all** listed groups. Split cases stay explicit: 1A's 26-leg definition validation does not satisfy 1B/1C serialization checks, and a configured profile is not evidence of matching. Test infrastructure, targeted regressions and independent arithmetic/byte examples accompany their implementation in 1A/1B; comprehensive edge-case, sanitizer, fuzz, compatibility and cross-consumer coverage is a mandatory 1C deliverable.

During incremental delivery the documented validation entry point may select a 1A or released 1B subset. Its output must name that subset and pending 1C checks. Missing future targets are not counted as passing or silently skipped in the full Task 1 check, which requires every [§4.3](#43-objectively-verifiable-acceptance-criteria) criterion. This is development-tool scoping only; it changes no wire, runtime configuration or readiness semantics.

## 5. Failure and invariant coverage

The complete normative failure table and ten invariants are in [Task 1B, section 10](01b-shared-contracts.md#10-failure-semantics-and-invariants). Cover every row with positive/negative probes and validator evidence: startup/numeric failures, A/B/gaps/material events, work versus representation bounds, legal quantities/segments/TIFs, UNKNOWN sends, public holds, duplicate/corrected groups, cancel/fill races, stale jobs/proxy data, overload, capture and restart states.

Record expected scope, outcome/reason, unresolved/reserved quantities and quality. Check complete groups/cuts, exact financial meanings, source multiplicity, ownership/epochs, truth isolation and rejected/unsent-child traceability. Actual reducer behavior remains a future runtime test obligation.

## 6. Incremental freeze and compatibility discipline

The final proposed package and wire versions remain `atlas-contracts/1.0.0` and LAB wire `1`. Subtask/gate labels identify delivery evidence, not alternative wire versions, epoch domains or product capabilities. Before final release, consumers pin source revisions and the hashes of their released contract subset; they do not assume different incremental bundles with a common planned package name are byte-identical.

Compatibility snapshots begin when a subset is first released in 1A/1B. Task 1C verifies and consolidates them; it does not establish compatibility protection for the first time. Later additive work must not alter an already consumed definition. Any required material change follows [Task 1B §7.5](01b-shared-contracts.md#75-compatibility-and-change-rules), updates the reviewed baseline and impacted consumers together, and is reverified in 1C. Record outstanding qualification work separately from unresolved architecture: a released subset has no undecided material fields, units, tags, dependencies or semantics.

## 7. Cross-team integration and handoff

Handoffs occur at G1A, at each dependency-complete 1B contract release, and at G1C. The **final** versioned bundle remains unchanged in scope: headers/static libraries, wire registry and independent vectors, API/JSON schemas, manifest/catalog/profile fixtures, trace/health/byte-range examples, compatibility baseline, error catalog, build instructions and acceptance results. Each workstream consumes its incremental subset from a clean checkout with scoped offline checks, then runs the full bundle/checks for the final handoff.

| Workstream | Earliest usable handoff and independent work it enables | Additional 1B contracts needed for boundary-dependent work | Must supply at next runtime integration |
|---|---|---|---|
| Execution engine | G1A: financial/reference/configuration consumers, internal economics/rule preparation and native-layout audit preparation | Market-data subset for decoder/complete-event/recovery/ticker integration; execution subset for core/OMS/grants/planner/risk interfaces; API/observability subsets for external commands and stage hooks | Native-layout manifest and reviewed bytes; source/view/job/report stage hooks; grant/risk/ledger and epoch/fence tests |
| Exchange simulator | G1A: independent event-kernel/book/matching-policy work using stable instrument economics and profiles | Execution/session subset for gateway/broker/reports; market-data subset for LAB/native publishers and recovery; observability subset for stage/truth exports; public observation contracts for WS/REST | Independently derived executions, event/publication cuts, authoritative account snapshots, gateway/OME stamps, separate truth artifacts and fault controls |
| GCP/data/analytics/API | G1A: build/configuration/topology tooling, exact numeric/identity conventions, capture/deployment preparation | API subset for HTTP/SSE adapter; execution/market-data identities and observability subset for message indexes, byte joins, health, importer/report and measured integration | Actual HTTP client/server tests, collector-ready probe/health, byte extraction and correlation quality tests, private sealed archive and real mirror qualification |

These are dependency permissions within the development plan, subject to separate authorization for application work. A team must not guess an unreleased message layout, command state or trace field because it has received 1A. Conversely, a released subset does not require a team to wait for unrelated schemas/codecs or the final 1C run before using its stable contract. G1C supplies comprehensive qualification and final acceptance, not the first opportunity for integration.

First runtime integration uses energy and equity endpoints with independent sessions, one external API parent path, definitive acknowledgements/fills and a trace linked to actual captured bytes. Broker and complex family scenarios follow without changing foundational units or packet association semantics. This integration is **not** completed by probes or local JSONL evidence. The GCP topology remains the master’s three-VM, consumer/producer-VPC NSI direct-mode design with UDP unicast A/B, private storage and separate API security; no deployment shortcut is relabeled as GCP mirrored capture. [M: M§6.2, M§12.2]

Assign one accountable owner for each shared registry and require affected consumers' approval on material changes. A team may add internal data structures without review of other teams if public contracts are unchanged. A new wire field/unit/state requires a reviewed versioned change and simultaneous fixture updates. Freeze each applicable v1 boundary and its imports before independent network implementation against that boundary, then integrate continuously; do not permit three unpublished protocol forks. Track the source/hash and qualification status of every incremental handoff, and consolidate those records at G1C.

## 8. Subsequent runtime integration

The native-layout audit and first real API→engine→energy/equity socket→capture path remain the immediate **next integration dependencies**, assigned at the relevant incremental handoff and confirmed at final handoff. They need not await unrelated foundation qualification to begin separately authorized preparation, and must not wait until the final release week. Native byte integration still requires its audited layout manifest; runtime qualification still requires all applicable foundation/runtime gates. Match/candidate implementations and complete recovery/ledger reducers have their own reviewed task specifications, consuming the released contracts. [M: M§12.1–12.2]

## 9. Assumptions, open items and completion record

Retain the [overview technical basis, open items and risks](01-foundations.md#4-assumptions-unresolved-decisions-and-technical-risks). A failed check cannot be resolved by narrowing its universe, removing a codec/contract, weakening a bound/invariant or changing the architecture. Required fixes receive compatibility review and affected checks rerun against final hashes.

The final record identifies combined source and lock/schema/configuration/fixture hashes, commands/results, independent vector provenance, sanitizer/fuzz seeds/corpora, compatibility comparisons, A01–A14 evidence and three-workstream acknowledgement. Open qualification work blocks G1C. Native conformance, real network execution and GCP mirrored qualification remain explicitly assigned subsequent gates. No application implementation is authorized by this document update.
