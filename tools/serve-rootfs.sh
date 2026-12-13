#!/usr/bin/env bash
# Serve the SteamOS root file system to the headset over the USB Ethernet link, read only.
#
# The headset's init gives the host 10.42.0.2 over DHCP once its USB gadget is up. This script waits
# for that address, then runs qemu-nbd bound to it alone, so the image is not offered on any other
# network. The headset attaches the export "rootfs" with q3s.root=nbd:10.42.0.2:10809:rootfs.
#
# A headset reset (sysrq, power loss) never closes its TCP connection, and the server takes only a few clients, so
# stale ones would fill it. The server runs only while the headset's link is up: when 10.42.0.2 goes away it is
# stopped, and the next link brings a fresh one. Keep this running across headset reboots.
#
# Usage: tools/serve-rootfs.sh <rootfs image>      (needs qemu-nbd: brew install qemu)
set -euo pipefail
IMAGE="${1:?usage: serve-rootfs.sh <rootfs image>}"
ADDR=10.42.0.2
PORT=10809
[ -f "$IMAGE" ] || { echo "no such image: $IMAGE" >&2; exit 1; }
command -v qemu-nbd >/dev/null || { echo "qemu-nbd not found (brew install qemu)" >&2; exit 1; }
link_up() { ifconfig | grep -q "inet $ADDR "; }
PID=
trap '[ -n "$PID" ] && kill "$PID" 2>/dev/null; wait 2>/dev/null; exit 0' INT TERM

while true; do
  echo "$(date '+%F %T') waiting for $ADDR on the headset's USB link..."
  until link_up; do sleep 1; done
  echo "$(date '+%F %T') serving $IMAGE read only on $ADDR:$PORT, export rootfs"
  qemu-nbd --read-only --format=raw --persistent --shared=4 --bind="$ADDR" --port="$PORT" --export-name=rootfs "$IMAGE" &
  PID=$!
  while link_up && kill -0 "$PID" 2>/dev/null; do sleep 1; done
  kill "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
  PID=
  echo "$(date '+%F %T') link down or server ended: server stopped"
done
