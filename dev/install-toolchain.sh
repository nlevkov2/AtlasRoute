#!/bin/sh
# Install only verified cached archives into /opt/atlas inside the development image.
# Python's bundled pip is used exclusively with the locked local wheelhouse.
set -eu
mkdir -p /opt/atlas/llvm /opt/atlas/cmake /opt/atlas/ninja /opt/atlas/json /opt/atlas/boost /tmp/python-src
tar -xJf /archives/llvm.tar.xz --strip-components=1 -C /opt/atlas/llvm
tar -xzf /archives/cmake.tar.gz --strip-components=1 -C /opt/atlas/cmake
unzip -q /archives/ninja.zip -d /opt/atlas/ninja
tar -xJf /archives/json.tar.xz --strip-components=1 -C /opt/atlas/json
tar -xjf /archives/boost.tar.bz2 --strip-components=1 -C /opt/atlas/boost
tar -xJf /archives/python.tar.xz --strip-components=1 -C /tmp/python-src
cd /tmp/python-src
./configure --prefix=/opt/atlas/python --with-ensurepip=install
make -j4
make install
/opt/atlas/python/bin/python3.12 -m pip install --no-index --find-links=/archives --require-hashes -r /python-requirements.lock
# Record the complete installed system/compiler/linker/standard-library identity.
dpkg-query -W -f='${Package}\t${Version}\n' > /opt/atlas/system-packages.tsv
/opt/atlas/llvm/bin/clang++ --version > /opt/atlas/compiler.txt
/opt/atlas/llvm/bin/ld.lld --version > /opt/atlas/linker.txt
