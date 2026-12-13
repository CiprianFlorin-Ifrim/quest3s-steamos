#!/usr/bin/env bash
# Serve the SteamOS root file system to the headset over the USB Ethernet link, read only.
#
# The headset's init gives the host 10.42.0.2 over DHCP once its USB gadget is up. This script waits
# for that address, then runs qemu-nbd bound to it alone, so the image is not offered on any other
# network. The headset attaches the export "rootfs" with q3s.root=nbd:10.42.0.2:10809:rootfs.
#
# Usage: tools/serve-rootfs.sh <rootfs image>      (needs qemu-nbd: brew install qemu)
set -euo pipefail
IMAGE="${1:?usage: serve-rootfs.sh <rootfs image>}"
ADDR=10.42.0.2
PORT=10809
[ -f "$IMAGE" ] || { echo "no such image: $IMAGE" >&2; exit 1; }
command -v qemu-nbd >/dev/null || { echo "qemu-nbd not found (brew install qemu)" >&2; exit 1; }

echo "waiting for $ADDR on the headset's USB link..."
until ifconfig | grep -q "inet $ADDR "; do sleep 1; done
echo "serving $IMAGE read only on $ADDR:$PORT, export rootfs"
exec qemu-nbd --read-only --format=raw --persistent --shared=4 --bind="$ADDR" --port="$PORT" --export-name=rootfs "$IMAGE"
