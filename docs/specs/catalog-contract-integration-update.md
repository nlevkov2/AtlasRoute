# AtlasRoute catalog and shared-contract integration update

**Status:** Proposed for review; specification only. No implementation is authorized by this document.

**Date:** 4 December 2026. **Proposed package:** `atlas-contracts/2.0.0`. **LAB wire:** retain version 1. **Native layout:** CME MDP 3.0 schema ID 1, version 13, explicitly bounded subset. **Shared scenario format:** `atlas-scenario/1`.

## 1. Authority, evidence, and scope

This document proposes a successor under the material-change rules in [Task 1B §7.5](01b-shared-contracts.md#75-compatibility-and-change-rules), subject to review. Requirements come from the [master specification](../AtlasRoute_Engineering_Specification.md), especially §§2.3, 5.2, 8.3–8.4, 9, 11.4, and 13; [foundation overview](01-foundations.md); [Task 1A](01a-core-foundations.md); [Task 1B](01b-shared-contracts.md); [Task 1C](01c-validation-handoff.md); and [ownership](../contracts/ownership.md) and [protocol documentation](../contracts/task1b-protocol.md). The master SHA-256 is `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`.

The inspected implementation repository is `/Users/natelevkov/AtlasRoute/AtlasRoute`, with shared contracts at `0d4cde0d06cdee0f406771646f441dcf9e63fc99`. No applicable `AGENTS.md` was present in its ancestor directories or tracked tree. The documentation workspace is a separate repository; implementation paths below are relative to the implementation repository.

The simulator baseline is [PR #3](https://github.com/Richzou-zz/AtlasRoute/pull/3), `marketlab/core-gaps` at `e25b8fb64673a528f896d763217487000310d4e9`, verified against GitHub on the review date. Its prerequisite stack is:

| Dependency | Pinned revision | Relevant contribution |
|---|---|---|
| [PR #1](https://github.com/Richzou-zz/AtlasRoute/pull/1), `marketlab/background-generator` | `b01e986fb81175793cb980a83746a6fda7984af3` | Event kernel, books, gateway/TCP, seeded background market |
| [PR #2](https://github.com/Richzou-zz/AtlasRoute/pull/2), `marketlab/implied-matching` | `fa76634bd795a00ca0aca5cd0a997ad900ec486f` | A/B market data and implied matching |
| Shared-contract merge into PR #3 | `4d06b114bc9a1d82eac2c7477215dd7bede2ee36` | Imports the Task 1A/1B contract baseline |
| Simulator shared-wire work | `3f2f07dafa3c16102d28cdd66854d5b55c8b04ea`, `6595c65fba77ed0bdd4bd1f672932e366f867527` | Gateway, LAB MD, snapshots, exact configuration/catalog bindings |
| CME encoder | `49af623d858616b2aaa397005a2f5eef8cfb7785` | SBE packet generation and independent Python inspection |
| Rates integration | `731145148317ec97d131dab83ca5e78d4e6e80cd`, PR #3 head | Rates endpoint and strategy/leg scale conversion |

Statements labeled **Current** describe these revisions, not a completed qualification. **Required** specifies the proposed result. Defaults and numerical settings are **LAB decisions**, including the requested T and K assignments; they do not establish current CME product settings. Source code and existing test assertions were inspected for this specification; their test suites were not rerun. Native schema source bytes were not reacquired, and PR claims of passing tests are not new test results.

The user's agreed financial decisions take precedence over the erroneous PK/AB/AI anchors and provisional interpretations in PR #3. Preserve the separation among exchange evidence, simulator matching support, native publication support, and engine decoder readiness. This proposal neither completes the entire master plan nor enables production exchange connectivity.

## 2. Current behavior and required changes

| Area | Current | Required |
|---|---|---|
| Native manifest | `NativeLayout` requires `capability=DECLARED`, `audited=false`, and zero enabled trading channels | Versioned, audited layout metadata; independently scoped publisher and decoder capabilities; bind native publication channels |
| Native publication | `CmePublisher` converts committed LAB packets to native bytes; live `LiveExchange` sends only ALMD | Publish canonical native packets on configured A/B sockets, with separate definition/snapshot streams and explicit cuts |
| Channel lookup | `channel_binding(shared, segment)` returns the first channel in that segment | Select by channel ID, format, and feed purpose; adding a second format must never redirect LAB traffic |
| Native packet identity | Shared `MessageKey` has run/channel/epoch/sequence/ordinal but no feed kind | Register a distinct channel ID for each incremental, definition, and snapshot stream; retain existing identity fields |
| Trading-run validation | `load_run_manifest` unconditionally ends with `TRADING_CAPABILITY_UNAVAILABLE` | Structural validation plus consumer-specific capability validation; publisher readiness must not require an engine decoder |
| Matching | All 84 instruments use policy 1/F; O/Q participation minima are zero; every LMM stage is `options_only=true` | Assign A to SR3 futures, T to configured packs, K to new 6E/6C calendars; add futures-enabled LAB LMM policies and O/Q threshold |
| Calendars | CL calendar 48 and rates calendar 61 only cover M1–M2 | Add M2–M3 and explicit BF-from-two-calendars recipes, source economics, and reports |
| Mixed ticks | SR3 M1–M4 each tick 0.0025; existing spreads tick 0.01 | Add independent coarse-leg fixtures; retain the original underlying tick schedules, including the AI positive case |
| Financial allocation | PK uses its own erroneous reference 2 and divisor 1; AB/AI reference 2 despite leg references 70; report allocation occurs after matching | Correct PK average-change formula/baseline, AB/AI references, explicit allocation modes, and validate all prices before commit |
| Corrections | Simulator reverses/replaces economic postings while keeping its order fill counter | Preserve historical counters and terminal child state; reverse corrected positions and parent economic progress, then reconcile risk before any new authorization |
| Futures cash | PR #3 FuturesAccount changes cash only through fees; futures execution groups have no settlement rows | Preserve that model: futures notional, entry-price valuation and margin charges are not purchase-cash postings; reverse only actual recorded cash settlements |
| Scenarios | Strict simulator-owned `marketlab-scenario/1`; file SHA in simulator journal identity | Shared typed/schema contract, manifest-bound exact bytes, bounded load/admission, migration, and deterministic application |
| Foundation scripts | `fault_script.events` has `maxItems=0`; workload permits only `NONE_CONTRACT_ONLY` | Preserve these v1 artifacts; new runtime scenarios are a separate artifact role |

Specific implementation traps must be addressed, not hidden by metadata:

1. `lab_segments.cpp::allocation_profile` skips options-only LMM stages on futures, even if the algorithm letter is T/K. `Catalog::create` currently requires that restriction. Changing a letter alone leaves the stage inactive.
2. `SegmentEngine::compile_depth_one` builds strategy/underlying routes. Depth-two replacement rejects opposite uses of one leaf and is not an explicit BF-from-calendars compiler. Merely adding a calendar cannot establish the required route.
3. `SegmentGateway::execution` allocates direct leg prices after matching, then posts the economic group. The proposed financial refusal must happen before book consumption, publication, and account changes.
4. `CmePublisher` selects instruments by the catalog's LAB `layout_channel`; a separate native channel ID needs an explicit source-channel mapping. Its existing definition/snapshot functions also restart packet sequences on each invocation.
5. Native truth logging cannot read the ALMD sequence offset 40. Native sequence is at offset 0. Transport errors currently ignored by `ABFeed` must become observable failures.
6. Scenario algorithm overrides currently leave published `MatchAlgorithm` unchanged. The effective policy must be the one encoded in definitions and hashed for the run.

## 3. Versioning, representation, and identity rules

### 3.1 Version boundaries

Mandatory manifest fields, native capability meaning, and the corrected PK economics are material changes under Task 1B §7.5. Use `atlas-contracts/2.0.0`, new `contracts/schemas/foundations-v2.schema.json`, `contracts/shared-v2.schema.json`, `contracts/native-layout-v2.schema.json`, and `contracts/scenario-v1.schema.json`. Keep all v1 schemas, wire registries, independent vectors, and `contracts/baselines/` immutable. New compatibility snapshots go under `contracts/baselines/v2/` after review.

Use a new corpus at `scenarios/catalog-contract-v2/`, containing `foundation/`, `native/`, `scenarios/`, a configuration, run manifests, and bundle indexes. Do not regenerate or overwrite `scenarios/foundations/` or `scenarios/shared/foundation/`. The new generator is `tools/generate_catalog_contract_v2.py`; legacy generators remain available for their pinned revisions. C++ loading selects an explicit trusted schema version/hash compiled into the binary. An untrusted bundle cannot substitute a permissive schema.

LAB gateway, ALMD, ALRC, and ATJR versions/tags remain unchanged where their actual serialized fields retain their meanings. Native bytes contain no LAB extension fields. Newly admitted native channel cuts already fit `ChannelCut`. A new JSON artifact does not itself require a binary tag. If implementation discovers a required binary material change, stop that chunk for a reviewed wire-version amendment; never silently repurpose a v1 field.

Native stream identity uses distinct registered ChannelIds (§4.4), so `MessageKey`, `ChannelCut`, physical observation and native packet-header layouts need no feed-kind extension. V2 normalized execution/projection and account-recovery JSON have separately versioned fields/semantics in §6.4; do not add them to or reinterpret historical counters in LAB wire v1. Its existing Correction association and EconomicGroup carriers are sufficient for reversal/replacement. Journal replay retains those original private-report inputs and rebuilds corrected reducer state; a serialized v2 projection/checkpoint must identify its v2 payload/schema and must not be loaded as a v1 checkpoint. Previous draft manifests using one channel ID for all three native streams, preserving busted parent progress, or treating futures notional as an actual cash transfer must be regenerated, not accepted as compatible v2 inputs. This cash-example correction preserves the pinned simulator's fees-only futures model; it does not migrate that model to purchase-price or variation-margin settlement.

Preserve existing instrument IDs. Changed definitions increment `definition_version`; new-corpus catalog epoch is 2. Existing recipe IDs survive unchanged definitions; changed recipes increment their version and pin the new source definition versions. New IDs are reserved below. Static economics changes require a new run/config fence, not an intrarun update.

### 3.2 Common field conventions

Inherited fields retain their documented v1 types unless explicitly changed here. IDs are the existing 128-bit lowercase hex byte representation; registry IDs are JSON integers within their declared unsigned range. Quantities, counts explicitly marked `u64str`, durations, and large sequence numbers are canonical decimal strings. `u64str` means 0 through `UINT64_MAX`; native quantities and simulation times are further bounded by `INT64_MAX`. `i64str` is a canonical signed decimal integer. Prices are exact decimal strings in whole named quote units, never binary floating point. Rationals use reduced `{ "n": "...", "d": "..." }`, with positive denominator. Hashes are nonzero lowercase SHA-256 strings, 64 hex digits. All objects are closed; unknown material fields, duplicate JSON keys, nonfinite numbers, invalid UTF-8, excessive depth, overflow, and unresolved references fail.

### 3.3 Exact hashes and migration identities

Continue hashing exact file bytes. Preserve the existing root calculation: compact sorted JSON entries `{length,path,sha256}`, lengths as strings, entries ordered by UTF-8 path bytes; the root descriptor is excluded from its own index. Roles remain in the descriptor and must be validated even though the existing root algorithm hashes the file entries. Do not introduce a self-referential manifest hash.

Every v2 runtime manifest includes exact artifact references for `CATALOG`, `PROFILES`, `RULES`, `EVIDENCE`, `CALENDARS`, `FEES_MARGIN`, `HOLDINGS_SCENARIOS`, `VOLUME_PROFILES`, `FIXTURES`, `BUILD_LOCK`, `CONFIG_SCHEMA`, `SHARED_SCHEMA`, `LAB_SCHEMA`, `NATIVE_LAYOUT`, `NATIVE_BYTE_LAYOUT`, `SCENARIO_SCHEMA`, and `SCENARIO`. Legacy workload/fault artifacts may be present for provenance but are not an additional runtime event stream. Artifact references retain `{role,path,length,sha256}`; role uniqueness is required. The configuration and result identify the exact scenario, native manifest, layout, catalog, rules, and profiles used. Source/build identities are recomputed after the source change and distinguished from artifact identities.

Add required v2 `RunManifest.selection`, a closed object with `instrument_ids` (sorted distinct InstrumentId array, 1–128), `profile_ids` (distinct ProfileId array, 1–128), `publication_channel_ids` (distinct ChannelId array, 1–16), and `engine_channel_ids` (distinct ChannelId array, 0–16). Every selected recipe's target and sources must belong to the instrument selection; only recipes permitted by the selected profiles are active. Referenced underlying definitions are selected too. A native publication allowlist is a subset of this selection; engine channels must be among published channels. Extra catalog definitions remain available for static validation without being silently enabled. Reject a selected unsupported instrument/recipe instead of skipping it. These selections, including an empty native engine selection for a publisher-only run, are mandatory hashed behavior.

Known input identities, measured from inspected files:

| Input | SHA-256 |
|---|---|
| v1 catalog, 271,302 bytes | `bb337654aa10bffef0284571ff87d8dc245fe787b83b2dbc224c25c8f00740bb` |
| v1 financial schema | `2b54c7616acd985ea24fd0ba2c825d17de46a4f0534558b623385ad7c708c4aa` |
| PR #3 `marketlab/cme-mdp3-v13.json`, 30,285 bytes | `7e5b4c7607c3f3f830e6070209463fe7bffaf055311e2f1605e7134fe19f0eff` |
| CME XML identity recorded by PR #3, 146,935 bytes; not reacquired here | `f45ebadf65ccb1a2d416f00ee755480072ecff030970cc170a78540541d78d60` |

New output hashes cannot be known until implementation produces final bytes. The implementation must deliver `evidence/catalog-contract-v2-identities.json` listing old/new path, role, length, SHA-256, bundle roots, source revisions, and reason for change. Required affected identities include catalog, rules, profiles, versioned projection/recovery/analytics schemas, native layout and flattened channel registry, scenario files and correction policies, configuration, clock registry, run manifests, regenerated definitions/snapshots/vectors, migrated trace/index/replay artifacts, and the outer bundle. No placeholder hashes are admissible. Whitespace-only scenario edits change the run identity; a separate optional normalized-event digest is diagnostic, never the artifact hash.

## 4. Native CME publication and layout contract

### 4.1 Supported subset and source provenance

Pin schema ID **1**, schema version **13**; no automatic acquisition of a newer production layout. PR #3 derived its descriptor from [CME's version-13 XML location](https://www.cmegroup.com/ftp/SBEFix/Production/Templates/templates_v13.xml). Retain its recorded source length/hash and the derived descriptor hash above. Acquisition and audit are separate facts. The implementation must verify the XML identity through authorized local acquisition or a retained verified source, audit the generated descriptors, and supply independent byte evidence before marking a capability TESTED. The source URL alone is not proof of content or conformance.

| Template | Name | Root block bytes | Ordered repeating groups: entry bytes / dimension bytes | Support |
|---|---|---:|---|---|
| 30 | SecurityStatus30 | 30 | none | Publish/decode security state |
| 46 | MDIncrementalRefreshBook46 | 11 | NoMDEntries 32/3; NoOrderIDEntries 24/8 | Explicit/implied MBP; second group empty in simulator |
| 48 | MDIncrementalRefreshTradeSummary48 | 11 | NoMDEntries 32/3; NoOrderIDEntries 16/8 | Trade summaries; second group empty |
| 52 | SnapshotFullRefresh52 | 59 | NoMDEntries 22/3 | Sequence-consistent snapshot loops |
| 54 | MDInstrumentDefinitionFuture54 | 224 | NoEvents 9/3; NoMDFeedTypes 4/3; NoInstAttrib 4/3; NoLotTypeRules 5/3 | Futures definitions |
| 56 | MDInstrumentDefinitionSpread56 | 255 | Above four groups, then NoLegs 18/3 | Listed strategy definitions |

Template **55** is present in the derived JSON but is **not** implemented by the publisher and must not be advertised as supported. Template 37/electronic volume, MBO/order-level entries, accurate trade order counts/aggressor sides, options, and the fund are outside this subset. Fields unavailable from the LAB source retain the explicit unknown representation below. A supported template with a nonempty unimplemented order group is material unsupported input, not silently discarded.

Publication allowlists include only futures/strategies actually loaded by that simulator build. No native definitions for unmatched options or fund, and no implication eligibility inferred from successful encoding. `SecurityExchange=XLAB`; `SecurityID` is the LAB instrument counter, positive and below `INT32_MAX`, mapped by a hashed instrument table. It is never asserted to be an actual CME security ID. Long aliases use the existing deterministic `LAB:ID:<counter>` wire symbol with the full mapping retained in the sidecar.

### 4.2 NativeLayout v2 exact additions

`NativeLayoutV2` replaces the v1 all-or-nothing declaration with these required fields:

| Field | Type and rule |
|---|---|
| `manifest_version` | integer constant 2 |
| `format` | constant `CME_MDP3_V13_LAB` |
| `layout_id` | constant `CME-MDP3-S1-V13-ATLAS-LAB-1`; changes when descriptor semantics change |
| `schema_id`, `schema_version` | integers 1 and 13 |
| `source` | `{url:string, length:u64str, sha256:Hash, retrieval_status:NOT_ACQUIRED\|ACQUIRED_UNAUDITED\|AUDITED, retrieval_utc:string}`; UTC may be `UNKNOWN` only while not acquired |
| `byte_layout` | artifact reference, role `NATIVE_BYTE_LAYOUT`; exact derived JSON bytes |
| `publisher`, `engine_decoder` | separate existing `LocalSupport` objects `{state,feature,version,test_references}`; state DECLARED/IMPLEMENTED/TESTED; features `cme-mdp3-publisher` and `cme-mdp3-engine-decoder` |
| `enabled_publication_channels`, `enabled_engine_channels` | separate arrays of distinct nonzero registered stream ChannelIds, each max 16; publication includes incremental/definition/snapshot IDs, engine trading includes incremental IDs only and requires their registered auxiliary streams |
| `supported_templates` | exactly `[30,46,48,52,54,56]` for this layout; descriptor presence alone grants no support |
| `required_semantics` | existing six semantic names, all present |
| `layouts` | six descriptors with schema/template/root length; ordered group dimensions; complete field offsets/types/widths/nulls/exponents; operation and event mappings |
| `unsupported_template_policy` | `INVALIDATE_KNOWN_SCOPE_ELSE_CHANNEL` |
| `harmless_skip_templates` | empty by default; additions require named non-book semantics, exact layout, and review |
| `audited` | boolean describing layout audit, independent of either binary's implementation state |

Each field descriptor requires `name`, `offset` (body/group relative, zero based), `primitive`, `length` (element count), `presence` (`REQUIRED`, `OPTIONAL`, `CONSTANT`), `semantic`, and optional `null`/`exponent` only when defined by the pinned source. Constant fields consume zero bytes. Group descriptors require `name`, `entry_block_length`, `dimension_length`, `block_length_offset=0`, `block_length_width=2`, `count_offset`, `count_width=1`, `max_count=255`, ordered fields, and padding intervals. For dimension length 3, `count_offset=2`; for length 8, `count_offset=7`. Require nonoverlap, exact block consumption including declared padding, and integer-safe `count*block_length` checks. Import every field of the six templates from the pinned descriptor; do not author a reduced map containing only currently interesting fields.

Retain v1 `NativeLayout` validation unchanged. A v2 publisher can be TESTED while `engine_decoder.state=DECLARED` and `enabled_engine_channels=[]`. The layout starts unaudited until implementation supplies its audit. No capability is marked implemented by this specification.

### 4.3 Packet framing, fields, scales, and nulls

All native integers are little endian. UDP payload starts with **12 bytes**: `MsgSeqNum:u32` at 0 and `SendingTime:u64` UTC nanoseconds at 4. Every message begins with **10 bytes**: `MsgSize:u16` at 0, then SBE `blockLength:u16`, `templateId:u16`, `schemaId:u16`, `version:u16` at 2/4/6/8. `MsgSize` includes all ten header bytes and all groups. Require `MsgSize>=10`, full datagram containment, exact schema/version/root lengths, and no trailing unaccounted bytes. A message cannot straddle datagrams. A matching event may span messages and datagrams. Keep the simulator's **1,420-byte** maximum UDP payload; pack/split repeating entries without splitting one message or row. Zero-length groups still carry their complete dimension header.

Key body-relative fields, frozen by the inspected layout:

| Template/group | Fields at byte offsets |
|---|---|
| 30 | TransactTime u64@0; SecurityGroup char[6]@8; Asset char[6]@14; SecurityID i32@20; TradeDate u16@24; MatchEventIndicator u8@26; SecurityTradingStatus u8@27; HaltReason u8@28; SecurityTradingEvent u8@29 |
| 46/48 root | TransactTime u64@0; MatchEventIndicator u8@8; two declared padding bytes |
| 46/NoMDEntries | MDEntryPx i64@0; MDEntrySize i32@8; SecurityID i32@12; RptSeq u32@16; NumberOfOrders i32@20; MDPriceLevel u8@24; MDUpdateAction u8@25; MDEntryType char@26; TradeableSize i32@27; padding@31 |
| 48/NoMDEntries | MDEntryPx i64@0; MDEntrySize i32@8; SecurityID i32@12; RptSeq u32@16; NumberOfOrders i32@20; AggressorSide u8@24; MDUpdateAction u8@25; MDTradeEntryID u32@26; padding@30–31 |
| 52 root | LastMsgSeqNumProcessed u32@0; TotNumReports u32@4; SecurityID i32@8; RptSeq u32@12; TransactTime u64@16; LastUpdateTime u64@24; TradeDate u16@32; MDSecurityTradingStatus u8@34; limit/variation prices i64@35/43/51 |
| 52/NoMDEntries | price i64@0; size i32@8; order count i32@12; rank i8@16; reference date u16@17; OpenCloseSettlFlag u8@19; SettlPriceType u8@20; MDEntryType char@21 |
| 54/56 common identity | Exchange char[4]@19; group char[6]@23; asset char[6]@29; symbol char[20]@35; SecurityID i32@55; ApplID i16@15; MarketSegmentID u8@17 |
| 54 prices/policy | MatchAlgorithm char@82; MinTradeVol u32@83; MaxTradeVol u32@87; MinPriceIncrement decimal@91; DisplayFactor decimal@99; UnitOfMeasureQty decimal@140 |
| 56 prices/policy | SecuritySubType char[5]@79; MatchAlgorithm char@85; MinTradeVol u32@86; MaxTradeVol u32@90; MinPriceIncrement decimal@94; DisplayFactor decimal@102 |
| 56/NoLegs | LegSecurityID i32@0; LegSide u8@4 (1 buy, 2 sell); LegRatioQty i8@5 (positive magnitude 1–127); LegPrice i64@6; LegOptionDelta i32@14 |

The full hashed descriptor is authoritative for the remaining definition and group fields. Definition groups retain declared leg order and actual signed contract ratios, maturity, quantity bounds, tick, effective matching algorithm, and GBX/GBI depth. Eligibility bits describe the LAB profile only. Futures `UnderlyingProduct` values remain energy 16, equity 5, rates 14; the LAB market segment identity is explicit.

Use exact conversions. If catalog whole price is `p`, scale is `s`, and `I=p*10^s` is its integer quote coefficient, PR #3 writes price mantissa `M=I*10^9` with decimal exponent -9. Definition DisplayFactor mantissa is `D=10^(9-s)`, also exponent -9. Therefore whole price is `M*D/10^18 = I/10^s`. MinPriceIncrement uses the same quote coefficient convention. Multipliers/UnitOfMeasureQty use their own whole-unit decimal conversion. Require `s<=9`, exact conversion and no sentinel/overflow collision; never treat the mantissa alone as the whole financial price. Test scale-2 CL, scale-4 rates, and the fixture FX scales independently. Replace the current Python parity check's `float`/`round` conversion with `Fraction` or `Decimal`.

Nulls are field-specific: optional i64 price `INT64_MAX`, optional i32 `INT32_MAX`, optional u32 `UINT32_MAX`, optional u64 `UINT64_MAX`, optional u16 `65535`, optional u8 `255`, optional i8 `127`; `SettlPriceType=0x80` is the existing unknown-settlement encoding. Do not generalize these sentinels onto required fields. Required trade size/price cannot be null. Simulator book/snapshot order count is optional null; required trade NumberOfOrders remains 0 with meaning **unavailable**, never an observed zero counterparties. AggressorSide remains 0/unknown for compatibility with this publisher, rather than an inferred buy/sell; the adapter normalizes it to absent. MDTradeEntryID is null. Nonempty order-level groups are unsupported. Date is UTC days since the Unix epoch with explicit bounds. Fixed strings are NUL padded and bounded; invalid enum values or material unknown values refuse the affected input.

Book types `'0'/'1'` are explicit bid/ask, `'E'/'F'` implied bid/ask. Actions 0/1/2 map to insert/change/delete by **one-based rank**, shifting deeper ranks on insert/delete. Change cannot silently move a price; a move is delete/insert. Clear-side emits legal deletes; deletion rows may retain old positive quantity as PR #3 does, with delete semantics decisive. Validate depth, ranks, sorted sides, required prices/sizes, and update sequence before applying. Status codes normalize 4 CLOSED, 21 PREOPEN, 17 OPEN, 2 HALTED, 18 EXPIRED; 20/other documented unknown maps UNKNOWN and cannot enable matching.

MatchEventIndicator bit 0 marks final trades, bit 2 final explicit quotes, bit 4 final implied quotes, and bit 7 end of matching event. Only bit 7 closes the incremental event. Publisher emits statuses, trades, explicit book changes, then implied changes, setting the appropriate final-category flags and exactly one final end bit. No provisional commit after one category. Events with no native-supported records produce no empty native event or new packet sequence; retain an internal committed-event-to-cut mapping for fences. Definition loops have their own final flag; snapshots use full-loop report counts and the frozen incremental cut, not an invented incremental end flag.

### 4.4 Run-manifest channel bindings

Retain LAB channels 1–4 and all existing LAB endpoints. Allocate **distinct stream ChannelIds** for native incremental, definition, and snapshot feeds. For segment `s=1,2,3`, use incremental `100+s`, definition `200+s`, and snapshot `300+s`:

| Segment | Incremental ChannelId | Definition ChannelId | Snapshot ChannelId |
|---|---:|---:|---:|
| Energy | 101 | 201 | 301 |
| Equity | 102 | 202 | 302 |
| Rates | 103 | 203 | 303 |

A rates-only native fixture enables publication IDs `[103,203,303]`; its engine trading selection may be empty or `[103]`. The full fixture registers nine native streams plus four LAB channels, **13 total**, within the existing 16-channel bound. The FX calendar fixture initially uses LAB channel 4; native 104/204/304 are not advertised before their subset is tested. The catalog retains its primary LAB `layout_channel` and `format`; dual publication and native auxiliary streams are manifest bindings, not new instrument namespaces.

V2 `ChannelBinding` keeps `id`, `segment`, `epoch`, `path_a`, `path_b`, `recovery`, `format`. For `format=DOCUMENTED_SUBSET`, require `native` with exactly:

| `native` field | Type / meaning |
|---|---|
| `layout_id`, `layout_sha256` | layout identifier above and exact `NATIVE_LAYOUT` artifact hash |
| `source_channel_id` | LAB channel ID in the same segment; no cycles or native-to-native source |
| `definition_channel_id`, `snapshot_channel_id` | distinct nonzero u32 ChannelIds, different from the parent incremental `ChannelBinding.id` and every LAB/native registered channel; defaults `200+s` / `300+s` |
| `instrument_ids` | sorted distinct 128-bit IDs, 1–128; eligible subset of the loaded source channel |
| `definition_a`, `definition_b`, `snapshot_a`, `snapshot_b` | inherited EndpointBinding, same segment, UDP_UNICAST |
| `definition_interval_ns`, `snapshot_interval_ns` | positive i64-bounded u64str; proposed 1,000,000,000 each |
| `max_datagram_bytes` | integer 1420 |
| `recovery_mode` | `LAB_ALRC_NATIVE_CUT_V1` |

LAB channels prohibit `native`. A native `ChannelBinding` describes an incremental channel and owns the two auxiliary stream bindings above. The loader must flatten each binding into three immutable `ResolvedChannelStream` records with exact fields `{channel_id, channel_epoch, segment_id, feed_kind, incremental_channel_id, path_a, path_b}`; the auxiliary epoch equals its owning incremental epoch. `feed_kind` is manifest metadata INCREMENTAL/DEFINITION/SNAPSHOT, not a new packet-identity field. Reserve all three IDs in one global registry before validating selection, clocks, faults or observations. Auxiliary IDs need no duplicate top-level ChannelBinding or invented recovery endpoint, but **do** count toward the channel bound and must resolve anywhere a ChannelId is accepted. EndpointId is a separate typed namespace; equal numeric endpoint/channel values are not packet-identity collisions.

LAB `recovery` remains ALRC over TCP. Native `recovery` serves a normalized MarketSnapshot whose complete-event cut belongs to the **incremental** channel, e.g. 103, never the delivery channel 303. This is a LAB recovery facility, not CME recovery certification. Native template-52 packets have delivery/message identity on snapshot channel 303, while `LastMsgSeqNumProcessed` refers explicitly to incremental channel 103 through `incremental_channel_id`. Definition `ApplID` also names the owning incremental channel, not its definition delivery channel. Both snapshot forms must agree on the same frozen incremental state/cut.

Proposed loopback binding for each segment `s=1,2,3`: source LAB channel `s`, native IDs as above, epoch 1; endpoint IDs `201+10*(s-1)` through `207+10*(s-1)` and ports `15000+100*s+1` through `+7`. In order these are incremental A, incremental B, ALRC recovery, definition A, definition B, snapshot A, snapshot B. Map the first two UDP destinations to `100+s`, definition destinations to `200+s`, and snapshot destinations to `300+s`. Each endpoint has its own existing session metadata; do not interpret UDP session fields as a TCP sequence domain. Addresses are `127.0.0.1`; all endpoint IDs and actual transport/address/port tuples must be unique. Validate `--port-offset` additions in a wide integer before narrowing to u16, rejecting overflow/collisions. For ephemeral tests, record resolved ports and the resulting channel/path mapping in the hashed run evidence.

Packet sequence domains are independent by the **existing** key `(run_id,channel_id,channel_epoch)`: rates incremental 103/epoch 1, definition 203/epoch 1, and snapshot 303/epoch 1 each start at packet sequence 1. No sequence domain shares a ChannelId with another feed kind. Every domain uses u32 sequence and increases per packet; keep continuous counters across repeated definition/snapshot loops. Restart the owning channel group with a new epoch and an explicit receiver barrier, excluding delayed old-domain packets. RptSeq is a per-instrument incremental revision increased by trade/book entries; a snapshot carries that included revision, not a new independent RptSeq allocation. Refuse before overflow rather than wrapping to zero.

A/B send the **same canonical bytes**, including sequence and SendingTime; copy once before independent path delay/loss. UTC sending time is fixed at canonical packet creation, not separately restamped on each path. A virtual run uses the run's frozen UTC origin plus logical time, labeled simulated; observed send-call stamps use their actual local clocks. Run/channel/epoch identity comes from the bound receiver/flow and manifest, not appended CME fields. Resolve the actual registered stream ID **before** decoding, deduplication or trace publication; do not infer identity from template, ApplID, source LAB channel or sequence alone. Unknown/ambiguous flow mapping is an identity error, not fallback to the incremental channel.

Use canonical packet key `(run_id,channel_id,channel_epoch,packet_sequence)` and unchanged `MessageKey=(packet key,message_ordinal)`, with ordinal zero-based. A/B are separate physical observations of that same logical key; different payload for one key is an integrity fault. Feed kind is derivable metadata and must agree with the channel registry, not an extra discriminator that some consumers might omit.

If a trace uses generated IDs rather than MessageKey inline, allocate one existing run-qualified producer/counter ID per canonical MessageKey and reuse it for its A/B observations. Retain the mapping or the recorded admission order needed to regenerate it on replay. Never construct a message ID from bare packet sequence/message ordinal without the channel domain.

Carry that key unchanged through each boundary:

| Boundary | Required identity handling |
|---|---|
| Decoder, deduplication, event assembly | Distinct per-ChannelId sequence/dedup state; definition/snapshot messages cannot enter the incremental event assembler. A logical message's ID, including any generated trace ID, must map injectively to its full MessageKey |
| Trace and causal links | PhysicalObservation.channel_id and every canonical message reference use the registered stream ID. Retain original input message keys on definition/snapshot-to-incremental-cut links; do not rewrite their IDs to 103 |
| Packet indexing / analytics | Preserve physical `PacketRef` identity `(capture_id,packet_ordinal)` and raw byte ranges. Associate each A/B observation with its canonical packet/message key; indexes and joins include run/channel/epoch/sequence/ordinal as applicable. Three sequence-1 packets are three logical rows, six physical observations for A+B |
| Replay / archives | Bind manifest/channel-map hash, resolved stream ID, epoch and source physical observations or canonical bytes. Rebuild independent sequence domains and the same message/trace links; do not collapse by segment or bare sequence. Reject a legacy native archive that lacks enough flow context to disambiguate its streams |
| Recovery / publication fences | Only incremental channel IDs appear in actionable ChannelCuts/fences. Definition/snapshot delivery MessageKeys remain distinct, and their links name the owning incremental cut explicitly; final per-stream delivery high-water marks are not fabricated complete-event cuts |

The clock registry lists all registered stream IDs. Publication selections and `enabled_publication_channels` include enabled auxiliary IDs; `engine_channel_ids`/`enabled_engine_channels` contain only actionable incremental IDs and imply required auxiliary reception. ALRC wire cuts and existing LAB identities remain unchanged. Compatibility tests must reject a manifest reusing 103 for all three feeds rather than assuming a nonexistent feed-type field in the existing identity.

V2 `RunResult.stream_packet_watermarks` is a required array, max 16, with one closed `{channel_id:u32,channel_epoch:positive-u64str,last_canonical_sequence:u64str}` entry per selected publication stream; zero sequence means no packet was created. These record canonical output, not proof that either path delivered it. Keep path send/loss observations separately, and reserve `final_public_cuts` for actionable incremental complete-event cuts. The v2 result/analytics schemas and exporter must preserve this distinction.

### 4.5 Readiness, live publication, recovery, and fences

Introduce `ManifestConsumerRole {CONTRACT_PROBE, SIMULATOR_PUBLISHER, ENGINE_TRADING}` and a `load_run_manifest(path, role, compiled_capabilities)` overload. Keep structural/financial validation common. The no-role legacy entry point retains its conservative engine-readiness behavior. A manifest cannot elevate a binary's compiled/tested support by declaring TESTED.

For native SIMULATOR_PUBLISHER readiness require exact layout/source bindings, eligible instruments, supported encoder, audited layout evidence, bounded packets, available sockets, and valid scenario. ENGINE_TRADING additionally requires the engine decoder/event assembler, A/B arbitration, and recovery for each **selected** native trading channel. Native publisher-only runs may be ready with an engine decoder still DECLARED; export that distinction. Contract probes remain CONTRACT_ONLY and never open sockets. Unrelated declared features outside a run's selected subset must not block the selected publisher, and untested selected features must not become ready.

Create native publishers alongside existing LAB publishers from the same committed history. Never match twice. Send native packets through a separate `ABFeed` per registered stream ChannelId. Public WS/REST continues to consume its configured canonical source, avoiding duplicate trades from dual formats. Add explicit format-aware sequence extraction and fault dispatch. Count actual successful socket submissions, record failed sends, bound delayed-send queues, and fail/degrade the run on unplanned publication loss rather than silently claiming success.

Maintain `(committed exchange event, LAB cut, native cut)` associations internally. PublicationFence lists each relevant configured stream's authoritative complete-event cut; an event that changes only an excluded fund may retain the previous native cut. A fence must not use LAB sequence numbers under a native channel ID. Native events spanning packets become visible atomically. Recovery freezes all required instrument snapshots at one native complete-event cut, buffers bounded successors, verifies report counts/hash/epoch, installs atomically, then applies successors. No readiness from a partial definition, snapshot, or event. Unknown material templates invalidate identifiable securities, otherwise the channel; a harmless-skip allowlist is explicit and empty initially.

Emit an initial complete definition loop and coherent opening snapshot as startup work; buffer any opening incrementals until definitions are available within the declared bounds. Native event ordinals count native incremental complete events, not LAB-only events or definition/snapshot loops. Store their association with exchange events for fences rather than assuming numerical equality with LAB event ordinals.

Packet tests must independently verify every field/group above, truncated headers/entries, bad root length, bad dimensions, maximum counts, null collisions, negative prices, unknown templates, wrong version/schema, bad rank, duplicate mismatch, event boundaries across datagrams, and bounds before allocation. The existing encoder/descriptor decoder parity is useful but insufficient as the only independent evidence.

## 5. Matching policies and O/Q thresholds

### 5.1 Exact assignments and LMM scope

The existing policy IDs are F=1, A=2, C=3, O=4, K=5, Q=6, S=7, T=8. All existing instruments currently bind F. In the v2 catalog make these assignments:

| Instruments | Policy | Change / scope |
|---|---|---|
| `LAB:SR3:M1`, `:M2`, `:M3`, `:M4` (counters 30–33) | 2 / A | All four configured SR3 outright futures |
| New coarse SR3 outrights, counters 87–89 (§7) | 2 / A | Same A policy, independent tick schedules |
| `LAB:AB:DIRECT` (58) and `LAB:PK:LEGACY` (59) | **9 / T** | Configured four-leg current pack and separate legacy LAB pack; add futures-enabled policy 9 |
| New `LAB:6E:CAL:M1_M2` (95), `LAB:6C:CAL:M1_M2` (98) | **10 / K** | Add futures-enabled policy 10; these calendars do not exist in the baseline |

There is no existing eight-leg bundle or existing 6E/6C calendar to relabel. Do not relabel the FX Spot+ triangles or create an unrequested complete bundle ladder. Future SR3 pack/bundle definitions must explicitly bind policy 9. `LAB:AI:FOUR` is the restricted AI fixture and retains F; the rate calendars and butterflies retain F unless the table explicitly says otherwise. `LAB:AB:DIRECT` and PK stay direct-only; changing their matching algorithm does not permit implication.

Policies 9/T and 10/K copy the corresponding stage compositions and parameters below but set their LMM stage `options_only=false`. Preserve policies 5/K and 8/T as option-scoped policy definitions in the new corpus for compatibility and comparison. `Catalog::create` must permit the futures-enabled variants rather than requiring every LMM stage to be option-only. A policy assignment must identify its **policy ID**, not search for the first matching algorithm letter once two T/K policies exist.

Add required v2 `InstrumentSpec.lmm_ids: array<uint16>` (0–16 distinct entries, each 1–1000; empty means no entitled maker). Set `[1,2]` on instruments 58, 59, 95, 98 and the existing option/option-strategy fixtures, enabling their explicitly selected option-scoped LMM policies; all other instruments use `[]`. An option's default F policy still grants no LMM entitlement until an applicable LMM policy is selected. Scenario `PLACE.lmm` must be in the instrument's list and its selected LMM stage must be applicable. The fixture is explicitly authorizing synthetic maker participation. Ordinary gateway/background orders have maker 0. Reject unsupported assignments/markers, never silently discard them. No implied slice receives a TOP or LMM identity.

The [CME algorithm matrix](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/457218521) provides the stage vocabulary. These fractions, future LMM eligibility, caps, and requested product assignments are LAB choices. The public documentation does not establish these as current real-product LMM entitlements.

### 5.2 Complete LAB parameter contract

One lot in this section means the instrument's `quantity.lot_quantum` native contracts. All configured instruments here have quantum 1. For an implied slice, its recipe target quantum may be a larger multiple of that lot. Only displayed available quantity participates; hidden reserve does not qualify or enter a denominator. Refresh loses timestamp and TOP priority; it never inherits TOP by revealing reserve.

| Algorithm | Ordered stages | TOP | LMM | FIFO split | Pro-rata | Leveling / residual |
|---|---|---|---|---|---|---|
| A | TOP, PRO_RATA, FIFO | minimum 3 displayed lots; lifetime TOP cap 40; fraction 1 | none | none | participation minimum 0; result minimum 2; floor | no leveling; FIFO residual |
| T (9) | LMM, FIFO | none | maker 1 = 5%; maker 2 = 6%; one-lot minimum | none | none | FIFO residual |
| K (10) | TOP, LMM, SPLIT, PRO_RATA, LEVELING, FIFO | same as A | same as T | 40% FIFO, ceil to lots; remaining actual quantity to pro-rata | participation minimum 0; result minimum 2; floor | one-lot leveling, then FIFO |
| O (4) | TOP, THRESHOLD_PRO_RATA, FIFO | same as A | none | none | **participation minimum 10**; result minimum 2; floor | FIFO residual |
| Q (6) | TOP, LMM, THRESHOLD_PRO_RATA, FIFO | same as A | same fractions, existing option scope | none | **participation minimum 10**; result minimum 2; floor | FIFO residual |

Every unused stage value is explicit: `fraction=1` outside SPLIT; `top_cap=0` outside TOP; `minimum_displayed=0` outside TOP/threshold pro-rata; `minimum_allocation=1` outside pro-rata; no LMM entitlements outside LMM; rounding FLOOR except SPLIT=CEIL. `customer_only=true` for TOP/LMM, false elsewhere. `implied_top=false`, `implied_lmm=false`, `refresh_loses_priority=true` for every stage. Fractions and multiplication use checked rational/wide-integer arithmetic. All allocations cap at order remainder, stage remainder, and legal quantum. The two-lot minimum is stage-specific, not a minimum final fill.

TOP belongs to at most one direct customer order per side, acquired by bettering the best price when resting (including the explicitly tested empty-side case). An equal-price arrival never takes it. It must have at least 3 currently displayed lots at allocation time. It is lost on cancellation, exhaustion, refresh, or being bettered; no retroactive promotion of the next old order. Allocation is `min(stage remainder, displayed remainder, 40*lot - lifetime TOP allocation)`, never negative. The cap counts TOP-stage fills only; other-stage fills do not consume TOP entitlement. At cap exhaustion it receives no further TOP allocation, retains ordinary time priority, and other orders gain no automatic TOP rights. This precisely preserves the simulator's LAB rule rather than importing unimplemented opening/session TOP exceptions.

For LMM, freeze quantity entering that stage, in lots, as `Q0`. Maker `m` receives an entitlement budget `max(1,floor(Q0*e[m]))` lots, capped by its available direct displayed orders and remaining aggressor quantity. All makers use the same Q0, not a successively shrinking percentage base. Visit makers by oldest entitled order, then stable maker ID if tied; consume that maker's orders FIFO, once per stage. If quantity cannot cover every one-lot minimum, older maker orders win. Entitlements sum to 11%, and over-allocation is forbidden. Without an eligible present maker, quantity passes to the next stage. An unknown maker or a marker on an ineligible instrument is a validation error. Legal bundle rounding still applies, although entitled direct orders in this corpus have one-lot quanta.

K computes its FIFO budget as `ceil(2*Q0/5)` whole lots after TOP/LMM; it does not round the pro-rata fraction up as well. FIFO consumes legal quantities up to that budget. Unused FIFO budget rejoins the remaining pool, matching the implemented `allocate()` semantics. Pro-rata freezes the new remaining quantity and denominator as described below. Leveling visits only orders eligible in that pro-rata stage which received zero there, by remaining displayed size descending then timestamp/insertion ordinal; grant at most one lot, only where that order's legal quantum is one lot. Larger implied bundles skip one-lot leveling. Final FIFO may allocate fewer than two lots and may fill a threshold-excluded order. An indivisible remainder stays unfilled rather than creating a fractional bundle.

Keep `source_order_version="1"`, `overlap_policy="LAB_MATERIALIZE_NONOVERLAPPING_SLICES_V1"`, and the existing implied-source order: SOURCE_GENERATION_CLASS, STRATEGY_RANK, INTERCOMMODITY_PRODUCT_RANK, EXPIRY_SEQUENCE, DESCENDING_LEG_COUNT, FURTHER_SPREAD_EXPIRY, SECURITY_ID. Price is first. For F, direct orders precede implied slices at equal price. For A/T/K/O/Q, direct orders and materialized nonoverlapping implied slices share the target price pool where legal; implied slices have no TOP/LMM and rank behind direct orders for FIFO time priority. Source consumption uses each source book's own policy. A shared source cannot appear twice as independently spendable liquidity.

Store truthful `MatchingPolicy.tie_order` for the composition: use `PRICE,STAGE_PRIORITY,TIME,INSERTION_ORDINAL` on non-F policies and preserve `PRICE,CUSTOMER_BEFORE_IMPLIED,TIME,INSERTION_ORDINAL` on F. `direct_before_implied_at_equal_price=false` on the non-F policies does not erase the direct-before-implied residual time rule. Update its validator; do not let an old label imply that all direct quantity bypasses non-F stages.

### 5.3 Explicit O/Q threshold fields, comparisons, and examples

Use existing stage fields rather than adding an ambiguous generic `threshold`:

| Exact field path | Meaning / proposed value |
|---|---|
| `matching[algorithm=O or Q].stages[stage=THRESHOLD_PRO_RATA].minimum_displayed` | minimum **remaining displayed order size entering pro-rata**, integer string `"10"` lots |
| Same stage `.minimum_allocation` | minimum **resulting pro-rata allocation**, integer string `"2"` lots |
| `stages[stage=TOP].minimum_displayed` | independent TOP qualification, `"3"` lots |
| `stages[stage=TOP].top_cap` | lifetime TOP entitlement cap, `"40"` lots |

This maps directly to `AllocationProfile.pro_rata_threshold_lots`, `pro_rata_min_lots`, and `top_min_lots`. Strengthen v2 schema/semantic rules so threshold pro-rata requires a positive participation minimum, ordinary pro-rata requires zero, TOP uses its own fields, and irrelevant threshold/cap/entitlement fields cannot hide behavior. The existing v1 threshold zero remains valid in the legacy corpus; v2 O/Q default 10 is a deliberate behavioral change requiring new hashes.

For remaining displayed quantities `d[i]`, threshold `T`, lot `L`, order quantum `q[i]`, and remaining match quantity `Q`:

```text
eligible[i] = d[i] > 0 and d[i] >= T*L
D = sum(d[i] for eligible[i])
if D = 0: pro-rata allocates nothing
otherwise provisional[i] = floor(Q*d[i]/D)
rounded[i] = floor(provisional[i]/q[i])*q[i]
allocation[i] = rounded[i] if rounded[i] >= 2*L else 0
```

Freeze D and Q once per stage; do not recalculate percentages after each order. The threshold comparison is inclusive; `10` qualifies and `9` does not. The resulting minimum is inclusive; `2` qualifies and `1` is zeroed. Use the post-TOP/LMM remainder, not initial order size, total hidden reserve, or a sum across one participant's different orders. Residual proceeds to FIFO; O/Q have no leveling. For a two-lot implied bundle, floor to multiples of two before checking the resulting minimum. For a four-lot bundle, 3 provisional lots become zero, not 2; final FIFO cannot break it either.

Worked LAB cases (TOP absent or already exhausted):

1. Orders display 9, 10, and 90 lots. For Q=20, only 10 and 90 enter D=100. They receive 2 and 18 via pro-rata. The 9-lot order receives zero even though a sufficiently large match could otherwise produce a two-lot share. Hidden reserve of 100 behind its display of 9 does not change this.
2. Orders display 10 and 90, in that time order; Q=10. Both **participate**, but provisional shares are 1 and 9. Pro-rata grants 0 and 9 because 1 is below the separate result minimum. The last lot goes FIFO to the first order. Its final fill of one is legal and is labeled FIFO, not pro-rata.
3. A TOP order displays 12 and has already received 37 lots through TOP. A new 10-lot match gives it 3 via TOP, leaving display 9. It is now below T=10 for the subsequent pro-rata stage. Its initial size 12 is irrelevant to that stage; it remains eligible for residual FIFO.
4. For an eligible implied order with four-lot quantum, provisional 3 yields no pro-rata fill. Residual 3 also cannot fill it. Source capacity and target progress remain unchanged for that indivisible bundle.

## 6. Financial quote and allocation corrections

### 6.1 PK legacy average-change contract

`LAB:PK:LEGACY` is a separate LAB legacy convention; current AB continues to quote an average price. For n=4 legs with frozen settlement references `S[i]` and executed leg prices `P[i]`, set:

```text
Q_PK_points = sum(P[i] - S[i]) / n
Q_PK_bp = 100 * Q_PK_points
Q_AB = Q_AI = sum(P[i]) / n
```

`Q_PK_points=0` when all legs equal their frozen settlements. Use whole IMM-index-point **changes** as PK's catalog quote unit (`IMM_INDEX_POINT_CHANGE`); 0.01 point = 1 bp of index change, 0.0025 point = 0.25 bp. This describes price/index movement; a corresponding quoted interest-rate movement has the opposite sign. Do not multiply by 100 in the gateway or money ledger after a quote has already been converted. A UI displaying bp must label it and perform exactly this one conversion.

Correct quote policy 59: keep sources 30–33 and weights `[1,1,1,1]`; set divisor 4, constant 0, no affine frozen-reference terms, and `SettlementRelativeQuote.anchors=[30,31,32,33]` in source order. Consistent with the master, v2 settlement-relative pricing means `(constant + sum(w[i]*(P[i]-anchor[i])))/divisor`; the constant is in **numerator units** and anchors must resolve to the matching source instruments. Remove the erroneous self anchor `[59]`. Reference/settlement anchor 59 becomes **0**, not 2. Direct allocation anchors remain the four leg settlements. Treating the quote as the sum of four changes would be a fourfold financial error.

For the equal-shift LAB allocation, `delta=Q_PK_points`, `P[i]=S[i]+delta`. More generally, with `Q=(c+sum(w[i]*(P[i]-S[i])))/D`, the at-settlement quote is **`Q_at_settlement=c/D`**, so `delta=(D*Q-c)/sum(w) = D*(Q-Q_at_settlement)/sum(w)`, requiring nonzero sum. PK has c=0 and D=sum(w)=4, yielding its zero baseline and delta=Q. FS average allocation uses `delta=Q_FS-average(S)`. These are explicit LAB allocation rules, applied only where every allocated price is representable and valid. They are not inferred from a generic strategy quote or used to overwrite implied source economics. Frozen-reference contributions must be expressed once in the numerator; do not both subtract the same settlement through anchors and include it again in c.

Example: S=[70,70,70,70], PK quote 0.02 points (2 bp) allocates [70.02,70.02,70.02,70.02]. Their mean change is 0.02. With the retained synthetic SR3 multiplier 1000, a one-lot four-leg pack changes the leg-price valuation by `4*1000*0.02 = 80 USD` relative to the frozen references. This is a valuation comparison, not an 80 USD cash settlement under the fees-only futures policy in §6.4. These are the catalog's LAB multipliers, not a new assertion of real SR3 contract size. A zero quote allocates the four original settlements exactly.

### 6.2 AB/AI anchors and direct mixed-tick allocation

Set AB and AI reference/settlement anchors 58 and 60 to their frozen leg averages, currently **70**. Validate the average formula against the actual reference vector, rather than hardcoding 70 for arbitrary future curves. PK's reference remains zero. Preserve AI same-tick eligibility checks across all underlying bands, origins, scales, at-most-four legs, and no recursive construction; AB remains non-implied. The original SR3 legs all have tick 0.0025, while AI's own quote grid is 0.01; this proposal does not change that preexisting distinction or replace the underlying equality check with a newly invented rule.

AB/AI retain their explicitly named signed-leg direct allocation policy with LAST_TRADE_MIDPOINT_FROZEN_REFERENCE anchors for all but the final leg, then solve the **average-price** equation. With all anchors 70 and average execution 70.01, one valid allocation is [70,70,70,70.04]. The formula returns 70.01. A requested average of 2 would solve the final leg to -202; under the current leg domain [-100,101) that allocation must be refused before execution. Fixing the reference alone is not a substitute for this check.

For **direct mixed-tick** trades, anchor every leg except the last to that leg's frozen settlement, in declared leg order, and solve the last using the strategy's quote formula:

```text
Q = (c + sum(w[i]*P[i])) / D
P[last] = (D*Q - c - sum(w[i]*S[i], i<last)) / w[last]
```

Require nonzero final weight and complete frozen references. SP uses weights [1,-1], D=1; BF uses [1,-2,1], D=1. With all settlements 70, direct SP quote 0.01 yields [70,69.99]; direct BF quote 0.01 yields [70,70,70.01]. Direct off-tick private allocation may be allowed only by the explicit mixed-tick allocation rule and private precision, never by bypassing bounds. No last-trade fallback is used for this direct mixed-tick rule.

`AffineQuote.constant` is c in numerator units for every quote evaluator, compiled recipe, bounds calculation, and direct-allocation solver; D is strictly positive. No consumer may redefine it as a post-division offset. For settlement-relative last-leg solving, the corresponding equation is `P[last]=S[last]+(D*Q-c-sum(w[i]*(P[i]-S[i]),i<last))/w[last]`; if the other legs are frozen, their difference terms are zero. The average policies are the special case c=0, w=1 and D=n, so their existing numerical examples remain unchanged.

Independent nonzero-constant fixture (additional arithmetic/policy test, not an instrument/default change): c=6, D=4, w=[1,−1], frozen first leg S1=70, execution quote Q=2. Solve `P2=(4*2−6−70)/(−1)=68`; recomputation gives `(6+70−68)/4=2`. The erroneous post-division-offset solver would give P2=86 and recompute to −2.5 under the master's formula. For the settlement-relative form, S=[70,70], c=6, D=4, w=[1,1] gives Q_at_settlement=1.5; Q=2 requires equal shift delta=1, allocated prices [71,71], and `(6+(71−70)+(71−70))/4=2`. If anchoring only the first leg, solve the last as 72 and obtain the same quote. Author expected results with Python Fraction using literal numerator arithmetic, independent of simulator pricing helpers.

Add required v2 `AllocationPolicy.leg_price_rule` enum: `EXISTING_TAG_RULE`, `EQUAL_SHIFT_FROZEN`, `ANCHOR_ALL_BUT_LAST_FROZEN`, `PRESERVE_SOURCE_ECONOMICS`, `JOINT_CALENDAR_SOURCE_ECONOMICS`. `EXISTING_TAG_RULE` means the unchanged documented rule of its existing tag for unaffected policies. Set EQUAL_SHIFT_FROZEN on FS/PK direct allocations; ANCHOR_ALL_BUT_LAST_FROZEN on direct mixed-tick allocations; PRESERVE_SOURCE_ECONOMICS on ordinary implied allocations; JOINT_CALENDAR_SOURCE_ECONOMICS on the new calendar-composition allocations below. Retain private scale 8 and EXACT residual. Add `allow_private_off_tick:boolean`, false unless the named allocation policy explicitly permits private precision or split handling. All these values are immutable, hash-bound financial behavior.

### 6.3 Validate before committing execution

The simulator must stage a prospective match and **all** related allocations, source fills, fees, account postings, and public representations before mutating the live books/account. Validate:

- Signed positions exactly equal target quantity times its definition; every source consumption is nonnegative, legal, and available once.
- Each allocated price is within its leg's supported half-open domain, exact at the named private scale, and within applicable execution constraints. Do not apply a client's unrelated outright order guard to an allowed strategy allocation, but do enforce instrument supported bounds and the strategy/source limits.
- Exact recomputation of every strategy/source quote agrees with its allocation and any named rounding-improvement or split rule. Notional/valuation checks use actual leg multipliers and signed quantities. Cash checks use only explicit settlement rows and separately charged fees for the named account/policy; neither a strategy quote nor a futures leg's `price*quantity*multiplier` creates a cash transfer.
- Public outright prices are legal tick prices. An authorized off-tick private allocation is either split under the applicable rule or omitted from public outright prints as specified below.
- Exact arithmetic, serialized report size, fees, money posting/residual precision, publication capacity, and account limits are valid.

A failing plan returns a stable financial error (`ALLOCATION_BOUNDS`, `ALLOCATION_PRECISION`, `ALLOCATION_ECONOMICS`, or the existing `OVERFLOW`) with policy/instrument/field context. It consumes no source, creates no trade print, advances no fill/account state, and emits a definitive rejection when this is a client order. A bad scripted event fails the run with its event index. Valid earlier separately committed events remain; an invalid bundle cannot leave a half-committed execution. Include corrections in the same precommit financial validation.

The nonzero-constant fixture in §6.2 must exercise the shared quote evaluator and direct allocation solver, not just schema acceptance. A runtime recipe compiler that still supports only c=0 must explicitly refuse an instantiated nonzero-c recipe as UNSUPPORTED_POLICY before readiness; it may not discard c or treat the numerator as an output offset. Such a compiler limitation does not waive the independent direct-allocation/evaluator test.

### 6.4 Trade corrections: history, economic progress, and terminal orders

**Replace the earlier draft's retained-parent-progress rule.** Historical execution activity, economically effective fills, and order lifecycle are separate. A bust removes the original execution's economic contribution even though the original order remains terminal. The owning engine core recomputes parent progress using the frozen mandate mapping; it never uses an unchanged gateway cumulative fill counter as corrected progress.

#### Definitions and versioned fields

| Field / record | Exact meaning and rule |
|---|---|
| LAB wire v1 `OrderState.filled`, `EconomicGroup.cumulative_target_quantity` | Historical cumulative native target quantity from distinct original fills, including subsequently busted fills. Monotone; a replacement group is not a second original fill. Keep existing bytes and counters |
| V2 `ChildState.historical_filled_quantity` / `ChildProjection.historical_filled` | Native quantity, u64str / nonnegative i64. Explicit v2 name replacing the ambiguous normalized `filled_quantity` / `filled`; derived from unique original executions and checked against historical gateway counters |
| V2 `ChildState.economic_filled_quantity` / `ChildProjection.economic_filled` | Native quantity remaining effective across current execution-lineage heads; nonnegative, may decrease on bust, does not create new leaves. Same native unit as the historical counter |
| V2 `ChildState.economic_progress` / `ChildProjection.economic_progress` | Exact rational Progress in the **parent's frozen basis**, recomputed from effective executions, not historical fills or quote prices |
| V2 `ParentProjection.historical_executed_progress` | Exact rational sum of original fill progress, excluding correction replacements as new activity; audit-only and monotone for these positive-direction fixtures |
| Existing `ParentProjection.confirmed_progress` / C++ `confirmed` | Corrected economically effective Progress; may decrease on a validated bust. Sum current execution contributions, never historical execution counters |
| Existing parent `remaining_target` / C++ `residual` | `max(0, admitted_target-confirmed_progress)`; outstanding still-fillable quantities remain separately reserved and are not subtracted to conceal the economic residual. Overfill is separately reported as a deficit |
| V2 `ParentProjection.correction_state` | enum `NONE`, `PENDING_GROUP`, `RECONCILING`, `RECONCILED`; describes correction application/reconciliation, separate from parent/child lifecycle |
| V2 `ParentProjection.correction_resume_required` | boolean; true after an applied economic correction until explicit authorized resume of a reconciled paused parent. Terminal parents require a new explicit instruction, not automatic reopening |
| V2 `ChildState.accounting_revision`, `ParentProjection.accounting_revision` | Positive u64str; reference the corrected account revision at that projection's core cut. Advance atomically with an applied correction, not a duplicate |
| V2 manifest `correction_policy` | required constant `ECONOMIC_REVERSAL_PAUSE_V1` for this release |
| V2 manifest `correction_fee_policy` | required proposed constant `RETAIN_CUMULATIVE_CHARGES_V1`: fees already charged remain charged; retain their cumulative counter and expenditure. An alternative refund policy needs reviewed economics, not an inferred refund |
| V2 manifest `futures_cash_policy` | required constant `FEES_ONLY_NO_SETTLEMENT_V1`, pinning the implemented FuturesAccount model: no trade-principal debit/credit, no variation-margin/realized-P&L settlement cycle; ordinary futures execution groups require `settlements=[]` |

Use these v2 fields consistently in shared JSON/API projections, typed validators, scenario expected reports, and recovery checkpoints. Original v1 JSON/headers retain their old names and pinned behavior. Actual engine progress is mandate-specific: a listed-strategy fill contributes its effective **strategy** quantity despite net-zero leg count; exposure progress uses the frozen functional on its effective signed factor vector; closing progress follows the admission-fixed named-inventory mandate. `EconomicExecutionGroup.exact_progress` is derived and validated by that mapping, not trusted as a gateway authorization. A price-only correction preserves target quantity, signed position/factor vectors and progress; it changes allocated entry prices and their valuation/P&L effect. It changes cash only where that account's explicit settlement policy produces different recorded settlement rows, as in the broker example below.

Maintain an owned `ExecutionAccountingEntry` for each distinct original execution, keyed by `(run_id,account_scope,origin_execution_id)`. Required retained fields are `child_id`, `parent_id`, `instrument_id`, `quantity_domain`, immutable `original_group` including version/content hash, `historical_target_quantity`, `historical_progress`, `status=ACTIVE|BUSTED`, optional `active_group` including its execution ID/version/hash and complete economic content (absent only when BUSTED), `economic_target_quantity`, `economic_progress`, and ordered `applied_correction_ids`. The active group is the lineage head. Store the actual posting legs, allocated prices, execution settlements, rounded amounts and exact residuals needed for reversal; a list of execution IDs alone is insufficient.

The immutable origin is not rewritten by a correction. A replacement has a fresh execution ID and its own complete group/version/hash, belongs to the same run/account/child/target, and becomes that origin's active head only through its validated Correction association. Further corrections must identify the **current** active head and exact prior version. Reusing an execution ID with a different version/content without a valid lineage transition is an integrity fault, not an implicit amendment. Neither a replacement nor replayed fragments increment historical quantity/progress.

#### Atomic correction application and accounting

**Accounting model, grounded in PR #3.** `marketlab/include/marketlab/account.hpp::FuturesAccount` explicitly states that cash changes only by fees and there is no settlement cycle to realize trading gains. `SegmentGateway::execution` records signed position/allocated-price postings but leaves futures `EconomicGroup.settlements` empty. `Account::post` applies supplied rounded settlement rows and subtracts the incremental fee; `Account::reverse` reverses recorded positions and settlement rows, not fees. `Gateway::correct` replaces a single-instrument entry price; its settlement recalculation operates on existing broker cash-for-shares rows, not an invented futures principal row. Preserve these distinctions in the v2 correction reducer and its fixtures.

| Quantity / ledger component | Definition and treatment |
|---|---|
| Futures notional exposure | `signed_contracts*entry_price*multiplier` is an entry-price notional measure; gross notional uses absolute constituent amounts. It is not cash paid to buy a futures position. The simulator's gross risk limit instead uses absolute **frozen-reference** value per held leg; label which measure a report shows |
| Margin requirement and reservations | The simulator tests conservative per-lot margin on absolute net positions, with no offsets between instruments, against margin cap and cash after fees. The core also retains risk/margin/fee reservations for outstanding or possibly sent children. Requirements/reservations consume capacity; they are not withdrawals from `FuturesAccount.cash_` or execution settlement rows. Convert/release pending reservations without also removing the held-position requirement |
| Fees | Incremental charged fee reduces the appropriate wallet's actual cash and increases fee expenditure once. The proposed retained-fee correction policy keeps that charge after a bust and charges no replacement fee |
| Entry prices and valuation/P&L | Signed position postings retain exact allocated entry prices. For a fixed mark M, an open long fixture contribution is `q*multiplier*(M-entry_price)`; marks and entry-price corrections change this analytical value, not cash. Derive it from active lineage postings and an explicit mark/time; absent mark/basis means unavailable valuation, not a guessed value |
| Actual cash settlement | Only explicit `EconomicGroup.settlements` rows create execution cash movements: their rounded Money amounts post to the named wallet/currency and their exact amounts/residuals remain auditable. Under FEES_ONLY_NO_SETTLEMENT_V1 futures groups have no such rows, even when lifecycle metadata says CASH settlement or quote formulas use frozen settlement references |

Do not implement automatic futures principal, realized-P&L or variation-margin postings as part of this update. A future settlement mode would need its own approved timing/mark/lot-accounting rule, settlement identities and recorded cash/residual rows, plus correction behavior across already settled periods. Only such an explicitly defined mode could require a futures cash adjustment for an entry-price correction. The generic settlement carrier alone does not establish that rule. Keep the broker's cash-for-shares settlements and its independent cash wallet unchanged.

Apply the policy check with account/instrument context: a nonempty settlement vector on a selected pure-futures execution under FEES_ONLY_NO_SETTLEMENT_V1 is `SETTLEMENT_POLICY_MISMATCH` at that group's `/settlements` path, before simulator emission/commit; an engine receiving such unverifiable input quarantines/recovers instead of inventing or ignoring cash. Broker settlement vectors remain valid. Analytical P&L is not added to spendable futures cash or used as a margin cash credit under this model; the existing futures admission test uses actual cash after fees. Valuation marks must carry their own source/time and never become an implicit settlement trigger.

Use the existing wire `Correction {report_id,child_id,correction_id,prior_execution_id,prior_group_version,replacement_execution?,reason}` and hash-checked EconomicGroup fragments. Match the prior ID/version to a retained active head; pin its origin, owner, quantities and original economic contents. With no replacement, this is a complete bust of that group. With a replacement, wait for its full validated group and association; fragments arriving first are quarantined, not booked as a fresh fill. A price-only replacement must keep the same target quantity and position vector; quantity-changing replacement is outside this scenario action's supported subset and is rejected before publication.

For effective old/new groups Eold/Enew, with Enew=0 for a bust:

```text
delta_positions = positions(Enew) - positions(Eold)
delta_recorded_settlement_cash[currency] =
    sum(Enew.settlements[currency].rounded.amount)
    - sum(Eold.settlements[currency].rounded.amount)
delta_parent_progress = progress(Enew) - progress(Eold)
new_confirmed = old_confirmed + delta_parent_progress
```

Compute these cash deltas per wallet/currency using recorded Money units; an empty settlement vector sums to zero. Thus both busting and repricing an unsettled futures group produce **zero settlement-cash delta** under the pinned futures policy. Reverse the recorded old position postings and actual settlement amounts/residuals, then apply the new group once, atomically across positions, allocated entry-price records, any actual settlement cash, economic quantities, progress, accounting revision, correction identity and lineage head. Recompute valuation and margin/risk views separately. Do not derive cash from allocated entry prices, recalculate the old rounded settlements from current prices, or re-round their old residuals. Nonposting summaries remain nonposting. Independently charged fees are outside this reversed settlement vector and persist under the proposed fee policy; replacement does not charge them twice. Busts never restore public resting liquidity or make the old child executable again.

Deduplicate by `(run_id,account_scope,correction_id)` using a retained semantic digest of child/prior ID+version/replacement ID/reason and the bound group hashes. Outer delivery sequence and ReportId do not determine economic uniqueness. Identical duplicate associations or replacement fragments make **no** position/progress/cash/fee/revision change, including after reconnect/replay/snapshot recovery. A reused correction ID with different semantics, or a different correction attempting to reverse an already superseded head, blocks the affected scope and requests recovery without another reversal. If required old content or replacement is missing, mark PENDING_GROUP, retain existing accounted values with explicit incompleteness, block new authorizations, and recover; never install a partial reversal/replacement as a complete account.

Check the retained correction/group deduplication record **before** requiring its prior execution to remain the active head: a legitimate redelivery after a later correction is still a no-op, not a stale-head error. A duplicate replacement group never restores an older head. Entering PENDING_GROUP also fences already queued unsent work and invalidates stale planning for the affected scope; waiting for missing data must not leave old authorizations executable. If that scope cannot be resolved safely, block the account pending recovery.

Validate simulator-generated corrections with §6.3 before emission. On the engine side, a validated authoritative correction is an economic fact: apply its complete ledger delta even if the resulting positions breach risk limits because another hedge still exists. Record that breach and block new risk; do not keep fictitious old positions merely to make risk pass. Invalid/unverifiable input requires explicit recovery/quarantine and incomplete-account status, not a fabricated corrected account.

#### Progress, child lifecycle, and risk reconciliation

After a bust, an already terminal IOC retains its terminal lifecycle, historical terminal reason, original quantity, zero leaves, and zero maximum-still-fillable quantity. Its historical filled counter can remain five while economic quantity/progress becomes zero. Thus `original-historical_filled-leaves` is a historical cancel remainder; it is **not** replacement demand. A parent residual belongs to the parent's corrected target accounting, not reopened child leaves.

At a valid correction commit, advance account/parent projection versions, invalidate stale planner jobs/proposals and unsent authorizations, and recompute effective positions, entry-price valuations, policy-defined gross/margin/stress rows, remaining target and fee expenditure. Update cash only from the actual recorded settlement delta and explicit fee policy. A futures price-only correction at unchanged quantities and frozen references leaves its fixed per-lot margin requirement and reference-based gross charge unchanged, while entry-price notional and valuation/P&L can change. A bust recomputes requirements from the corrected net positions; requirements may decrease or increase when other positions/hedges remain. Preserve maximum-still-fillable reservations for every independently live or possibly sent child; reversing confirmed progress does not cancel or release them. Stop new dispatch through the existing dispatch-fence/acknowledgement protocol; already submitted or partial frames remain possibly sent and require reconciliation. Return/revoke only grants/unsent work proven uncommitted, once, and recompute grant conservation from corrected values:

```text
confirmed_economic_progress + maximum_still_fillable_progress + unspent_grants
    <= admitted_target
```

A correction may expose a risk deficit or overfill despite that normal-state invariant; report the actual deficit and block, rather than clamping actual positions/progress. An ACTIVE parent enters PAUSE_REQUESTED while outstanding children, sends and public holds reconcile, then PAUSED with `correction_state=RECONCILED`; an already paused/pausing parent follows that same reconciliation without being activated. Preserve monotone cancellation: a CANCEL_REQUESTED parent stays cancel-requested and continues to its terminal canceled/failed outcome, never transitioning to resumable PAUSED because of a correction. New planning/grant issuance stays disabled while `correction_resume_required=true`; only an explicit existing ResumeParent command for a reconciled PAUSED parent may continue, after deadline, corrected risk, schedule, participation and remaining target are revalidated. Never resend the old child ID or automatically create a compensating child. A terminal parent remains terminal; update a prior FILLED outcome to FAILED_WITH_RESIDUAL if the correction invalidates completion, retaining the old outcome in its sequenced history. A subsequent execution requires a new explicit parent instruction.

Private corrected positions/progress do not wait for public data. Existing consumed-liquidity holds remain until their original authoritative depletion fences or a valid snapshot reconcile them; a bust does not refill a public book. Public/private correlation marks the original private economic contribution reversed/replaced. Public benchmark volume changes only from authoritative public trade corrections supported by that feed; do not synthesize a CME trade deletion from a private bust or count the replacement as fresh benchmark volume. Expose any missing public correction/correlation support as such. Price-only corrections leave quantity progress unchanged but revalue entry-price economics, apply only actual settlement/fee cash deltas, recheck risk/expenditure, invalidate stale work and use the same explicit pause/reconciliation policy.

V2 **gateway account recovery** has `format_version=2`, native child accounting, complete bounded execution-lineage records, applied correction semantic digests/group hashes, account revision, corrected balances/positions, retained fee totals and pending correction associations. Define `ExecutionLineageRecord` as the economic/identity portion of ExecutionAccountingEntry above, **excluding** engine-owned `parent_id`, historical progress and economic progress. Native `GatewayChildAccounting` retains child/instrument/domain/original quantity, historical/economic native quantities, leaves, lifecycle/terminal reason, cancellation, cumulative fee, session/endpoint and accounting revision; it carries no claimed parent progress or placeholder ParentId. The engine joins these records to its own retained child→parent/frozen-mandate mapping, validates the lineage and derives its ChildState/ParentProjection. Missing mapping/history blocks trading; the gateway cannot invent the parent's accounting.

These shapes are required in `contracts/account-recovery-v2.schema.json`, using existing hash-checked gateway recovery blob carriers with the exact configuration hash. An **engine-owned checkpoint** additionally retains full ExecutionAccountingEntry values, parent/grant/correction pause state and the frozen mapping versions; a deterministic replay can reconstruct the same state from the original private Correction/group inputs. Include original/corrected IDs and resulting accounting revisions in replay and causal traces. Preserve the existing identity-retention bound (65,536 economic identities/corrections as applicable), count retained group bytes against the existing 32 MiB recovery aggregate/pool admission checks, and refuse new activity before exhaustion. If a snapshot cannot provide sufficient reversal/dedup history, `history_complete=false` blocks resumed trading; do not silently evict old corrections. Legacy v1 recovery/journals require the pinned legacy reducer or an explicit migration report, not a claimed equivalent v2 corrected-progress state.

#### Worked five-contract futures corrections

Use separate fixtures with BUY IOC five outright futures at 70.00, multiplier 1000, frozen reference 70.00, margin charge 5000 USD per contract, parent target five, zero starting positions and futures cash C0. Use explicit fixed valuation mark **M=70.00** and no other trades, fees or settlement events. After the fill:

- Entry-price notional is `5*70*1000 = 350000 USD`; reference-based gross charge is also 350000 in this fixture because the frozen reference happens to equal entry. Neither is a cash payment.
- Held-position margin requirement is `5*5000 = 25000 USD`. Any pending-order reservation is reconciled into the held-position requirement without double counting; terminal IOC leaves/maximum-still-fillable are zero. Cash is not debited by 25000. With no other commitments, collateral available beyond that requirement is C0−5−25000, subject to the configured admission rules.
- Actual fee debit is 5 USD. Futures `settlements=[]`, so actual cash is **C0−5**. Entry price is 70.00 and the fixed-mark valuation contribution `5*1000*(70.00−70.00)` is zero.
- Historical/economic quantities are 5/5 and historical/confirmed parent progress is 5/5. The original IOC is TERMINAL. These counters/lifecycle are separate from each amount above.

| Case | Effective position / progress and lifecycle | Notional, margin and valuation/P&L | Actual cash and reconciliation |
|---|---|---|---|
| Complete bust of all five filled contracts | positions/economic quantity/confirmed progress become 0; remaining target 5; historical quantity/progress stay 5; original IOC remains TERMINAL with leaves 0 | Remove the active entry-price contribution and, with no other positions, notional/reference-gross/margin requirement become 0. Reconcile risk reservations; do not interpret margin release as a cash receipt | Reverse position postings; there were **no** execution settlement rows to reverse. Cash remains **C0−5** with retained fee. No 350000 USD refund, new child or automatic resubmission. A terminal filled parent retains lifecycle with FAILED_WITH_RESIDUAL |
| Price-only correction 70.00 → 70.01 | positions/economic quantity/confirmed progress stay +5/5/5; history stays 5, remaining target 0; IOC remains TERMINAL | Entry-price notional becomes 350050, while reference-based gross stays 350000 and fixed per-lot margin stays 25000. At the same M=70.00, valuation/P&L becomes **−50 USD**, a 50 USD worsening for the buyer | Both old/new futures settlement vectors are empty: cash stays **C0−5**, fee stays 5. The −50 valuation change is not an automatic cash debit. Update entry-price/accounting/risk views and reconcile without a new order |
| Identical correction/replacement redelivery | exactly the state after first application | no second entry-price, notional, margin or fixed-mark P&L adjustment | no cash, fee, progress, revision, grant or dispatch change; retain duplicate delivery observations only |

The price-correction effect is `delta_P&L = 5*1000*((M−70.01)−(M−70.00)) = −50 USD` at any **unchanged** mark M; it does not depend on using M=70.00. This is the economic effect of paying a higher futures entry price, expressed through valuation/P&L rather than purchase principal. The implemented model has no rule to post that P&L to cash. An explicitly approved future settlement cycle would need to supply its own recorded cash adjustment and tests; none is inferred here.

These quantity-progress examples use one unit per contract. Strategy/proxy/close mandates repeat the tests with their frozen mappings and signed leg vectors; a strategy bust reverses all its position postings and any **actually recorded** settlement rows, not just its nonposting summary or a computed futures notional.

#### Separate fund-share cash-purchase corrections

To demonstrate an actual purchase-cash reversal, use `LAB:OIL_FUND` in the **BROKER** account, with initial broker cash B0 and no shares/other commitments. Buy **10.000 shares** (`quantity="10000"` native 0.001-share steps), limit 25.10 USD/share, one complete fill at 25.00. The existing broker reserves the limit consideration 251.00 plus cumulative fee 0.05 and cent-rounding allowance 0.01, total **251.06 USD**, until consumption/reconciliation. The reservation is not a cash posting. The fill records +10000 share steps, a rounded settlement row **−250.00 USD** (exact −250.00, residual 0), and a separate **0.05 USD** fee debit. Actual broker cash becomes **B0−250.05**; the fully filled DAY child is terminal and its pending reservation is released.

Run independent branches while all ten shares remain held, with no intervening sale or working order:

| Case | Shares / recorded cash settlements | Actual broker cash under retained fees |
|---|---|---|
| Bust the 25.00 fill | Reverse +10000 share steps and the actual −250.00 settlement; shares return to zero and the settlement reversal credits 250.00 once | **B0−0.05**; fee remains charged, history/terminal state retained, economic progress reversed through its frozen fund mapping |
| Price-only correction to 25.01 | Retain 10000 effective share steps; reverse the old −250.00 settlement and apply a new −250.10 row (exact −250.10, residual 0). Net settlement-cash adjustment is **−0.10 USD** | **B0−250.15**; fee stays 0.05, quantity progress unchanged, no second purchase/fee |
| Duplicate correction or replacement | No additional share or settlement posting | Same corrected cash as after first application |

This broker correction is within the original buy limit and its cash/inventory rules. Other rounding cases must reverse stored rounded rows/residuals, then apply the replacement's explicitly calculated rows; do not recompute historical rounding. No broker consideration, refund or reservation touches the independent futures cash wallet. This actual recorded cash transfer is the contrast to the unsettled futures example.

## 7. Calendars, maturities, recipes, and mixed-tick fixtures

### 7.1 Catalog identities and defaults

Continue the existing generated-ID convention `prefix=1,counter=N`, both halves little endian; for example counter 85 is `01000000000000005500000000000000`. Reserve counters 85–98 below without renumbering 1–84. Use a stable explicit ID table in the generator rather than assigning by insertion position. Reuse each counter N for its new quote/anchor/basis IDs where free, and allocate direct/implied policies 2N/2N+1; never collide with reporting view 999. New factor IDs are N for new outright instruments, with their own dated exposures. New strategy bases use signed leaf factors and the existing first-nonzero-factor progress construction, so one strategy lot has progress one despite net delta zero.

| Counter / alias | Signed legs or role | Tick / price scale | Policy / profile |
|---|---|---|---|
| 48 `LAB:SP:LAB` | CL M01 − M02; existing, add alias `LAB:CL:CAL:M01_M02` | 0.01 / 2 | F; existing futures profiles |
| **85 `LAB:CL:CAL:M02_M03`** | CL M02 − M03 (IDs 2,3) | 0.01 / 2 | F; 1 and 2 |
| 51 `LAB:BF:LAB` | CL M01 − 2 M02 + M03; existing target | 0.01 / 2 | F; 1 and 2 for explicit calendar construction |
| 61 `LAB:MIXED_SP:LAB` | SR3 M1 − M2; add alias `LAB:SR3:CAL:M1_M2` | retain 0.01 / 2 | F; 1 and 2 |
| **86 `LAB:SR3:CAL:M2_M3`** | SR3 M2 − M3 (31,32), MIXED_SP/SP_IMPROVEMENT | 0.01 / 2 | F; 1 and 2 |
| 63 `LAB:MIXED_CALENDARS:LAB` | SR3 M1 − 2 M2 + M3; existing target | retain 0.01 / 2 | F; 1 and 2 |
| **87 `LAB:SR3:COARSE:M1`** | dedicated outright; no reuse of original SR3 legs | 0.0025 / 4 | A; profile 8 |
| **88 `LAB:SR3:COARSE:M2`** | dedicated outright | **0.0050** / 4 | A; profile 8 |
| **89 `LAB:SR3:COARSE:M3`** | dedicated outright | **0.0050** / 4 | A; profile 8 |
| **90 `LAB:SR3:COARSE:SP12`** | 87 − 88, MIXED_SP/SP_IMPROVEMENT | **0.0025** / 4 | F; profile 8 |
| **91 `LAB:SR3:COARSE:SP23`** | 88 − 89, MIXED_SP/SP_IMPROVEMENT | **0.0025** / 4 | F; profile 8 |
| **92 `LAB:SR3:COARSE:BF`** | 87 − 2*88 + 89, MIXED_CALENDARS/BF_TWO_CALENDARS | **0.0025** / 4 | F; profile 8 |
| **93 `LAB:6E:M1`, 94 `LAB:6E:M2`** | separate USD-per-EUR futures; not aliases for Spot+ triangle legs | 0.00005 / 5 | F; profile 9 |
| **95 `LAB:6E:CAL:M1_M2`** | 93 − 94, SP | 0.00001 / 5 | K policy 10; profile 9 |
| **96 `LAB:6C:M1`, 97 `LAB:6C:M2`** | separate USD-per-CAD futures | 0.00005 / 5 | F; profile 9 |
| **98 `LAB:6C:CAL:M1_M2`** | 96 − 97, SP | 0.00001 / 5 | K policy 10; profile 9 |

The six new FX instruments are necessary to make the requested assignments concrete: baseline IDs 75/79 belong to the existing FX Spot+ fixtures, which have one maturity each and distinct conversion/reporting policies. Retain those fixtures unchanged. New 6E/6C calendars are native futures differences with ALLOCATED_LEGS value policy, not FX inversion/link triangles. Proposed LAB multipliers are 125,000 USD per USD/EUR quote unit for 6E and 100,000 USD per USD/CAD quote unit for 6C; quote units `USD_PER_EUR`/`USD_PER_CAD`, with calendar units their signed differences. These fixture grids are explicit LAB settings subject to review.

All six new FX definitions have currency USD=1 and segment/endpoint/channel 4; set base/quote currencies EUR=2/USD=1 for 6E and CAD=3/USD=1 for 6C, including their calendars. Coarse rates use segment/endpoint/channel 3 and USD; the added CL calendar uses segment/endpoint/channel 1 and USD. Calendar quote policies are affine weights [1,−1], divisor 1, constant 0, no frozen terms. Direct allocations use SIGNED_LEGS with the explicit existing anchor hierarchy for CL/ordinary FX calendars and MIXED_TICK with frozen-all-but-last for rates calendars; implied allocations preserve their actual source economics, including the named SP rounding improvement rule.

New contract quantities use domain CONTRACT, step 1, minimum 1, maximum 1000, lot quantum 1; private allocation scale 8; USD currency 1; fee policy 1, cumulative USD 1 per native target contract as in the base corpus. New outrights use margin USD 5000 each; strategies use conservative sum of absolute constituent margins (calendar 10000; BF 20000). Preserve gross quantity cap 1000; supply factor stress rows with existing LAB coefficient/limit defaults and validate account-level USD limits. No margin offset from canceled M2 exposure. New FX outrights have domain [0.01,11), guards [0.01,10], references 1.10/1.10 for 6E and 0.74/0.74 for 6C. FX calendars need **signed** domain [-1,1.00001), guards [-1,1], zero reference, exact constituent valuation; do not inherit the strictly positive Spot+ domain. Rates/energy domains remain [-100,101), guards [-100,100]. Coarse reference settlements are 99.9525, 99.9450, 99.9400 for 87–89; derived calendar/BF references are 0.0075, 0.0050, 0.0025. All bounds and references must be representable on their stated grids.

Define maturities explicitly in the v2 corpus. Keep CL dates M01=2026-12-20, M02=2027-01-20, M03=2027-02-20. The baseline SR3 M1–M4 currently all say 2026-12-31; in v2 give them distinct LAB dates 2026-12-31, 2027-03-31, 2027-06-30, 2027-09-30. Apply the first three dates to coarse IDs 87–89. FX M1/M2 use 2026-12-31 and 2027-03-31. These are dated LAB references, not imported actual exchange expiration claims. Expiry/cutoff are date T21:00:00Z/T20:59:00Z; settlement date equals maturity. Calendars use their first leg's maturity and earliest expiry/cutoff; BF uses M1 and earliest constituent cut. Retain calendar registry 1 energy, 3 rates, 4 FX and session LAB_REGULAR. Update dated factors and dependent strategy lifecycle/source versions together. Original v1 artifacts and all original SR3 tick schedules remain unchanged.

Profiles 1/FUTURES_BASE and 2/FUTURES_DEEP explicitly add `BF_FROM_CALENDARS` and the new allowed recipe IDs; base native/display depth 1, deep native/client depth 2 and display depth 1. A BF built from **two directly resting calendar books** is a depth-one construction, regardless of the number of underlying exposure legs. Add profile **8 `RATES_MIXED_TICK`** with native/display/client depth 1, two implied levels, direct-customer sources, allowed IN/OUT/BF_FROM_CALENDARS, max three underlying legs, no recursion, same_tick_only=false. Add profile **9 `FX_CALENDAR_LAB`** with native/display/client depth 1, two implied levels, direct-customer sources, IN/OUT, max two legs, no FX_TRIANGLE and no recursion; bind policies 1 and 10. No options activation/RFQ requirements apply. Every selected instrument starts from the diagnostic UNKNOWN metadata and becomes tradable only through the ordered OPEN state/definition commit. Client futures/strategy TIF remains IOC; scripted resting liquidity may use DAY.

The corpus has 98 instruments, below the existing 128 bound. Recipe expansion must remain below 256 declarative recipes and the separately checked simulator compiled-route limit. List the actual final counts in generated evidence; do not raise a bound merely to avoid reviewing accidental closure growth.

### 7.2 Exact recipe inventory

Retain the existing recipes 1–26. Reserve these new recipe pairs, with the first recipe BUY and the next SELL, version 1, state gates `[OPEN]`, definition eligibility required, option activation false, local depth 1, native eligible true:

| IDs | Target / direction | BUY-side source transactions; SELL reverses each side |
|---|---|---|
| 27–28 | 85 IN | buy CL M02 1, sell CL M03 1 |
| 29–30 | 86 IN | buy SR3 M2 1, sell SR3 M3 1 |
| 31–32 | 51 BF_FROM_CALENDARS | buy 48 one, sell 85 one |
| 33–34 | 63 BF_FROM_CALENDARS | buy 61 one, sell 86 one |
| 35–36 | 90 IN | buy 87 one, sell 88 one |
| 37–38 | 91 IN | buy 88 one, sell 89 one |
| 39–40 | 92 IN | buy 87 one, sell 88 two, buy 89 one |
| 41–42 | 92 BF_FROM_CALENDARS | buy 90 one, sell 91 one |
| 43–44 | 95 IN | buy 93 one, sell 94 one |
| 45–46 | 98 IN | buy 96 one, sell 97 one |

Every target quantum is 1. For each of the six new calendars 85,86,90,91,95,98, add both OUT targets in both directions: four recipes per calendar, IDs 47–70, in that calendar order, then first-leg BUY/SELL, then second-leg BUY/SELL. For calendar C=A−B: BUY A consumes BUY C and BUY B; SELL A reverses; BUY B consumes BUY A and SELL C; SELL B reverses. Each source quantity and target quantum is one. Recipe quote policies are explicit affine source-book formulas, not the target's unrelated outright quote: `A=C+B`, `B=A-C`. Reserve recipe quote policy IDs `10000+recipe_id`, allocation IDs `20000+recipe_id` when a recipe needs distinct source quote/allocation behavior. Existing target direct quotes retain their existing IDs. Add every new recipe to its target's `legal_recipes` and appropriate profile lists; pin actual new source definition versions.

For coarse BF OUT retain/author all three underlying targets, both sides, IDs 71–76 in leg order: BUY A = BUY BF + BUY B two − BUY C (consume BF ask, B asks, C bid); BUY B = BUY A + BUY C − BUY BF, yielding **two B contracts** per one A/C/BF source bundle, target quantum 2; BUY C = BUY BF − BUY A + BUY B two. SELL reverses the transactions. This target uses BF_TWO_CALENDARS private allocation rules when applicable; existing ID 62 remains the separate BF_SPLIT_MIDDLE fixture and its split-fill tests. Displayed recipes include inward calendar/BF routes and BF_FROM_CALENDARS, with two levels; OUT is executable but not disseminated in the default profile. Dedicated validation tests may inspect its exact executable quote.

The corresponding per-contract OUT quote equations are `A=BF+2*B-C`, `B=(A+C-BF)/2`, and `C=BF-A+2*B`. Source transaction quantities for B are one A, one C, and one BF for a two-contract B target bundle; the division by two belongs to pricing, not fractional source consumption.

Add required v2 `RecipeSpec.publication_policy`: `NATIVE_AND_REQUIRED_LEG_TRADES` for ordinary IN/OUT and existing split fixtures; `STRATEGIES_ONLY` for BF_FROM_CALENDARS. Enforce a construction-specific DIRECT_CUSTOMER source gate for BF_FROM_CALENDARS even when its containing futures profile's general `source_eligibility` is DIRECT_LEAVES. Forbid using the target itself, reversed canceled source resources, synthetic inferred calendars, or one source twice. Prove signed leaf exposure equality separately from nonnegative source-consumption vectors. The catalog validator must also prove quote-policy source correspondence, currencies/multipliers, quantity quanta, required profile construction, and allocation/publication compatibility.

BF recipe 31 has quote `(C12-C23)`, divisor 1, source sides BUY/SELL for the target BUY; this is a **recipe pricing policy**, while the target definition retains `(P1-2*P2+P3)`. Both identities must hold. The simulator should compile this explicit two-calendar recipe directly; it must not rely on general depth-two cancellation to discover it or silently generate disallowed routes.

### 7.3 Calendar execution examples and reports

For CL, rest C12 asks 3 @1.00 and C23 bids 4 @0.50. A client BUY BF 2 @0.50 executes two one-lot bundles. It consumes two C12 and two C23, leaving 1 and 2. Use a shared frozen front-leg anchor 70.00 and reconstruct connected leg prices **jointly**:

```text
P1 = 70.00
P2 = P1 - C12 = 69.00
P3 = P2 - C23 = 68.50
BF = 70 - 2*69 + 68.50 = 0.50
```

Client positions become `(M1:+2,M2:-4,M3:+2)`; source C12 seller changes `(-2,+2,0)`, source C23 buyer `(0,+2,-2)`. Their sum with the client is zero per maturity. The signed leg-price valuation expression is `2*1000*(70-2*69+68.50)=1000 USD`; it is **not** an upfront futures cash payment. Held-position margin is `(2+4+2)*5000=40000 USD` under the LAB per-leg charges, without a margin cash withdrawal. Futures settlement rows remain empty; actual client cash changes only by the separately charged USD 2 target fee. Neither net-zero contract count nor the strategy summary is an additional posting. Source quotes remain 1.00 and 0.50. Independently anchoring each calendar at a different middle-leg value is prohibited.

Private reporting supplies the target economic group, canonical underlying postings, the nonposting BF summary, and source strategy fill identities/quotes in their proper report or restricted truth scope. Do not expose hidden resting order identities to the engine. Public trade entries for this construction are BF 2 @0.50, C12 2 @1.00, C23 2 @0.50, followed by book depletion, in one complete event; no extra outright leg prints. The private/public join is one-to-many and retains the spread-only reason. Canonical benchmark volume counts each native instrument's own trades without treating representations as additional target progress.

For same-tick rates, rest ID 61 asks 3 @0.02 and ID 86 bids 4 @0.01. BUY two of ID 63 at 0.01 consumes two of each. With front anchor 70, allocate P2=69.98 and P3=69.97; positions are (+2,−4,+2), source remainders (1,2), and BF quote 0.01. All original underlying 0.0025 grids remain valid. Reverse-side tests must reverse positions/source sides and use the correct bid/ask quotes.

For coarse-calendar reporting, rest ID 90 bids 2 @0.0150 and ID 91 asks 2 @0.0100. SELL two BF at 0.0050 consumes both calendars. Anchor P1 at frozen 99.9525, then P2=99.9375 and P3=99.9275. Both latter prices are **off** their 0.005 outright grid but exact at private scale 8. The client posts (−2,+4,−2), and `99.9525−2*99.9375+99.9275=0.0050`. Private reports retain exact prices. Public trades contain BF, SP12, SP23 only, at their legal spread prices; **zero** outright trade entries. Source consumption and the three strategy prints are unchanged by the lack of outright prints. This is the mixed-tick notice's spread-only reporting pattern, exercised with explicit LAB values.

### 7.4 Coarse-leg fixture: notice example 1

The [CME mixed-tick notice](https://cmegroupclientsite.atlassian.net/wiki/spaces/EPICSANDBOX/pages/1929314306) describes outward rounding of a coarse underlying and resulting improvement to the resting spread. This dedicated fixture uses the same example after dividing the notice's display prices by 100 into whole IMM index points. Keep the original same-tick SR3/AI fixtures intact. The notice's 0.25/0.50 display increments correspond here to 0.0025/0.0050 points, or 0.25/0.50 bp.

Use coarse SP12 (90), front future 87 and back future 88. Price scale is 4; native coefficients are integers, private scale 8. Disable background and place:

| Interest | Price in whole points | Scale-4 coefficient | Size |
|---|---:|---:|---:|
| Resting SP12 sell | 0.0050 | 50 | 5 |
| Resting front buy | 99.9525 | 999525 | 10 |
| Implied back bid before rounding | 99.9475 | 999475 | 5 |
| Published/executable back bid | **99.9450** | **999450** | 5 |

Then submit SELL back 10 @99.9450. Only **5** contracts can execute; the other five IOC contracts cancel. Consume five spread lots and five front bid lots; front bid leaves five, spread leaves zero. Back executes at 99.9450; front source remains 99.9525. Resting spread sell executes at **0.0075**, a 0.0025-point improvement from its 0.0050 limit. Its allocations are sell front @99.9525, buy back @99.9450. This source-limit improvement is an explicit exception to retaining the spread's original quoted source price; preserve the actual underlying source economics and the exact identity `front-back=0.0075`. Do not post the target at the off-grid 99.9475 or leave the spread summary at 0.0050 after rounding.

Private target report: filled 5, leaves 0 after terminal IOC cancellation, unfilled residual 5, back price 99.9450. Source/private truth shows spread quantity 5 @0.0075 and front quantity 5 @99.9525. Public trades show these three legal prices/quantities once, followed by depleted books and one event end. For the source spread seller, positions are (front −5, back +5); front source buyer +5; back aggressor −5. Aggregate positions balance by leg.

Test the mirror ask explicitly: SP12 bid 0.0050 and front ask 99.9525 imply back ask 99.9475, rounded **up** to 99.9500. Buying back there executes the source spread buyer at **0.0025**, improving its price. All quantities remain source-capped. Negative-price round directions also use mathematical floor/ceil, not truncation toward zero. For BF_SPLIT_MIDDLE, retain adjacent-tick split quantities and their weighted exact economics; no generic equal-shift allocation may replace them.

## 8. Shared scenario-event contract

### 8.1 Ownership and envelope

Move the immutable scenario representation and validation into the shared contract/configuration boundary, with no simulator books, sockets, or event handlers in `atlas::contracts`. Add `core/include/atlas/contracts/scenario.hpp` for owned typed scenario/action/fault variants and `core/src/contracts/scenario.cpp` for pure validation helpers. Filesystem loading remains in `atlas::config`. Marketlab converts the validated immutable events to its runtime handles and schedules them. The engine may validate metadata but never use the scenario's future events or restricted truth as trading input.

Add `load_scenario_artifact(path,catalog,manifest,compiled_support)` returning an owned immutable Scenario or stable `ValidationError`. `contracts/scenario-v1.schema.json` and a compiled trusted schema validate structure; catalog/manifest checks validate financial units, references, applicable capabilities, and aggregate capacities. This supersedes the unbounded file read and duplicated parser in `marketlab/src/scenario.cpp` for v2 runs.

The top-level object has exactly these fields:

| Field | Type / requirement |
|---|---|
| `schema_version` | required constant `atlas-scenario/1` |
| `events` | required ordered array of PLACE/CANCEL/STATE/FAULT/CORRECT, max 65,536 |
| `description` | optional UTF-8 string, at most 4096 bytes, descriptive only |
| `native_depth` | optional integer string `"0"`, `"1"`, `"2"`; default `"1"`, cannot exceed selected profile/manifest support |
| `matching` | optional object mapping canonical InstrumentId hex to numeric MatchingPolicyId; default empty, max 128 keys |
| `implied_tie_order` | optional `STANDARD` or `REVERSED`; default STANDARD |
| `background` | optional background object below; absence disables background |
| `public_feeds` | optional public-feed object below |

Every default is normative, versioned behavior and appears in the normalized development projection even when omitted from file bytes. Matching overrides require an applicable complete policy, eligibility, and selected simulator support. They apply before definitions/opening and are immutable for the run. The encoder, public definition, matching engine, and effective policy hash must agree; no “test override” can advertise F while executing K. Record an `effective_configuration_sha256` computed from sorted resolved policy bindings, comparator setting, profile depth, and normalized background/public-feed settings as a diagnostic/compatibility binding alongside the mandatory exact scenario hash. This diagnostic cannot authorize a different source file.

Add `RunManifest.scenario_binding` with required fields `artifact_role="SCENARIO"`, `schema_role="SCENARIO_SCHEMA"`, `format_version="atlas-scenario/1"`, `source_clock_id` (nonzero u32 in clock registry), `time_origin="AFTER_MARKET_OPEN_COMMIT"`, `invalid_event_policy="FAIL_RUN_BEFORE_EVENT_COMMIT"`, `effective_configuration_sha256:Hash` (the resolved settings digest above), and `limits` below. Include the root manifest's required `correction_policy`, `correction_fee_policy` and `futures_cash_policy` in that effective-settings digest; reject a missing or unsupported cash policy instead of guessing a settlement model. The artifact table supplies exact file hashes/lengths; the binding resolves them, rather than duplicating a mutable filename. A v2 runtime manifest must name an explicit empty scenario when no scripted actions are intended. A CLI `--scenario` must resolve to the bound artifact bytes or fail `HASH_MISMATCH`; changes require a newly generated manifest/run identity. Do not silently override manifest seed/depth/policy from CLI options.

### 8.2 Actions, references, and financial units

Every event requires `time_ns:u64str`, bounded by the run horizon, and `type` discriminator. Event identity is `(scenario_sha256, array_index)` with zero-based index; no invented sequence field is written into legacy native messages. Fields below are required unless marked optional; all other fields are forbidden for that variant.

| Action | Fields in addition to time/type | Semantics |
|---|---|---|
| PLACE | `ref:string`, `instrument:InstrumentId`, `side:BUY\|SELL`, `price:decimal-string`, `quantity:positive-native-quantity-string`, `tif:DAY\|IOC`; optional `display:native-quantity-string`, `lmm:u16str` | Synthetic market participant order/quote. Price is in the instrument's whole quote unit at its catalog scale; quantity/display are native steps, not Money or target exposure |
| CANCEL | `ref:string` | Cancel an earlier named scripted placement; a filled/terminal order is a recorded lost race/no-op, not a new error |
| STATE | `instrument:InstrumentId`, `state:CLOSED\|PREOPEN\|OPEN\|HALTED\|EXPIRED` | Existing LAB state reducer; only OPEN permits matching. Reopen uncrossing is `LAB_REOPEN_V1` |
| CORRECT | `endpoint:u32str`, `target:"LATEST_CLIENT_EXECUTION"`; optional `price:decimal-string` | Resolve latest committed client execution on that endpoint **at application**, journal its execution ID; absent price busts, present price adjusts |
| FAULT | `fault` plus the exact tagged payload below | Delivery/control behavior, isolated from matching-state economics except its explicitly ordered control effect |

`ref` is 1–64 ASCII bytes matching `[A-Za-z0-9_:-]+`, globally unique within this scenario. It is a script-local name, not a ChildId or a book-local handle. Store the resolved endpoint/instrument/order handle privately after PLACE. Canonical instrument IDs replace runtime alias resolution. Resolve aliases only in the migration tool, refusing zero or multiple matches. Endpoint ownership comes from the catalog; PLACE/STATE cannot supply a contradictory endpoint. A native numeric SecurityID alone is insufficient to reference a scenario instrument.

Validate price parsing exactly at catalog scale, tick, half-open supported bounds, submitted guard, integral legal quantity, maximum, and `0<=display<=quantity`. Missing/zero display retains the current fully displayed-order convention; positive display is a visible slice and must be a multiple of the instrument lot quantum. A nonzero `lmm` is 1–1000 and must be explicitly entitled under §5. Only declared participant orders may use DAY on futures as marketmaking liquidity; client gateways still enforce IOC. `LAB:OIL_FUND` quantity is in **0.001-share steps**, so quantity `"1000"` is one share. Its PLACE adds broker quote liquidity under the existing broker semantics, and STATE CLOSED ends its DAY session. Do not reinterpret fund quantity as futures contracts or one whole share.

CANCEL must refer to an earlier array PLACE whose `(time_ns,index)` precedes the cancel. For this first shared format preserve the legacy rule that references cannot point forward in file order, even when their timestamps would allow sorting. A second CANCEL of the same script ref is a static error; a single cancel of an already filled order is valid. Validate ownership and format before execution. A scenario ref does not expose an engine-client order or permit canceling one by guessed handle.

CORRECT keeps the simulator's deterministic “latest client execution on endpoint” selector, now explicit: select the most recent **original execution lineage** on that endpoint and resolve its current active head. A correction does not make that lineage a new historical fill or reorder it ahead of a later original execution. A future explicit execution-reference variant requires a new supported contract variant. Missing target, a busted lineage with no active head, or a financially invalid replacement fails that event; do not silently pick an older execution instead. Prices use the resolved target instrument's whole quote units and applicable private allocation validation. Apply §6.4: retain historical counters and terminal child state; reverse/replace effective positions, allocated entry prices, **actually recorded** settlements and corrected parent economic progress. Futures entry-price valuation is not purchase cash. Retain fees only under the explicit proposed fee policy, and do not recreate consumed book liquidity. Journal the resolved origin/head/version and correction/replacement IDs so replay/deduplication cannot resolve a different target. This intentionally changes the earlier retained-progress interpretation while preserving the simulator's existing futures cash model.

### 8.3 Fault inventory and precise scope

All fault fields below are required; integer values are strings. This format deliberately includes all ten implemented faults. No collector capture-failure or unimplemented RFQ/UDS action is accepted under a successful generic fault tag.

| Fault | Payload | Behavior and validation |
|---|---|---|
| FEED | `channel:u32str`, `feed:INCREMENTAL\|DEFINITION\|SNAPSHOT`, `path:A\|B\|BOTH`, `loss_bp:u32str`, `delay_ns`, `jitter_ns` | Configure that registered stream channel/path until changed; feed must match its manifest metadata. For rates use 103/INCREMENTAL, 203/DEFINITION, 303/SNAPSHOT; LAB accepts INCREMENTAL only. Loss 0–10000, delay/jitter nonnegative |
| DISCONNECT | `endpoint:u32str` | Drop the bound running gateway/broker connection; no cancellation of accepted orders is inferred |
| OUTAGE | `endpoint`, `duration_ns` | Disconnect and refuse reconnects until application time + duration; a later OUTAGE replaces that deadline, preserving the current simulator rule |
| REPORT_DELAY | `endpoint`, `delay_ns` | Delay outgoing report writes in stream order; zero ends the setting for later writes |
| REPORT_DUPLICATE | `endpoint`, `count:u32str` | Next count eligible non-heartbeat outgoing **write batches** are physically sent twice, same bytes/sequences; no duplicate economic posting |
| REPORT_DROP | `endpoint`, `count` | Drop next count eligible non-heartbeat write batches from transport only; logical reports remain retained/replayable |
| PARTIAL_WRITE | `endpoint` | Send floor(N/2) bytes of next eligible write of N bytes, then close; never claim a complete report was delivered |
| FORWARDING_HOLD | `endpoint`, `delay_ns` | Hold subsequently admitted incoming frames in parallel to their observed-time-plus-delay deadline; preserve per-session byte/command order; zero ends hold for new frames |
| STALE_HOLDINGS | `stale:TRUE\|FALSE` as a string | Freeze/resume the public fund record; do not alter holdings used by the authoritative fund economic model |
| STALL | `duration_ns` | Socket mode blocks market processing for at most five seconds; pure virtual mode refuses this transport/scheduling fault |

Every endpoint/channel must exist in the manifest **and be running in the selected simulator subset**. Do not hardcode channels/endpoints `{1,2,3}`; FX endpoint 4 and all nine registered native stream IDs must resolve independently. Gateway report faults cannot name a UDP feed or the external engine API. FEED cannot name the ALRC TCP endpoint as though it were a channel, and 103/DEFINITION is invalid rather than an alias for 203. A settings change applies at its ordered event boundary to subsequently enqueued packets/writes, without retroactively rewriting a scheduled canonical packet.

All FAULT variants in this first shared release require the live/socket delivery components. Pure virtual matching runs must reject such a selected fault at startup instead of inheriting PR #3's absent callback/no-op behavior. Financial/state scenarios remain executable virtually. Non-sending economic replay of a previously recorded live run reproduces matching inputs and records the fault observations without reexecuting transport side effects; it is labeled economic replay, with original physical delivery evidence separate. A later tested virtual transport model must declare its own supported fault capability before accepting these faults in virtual mode.

Retain PR #3 feed random semantics: one loss draw in [0,9999] and one jitter draw in [0,jitter_ns] inclusive per path/packet, even when a current setting would make that draw irrelevant. Drop when `draw<loss_bp`; delay is `delay_ns + jitter_draw`. PRNG remains manifest PCG32 version 1. Derive independent substreams by stable registered ChannelId and path keys; feed kind is redundant validated metadata, not an identity substitute. Adding a definition stream or channel must not reshuffle LAB or another native stream's draws. Multiple report count settings replace the remaining counter; concurrent drop/duplicate controls have deterministic precedence: drop suppresses physical writes and consumes one eligible drop count, then duplicate applies only to a non-dropped batch. Journal/trace the resolved outcome. A stall or hold does not move already committed exchange events backward.

### 8.4 Timing, ordering, background, and capacity

`time_ns` is nanoseconds **since market open is fully committed**, not since process boot, not an absolute UTC timestamp. In live mode record the monotonic opening origin after construction/opening-book completion, preserving the simulator's current behavior. In virtual mode use logical origin zero. The native UTC representation uses a separately frozen UTC-origin mapping in the clock registry; scenario scheduling never reads wall-clock time for ordering.

Schedule script events in array order, assigning insertion ordinals before recurring background steps, as the current startup does. Apply by `(effective_time,insertion_ordinal)`. Different timestamps may be written out of order; array order breaks equal-time script ties. For equal-time external socket/timer inputs, the single owner assigns and journals admission ordinals; cross-run live arrival order is not promised to be identical. Late external input uses `max(observed_time,committed_time)` and records original time, effective time, and lateness. Internal scheduling into the past is an error. A replay uses the recorded applied-input order, not a new race among sockets and timers. Cancellation outcomes, corrections, and fault changes are part of that order.

The optional `background` object requires `stream_name:string` naming a manifest PCG32-v1 stream and `instruments`, a 1–128-entry array of closed `{instrument_id:InstrumentId,factor_group:u32}` objects, sorted by instrument ID with unique instruments and nonzero groups. Every member must be in the manifest selection and supported by the background generator. Preserve the legacy universe on migration: ES, CL M01/M02/M03, CL SP, and SR3 M1–M4; their groups are 1 for equity, 2 for energy, 3 for rates. New instruments enter only when explicitly listed, with stable group/substream keys.

It accepts only these additional settings, with current defaults: `shock_down_bp="1000"`, `shock_up_bp="1000"`, `add_bp="1000"`, `cancel_bp="500"`, `marketable_bp="200"`, `min_lots="1"`, `max_lots="5"`, `min_ticks="1"`, `max_ticks="5"`, `initial_levels="10"`, `orders_per_level="2"`, `add_latency_ms="0"`. Step interval remains 1 ms, reversion divisor 100, target 40 live orders per instrument, and maximum 8192 resting orders; all are explicit in the normalized runtime settings and covered by this format version. Validate probability fields 0–10000, shock probability sum and action probability sum <=10000, positive ordered min/max ranges, instrument quantity/tick limits, initial levels 1–10, orders per level 1–100, and safe latency multiplication. Bound the total opening population across selected instruments before constructing any books. Hash the explicit instrument/group list with the effective settings.

The optional `public_feeds` object requires `profile=PRECISE|CONFLATED`; accepts `interval_ns` (default 100000000, minimum 1000000), `delay_ns` and `jitter_ns` (default zero). PRECISE retains event/cut identities; CONFLATED merges over intervals and omits identities according to the existing simulator contract. Actual WebSocket/REST payload standardization is not added to this scope.

`scenario_binding.limits` is a closed object with these required values or reviewed lower bounds; none may exceed the compiled envelope:

| Field | Type / proposed upper bound |
|---|---|
| `file_bytes` | u64str `"8388608"`, checked before allocation/read |
| `event_count` | u32 integer 65536 |
| `event_payload_bytes` | u32 integer 4096 |
| `order_refs` | u32 integer 65536, retained for the run, never evicted to permit ID reuse |
| `json_depth` | u32 integer 32 |
| `horizon_ns` | u64str `"86400000000000"` (24 hours) |
| `max_delay_ns`, `max_jitter_ns`, `max_outage_ns` | u64str `"3600000000000"` each (one hour) |
| `max_stall_ns` | u64str `"5000000000"` |
| `report_fault_count` | u32 integer 1000000 |
| `pending_kernel_events` | u32 integer 262144, including script, background, and control/timer events |
| `resting_orders` | u32 integer 8192 across all selected books |
| `pending_feed_packets` | u32 integer 8192 across delayed native/LAB sends |
| `pending_feed_bytes` | u64str `"16777216"` across those sends |

Count queued A/B delivery work separately for capacity even when its payload buffer is shared; count actual allocated shared bytes once for pool use. Validate worst-case opening allocations and admit later work against live bounds. Delay+jitter/time-origin/deadline arithmetic is checked before scheduling. Preserve reserved safety/seal/control capacity. Limits supplement existing event, frame, transport, artifact aggregate, and pool bounds; they do not weaken them. Exhaustion is a named failed/incomplete run, never ordinary no-liquidity, silent event truncation, or a false successful seal.

### 8.5 Invalid events and migration

Load and validate the entire scenario, resolve immutable references, check future PLACE/CANCEL relations and selected capabilities, then publish the immutable object. Parse/shape/hash/unit/reference/capacity failures prevent readiness and sockets from opening. A syntactically valid event may still fail against runtime state; PLACE while non-OPEN, correction with no target, unsupported allocation, or a scheduling overflow fails the run **before that event's effects commit**. Preserve earlier committed history and produce the event index/ref/time/code/path in the failed result. Never skip the event, silently coerce units, or produce a successful result with an omitted fault.

Migration is an explicit offline tool, proposed `tools/shared/migrate_scenario.py`, accepting a pinned old scenario and catalog/manifest and writing new outputs without overwriting the source:

1. Accept exactly `marketlab-scenario/1`, parse with duplicate-key/size/depth checks, resolve aliases once, and retain its exact source SHA as optional `LEGACY_SCENARIO_SOURCE` provenance.
2. Preserve event array order/times/actions/quantities. Add FEED `feed=INCREMENTAL` and CORRECT `target=LATEST_CLIENT_EXECUTION`; canonicalize instrument IDs and integer representations. Preserve stale TRUE/FALSE meanings. Convert algorithm-letter overrides into explicit applicable policy IDs, requiring an unambiguous selection; future-enabled T/K is an explicit migration choice, never guessed by first occurrence.
3. Move legacy background `seed` into the derived run's named background stream, use `stream_name`, and write the explicit legacy instrument/group list in the new file. Pin PCG32 algorithm/version and substream derivation. If old behavior cannot be reproduced with that manifest, fail conversion or label it a deliberate new-run behavior change; do not claim byte-exact compatibility.
4. Emit new scenario/schema references, root correction/fee/futures-cash policies and exact hashes into a new v2 manifest, with a report listing material differences. Corrected bust progress and pause behavior are intentional changes; the pinned fees-only futures cash model is retained. Reject prior draft cash fixtures expecting a futures principal debit/refund or automatic −50 USD cash correction; do not manufacture a cash-ledger migration from notional values. Prove legacy/v2 parity only where behavior is unchanged. Rewrite native archive identities only with unambiguous retained flow→stream mapping and regenerated message/trace/index links; payload bytes may remain equal while logical IDs/hash roots change. Without that context, refuse migration. Do not relabel old journals as replayable with the new catalog/reducer.
5. Retain a legacy loader path for explicitly pinned v1 runs, or route legacy files through an explicit in-memory compatibility adapter producing a distinct compatibility identity. Never interpret `marketlab-scenario/1` as shared format solely by renaming its version string.

Original foundation workload/fault files remain valid CONTRACT_ONLY inputs and empty; no runtime service is inferred from loading them. Migrating a contract-only bundle yields an explicit empty shared scenario, with background disabled. If a runtime run imports both a shared scenario and legacy fault/workload files, only the SCENARIO role supplies executable events; reject a second active event source rather than guessing merge order. Legacy journals replay with their exact old catalog/config/scenario and executable identity. New journal headers/identity sidecars include the scenario schema/version/hash, effective settings hash, native layout hash, and selected profiles. Exchange replay reproduces reports and canonical native/LAB packet bytes; physical path scheduling decisions remain recorded transport observations/truth, not fabricated exchange inputs. Exact physical-delivery replay requires those recorded decisions separately.

## 9. Affected files and workstream responsibilities

The paths in the first column exist at the inspected baseline unless marked **new**. Names of new files are proposed concrete implementation destinations, not files created by this specification.

| Files | Required change | Owner |
|---|---|---|
| `core/include/atlas/core/catalog.hpp`, `core/src/catalog.cpp` | LMM IDs/applicability; explicit allocation rule; v2 stage/threshold and effective-policy validation; quote/recipe/economic proofs; private allocation bounds; preserve v1 validator behavior | Shared-contract/engine |
| `core/include/atlas/core/config.hpp`, `core/src/config.cpp` | Register native stream ChannelIds; bind correction/fee policy and FEES_ONLY_NO_SETTLEMENT_V1 futures cash policy; role-aware readiness, trusted schema dispatch and all reference/capacity/hash checks | Shared-contract/engine |
| `core/include/atlas/contracts/execution.hpp`, `core/src/contracts/domain.cpp`, **new** engine-owned `execution/correction_accounting.hpp`, `execution/correction_accounting.cpp` | V2 historical/economic counters, lineage/dedup records, corrected progress and outcome validation; atomic correction reducer, risk/grant/dispatch reconciliation hooks and recovery mapping | Engine; simulator reviews financial reports |
| **new** `core/include/atlas/contracts/scenario.hpp`, `core/src/contracts/scenario.cpp` | Owned event/fault/background/public-feed variants and pure validators, no simulator dependencies | Shared-contract/engine, simulator review |
| `core/src/contracts/domain.cpp`, `core/src/contracts/api.cpp`, `core/src/shared_schema.inc` | Import v2 definitions/scenarios into closed validation registry; generated schema identities; preserve engine-facing truth boundary | Shared-contract/engine |
| **new** `contracts/schemas/foundations-v2.schema.json`, `contracts/shared-v2.schema.json`, `contracts/native-layout-v2.schema.json`, `contracts/scenario-v1.schema.json` | Exact fields/variants/defaults described here; reuse unchanged operational definitions without weakening v1 | Shared-contract/engine |
| **new** `contracts/account-recovery-v2.schema.json`, `contracts/api-v2.schema.json`, `contracts/run-result-v2.schema.json`, `contracts/analytics-v2.json` | Explicit historical/economic projection fields and lineage-aware gateway recovery; canonical stream watermarks and full packet/message keys in analytics. Preserve all v1 schemas; bind v2 schemas to the v2 contract instead of silently changing v1 payloads | Shared-contract/engine + API/data |
| `contracts/domain-v1.json`, `contracts/ownership-v1.json`, `contracts/operational-enums-v1.json` | Keep v1 artifacts; create corresponding versioned successors only for changed registries, maintaining existing enum numeric codes | Shared-contract/engine + API/data |
| `tools/shared/generate_schemas.py`, **new** `tools/generate_catalog_contract_v2.py` | Explicit versioned generation; stable ID reservations; no automatic mutation of legacy fixtures | Shared-contract/engine |
| `tools/shared/generate_fixtures.py`, `tools/check_contracts`, `tools/shared/check_shared.py`, `tools/contract_probe.cpp` | Add v2 corpus/check mode, scenario/native binding probes, exact hash inventory and negative fixtures; retain old mode | Shared-contract/engine |
| **new** `tools/shared/migrate_scenario.py` | Explicit legacy migration and comparison report | Shared-contract/engine + simulator |
| `marketlab/cme-mdp3-v13.json`, `tools/cme_layout.py`, `tools/shared/acquire_native_layout.py` | Audit full descriptor/provenance; use six-template support allowlist despite descriptor 55; retain no-download offline tests | Shared-contract/engine audit, simulator encoder |
| `marketlab/include/marketlab/cme_publisher.hpp`, `marketlab/src/cme_publisher.cpp` | Distinct native stream ChannelIds; continuous sequence per registered stream; explicit auxiliary-message to incremental-cut links, effective algorithm and checked packet fields | Simulator |
| `marketlab/src/lab_segments.cpp`, `marketlab/include/marketlab/lab_segments.hpp` | Lookup channel by explicit ID/format, map policy IDs, LMM applicability, new instruments/recipes, fail unsupported policy rather than silently skipping | Simulator |
| `marketlab/src/allocation.cpp`, `marketlab/include/marketlab/allocation.hpp`, `marketlab/src/order_book.cpp` | Preserve/post-stage threshold semantics; enforce full policy parameters, TOP/LMM eligibility, quantum-safe stages and residuals | Simulator |
| `marketlab/src/segment_engine.cpp`, `marketlab/include/marketlab/segment_engine.hpp`, `marketlab/src/gateway.cpp`, `marketlab/src/account.cpp`, `marketlab/src/broker.cpp` | Master quote convention, staged source economics and lineage corrections; preserve empty futures settlement vectors/fees-only cash, separate notional/entry price/margin from cash, and reverse actual broker settlement rows. Produce lineage-aware recovery without synthesized principal | Simulator; engine reviews economics |
| `marketlab/src/scenario.cpp`, `marketlab/include/marketlab/scenario.hpp`, `marketlab/src/exchange.cpp` | Consume shared validated object; format-aware faults; typed references/effective policy; selected FX futures/calendar endpoint 4; migration adapter | Simulator |
| `marketlab/src/live_exchange.cpp`, `marketlab/src/md_transport.cpp`, `marketlab/src/main.cpp`, `marketlab/src/virtual_run.cpp` | Native A/B/definition/snapshot sockets, deterministic timestamp mapping, transport capacities/errors, role readiness, replay/seal/final cuts | Simulator |
| `marketlab/src/md_publisher.cpp`, `marketlab/src/public_feeds.cpp`, `marketlab/src/stage_trace.cpp` | Construction-specific trade prints; consistent one-event publication; preserve canonical public-feed source and truthful trace/correlation | Simulator + API/data |
| `core/include/atlas/contracts/observability.hpp`, `core/src/contracts/export.cpp`, `core/src/contracts/journal_json.cpp`, `tools/shared/trace_export.cpp`, `tools/shared/export_fixture_bundle.py` | Preserve existing identity fields with distinct stream IDs throughout trace/raw-packet associations, indexes, replay and watermark export; record correction associations/account revisions with original input causality | Engine/data |
| **new** `scenarios/catalog-contract-v2/**` | 98-definition corpus, 76-recipe inventory, policies/profiles, versioned schemas/native descriptors, scenarios/manifests/expected outputs and exact hashes | Shared-contract/engine + simulator |
| `tests/contracts/foundations.cpp`, `tests/shared/contracts.cpp`, three `tests/shared/*_consumer.cpp` and `tests/contracts/*_consumer.cpp` | Independent old/new loads, capability matrix, owned scenario consumer boundary, hash and semantic failures | Shared-contract/engine |
| `tests/reference/test_economics.py`, `test_configuration_boundaries.py`, `test_identity_hashes.py`, `test_shared_contracts.py`, `allocation.py`, `implied.py`, **new** correction-accounting fixtures/tests under `tests/contracts/` | Independent literal nonzero-c/divisor pricing; five-contract bust/price/duplicate/recovery oracle; three-feed sequence-1 packet/message/trace/index identities and compatibility | Shared-contract/engine and independent review |
| `marketlab/tests/allocation_test.cpp`, `segment_engine_test.cpp`, `gateway_test.cpp`, `faults_test.cpp`, `market_data_test.cpp`, `virtual_run_test.cpp`, `cme_dump.cpp` | Stage, economics, fault, real socket, recovery and deterministic replay tests | Simulator |
| `tools/test_cme_sbe.py`, `tools/test_mdp3_inspect.py`, `tools/mdp3_inspect.py` | Fraction-based price comparison, six-template independent vectors and feed-domain/capture checks | Engine/data independent validation |
| `CMakeLists.txt`, `marketlab/CMakeLists.txt`, `.github/workflows/foundations.yml` | Link pure shared scenario contracts, register both compatibility suites and Linux socket tests, retain dependency boundaries | Shared-contract/engine + simulator |
| `README.md`, `marketlab/README.md`, `scenarios/marketlab/README.md`, `docs/contracts/task1b-protocol.md`, **new** `docs/contracts/catalog-contract-v2-migration.md` | Final commands, new fields/version selection, scope/readiness, exact migration and release evidence | All three workstreams |

The shared-contract/engine workstream owns specification, schema/types, immutable catalog economics, validators, native layout audit, engine decoder capability declaration, compatibility, and release bindings. The simulator owns matching/allocation reducers, encoder, live transports, scenario execution, source economics and reports. API/data owns observation/capture interpretation, clock/cut/export schema review, and independent public/private correlation checks. No workstream marks another binary TESTED on its behalf. All three review material contract changes.

Actual engine native decoder/arbiter/recovery implementation remains a separately reviewable integration chunk under the engine workstream. Publisher acceptance can complete with that readiness still DECLARED; native engine trading acceptance cannot. The manifest and health report must say which outcome was achieved. GCP capture qualification is not a prerequisite for loopback correctness, and loopback correctness is not reported as GCP capture qualification.

## 10. Dependency-ordered implementation plan

Each chunk is independently reviewable and includes its focused tests. Approving this document authorizes none of them until implementation is separately requested.

| Chunk | Deliverable / dependency | Reviewable exit evidence |
|---|---|---|
| **C1 — version and pure contracts** | New schema/types, native stream registry, role validation, correction/projection/recovery shapes; bind correction/fee/futures-cash policies with separate position-price, valuation, margin, fee and settlement semantics; trusted legacy support, no runtime reducers | Old artifacts load identically; invalid stream IDs, missing accounting policy and nonempty pure-futures settlements under fees-only policy fail; new owned fixtures compile/load |
| **C2 — financial catalog** | Depends C1. Stable IDs, A/T/K policies, O/Q threshold 10, futures LMM IDs, PK formula/zero, AB/AI reference average, distinct dated rates, calendars/coarse/FX fixtures and profile/recipe metadata | Independent exact expected allocations/positions; all 98 definitions and 76 recipe records validate; no old corpus edits |
| **C3 — shared scenarios and migration** | Depends C1, uses C2 IDs. Bounded loader, explicit correction policy, legacy adapter, flow-context native archive conversion and manifest binding | Parity only for unchanged economics; retained-progress correction semantics are reported as changed; ambiguous archive stream mappings fail; deterministic hashes/ties |
| **C4a — simulator financial integration** | Depends C2/C3 and PR #3. Correct quotes/allocations and matching; atomic lineage corrections that retain fees-only futures cash and actual broker purchase settlements, with terminal IOC history retained | Nonzero-c arithmetic and FIN cases; futures bust/price correction have zero settlement-cash delta; broker reverses actual recorded cash; no principal synthesis, source restoration or double fee/history count |
| **C4b — engine correction accounting** | Depends C1/C3 and C4a reports, independent of native decoder. Corrected progress/outcome and lineage recovery; distinguish entry-price/P&L views, reference gross, held/pending margin and actual settlement/fee cash in risk/dispatch/grant hooks | COR fixtures match the simulator cash model and independent valuation arithmetic, including futures unchanged cash versus broker cash adjustment; no fabricated gateway parent mapping or implicit P&L settlement |
| **C5 — native layout and byte audit** | Depends C1; can proceed alongside C2–C4. Pinned provenance, six-template manifest, independently authored bytes, exact scales/nulls/operation/event rules | Descriptor/source/hash verification; unsupported 55/37/order-level payload rejection; encoder parity plus independent manually reviewed vectors; publisher implementation evidence only |
| **C6 — live A/B publication** | Depends C3/C4a/C5 and correction boundary tests in C4b. Registered native streams, A/B sockets, incremental-cut recovery/fences and per-stream indexes/watermarks | Three simultaneous sequence-1 feeds yield distinct message/index/trace/replay identities; real socket/fault/recovery tests pass with decoder readiness separately stated |
| **C7 — engine native consumption** | Depends C4b/C5/C6. Decoder/arbiter/event assembly, typed auxiliary-stream association, recovery and corrected-progress reconciliation | Selected native trading channels become ready only with their own evidence; stale/reused stream identities and unreconciled correction state block trading |
| **C8 — compatibility and release** | Depends C1–C6 including both C4 subchunks for the specified publisher/contract release; C7 additionally for engine native-trading release | Unchanged v1 identities/bytes, reviewed v2 projection/recovery/stream schemas, correction migration report, exact hashes and all applicable acceptance rows |

Do not merge a metadata change that says a runtime feature is TESTED before its implementation chunk/evidence. Partial releases pin exact revisions/artifact hashes and list remaining chunks. No baseline is auto-updated by configure/build/test.

## 11. Verification and objective acceptance criteria

### 11.1 Required financial and validation tests

Use independent Python `Fraction`/`Decimal` calculations and separately authored byte tables. Sharing declarative definitions is allowed; copying simulator control flow into its oracle is not sufficient.

| ID | Required test and measurable result |
|---|---|
| FIN-01 | PK at four settlements quotes exactly 0; quote 0.02 shifts each by 0.02 and returns average change 0.02; bp conversion is 2, not 0.02 or 8; nonuniform settlements also satisfy the formula |
| FIN-02 | AB/AI reference equals actual leg-reference average 70. Direct 70.01 produces the specified valid allocation; direct 2 produces an allocation-bound refusal before any book/account/publication mutation |
| FIN-03 | Direct mixed SP/BF anchors all but last to frozen settlements and solves the formula, including negative quote/weight, non-unit divisor, missing reference, zero final weight, overflow, out-of-bounds and excess private precision |
| FIN-04 | FS/PK equal shifts retain each frozen settlement difference; unrepresentable equal shifts refuse, with no silent fallback to last-leg allocation |
| FIN-05 | CL and same-tick rates examples in §7.3 match positions, prices, source remainders, notional/valuation expressions, margin charges, actual cash/fees and report cardinality in both directions. CL two-BF example has 40000 USD margin requirement and only a 2 USD fee cash debit, no 1000 USD strategy purchase transfer |
| FIN-06 | Coarse SP example fills 5 of 10, source capacities 5/10 reduce to 0/5, spread improves 0.0050→0.0075, mirror ask improves to 0.0025; every public outright price is on tick |
| FIN-07 | Coarse calendar/BF example retains off-tick private prices 99.9375/99.9275 and prints exactly three strategy entries, zero outright entries; exposure/valuation and source quote equations agree, with futures settlements empty and actual cash changed only by fees |
| FIN-08 | Existing BF split-middle, ratio legal bundles, 26-leg strips, source-specific economic prices and nonposting views remain correct; two-lot OUT with odd aggressor quantity cannot create a partial bundle |
| FIN-09 | Original AI positive same-tick fixture still validates; replacing an underlying with a coarse clone, unequal band/origin/scale, >4 legs, or prohibited recursion fails eligibility; AB/PK cannot imply |
| FIN-10 | Independent literal Fraction fixture c=6,D=4,w=[1,−1],P1=70,Q=2 solves P2=68 and reprices to 2. Assert the former solver's P2=86 reprices to −2.5; execute evaluator and direct solver, with no changed LAB instrument/default |
| FIN-11 | Settlement-relative c=6,D=4,w=[1,1],S=[70,70] has Q_at_settlement=1.5; Q=2 gives equal shift 1 and [71,71], or anchored-first solution [70,72]. Both reprice to 2; zero-constant PK/FS examples retain their original expected results |
| FIN-12 | At five futures contracts @70, distinguish 350000 USD entry/reference notional, 25000 USD held margin requirement and 5 USD fee. Before/after normal fill, only fee affects cash; margin is a capacity requirement, no principal settlement row exists. Nonempty pure-futures settlement rows under the bound policy fail SETTLEMENT_POLICY_MISMATCH; broker rows remain valid |
| COR-01 | Complete futures bust yields positions/economic quantity/confirmed progress 0, remaining target 5, history 5, terminal IOC leaves/fillable 0. Both settlement vectors are empty: cash stays C0−5, there is no 350000 refund; with no other positions reference gross/margin requirement become 0. No replacement child/grant/send is created |
| COR-02 | Futures price-only 70→70.01 retains positions +5, confirmed progress/history 5 and terminal IOC. Entry-price notional becomes 350050, reference gross remains 350000 and margin 25000. At fixed M=70, valuation/P&L worsens by 50 USD while settlement-cash delta is **0**, cash C0−5 and fees 5. Accounting revisions advance once; replacement is not another fill or implicit P&L settlement |
| COR-03 | Identical correction association and replacement-fragment deliveries, including new outer report sequences, replay, post-recovery duplicates and redelivery after a later correction, cause no second ledger/progress/fee/revision/grant effect or head rollback. Conflicting correction reuse or a new stale-head reversal blocks/requires recovery without another reversal |
| COR-04 | Association-first and group-first price corrections quarantine incomplete counterparts. No transient half reversal or double position/progress is published; unknown prior content, bad hash/version/owner and recovery-retention exhaustion block trading explicitly |
| COR-05 | Bust one side of an existing hedge: apply the valid correction, show actual stress/margin/gross deficit, preserve live/UNKNOWN reservations/public holds, invalidate stale work and fence dispatch, including while replacement is pending. Only reconciled explicit resume may plan again; CANCEL_REQUESTED remains monotone and terminal parents retain lifecycle with corrected residual/outcome |
| COR-06 | Recover/replay lineage heads/entry prices, historical/economic quantities, actual settlement vectors including empty futures vectors, fee totals, policy IDs, correction digests, revisions and parent pause state exactly. Never derive cash from entry notional or a valuation mark. Missing mappings/history or mismatched cash policy prevents readiness |
| COR-07 | Independent BROKER 10-share fixtures @25.00: fee 0.05, actual settlement −250.00 and cash B0−250.05. Bust reverses 250.00 once, shares to 0, cash B0−0.05; price correction 25.01 preserves shares with net cash adjustment −0.10, cash B0−250.15. Check reservation 251.06 at limit 25.10, terminal reservation release, exact residuals, duplicates and no futures-wallet movement |
| MATCH-01 | No scenario override: SR3 uses A, AB/PK policy 9/T, new FX calendars policy 10/K; effective definition MatchAlgorithm agrees with actual policy |
| MATCH-02 | TOP sizes 2/3/4, lifetime use 39/40/41, equal-price arrivals, bettering/cancel/refresh, depletion and hidden reserve produce specified rights; implied slices never receive TOP |
| MATCH-03 | On T/K futures calendars/packs, both allowed LMMs actually receive their 5%/6% budgets; one-lot shortage honors time priority; ineligible/unknown maker fails; implied slices never receive LMM |
| MATCH-04 | K FIFO ceil for quantities 1/2/3/49, remaining pro-rata, zero-share leveling size/time ties, and final residual exactly conserve legal quantity; no bundle splitting |
| MATCH-05 | O/Q size thresholds 9/10/11 differ from result minima 1/2/3; post-TOP/LMM sizes and hidden reserve cases follow §5.3; threshold-excluded order may receive residual FIFO |
| MATCH-06 | Same-price direct/nonoverlapping implied pools use the correct target policy and source-book policies, with no shared-origin overconsumption or order-count-dependent arithmetic overflow |
| VAL-01 | Both trusted schema versions agree with Python JSON Schema on accepted/rejected samples; duplicate keys/unknown fields/version/tags/bad Unicode/decimal overflow/size/depth errors fail before publication |
| VAL-02 | Every new leg, recipe, maturity/factor, quote/allocation/policy/profile/LMM/channel reference resolves; wrong segment/version/sign/quantity/quote identity fails atomically |
| VAL-03 | Missing/zero/stale/wrong hashes, source length/layout mismatch, forged capability, bad allowlist, same endpoint tuple, channel format mismatch, and offset/port overflow fail readiness with precise paths |
| VAL-04 | Deliberately exceed each scenario/event/reference/kernel/resting/feed count/byte bound by one; fail without omitted events, silent drop, partial catalog, or successful seal |

### 11.2 Scenario, compatibility, and integration tests

| ID | Required test and measurable result |
|---|---|
| SCN-01 | One positive/negative case per action and all ten faults, including endpoints 1/2/3/4/5 and actual native feed IDs; unsupported selected capabilities fail before sockets |
| SCN-02 | Equal-time array events execute in index order; cancel-before-place, reused ref, duplicate cancel and invalid later state fail; a single cancel losing a fill race is an explicit no-op |
| SCN-03 | UTC clock changes cannot alter scenario order; late inputs clamp once and retain observed/effective/lateness; replay uses original owner order and resolved correction lineage IDs, reproducing corrected quantities/progress, pause state and canonical output digests |
| SCN-04 | Migration preserves unchanged event behavior and source provenance, rejects alias/policy ambiguity, moves seeds explicitly, and reports intended changed economics; legacy source bytes are untouched |
| SCN-05 | Empty foundation workload/fault fixtures still load as CONTRACT_ONLY; explicit empty v2 scenario creates no background orders; no second active script source is accepted |
| CMP-01 | Checked-in v1 file hashes, LAB byte vectors/tags, C++ independent consumers, and original failure results remain unchanged; v1 loader refuses v2 material input rather than reinterpreting it |
| CMP-02 | Three independent shared-contract consumers load the same v2 bundle and agree on catalog/scenario/native identities without linking marketlab; schema-only support never claims a service exists |
| CMP-03 | Existing MessageKey/ChannelCut fields and LAB/native binary layouts remain unchanged; flattened default registry contains 13 distinct ChannelIds. Reusing incremental ID for auxiliary feeds fails. Native archive conversion needs preserved unambiguous flow context and regenerates message/trace/index references; missing context is refused |
| CMP-04 | V2 schemas require history/economic fields and correction/fee/futures-cash policies; reject prior draft retained-progress or principal-cash fixtures/checkpoints. Preserve pinned fees-only futures ledger behavior and independent broker cash settlements. Legacy journals use their pinned reducer; nonzero-c fixtures cannot use the old offset convention |
| CME-01 | Independent vectors cover all six supported templates, every repeating-group form including 8-byte dimensions, required/optional nulls, scale-2/4/5 conversions, maximum rows, negative prices and exact full-byte consumption |
| CME-02 | Template 55 descriptor presence does not enable it; template 37/unknown material messages and nonempty unsupported order groups invalidate known scope/channel; no decoder can skip by length unless explicitly allowed |
| CME-03 | Incremental packet sequences and per-instrument RptSeq obey their separate domains; two consecutive definition/snapshot loops continue their packet sequence; overflow refuses before wrapping |
| CME-04 | A multi-packet event produces zero actionable intermediate commits and exactly one final commit; missing final packet and false/duplicate event-end combinations cannot create a valid complete view |
| CME-05 | For one run and epoch 1, publish sequence 1 on rates channels 103,203,303 with message ordinal 0. Their three MessageKeys and generated message/trace IDs are distinct, using existing identity fields alone. A+B produce three canonical packet rows and six physical observations; trace links, raw-byte indexes and replay retain all three without dedup collision. Conflicting bytes for 103/1/1 fail only that key; different 203/303 payloads are not duplicates |
| NET-01 | Actual loopback receivers bind native incremental A/B, definitions and snapshots for rates 103 and at least one other segment; bytes/headers/sequences match the manifest and no native bytes arrive at LAB endpoints |
| NET-02 | No-fault native A/B pairs are byte-identical for every canonical key. A-first, B-first, A-only loss, B-only loss, both-path gap and conflicting duplicate cases retain both observations and yield defined valid/invalid state |
| NET-03 | Frozen native SBE snapshot loop and ALRC snapshot have the same native incremental cut/state; buffered successors apply in order; missing report/definition/chunk, epoch mismatch and buffer overflow cannot install a partial state |
| NET-04 | One actual gateway IOC produces matching private report, correct per-format publication fences, native and LAB book depletion, and exact final positions; dual publication does not double-fill or double-count canonical public volume |
| NET-05 | Native definition MatchAlgorithm and leg metadata match the selected effective policy/definition versions, including a scenario override; fund/options never appear in the native allowlist |
| NET-06 | Native/LAB delay/loss streams are reproducible and independent; native truth sequence is read at byte 0; an injected send failure/queue exhaustion is counted and cannot produce a successful complete publication claim |
| NET-07 | Real TCP tests execute coarse SP, two-calendar BF, and new FX K calendar paths; final reports/sources/prices match FIN/MATCH expectations, including off-tick private versus absent public outright entries |
| NET-08 | Interleave actual UDP A/B sequence-1 packets from all three rates feeds; resolve 103/203/303 from manifest-bound flows before identity creation. Snapshot delivery MessageKey uses 303 while its LastMsgSeqNumProcessed links to 103. Trace/index/replay assertions from CME-05 pass; FEED 103/DEFINITION and ambiguous flow mappings fail instead of being remapped |
| READY-01 | Simulator-publisher role succeeds for a supported audited native subset with engine decoder DECLARED; engine-trading role refuses the same native channel until its own tested implementation is present |
| READY-02 | Contract-only loads still open zero sockets. Old run-manifest capability refusal remains. Successful publisher readiness does not alter the engine's instrument decoder fields or imply Task 1/GCP qualification |

Passing criteria are exact logical comparisons and zero unaccounted effects; no performance percentile substitutes for correctness. Execute the financial/allocation suite in virtual mode and repeat the named integration cases over real loopback sockets. Capture actual UDP payloads/receiver observations for publication evidence; the simulator's dump executable alone cannot satisfy NET rows.

### 11.3 Qualification and release evidence

The implementation must document exact commands in the owning repository. Preserve the existing pinned Linux build/check entry points, adding a versioned corpus option rather than changing legacy meanings:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
python3.12 tools/check_contracts --build build/linux-debug --subset all
# Proposed new option, to be implemented and documented:
python3.12 tools/check_contracts --build build/linux-debug --corpus catalog-contract-v2
```

Register native socket/scenario/financial tests with CTest; supply release and ASan/UBSan runs and a separate native Linux TSan run appropriate to changed ownership/queues. Fuzz the new bounded scenario/native parsers for malformed lengths, variants, decimals and group counts. A known unsupported local sanitizer environment is reported as unverified and does not satisfy the authoritative native Linux gate. Compatibility checks compare old committed baselines and new reviewed snapshots, never regenerate expected values from the current implementation during a test.

Publisher/contract release requires C1–C6/C8, including C4a/C4b and FIN/COR/MATCH/VAL/SCN/CMP/CME/NET plus applicable READY rows, against one final revision/hash set. Engine native-trading release additionally requires C7 and actual complete-event/arbitration/recovery integration with the correction reducer. Deliver identity/schema audit, exact corrected economic outputs and independent nonzero-constant arithmetic, three-feed sequence-1 trace/index/replay evidence, correction migration/recovery results, commands and hashes, per-binary capability matrix, and unresolved review items. An isolated correction reducer test does not claim a full engine service exists; an unimplemented engine integration remains unready. Failed cases block their relevant release capability without weakening legacy tests.

## 12. Defaults and remaining review decisions

The following are concrete proposed defaults, not blanks implementers may fill differently:

| Decision | Proposed default / review consequence |
|---|---|
| Version and compatibility | Package 2.0.0 and new fixture corpus; preserve LAB wire 1 and all v1 artifacts. This follows the existing material-change rule rather than silently widening v1 |
| Native publication scope | Distinct incremental 101–103, definition 201–203 and snapshot 301–303 ChannelIds (13 total including LAB); six templates, 1420-byte payload, 1-second loops and incremental-cut ALRC recovery; existing message identity fields retained |
| Layout promotion | Audit the recorded version-13 source/descriptor identities and independent bytes before TESTED publication. Schema 55 remains unsupported despite descriptor presence |
| Matching | A for 30–33/87–89; T policy 9 for AB/PK; K policy 10 for new 6E/6C calendars; allow synthetic futures LMM IDs 1/2 at 5%/6%, retain TOP 3/cap40, K 40/60 split |
| O/Q participation | 10 displayed lots entering pro-rata, inclusive; retain independent two-lot resulting minimum and three-lot TOP requirement |
| Catalog scope | Reserve IDs 85–98, 76 explicit recipes, distinct dated LAB rates maturities; preserve original same-tick underlying schedules and Spot+ fixtures |
| Financial convention | PK whole index-point mean changes with zero baseline; 0.01 point = 1 bp. Equal-shift FS/PK; frozen-all-but-last direct mixed ticks; all allocations validated before commit |
| Affine convention | Master formula `(c+sum(w*P))/D`, numerator-unit constant; settlement-relative baseline c/D and nonzero-c/D=4 independent acceptance fixtures |
| Correction accounting | Reverse effective positions and parent economic progress; reverse/replace cash only through actual recorded settlement rows and the explicit fee policy. Preserve history/terminal IOC, reconcile risk/holds and require explicit resume; a terminal parent's corrected residual needs a new instruction |
| Correction fees — approval required | Proposed RETAIN_CUMULATIVE_CHARGES_V1: retain charged fees on bust/price correction and charge no second fee for replacement. A refund policy needs an explicit reviewed amendment |
| Futures cash model | Pin implemented FEES_ONLY_NO_SETTLEMENT_V1: no futures principal or automatic P&L/variation-margin cash transfer. Notional, fixed-mark valuation and margin/reservations remain separate; broker purchase cash still settles explicitly |
| Calendar allocation/reporting | Joint source-consistent allocation anchored at the frozen front leg; spread-only public prints for BF versus two calendars; private off-tick precision 8 |
| Scenario format | Shared `atlas-scenario/1`, preserve implemented action/fault semantics, explicit manifest seed/policy binding, 65536 events/8 MiB file and listed fail-fast capacities |

Review must approve the proposed LAB defaults, including **O/Q participation 10 lots**, independent **two-lot resulting minimum**, and futures LMM **5%/6%**, along with the FX grids/maturities, native stream topology, explicit-resume correction behavior and retained-fee policy. Pinning the implemented fees-only futures cash model removes the notional/principal error; whether to introduce a future P&L or variation-margin settlement cycle requires a separate accounting specification and is not selected here. Valuation examples use an explicit fixed mark, not an implicit cash rule. The master affine convention and reversal of busted economic progress are correctness requirements. Changing an approved policy must update examples, validators, fixtures, hashes and tests together. Recorded native source identity still needs audit and decoder readiness has its own milestone. This remains specification-only; no implementation or capability promotion is authorized here.
