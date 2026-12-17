# Flycast 2.7 with the SH-4's caches timed (patch.py), for port/dc/bench.sh. From the repository's
# root:
#   docker build -t rhdc-flycast port/dc/docker/flycast
#   docker build -t rhdc-flycast-cache port/dc/docker/flycast-cache
ARG BASE=rhdc-flycast
FROM ${BASE}

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        git cmake ninja-build g++ pkg-config python3 \
        libgl-dev libegl-dev libx11-dev libxext-dev libxrandr-dev libxi-dev libxcursor-dev \
        libxinerama-dev libasound2-dev libpulse-dev libudev-dev libcurl4-openssl-dev libsdl2-dev \
        libvulkan-dev zlib1g-dev libzip-dev liblua5.3-dev libminiupnpc-dev libao-dev \
    && rm -rf /var/lib/apt/lists/*

COPY patch.py /tmp/patch.py
RUN git clone -q --depth 1 --branch v2.7 --recurse-submodules --shallow-submodules \
        https://github.com/flyinghead/flycast.git /work/flycast \
    && cd /work/flycast && python3 /tmp/patch.py \
    && mkdir build && cd build \
    && cmake -G Ninja -DCMAKE_BUILD_TYPE=Release -DUSE_VULKAN=OFF -DUSE_DX9=OFF -DUSE_BREAKPAD=OFF .. \
    && ninja \
    && mkdir -p /opt/flycast-cache && cp flycast /opt/flycast-cache/flycast \
    && rm -rf /work/flycast
