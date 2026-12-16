# Consolidating the tested demo into `main`

Purpose: this file records exactly which engine and deployment revisions produced the
successful Google Cloud run, and how branch `integration/main-consolidation` brings that
tested demo into `main` without changing it. A reviewer can use it to check that the
consolidation PR adds no new behavior.

- **Scope:** consolidation only. There are no features, refactors or unrelated fixes. Any
  change that could affect demo behavior needs Nate's explicit approval first.
- **Written:** 2026-12-16, before the merge commit on this branch.

## 1. Revisions behind the successful GCP run

Source: `deploy/gcp/README.md` at `7a32ea1` (Aryan's PR #10), checked against git.

| Item | Exact revision | Notes |
|---|---|---|
| Engine and marketlab source | `cab2a7839eb67143d92100991fe3c3f8bd28dd61` | Integration round 6. `git diff cab2a78 64c9284` touches only `deploy/`, `evidence/` and `docs/`; no source file differs. |
| Tree built on `atlas-exec` | `64c9284d3d7dbfcf30d2c975d128b5dca9ea4fdc` | Named in Aryan's README. PR #9 head; its parent is `5c64022`. Built with the pinned Clang 18.1.8 Release toolchain. `lab.sh` rsyncs the working tree, which was probably at `e8b9e01`. That commit adds only `deploy/gcp/` and `lab.sh` changes, so the built source is identical either way. |
| GCP deployment scripts used for the run | `e8b9e018099b4bd94494fc967351eec347d5cca3` | Adds `deploy/gcp/{README.md,gcp.sh,startup.sh,verify_runs.py}` and changes `deploy/lab/lab.sh`. Its README holds the 18-scenario results table. |
| Latest dashboard launcher | `7a32ea14bdf15956c0f7652b957bc6a20e0f7aff` | Current PR #10 head. Adds `gcp.sh dashboard [stop]` and has `gcp.sh run` hand each run's capture audit to the dashboard. **Tested on the home lab** (first-trade 80/80, twap-cl 182/182 events). It was added after the recorded GCP run, so that run did not use it. |
| Reference acceptance | `evidence/engine-demo/release-cab2a78/summary.json` | 18/18 scenarios, 1002 checks, `dirty_tree: false`, revision `cab2a78…`. |
| Reference binaries (local release acceptance) | atlas-engine `6be1777cd77562ae3bcad4ea85ae1efbd662711518389a853a1a6ac497896833`, atlas-marketlab `2b936b28dda178a97c1daca06735fcc6f9a8257588962b40e636b6417f7190be` | These were built locally. The repository has no hashes for the binaries built on `atlas-exec`, because GCP run outputs go to the git-ignored `deploy/lab/runs/gcp/`. |

**Tested GCP demo configuration.** The consolidation preserves all of this.

- **Hosts and sizes:** three hosts with 4/2/2 vCPUs.
  - `atlas-exec`: n2-standard-4, 10.40.0.10
  - `atlas-market`: n2-standard-2, 10.40.0.20
  - `atlas-collector`: n2-standard-2, 10.40.0.30
- **Network:** us-central1-a, VPC `atlas-net`, 10.40.0.0/24, MTU 1500.
- **Capture:** classic VPC Packet Mirroring, not NSI/GENEVE. The original packets go to an internal load balancer collector, which captures `host 10.40.0.10 and host 10.40.0.20`.
- **Results:** 18/18 scenarios and 1002/1002 checks. Every core journal replay was VERIFIED. dumpcap dropped 0 packets, and all 7 channels were seen on A and B.
  - The only gap was the planned one (equity-route ch103 seq 5).
  - The reordering on channel 1 appears only in the mirrored copies; the capture on EXEC showed 0/458 out of order.
- **Live dashboard:** `dashboard/server.py` on EXEC, listening on loopback 127.0.0.1:8088 and reached through an SSH tunnel at `localhost:8090`.
- **Replay verification:** `gcp.sh verify` compares the runs against `release-cab2a78/summary.json`.

## 2. What `main` already has, and what this branch adds

**Current `main`:** `7206ce7`, merged on 2026-12-07.

- It has the same tree as merge base `e25b8fb`: its three merge commits (#1–#3 of the earlier `Richzou-zz` repository) change no files compared with that base.
- So merging into `main` produces exactly the tree of this branch, with no conflicts.

**`origin/engine/demo-baseline` (`5c64022`)** contains `main`'s merge base plus 297 commits. It already includes these branches:

- `engine/integration` (`9c6e611`), `catalog-simulator-integration`, `marketlab/review-fixes`, `marketlab/options-fx`, `integration/catalog-ci`, `ci/parallel-jobs`
- engine components: `engine/core-oms`, `engine/ledger-risk`, `engine/gateway`, `engine/ticker*`, `engine/runtime-host`, `engine/planner-demo`, `engine/ledger-lifetime-debit`
- `integration/receiver-simulator`, `market-data-receiver`, `marketlab/fail-closed-faults`, `marketlab/v2-recovery` (`55795b6`)
- merged PRs #5–#8: `engine/core-oms` (#5) and `engine/ledger-risk` (#6), both listed above, plus `aryan/demo-stack` `8732627` (#7) and `miguel/api-and-analytics` `0272c93` (#8)
- `task1a`

**Not yet in `demo-baseline`:**

- PR #9 (`aryan/demo-stack` `64c9284`)
- PR #10 (`aryan/gcp-run` `7a32ea1`), which contains PR #9's commit

**This branch:**

1. Records these revisions (this file).
2. Merges `7a32ea1` with a normal merge commit. The merge is clean, its base is `5c64022`, and it changes only `deploy/`.

The consolidated tree therefore equals `5c64022`, the tree validated by `release-cab2a78`, plus PR #9 and PR #10's `deploy/` files and this document.

## 3. Merge plan

1. **One integration PR into `main`:** `integration/main-consolidation` → `main`, using a normal merge commit with no squash or rebase, so every teammate's commit stays reachable.
   - GitHub will list 303 commits: the 297 in `demo-baseline`, PR #9 and PR #10's three commits, and this branch's three.
2. **No changes to existing branches.**
   - `engine/demo-baseline`, `aryan/*`, `miguel/*`, `marketlab/*` and all `engine/*` branches stay as they are.
   - No branch is deleted.
   - No history is rewritten.
3. **Superseded stacked PRs.**
   - PR #1 (`catalog-simulator-integration` → `main`) should show as merged automatically once `main` contains its head.
   - PRs #2–#4 target intermediate branches. Their heads are already included, so they stay open, and their owners can close them as superseded.
   - PRs #9 and #10 target `demo-baseline` and stay open unless `demo-baseline` is later moved forward.
4. **Merge gate.** The PR can merge only after all of these:
   - local validation of the consolidated tree;
   - an independent review;
   - current-revision hosted CI, or an explicit decision by Nate.

   Hosted CI cannot run at the moment. The GitHub-hosted jobs for PR #10 (run 49205999010) were "not started because … spending limit needs to be increased", and paid Actions usage is not authorized. The private repository's plan does not enforce branch protection, so the gate rests on process, not on GitHub, and this PR must not be merged around it.

   Opening the PR starts the `pull_request` workflow, and the jobs will show a red X with "not started". That red X is a billing block, not a code failure.

## 4. Changes that need approval (not made)

- **Dashboard default evidence.** `dashboard/server.py` `DEFAULT_EVIDENCE` and the compose `DASHBOARD_EVIDENCE` default still point to `release-e36ab05`. Changing them to `release-cab2a78` would change what `./demo.sh up --dashboard` shows when no evidence directory is given.
  - **Not done:** it changes demo behavior and is not needed for consolidation.
  - **No effect on the GCP launcher:** it passes `--evidence-dir …/release-cab2a78` explicitly.

## 5. Local validation of the consolidated tree (2026-12-16)

**Tree identity, used instead of a full rebuild.**

- Outside `deploy/` and this file, the consolidated tree is identical to `5c64022`.
  - `5c64022` is `cab2a78` plus evidence and docs.
  - `release-cab2a78` already validated the `cab2a78` source: Debug/Release/ASan ctest, format, contracts, corpus, bundles, the dashboard, and 18/18 acceptance with core journal replay.
- `deploy/` is byte-identical to `7a32ea1`.
- The local disk was 99% full (5.1 GiB free), so the C++ build was not repeated. It would rebuild the same sources.

**Run on this branch, all passing:**

- **Shell scripts:** `bash -n` on every `deploy/**/*.sh`. shellcheck is not installed and was not run.
- **Python scripts:** `py_compile` on every `deploy/**/*.py`.
- **Dashboard:** `python3.12 -m unittest dashboard.test_server` ran 3 tests, all OK.
- **Bundles:** `scenarios/engine-demo/make_bundles.py --check` ("bundles reproducible") and `tests/acceptance/test_demo_bundles.py` (0 failures).
- **GCP addresses:**
  - `deploy/lab/make_lab_bundle.py --market-ip 10.40.0.20 --exec-ip 10.40.0.10` on `two-segment`, writing to a scratch directory, rebound 41 endpoints: 27 to the engine host and 14 to the market host.
  - The committed bundles stayed unchanged.
- **Docker build context:**
  - `deploy/demo/Dockerfile.dockerignore` now admits every top-level directory that the root `CMakeLists.txt` reads (`engine/` was the one missing).
  - The image build itself (`./demo.sh build`) was not repeated here, again because of the disk. Aryan ran it on `5c64022` + `64c9284`, as reported in PR #9.

**Not repeatable locally:**

- `deploy/gcp/verify_runs.py` needs the raw GCP run directories, which are git-ignored and kept on Aryan's machine.
- The GCP run itself.
- Both are taken from the evidence in Aryan's PR #10 (section 1).

## 6. Independent review (2026-12-16, engine-review, read-only)

**Verdict:** nothing blocks this PR.

**What the review checked:**

- **No new behavior:** the consolidated tree has no changes beyond the tested demo.
- **Clean merge:** `git merge-tree --write-tree origin/main e052811` gives exactly the branch tree.
- **Nothing missing:** every origin branch except `main` is an ancestor.
- **`deploy/` delta reviewed for exposure and safety:**
  - no secrets, project IDs or real addresses;
  - SSH limited to the operator's /32;
  - dashboard on loopback through an SSH tunnel;
  - deletions use hardcoded paths;
  - dockerignore correct.

**Handed to Aryan (teammate-owned file; not changed here because it would change the filming tooling):**

- **Should-fix:** `deploy/gcp/gcp.sh` `cmd_run` calls `dashboard_audit` under `set -euo pipefail`.
  - If that function's `scp` fails while the live dashboard is running, `gcp.sh run` exits after the current scenario.
  - The recorded GCP run did not use the launcher.
  - Fix: `dashboard_audit "$name" || true`.
- **Nits:**
  - Re-running `lab.sh` setup or build rsyncs with `--delete` and removes the run directories on EXEC.
  - `verify_runs.py` does not require the planned equity-route gap to be present.
  - The SSH `Include` maps 10.40.0.x for all SSH use until `down`.
