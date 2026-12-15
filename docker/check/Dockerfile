# Check environment for the repository's git hooks (tools/git-hooks): compile checks of the C and C++ that runs on the
# headset, and shell checks. Native arm64 with Ubuntu 24.04's glibc 2.39, as SteamOS 0.3.0. The OpenVR headers are
# the driver's (steamvr/driver_q3s/build.sh, OPENVR_TAG); the NDK for the bionic programs is mounted at /ndk.
FROM ubuntu:24.04

ARG DEBIAN_FRONTEND=noninteractive
ARG OPENVR_TAG=v2.15.6
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc g++ libc6-dev linux-libc-dev zlib1g-dev clang lld shellcheck curl ca-certificates \
    && mkdir -p /opt/openvr \
    && for h in openvr_driver.h openvr.h; do \
         curl -fsSL -o /opt/openvr/$h https://raw.githubusercontent.com/ValveSoftware/openvr/$OPENVR_TAG/headers/$h; done \
    && rm -rf /var/lib/apt/lists/*
WORKDIR /src
