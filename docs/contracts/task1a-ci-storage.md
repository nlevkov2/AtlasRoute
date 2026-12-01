# Task 1A CI storage investigation

The failure during Boost extraction was the point at which disk space ran out,
rather than evidence that Boost itself needed more disk than the runner provides.
The original image recipe retained several large copies of dependency data and
installed much more of LLVM and Boost than Task 1A uses.

## Root cause and measured inputs

The previous local image's uncompressed Docker history records a **9,549,447,168
byte installer layer**, plus **1,246,072,832 bytes of archive COPY layers** and
**92,250,112 bytes of copied OS packages**. Its installed LLVM tree occupies
7.1 GiB, Boost 945 MiB, and the leftover Python build tree 415 MiB. These numbers
were measured from the original `atlasroute-task1a:local` image, not inferred from
the compressed image manifest size.

The runner also needs the downloaded host caches, BuildKit's input context,
installed OS packages, layer export storage and project build outputs. The old
`.dockerignore` admitted every dependency/source-audit archive; the locked payload
was 1,483,093,715 bytes including OS packages. Deleting archives in a later RUN
would leave their original COPY layers intact. A compressed image size alone
therefore understates the disk needed to build it.

Standard Ubuntu GitHub-hosted runners document 14 GB of storage; the initial and
final diagnostics now show actual available capacity rather than assuming all
of it is free. See [GitHub's runner specifications](https://docs.github.com/en/actions/reference/runners/github-hosted-runners).

## Implementation

- `.dockerignore` explicitly admits the eleven installation archives in
  `dev/archives.sha256`, OS `.deb` packages and the needed Docker build files.
  Build outputs, Git metadata, evidence, partial downloads and source-audit
  archives are excluded. The cold context's locked archive/package payload is
  **1,338,060,796 bytes**, saving **145,032,919 bytes** of audit inputs. The pinned
  LLVM distribution alone is 1,044,930,068 compressed bytes; it still must be read
  and verified, even though installation is selective.
  Parent-directory exceptions are followed by descendant exclusions: simply
  unignoring `.cache/` or `.cache/archives/` also admits their contents. An actual
  BuildKit root-context mount audit verified exactly **112 files** (eleven
  archives, 96 OS packages and five build files), with no source-audit archives,
  secondary clean-provision cache, local build outputs or unrelated dev files.
- `dev/Dockerfile` uses BuildKit's read-only RUN bind mounts for both caches and
  installation metadata. Archives and packages never enter image COPY layers.
  BuildKit still accounts for the input context; the mounts do not make its
  storage free. No extra staging copy or repacked dependency archive is created.
  See [Docker's bind-mount guidance](https://docs.docker.com/build/cache/optimize/#use-bind-mounts).
- `dev/install-toolchain.sh` verifies all eleven archive SHA-256 values before
  extraction. It installs the pinned Clang driver/symlinks, dependency scanner,
  formatter, LLD, archive/name tools and symbolizer, plus the **entire** Clang
  resource directory, including builtin headers and ASan/UBSan/TSan/libFuzzer
  runtimes. Unused LLVM SDK libraries and unrelated tools are never extracted.
  All Boost headers, including the included Boost.Test runner and Asio/Beast,
  remain available; Boost's examples, docs, library sources and upstream tests
  are omitted. JSON's headers and license are retained.
- Python is built from the same pinned archive with the same configure options.
  Its source/build tree is removed in the same RUN, before layer creation. Pip
  still uses only the hash-locked local wheelhouse and now disables its cache.
  A **2 GiB installed `/opt/atlas` budget** rejects future packaging regressions.
  It bounds the toolchain tree, not the entire runner's peak disk consumption.
- `tools/bootstrap` still downloads/verifies **all nineteen** locked artifacts,
  including retained source-audit archives. Downloads go directly to a single
  cache temporary file and are verified before atomic rename. It now reports
  total verified bytes and closes verification file handles explicitly.
- The workflow enables BuildKit, prints plain build progress and byte-sized
  image history, and reports capacity, inode use, cache/build sizes and Docker
  accounting before provisioning, after provisioning/build/tests and on failure.
  Installer phase diagnostics also run on extraction/build failure.
  Docker accounting queries are informational; a transient daemon snapshot-query
  error does not prevent tests. Checksum, installation-budget, build and test
  failures remain fatal.

No pins, image digest, dependency/checksum manifests, financial code, compiler
flags, test assertions, presets, sanitizer separation, fuzz durations or CI test
commands were weakened. No preinstalled runner SDK deletion, global Docker prune,
larger runner, added package manager or network-enabled build is required.

## Verification record

Validation is performed with a freshly installed Linux amd64 image and fresh
project build directories on Docker Desktop/Rosetta, using `--network=none` for
the image build and every test container. Original release evidence and
`dev/toolchain.lock.json` remain the historical initial implementation record;
this investigation records the revised packaging separately.

| Check | Actual local result |
|---|---|
| Final offline image build | Passed; 1,778,163,712 uncompressed image-layer bytes versus 11,291,000,832 previously (84% smaller) |
| Installer layer | 1,374,986,240 bytes versus 9,549,447,168 previously |
| Installed toolchain | 1,342,764 KiB; below the 2,097,152 KiB budget |
| Context audit | Exactly 112 allowed files, 1,338,077,294 bytes including build metadata |
| Full cache verification | All 19 dependency/source archives and all 96 OS archives passed |
| Retained payload comparison | All 16,216 checked compiler/tool, Clang-resource and Boost/JSON header paths match the original installation SHA-256 values; installed OS package identity also matches |
| Cleanup and Python packages | No archive/package/install mounts, Python build tree or pip cache remain in the image; Python 3.12.7 and `pip check` passed |
| Debug, release, ASan/UBSan | Fresh configure/builds passed; all 6 CTest entries passed for each preset, including 20 Python tests, public-header/consumer builds and existing financial/configuration checks; repeated successfully in the final image |
| Formatting and contracts | Passed pinned formatter and 48 negative contract checks |
| Fuzz | Both targets built; seed 173, 61 seconds each; decimal 3,478,472 runs and config 354,219 runs, no findings |
| TSan | Configure/build passed; all 6 CTest entries failed because instrumented processes cannot start under Rosetta. Final-image verbose startup confirms exit 66: `memory layout is incompatible, even though ASLR is disabled`. No TSan runtime pass is claimed |
| Packaging regression tests | Four new tests passed: install manifest/context/lock agreement, OS manifest/lock agreement, corrupt/truncated artifact rejection and missing offline-cache rejection |
| Installer failure path | A separately mounted corrupt Ninja archive failed checksum verification before extraction and emitted failure-phase disk diagnostics; the real cache was unchanged |
| Workflow/scripts | YAML parsed, all extracted workflow run scripts passed `bash -n`, both shell scripts passed `sh -n`, and `git diff --check` passed |

CTest used the existing documented local Rosetta wakeup helper, preserving all
test arguments, assertions and exit codes. The workflow continues to use ordinary
CTest on native Linux. The fuzz binaries use the same byte-identical compiler,
runtime resources, headers and standard library checked in the final image.

The final measured local image manifest is
`sha256:4468db13009fbf069369f2c6edd1294aca492bcc3212b5b5f28031749e7f90c7`.
Measured tool identities, layer sizes and reviewed-input hashes are recorded in
[`evidence/task1a-ci-storage.json`](../../evidence/task1a-ci-storage.json).

Local logs are retained under `.cache/storage-*`; CI logs retain the same phase
diagnostics. Native GitHub-hosted execution and its exact peak disk use require
the next workflow run after the owner pushes the reviewed changes. Local Rosetta
execution cannot certify native Linux TSan startup.
