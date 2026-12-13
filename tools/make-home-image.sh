#!/usr/bin/env bash
# Make the writable home for SteamOS on the headset: a sparse ext4 image file on the Mac, which
# tools/serve-home.sh serves over the USB link and the init mounts at /home (docs/design/prd-30-frame-session.md).
# Only the blocks that are written take space on the Mac. Delete the file to undo.
#
# Usage: tools/make-home-image.sh <image> [size]      (size default 64G; needs docker, context colima-q3s-build)
# The image must be on a volume that the build VM can write: here /Volumes/q3s-kernel (it sees /Users read only).
set -euo pipefail
IMAGE="${1:?usage: make-home-image.sh <image> [size]}"
SIZE="${2:-64G}"
[ -e "$IMAGE" ] && { echo "exists, not touched: $IMAGE" >&2; exit 1; }
mkdir -p "$(dirname "$IMAGE")"
truncate -s "$SIZE" "$IMAGE"
DIR="$(cd "$(dirname "$IMAGE")" && pwd)"
docker --context colima-q3s-build run --rm -v "$DIR":/img ubuntu:24.04 sh -c '
  apt-get update -qq >/dev/null && apt-get install -y -qq e2fsprogs >/dev/null
  mkfs.ext4 -q -L q3s-home -m 0 -E lazy_itable_init=1,lazy_journal_init=1 "/img/$1"' sh "$(basename "$IMAGE")"
echo "made $IMAGE ($SIZE, ext4, label q3s-home); on the Mac it takes $(du -h "$IMAGE" | cut -f1)"
