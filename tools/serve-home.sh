#!/usr/bin/env bash
# Serve the writable SteamOS home (tools/make-home-image.sh) to the headset over the USB Ethernet link.
#
# Like serve-rootfs.sh, it waits for the headset's DHCP lease (10.42.0.2 on the Mac) and binds qemu-nbd to that
# address alone, so the home is not offered on any other network. The server passes the headset's flushes to the file.
# The init attaches it with q3s.home=nbd:10.42.0.2:10810:home.
#
# Two connections are allowed, not one: when the link drops without the Mac's interface going away (the headset's
# address removed, 2026-12-15), the server keeps the dead connection (it sends nothing, so nothing times out), and
# the headset's reconnect (q3s-nbd --watch, task 38.6) must get in beside it. The headset holds one live connection to
# the home at any time, so two active writers cannot happen.
#
# A headset reset (sysrq, power loss) never closes the TCP connection, so the server would keep the old client and
# refuse the next boot. So the server runs only while the headset's link is up: when 10.42.0.2 goes away the server
# is stopped (it flushes the file), and the next link brings a fresh one. Keep this running across headset reboots.
#
# Usage: tools/serve-home.sh <image>      (needs qemu-nbd: brew install qemu)
set -euo pipefail
IMAGE="${1:?usage: serve-home.sh <image>}"
ADDR=10.42.0.2
PORT=10810
[ -f "$IMAGE" ] || { echo "no such image: $IMAGE (make it with tools/make-home-image.sh)" >&2; exit 1; }
command -v qemu-nbd >/dev/null || { echo "qemu-nbd not found (brew install qemu)" >&2; exit 1; }
link_up() { ifconfig | grep -q "inet $ADDR "; }
PID=
trap '[ -n "$PID" ] && kill "$PID" 2>/dev/null; wait 2>/dev/null; exit 0' INT TERM

while true; do
  echo "$(date '+%F %T') waiting for $ADDR on the headset's USB link..."
  until link_up; do sleep 1; done
  echo "$(date '+%F %T') serving $IMAGE read-write on $ADDR:$PORT, export home"
  qemu-nbd --format=raw --persistent --shared=2 --discard=unmap --bind="$ADDR" --port="$PORT" --export-name=home "$IMAGE" &
  PID=$!
  while link_up && kill -0 "$PID" 2>/dev/null; do sleep 1; done
  kill "$PID" 2>/dev/null || true
  wait "$PID" 2>/dev/null || true
  PID=
  echo "$(date '+%F %T') link down or server ended: server stopped"
done
