#!/usr/bin/env bash
# Build the Quest 3S root image from the Steam Frame's SteamOS root image (rootfs/customize.sh).
#
# The Frame's image is the source and is never changed: it is copied, and the copy is mounted read-write in a
# privileged container on the build VM (btrfs and loop devices), customized, set read-only again (btrfs property, as
# SteamOS ships it) and renamed to <output image> only when every step passed. tools/serve-rootfs.sh serves it.
#
# Usage: tools/build-rootfs.sh <frame root image> <output image>
# Environment: Q3SGPU_TAR, Q3S_BASE, Q3S_DRIVER, Q3S_MODULES, Q3S_WPA as for rootfs/customize.sh. Every path must be on /Volumes/q3s-kernel,
# the volume the build VM can write (it sees /Users read only).
set -euo pipefail
FRAME="${1:?usage: build-rootfs.sh <frame root image> <output image>}"
OUT="${2:?usage: build-rootfs.sh <frame root image> <output image>}"
: "${Q3SGPU_TAR:?set Q3SGPU_TAR}" "${Q3S_BASE:?set Q3S_BASE}" "${Q3S_DRIVER:?set Q3S_DRIVER}" "${Q3S_MODULES:?set Q3S_MODULES}" "${Q3S_WPA:?set Q3S_WPA}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="$(git -C "$HERE" describe --always --dirty 2>/dev/null || echo unknown)"
for p in "$FRAME" "$OUT" "$Q3SGPU_TAR" "$Q3S_BASE" "$Q3S_DRIVER" "$Q3S_MODULES" "$Q3S_WPA"; do
  case "$p" in /Volumes/q3s-kernel/*) ;; *) echo "not on /Volumes/q3s-kernel: $p" >&2; exit 1 ;; esac
done
[ -f "$FRAME" ] || { echo "no such image: $FRAME" >&2; exit 1; }
TMP="$OUT.building"
rm -f "$TMP"
cp "$FRAME" "$TMP"
docker --context colima-q3s-build run --rm --privileged -v /Volumes/q3s-kernel:/Volumes/q3s-kernel -v "$HERE":/src:ro \
  -e Q3SGPU_TAR="$Q3SGPU_TAR" -e Q3S_BASE="$Q3S_BASE" -e Q3S_DRIVER="$Q3S_DRIVER" -e Q3S_MODULES="$Q3S_MODULES" -e Q3S_WPA="$Q3S_WPA" -e Q3S_VERSION="$VERSION" \
  -e IMG="$TMP" ubuntu:24.04 bash -c '
  set -euo pipefail
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null && apt-get install -y -qq btrfs-progs gcc libc6-dev zlib1g-dev pkg-config libpipewire-0.3-dev >/dev/null
  L=$(losetup -f --show "$IMG")
  trap "umount /mnt/r 2>/dev/null; losetup -d $L" EXIT
  mkdir -p /mnt/r && mount -t btrfs "$L" /mnt/r
  btrfs property set -ts /mnt/r ro false
  bash /src/rootfs/customize.sh /mnt/r
  btrfs property set -ts /mnt/r ro true
  sync
  df -h /mnt/r | tail -1'
mv "$TMP" "$OUT"
echo "built $OUT from $(basename "$FRAME") (quest3s-steamos $VERSION)"
