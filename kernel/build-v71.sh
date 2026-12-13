#!/usr/bin/env bash
# Build the Quest 3S (panther) kernel that matches Horizon OS v71 (5.10.205-01655-g5c5a360e9c21).
#
# Inputs (environment variables):
#   KERNEL_SRC   checkout of facebookincubator/oculus-linux-kernel at commit 634b1fc4f0
#                (build 39310.8350.610), on a case-sensitive file system
#   OUT_DIR      empty output folder
#   BASE_CONFIG  the running kernel's config, read from /proc/config.gz on the headset
#   EXTRA_CONFIG optional config fragment merged on top, such as kernel/steamos-1.config
#
# The patches in kernel/patches must be applied to KERNEL_SRC first (git am kernel/patches/*.patch); the
# script checks each one and stops if one is missing. It does not change KERNEL_SRC itself.
#
# It runs inside the image from docker/kernel-build (clang 12, native arm64).
set -euo pipefail

: "${KERNEL_SRC:?set KERNEL_SRC}" "${OUT_DIR:?set OUT_DIR}" "${BASE_CONFIG:?set BASE_CONFIG}"

PATCH_DIR="$(cd "$(dirname "$0")" && pwd)/patches"
for patch in "$PATCH_DIR"/*.patch; do
    [ -e "$patch" ] || continue
    if ! git -c safe.directory="*" -C "$KERNEL_SRC" apply --reverse --check "$patch" 2>/dev/null; then
        echo "not applied to KERNEL_SRC: ${patch##*/} (run git am on it first)" >&2
        exit 1
    fi
    echo "patch applied: ${patch##*/}"
done

# Meta's Makefile sets CC from REAL_CC. LOCALVERSION= (empty) stops a "+" suffix on the release string.
MAKE_ARGS=(O="$OUT_DIR" ARCH=arm64 LLVM=1 LLVM_IAS=1 REAL_CC=clang LOCALVERSION=)

mkdir -p "$OUT_DIR"
cp "$BASE_CONFIG" "$OUT_DIR/.config"
cd "$KERNEL_SRC"

# BTF needs pahole, and debug info does not change the symbol CRCs that vendor modules check.
# The fixed version string matches the release string of the v71 kernel.
scripts/config --file "$OUT_DIR/.config" \
    -d DEBUG_INFO_BTF -d DEBUG_INFO -d LOCALVERSION_AUTO \
    --set-str LOCALVERSION "-01655-g5c5a360e9c21"

if [ -n "${EXTRA_CONFIG:-}" ]; then
    scripts/kconfig/merge_config.sh -m -O "$OUT_DIR" "$OUT_DIR/.config" "$EXTRA_CONFIG"
fi
make -s "${MAKE_ARGS[@]}" olddefconfig
echo "kernelrelease: $(make -s "${MAKE_ARGS[@]}" kernelrelease)"
make "${MAKE_ARGS[@]}" -j"$(nproc)" Image dtbs
ls -l "$OUT_DIR/arch/arm64/boot/Image" "$OUT_DIR/arch/arm64/boot/dts/oculus/panther/panther.dtb"
