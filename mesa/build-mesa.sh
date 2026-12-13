#!/usr/bin/env bash
# Build Mesa for SteamOS on the Quest 3S: the Steam Frame's set of Mesa drivers (package
# deckard-mesa-linux-aarch64: Turnip for Vulkan, zink for OpenGL, EGL, GLX and GBM through glvnd, the
# vram-report-limit layer), with Turnip's KGSL kernel backend added and the patches in patches/.
#
# The Frame ships Mesa 26.3.0-devel at commit 8aa73b4b19, which is not public. MESA_COMMIT is upstream
# main on 2026-09-01, the build date of the Frame's package.
#
# Runs in ubuntu:24.04 arm64, which has glibc 2.39 like SteamOS 0.3.0.
# Usage: build-mesa.sh <work dir>    (source in <work dir>/src, build in <work dir>/build, install in <work dir>/stage)
set -euo pipefail
MESA_COMMIT=c8a05106a19e3873064fea9986df9fd34ec7d0c4
WORK="${1:?usage: build-mesa.sh <work dir>}"
HERE="$(cd "$(dirname "$0")" && pwd)"
export DEBIAN_FRONTEND=noninteractive

apt-get update -qq
apt-get install -y -qq build-essential git pkg-config ninja-build python3-venv python3-mako python3-yaml \
  python3-packaging python3-ply bison flex glslang-tools libdrm-dev libexpat1-dev zlib1g-dev libzstd-dev \
  libelf-dev libx11-dev libxext-dev libxfixes-dev libxcb-glx0-dev libxcb-shm0-dev libx11-xcb-dev \
  libxcb-dri2-0-dev libxcb-dri3-dev libxcb-present-dev libxcb-sync-dev libxcb-randr0-dev libxcb-xfixes0-dev \
  libxcb-keysyms1-dev libxshmfence-dev libxxf86vm-dev libxrandr-dev libwayland-dev libwayland-egl-backend-dev \
  wayland-protocols libglvnd-dev libdisplay-info-dev >/dev/null
python3 -m venv --system-site-packages /opt/venv
/opt/venv/bin/pip install -q meson
export PATH=/opt/venv/bin:$PATH

if [ ! -d "$WORK/src/.git" ]; then
  git init -q "$WORK/src"
  git -C "$WORK/src" fetch -q --depth 1 https://gitlab.freedesktop.org/mesa/mesa.git "$MESA_COMMIT"
  git -C "$WORK/src" checkout -q FETCH_HEAD
  git -C "$WORK/src" -c user.name=build -c user.email=build@localhost am -q "$HERE"/patches/*.patch
fi
echo "mesa $(cat "$WORK/src/VERSION"), base $MESA_COMMIT, patches: $(ls "$HERE"/patches | tr '\n' ' ')"

# Ubuntu 24.04 has wayland-protocols 1.34; this Mesa needs 1.41, so meson takes it from its wrap.
[ -f "$WORK/build/build.ninja" ] || meson setup "$WORK/build" "$WORK/src" \
  --prefix=/usr --libdir=lib -Dbuildtype=release \
  -Dplatforms=x11,wayland -Dvulkan-drivers=freedreno -Dfreedreno-kmds=msm,kgsl -Dgallium-drivers=zink \
  -Dvulkan-layers=vram-report-limit -Dglx=dri -Degl=enabled -Dgbm=enabled -Dglvnd=enabled \
  -Dgles1=disabled -Dgles2=enabled -Dllvm=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dzstd=enabled \
  -Ddisplay-info=enabled --force-fallback-for=wayland-protocols
ninja -C "$WORK/build"
rm -rf "${WORK:?}/stage"
DESTDIR="$WORK/stage" ninja -C "$WORK/build" install >/dev/null
objdump -T "$WORK/stage/usr/lib/libvulkan_freedreno.so" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -1
