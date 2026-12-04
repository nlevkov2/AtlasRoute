# Catalog contract v2 verification

C1, C2, C3, C4a, C4b, C5 and C6 are implemented and their functional acceptance checks pass. C8 compatibility, corpus tooling, identities and available verification are complete, but **publisher release qualification remains blocked on authoritative native Linux TSan**. C7 engine-native consumption remains separate and DECLARED. See [status.json](status.json) for all 53 acceptance rows and [verification-manifest.json](verification-manifest.json) for final binary/artifact hashes.

| Check | Actual result |
|---|---|
| Pinned Debug configure/build/CTest | PASS, 31/31 |
| Pinned Release configure/build | PASS |
| Release CTest | PASS, 31/31 with `--repeat until-pass:2`; earlier runner timeouts retained |
| Pinned ASan/UBSan configure/build/CTest | PASS, 31/31 |
| Legacy `--subset all` contracts | PASS |
| `--corpus catalog-contract-v2` in all three profiles | PASS: 98 definitions, 76 recipes, 15 resealed semantic negatives, 13 lower-bound refusals, three independent consumers |
| Scenario parser LLVM fuzzing | PASS, 2000 runs; unchanged binary rechecked with 100 final-hash runs |
| Native parser inspection | PASS, six literal templates, exact scales/nulls/group widths, packet limits and 5000 deterministic mutations |
| Committed data byte audit | PASS, 82 unchanged schema/protocol/scenario/descriptor artifacts |
| C++ formatting / Python parsing / whitespace | PASS |
| TSan configure/build | PASS |
| TSan execution | UNVERIFIED, 0/4 reach application execution; runtime startup failure |

The source index is `eb549235b0f25f9b1c6530c4bcb41f1ff55ed203a59451d7f3aecc1795326956`. Both isolated v2 run fixtures bind this exact source/build recipe; the publisher fixture uses a separate run ID. The current branch is `catalog-simulator-integration`. No changes were staged, committed, pushed or merged, and the specification input was preserved.

The exact CME XML was recovered from a public retained attachment, without normalization: 146935 bytes, SHA-256 `f45ebadf65ccb1a2d416f00ee755480072ecff030970cc170a78540541d78d60`. Independent derivation equals the pinned descriptor. [Source provenance](../../marketlab/cme-mdp3-v13.provenance.json) and [source audit](native-source-audit.json) distinguish acquisition from runtime qualification. Actual production TCP/UDP tests admit the audited publisher while refusing engine trading, capture all thirteen streams, verify native A/B loss decisions, private fences, native-cut ALRC, effective matching overrides and exact journal replay. [Recovery inspection](native-recovery-inspection.json) independently applies the actual post-snapshot IOC packet and rejects incomplete scopes, missing reports, epoch mismatch and buffer overflow. [Economic outputs](verified-economic-outputs.json) and [broker measurements](broker-reservation-result.json) retain the corrected cash/margin/progress distinctions.

Release CTest had two unrepeated runner timeouts: the API consumer after completion output, then the legacy virtual-run child observed as defunct while CTest waited. Both applications passed direct execution. The bounded full repeat passed 31/31, with transient timeouts also repeated for `python-reference` and `marketlab-catalog_v2`. All attempts are retained; these are not reported as clean unrepeated Release runs. ASan/UBSan and the final Debug run passed without repeats.

The remaining gate is the same ownership/transport suite on a supported **native Linux x86-64 runner**. This host runs amd64 Linux through Rosetta on arm64. TSan fails before application startup with `tsan_platform_linux.cpp:282: personality(old_personality | ADDR_NO_RANDOMIZE)` denied; CTest exits 8. No sanitizer finding in application code is claimed, and the runtime failure is not counted as a pass.

```sh
cmake --preset linux-tsan
cmake --build --preset linux-tsan --parallel 2 --target \
  correction-accounting-tests tcp_server_test market_data_test native_live_test atlas-marketlab
ctest --preset linux-tsan --timeout 90 \
  -R '^(correction-accounting|marketlab-tcp_server|marketlab-market_data|marketlab-native-live)$'
```

The owning [migration/verification guide](../../docs/contracts/catalog-contract-v2-migration.md) documents normal build, corpus, publication and migration commands. Supplemental measurements can be repeated after the Debug build:

```sh
python3.12 evidence/catalog-contract-v2/run-broker-probe.py
python3.12 evidence/catalog-contract-v2/inspect-native-recovery.py
```

Native publisher TESTED evidence does not change instrument decoder metadata, implement C7, or establish Task 1/GCP qualification. [Capability matrix](capability-matrix.json) records these boundaries.
