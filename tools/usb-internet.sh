#!/usr/bin/env bash
# Share the Mac's internet connection with the headset over the USB Ethernet link (task 34).
#
# Mac (needs sudo; nothing is written to disk, and a reboot of the Mac also removes it):
#   - IPv4 forwarding on (sysctl net.inet.ip.forwarding=1);
#   - one NAT rule in its own pf anchor, com.apple/q3s, which /etc/pf.conf already evaluates ("nat-anchor
#     com.apple/*"): traffic from the link (10.42.0.0/24) leaves through the Mac's current internet interface;
#   - pf enabled with a reference (pfctl -E), released again by "off", so pf's state is as before.
# Headset (over SSH): a default route through the Mac (10.42.0.2) on usb0, with metric 1024, so that Wi-Fi
# (NetworkManager, metric 600) wins once it is up. DNS is SteamOS's own (systemd-resolved and its fallback
# servers), and systemd-timesyncd sets the clock once NTP is reachable.
#
# Usage: tools/usb-internet.sh on|off|status      Environment: Q3S_HOST (default root@10.42.0.1)
set -euo pipefail
ACTION="${1:?usage: usb-internet.sh on|off|status}"
HOST="${Q3S_HOST:-root@10.42.0.1}"
LINK=10.42.0.0/24
MAC_ADDR=10.42.0.2
ANCHOR=com.apple/q3s
TOKEN_FILE="${TMPDIR:-/tmp}/q3s-usb-internet.pftoken"
ssh_q3s() { ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$HOST" "$@"; }

case "$ACTION" in
on)
  UPLINK="$(route -n get default 2>/dev/null | awk '/interface:/ {print $2}')"
  [ -n "$UPLINK" ] || { echo "the Mac has no default route" >&2; exit 1; }
  ifconfig | grep -q "inet $MAC_ADDR " || { echo "the USB link to the headset is not up ($MAC_ADDR missing)" >&2; exit 1; }
  echo "sharing $UPLINK with the headset (sudo needed for forwarding and the pf anchor $ANCHOR)"
  sudo sysctl -w net.inet.ip.forwarding=1 >/dev/null
  echo "nat on $UPLINK inet from $LINK to any -> ($UPLINK)" | sudo pfctl -q -a "$ANCHOR" -f -
  if [ ! -s "$TOKEN_FILE" ]; then
    sudo pfctl -E 2>&1 | awk '/Token/ {print $NF}' > "$TOKEN_FILE"
  fi
  ssh_q3s "ip route replace default via $MAC_ADDR dev usb0 metric 1024"
  echo "headset: default route via $MAC_ADDR"
  ;;
off)
  ssh_q3s "ip route del default via $MAC_ADDR dev usb0 2>/dev/null || true" || echo "headset not reachable; its route goes at its next boot"
  sudo pfctl -q -a "$ANCHOR" -F all 2>/dev/null || true
  if [ -s "$TOKEN_FILE" ]; then
    sudo pfctl -q -X "$(cat "$TOKEN_FILE")" 2>/dev/null || true
    rm -f "$TOKEN_FILE"
  fi
  sudo sysctl -w net.inet.ip.forwarding=0 >/dev/null
  echo "sharing off"
  ;;
status)
  sysctl net.inet.ip.forwarding
  sudo pfctl -a "$ANCHOR" -s nat 2>/dev/null || true
  ssh_q3s "ip route show default; timedatectl show -p NTPSynchronized; getent hosts steampowered.com || echo 'no DNS answer'"
  ;;
*)
  echo "usage: usb-internet.sh on|off|status" >&2; exit 1 ;;
esac
