#!/usr/bin/env bash
# Build the Android base programs for SteamOS on the Quest 3S (arm64). Runs in ubuntu:24.04 with the whole
# repository mounted (the bridge includes ../include/q3s_headregion.h).
#   SteamOS side, static (glibc): q3s-lpmap, q3s-androidbase
#   Inside the Android root, on Android's own libc and linker (bionic): q3s-supervisor, q3s-standins, q3s-vrdevice,
#   q3s-trackbridge, q3s-audiobridge, q3s-cambridge, q3s-sensorlockstate, q3s-micbridge. Built with the NDK's sysroot (headers and stub libraries) and compiler-rt, when NDK points at
#   an unpacked android-ndk-r27c.
# Two runs: in ubuntu:24.04 arm64 for the glibc programs, in ubuntu:24.04 amd64 with NDK set for the bionic ones.
# Usage: [NDK=<android-ndk-r27c>] build.sh <output dir>
set -euo pipefail
OUT="${1:?usage: build.sh <output dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
export DEBIAN_FRONTEND=noninteractive
command -v gcc >/dev/null || { apt-get update -qq && apt-get install -y -qq gcc libc6-dev linux-libc-dev >/dev/null; }
mkdir -p "$OUT"
# The glibc programs are built with the host's gcc, so only on an arm64 host. The NDK's compiler runs only on
# x86-64: build the bionic programs there in a second run (an x86-64 build of these two cannot run on the headset).
if [ "$(uname -m)" = aarch64 ]; then
  for prog in q3s-lpmap q3s-androidbase; do
    gcc -O2 -Wall -Wextra -static -o "$OUT/$prog" "$HERE/$prog.c"
    echo "built $OUT/$prog"
  done
else
  echo "host is $(uname -m), not aarch64: q3s-lpmap and q3s-androidbase are not built"
fi

NDK="${NDK:-}"
[ -n "$NDK" ] || { echo "NDK not set: the bionic programs are not built"; exit 0; }
command -v clang >/dev/null || { apt-get update -qq && apt-get install -y -qq clang lld >/dev/null; }
T="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
bionic() {   # bionic <program> <libraries...>
  local prog="$1"; shift
  clang --target=aarch64-linux-android31 --sysroot="$T/sysroot" -resource-dir="$T/lib/clang/18" --rtlib=compiler-rt --unwindlib=none \
    -fuse-ld=lld -O2 -Wall -Wextra -I "$HERE/../include" -o "$OUT/$prog" "$HERE/$prog.c" "$@"
  echo "built $OUT/$prog"
}
bionic q3s-supervisor -ldl
bionic q3s-standins -lbinder_ndk -ldl
bionic q3s-vrdevice -lbinder_ndk -ldl
bionic q3s-trackbridge -lbinder_ndk -ldl
bionic q3s-audiobridge
bionic q3s-micbridge
bionic q3s-cambridge
bionic q3s-sensorlockstate -lbinder_ndk -ldl
