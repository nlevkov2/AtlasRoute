# Task 1B contract boundaries and developer commands

The authority is `docs/specs/01b-shared-contracts.md` and the unchanged master SHA-256 `fcdbfe8b9b87aebc34851f90360bf1e6da6243cc2e881cb6d182679639db9ddd`. The user's Task 1B implementation authorization supersedes the specification's pre-authorization status paragraph. Package `atlas-contracts/1.0.0`, LAB wire `1`, catalog epoch, configuration identity and native schema revision remain independent.

## Libraries and ownership

`atlas::types`, the immutable `atlas::contracts` catalog library and `atlas::config` still build without the wire, queue or operational libraries. The configuration library embeds closed shared schemas as trusted data; this does not create a dependency on a runtime implementation.

| Target | Public surface | Responsibility |
|---|---|---|
| `atlas::operational` | `atlas/contracts/` | Owned operational records; event/candidate/lifecycle/group/clock/range/DAG/dispatch validators; pure API normalization |
| `atlas::wire` | `atlas/wire/codec.hpp`, `records.hpp` | Bounded explicit little-endian gateway, LAB MD, recovery, economic group and ATJR codecs; aggregate validation |
| `atlas::queues` | `atlas/queues/` | Boost SPSC descriptor adapter, debug owner checks, monotone stop latch and explicit generation/owner buffer pool |
| `atlas::trace` | `atlas/wire/export.hpp` | Verified journal-prefix scanning and exact JSONL projection, including incomplete-tail offsets |

The `wire` carriers describe serialized bytes. Their raw 16-byte identity arrays and integer quantity fields must be projected into the imported Task 1A strong identity/unit types at the application boundary. `validate_order` additionally checks an immutable instrument's endpoint, definition/catalog epoch, native quantity range/quantum, TIF and order-entry tick. Byte decoding alone cannot establish session readiness or authorize an order.

All large boundary records own their values. Queue slots are trivial descriptors of at most 256 bytes; pooled payloads carry pool/slot/generation/owner/length. `OwnedPool` copies bytes on acquisition/read, transfers ownership explicitly and refuses stale release/read attempts. Contention returns backpressure. Handles are local to their run/boot envelope; an old run envelope must be refused before using a pool. A pool is not a mutable-book reclamation facility.

`contracts/ownership-v1.json` freezes per-producer lane capacities and overload effects. A separate latched stop request remains observable when both ordinary and safety lanes are full. `may_start_child_frame` validates a current dispatch token; `TransportOutcome` preserves exact successful ranges and possibly-sent uncertainty. Actually writing frames and committing stop after `FenceAck` are future reactor responsibilities.

## Registries and byte rules

`protocol/lab-v1.json` is the ordered machine-readable field/tag/primitive/semantic registry. `contracts/domain-v1.json` expands JSON field definitions; `operational-enums-v1.json` explicitly records operational codes. Task 1A enum ordinals are never assumed to be wire values. Separate terminal and correction reason registries prevent confusing a gateway rejection with an execution correction.

The codecs use no packed structs or host alignment. Integers are little endian, IDs are Task 1A canonical bytes, Rat is reduced signed i64/positive i64 in whole units, text is strict UTF-8 without NUL, and absent fields use actual presence tags. Counts and byte lengths are checked against field and frame limits before allocation. Bodies must consume all their bytes. Decoders consume exactly one verified frame and leave concatenated input untouched beyond it. A prefix returns `NEED_MORE`; a malformed input returns an explicit error and no partially decoded object.

Gateway headers are 44 bytes, LAB datagram headers 50 bytes and recovery headers 56 bytes. Handshake sequence zero is confined to Connect/SessionReady/handshake rejection. Broker endpoint 5 uses its own domain. Runtime directional sequence/deduplication tracking remains future work.

`ChunkAssembly` checks IDs, count, hash, metadata, duplicate contents and aggregate bytes. Pass canonical cut/epoch/version metadata when assembling fragments. `complete()` returns only a full hash-verified aggregate. Then call `decode_group`, `validate_market_snapshot` or `validate_account_snapshot`; compare execution group IDs/version to the fragment envelope. SnapshotComplete is never a replacement for absent chunks. These are pure staging checks, not an OMS or snapshot installation reducer.

`CompleteMarketEvent` validation requires an authoritative final boundary and matching final instrument cuts. Rank updates use one-based ranks at this boundary. Within-side fixture ordering can be checked without fabricating an underlying book; validating an incremental against an actual pre-event book remains the future reducer's job. Crossed opposite sides are not silently repaired. Equal canonical A/B keys with differing logical payloads are integrity failures. Both physical observation identities survive selection.

Native layouts remain **DECLARED**, with no enabled native trading channel. `native-layout-v1.schema.json` freezes required semantics, framing/field/operation descriptor inventory, provenance and unsupported-template policy. No unverified CME offset/template number is supplied. Optional acquisition requires a concrete HTTPS file URL and caller-supplied expected SHA-256:

```sh
python3.12 tools/shared/acquire_native_layout.py --url CONCRETE_SOURCE_FILE --expected-sha256 EXPECTED_HASH --output SOURCE_FILE
```

This produces `ACQUIRED_UNAUDITED` provenance, never native conformance. No external acquisition was needed or claimed for the LAB fixtures.

## API and immutable configuration

`contracts/openapi.json` is OpenAPI 3.1.1. All master endpoints have closed reusable request/response schemas and concrete examples, including definition/RFQ controls, PATCH, orders pagination, coherent snapshots, SSE and health. `api-behavior-v1.json` freezes idempotency scope/order, status codes, reserved keys, amendment/cancel and cursor semantics. There is no HTTP listener, bearer validator or idempotency store in this task.

`project_parent_request` resolves catalog identities and exact units, maps socket UTC or virtual schedule time once, and returns an owned SubmitParent proposal and normalized semantic digest. JSON formatting and redundant decimal zeros do not change that digest; the original semantic If-Match does. Authentication tokens have no core representation. The separately serialized owned `ParentSpec` retains mapped core deadlines and mapping IDs; its representation is distinct from the semantic request digest used for retry identity. Configuration ETags take only normalized configuration, not fills. Cursor checking separates run/epoch/API sequence from exchange sequences and returns `RESNAPSHOT_REQUIRED` for expired, cross-run or future cursors.

The illustrative master request is represented with the actual frozen LAB catalog aliases, numeric calendar reference and the fixture's virtual timestamps. Its 127-unit target and 27-unit wave remain intact. Participation volume uses the named catalog basis and approved progress mappings under the documented `<basis-label>:VOLUME` namespace, not a price or symbol conversion. Full HTTP behavior and core admission/risk checks remain future tasks.

`scenarios/shared/bundle.json` binds every released operational artifact to exact lengths/hashes and imports `foundation/bundle.json` verbatim. The original `scenarios/foundations/` files and root are unchanged. A separate `configuration-v1b.json` uses the same 1A manifest shape and financial policies with 1B's 1,024 reserved API safety keys and 16,384 trace descriptors. Recovery/pool/chunk/identity capacities and heartbeat thresholds are explicitly bound in `limits.json`. A full run-manifest probe resolves native/wire bindings and then refuses `DECLARED` runtime capabilities; no schema-complete foundation claims trading readiness.

## Evidence and validation commands

Clock stamps retain host, boot, clock ID/epoch/domain and mapping identity. Local intervals require compatible clocks. Mapped intervals require recorded valid mappings and matching timescale/smear conventions, carry summed uncertainty and preserve negative apparent differences. Virtual intervals are separate. Unavailable actual CME MSGW-to-OME values remain null with a reason. The marketlab g0/g1/o0 identity is a fixture equation, not a latency measurement.

`JournalInput` admits canonical complete events, core commands, execution reports, physical observations, planning jobs and full planning results. Logical input bodies are bounded at 32 MiB; bodies exceeding the 64 KiB physical record limit use `JournalFragment` (tag 10), up to 1,024 pieces of 60,000 bytes, with one group ID/version, original owner sequence and whole-body SHA-256. Each producer keeps a group contiguous; incomplete groups export no partial logical row and report `NEED_MORE`. Dequeue records retain the sampled local or virtual application clock for later replay. The run-bound clock registry identifies every source clock, including the fixture virtual-time origin.

`atlas-trace-export` reuses the production journal codec and reports the last verified byte offset for corrupt/truncated tails. Structurally complete EOF is not captured qualification or a durability claim. `export_fixture_bundle.py` emits the six master JSONL dataset fixtures with exact integers/decimals, causal fan-in/out, split/coalesced/retransmitted byte associations, ambiguity and null unsupported counters. No packet capture, Parquet, database or hidden-truth feed is implemented.

Run inside the pinned network-disabled Linux environment described in the existing README:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug --timeout 900
python3.12 tools/check_contracts --build build/linux-debug --subset all
build/linux-debug/atlas-contract-probe --shared scenarios/shared/bundle.json
python3.12 tools/shared/export_fixture_bundle.py --bundle scenarios/shared/bundle.json --build build/linux-debug --output evidence/task1b-jsonl
```

The existing Rosetta-only `tools/ctest_emulated.py` wakeup wrapper may be needed locally; native CI uses ordinary CTest. Release, ASan/UBSan, separate TSan and fixed-seed fuzz presets remain required as recorded in the handoff.

The independent Python byte tables and reference packing live in `tests/shared/golden_vectors.py` and `tests/reference/test_shared_contracts.py`. They do not import the production generator. Compatibility checks compare normative artifacts against `contracts/baselines/`; changing an encoder and decoder together does not redefine v1 silently. External review of independently authored bytes and workstream acceptance are still required.

For intentional initial-contract regeneration, run `generate_protocol.py`, `generate_schemas.py`, the pinned formatter, `generate_fixtures.py`, `tests/shared/golden_vectors.py`, then `generate_fixtures.py` again. Formatting/source changes must precede fixture generation because the configuration pins the source identity. Baselines are updated only under the specification's material-change review rules, never automatically during build/test. Regeneration is a developer operation; the offline CMake build consumes checked-in files.

The material catalog v2 package adds explicit historical/economic correction projections and native delivery stream registration without changing these LAB v1 binary layouts. [The v2 guide](catalog-contract-v2-migration.md) records schema selection, recovery ownership, scenario migration and the separate publisher/engine-native readiness gates.
