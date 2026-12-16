# Catalog contract v2 implementation and verification

The material package is `atlas-contracts/2.0.0`. LAB gateway, market-data and ALRC wire formats remain version 1. V2 runtime fixtures use a separate run ID and run/configuration epochs. The new corpus lives at `scenarios/catalog-contract-v2`; committed v1 corpora and baselines are preserved. C7 engine-native consumption remains a separate milestone.

The current release decision and row-level acceptance evidence are in `evidence/catalog-contract-v2/status.json`. A passing catalog checker establishes contract admission. The retained CME XML now passes its exact length/hash and independent descriptor derivation. Native publisher tests cover direct byte vectors and admitted production delivery; engine-native decoding remains `DECLARED`. Full release qualification still requires the authoritative native Linux TSan gate recorded in the status.

Run the pinned Linux entry points from the repository root:

```sh
cmake --preset linux-debug
cmake --build --preset linux-debug
ctest --preset linux-debug
python3.12 tools/check_contracts --build build/linux-debug --subset all
python3.12 tools/check_contracts --build build/linux-debug --corpus catalog-contract-v2
cmake --preset linux-release
cmake --build --preset linux-release
ctest --preset linux-release
cmake --preset linux-asan-ubsan
cmake --build --preset linux-asan-ubsan
ctest --preset linux-asan-ubsan
```

The workspace uses the pinned image `atlasroute-task1a:local`, mounted at `/workspace`, for these commands. Its Linux amd64 execution on this host is emulated; an authoritative **native** Linux TSan run remains a separate required qualification gate. Test logs record actual results and do not silently substitute an unsupported sanitizer environment.

`atlas::load_run_manifest(path, RunConsumer::contract_only)` and the three independent consumers open no sockets. Default engine-trading admission remains unavailable for native streams. Schema validation never establishes implementation support. The explicit role overload also requires binary-owned tested capabilities and supported instrument/profile selections; manifest TESTED strings cannot grant a binary native publication support. The simulator accepts an exact bound shared scenario through `load_shared_scenario`; absent background explicitly disables the generator. V2 refuses CLI changes to manifest seed/background/risk policy, and a different scenario file must have the bound exact bytes. Live endpoint offsets are range/collision checked before listeners are created.

The approved catalog has 98 instruments and 76 explicit recipe records. Existing instrument IDs 1–84 and recipe IDs 1–26 retain identity; material definition versions/epoch are new. SR3, including coarse clones, selects A; AB/PK selects futures-enabled T policy 9; new FX calendars select K policy 10. O/Q participation is ten displayed lots, separate from the two-lot resulting minimum and three-lot TOP threshold. Makers 1/2 have explicit 5%/6% budgets only under applicable policies. The v2 SR3 multiplier is 1000, following the specification’s explicit PK financial example; original v1 bytes retain their prior multiplier.

The financial proposal is evaluated before live books/account changes. PK quotes whole index-point mean changes around its zero anchor. Affine constants use numerator units. Direct FS/PK preserves frozen differences; mixed direct quotes anchor all but the last leaf. Coarse SP OUT improves the source spread when its outright rounds outward. Two-calendar BF allocations retain exact private leaf prices and publish three strategy prints, including the off-tick coarse case. Futures account cash changes only through fees under the selected policy; no principal or automatic valuation/P&L settlement is synthesized.

Correction history and current economics are separate. V2 RunResult separates required per-stream canonical packet watermarks (including zero-output streams) from actionable incremental `final_public_cuts`. Gateway recovery carries native child facts and complete original/current lineage content, actual settlement rows, correction semantic digests and hashes. It carries no invented ParentId or parent progress. The engine correction owner joins this history to independently retained frozen mappings, rebuilds progress and risk, fences stale work and requires explicit reconciled resume. It preserves terminal IOC/cancel lifecycle, live or UNKNOWN reservations, public holds and retained fees. A terminal residual needs a new instruction. Broker purchase settlements remain independent cash movements.

Migrate an old scenario into a **new directory**:

```sh
python3.12 tools/shared/migrate_scenario.py \
  --source OLD_SCENARIO.json \
  --catalog scenarios/catalog-contract-v2/foundation/catalog.json \
  --manifest scenarios/catalog-contract-v2/run-manifest.json \
  --output NEW_DIRECTORY
```

For background input, supply `--background-stream background`; the legacy seed is moved explicitly into that manifest stream. For ambiguous algorithm letters, supply `--policy-map` as documented by `--help`. The tool retains exact legacy bytes and provenance, creates new run/configuration identities and reports intentional correction/progress changes. Old journals are not relabeled as replayable under the v2 reducer.

Native observation archive migration requires retained unambiguous physical flow context:

```sh
python3.12 tools/shared/migrate_native_archive.py \
  --source OBSERVATIONS.jsonl \
  --manifest scenarios/catalog-contract-v2/run-manifest.json \
  --descriptor marketlab/cme-mdp3-v13.json \
  --output NEW_ARCHIVE_DIRECTORY
```

Each observation retains its existing `capture_id` and `packet_ordinal` PacketRef and has `address`, `port`, `feed` (`INCREMENTAL`, `DEFINITION` or `SNAPSHOT`) and `hex`. The tool resolves flow before creating existing full MessageKeys, preserves payload bytes, separates A/B observations from canonical packets, and regenerates message IDs, trace links and raw-byte indexes together. Ambiguous context and 103/DEFINITION fail. Rates feeds 103/203/303 can each contain epoch-1 sequence-1 ordinal-0 messages without collision. This offline archive/index replay does not qualify engine-native consumption or physical delivery replay.

The exact retained-source audit is:

```sh
python3.12 tools/shared/audit_native_layout.py \
  --source marketlab/cme-mdp3-v13.xml
```

Required source: 146935 bytes, SHA-256 `f45ebadf65ccb1a2d416f00ee755480072ecff030970cc170a78540541d78d60`. Retained descriptor SHA-256: `7e5b4c7607c3f3f830e6070209463fe7bffaf055311e2f1605e7134fe19f0eff`. Acquisition, source/descriptor equality, independent vectors and actual socket acceptance are separate gates. Template 55 remains unsupported despite descriptor presence; 37/unknown material and nonempty unsupported order groups refuse. No tool in this workflow stages, commits, pushes or merges changes.

The exact source copy was recovered from the public attachment to [SBE issue 967](https://github.com/aeron-io/simple-binary-encoding/issues/967); `marketlab/cme-mdp3-v13.provenance.json` records its retrieval URL and time. It has the specification's byte identity, without normalization. The explicit publisher fixture at `scenarios/catalog-contract-v2/publisher` selects all thirteen publication streams, uses a separate run identity, and binds a scenario with CL/rates liquidity plus a rates matching override. The default v2 corpus retains its empty LAB workload. Run the admitted native fixture with:

```sh
build/linux-debug/atlas-marketlab \
  --bundle scenarios/catalog-contract-v2/publisher/bundle.json \
  --journal /tmp/catalog-publisher.journal \
  --truth /tmp/catalog-publisher.truth \
  --result /tmp/catalog-publisher.result.json
```

SIGINT seals this live process. `marketlab-native-live` is the CTest entry for actual native startup, TCP IOC/private recovery, all UDP streams, native-cut ALRC, per-format fences and journal replay. Its separate Python inspection verifies exact received bytes. Publisher support comes from `publisher_capabilities()` in the simulator binary, independently of manifest strings. The engine consumer still refuses this manifest.
