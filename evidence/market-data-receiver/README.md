# Market-Data Receiver evidence index

What is implemented, what has actually been verified, what is unverified, and what is
still waiting on an external owner. A capability appears as supported here only where
implementation and evidence both exist.

This index is a status record, not an acceptance record. **No cross-workstream approval
has occurred.** The release gates are listed at the end and in `market_data/README.md`.

## Definition-gap fix (engine demo task T9, branch `engine/receiver-definition-gap`)

Base `32078de` (engine/integration). Found by running `atlas-engine` against the real
simulator. The simulator admitted a t=0 scenario `PLACE` (SELL 5 @ 70 on `LAB:CL:M03`)
and published its incremental before the receiver had verified M03's definition. The
receiver discarded the event with `DEFINITION_MISSING` and requested no recovery. A later
commit then republished M03 VALID/LIVE with an empty book (explicit_version 3, no
recovered baseline), which is fail-open.

| Commit | Change | Regression tests (`md-native-state`) |
| --- | --- | --- |
| `9009290` | Every discarded material event (`DEFINITION_MISSING`, `REPORT_ZERO`, `PRICE_*`, `QUANTITY_DOMAIN`, `TRADE_*`, `BOOK_ROW_UNSUPPORTED`, `STATUS_*`, `SECURITY_TRADING_EVENT`, `EVENT_INDICATOR`, `EVENT_BOUNDS`, staged-book failures) goes through `discard_material`. It invalidates the identifiable scope INVALID/GAP_DETECTED, records an `UnrecoveredGap`, and requests whole-owner recovery with the discarded packet as floor. Gates fail while a gap is held; only a covering installation clears it. The runner summary reports `books[].unrecovered_gaps`. | Pre-fix run of the same test source against the unchanged receiver: the three gap tests fail (no recovery request at the drop); the late-definition negative passes. |
| `311ac10` | Spec §5 startup buffering. A FROM_PACKET_ONE owner holds incrementals in the bounded successor store until all definitions are verified, then applies them from packet 1. Overflow leads to a channel-wide `DEFINITION_STARTUP_BOUND` gap and recovery. | `late_definition_rows_are_held_and_build_the_t0_book`, `startup_buffer_bound_holds_gap_until_covering_recovery`, `late_definition_without_discarded_rows_is_not_a_gap`, `scoped_discard_holds_gap_and_spares_unrelated_book`, `discarded_material_rows_and_statuses_request_recovery` |
| `39d43eb` | Engine-demo blocker B1, report sequence (verification worker, first-trade run; unrelated to spec §8.4 B1). `BookStore::stage` checked report continuity over book rows only, but the publisher numbers a fill's trade first (decoded packet 4: TradeSummary RptSeq 2, then book RptSeq 3, after baseline 1). Every public trade event was refused with REPORT_CONTINUITY. `StagedEvent::trade_reports` now joins the contiguity set (§6.4). Each instrument cut must equal baseline + n, every instrument that consumed numbers must advance, and an installation carrying trade rows is refused. This also closes a trade-only fail-open: a trade-only event's numbers were never checked. | `trade_then_book_reports_share_one_sequence`, `combined_report_sequence_gaps_are_refused`, `recovery_replays_trade_rows_in_the_combined_sequence` |

Spec interpretation (recorded in `docs/specs/02-market-data-receiver.md` §6.4):
definitions are **not** required to precede book data on the channel. They travel on an
unordered separate stream, and §5 requires the receiver to buffer at startup. The
simulator's ordering is therefore not a simulator defect. Only ALRC can cover a discard
gap, because SBE loops cannot anchor past it (§8.2). If the configured mode cannot
install (V1/B1, or V2 without an admitted manifest), the owner stays INVALID, reports the
gap, and follows §8.5 to FAILED.

Verification (pinned `atlasroute-task1a`, linux/amd64 under emulation, `--network=none`):

| Revision | Check | Result |
| --- | --- | --- |
| `9009290` | Pre-fix: the same test source against the unchanged receiver | The 3 gap tests fail; the late-definition negative passes |
| `9009290` | `linux-debug` `ctest_emulated -R '^md-\|market'` | 31/31 passed (md-native-live passed on the first run) |
| `311ac10` | `linux-debug` `ctest_emulated -R '^md-\|market'` | 30/31. `marketlab-faults` aborted: `boost::system::system_error`, `read: End of file`, an asio transport EOF under heavy host load. The simulator suite does not link the receiver. It passed on the tip twice (below) and once more run in isolation |
| `311ac10` | `linux-release` `ctest_emulated -R '^md-\|market'` | 31/31 passed |
| `311ac10` | `linux-asan-ubsan` | Not run: build stopped at 222/288 so the matrix could rerun on the final tip |
| `39d43eb` (tip) | `linux-debug` full build + full `ctest_emulated` (all suites) | **76/76 passed** (`marketlab-faults` 11.1 s, md-native-live 57.0 s) |
| `39d43eb` | `linux-release` `ctest_emulated -R '^md-\|market'` | **31/31 passed** |
| `39d43eb` | `linux-asan-ubsan` `ctest_emulated -R '^md-'` | **11/11 passed** (md-native-live 306 s) |
| `39d43eb` | `marketlab-faults` alone, `linux-debug` | 1/1 passed |
| `39d43eb` | `tools/format_check.py` (clang-format 18.1.8) | Clean |
| `39d43eb` | `md-native-state` | 25/25 test cases |

Rewritten tracked `evidence/catalog-contract-v2/native-*` files were restored with
`git checkout --` after each run.

Not performed here: an `atlas-engine` run against the simulator (engine paths belong to
the lead), `linux-tsan`, contracts and fuzz checks.

## Revision 3 (current working tree)

Revision 3 addresses the eleven findings of the second receiver review against
`docs/specs/02-market-data-receiver.md`. Its logs are in [`revision-3/`](revision-3/).
The revision 1 and revision 2 records below are preserved unchanged. **Verification
for this revision was stopped on request before it finished**; the table states exactly
what ran.

### Findings and regression tests

The "pre-fix" column comes from running the same test source against a copy of the tree
with the fixes reverted (`revision-3/prefix-*.log`). For the io tests, the pre-fix header
received only two declarations (a settings field and a reason constant) so the tests
compile. The pre-fix reactor ignores both.

| # | Finding | Disposition | Fix | Regression test(s) | Pre-fix |
| --- | --- | --- | --- | --- | --- |
| 1 | Recovery transport blocks the reactor | Confirmed | `io.cpp`: async connect/write/read on the reactor context; one fixed transport deadline per attempt (the attempt deadline), reported as `TRANSPORT_DEADLINE`; incarnation-checked handlers | `md-native-io`: `pending_connect_neither_blocks_udp_nor_outlives_its_deadline`, `silent_peer_expires_at_deadline_and_retry_succeeds`, `late_reply_within_deadline_is_read` | All three fail (UDP blocked behind the connect; no deadline; late reply never read) |
| 2 | Shutdown races | Confirmed by code reading | `request_stop` posts shutdown to the reactor and waits, bounded, for its acknowledgement; inline only with no reactor thread; `stopping()` includes reactor-latched stops | `md-native-io`: three `shutdown_during_*` cases | Connect case hangs (120 s timeout); reception and partial-frame cases pass pre-fix. The data race itself needs TSan, which is unverified |
| 3 | Successor-buffer overflow | Confirmed | `receiver.cpp`: oversized packet dropped by itself, evict until both budgets admit, dropped-position evidence | `md-native-review`: `oversized_first_successor_*`, `variable_successor_sizes_*`, `successor_count_budget_*` | Oversized case hangs (90 s timeout); variable-size case fails; count case passes pre-fix (coverage only) |
| 4 | Auxiliary snapshots hide a lost incremental tail | Confirmed | `auxiliary_cut_evidence`: withdraw, A/B repair window, expiry into recovery | `snapshot_loop_beyond_cursor_*`, `snapshot_tail_evidence_repaired_*` | Both fail |
| 5 | Recovery publication bypasses expired freshness | Confirmed | `finish_recovery(..., available, quarantined)`: baseline installed, availability gated in the same generation | `recovery_respects_expired_auxiliary_freshness`, `recovery_with_one_expired_auxiliary_stream` | Both fail |
| 6 | Conflicting definition leaves instrument available | Confirmed | `DEFINITION_CONFLICT` from verification; `quarantine_definition` invalidates, and a later valid loop does not lift it | `conflicting_definition_quarantines_published_instrument` | Fails |
| 7 | Retention exhaustion prevents withdrawal | Confirmed | `BookStore::fence` (bounded availability fence), `PUBLICATION_REFUSED` fault and recovery request | `retention_exhaustion_still_withdraws_availability` | Fails |
| 8 | Stream-scoped loss invalidates unrelated owners | Confirmed | Scope and epoch checked before the loss generation | `stream_scoped_ingress_loss_affects_only_its_owner` (two owners) | Fails |
| 9 | Ordinary cuts treated as snapshot coverage | Confirmed | Separate `snapshot_covered_through` set only by installation | `ordinary_cut_is_not_snapshot_coverage` | Fails |
| 10 | Journal failures can report success | Confirmed | `JournalSink`/`JournalOutput`/`seal_journal`: write, flush and close checked; achieved verdict reported and decides the exit status; mid-run failure follows the stop latch | `md-native-review`: `journal_finalization_failures_are_reported` (fault-injected output); `md-native-live`: journal on `/dev/full` | The pre-fix binary with a journal on `/dev/full` exits 0 with `seal_success:true` and `COMPLETE` traces. The unit test needs the new interface, so it cannot compile pre-fix |
| 11 | Fixed fixture binary/build identities | Confirmed | Runner measures SHA-256 of `/proc/self/exe` and a compiled-in build descriptor; `--identity`; admission and replay reject a mismatch. The committed fixture is unchanged and admitted only by the library tests | `md-native-live`: fixture binding refused, measured binding admitted, binary altered by one byte refused | Pre-fix binary altered by one byte admits the fixture binding |

### Verification performed for revision 3

Linux x86-64 under emulation on an arm64 host, pinned `atlasroute-task1a` image,
committed presets, `--network=none`.

| Check | Result |
| --- | --- |
| `tools/format_check.py` | Clean |
| `linux-debug` build and `ctest --repeat after-timeout:2` | 43 of 43 passed on the first pass, no timeouts, no retries (`revision-3/ctest-linux-debug.log`) |
| `linux-release` build and `ctest` (same option) | 43 of 43 passed on the first pass, no retries (`revision-3/ctest-linux-release.log`) |
| `linux-asan-ubsan` build and `ctest` (same option) | **Incomplete.** Stopped on request after 41 of 43 had passed, including `md-native-review`, `md-native-io` and `md-native-runtime`. `md-native-live` and `md-native-reference` did not run under the sanitizers (`revision-3/ctest-linux-asan-ubsan.log`) |
| Earlier targeted runs during development | `md-native-review` 12 of 12 and `md-native-io` 6 of 6 (debug); `md-native-live` passed once with the identity, `/dev/full` and rejection stages |
| `tools/check_contracts` | **Not run** for revision 3 |
| `tools/fuzz_smoke.py` | **Not run** for revision 3 |
| `linux-tsan` | **Not run** for revision 3; unverified (revision 2: TSan binaries exit 66 under emulation) |
| `md-native-live` repeats | **Not run** for revision 3 (one pass inside each ctest run above) |

Test count is 43: revision 2's 41 plus `md-native-review` and `md-native-io`. The
emulator exit-hang recorded under revision 2 did not occur in these runs, so it is still
open and not proven.

### Release-gate and contract notes for revision 3

- No released v1/v2 contract or golden baseline changed. The journal `reason` field is
  a free `Code`, so `TRANSPORT_DEADLINE` needs no schema change. The committed receiver
  fixture and its fixture identities are unchanged; `md-native-live` uses a private
  rebound copy.
- New runner output field: `journal_failed`. New subcommand: `--identity`.
- The release gates below are unchanged and still not satisfied.

## Revision 2 (preserved)

Revision 2 resolves eight review findings against `docs/specs/02-market-data-receiver.md`.
Its logs are in [`revision-2/`](revision-2/); the revision 1 logs in this directory are
unchanged.

### Capability changes

| Row | Capability | State | Evidence |
| --- | --- | --- | --- |
| MR-09 | Full-scope recovery replacement: all four sides of every owner instrument, known-empty tails, no InstrumentSeq(0) | VERIFIED | `md-native-runtime` (`alrc_full_scope_replacement_restores_valid_live`, `sbe_full_scope_replacement`), `md-native-state` (tail expectations corrected to the spec rank rule) |
| MR-13 | Installation as one §8.1 transaction: frozen loss generation, fixed W, interior-cut suffix, buffered successors replayed without resend, rollback on failure | VERIFIED | `md-native-recovery` (`alrc_install_and_continued_live`, `interior_cut_installation`), `md-native-runtime` (`rejected_recovery_leaves_state_unchanged`, `sbe_candidate_behind_unknown_loss_is_refused`) |
| MR-04 | Buffered and processed copies compared byte for byte; equal copies allocate nothing, different complete copies are an integrity fault | VERIFIED | `md-native-runtime` (`buffered_copies_compared_without_allocation`, `buffered_copy_with_different_bytes_conflicts`, `malformed_trailing_message_and_conflicting_copy`) |
| MR-27 | Malformed, truncated and unsupported material withdraws availability, keeps evidence, repairs by the other path or expires into recovery | VERIFIED | `md-native-runtime` (five cases) |
| MR-28 | Successful recovery publishes LIVE/VALID atomically; trading permission stays separate | VERIFIED | `md-native-runtime` (`recovery_restores_validity_but_not_trading_permission`) |
| MR-21 | Live timers in the owner runtime: arm/cancel, generations, TimerFired journaled before apply, 2 s attempt deadline, 100/200 ms backoff, exhaustion, stale and cancelled timers, shutdown | VERIFIED | `md-native-runtime` (`attempt_timeout_backoff_and_exhaustion`, `transport_failure_and_stale_outcome`, `event_timeout_through_runtime_timer`, `cancelled_timer_is_stale`, `freshness_expiry_and_shutdown`, and the two unrepaired-expiry cases), `md-native-live` (silent feed: freshness deadlines fired by the real runner and replayed) |
| MR-22 | Auxiliary gap rebase continues processing; an auxiliary hole does not withdraw book availability | VERIFIED | `md-native-runtime` (`auxiliary_gap_rebase_continues_processing`) |
| MR-26 | Journal of every input including ALRC frames and recovery transport outcomes; replay regenerates the exact logical record sequence with no network | VERIFIED | `md-native-runtime` (`recovery_journal_replays_exactly`, a V2 recovery journal fixture), `md-native-live` (`compared_records` equals every record before the seal) |
| MR-17 | Honest completeness: packets UNKNOWN when unestablished and INCOMPLETE on known loss, never COMPLETE from an application socket; traces COMPLETE only with a whole journal | VERIFIED | `md-native-runtime` (`seal_completeness_is_honest`), `md-native-live` (clean run UNKNOWN; no-journal run INCOMPLETE) |
| MR-15 | Real sockets, two production processes | VERIFIED | `md-native-live`; the seal now reports UNKNOWN packet completeness, not COMPLETE |
| MR-29 | Live ALRC recovery end to end | BLOCKED | The committed publisher binds `LAB_ALRC_NATIVE_CUT_V1`; release gates 1 and 2 below. The receiver side is covered by `md-native-runtime`. |
| P0 | Engine trading readiness | BLOCKED | Unchanged: never promoted. |

### Verification performed for revision 2

Linux x86-64 under emulation on an arm64 host, pinned `atlasroute-task1a` image,
committed presets, `--network=none`.

| Check | Result |
| --- | --- |
| `linux-debug` build, `-Werror` | Clean |
| `ctest --preset linux-debug --repeat after-timeout:2` | 41 of 41 passed. Two pre-existing non-receiver tests, `consumer-engine` and `python-reference`, each timed out once after finishing and passed on retry (see the exit-hang note below). Log: `revision-2/ctest-linux-debug.log` |
| `linux-release` build and `ctest` (same retry option) | 41 of 41 passed, no retry used |
| `linux-asan-ubsan` build and `ctest` (same retry option) | 41 of 41 passed, no retry used, including `md-native-runtime` and `md-native-live` under the sanitizers |
| `md-native-runtime` | 20 test cases, all passing in all three presets |
| `md-native-live`, repeated | 10 of 10 consecutive passes on the final tree (`revision-2/live-repeats.log`). Earlier batches on intermediate trees: 14 of 15 and 9 of 10, each failure a hang after the test had printed PASS |
| `tools/check_contracts --build build/linux-debug` | PASS (Task 1A and 1B contract-only checks; its own PENDING line names native qualification, TSan and external review) |
| `tools/format_check.py` | Clean |
| `tools/fuzz_smoke.py` (CI path) | PASS for all five targets |
| `linux-tsan` | Builds; every TSan binary exits 66 before running. **Unverified.** |

The `--repeat after-timeout:2` option retries only a test that timed out; a test that fails
is not retried. Every retry is listed above, and the first-pass logs without it (one
timeout each) are kept as `revision-2/first-pass-ctest-*.log`.

### Test counts

All four test presets register the same 41 tests: revision 1's 40 plus
`md-native-runtime`. Revision 1 recorded 39 for `linux-release`; current presets have
no build-type condition on test registration, so the difference cannot be reproduced and
is not explained here. `linux-fuzz` builds the five fuzz targets, which
`tools/fuzz_smoke.py` runs; it is not a ctest suite.

### Open: process-exit hangs under emulation

In full parallel suites roughly one process in ten to fifteen finishes its work and then
does not exit, so ctest times it out. It has hit `md-native-decode`, `md-native-state`,
`md-native-runtime`, `md-native-live` and the simulator's `marketlab-exchange`, which
links no receiver code and starts no child process. Each hung process had already
printed its success line (`*** No errors detected`, `all passed`, or the live test's
PASS). Example: [`revision-2/live-exit-hang-run13.log`](revision-2/live-exit-hang-run13.log).
200 standalone runs of `foundation-tests` and `md-native-decode` under four-way load did
not hang. The assessment is an emulator exit hang, **not proven**: it needs a native
x86-64 run to confirm or refute. The first-pass logs, each with one such timeout, are
kept in `revision-2/first-pass-ctest-*.log`.

### Not performed for revision 2

- `linux-tsan`: builds, but every TSan binary exits 66 before any test runs, as in
  revision 1. **Unverified.** See `revision-2/tsan-summary.log`.
- Fuzzing beyond the CI smoke run; the 300 s logs above belong to revision 1.
- Any native Linux x86-64 run, and any acceptance run.

## Revision 1 record (preserved)

Everything from here to "Revision 2" is the previous revision's record, kept word for
word. Where revision 2 below says a row changed, revision 2 is current.

### Capability matrix

States: `IMPLEMENTED` — code exists and its own tests pass. `VERIFIED` — proved by a
named independent test or artifact. `UNVERIFIED` — implemented but not yet proved at the
stated level. `BLOCKED` — cannot be proved until an external gate clears.

| Row | Capability | State | Evidence |
| --- | --- | --- | --- |
| MR-01 | Native SBE decode of the six pinned templates | VERIFIED | `md-native-decode`, `md-native-reference`, `scenarios/market-data-receiver/vectors/` |
| MR-02 | Exact native price and quantity conversion | VERIFIED | `md-native-decode` (overflow and non-representable vectors), `md-native-reference` (Fraction oracle) |
| MR-03 | Definition verification against the immutable catalog | VERIFIED | `md-native-recovery`, `md-native-live` (≥41 definitions verified over real sockets) |
| MR-04 | A/B arbitration over the whole payload, bounded reorder and duplicate caches | VERIFIED | `md-native-state` |
| MR-05 | Delivery cursors separate from state coverage | VERIFIED | `md-native-state`, `scenarios/market-data-receiver/vectors/cursor-transitions.json` |
| MR-06 | Ingress-loss latch visibility and fencing | VERIFIED | `md-native-state`, `md-native-live` (latch, invalidation and recovery request on a real drop) |
| MR-07 | Event assembly on MatchEventIndicator bit 7 only | VERIFIED | `md-native-state` |
| MR-08 | Report continuity, zero as NEVER_UPDATED | VERIFIED | `md-native-state`, `md-native-contracts`, `scenarios/market-data-receiver/vectors/report-continuity.json` |
| MR-09 | MBP rank reduction, tail-known-empty, crossed state | VERIFIED | `md-native-state` |
| MR-10 | Immutable generations, bounded retention and leases | VERIFIED | `md-native-state`, `md-receiver-config` (budget) |
| MR-11 | Definition and snapshot recovery loops | VERIFIED | `md-native-recovery` |
| MR-12 | B1 recovery-contract correction (`atlas-native-market-snapshot/2`) | IMPLEMENTED | `md-native-contracts` reproduces the committed sample's 37 zero cuts and proves legacy rejection. **Acceptance is blocked**: see gates. |
| MR-13 | ALRC assembly, whole-hash verification, all-or-nothing install | VERIFIED | `md-native-recovery` |
| MR-14 | Status normalization and retention | VERIFIED | `md-native-state` |
| MR-15 | Real sockets, two production processes | VERIFIED | `md-native-live`: 12 bound endpoints, real A/B datagrams, clean seal, 0 dropped observations across repeated runs |
| MR-16 | Version-dispatching journal and exporter, version one preserved | VERIFIED | `md-native-trace`, `md-native-live` (exported sidecar), `atlas-trace-export` reports its format |
| MR-17 | Completeness honesty: trace loss cannot end COMPLETE | VERIFIED | `md-native-trace` (truncated tail, incomplete group), `md-native-live` (seal mirrors the drop) |
| MR-18 | Bounded queues, owned pools, no core blocking | VERIFIED | `md-native-live` (high-water marks inside the admitted envelope, zero outstanding handles at seal) |
| MR-19 | Engine receiver state independent of simulator state | VERIFIED | Separate processes in `md-native-live`; no receiver target links a simulator target |
| MR-20 | Companion binding, admission, budget and readiness | VERIFIED | `md-receiver-config` (deterministic effective hash, ~25 negative mutations, capability honesty) |
| MR-21 | Recovery deadlines and retry backoff | VERIFIED | `md-native-recovery` |
| MR-22 | Auxiliary freshness and rebase | VERIFIED | `md-native-state`, `md-native-recovery` |
| MR-23 | Recovery failure matrix | VERIFIED | `md-native-recovery` |
| MR-24 | Fuzz hardening of the untrusted boundaries | VERIFIED | `fuzz-native`, `fuzz-recovery-aggregate`: 300 s fixed-seed (173) runs, 3,782 and 2,247 executions, no crash, leak, timeout or OOM; both also pass `tools/fuzz_smoke.py` end to end |
| MR-25 | Serialized contracts and configuration | IMPLEMENTED | `md-native-contracts`, `md-receiver-config`. Registry reservations are proposals. |
| MR-26 | Journal envelope and exact replay | VERIFIED | `md-native-trace`, `md-native-live` (every recorded selection and commit compared, sockets disabled, zero network sends) |
| P0 | Engine trading readiness | BLOCKED | Never promoted. The runner always reports `"engine_trading_ready": false`. |

### Verification actually performed

All checks below were run on Linux x86-64 under emulation on an arm64 host, through the
pinned `atlasroute-task1a` image and the committed presets.

| Check | Result |
| --- | --- |
| `linux-debug` build, `-Werror` | Clean |
| `ctest --preset linux-debug` | 40 of 40 passed on the final tree. An earlier run timed out `marketlab-catalog_v2`, a pre-existing simulator test, under parallel emulation load; declaring the live test as two processors stopped the oversubscription. |
| `linux-release` build and `ctest` | 39 of 39 passed |
| `linux-asan-ubsan` build and `ctest` | 40 of 40 passed, including the live socket test and the journal and replay path under the sanitizers |
| `tools/check_contracts --subset all` | PASS |
| `tools/check_contracts --corpus catalog-contract-v2` | PASS |
| `tools/format_check.py` | Clean |
| `md-native-live`, repeated runs | 20 consecutive passes including journal export, replay comparison and the independent consumer; also verified under `--network=none` |
| `tools/fuzz_smoke.py --seconds 60` | PASS for all five targets (`decimal`, `config`, `wire`, `native`, `recovery-aggregate`), which is the path CI runs |
| `fuzz-native` | 300 s at seed 173, 3,782 executions, no crash, leak, timeout or OOM artifact. Log: `fuzz-native-300s.log` |
| `fuzz-recovery-aggregate` | 300 s at seed 173, 2,247 executions, no crash, leak, timeout or OOM artifact. Log: `fuzz-recovery-aggregate-300s.log` |

#### Not yet performed

These are real gaps in this status record, not implied passes.

- `linux-tsan` **could not be run in this environment**, so nothing is claimed about it.
  The preset builds cleanly, but every TSan binary exits 66 before any test runs.
  With `TSAN_OPTIONS=verbosity=1` the runtime reports `memory layout is incompatible,
  even though ASLR is disabled` after re-executing with a fixed address space, and
  `setarch x86_64 -R` does not change that: ThreadSanitizer cannot establish its
  shadow-memory mapping under x86-64 emulation on an arm64 host, with or without
  `--security-opt seccomp=unconfined`. This is not
  a race finding: it affects all 15 TSan tests identically, including pre-existing
  simulator tests untouched by this work, and the same binaries pass under
  `linux-asan-ubsan`. The reactor and core hand off through `atlas::queues` SPSC lanes
  and `OwnedPool`, whose ownership methods use `try_lock`, and this work changed that
  handoff, so `ctest --preset linux-tsan` on a native x86-64 host is a required check
  before relying on the concurrency. CI runs it on such a host.
- Any acceptance run that would move the capability evidence out of `IMPLEMENTED`.
- Fuzzing beyond five minutes per target. Execution counts are low because every input
  runs under ASan and UBSan through x86-64 emulation; a native host will cover far more
  inputs in the same time.
- Verification on a native Linux x86-64 host rather than under emulation.

## Release gates

Required, and **not** satisfied. No approval is claimed anywhere in this repository.

1. **Shared-contract owner** — reserve `atlas-contracts/3.0.0`, the
   `atlas-native-market-snapshot/2` aggregate identity and the
   `NATIVE_RECOVERY_SCHEMA` artifact role; review the v3 shared and foundation schemas.
2. **Simulator owner** — review the publisher's V2 recovery mode and accept the
   `recovery_mode` and `recovery_schema_sha256` binding fields.
3. **API and data owners** — review the additive ATJR version-two registrations (file
   kind 3, record tags 11–13, payload identities 7–9) and the `receiver_events` sidecar.
4. **Acceptance evidence** — a recorded acceptance run is required before the committed
   capability evidence leaves the `IMPLEMENTED` state.

Until gate 1 and gate 2 clear, the committed source binds native recovery mode V1,
full-channel ALRC installation stays blocked, and the receiver reports
`RECOVERY_LEGACY_MODE_V1` rather than readiness.

## Known limitations

- **Superseded in revision 2:** fragmentation is now reachable. An `ALRC_FRAME` record
  carries up to 65,536 retained frame bytes as hex, which can exceed the direct form, so
  a large frame is written as 60,000-byte fragments of one logical record. A live run
  with a real ingress drop journaled 117 physical records for 107 logical ones, and
  replay reassembled and compared all of them; the runner now reports
  `journal_logical_records` and the live test checks against it. Revision 1's note
  follows unchanged.
- **Fragmentation is unreachable through a valid payload.** All three receiver payload
  schemas are closed and bounded well below the 65,496-byte direct-form ceiling; the
  largest, a commit with its maximum 128 view rows, is about 14 KB. The group encoding
  is part of the format and is tested on the encoder and the reader directly, but no
  schema-valid document reaches the threshold today. If a future payload grows past it,
  the path is already implemented and tested.
- **No kernel receive stamp and no original datagram length.** The application socket
  path cannot observe either, so each is recorded with its explicit unavailability
  reason rather than a zero.
