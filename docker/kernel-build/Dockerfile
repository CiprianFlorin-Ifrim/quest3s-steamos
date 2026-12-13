# Build environment for the Quest 3S (panther) kernel from Meta's oculus-linux-kernel tree.
# Native arm64. Clang 12 matches the clang 12.0.7 (Android r416183b1) that built the Horizon OS v71 kernel.
FROM ubuntu:22.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        bc bison build-essential ca-certificates cpio device-tree-compiler flex git kmod \
        libelf-dev libssl-dev lz4 python3 python-is-python3 rsync xz-utils zstd \
        clang-12 lld-12 llvm-12 \
    && rm -rf /var/lib/apt/lists/*

ENV PATH=/usr/lib/llvm-12/bin:$PATH
WORKDIR /src
