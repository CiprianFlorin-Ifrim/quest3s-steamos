#!/usr/bin/env bash
# Measure SteamVR's frame pacing on the running headset: dropped, reprojected and mispresented frames and the
# compositor's GPU time, once a second, next to the kernel's count of committed frames (frametiming.cpp).
# Needs SteamVR running (steamvr.service in the session) and docker (context colima-q3s-build). The OpenVR header (BSD licence)
# is fetched from Valve's OpenVR SDK at the tag driver_q3s uses; the program loads the headset's own libopenvr_api.so.
# Usage: tools/frametiming/run.sh <work dir> [seconds]      Environment: Q3S_HOST (default root@10.42.0.1)
set -euo pipefail
WORK="${1:?usage: run.sh <work dir> [seconds]}"
SECONDS_RUN="${2:-30}"
OPENVR_TAG=v2.15.6
HERE="$(cd "$(dirname "$0")/../.." && pwd)"
HOST="${Q3S_HOST:-root@10.42.0.1}"
ssh_q3s() { ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$HOST" "$@"; }
mkdir -p "$WORK"
docker --context colima-q3s-build run --rm -e OPENVR_TAG="$OPENVR_TAG" -v "$HERE":/src:ro -v "$WORK":/out ubuntu:24.04 bash -c '
  set -e
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null && apt-get install -y -qq g++ curl ca-certificates >/dev/null
  mkdir -p /out/include
  [ -f /out/include/openvr.h ] || curl -fsSL -o /out/include/openvr.h \
    "https://raw.githubusercontent.com/ValveSoftware/openvr/$OPENVR_TAG/headers/openvr.h"
  g++ -std=c++17 -O2 -Wall -Wextra -isystem /out/include -o /out/frametiming /src/tools/frametiming/frametiming.cpp -ldl'
ssh_q3s 'cat > /tmp/frametiming && chmod 755 /tmp/frametiming' < "$WORK/frametiming"
ssh_q3s "runuser -u steamos -- env HOME=/home/steamos XDG_RUNTIME_DIR=/run/user/\$(id -u steamos) /tmp/frametiming $SECONDS_RUN; rm -f /tmp/frametiming"
