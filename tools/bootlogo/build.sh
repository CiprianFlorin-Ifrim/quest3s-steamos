#!/usr/bin/env bash
# Make the boot logo for the ramdisk: the Steam Frame's logo over its background (from the Frame's root image, package
# deckard-boot-images; Valve's images are never committed), pre-distorted for the Quest 3S panel by bootlogo.cpp.
# Runs on the Mac and uses a privileged container on the build VM (loop mount of the btrfs image). Every path must be
# on /Volumes/q3s-kernel, the volume the build VM can write.
# Usage: tools/bootlogo/build.sh <frame root image> <output .xrgb.gz>
set -euo pipefail
FRAME="${1:?usage: build.sh <frame root image> <output .xrgb.gz>}"
OUT="${2:?usage: build.sh <frame root image> <output .xrgb.gz>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$HERE/../.." && pwd)"
for p in "$FRAME" "$OUT"; do
  case "$p" in /Volumes/q3s-kernel/*) ;; *) echo "not on /Volumes/q3s-kernel: $p" >&2; exit 1 ;; esac
done
[ -f "$FRAME" ] || { echo "no such image: $FRAME" >&2; exit 1; }
OUTDIR="$(dirname "$OUT")"
mkdir -p "$OUTDIR"
docker --context colima-q3s-build run --rm --privileged --platform linux/arm64 -v /Volumes/q3s-kernel:/Volumes/q3s-kernel \
  -v "$REPO":/src:ro -e FRAME="$FRAME" -e OUT="$OUT" ubuntu:24.04 bash -c '
  set -euo pipefail
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null && apt-get install -y -qq g++ python3-pil btrfs-progs >/dev/null
  W=$(mktemp -d)
  L=$(losetup -r -f --show "$FRAME")
  trap "umount $W/m 2>/dev/null; losetup -d $L" EXIT
  mkdir -p $W/m && mount -t btrfs -o ro "$L" $W/m
  cp $W/m/usr/lib/deckard-boot-images/images/bg.png $W/m/usr/lib/deckard-boot-images/images/logo.png $W/
  umount $W/m
  # The logo over the background, as vrcalib /over does.
  python3 -c "
from PIL import Image
import sys
bg = Image.open(sys.argv[1]).convert(\"RGBA\")
logo = Image.open(sys.argv[2]).convert(\"RGBA\")
c = Image.alpha_composite(bg, logo)
open(sys.argv[3], \"wb\").write(c.tobytes())
print(\"composed %dx%d\" % c.size)
" $W/bg.png $W/logo.png $W/composed.rgba
  SIZE=$(python3 -c "from PIL import Image; import sys; print(*Image.open(sys.argv[1]).size)" $W/bg.png)
  g++ -std=c++17 -O2 -Wall -Wextra -I /src/steamvr/driver_q3s/src -o $W/bootlogo /src/tools/bootlogo/bootlogo.cpp
  $W/bootlogo $W/composed.rgba $SIZE $W/bootlogo.xrgb
  gzip -9 -c $W/bootlogo.xrgb > "$OUT"
  python3 -c "
from PIL import Image
import sys
raw = open(sys.argv[1], \"rb\").read()
Image.frombytes(\"RGBX\", (1920, 3664), raw, \"raw\", \"BGRX\").convert(\"RGB\").save(sys.argv[2])
" $W/bootlogo.xrgb "${OUT%.xrgb.gz}-preview.png"
  echo "wrote $OUT ($(stat -c %s "$OUT") bytes) and ${OUT%.xrgb.gz}-preview.png"'
