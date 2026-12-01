# Offline development image. Run tools/bootstrap and provision .cache/os first;
# all network activity belongs to that explicit step, never configure/build/test.
FROM --platform=linux/amd64 ubuntu@sha256:562111b88caa79c71391c0c4d3c2114a7d5c35915c20561fd893cb1e07929e6b
COPY .cache/os/*.deb /packages/
COPY dev/os.sha256 /packages/SHA256SUMS
RUN cd /packages && sha256sum -c SHA256SUMS
RUN dpkg --unpack /packages/*.deb && dpkg --configure -a
COPY .cache/archives/ /archives/
COPY dev/archives.sha256 /archives/SHA256SUMS
RUN cd /archives && sha256sum -c SHA256SUMS
COPY dev/python-requirements.lock /python-requirements.lock
COPY dev/install-toolchain.sh /install-toolchain.sh
RUN sh /install-toolchain.sh
ENV PATH="/opt/atlas/llvm/bin:/opt/atlas/cmake/bin:/opt/atlas/ninja:/opt/atlas/python/bin:${PATH}"
ENV ATLAS_TOOLCHAIN=/opt/atlas
WORKDIR /workspace
