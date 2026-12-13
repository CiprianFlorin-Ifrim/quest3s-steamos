#!/usr/bin/env bash
# Check driver_q3s's lens model against Meta's own runtime on the headset (prd-31, check L1): extract
# libvrruntimeservice.so from the headset's VrDriver.apk (system partition, read only), build its distortion mesh
# with Meta's code inside the running Android base (meshoracle), and compare it with the driver's evaluation.
# Needs q3s-android.service running, docker (context colima-q3s-build) and the NDK as for androidbase/build.sh.
# Usage: tools/lenscheck/run.sh <work dir>      Environment: Q3S_HOST (default root@10.42.0.1), NDK_DIR
set -euo pipefail
WORK="${1:?usage: run.sh <work dir>}"
HERE="$(cd "$(dirname "$0")/../.." && pwd)"
HOST="${Q3S_HOST:-root@10.42.0.1}"
NDK_DIR="${NDK_DIR:-/Volumes/q3s-kernel/work/ndk/android-ndk-r27c}"
ssh_q3s() { ssh -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$HOST" "$@"; }
mkdir -p "$WORK"
docker --context colima-q3s-build run --rm -v "$HERE":/src:ro -v "$WORK":/out -v "$NDK_DIR":/ndk:ro ubuntu:24.04 bash -c '
  apt-get update -qq >/dev/null && apt-get install -y -qq clang lld >/dev/null
  T=/ndk/toolchains/llvm/prebuilt/linux-x86_64
  clang --target=aarch64-linux-android31 --sysroot=$T/sysroot -resource-dir=$T/lib/clang/18 --rtlib=compiler-rt \
    --unwindlib=none -fuse-ld=lld -O2 -Wall -o /out/meshoracle /src/tools/lenscheck/meshoracle.c -ldl'
# The runtime library from the headset's own firmware, through the base's read-only system partition
P=$(ssh_q3s 'pgrep -x q3s-supervisor | head -1')
ssh_q3s "nsenter -t $P -m -r -w /system/bin/sh -c 'PATH=/system/bin; mkdir -p /data/local/tmp/lenscheck; cd /data/local/tmp/lenscheck; unzip -o -q /system/priv-app/VrDriver/VrDriver.apk lib/arm64-v8a/libvrruntimeservice.so; chown -R 1000:1000 .'"
ssh_q3s "nsenter -t $P -m -r -w /system/bin/sh -c 'PATH=/system/bin; cat > /data/local/tmp/lenscheck/meshoracle; chmod 755 /data/local/tmp/lenscheck/meshoracle; chown 1000:1000 /data/local/tmp/lenscheck/meshoracle'" < "$WORK/meshoracle"
ssh_q3s "timeout 60 nsenter -t $P -m -r -w -S 1000 -G 1000 /system/bin/sh -c 'cd /data/local/tmp/lenscheck && ./meshoracle lib/arm64-v8a/libvrruntimeservice.so mesh.bin' | head -2"
ssh_q3s "nsenter -t $P -m -r -w /system/bin/sh -c 'PATH=/system/bin; cat /data/local/tmp/lenscheck/mesh.bin; rm -rf /data/local/tmp/lenscheck'" > "$WORK/mesh.bin"
docker --context colima-q3s-build run --rm -v "$HERE":/src:ro -v "$WORK":/out ubuntu:24.04 bash -c '
  apt-get update -qq >/dev/null && apt-get install -y -qq g++ >/dev/null
  g++ -std=c++17 -O2 -isystem /out/include -I /src/include -o /tmp/compare /src/tools/lenscheck/compare.cpp && /tmp/compare /out/mesh.bin' || {
  echo "compare needs the OpenVR header in <work dir>/include (steamvr/driver_q3s/build.sh fetches it)" >&2; exit 1; }
