# Hermetic build environment for bit-for-bit reproducible V5 full-image builds (ADR-0059).
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive \
    TZ=UTC \
    LC_ALL=C \
    LANG=C

RUN apt-get update && apt-get install -y --no-install-recommends \
    bc \
    bison \
    ca-certificates \
    cmake \
    cpio \
    curl \
    file \
    flex \
    g++ \
    gcc \
    gcc-aarch64-linux-gnu \
    binutils-aarch64-linux-gnu \
    git \
    gzip \
    libelf-dev \
    libssl-dev \
    make \
    openssh-client \
    patch \
    perl \
    python3 \
    python3-cryptography \
    qemu-user-static \
    squashfs-tools \
    xz-utils \
    zstd \
    && rm -rf /var/lib/apt/lists/*

# Pinned aarch64-linux-musl-cross toolchain from toolchain.lock
ARG MUSL_URL="https://musl.cc/aarch64-linux-musl-cross.tgz"
ARG MUSL_SHA256="c909817856d6ceda86aa510894fa3527eac7989f0ef6e87b5721c58737a06c38"
RUN curl -fsSL -o /tmp/musl.tgz "${MUSL_URL}" \
    && echo "${MUSL_SHA256}  /tmp/musl.tgz" | sha256sum -c - \
    && tar -xzf /tmp/musl.tgz -C /opt \
    && rm -f /tmp/musl.tgz

ENV PATH="/opt/aarch64-linux-musl-cross/bin:${PATH}" \
    CROSS_BIN="/opt/aarch64-linux-musl-cross/bin"

WORKDIR /work/v5
