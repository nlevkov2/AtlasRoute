# Task 1B implementation and handoff

Task 1B is implemented on the existing `task1a` branch. No changes are staged or committed. The scope remains **CONTRACT_ONLY**. The authoritative master and Task 1B technical decisions are unchanged; the user's explicit implementation authorization supersedes the pre-authorization status text.

The [protocol/developer guide](task1b-protocol.md) describes targets, fields, ownership, codecs, configuration bindings, commands and future runtime responsibilities. `evidence/task1b-release.json` records exact source/artifact hashes, rolling subsets, commands/results and unresolved gate evidence.

| Step | Delivered |
|---|---|
| 1B.1 | Explicit operational enums/IDs; owned envelopes; generation/owner handles; clock, causal and exact cut references; field registries |
| 1B.2 | Complete-event/observation/view/recovery and candidate/resource/coverage contracts; bounded event validators; LAB MD/recovery codecs; native manifest schema/provenance acquisition boundary |
| 1B.3 | Orthogonal parent/grant/job/child/wave/certainty records; command/report/economic/correction, planner/risk/reservation and transport/fence contracts; all gateway codecs; SPSC/pool adapter and ownership checks |
| 1B.4 | All master HTTP endpoints in OpenAPI 3.1.1; reusable closed schemas and examples; exact normalization, ETag/cursor and API-to-core projection probes |
| 1B.5 | Stage/edge/clock/measurement/health/archive/result and byte-association contracts; CRC32C ATJR codec; verified-prefix exporter; all six JSONL fixture datasets |
| 1B.6 | Three separately compiled consumers exchanging released command/report artifacts; immutable shared bundle importing unchanged 1A files; compatibility baselines and subset source/hash inventories |

`scenarios/shared/configuration-v1b.json` records 1B's 1,024 API safety keys and 16,384 trace descriptors under a separate exact-byte identity. This does not edit the released 1A fixture or redefine financial units/static policies. `limits.json` records separate successor packet/byte bounds, pool budgets, chunk/aggregate horizons, identity retention and collector heartbeat/staleness. Native support remains DECLARED and cannot enable a native trading channel.

## Verification record

Final actual results follow. The environment remains pinned Linux x86-64 under Docker/Rosetta on macOS ARM64, with networking disabled. Native Linux CI is authoritative.

| Check | Actual result |
|---|---|
| Debug configure/build + CTest | PASS, 10/10 entries; 202.58 seconds |
| Release configure/build + CTest | PASS, 10/10 entries; 21.23 seconds |
| ASan/UBSan configure/build + CTest | PASS, 10/10 entries; 121.15 seconds; no sanitizer finding |
| Imported 1A regression | PASS in all three suites: six foundation C++ cases, original consumers, 20 inherited Python methods, 14 immutable artifacts and 48 negative contract checks |
| 1B focused checks | PASS: 14 C++ cases (including 1,000,000 two-thread transfers), seven independent Python methods, three compiled boundary consumers exchanging artifacts |
| Header isolation / strict build diagnostics | PASS: all 21 public headers; Clang warning-as-error builds |
| Independent byte fixtures | PASS: 20 gateway, five MD, four recovery, ten journal tags, one economic group and one journal header; exact re-encoding, split/concatenation and representative invalid-input checks |
| Fuzz, fixed seed 173 | PASS: decimal 2,917,699 runs; configuration 248,629; wire 2,019; each ran 61 seconds with no finding |
| Separate TSan | Build PASS; runtime UNVERIFIED, exit 66 before test startup because Rosetta cannot initialize shadow memory |
| Shared bindings and exporters | PASS: 27 exact-hashed shared artifacts; unchanged 1A root; six JSONL datasets; journal fixture verified through byte 4,193, ten logical records |
| Large logical journal input | PASS: oversized ordinary record rejected; bounded hash-checked fragments produce no partial logical row and export only after completion |
| Formatting and Git whitespace | PASS: pinned Clang 18 formatter; `git diff --check`; no staged changes |

Raw configure/build/CTest/fuzz/export logs and detailed CTest output are under `evidence/task1b-*`. Source/binary hashes and all four dependency-complete rolling review candidates are recorded in `evidence/task1b-release.json`. These results use the existing Rosetta CTest wakeup wrapper without altering test assertions or child exit statuses; native Linux CI remains unverified.

## Gate and next responsibilities

**G1B is not declared externally accepted.** The inherited G1A handoff still requires authoritative native Linux CI/TSan and affected-consumer acknowledgement. No local test can manufacture those approvals. The initial vectors are separately authored and checked in both languages; independent workstream review remains pending. Each rolling subset lists this status and its exact dependencies/hashes in the release inventory.

Task 1C retains the comprehensive adversarial/randomized/max-bound/fragmentation matrix, full sanitizer/fuzz qualification and final combined A01–A14 acceptance. Focused passing checks here do not claim matching, live HTTP/SSE, recovery/OMS/risk reducers, socket dispatch, crash restart, native SBE conformance, packet capture or GCP qualification. The native exact-layout audit and real API→engine→energy/equity sockets→capture path remain subsequent separately authorized integration work.

No requirement was waived or test weakened. Any local environment limitation is reported as unverified rather than passing. No financial-unit, identity or static policy compatibility change is intended.
