#!/usr/bin/env bash
# Turn the Steam Frame's SteamOS root into the Quest 3S root (docs/design/prd-30-frame-session.md).
#
# Runs inside tools/build-rootfs.sh's container on our copy of the Frame's root image, mounted read-write at $1.
# Frame-only parts are removed from the image (packages with the image's own pacman, so its database stays true);
# where the Quest has the hardware, Meta's part or ours takes their place. Guards stay on the few generic SteamOS
# tools that could change boot or partition state. Everything here is static; the init only does boot-time work.
#
# Environment: Q3SGPU_TAR (q3sgpu, our Mesa), Q3S_BASE (androidbase/build.sh output), Q3S_DRIVER
# (steamvr/driver_q3s/build.sh output), Q3S_MODULES (kernel/build-v4l2loopback.sh output), Q3S_WPA
# (wifi/build-wpa-supplicant.sh output), Q3S_VERSION (the repository's version, written to /etc/q3s-release).
set -euo pipefail
R="${1:?usage: customize.sh <mounted root>}"
SRC="$(cd "$(dirname "$0")/.." && pwd)"
: "${Q3SGPU_TAR:?}" "${Q3S_BASE:?}" "${Q3S_DRIVER:?}" "${Q3S_MODULES:?}" "${Q3S_WPA:?}" "${Q3S_VERSION:?}"
log() { echo "customize: $*"; }
remove_unit() {   # a system unit, its drop-in folder and every link to it
  rm -rf "$R/usr/lib/systemd/system/$1" "$R/usr/lib/systemd/system/$1.d" "$R/etc/systemd/system/$1" "$R/etc/systemd/system/$1.d"
  find "$R/usr/lib/systemd/system" "$R/etc/systemd/system" -type l -print 2>/dev/null | while read -r l; do
    if [ "${l##*/}" = "$1" ]; then rm -f "$l"; fi
  done
  return 0
}

# --- 1. Frame hardware packages -------------------------------------------------------------------------------
# The Frame's hardware services and tools (deckard-*: audio configuration, boot images, charger, EEPROM, fan, FPGA,
# LEDs, power monitor, Type-C logger), its U-Boot and slot tools, its 6.18 kernel with modules and
# v4l2loopback, its SM8650 firmware, its EFI boot tools, its factory reset of the partition sets, its OS updater
# client and its USB gadget stack. The Quest boots Meta's bootloader and our kernel; its firmware comes from vendor.
FRAME_PKGS=(deckard-audio-config deckard-boot-images deckard-charger deckard-eeprom deckard-fan-control deckard-fpga
  deckard-led-control deckard-power-monitor deckard-typec-logger deckard-uboot deckard-uboot-splctl
  uboot-tools linux-618-deckard linux-618-v4l2loopback-deckard linux-firmware-deckard steamos-efi steamos-reset
  steamos-atomupd-client usb-gadget-tools)
# The Frame's partition updater, which generic tools (steamos-systemreport, discover) list as a dependency only to
# call it: removed without the dependency check.
FRAME_PKGS_NODEPS=(rauc atomupd-daemon)
# The Frame kernel's mkinitcpio preset is a configuration file that pacman would keep; without it, the initcpio hook
# has no image to rebuild for the removed kernel.
rm -f "$R/etc/mkinitcpio.d/linux-618-deckard.preset"
for m in proc sys dev; do mount --bind "/$m" "$R/$m"; done
trap 'for m in dev sys proc; do umount "$R/$m" 2>/dev/null || true; done' EXIT
chroot "$R" pacman -Rdd --noconfirm --noscriptlet "${FRAME_PKGS_NODEPS[@]}"
chroot "$R" pacman -R --noconfirm --noscriptlet "${FRAME_PKGS[@]}"
log "removed packages: ${FRAME_PKGS[*]} ${FRAME_PKGS_NODEPS[*]}"

# --- 2. Frame parts inside packages that stay -----------------------------------------------------------------
# SteamVR's Frame drivers (deckard-steamvr-rel): its tracking (cv, which stops at an SM8650 check), its headset, its
# controllers and its system driver. driver_q3s is the headset here.
for d in cv frame_hmd frame_controller deckard; do rm -rf "$R/opt/steamvr/drivers/$d"; done
# The Frame's controller radio programmer, its kernel thread names (q3s-display-priorities.service below does that job
# for the Quest's display threads) and its U-Boot environment, if their packages left the units behind.
for u in steamvr-program-ble.service steamvr-set-kernel-thread-priorities.service setubootenv.service; do remove_unit "$u"; done
for f in "$R"/usr/lib/systemd/system/deckard-*; do if [ -e "$f" ]; then remove_unit "${f##*/}"; fi; done
# deckard-hw-support stays: besides the Frame's hardware it carries generic SteamOS parts that Steam uses, such as its
# polkit actions and rules and privileged helpers (steamos-priv-write, set-timezone, set-hostname, devkit mode, ...),
# the storage scripts (automount, format, trim), the hidraw, USB, GPU, LED and gpiod permissions, the tracefs access
# MangoHud needs (perf group; without it mangoapp aborted about 8 times a second), the sysctls for Proton and the VR
# link, and the SteamOS cursor images. Its Frame-only parts go: the U-Boot environment, the MAC address services (they
# read the Frame's EEPROM; the Quest's addresses come from persist), the display bridge rebind, the initrd log import,
# the Frame's own device rules (backlight path, 5 V expander, RGB camera, power monitor, SD card quirk, SPI devices),
# ship mode, calibration restore and the Frame's VR configuration helpers (vrdevice_path is the Quest's, in /usr/bin).
for u in set-bluetooth-mac-address.service set-wifi-mac-address.service iris-driver-rebind.service \
         steamos-initrd-log-import.service; do remove_unit "$u"; done
for f in 90-mac-addresses 99-backlight 99-exp5-permissions 99-rgb-cam-permissions 99-hwmon-max34417 \
         99-sdcard-rescan 99-spidev-permissions; do rm -f "$R/usr/lib/udev/rules.d/$f.rules"; done
rm -rf "$R/usr/lib/deckard-hw-support" "$R/usr/local/vr"
rm -f "$R/etc/fw_env.config" "$R/usr/lib/modprobe.d/ath12k.conf" "$R/usr/local/sbin/vrconfig_write" \
      "$R"/usr/local/bin/{vrdevice_path,vrconfig_path,vrconfig_serial,cdsp_setpath}
# The power button stays with logind (power off) until Steam's suspend works on the Quest (milestone 2); the Frame
# hands it to steamos-powerbuttond, which already finds the Quest's key.
rm -f "$R/etc/systemd/logind.conf.d/10-logind-no-powerbutton.conf"
# The Frame's partitions (steamos-customizations-deckard): its fstab lines, its /home on the home partition and its
# EFI partitions. On the Quest the init mounts /home, /var and the /etc overlay (initramfs/init, setup_var_etc), as
# the Frame's initrd mounts /var and /etc; etc.mount would mount the overlay a second time. SteamOS's offload mounts
# into /home/.steamos/offload (/root, /srv, /var/log, /var/tmp, /var/cache/pacman, /var/lib/flatpak, ...) stay.
sed -i -E '/^[^#].*[[:space:]](\/persist|\/efi|\/esp|\/home)[[:space:]]/d' "$R/etc/fstab"
for u in home.mount efi.mount esp.mount etc.mount; do
  remove_unit "$u"
done
# The Frame's USB device personality: its adbd (android-platform-tools keeps adb and fastboot) and what its gadget
# package left (the target and the drop-ins of steamos-customizations-deckard). The Quest's USB link is the init's.
for u in adbd.service adbd-pre.service adbd-post.service adbd-init.service usb-gadget.target usb-gadget.service \
         usb-gadget-init.service usb-ncm-gadget@.service usb-ncm-dnsmasq@.service; do
  remove_unit "$u"
done
# Its USB-C plug handler (a udev rule that starts the gadget on every plug) and the gadget's network scripts.
rm -f "$R/usr/lib/udev/rules.d/typec-plug-event.rules" "$R/usr/share/deckard/typec-plug-event.sh" \
      "$R/usr/share/deckard/usb-ncm-gadget.sh" "$R/usr/share/deckard/usb-ncm-dnsmasq.sh"
# The Frame's boot pieces outside packages: the U-Boot ramdisk made when its image was built, and the mount points
# of its EFI partitions.
rm -f "$R/boot/initrd.uImage" "$R/boot/efi"
for d in efi esp; do rmdir "$R/$d" 2>/dev/null || true; done
# The Frame's boot-time diagnostics (its EEPROM serials, its charger daemon's files, its A/B boot state through
# steamos-bootconf); on the Quest it fails at the boot state, which does not exist.
remove_unit steamos-dump-info.service
rm -f "$R/usr/bin/steamos-dump-info"
log "removed the Frame's SteamVR drivers, partition layout, USB device units and diagnostics"

# --- 3. Guards on generic tools that could change boot or partition state ----------------------------------------
# They stay installed for the Steam client and the session, but on the Quest they would act on partitions that do
# not exist or that belong to Android: they log the call (tag q3s-guard) and fail.
GUARDED=(usr/bin/steamos-factory-reset-config usr/bin/steamos-polkit-helpers/steamos-factory-reset-config
  usr/bin/steamos-polkit-helpers/steamos-reboot-other usr/bin/steamos-polkit-helpers/jupiter-biosupdate)
for p in "${GUARDED[@]}"; do
  [ -e "$R/$p" ] || [ -L "$R/$p" ] || continue
  rm -f "$R/$p"
  printf '#!/bin/sh\necho "q3s: /%s is disabled on the Quest 3S" >&2\nlogger -t q3s-guard -- "/%s $*" 2>/dev/null\nexit 1\n' "$p" "$p" > "$R/$p"
  chmod 755 "$R/$p"
done
# The storage format scripts (Steam's storage settings, through steamos-manager as root or the polkit helpers) accept
# any /dev/sd[a-z], and on the Quest those are the internal UFS units, Android's data among them. They run here only
# for a USB mass-storage disk; the Quest has no SD card slot.
for f in format-device.sh format-sdcard.sh; do
  mv "$R/usr/lib/hwsupport/$f" "$R/usr/lib/hwsupport/.$f.frame"
  cat > "$R/usr/lib/hwsupport/$f" <<FMT
#!/bin/bash
# Quest 3S: run the Frame's $f only for a USB mass-storage disk (rootfs/customize.sh).
dev=""; prev=""
for a in "\$@"; do [ "\$prev" = --device ] && dev="\$a"; prev="\$a"; done
case "\$dev" in /dev/sd[a-z]) ;; *) dev="";; esac
if [ -z "\$dev" ] || [ "\$(udevadm info --query=property --property=ID_BUS --value --name="\$dev" 2>/dev/null)" != usb ]; then
  echo "q3s: $f refuses \${dev:-this device}: only USB drives can be formatted on the Quest 3S" >&2
  logger -t q3s-guard -- "/usr/lib/hwsupport/$f \$*" 2>/dev/null
  exit 19
fi
exec /usr/lib/hwsupport/.$f.frame "\$@"
FMT
  chmod 755 "$R/usr/lib/hwsupport/$f"
done
# The Frame's OS updates do not apply to this port, so there is never an OS update to install: steamos-update (and its
# polkit helper, which Steam's setup and Steam's update check call) answers as the Frame's own steamos-update does when
# there is none, "No update available" and exit 7. Exit 1 (the general guard) made Steam's setup fail its update step.
for p in usr/bin/steamos-update usr/bin/steamos-polkit-helpers/steamos-update; do
  rm -f "$R/$p"
  printf '#!/bin/sh\necho "No update available"\nlogger -t q3s-guard -- "/%s $*" 2>/dev/null\nexit 7\n' "$p" > "$R/$p"
  chmod 755 "$R/$p"
done
# steamos-select-branch wraps atomupd-manager, which went with steamos-atomupd-client; Steam calls "-c" on every start
# and got 127. Answer from the image's own client.conf: the tracked branch is its first, stable ("rel" in this API),
# and the list is its Branches; switching is refused, since OS updates do not apply here.
cat > "$R/usr/bin/steamos-select-branch" <<'SSB'
#!/bin/sh
branches=$(sed -n 's/^Branches *= *//p' /etc/steamos-atomupd/client.conf 2>/dev/null | tr ';' ' ')
case "$1" in
  -c) echo rel ;;
  -l) for b in ${branches:-stable}; do [ "$b" = stable ] && echo rel || echo "$b"; done ;;
  *) echo "q3s: switching the SteamOS branch is disabled on the Quest 3S" >&2; logger -t q3s-guard -- "steamos-select-branch $*"; exit 1 ;;
esac
SSB
chmod 755 "$R/usr/bin/steamos-select-branch"
# Steam's first-run setup asks "jupiter-initial-firmware-update check" whether the one-time firmware step has run; the
# Frame's tool went with its hardware packages. There is no such firmware on the Quest 3S: the step counts as done.
printf '#!/bin/sh\n# Quest 3S: no one-time device firmware step; "check" reports it as done.\n[ "$1" = check ] && exit 0\nexit 1\n' > "$R/usr/bin/jupiter-initial-firmware-update"
chmod 755 "$R/usr/bin/jupiter-initial-firmware-update"
# The Frame's image is a factory first-boot image: /etc/steamos-oobe-image tells Steam so (IsDeckFactoryImage), and on
# a factory image Steam never counts its first-run setup as finished and its update step always restarts the system,
# so setup looped. A real Frame's factory flow removes the marker after setup; the Quest 3S image ships without it.
rm -f "$R/etc/steamos-oobe-image"
# systemd-repart would apply the Frame's partition layout (repart.d) to the Quest's disk; steamos-post-update belongs
# to the Frame's OS update; the log submitter sends logs to Valve.
for u in systemd-repart.service steamos-post-update.service steamos-log-submitter.service; do
  ln -sf /dev/null "$R/etc/systemd/system/$u"
done
# udisks (Steam's library drives) leaves the headset's internal storage alone (UFS: Android, its data and the firmware),
# so Steam's storage settings and the desktop's file manager never offer to mount or format it. USB drives (also sd*)
# stay visible.
mkdir -p "$R/etc/udev/rules.d"
printf 'SUBSYSTEM=="block", ENV{ID_PATH}=="platform-1d84000.ufshc-*", ENV{UDISKS_IGNORE}="1"\n' > "$R/etc/udev/rules.d/60-q3s-udisks-ignore.rules"
log "guards in place"

# --- 4. Our GPU userspace and tracking stack ---------------------------------------------------------------------
# q3sgpu (Mesa with Turnip on KGSL and mesa/patches) replaces the Frame's Mesa at the same paths.
tar -C "$R" --no-same-owner -xf "$Q3SGPU_TAR"
# The Android base with Meta's tracking and driver_q3s, at the paths tools/deploy-tracking.sh uses.
mkdir -p "$R/usr/lib/q3s/androidbase/tools" "$R/usr/lib/q3s/steamvr"
cp "$Q3S_BASE/q3s-lpmap" "$Q3S_BASE/q3s-androidbase" "$R/usr/lib/q3s/androidbase/"
cp "$Q3S_BASE/q3s-supervisor" "$Q3S_BASE/q3s-standins" "$Q3S_BASE/q3s-vrdevice" "$Q3S_BASE/q3s-trackbridge" "$Q3S_BASE/q3s-audiobridge" "$Q3S_BASE/q3s-cambridge" "$Q3S_BASE/q3s-sensorlockstate" "$Q3S_BASE/q3s-micbridge" "$R/usr/lib/q3s/androidbase/tools/"
cp "$SRC/androidbase/q3s-tracking.conf" "$R/usr/lib/q3s/androidbase/tools/supervisor.conf"
rm -rf "$R/usr/lib/q3s/steamvr/q3s" && cp -R "$Q3S_DRIVER/q3s" "$R/usr/lib/q3s/steamvr/"
chown -R 0:0 "$R/usr/lib/q3s" && chmod -R go-w "$R/usr/lib/q3s"
install -m 644 "$SRC/systemd/q3s-android.slice" "$SRC/systemd/q3s-android.service" "$R/etc/systemd/system/"
mkdir -p "$R/etc/systemd/system/multi-user.target.wants"
ln -sf /etc/systemd/system/q3s-android.service "$R/etc/systemd/system/multi-user.target.wants/q3s-android.service"
# SteamVR finds driver_q3s through openvrpaths.vrpath, which the Frame's steamvr_first_init.sh copies into a new home.
sed -i 's|"external_drivers" : null|"external_drivers" : [ "/usr/lib/q3s/steamvr/q3s" ]|' "$R/usr/share/deckard/openvrpaths.vrpath"
grep -q '/usr/lib/q3s/steamvr/q3s' "$R/usr/share/deckard/openvrpaths.vrpath"
# SteamVR's IPD panel (dashboard systemui.js) shows the new IPD for 1 s and then fades out in 1 s: on the Quest's
# three-stop slider that is too short to read. Here it stays 2.5 s; the panel and its fade are still SteamVR's own.
f="$R/opt/steamvr/resources/webinterface/dashboard/systemui.js"
[ "$(grep -o 'kFadeDelayMs=1e3' "$f" | wc -l)" -eq 1 ] || { echo "systemui.js: the IPD panel's delay was not found once" >&2; exit 1; }
sed -i 's/kFadeDelayMs=1e3/kFadeDelayMs=2500/' "$f"
# steamos's user manager also runs without the session (SSH work, a session restart).
mkdir -p "$R/var/lib/systemd/linger" && touch "$R/var/lib/systemd/linger/steamos"
log "q3sgpu and the tracking stack installed"

# --- 5. The Quest's devices and display ------------------------------------------------------------------------
# Kernel modules for our kernel. Meta's own modules load from the vendor partition; this tree holds what the Frame's
# units load with modprobe: v4l2loopback for steamvr-v4l2loopback.service (/dev/video99, the SteamVR headset view
# camera that steamvr-v4l2cam.service writes). The Frame's module package went with its kernel in step 1. With
# modules.builtin in the tree, modprobe also treats the drivers built into our kernel as present.
# The Frame's SM8650 has 8 CPUs and the XR2 Gen 2 has 6 (possible 0-5): the Frame's cpufreq-perms.conf also names
# cpu6 and cpu7, which systemd-tmpfiles reports as missing on every boot. A file of the same name in /etc replaces it.
mkdir -p "$R/etc/tmpfiles.d"
grep -vE '/cpu[67]/' "$R/usr/lib/tmpfiles.d/cpufreq-perms.conf" > "$R/etc/tmpfiles.d/cpufreq-perms.conf"
grep -q '/cpu5/' "$R/etc/tmpfiles.d/cpufreq-perms.conf" || { echo "cpufreq-perms.conf: unexpected content" >&2; exit 1; }
mods=("$Q3S_MODULES"/lib/modules/*)
if [ "${#mods[@]}" -ne 1 ] || [ ! -f "${mods[0]}/extra/v4l2loopback.ko" ] || [ ! -f "${mods[0]}/modules.builtin" ]; then
  echo "Q3S_MODULES must hold one lib/modules/<release> with extra/v4l2loopback.ko and modules.builtin" >&2; exit 1
fi
krel="${mods[0]##*/}"
mkdir -p "$R/usr/lib/modules"
rm -rf "$R/usr/lib/modules/$krel" && cp -R "${mods[0]}" "$R/usr/lib/modules/$krel"
chown -R 0:0 "$R/usr/lib/modules/$krel" && chmod -R go-w "$R/usr/lib/modules/$krel"
chroot "$R" depmod "$krel"
chroot "$R" modinfo -k "$krel" -F version v4l2loopback >/dev/null
log "kernel modules for $krel: $(cd "$R/usr/lib/modules/$krel" && find . -name '*.ko' | sed 's|^\./||' | tr '\n' ' ')"

# Device access for the VR stack (user steamos), with the modes of Meta's vendor/etc/ueventd.rc: /dev/kgsl-3d0 0666 and
# every dma-buf heap 0444 (Turnip on KGSL allocates its exportable memory from /dev/dma_heap/system, read only). The
# backlight rule follows the Frame's 99-backlight.rules (brightness writable by group video).
cat > "$R/etc/udev/rules.d/70-q3s-vr-devices.rules" <<'EOF'
KERNEL=="kgsl-3d0", MODE="0666"
SUBSYSTEM=="dma_heap", MODE="0444"
SUBSYSTEM=="backlight", KERNEL=="panel0-backlight", RUN+="/bin/chgrp video /sys%p/brightness", RUN+="/bin/chmod g+w /sys%p/brightness"
EOF
# One battery in Steam: the cell shows up twice, as the fuel gauge (bq27z561-0, which measures it) and as the PMIC
# charger's view (battery, pmic_glink). Android's battery service reports the fuel gauge's (status discharging at
# 100 % on a weak USB supply, as the gauge measures); UPower, which Steam reads, is kept from the charger's node.
mkdir -p "$R/etc/systemd/system/upower.service.d"
printf '[Service]\nInaccessiblePaths=-/sys/devices/platform/soc/soc:qcom,pmic_glink/soc:qcom,pmic_glink:qcom,battery_charger/power_supply/battery\n' > "$R/etc/systemd/system/upower.service.d/q3s-one-battery.conf"
# Wi-Fi (prd-15): WPA3 needs wpa_supplicant 2.11 or later. Meta's driver hands the SAE handshake to user space
# (NL80211_CMD_EXTERNAL_AUTH): iwd cannot do that, and the image's wpa_supplicant 2.10 drops the request (wrong byte
# order in its AKM check). Our build of 2.12 (wifi/build-wpa-supplicant.sh) is installed beside the package's, which
# stays as pacman installed it, and wpa_supplicant.service (the unit NetworkManager's D-Bus activation names) runs it
# with the unit's own options.
grep -qx 'ExecStart=/usr/bin/wpa_supplicant -u -s -O /run/wpa_supplicant' "$R/usr/lib/systemd/system/wpa_supplicant.service" ||
  { echo "wpa_supplicant.service: unexpected ExecStart, the drop-in would not match it" >&2; exit 1; }
install -m 755 "$Q3S_WPA/wpa_supplicant" "$R/usr/lib/q3s/wpa_supplicant"
mkdir -p "$R/etc/systemd/system/wpa_supplicant.service.d"
printf '[Service]\nExecStart=\nExecStart=/usr/lib/q3s/wpa_supplicant -u -s -O /run/wpa_supplicant\n' \
  > "$R/etc/systemd/system/wpa_supplicant.service.d/50-q3s.conf"
# The backend is Steam's setting "Force WPA Supplicant" (SteamOS/WifiForceWPASupplicant): at each start Steam sets it
# through steamos-manager, which writes /etc/NetworkManager/conf.d/99-valve-wifi-backend.conf. Steam shows that
# switch only where steamos-manager has WifiDebug1 (the Steam Deck OLED), so here it is on by default: Steam's own key
# in the new home's config.vdf (the init copies the image's /home into an empty home), and the same backend file in
# the format steamos-manager writes, so a new /etc starts on wpa_supplicant and Steam has nothing to switch.
ps=$(sed -n 's/^wifi\.powersave *= *//p' "$R/usr/lib/NetworkManager/conf.d/30-wifi-no-power-save.conf")
[ -n "$ps" ] || { echo "30-wifi-no-power-save.conf: no wifi.powersave" >&2; exit 1; }
mkdir -p "$R/etc/NetworkManager/conf.d"
printf '[connection]\nwifi.powersave=%s\n[device]\nwifi.backend=wpa_supplicant\n' "$ps" > "$R/etc/NetworkManager/conf.d/99-valve-wifi-backend.conf"
c="$R/home/steamos/.local/share/Steam/config"
mkdir -p "$c"
printf '"InstallConfigStore"\n{\n\t"SteamOS"\n\t{\n\t\t"WifiForceWPASupplicant"\t\t"1"\n\t}\n}\n' > "$c/config.vdf"
chown -R 1000:1000 "$R/home/steamos/.local"
log "Wi-Fi: our wpa_supplicant 2.12 runs as wpa_supplicant.service, and it is the default backend"

# Screenshots of both lenses (docs/design/prd-48-screenshots.md): q3s-screenshot reads the scanned-out framebuffer
# (root, KMS), q3s-screenshot.socket serves the driver's Action + volume down. Linked against the system's zlib.
gcc -O2 -Wall -Wextra -Werror -o "$R/usr/lib/q3s/q3s-screenshot" "$SRC/tools/screenshot/q3s-screenshot.c" -lz
install -m 755 "$SRC/tools/screenshot/q3s-screenshot-request" "$R/usr/lib/q3s/"
install -m 644 "$SRC/systemd/q3s-screenshot.socket" "$SRC/systemd/q3s-screenshot@.service" "$R/etc/systemd/system/"
mkdir -p "$R/etc/systemd/system/sockets.target.wants"
ln -sf /etc/systemd/system/q3s-screenshot.socket "$R/etc/systemd/system/sockets.target.wants/q3s-screenshot.socket"
log "screenshots: q3s-screenshot.socket"

# Room view cameras (docs/design/prd-49-passthrough.md): q3s-passthrough, from the driver package, as a user unit of
# the VR session that gamescope-session.target wants, as the Frame's steamvr-v4l2cam.service.
test -x "$R/usr/lib/q3s/steamvr/q3s/bin/linuxarm64/q3s-passthrough"
install -m 644 "$SRC/systemd/q3s-passthrough.service" "$R/usr/lib/systemd/user/"
mkdir -p "$R/usr/lib/systemd/user/gamescope-session.target.wants"
ln -sf ../q3s-passthrough.service "$R/usr/lib/systemd/user/gamescope-session.target.wants/q3s-passthrough.service"
log "room view cameras: q3s-passthrough.service"
# Charging notifications (task 50.2.3, docs/design/prd-50-battery-led.md): q3s-charge-notify, from the driver package, as a
# user unit of the VR session.
test -x "$R/usr/lib/q3s/steamvr/q3s/bin/linuxarm64/q3s-charge-notify"
install -m 644 "$SRC/systemd/q3s-charge-notify.service" "$R/usr/lib/systemd/user/"
ln -sf ../q3s-charge-notify.service "$R/usr/lib/systemd/user/gamescope-session.target.wants/q3s-charge-notify.service"
log "charging notifications: q3s-charge-notify.service"
# Horizon's sensor lock prompt (task 16.4.4, docs/design/prd-16-audio.md): q3s-sensorlock-prompt, from the driver
# package, as a user unit of the VR session, shown while Meta's sensor lock is engaged.
test -x "$R/usr/lib/q3s/steamvr/q3s/bin/linuxarm64/q3s-sensorlock-prompt"
install -m 644 "$SRC/systemd/q3s-sensorlock-prompt.service" "$R/usr/lib/systemd/user/"
ln -sf ../q3s-sensorlock-prompt.service "$R/usr/lib/systemd/user/gamescope-session.target.wants/q3s-sensorlock-prompt.service"
log "sensor lock prompt: q3s-sensorlock-prompt.service"

# Horizon's VR clock levels (docs/design/prd-46-power-levels.md): q3s-power pins the GPU and the CPU clusters per state,
# idle from boot and worn while the SteamVR driver says so; the driver reaches it over /run/q3s-power.sock.
gcc -O2 -Wall -Wextra -Werror -o "$R/usr/lib/q3s/q3s-power" "$SRC/tools/power/q3s-power.c"
install -m 644 "$SRC/systemd/q3s-power.service" "$R/etc/systemd/system/"
ln -sf /etc/systemd/system/q3s-power.service "$R/etc/systemd/system/multi-user.target.wants/q3s-power.service"
log "clock levels: q3s-power.service"
# Meta's sensor lock (task 16.4, docs/design/prd-16-audio.md): while it is engaged, q3s-sensorlock-guard holds the
# power key device, so the press that disengages it (as Horizon asks for) does not also power off or sleep the headset.
gcc -O2 -Wall -Wextra -Werror -o "$R/usr/lib/q3s/q3s-sensorlock-guard" "$SRC/tools/sensorlock/q3s-sensorlock-guard.c"
install -m 644 "$SRC/systemd/q3s-sensorlock-guard.service" "$R/etc/systemd/system/"
ln -sf /etc/systemd/system/q3s-sensorlock-guard.service "$R/etc/systemd/system/multi-user.target.wants/q3s-sensorlock-guard.service"
log "sensor lock power key guard: q3s-sensorlock-guard.service"
# The Frame's charger state for Steam (task 50, docs/design/prd-50-battery-led.md): q3s-charger writes /run/deckardcharger
# (linked as /run/vpower) as Valve's deckard_charge_daemon does, so Steam reads the AC and battery state the Frame way
# instead of falling back to SDL (which counted the headset as on battery while plugged in).
gcc -O2 -Wall -Wextra -Werror -o "$R/usr/lib/q3s/q3s-charger" "$SRC/tools/power/q3s-charger.c"
install -m 644 "$SRC/systemd/q3s-charger.service" "$R/etc/systemd/system/"
mkdir -p "$R/etc/systemd/system/basic.target.wants"
ln -sf /etc/systemd/system/q3s-charger.service "$R/etc/systemd/system/basic.target.wants/q3s-charger.service"
log "charger state: q3s-charger.service"
# The status LED (task 50.2.2, docs/design/prd-50-battery-led.md): q3s-led shows the charging states while the headset is
# not worn, from q3s-charger's files and q3s-power's worn state, as the Frame's ledcontrol.
gcc -O2 -Wall -Wextra -Werror -o "$R/usr/lib/q3s/q3s-led" "$SRC/tools/power/q3s-led.c"
install -m 644 "$SRC/systemd/q3s-led.service" "$R/etc/systemd/system/"
ln -sf /etc/systemd/system/q3s-led.service "$R/etc/systemd/system/multi-user.target.wants/q3s-led.service"
log "status LED: q3s-led.service"
# Hardware video decoding on Meta's msm_vidc (task 71, docs/design/prd-71-video-decoding.md): the V4L2 shim, installed for
# LD_PRELOAD by programs that ask for it (FFmpeg's v4l2m2m codecs); not loaded by default yet.
gcc -O2 -Wall -Wextra -Werror -fPIC -shared -o "$R/usr/lib/q3s/libq3s-vidc-shim.so" "$SRC/tools/video/q3s-vidc-shim.c" -ldl -lpthread
log "video decoding shim: /usr/lib/q3s/libq3s-vidc-shim.so"
# Steam's performance settings (docs/design/prd-40-steamos-manager.md): steamos-manager's device file for the headset,
# and its writes moved to q3s-power's request files, which q3s-power merges with the state levels.
install -m 644 "$SRC/rootfs/steamos-manager/quest-3s.toml" "$R/usr/share/steamos-manager/devices/quest-3s.toml"
mkdir -p "$R/etc/systemd/system/steamos-manager.service.d"
install -m 644 "$SRC/systemd/steamos-manager-q3s-power.conf" "$R/etc/systemd/system/steamos-manager.service.d/q3s-power.conf"
log "performance settings: steamos-manager device file quest-3s.toml"

# Bluetooth (task 37): the QCA6490 through Meta's btpower and BlueZ (systemd/q3s-bluetooth.service). q3s-bt is built
# here for the headset (the build container is arm64, as the headset). The kernel finds Meta's Bluetooth firmware
# through links to the vendor partition, so Meta's files stay on the headset.
[ "$(uname -m)" = aarch64 ] || { echo "customize: not on arm64, q3s-bt would not run on the headset" >&2; exit 1; }
gcc -O2 -Wall -Wextra -static -o "$R/usr/lib/q3s/q3s-bt" "$SRC/bluetooth/q3s-bt.c"
install -m 755 "$SRC/bluetooth/q3s-bt-rfkill" "$R/usr/lib/q3s/"
install -m 644 "$SRC/bluetooth/87-q3s-bt-rfkill.rules" "$R/etc/udev/rules.d/"
mkdir -p "$R/usr/lib/firmware/qca"
for f in hpbtfw20.tlv hpbtfw21.tlv hpnv20.bin hpnv20g.bin hpnv21.bin hpnv21g.bin; do
  ln -sf "/vendor/bt_firmware/image/$f" "$R/usr/lib/firmware/qca/$f"
done
install -m 644 "$SRC/systemd/q3s-bluetooth.service" "$R/etc/systemd/system/"
# No Bluetooth device exists before it runs, so bluetooth.target cannot pull it in: multi-user.target does.
ln -sf /etc/systemd/system/q3s-bluetooth.service "$R/etc/systemd/system/multi-user.target.wants/q3s-bluetooth.service"
# The clock offset from the hardware clock, for the init to set the time at boot (systemd/q3s-rtc-offset.service).
install -m 755 "$SRC/rtc/q3s-rtc-offset" "$R/usr/lib/q3s/"
install -m 644 "$SRC/systemd/q3s-rtc-offset.service" "$SRC/systemd/q3s-rtc-offset.path" "$R/etc/systemd/system/"
ln -sf /etc/systemd/system/q3s-rtc-offset.path "$R/etc/systemd/system/multi-user.target.wants/q3s-rtc-offset.path"
# Network time by stepping the wall clock, as Android keeps it (timesync/q3s-timesync.c): systemd-timesyncd slews
# CLOCK_MONOTONIC after each sync, which trips Meta's SyncBoss time sync and makes Meta's sensors HAL abort.
# q3s-timesync takes timesyncd's place: listed first in ntp-units.d (timedated, Steam's automatic time), timesyncd
# masked. Linked against the system's glibc (2.39, as the build container's), for getaddrinfo's NSS modules.
gcc -O2 -Wall -Wextra -o "$R/usr/lib/q3s/q3s-timesync" "$SRC/timesync/q3s-timesync.c"
install -m 644 "$SRC/systemd/q3s-timesync.service" "$R/etc/systemd/system/"
install -m 644 "$SRC/systemd/50-q3s-timesync.list" "$R/usr/lib/systemd/ntp-units.d/"
mkdir -p "$R/etc/systemd/system/sysinit.target.wants"
ln -sf /etc/systemd/system/q3s-timesync.service "$R/etc/systemd/system/sysinit.target.wants/q3s-timesync.service"
rm -f "$R/etc/systemd/system/sysinit.target.wants/systemd-timesyncd.service" "$R/etc/systemd/system/dbus-org.freedesktop.timesync1.service"
ln -sf /dev/null "$R/etc/systemd/system/systemd-timesyncd.service"
# Wi-Fi (task 15): Meta's driver from vendor_dlkm (systemd/q3s-wlan.service); NetworkManager as on the Frame.
install -m 644 "$SRC/systemd/q3s-wlan.service" "$R/etc/systemd/system/"
ln -sf /etc/systemd/system/q3s-wlan.service "$R/etc/systemd/system/multi-user.target.wants/q3s-wlan.service"
# Until q3s-wlan.service has seen the driver's first firmware start power down (that start fails joins on 2.4 and 5 GHz, prd-15), NetworkManager must not take the Wi-Fi interfaces; the unit then creates the flag and sends a change event.
printf 'SUBSYSTEM=="net", KERNEL=="wlan0|p2p0|wifi-aware0", TEST!="/run/q3s-wlan-ready", ENV{NM_UNMANAGED}="1"\n' > "$R/etc/udev/rules.d/87-q3s-wlan-nm.rules"
# NetworkManager's Wi-Fi backend stays Steam's choice, as on the Frame: iwd, unless Steam's developer setting "force WPA
# Supplicant" is on (Steam sets it through steamos-manager at every start). iwd destroys the driver's wlan0 at start
# and makes its own, which Qualcomm's driver does not make again when iwd stops: iwd keeps the driver's interface here.
# Qualcomm's driver leaves SAE (WPA3) to the supplicant (nl80211 external authentication), which wpa_supplicant does
# and iwd does not: a WPA3-only network needs Steam's wpa_supplicant setting; WPA2 and WPA2/WPA3 networks work with both.
mkdir -p "$R/etc/iwd"
printf '[DriverQuirks]\nDefaultInterface=cnss_pci\n' > "$R/etc/iwd/main.conf"
# A reboot of SteamOS comes back to SteamOS when the Mac runs tools/reboot-to-steamos.py (Steam restarts the system
# after a client update); without it the reboot lands in Android as before.
install -m 755 "$SRC/reboot/q3s-reboot-to-steamos" "$R/usr/lib/q3s/"
install -m 644 "$SRC/systemd/q3s-reboot-to-steamos.service" "$R/etc/systemd/system/"
mkdir -p "$R/etc/systemd/system/reboot.target.wants"
ln -sf /etc/systemd/system/q3s-reboot-to-steamos.service "$R/etc/systemd/system/reboot.target.wants/q3s-reboot-to-steamos.service"
# Valve's BlueZ configuration turns on the kernel's experimental LL privacy (KernelExperimental 15c0a148-...). On the
# Frame's 6.18 kernel that is harmless; on this 5.10 kernel it switches LE advertising off ("Enabling the experimental
# LL Privacy support disables support for advertising"): no LEAdvertisingManager1, central role only, and Steam's BLE
# login advertisement cannot register. Privacy = device stays, with the host's own random addresses.
sed -i 's/^KernelExperimental = 15c0a148-c273-11ea-b3de-0242ac130004$/#&/' "$R/etc/bluetooth/main.conf"
grep -q '^#KernelExperimental = 15c0a148' "$R/etc/bluetooth/main.conf" || { echo "customize: BlueZ LL privacy line not found" >&2; exit 1; }
# Real-time priority for the display kernel threads, in place of the Frame's set_kernel_thread_priorities.sh (which
# knows only the Frame's thread names): SDE's crtc_event and crtc_commit threads run the Quest's commits, and a commit
# that waits behind ordinary threads misses its vblank.
cat > "$R/etc/systemd/system/q3s-display-priorities.service" <<'EOF'
[Unit]
Description=Quest 3S display kernel thread priorities

[Service]
Type=oneshot
RemainAfterExit=yes
ExecStart=/bin/sh -c 'for p in $$(pgrep --parent 2 "^(card0-crtc|crtc_event:|crtc_commit:)"); do chrt -r -p 99 $$p; done'

[Install]
WantedBy=multi-user.target
EOF
ln -sf /etc/systemd/system/q3s-display-priorities.service "$R/etc/systemd/system/multi-user.target.wants/q3s-display-priorities.service"

# The Quest's vrdevice_path: the Frame's map from device names to paths (its version comes with its factory data,
# not with the image), answering with the Quest's battery, charger, codec and display (rootfs/vrdevice_path).
install -m 755 "$SRC/rootfs/vrdevice_path" "$R/usr/bin/vrdevice_path"
# Valve's steam-video-codec-setup.service links /dev/video-dec0 (where Steam's web helper looks for a V4L2 decoder)
# and /dev/video-enc0 (Steam Link's encoder) to the codec nodes. Here only the encoder link is made: Meta's msm_vidc
# grants MMAP buffers but cannot map them (mmap fails with ENODEV; only DMABUF buffers work, as Android's codec stack
# uses them), and Chromium's stateful V4L2 decoder writes the bitstream into MMAP buffers, so the web helper crashed
# (memcpy to the unmapped buffer) when Steam played a movie. Without the link it decodes in software (task 38.7).
grep -qx "ExecStart=/bin/bash -c 'ln -fs \`vrdevice_path video_encode\` /dev/video-enc0'" "$R/usr/lib/systemd/system/steam-video-codec-setup.service" ||
  { echo "steam-video-codec-setup.service: unexpected ExecStart, the drop-in would not match it" >&2; exit 1; }
mkdir -p "$R/etc/systemd/system/steam-video-codec-setup.service.d"
printf '[Service]\nExecStart=\nExecStart=/bin/bash -c %s\n' "'ln -fs \`vrdevice_path video_encode\` /dev/video-enc0'" \
  > "$R/etc/systemd/system/steam-video-codec-setup.service.d/50-q3s-no-mmap-decoder.conf"

# --- 6. The USB link (development) -----------------------------------------------------------------------------
# The init brings usb0 up at 10.42.0.1; SteamOS keeps it, with a default route through the Mac (tools/usb-internet.sh;
# metric 1024, so Wi-Fi at NetworkManager's 600 wins once it is up). NetworkManager only observes usb0: Steam reads the
# network state from NetworkManager (its setup's network step), so usb0 is managed but gets no profile and no
# automatic "Wired connection" (no-auto-default). NetworkManager then shows the link as connected (externally) and does
# not change its addresses; the root and the home run over it.
mkdir -p "$R/etc/systemd/network" "$R/etc/NetworkManager/conf.d"
printf '[Match]\nName=usb0\n[Link]\nRequiredForOnline=no\n[Network]\nAddress=10.42.0.1/24\nLinkLocalAddressing=no\nConfigureWithoutCarrier=yes\nKeepConfiguration=static\n[Route]\nGateway=10.42.0.2\nMetric=1024\n' > "$R/etc/systemd/network/10-q3s-usb0.network"
ln -sf /usr/lib/systemd/system/systemd-networkd.service "$R/etc/systemd/system/multi-user.target.wants/systemd-networkd.service"
printf '[main]\nno-auto-default=interface-name:usb0\n' > "$R/etc/NetworkManager/conf.d/90-q3s-usb0.conf"
# NetworkManager's 85-nm-unmanaged.rules leaves every USB gadget interface unmanaged; usb0 is one.
printf 'SUBSYSTEM=="net", KERNEL=="usb0", ENV{DEVTYPE}=="gadget", ENV{NM_UNMANAGED}="0"\n' > "$R/etc/udev/rules.d/86-q3s-usb0-nm.rules"
# The firewall: firewalld with the Frame's zones (public: SSH, DHCPv6 and the ports from 1024 up), on its iptables
# backend, since the kernel has xtables but no nftables (kernel/steamos-4.config). The USB link to the Mac is the
# development link: the trusted zone, so the init's DHCP server and rescue shell on it keep working.
sed -i 's/^FirewallBackend=.*/FirewallBackend=iptables/' "$R/etc/firewalld/firewalld.conf"
grep -q '^FirewallBackend=iptables$' "$R/etc/firewalld/firewalld.conf" || { echo "customize: firewalld backend not set" >&2; exit 1; }
mkdir -p "$R/etc/firewalld/zones"
printf '<?xml version="1.0" encoding="utf-8"?>\n<zone target="ACCEPT">\n  <short>Trusted</short>\n  <description>The USB link to the development host.</description>\n  <interface name="usb0"/>\n</zone>\n' > "$R/etc/firewalld/zones/trusted.xml"
# SSH as root on the USB link only, with the key the init copies from its ramdisk to /etc/ssh/q3s_authorized_keys
# (SteamOS bind-mounts /root from the home, which would hide a key in /root/.ssh).
mkdir -p "$R/etc/ssh/sshd_config.d"
ln -sf /usr/lib/systemd/system/sshd.service "$R/etc/systemd/system/multi-user.target.wants/sshd.service"
printf 'PermitRootLogin prohibit-password\nListenAddress 10.42.0.1\nAuthorizedKeysFile /etc/ssh/q3s_authorized_keys .ssh/authorized_keys\n' > "$R/etc/ssh/sshd_config.d/90-q3s.conf"
# A root shell on the USB serial port from the first moments of systemd, even if the boot stalls later. Systemd's
# debug shell keeps running through shutdown on purpose, and the shell ignores SIGTERM, so systemd's final stage
# waited 90 s for it at every reboot; here it stops with the other units (SIGHUP, its kill signal). No terminal reset
# or hangup at its stop: on the USB serial port nobody may be reading, and resetting the terminal then waits for the
# output to drain, which blocked systemd itself at shutdown.
mkdir -p "$R/etc/systemd/system/sysinit.target.wants" "$R/etc/systemd/system/debug-shell.service.d"
ln -sf /usr/lib/systemd/system/debug-shell.service "$R/etc/systemd/system/sysinit.target.wants/debug-shell.service"
printf '[Unit]\nConditionPathExists=\nConflicts=shutdown.target\nBefore=shutdown.target\n[Service]\nEnvironment=TTY=/dev/ttyGS0\nTTYPath=/dev/ttyGS0\nTTYReset=no\nTTYVHangup=no\n' > "$R/etc/systemd/system/debug-shell.service.d/ttygs0.conf"
# Crash files: every crashing process leaves a core in /var/lib/q3s/cores (kept in the home), for gdb. The Frame hands
# cores to Steam's log submitter (sysctl.d/60-crash-hook.conf), which uploads crash reports to Valve and here kept
# nothing, and systemd's managers give their services no core size, so a crash in SteamVR left no trace. A later
# sysctl.d file wins, the managers' default core size becomes unlimited, and cores older than 7 days are removed.
printf 'kernel.core_pattern=/var/lib/q3s/cores/core.%%e.%%p.%%t\n' > "$R/etc/sysctl.d/99-q3s-cores.conf"
printf 'd /var/lib/q3s/cores 1777 root root 7d\n' > "$R/etc/tmpfiles.d/q3s-cores.conf"
# The speakers (tasks 16.3 and 16.5): the pipe folder shared by q3s-speakers (steamos) and q3s-audiobridge (Android's
# system, the same uid), q3s-speakers as a user unit that comes with PipeWire (the sink on the speakers' clock), and
# WirePlumber keeping PipeWire off the sound card, which Meta's audio HAL owns.
printf 'd /run/q3s-audio 0700 steamos steamos -\n' > "$R/etc/tmpfiles.d/q3s-audio.conf"
gcc -O2 -Wall -Wextra -Werror $(pkg-config --cflags libpipewire-0.3) -o "$R/usr/lib/q3s/q3s-speakers" "$SRC/tools/audio/q3s-speakers.c" $(pkg-config --libs libpipewire-0.3) -lm
install -D -m 644 "$SRC/systemd/q3s-speakers.service" "$R/usr/lib/systemd/user/q3s-speakers.service"
mkdir -p "$R/usr/lib/systemd/user/pipewire.service.wants"
ln -sf ../q3s-speakers.service "$R/usr/lib/systemd/user/pipewire.service.wants/q3s-speakers.service"
# The microphones (task 16.4.6): q3s-microphones, the source on the microphones' clock, fed by q3s-micbridge in the base
# through the same pipe folder, also as a user unit that comes with PipeWire.
gcc -O2 -Wall -Wextra -Werror $(pkg-config --cflags libpipewire-0.3) -o "$R/usr/lib/q3s/q3s-microphones" "$SRC/tools/audio/q3s-microphones.c" $(pkg-config --libs libpipewire-0.3)
install -D -m 644 "$SRC/systemd/q3s-microphones.service" "$R/usr/lib/systemd/user/q3s-microphones.service"
ln -sf ../q3s-microphones.service "$R/usr/lib/systemd/user/pipewire.service.wants/q3s-microphones.service"
install -D -m 644 "$SRC/rootfs/audio/q3s-alsa-card.conf" "$R/usr/share/wireplumber/wireplumber.conf.d/q3s-alsa-card.conf"
mkdir -p "$R/etc/systemd/system.conf.d" "$R/etc/systemd/user.conf.d"
printf '[Manager]\nDefaultLimitCORE=infinity\n' > "$R/etc/systemd/system.conf.d/50-q3s-cores.conf"
cp "$R/etc/systemd/system.conf.d/50-q3s-cores.conf" "$R/etc/systemd/user.conf.d/50-q3s-cores.conf"
[ -f "$R/usr/lib/sysctl.d/60-crash-hook.conf" ] || { echo "customize: the crash hook moved; check the core pattern's order" >&2; exit 1; }
log "devices, display priorities and the USB link configured"

# --- 7. The session ----------------------------------------------------------------------------------------------
# The Frame's own: graphical.target starts sddm, which logs steamos in to gamescope-session.target (gamescope on
# SteamVR, SteamVR, the Steam client).
ln -sf /usr/lib/systemd/system/graphical.target "$R/etc/systemd/system/default.target"
# gamescope's session puts ENABLE_GAMESCOPE_WSI=1 into the user manager (gamescope-env-list), so SteamVR's compositor
# would load gamescope's WSI layer, which does not hook its direct-mode swapchain and fails its presents ("Gamescope WSI
# Layer Error: QueuePresentKHR: Attempting to present to a non-hooked swapchain"): the panel stays black although the
# display engine scans out. The layer's own off switch (DISABLE_GAMESCOPE_WSI in its manifest) keeps it out of SteamVR
# only; Steam and flat apps keep it through gamescope.
mkdir -p "$R/etc/systemd/user/steamvr.service.d"
printf '[Service]\nEnvironment=DISABLE_GAMESCOPE_WSI=1\n' > "$R/etc/systemd/user/steamvr.service.d/50-q3s.conf"
printf 'QUEST3S_STEAMOS_VERSION=%s\nBASED_ON=%s\n' "$Q3S_VERSION" "$(. "$R/etc/os-release"; echo "$PRETTY_NAME $BUILD_ID")" > "$R/etc/q3s-release"
log "session target set; $(tr '\n' ' ' < "$R/etc/q3s-release")"

# --- 8. Update stamps (last step) --------------------------------------------------------------------------------
# ldconfig.service and the other ConditionNeedsUpdate units run when /usr is newer than /etc/.updated and
# /var/.updated. The steps above change /usr, and /etc and /var are in RAM on the headset, so without these stamps
# ldconfig ran on every boot (4.8 s on the boot's critical path). Refresh the library cache here once, then write the
# stamps as systemd-update-done does: /usr's modification time, as the file's content and its own time. Nothing may
# change /usr after this step.
chroot "$R" ldconfig
for d in etc var; do
  printf '# This file was created by systemd-update-done. Its only\n# purpose is to hold a timestamp of the time this directory\n# was updated. See man:systemd-update-done.service(8).\nTIMESTAMP_NSEC=%s\n' \
    "$(stat -c %.9Y "$R/usr" | tr -d .)" > "$R/$d/.updated"
  touch -r "$R/usr" "$R/$d/.updated"
done
log "update stamps written ($(stat -c %y "$R/usr"))"
