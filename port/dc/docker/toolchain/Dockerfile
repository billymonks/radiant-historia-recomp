# Dreamcast toolchain: KallistiOS 2.2.1, GCC 14.3.0, SH4ZAM and mkdcdisc. Takes 30 to 90 minutes.
#
#   docker build -t rhdc-toolchain port/dc/docker/toolchain

FROM ubuntu:24.04

ARG KOS_VERSION=v2.2.1
ARG DC_CHAIN_PROFILE=14.3.0
ARG MAKEJOBS=8

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential gcc g++ make cmake ninja-build meson pkg-config \
        git curl wget ca-certificates patch bzip2 xz-utils tar gawk \
        texinfo bison flex python3 python3-pip \
        libgmp-dev libmpfr-dev libmpc-dev libelf-dev \
        libjpeg-dev libpng-dev libisofs-dev \
    && rm -rf /var/lib/apt/lists/*

RUN mkdir -p /opt/toolchains/dc \
    && git clone --depth 1 --branch ${KOS_VERSION} https://github.com/KallistiOS/KallistiOS.git /opt/toolchains/dc/kos

RUN cd /opt/toolchains/dc/kos/utils/dc-chain \
    && make build toolchain_profile=${DC_CHAIN_PROFILE} makejobs=${MAKEJOBS} \
    && make clean || true

RUN cp /opt/toolchains/dc/kos/doc/environ.sh.sample /opt/toolchains/dc/kos/environ.sh

RUN bash -c "source /opt/toolchains/dc/kos/environ.sh \
    && cd /opt/toolchains/dc/kos && make -j${MAKEJOBS}"

# kos-ports for SH4ZAM (the SH4 math library), installed to $KOS_PORTS/lib and
# $KOS_PORTS/include/sh4zam. Pinned to the last commit that builds on KallistiOS 2.2.1; later
# ones need 2.2.3. The sh4zam port itself builds SH4ZAM's current master.
ARG KOS_PORTS_REF=a7112e9
RUN git clone https://github.com/KallistiOS/kos-ports.git /opt/toolchains/dc/kos-ports \
    && cd /opt/toolchains/dc/kos-ports && git checkout ${KOS_PORTS_REF} \
    && bash -c "source /opt/toolchains/dc/kos/environ.sh \
        && cd /opt/toolchains/dc/kos-ports/sh4zam && make install clean"

RUN git clone --depth 1 https://gitlab.com/simulant/mkdcdisc.git /tmp/mkdcdisc \
    && cd /tmp/mkdcdisc && meson setup builddir && meson compile -C builddir \
    && cp builddir/mkdcdisc /usr/local/bin/ \
    && rm -rf /tmp/mkdcdisc

RUN echo 'source /opt/toolchains/dc/kos/environ.sh' >> /etc/bash.bashrc

WORKDIR /src
