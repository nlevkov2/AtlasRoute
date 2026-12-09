# Catalog/review-fix integration baseline

This document records the integration check of the catalog-simulator stack: PR #1
(`catalog-simulator-integration`, `2198142`) plus PR #2 (`marketlab/review-fixes`,
`3748628`), and the CI log-retention change made on `integration/catalog-ci`. It extends
the [CI storage investigation](task1a-ci-storage.md) and the
[catalog v2 verification record](../../evidence/catalog-contract-v2/README.md) without
rewriting either. It records identities and observed results; it is not a release or
native-runner qualification of this tree.

## Catalog evidence and the review-fix delta (PR #2)

Everything in [`evidence/catalog-contract-v2/`](../../evidence/catalog-contract-v2/README.md),
including the source index and the identity inventory, binds the PR #1 tree `2198142`.
Recomputing the index there still gives
`eb549235b0f25f9b1c6530c4bcb41f1ff55ed203a59451d7f3aecc1795326956`. The review fixes in
`e7564b2` then changed ten simulator sources and tests, which moves the index to
`2554a1dcff06d3c3aa5058588201593a55b255018fc3779d448eaa8e694e9e75`. They change no
schema, corpus, fixture or frozen artifact. The inventory and the v2 run fixtures were
not regenerated, so they describe the PR #1 tree, not the review-fix tree. The changed
files and their before/after hashes are listed in
[`evidence/catalog-ci-baseline.json`](../../evidence/catalog-ci-baseline.json). The
review fixes have no separate release qualification; native TSan remains the open gate.

That README is itself hash-pinned by `verification-manifest.json`, and
`task1a-ci-storage.md` is pinned by `evidence/task1b-release.json`, so this baseline is
recorded here instead of being appended to either file.

## Build-tree cleanup, job time and retained logs

The run facts below come from the GitHub Actions job and step records.

| Run | Head | Workflow SHA-256 | Outcome and cause |
|---|---|---|---|
| 48017967049 (PR #1) | `2198142` | `9c9d6948…` (no cleanup) | Debug/Release/ASan and TSan passed; failed in the fuzz step. The job annotation is `No space left on device` from the runner's own log writer, so no step log survived |
| 48040466252 (receiver) | `28851d7` | `9c9d6948…` (no cleanup) | A fuzz-step compile crashed (clang `<eof> parser at end of file`) with 72 G of 72 G used and a 12 G `build/` directory |
| 48017967274 (PR #2) | `3748628` | `e8d50f2c…` (cleanup) | All suites before fuzz passed; **cancelled by the 60-minute job limit** while compiling fuzz with 4.5 G still free |
| 48027959135 (options-fx) | `b079bf3` | `e8d50f2c…` (cleanup) | Passed in 54.5 minutes; lowest free space 2.0 G, after ASan/UBSan |

Richard's cleanup therefore fixed the disk exhaustion, but left almost no time margin:
image provisioning alone took 7 to 21 minutes across these runs. The workflow now:

- deletes each build tree at the end of the step that built it. Because the container
  script runs under `sh -e`, deletion only happens once that tree's CTest run has passed, and for
  `linux-debug` once `format-check` and `check_contracts` have passed too. Each preset's
  CTest binds `ATLAS_BUILD` to its own tree, so no later suite reads an earlier tree.
  The peak is now one tree on top of the image (largest: fuzz at 3.7 G), not the
  debug + release + ASan stack (6.0 G);
- copies each tree's diagnostics into `ci-logs/<preset>/` with
  `tools/ci-retain-logs.sh` before deleting it: CTest's `LastTest*.log` files, the CMake
  configure log and cache, `.ninja_log` timings and any libFuzzer reproducers;
- runs an always-run collection step for any tree still present (the failing or
  cancelled step's tree, or the final fuzz tree). It also keeps every file under
  `evidence/` that the run created or rewrote: the `fuzz-*.log` transcripts and the
  native live-socket observations, which the tests regenerate with run-specific timing
  on every run. It then uploads `ci-logs/` as the `foundations-logs-<run>-<attempt>`
  artifact with `actions/upload-artifact` pinned to the v7.0.2 commit
  `cf430e030ddbb5b0abf93d22962f4752f3646cd9`, kept for 14 days;
- raises `timeout-minutes` from 60 to 120. No suite, test argument, timeout per test,
  fuzz duration, preset or sanitizer separation changed.

Local validation of this tree (`3748628` plus the uncommitted CI change) used the image
recorded in [`task1a-ci-storage.json`](../../evidence/task1a-ci-storage.json)
(`sha256:4468db13…`) on Docker/Rosetta (macOS ARM64), `--network=none`, fresh build
trees and the documented `tools/ctest_emulated.py` wrapper:

| Check | Actual local result |
|---|---|
| Debug configure/build | Passed |
| Debug CTest | 30/31 in the full run; `marketlab-tcp_server` hit its own 120 s CTest limit with no output. Three isolated CTest reruns passed in 1.7 to 3.0 s and a direct run also passed, and the same test passed on the hosted runner for `3748628`. Recorded as a Rosetta stall, not counted as a clean full run |
| `format-check`, `check_contracts` | Passed (Task 1A 48 negative checks; Task 1B focused checks) |
| Release, ASan/UBSan configure/build/CTest | Passed, 31/31 each; no sanitizer reports |
| Fuzz build and fixed-seed smoke | Passed; seed 173, 61 s each: decimal 1,747,515, config 89,544, wire 4,305 runs, no findings |
| TSan configure/build | Passed |
| TSan runtime | **Unverified**: `tcp_server_test` exits 66, `memory layout is incompatible, even though ASLR is disabled`, before any test code runs |
| `tools/ci-retain-logs.sh` | Retained five files from the real debug tree, including `LastTestsFailed.log`; stubbed pass/fail runs of the workflow loop confirmed passing trees are removed and a failing tree is kept and collected |
| After the evidence edits | `check_contracts`, `python-reference` and `contract-fixtures` passed again |
| Workflow/scripts | YAML parsed; every run block passed `bash -n`, every container script `sh -n`; `git diff --check` passed. `actionlint` was not available |

The live native tests rewrite `evidence/catalog-contract-v2/native-*` with run-specific
timing on every run; the local copies were restored to their committed bytes.

Native GitHub Actions results for this workflow revision do not exist until the owner
pushes it; the evidence file records that as pending rather than inferring it from the
earlier runs.

## Hosted run of `4deb60c` and collector ownership

The log-retention workflow above (SHA-256 `995bfbf1…`) then ran on hosted runners for
`4deb60c`: run 48219176717 (PR #4, `pull_request`) and run 48219144641 (`push`). Both
failed only in the always-run collection step. From run 48219176717's job and step logs:

| Step | Result |
|---|---|
| Provisioning (caches and image) | Passed in 8 minutes; 7.9 G free after the image build |
| Debug, Release, ASan/UBSan | 31/31 CTest each; `format-check` and both `check_contracts` subsets passed; no sanitizer report |
| Native TSan | 31/31 CTest; no ThreadSanitizer report |
| Fuzz smoke | decimal, config and wire fixed-seed smokes passed |
| Free space after each suite | 6.5 G, 6.7 G, 5.1 G, 6.2 G and 4.5 G (fuzz tree kept); the per-step cleanup worked |
| Collection | **Failed**: `mkdir: cannot create directory 'ci-logs/linux-fuzz': Permission denied`, then the same for `ci-logs/evidence-outputs`; exit 1 |
| Upload | Uploaded the 60,562-byte artifact `foundations-logs-48219176717-1`, which lacks the fuzz tree's logs and the rewritten evidence files |

The job took 48 minutes. The cause is ownership: each suite runs in
`docker run -v "$PWD:/workspace"` as root, so `tools/ci-retain-logs.sh` created
`ci-logs/` (and the builds created `build/` and rewrote `evidence/` files) as root, and the
host-side collector, running as the unprivileged runner user, could not create new
directories in them.

The fix, on `ci/collector-ownership` from base `4deb60c`:

- a new always-run step before collection runs the pinned image with `--network=none`
  and `chown -R "$(id -u):$(id -g)" /workspace`. It changes ownership only, never file
  contents, and cannot change an earlier step's result, so a failed suite still fails
  the job. If the image is unavailable no suite container can have run, and the step
  only says so. Running the suites with `--user` instead was not adopted: the build,
  tests and Python tooling have not been verified without root (`HOME`, caches);
- the collection commands moved unchanged into `tools/ci-collect-logs.sh`. It keeps
  collecting after an error, as before treats an individual copy error as a warning,
  but exits 1 with an `::error::` annotation naming the owner if a `ci-logs/`
  destination is unwritable. Losing every log silently is therefore still a visible
  failure, and the script can add a failure but never clear one.

No suite, preset, test argument, timeout, fuzz duration or storage step changed; the
per-step cleanup and the 120-minute limit are kept.

Local validation of the fix (no builds): the workflow parsed as YAML; every `run` block
passed `bash -n`; the scripts passed `sh -n` and `dash -n`. A disposable ownership
regression used the pinned image (`atlasroute-task1a:local`), `--network=none` and a named
Docker volume as the workspace. On the macOS bind mount Docker Desktop maps
container-root files to the host user, so the original host `mkdir` succeeds there and
cannot reproduce the failure; the volume keeps Linux ownership. With the workspace owned
by a simulated runner (1001:1001), root-created `ci-logs/linux-debug/`, `build/linux-fuzz/`
(a log, `CMakeCache.txt`, a `crash-*` reproducer) and rewritten/new `evidence/` files, and
the step scripts extracted from the workflow and run as 1001 under `bash -e`:

| Case | Result |
|---|---|
| `4deb60c` collector, no ownership step | Exit 1 with the same two `Permission denied` lines as the hosted run |
| New collector, no ownership step | Exit 1 with an `::error::` per unwritable destination; it does not pass |
| Ownership step, then new collector | Exit 0; six files retained (both trees' logs, the reproducer, both evidence outputs), all owned by 1001, nothing left root-owned |
| Ownership step, then `4deb60c` collector | Exit 0 |
| Both steps again on the same workspace | Exit 0 |

The image has no `git`, so in the regression a stub returned the two listing results
that `git diff` and `git ls-files` give for this fixture; those listing commands are
unchanged from `4deb60c`. The ownership step was also run on the macOS host: without an
`atlasroute-task1a:ci` image it printed the unavailable message and exited 0; with the
local tag substituted it exited 0.

Hosted results for this workflow revision are pending until it runs on GitHub; the
evidence file records them as pending.
