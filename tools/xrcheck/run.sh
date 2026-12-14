#!/usr/bin/env bash
# List the OpenXR instance extensions of the headset's active runtime (SteamVR) with xrcheck.c, to check what SteamVR
# offers apps on the Quest 3S (Meta's foveation, the visibility mask, refresh rates). Builds in docker (context
# colima-q3s-build) with Khronos's OpenXR headers (Apache 2.0) fetched at OPENXR_TAG; nothing else is installed.
# Usage: tools/xrcheck/run.sh <work dir>      Environment: Q3S_HOST (default root@10.42.0.1)
set -euo pipefail
WORK="${1:?usage: run.sh <work dir>}"
OPENXR_TAG=release-1.1.43
HERE="$(cd "$(dirname "$0")/../.." && pwd)"
HOST="${Q3S_HOST:-root@10.42.0.1}"
ssh_q3s() { ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$HOST" "$@"; }
mkdir -p "$WORK"
docker --context colima-q3s-build run --rm -e OPENXR_TAG="$OPENXR_TAG" -v "$HERE":/src:ro -v "$WORK":/out ubuntu:24.04 bash -c '
  set -e
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null && apt-get install -y -qq gcc curl ca-certificates >/dev/null
  mkdir -p /out/include/openxr
  for f in openxr.h openxr_platform_defines.h openxr_loader_negotiation.h; do
    [ -f /out/include/openxr/$f ] || curl -fsSL -o /out/include/openxr/$f \
      "https://raw.githubusercontent.com/KhronosGroup/OpenXR-SDK/$OPENXR_TAG/include/openxr/$f"
  done
  gcc -O2 -Wall -Wextra -I /out/include -o /out/xrcheck /src/tools/xrcheck/xrcheck.c -ldl'
ssh_q3s 'cat > /tmp/xrcheck && chmod 755 /tmp/xrcheck' < "$WORK/xrcheck"
ssh_q3s 'runuser -u steamos -- env HOME=/home/steamos XDG_RUNTIME_DIR=/run/user/$(id -u steamos) /tmp/xrcheck /opt/steamvr/bin/linuxarm64/vrclient.so; rm -f /tmp/xrcheck'
