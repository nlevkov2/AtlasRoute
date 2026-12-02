#!/bin/sh
# Install the Task 1A toolchain from read-only BuildKit context mounts. Verify all
# installation archives before extracting anything, retain required compiler and
# sanitizer support, and discard Python's build tree before this layer is saved.
# The complete original distributions/source-audit archives remain hash locked in
# the host cache; selective installation does not replace or repack any artifact.
set -eu

# Report both capacity and installed sizes at phase boundaries and on failure.
# Keep the original exit code so diagnostics can never turn a failed install green.
report_disk() {
    echo "TOOLCHAIN_DISK phase=$phase"
    df -h / /tmp
    du -sh /opt/atlas/* /tmp/python-src 2>/dev/null || true
}
phase=verify
trap 'status=$?; report_disk; exit "$status"' 0
cd /archives
sha256sum -c /install/archives.sha256
mkdir -p /opt/atlas/llvm /opt/atlas/cmake /opt/atlas/ninja /opt/atlas/json /opt/atlas/boost /tmp/python-src
phase=llvm
# Clang/CMake need the driver, dependency scanner, archive tools and LLD. Keep
# symlink targets explicitly, plus the ENTIRE resource directory (builtin headers,
# ASan/UBSan/TSan/libFuzzer runtimes) and symbolizer. LLVM's development libraries,
# unrelated tools and cross-target extras are not used by the foundation builds.
# Exact member names intentionally fail closed if an upstream layout changes.
llvm_root=clang+llvm-18.1.8-x86_64-linux-gnu-ubuntu-18.04
tar -xJf /archives/llvm.tar.xz --strip-components=1 -C /opt/atlas/llvm \
    "$llvm_root/bin/clang-18" "$llvm_root/bin/clang" "$llvm_root/bin/clang++" \
    "$llvm_root/bin/clang-format" "$llvm_root/bin/clang-scan-deps" \
    "$llvm_root/bin/lld" "$llvm_root/bin/ld.lld" \
    "$llvm_root/bin/llvm-ar" "$llvm_root/bin/llvm-ranlib" \
    "$llvm_root/bin/llvm-nm" "$llvm_root/bin/llvm-symbolizer" \
    "$llvm_root/lib/clang"
report_disk
phase=headers-and-build-tools
tar -xzf /archives/cmake.tar.gz --strip-components=1 -C /opt/atlas/cmake
unzip -q /archives/ninja.zip -d /opt/atlas/ninja
# All Boost headers are retained, including the included Boost.Test runner and
# Asio/Beast. Do not unpack ~800 MB of source, tests, examples and documentation.
tar -xjf /archives/boost.tar.bz2 --strip-components=1 -C /opt/atlas/boost \
    boost_1_86_0/boost boost_1_86_0/LICENSE_1_0.txt
tar -xJf /archives/json.tar.xz --strip-components=1 -C /opt/atlas/json \
    json/include json/LICENSE.MIT
report_disk
phase=python-build
tar -xJf /archives/python.tar.xz --strip-components=1 -C /tmp/python-src
cd /tmp/python-src
./configure --prefix=/opt/atlas/python --with-ensurepip=install
make -j4
make install
report_disk
/opt/atlas/python/bin/python3.12 -m pip install --no-cache-dir --no-index --find-links=/archives --require-hashes -r /install/python-requirements.lock
# This fixed, installer-owned directory is the only tree removed. The cleanup is
# in the extraction RUN, so its hundreds of MB never enter an immutable layer.
cd /
rm -rf /tmp/python-src
# Record the complete installed system/compiler/linker/standard-library identity.
dpkg-query -W -f='${Package}\t${Version}\n' > /opt/atlas/system-packages.tsv
/opt/atlas/llvm/bin/clang++ --version > /opt/atlas/compiler.txt
/opt/atlas/llvm/bin/ld.lld --version > /opt/atlas/linker.txt
phase=installed
# Fail if future packaging changes silently restore the multi-GB LLVM SDK or
# temporary trees. This 2 GiB installed-toolchain budget leaves space for caches,
# BuildKit's export and every CI build on a standard 14 GB hosted runner.
installed_kib=$(du -sk /opt/atlas | cut -f1)
test "$installed_kib" -le 2097152 || {
    echo "TOOLCHAIN_STORAGE_BUDGET_EXCEEDED: ${installed_kib} KiB" >&2
    exit 1
}
