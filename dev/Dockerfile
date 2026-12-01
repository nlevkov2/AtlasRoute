# Offline development image, using Docker's built-in BuildKit frontend. Bootstrap
# both locked caches first. Read-only context mounts avoid persisting compressed
# inputs in COPY layers as well as the installed output; no network is used here.
FROM --platform=linux/amd64 ubuntu@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b
RUN --mount=type=bind,source=.cache/os,target=/packages \
    --mount=type=bind,source=dev,target=/install \
    cd /packages && sha256sum -c /install/os.sha256 && \
    dpkg --unpack /packages/*.deb && dpkg --configure -a
# Verification, selective extraction and temporary-file cleanup share one layer.
# Never move the archives into a COPY instruction: later deletion cannot reclaim
# files from a previous immutable image layer.
RUN --mount=type=bind,source=.cache/archives,target=/archives \
    --mount=type=bind,source=dev,target=/install \
    sh /install/install-toolchain.sh
ENV PATH="/opt/atlas/llvm/bin:/opt/atlas/cmake/bin:/opt/atlas/ninja:/opt/atlas/python/bin:${PATH}"
ENV ATLAS_TOOLCHAIN=/opt/atlas
WORKDIR /workspace
