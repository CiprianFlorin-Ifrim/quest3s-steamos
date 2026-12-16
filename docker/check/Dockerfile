# The CI environment on the Mac: native arm64 Ubuntu 24.04 (glibc 2.39, as SteamOS 0.3.0) with the packages that
# .github/workflows/ci.yml installs, so tools/ci/check.sh gives the same answer here as on GitHub.
#   docker build -t q3s-check:2 docker/check
#   docker run --rm -v "$PWD":/src q3s-check:2 sh tools/ci/check.sh compile
#   docker run --rm -v "$PWD":/src -v <android-ndk-r27c>:/ndk:ro -e NDK=/ndk q3s-check:2 sh tools/ci/check.sh bionic
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc g++ clang libc6-dev linux-libc-dev pkg-config git curl ca-certificates shellcheck \
        libpipewire-0.3-dev libvulkan-dev libcairo2-dev zlib1g-dev \
    && rm -rf /var/lib/apt/lists/*
RUN git config --global --add safe.directory '*'
WORKDIR /src
