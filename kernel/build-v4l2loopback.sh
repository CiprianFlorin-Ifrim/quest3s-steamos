#!/usr/bin/env bash
# Build the v4l2loopback module for the Quest 3S kernel (5.10.205-01655-g5c5a360e9c21).
#
# The Steam Frame image loads v4l2loopback at boot (steamvr-v4l2loopback.service: /dev/video99, label
# "SteamVR", exclusive_caps=1). SteamVR's v4l2cam (steamvr-v4l2cam.service, wanted by gamescope-session.target)
# writes the headset mirror view to that device, so other programs can use the headset view as a camera.
# The module is not part of the kernel tree, so it is built here from the upstream release.
#
# Inputs (environment variables):
#   KERNEL_SRC   the kernel checkout that kernel/build-v71.sh used
#   KERNEL_OUT   the OUT_DIR of that build (it must hold vmlinux.symvers, modules.builtin and .config)
#   MODULE_SRC   checkout of https://github.com/umlaeute/v4l2loopback at tag v0.13.2
#   OUT_DIR      folder for the result: lib/modules/<kernelrelease>/ with extra/v4l2loopback.ko and the kernel's
#                modules.builtin and modules.builtin.modinfo (rootfs/customize.sh installs it as Q3S_MODULES)
#
# It runs inside the image from docker/kernel-build (clang 12, native arm64), the same toolchain as the kernel.
# The kernel uses CFI and ThinLTO; the module must be built with the same compiler for both to match.
set -euo pipefail

: "${KERNEL_SRC:?set KERNEL_SRC}" "${KERNEL_OUT:?set KERNEL_OUT}" "${MODULE_SRC:?set MODULE_SRC}" "${OUT_DIR:?set OUT_DIR}"

# Version: the Frame's module is a Valve build of a 2023 development snapshot (the base of v0.13.0). v4l2cam opens
# the device, sets the format, calls VIDIOC_STREAMON and then write()s frames. In that generation STREAMON on the
# output side allocates the buffers itself. From v0.14 on, STREAMON needs a VIDIOC_REQBUFS first and fails with
# EINVAL for v4l2cam ("cannot start video output"). v0.13.2 is the latest release with the earlier behaviour.
# v0.13.2 (annotated tag c80e60989f30d82718f0cbf24ed4db890d4ad27a).
PINNED_COMMIT=2d44c2f3a33844dfd9928dc536288283289bbc34
commit=$(git -c safe.directory="*" -C "$MODULE_SRC" rev-parse HEAD)
if [ "$commit" != "$PINNED_COMMIT" ]; then
    echo "MODULE_SRC is at $commit, expected $PINNED_COMMIT (v0.13.2)" >&2
    exit 1
fi
if ! git -c safe.directory="*" -C "$MODULE_SRC" diff --quiet HEAD; then
    echo "MODULE_SRC has local changes" >&2
    exit 1
fi

for f in vmlinux.symvers modules.builtin modules.builtin.modinfo .config; do
    [ -e "$KERNEL_OUT/$f" ] || { echo "KERNEL_OUT has no $f (build the kernel first)" >&2; exit 1; }
done

MAKE_ARGS=(-C "$KERNEL_SRC" O="$KERNEL_OUT" ARCH=arm64 LLVM=1 LLVM_IAS=1 REAL_CC=clang LOCALVERSION=)
release=$(make -s "${MAKE_ARGS[@]}" kernelrelease)
echo "kernelrelease: $release"

# build-v71.sh builds only Image and dtbs. modules_prepare adds what an external module build needs
# (scripts/module.lds and the module scripts) to KERNEL_OUT; it does not change the Image.
make -s "${MAKE_ARGS[@]}" modules_prepare

# Build in a copy, so the checkout stays clean, and apply the fixes in kernel/v4l2loopback-patches to it.
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -a "$MODULE_SRC"/. "$work"/
for patch in "$(dirname "$0")"/v4l2loopback-patches/*.patch; do
    git -c safe.directory="*" -C "$work" apply "$patch"
    echo "patch applied: ${patch##*/}"
done

# vmlinux.symvers gives modpost the CRC of every symbol the kernel exports (CONFIG_MODVERSIONS).
make "${MAKE_ARGS[@]}" M="$work" KBUILD_EXTRA_SYMBOLS="$KERNEL_OUT/vmlinux.symvers" -j"$(nproc)" modules

ko="$work/v4l2loopback.ko"
modinfo "$ko"
vermagic=$(modinfo -F vermagic "$ko")
case "$vermagic" in
    "$release "*) ;;
    *) echo "vermagic '$vermagic' does not start with '$release'" >&2; exit 1 ;;
esac

# Every symbol the module uses must exist in the kernel with the same CRC, or the module will not load.
python3 "$(dirname "$0")/check_module_crcs.py" "$KERNEL_OUT/vmlinux.symvers" "$work"

dest="$OUT_DIR/lib/modules/$release"
mkdir -p "$dest/extra"
install -m 0644 "$ko" "$dest/extra/v4l2loopback.ko"
# The list of built-in drivers lets modprobe treat them as present; depmod runs in the image (rootfs/customize.sh).
install -m 0644 "$KERNEL_OUT/modules.builtin" "$KERNEL_OUT/modules.builtin.modinfo" "$dest/"
: > "$dest/modules.order"
ls -lR "$dest"
