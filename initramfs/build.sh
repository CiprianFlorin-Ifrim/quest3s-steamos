#!/usr/bin/env bash
# Build the boot ramdisk (uncompressed newc cpio) for the minimal init.
# Runs inside the image from docker/kernel-build. Usage: build.sh <output.cpio>
set -euo pipefail
OUT="${1:?usage: build.sh <output.cpio>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
command -v busybox >/dev/null || { apt-get update -qq && apt-get install -y -qq busybox-static >/dev/null; }
ROOT="$(mktemp -d)"
mkdir -p "$ROOT"/{bin,dev,proc,sys,tmp,run,etc,var/lib/misc}
cp "$(command -v busybox)" "$ROOT/bin/busybox"
cp "$HERE/init" "$ROOT/init"
gcc -O2 -Wall -Wextra -static -o "$ROOT/bin/q3s-nbd" "$HERE/q3s-nbd.c"
gcc -O2 -Wall -Wextra -static -o "$ROOT/bin/q3s-kms" "$HERE/q3s-kms.c"
# Qualcomm's protection domain mapper (servreg locator), the open-source one from linux-msm with its QRTR library, at
# fixed commits. The ADSP looks it up while it boots: without it the ADSP's audio framework never starts (task 16).
# Linux 6.11 and later have it in the kernel; Meta's 5.10 runs Qualcomm's own in Android's userspace.
PD_MAPPER_COMMIT=5ecd2fe926aca7abfe40724177f63b942cff3947
QRTR_COMMIT=29e36ae164389580a0f8ea7a7fdb728140ae978d
command -v git >/dev/null && [ -f /usr/include/lzma.h ] || { apt-get update -qq && apt-get install -y -qq git ca-certificates liblzma-dev >/dev/null; }
SRC="$(mktemp -d)"
git -C "$SRC" clone -q https://github.com/linux-msm/pd-mapper.git
git -C "$SRC" clone -q https://github.com/linux-msm/qrtr.git
git -C "$SRC/pd-mapper" checkout -q "$PD_MAPPER_COMMIT"
git -C "$SRC/qrtr" checkout -q "$QRTR_COMMIT"
gcc -O2 -static -I"$SRC/qrtr/include" -o "$ROOT/bin/pd-mapper" \
  "$SRC"/pd-mapper/{pd-mapper,assoc,json,servreg_loc,lzma_decomp}.c "$SRC"/qrtr/lib/{qrtr,qmi,logging}.c -llzma
# Optional: AUTHORIZED_KEYS=<public key file> enables SSH as root on the USB link in SteamOS.
if [ -n "${AUTHORIZED_KEYS:-}" ]; then cp "$AUTHORIZED_KEYS" "$ROOT/etc/q3s-authorized_keys"; fi
# Optional: BOOTLOGO=<file.xrgb.gz> (tools/bootlogo/build.sh) shows the boot logo (task 36).
if [ -n "${BOOTLOGO:-}" ]; then cp "$BOOTLOGO" "$ROOT/bootlogo.xrgb.gz"; fi
# Optional: SENSORLOCK_KO=<q3s-sensorlock.ko> (kernel/q3s-sensorlock, built against the boot kernel) replaces Meta's
# sensor lock driver, so the audio codec and the sound card can probe (task 16.2).
if [ -n "${SENSORLOCK_KO:-}" ]; then mkdir -p "$ROOT/lib/q3s" && cp "$SENSORLOCK_KO" "$ROOT/lib/q3s/q3s-sensorlock.ko"; fi
chmod 755 "$ROOT/init" "$ROOT/bin/busybox"
mknod -m 600 "$ROOT/dev/console" c 5 1
mknod -m 666 "$ROOT/dev/null" c 1 3
(cd "$ROOT" && find . | sort | cpio -o -H newc --owner=0:0 --quiet) > "$OUT"
echo "wrote $OUT ($(stat -c %s "$OUT") bytes), busybox $("$ROOT/bin/busybox" | head -1)"
