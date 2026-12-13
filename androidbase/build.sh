#!/usr/bin/env bash
# Build the Android base programs for SteamOS on the Quest 3S (arm64): the parts that run on the SteamOS side.
# Runs in ubuntu:24.04 arm64. The programs are static, so they do not depend on the SteamOS libraries.
# Usage: build.sh <output dir>
set -euo pipefail
OUT="${1:?usage: build.sh <output dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
export DEBIAN_FRONTEND=noninteractive
command -v gcc >/dev/null || { apt-get update -qq && apt-get install -y -qq gcc libc6-dev linux-libc-dev >/dev/null; }
mkdir -p "$OUT"
for prog in q3s-lpmap q3s-androidbase; do
  gcc -O2 -Wall -Wextra -static -o "$OUT/$prog" "$HERE/$prog.c"
  echo "built $OUT/$prog"
done

# The supervisor runs inside the Android root, on Android's own libc and linker: built for bionic with the NDK's
# sysroot (headers and stub libraries) and compiler-rt. NDK points at an unpacked android-ndk-r27c.
NDK="${NDK:-}"
if [ -n "$NDK" ]; then
  command -v clang >/dev/null || { apt-get update -qq && apt-get install -y -qq clang lld >/dev/null; }
  T="$NDK/toolchains/llvm/prebuilt/linux-x86_64"
  clang --target=aarch64-linux-android31 --sysroot="$T/sysroot" -resource-dir="$T/lib/clang/18" --rtlib=compiler-rt --unwindlib=none \
    -fuse-ld=lld -O2 -Wall -Wextra -o "$OUT/q3s-supervisor" "$HERE/q3s-supervisor.c" -ldl
  echo "built $OUT/q3s-supervisor"
fi
if [ -n "$NDK" ]; then
  clang --target=aarch64-linux-android31 --sysroot="$T/sysroot" -resource-dir="$T/lib/clang/18" --rtlib=compiler-rt --unwindlib=none \
    -fuse-ld=lld -O2 -Wall -Wextra -o "$OUT/q3s-standins" "$HERE/q3s-standins.c" -lbinder_ndk -ldl
  echo "built $OUT/q3s-standins"
fi
if [ -n "$NDK" ]; then
  clang --target=aarch64-linux-android31 --sysroot="$T/sysroot" -resource-dir="$T/lib/clang/18" --rtlib=compiler-rt --unwindlib=none \
    -fuse-ld=lld -O2 -Wall -Wextra -I "$HERE/../include" -o "$OUT/q3s-trackbridge" "$HERE/q3s-trackbridge.c" -lbinder_ndk -ldl
  echo "built $OUT/q3s-trackbridge"
fi
if [ -n "$NDK" ]; then
  clang --target=aarch64-linux-android31 --sysroot="$T/sysroot" -resource-dir="$T/lib/clang/18" --rtlib=compiler-rt --unwindlib=none \
    -fuse-ld=lld -O2 -Wall -Wextra -o "$OUT/q3s-vrdevice" "$HERE/q3s-vrdevice.c" -lbinder_ndk -ldl
  echo "built $OUT/q3s-vrdevice"
fi
