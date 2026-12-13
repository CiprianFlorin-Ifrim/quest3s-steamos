#!/usr/bin/env bash
# Install the head tracking stack on the running headset (in RAM: the root's upper layer is tmpfs) and restart it:
# the Android base programs and supervisor.conf in /usr/lib/q3s/androidbase, driver_q3s in /usr/lib/q3s/steamvr/q3s
# (registered with vrpathreg), and the system units (q3s-android.slice and .service). The paths are the ones the
# boot image uses (initramfs/init). SteamVR is the Frame's own steamvr.service in steamos's session; it is
# stopped while the driver is replaced and started again if the session runs.
#
# Usage: tools/deploy-tracking.sh <base build dir> <driver build dir>
#   <base build dir>    the output of androidbase/build.sh (with NDK set)
#   <driver build dir>  the output of steamvr/driver_q3s/build.sh (it holds q3s/)
# Environment: Q3S_HOST (default root@10.42.0.1, the headset on the USB link)
set -euo pipefail
BASE="${1:?usage: deploy-tracking.sh <base build dir> <driver build dir>}"
DRIVER="${2:?usage: deploy-tracking.sh <base build dir> <driver build dir>}"
HERE="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${Q3S_HOST:-root@10.42.0.1}"
ssh_q3s() { ssh -o BatchMode=yes -o ConnectTimeout=8 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$HOST" "$@"; }

for f in q3s-lpmap q3s-androidbase q3s-supervisor q3s-standins q3s-vrdevice q3s-trackbridge; do
  [ -x "$BASE/$f" ] || { echo "missing $BASE/$f" >&2; exit 1; }
done
[ -f "$DRIVER/q3s/bin/linuxarm64/driver_q3s.so" ] || { echo "missing $DRIVER/q3s" >&2; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/androidbase/tools" "$STAGE/steamvr" "$STAGE/units"
cp "$BASE/q3s-lpmap" "$BASE/q3s-androidbase" "$STAGE/androidbase/"
cp "$BASE/q3s-supervisor" "$BASE/q3s-standins" "$BASE/q3s-vrdevice" "$BASE/q3s-trackbridge" "$STAGE/androidbase/tools/"
cp "$HERE/androidbase/q3s-tracking.conf" "$STAGE/androidbase/tools/supervisor.conf"
cp -R "$DRIVER/q3s" "$STAGE/steamvr/"
cp "$HERE/systemd/q3s-android.slice" "$HERE/systemd/q3s-android.service" "$STAGE/units/"

tar -C "$STAGE" -cf - . | ssh_q3s 'set -e
  U="systemctl --user -M steamos@"
  $U stop steamvr.service 2>/dev/null || true
  systemctl stop q3s-android.service 2>/dev/null || true
  rm -rf /tmp/q3s-deploy && mkdir /tmp/q3s-deploy && tar -C /tmp/q3s-deploy -xmf -
  rm -rf /usr/lib/q3s && mkdir -p /usr/lib/q3s
  cp -R /tmp/q3s-deploy/androidbase /tmp/q3s-deploy/steamvr /usr/lib/q3s/
  chown -R root:root /usr/lib/q3s && chmod -R go-w /usr/lib/q3s
  install -m 644 /tmp/q3s-deploy/units/q3s-android.slice /tmp/q3s-deploy/units/q3s-android.service /etc/systemd/system/
  # Our own SteamVR unit of before the Frame session, if an older deploy left it.
  $U disable --now q3s-steamvr.service 2>/dev/null || true
  rm -f /etc/systemd/user/q3s-steamvr.service
  rm -rf /tmp/q3s-deploy
  runuser -u steamos -- /opt/steamvr/bin/linuxarm64/vrpathreg adddriver /usr/lib/q3s/steamvr/q3s >/dev/null
  # Without a login session, steamos'"'"'s user manager (and with it SteamVR) runs only while it lingers.
  loginctl enable-linger steamos
  systemctl daemon-reload && $U daemon-reload
  systemctl enable --now q3s-android.service || echo "q3s-android.service did not start"
  if $U is-active -q gamescope-session.target; then $U start steamvr.service || echo "steamvr.service did not start"; fi
  systemctl --no-pager --lines=0 status q3s-android.service | head -3
  $U --no-pager --lines=0 status steamvr.service | head -3'
