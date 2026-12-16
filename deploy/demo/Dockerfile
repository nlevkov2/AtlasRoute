# syntax=docker/dockerfile:1
# AtlasRoute local demo stack image (see deploy/demo/README.md).
#
# Build stage: the pinned, offline task1a toolchain image (Clang/LLD 18.1.8, CMake,
# Ninja, Boost 1.86.0, nlohmann/json 3.11.3), built first with dev/Dockerfile. The
# demo binaries are therefore compiled exactly as CI compiles them.
#
# Runtime stage: the same pinned Ubuntu 24.04 base plus the capture and proxy tools
# the stack needs. Unlike the toolchain image, this stage installs packages from the
# Ubuntu archive, so it is a demo/deployment image and not part of the qualified,
# hash-locked toolchain.
ARG TOOLCHAIN_IMAGE=atlasroute-task1a:local
ARG BASE_IMAGE=ubuntu@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b

FROM --platform=linux/amd64 ${TOOLCHAIN_IMAGE} AS build
ARG JOBS=2
WORKDIR /src
COPY . .
# The build tree lives in a BuildKit cache mount, so a rebuild after a source change
# recompiles only what changed. Binaries are copied out of the cache in the same step.
# CMake configure re-verifies the locked archive cache (tools/bootstrap --verify-only);
# it is bound read-only from the `locked-cache` context and never enters a layer.
RUN --mount=type=cache,id=atlasroute-demo-build,target=/src/build \
    --mount=type=bind,from=locked-cache,target=/src/.cache \
    cmake --preset linux-release -DBUILD_TESTING=OFF \
 && cmake --build build/linux-release -j"${JOBS}" \
      --target atlas-marketlab atlas-marketlab-watch \
 && mkdir -p /out/bin \
 && cp build/linux-release/marketlab/atlas-marketlab \
       build/linux-release/marketlab/atlas-marketlab-watch /out/bin/

FROM --platform=linux/amd64 ${BASE_IMAGE} AS runtime
# tshark brings dumpcap (ring-buffered PCAPNG capture, spec §10.2) and offline
# packet statistics for the smoke check; socat publishes loopback-bound ports.
RUN apt-get update \
 && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      ca-certificates curl socat tshark tini \
 && rm -rf /var/lib/apt/lists/*
COPY --from=build /out/bin/ /usr/local/bin/
# Runtime inputs only: the immutable shared bundle, run manifest and scenarios.
COPY scenarios/ /opt/atlasroute/scenarios/
WORKDIR /opt/atlasroute
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["atlas-marketlab", "--scenario", "scenarios/marketlab/demo.json"]
