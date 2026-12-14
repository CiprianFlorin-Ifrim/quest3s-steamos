#!/usr/bin/env bash
# Build the SteamVR driver package driver_q3s for SteamOS on the Quest 3S (arm64).
# Runs in ubuntu:24.04 arm64 (glibc 2.39, as SteamOS 0.3.0) with the whole repository mounted (the driver includes
# ../../include/q3s_headregion.h). The OpenVR driver header (BSD licence) is fetched from Valve's OpenVR SDK at
# OPENVR_TAG, the newest SDK not newer than the image's SteamVR 2.17.10.
# Usage: build.sh <output dir>     (writes <output dir>/q3s, the driver folder that SteamVR loads)
set -euo pipefail
OPENVR_TAG=v2.15.6
OUT="${1:?usage: build.sh <output dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
export DEBIAN_FRONTEND=noninteractive

command -v g++ >/dev/null && command -v curl >/dev/null || {
  apt-get update -qq && apt-get install -y -qq g++ curl ca-certificates >/dev/null
}
INC="$OUT/include"
mkdir -p "$INC"
[ -f "$INC/openvr_driver.h" ] || curl -fsSL -o "$INC/openvr_driver.h" \
  "https://raw.githubusercontent.com/ValveSoftware/openvr/$OPENVR_TAG/headers/openvr_driver.h"

PKG="$OUT/q3s"
mkdir -p "$PKG/bin/linuxarm64" "$PKG/resources/settings"
cp "$HERE/driver.vrdrivermanifest" "$PKG/"
cp "$HERE/resources/settings/default.vrsettings" "$PKG/resources/settings/"
cp "$HERE/resources/q3s_additional.vrsettings" "$PKG/resources/"
mkdir -p "$PKG/resources/input"
cp "$HERE"/resources/input/*.json "$PKG/resources/input/"
g++ -std=c++17 -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -isystem "$INC" -I "$HERE/../../include" -pthread \
  -Wl,--version-script="$HERE/src/exports.map" -Wl,-z,defs \
  -o "$PKG/bin/linuxarm64/driver_q3s.so" "$HERE/src/driver_q3s.cpp"
echo "built $PKG/bin/linuxarm64/driver_q3s.so"
objdump -T "$PKG/bin/linuxarm64/driver_q3s.so" | grep -E "HmdDriverFactory|GLIBC_2\.[0-9]+" | grep -o "HmdDriverFactory\|GLIBC_2\.[0-9]*\|GLIBCXX_[0-9.]*" | sort -uV | tail -4
