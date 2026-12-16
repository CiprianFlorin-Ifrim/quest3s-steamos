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

command -v g++ >/dev/null && command -v curl >/dev/null && [ -f /usr/include/vulkan/vulkan.h ] && [ -f /usr/include/cairo/cairo.h ] || {
  apt-get update -qq && apt-get install -y -qq g++ curl ca-certificates libvulkan-dev libcairo2-dev >/dev/null
}
INC="$OUT/include"
mkdir -p "$INC"
for h in openvr_driver.h openvr.h; do
  [ -f "$INC/$h" ] || curl -fsSL -o "$INC/$h" "https://raw.githubusercontent.com/ValveSoftware/openvr/$OPENVR_TAG/headers/$h"
done

PKG="$OUT/q3s"
mkdir -p "$PKG/bin/linuxarm64" "$PKG/resources/settings"
cp "$HERE/driver.vrdrivermanifest" "$PKG/"
cp "$HERE/resources/settings/default.vrsettings" "$PKG/resources/settings/"
cp "$HERE/resources/q3s_additional.vrsettings" "$PKG/resources/"
# SteamVR's background (q3s_additional.vrsettings: steamvr/background): black instead of the Frame's light blue dome, as Horizon's black behind its prompt (the user, 2026-12-16). A 16x16 black PNG, written here so that the repository holds no image file.
mkdir -p "$PKG/resources/backgrounds"
printf '%s' 'iVBORw0KGgoAAAANSUhEUgAAABAAAAAQCAIAAACQkWg2AAAAEElEQVR42mNgGAWjYBTAAAADEAAB1y2EYwAAAABJRU5ErkJggg==' | base64 -d > "$PKG/resources/backgrounds/black.png"
mkdir -p "$PKG/resources/input"
cp "$HERE"/resources/input/*.json "$PKG/resources/input/"
g++ -std=c++17 -O2 -Wall -Wextra -fPIC -shared -fvisibility=hidden -isystem "$INC" -I "$HERE/../../include" -pthread \
  -Wl,--version-script="$HERE/src/exports.map" -Wl,-z,defs \
  -o "$PKG/bin/linuxarm64/driver_q3s.so" "$HERE/src/driver_q3s.cpp"
echo "built $PKG/bin/linuxarm64/driver_q3s.so"
# q3s-notify (tools/q3s-notify.cpp): SteamVR notifications for our services (the screenshot service); it opens SteamVR's
# own libopenvr_api.so at run time.
g++ -std=c++17 -O2 -Wall -Wextra -isystem "$INC" -o "$PKG/bin/linuxarm64/q3s-notify" "$HERE/tools/q3s-notify.cpp" -ldl
echo "built $PKG/bin/linuxarm64/q3s-notify"
# q3s-passthrough (tools/q3s-passthrough.cpp): the room view's camera frames, in place of the Frame's XRService
# (docs/design/prd-49-passthrough.md); SteamVR's libopenvr_api.so is opened at run time, Vulkan is the system's.
g++ -std=c++17 -O2 -Wall -Wextra -isystem "$INC" -I "$HERE/../../include" -I "$HERE/tools" \
  -o "$PKG/bin/linuxarm64/q3s-passthrough" "$HERE/tools/q3s-passthrough.cpp" -ldl -lvulkan
echo "built $PKG/bin/linuxarm64/q3s-passthrough"
# q3s-charge-notify (tools/q3s-charge-notify.cpp): a SteamVR notification when a charger is plugged in and when its tier
# changes (task 50.2.3); SteamVR's libopenvr_api.so is opened at run time.
g++ -std=c++17 -O2 -Wall -Wextra -isystem "$INC" -o "$PKG/bin/linuxarm64/q3s-charge-notify" "$HERE/tools/q3s-charge-notify.cpp" -ldl
echo "built $PKG/bin/linuxarm64/q3s-charge-notify"
# q3s-sensorlock-prompt (tools/q3s-sensorlock-prompt.cpp): Horizon's "press the power button" prompt while Meta's sensor
# lock is engaged (task 16.4.4); SteamVR's libopenvr_api.so is opened at run time, cairo is SteamOS's.
g++ -std=c++17 -O2 -Wall -Wextra -isystem "$INC" -o "$PKG/bin/linuxarm64/q3s-sensorlock-prompt" "$HERE/tools/q3s-sensorlock-prompt.cpp" -ldl -lcairo
echo "built $PKG/bin/linuxarm64/q3s-sensorlock-prompt"
objdump -T "$PKG/bin/linuxarm64/driver_q3s.so" | grep -E "HmdDriverFactory|GLIBC_2\.[0-9]+" | grep -o "HmdDriverFactory\|GLIBC_2\.[0-9]*\|GLIBCXX_[0-9.]*" | sort -uV | tail -4
