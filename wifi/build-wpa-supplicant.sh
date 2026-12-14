#!/usr/bin/env bash
# Build wpa_supplicant 2.12 for SteamOS on the Quest 3S (docs/design/prd-15-wifi.md).
#
# Why: Meta's Wi-Fi driver (cnss_pci) does WPA3's SAE handshake through user space: it sends
# NL80211_CMD_EXTERNAL_AUTH and expects the supplicant to exchange the SAE frames. The image's wpa_supplicant 2.10
# drops that request without a word: sme_external_auth_trigger() reads the AKM suite with RSN_SELECTOR_GET, the wrong
# byte order for drivers that follow nl80211 (upstream fix 8392ea9e7, in 2.11). 2.11 and 2.12 also derive the H2E
# element for external auth (76793cbbc), accept the FT and -EXT-KEY AKMs there (041f6cea9, 096feac19) and support it
# for Wi-Fi 7 multi-link (c91852044). iwd cannot do external auth at all.
#
# Inputs (environment variables):
#   HOSTAP_SRC  checkout of https://w1.fi/hostap.git at tag hostap_2_12
#   DISTRO_PKG  checkout of SteamOS's upstream distribution package (Arch Linux's wpa_supplicant packaging,
#               https://gitlab.archlinux.org/archlinux/packaging/packages/wpa_supplicant.git) at its 2:2.12-2 commit:
#               its patches and its build configuration are applied unchanged, so the result matches the
#               distribution's build of the same version
#   OUT_DIR     folder for the result: wpa_supplicant (the daemon, installed by rootfs/customize.sh)
#
# Runs in ubuntu:24.04 arm64. The libraries it links (libnl 3, OpenSSL 3, libdbus-1, pcsclite) have the same sonames
# in SteamOS, and glibc 2.39 is older than the image's.
set -euo pipefail

: "${HOSTAP_SRC:?set HOSTAP_SRC}" "${DISTRO_PKG:?set DISTRO_PKG}" "${OUT_DIR:?set OUT_DIR}"

HOSTAP_COMMIT=831364bf02710ad09c2f27d3efa92abeeb5634c0   # tag hostap_2_12
DISTRO_COMMIT=5b373a3ab84f3b3a7c1cb6a519c1115ca2c7b4db   # 2:2.12-2
check() {   # <checkout> <expected commit> <name>
    local c
    c=$(git -c safe.directory="*" -C "$1" rev-parse HEAD)
    [ "$c" = "$2" ] || { echo "$3 is at $c, expected $2" >&2; exit 1; }
    git -c safe.directory="*" -C "$1" diff --quiet HEAD || { echo "$3 has local changes" >&2; exit 1; }
}
check "$HOSTAP_SRC" "$HOSTAP_COMMIT" HOSTAP_SRC
check "$DISTRO_PKG" "$DISTRO_COMMIT" DISTRO_PKG

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp -a "$HOSTAP_SRC"/. "$work"/
for p in "$DISTRO_PKG"/*.patch; do
    git -c safe.directory="*" -C "$work" apply "$p"
    echo "patch applied: ${p##*/}"
done
cp "$DISTRO_PKG/wpa_supplicant_config" "$work/wpa_supplicant/.config"

make -C "$work/wpa_supplicant" BINDIR=/usr/bin LIBDIR=/usr/lib -j"$(nproc)" wpa_supplicant

bin="$work/wpa_supplicant/wpa_supplicant"
version=$("$bin" -v | sed -n 's/^wpa_supplicant v//p')
# A build from the git tag reports 2.12-hostap_2_12 (+ for the applied patches), as the distribution's build does.
case "$version" in
    2.12|2.12-hostap_2_12*) ;;
    *) echo "built version '$version', expected 2.12" >&2; exit 1 ;;
esac
# The external-auth fix must be in: is_sae_key_mgmt_suite() replaced the byte-swapped check.
grep -q "is_sae_key_mgmt_suite" "$work/wpa_supplicant/sme.c" || { echo "sme.c lacks the external-auth fix" >&2; exit 1; }

mkdir -p "$OUT_DIR"
strip --strip-unneeded "$bin"   # as the distribution package ships it
install -m 0755 "$bin" "$OUT_DIR/wpa_supplicant"
ls -l "$OUT_DIR/wpa_supplicant"
echo "wpa_supplicant $version"
