# Task 1A ownership and dependency boundary

The execution workstream coordinates shared build/versioning and owns financial types, catalogs, quote/allocation metadata, recipes and engine admission semantics. The simulator reviews economics and reports and owns matching/session/wire implementation. API/data/analytics reviews serialization and owns transport, projection, evidence and cloud endpoint metadata. All three must acknowledge a released source/hash subset. Runnable consumer probes establish compilation and loading; they do not impersonate human review.

`atlas::types → standard library`; `atlas::contracts → atlas::types`; `atlas::config → atlas::contracts` with a private JSON dependency. Boost.Test is a test-only included runner. No source here links an engine book, simulator matcher, solver, socket, database or cloud SDK. (The later `atlas_api` HTTP/SSE adapter under `core/src/api/` is a separate API/data-owned library with its own socket reactor; none of these Task 1A libraries link it.) No shared C++ ABI is promised across processes. Native structs, including the original simulator scaffold, are never used as codecs.

The engine, simulator and API/data example executables each load the same complete immutable bundle through their own translation unit. Their next integration dependencies are the applicable Task 1B message/schema releases, independently reviewed native-layout bytes, and separately authorized runtime tasks. Native decoder capability and matcher capability remain DECLARED. Supplied master evidence dated 29 November is preserved with provenance and limitations; it is not a new current-CME certification.

## Financial meanings

Rationals use whole quote/currency/basis units; Price uses its instrument's scaled coefficient. Money is fixed at eight fractional digits with an explicit currency. Native contract/share/report quantities, progress, exposure and allocated prices cannot convert implicitly. Policy IDs have separate quote, allocation, fee and matching types/registries. Generated IDs contain nonzero producer and counter halves serialized little endian; exported generated IDs require run qualification. Epoch/sequence domains are independent; zero is invalid when applied/generated, and overflow returns a barrier error.

Arithmetic uses reduced i64 fractions and checked signed/unsigned 128-bit intermediates. Addition checks the widened sum; multiplication cross-cancels; INT64_MIN magnitudes do not invoke signed negation overflow. There is no floating-point finance. Operations reject unsupported representational bounds explicitly. In particular, step rounding may reject a rational quotient that itself exceeds reduced-i64 storage even if a larger intermediate representation might rescue a final result. `OVERFLOW` is a representational refusal, never a rounded or saturated approximation. Admission checks maximum configured margin, fees and conservative gross constituent cash sums. A strategy's displayed quote is never treated as universal cash value.

Ticks are ordered contiguous half-open bands with explicit origins. Outward displayed asks round up/bids down. Buy guards snap down/sell guards up. Submitted limits must already be legal. Private allocations retain exact rational whole quotes and their allocation-policy ID. Settlement posting records exact value, rounded Money and signed exact-minus-posted residual. Resource normalization rejects negative consumptions; exposure cancellation cannot erase a consumed resource or a conservative constituent margin charge.

## Closed registries and configuration

`contracts/schemas/foundations.schema.json` uses JSON Schema 2020-12 and includes every 1A record, required field and enum. The C++ validator uses exactly its authored closed vocabulary; its schema digest is compiled into the loader, so a bundle cannot weaken validation by replacing the schema. Python independently validates with the pinned complete 2020-12 engine. Unknown material fields, invalid Unicode, duplicate JSON keys, excessive depth, unknown tags and unresolved references fail before publication. `annotations` accepts descriptive strings only and has no executable semantics.

The public Catalog construction path validates the entire owned graph and returns `shared_ptr<const Catalog>`. Original definition/group order remains available while flattened economic exposures are sorted and normalized. Definition cycles, cross-segment native constructions, unknown references, invalid progress mappings, inconsistent quantities/currencies and unsupported precision cannot publish a partial catalog. Bounds describe admitted LAB workloads, never exchange capabilities. The contract-only JSON definition envelope is checked against the configured frame byte budget plus the master-defined 44-byte header. Actual binary body sizes/bindings must be checked by Task 1B; no guessed native sizeof is a wire format.

Paths are bundle relative with no dot/traversal components, unapproved absolute paths or symlink escapes. File size is checked before allocation. JSON depth is at most 32 and aggregate artifact bytes are bounded. Hashes bind exact bytes; semantic normalization is a separate operation. A full RunManifest contains topology, independent endpoints/sessions/channels, clocks, immutable hash references, all admitted bounds, credits/queues/pools, staleness/retry/catch-up policy, independent PRNG streams, accounts/limits, producer prefixes, archive/capture configuration and secret references. Actual 1B schemas and binding checks are explicit missing dependencies, not empty hashes or readiness defaults.

## Future barriers (metadata only)

Static economics/holdings/scenario changes require stop, reconciliation and a new run/config fence with fresh hashes. Additive recognized option UDS requires an affected-component pause, validated capacity, public definition commit, atomic catalog/recipe installation, affected-job invalidation and only then tradability. Existing instrument IDs survive additive catalog epochs. Dynamic eligibility/state changes use ordered events and immediately invalidate affected candidates. Session/channel resets create explicit new epochs and synchronization; reconnect reuse is permitted only for the exact same accepted-order/sequence domain, with a fresh connection incarnation. No reducer for these future transitions is implemented by Task 1A.

## Market-data receiver boundary (spec §10)

The market-data receiver in `market_data/` is an engine-workstream component. It depends
on `atlas::config`, `atlas::trace`, `atlas::queues` and Boost.Asio. It links no simulator
target and includes no simulator header, so its engine receiver state is independent of
the simulator's matching state; the real-socket test runs both binaries as separate
processes and never shows simulator truth to the receiver.

Native decoder capability is now implemented and tested rather than DECLARED, but
deployment capability remains a configuration fact: a binding that does not record a
tested-decoder capability for the executing binary reports `DECODER_CAPABILITY_UNTESTED`
and the component is not receiver-ready. Matcher capability is unchanged by this work.

The receiver introduces three owned contracts and one correction, all of which are
proposals here and require the reviews listed below. **No approval has occurred** except
where a row's status records one.

| Change | Owner who must review | Status |
| --- | --- | --- |
| `atlas-contracts/3.0.0` tag; `atlas-native-market-snapshot/2` aggregate identity; `NATIVE_RECOVERY_SCHEMA` artifact role; the v3 shared and foundation schemas; the v3 shared-bundle role `SOURCE_RUN_MANIFEST` and the v3 shared-bundle artifact bound of 64 | Shared-contract owner | Proposed |
| Publisher V2 recovery mode; the `recovery_mode` and `recovery_schema_sha256` native binding fields; the publisher takes `run_manifest_sha256` from the bundle's `SOURCE_RUN_MANIFEST` artifact | Simulator owner | Approved by the simulator owner (Richard, 2026-12-11, reviewed at `98e3391`), with the `SOURCE_RUN_MANIFEST` change he proposed. Simulator side implemented by the simulator owner (`marketlab/v2-recovery` `55795b6`, merged in integration round 6); committed demo bundles still bind V1 until the shared-contract row clears |
| ATJR file version 2, file kind 3, record tags 11–13, payload identities 7–9, the `receiver_events` sidecar, `atlas-md-receiver/1` | API and data owners | Signed off by API/data owner (Miguel, 2026-12-11, at `1a3f9d3`) |
| Receiver capability evidence leaving the `IMPLEMENTED` state | Acceptance evidence from a recorded acceptance run | Not performed |
| Scenario tag `atlas-scenario/2` and its schema `contracts/scenario-v2.schema.json` (v3 vocabulary only); the `FENCE_DROP {endpoint, count}` and `LATE_GROUP {endpoint}` scenario faults; the v3 `ScenarioBinding.format_version` enum `atlas-scenario/1`/`atlas-scenario/2` | Shared-contract owner, Simulator owner, API and data owners | Signed off by the simulator owner (Richard, 2026-12-11, at `98e3391`; marketlab adapter approved, `scenario_v3_test` and `faults_test` pass, marketlab 21/21 on macOS). API/data owner signed off (Miguel, 2026-12-11, at `1a3f9d3`). Shared-contract owner: Proposed |

Until the first two clear, the committed source binds native recovery mode V1, so
full-channel ALRC installation stays blocked and the receiver reports
`RECOVERY_LEGACY_MODE_V1`. Full engine trading is never promoted by this component: the
runner reports `"engine_trading_ready": false` on every path, including a clean run.
