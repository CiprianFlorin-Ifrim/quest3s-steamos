---
type: Design Document
title: Wi-Fi
description: How SteamOS joins Wi-Fi on the Quest 3S through Meta's QCA6490 driver, from Steam's own network settings.
status: stable
tags: [quest3s-steamos, design, wifi]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T03:12:35Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T03:12:35Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T09:53:08Z
---

# Wi-Fi (task 15)

## Need

SteamOS on the Quest 3S reaches the internet only over the USB link to the Mac (task 34). The headset must join Wi-Fi networks from Steam's own network settings, as the Frame does, with the headset's own MAC address, so that it works without the Mac's connection and Steam's setup can use Wi-Fi.

## What the headset has

- **Chip:** the QCA6490's WLAN on PCIe (`17cb:1103` at `0000:01:00.0`), device tree node `qcom,cnss-qca6490@b0000000` (`cal-file-prefix = "panther_pvt1.2_"`, self recovery on). No `cnss-daemon-support` property, so the firmware does not wait for a second QMI client.
- **Platform driver:** Meta's `cnss2` (with `cnss_prealloc`, `cnss_utils`, `cnss_nl`, `wlan_firmware_service`, `cnss_plat_ipc_qmi_svc`, `mhi`), loaded by the init with the other vendor_dlkm modules. It powers the chip, downloads the firmware and does the cold boot calibration.
- **WLAN driver:** Qualcomm's qcacld (`wlan.ko`) in vendor_dlkm. Its `modules.blocklist` lists it, so the boot-time pass (ours and Android's) does not load it.
- **Firmware:** `/vendor/firmware/qca6490/` (`amss20.bin`, `m3.bin`, `Data20.msc`, a board file per hardware revision), the driver's configuration `/vendor/firmware/wlan/qca_cld/WCNSS_qcom_cfg.ini` (a link to `/vendor/etc/wifi/`), and the MAC address `wlan_mac.bin` (a link to `/persist/wlan_mac.bin`).
- **On Android** (`/vendor/etc/init/hw/init.anorak.rc`): at post-fs-data `write /sys/kernel/cnss/fs_ready 1` (cold boot calibration) and `write /sys/kernel/cnss/recovery 1`; at boot `modprobe -a -d /vendor/lib/modules/ wlan country_code=0`; `cnss-daemon -n -l` as a late service; at shutdown `write /sys/kernel/shutdown_wlan/shutdown 1` and `stop cnss-daemon`. wpa_supplicant drives `wlan0`.

## What SteamOS has

- **The Frame's image:** NetworkManager with `wifi.backend=iwd` (iwd 2.17, started by D-Bus when NetworkManager asks for it), and Steam's network settings, which talk to NetworkManager.
- **Kernel:** iwd checks the kernel's crypto at start and exits when DES is missing (`CONFIG_CRYPTO_DES`, needed for MSCHAPv2); Meta's kernel does not build it. The Frame's kernel does. Everything else iwd needs (AF_ALG hash and skcipher, AES, CMAC, the SHA family, keyrings) is there.

## Design

1. **Kernel:** `CONFIG_CRYPTO_DES=y` in `kernel/steamos-3.config`, with the other drivers the Frame's kernel has and Meta's lacks (controllers, USB Ethernet, USB file systems, WireGuard). The CRC gate must still pass.
2. **Init:** move vendor_dlkm into the new root at `/vendor_dlkm`, as vendor already is, so that SteamOS can load the WLAN driver later in boot, as Android does.
3. **SteamOS: `q3s-wlan.service`**, before NetworkManager and iwd, Meta's steps in Meta's order:
   - `echo 1 > /sys/kernel/cnss/recovery` and `echo 1 > /sys/kernel/cnss/fs_ready`;
   - `insmod /vendor_dlkm/lib/modules/wlan.ko country_code=0` (its dependencies are already loaded);
   - at system shutdown only, `echo 1 > /sys/kernel/shutdown_wlan/shutdown`: cnss2 treats it as final (no more recovery or firmware work until reboot), so a plain stop of the service does not send it. NetworkManager is stopped by then.
4. **Network management:** NetworkManager as on the Frame, with the Wi-Fi backend Steam chooses: iwd by default, wpa_supplicant when Steam's developer setting "force WPA Supplicant" (`steamos_wifi_force_wpa_supplicant`) is on. Steam applies it through steamos-manager at every start (`SetWifiBackend`, which writes `/etc/NetworkManager/conf.d/99-valve-wifi-backend.conf`), so the image does not choose. Two properties of Qualcomm's driver matter:
   - iwd destroys the driver's `wlan0` at start and makes its own, which this driver does not make again when iwd stops (seen: `wlan0` gone after iwd stopped, back with `iw phy phy0 interface add wlan0 type managed`, with a different MAC). `/etc/iwd/main.conf` sets `[DriverQuirks] DefaultInterface=cnss_pci`, so iwd keeps the driver's interface and its MAC address from persist.
   - The driver leaves SAE (WPA3) to the supplicant through nl80211's external authentication, as Android's wpa_supplicant does it. iwd 2.17 does not support that ("SAE unsupported: cnss_pci needs CMD_EXTERNAL_AUTH"); wpa_supplicant 2.10 drops the driver's request (fixed upstream in 2.11), so the image has wpa_supplicant 2.12 (`wifi/build-wpa-supplicant.sh`). WPA2 and WPA2/WPA3 networks work with both backends; a WPA3-only network needs Steam's wpa_supplicant setting.

   `wlan0` is managed by default; Steam's network page lists the networks and connects. The USB link keeps its route metric 1024, so Wi-Fi (NetworkManager's 600) becomes the default route once it is up.
5. **cnss-daemon:** Meta's daemon runs in the Android base (`service cnss-daemon` in `androidbase/q3s-tracking.conf`), with the user, groups (wifi, inet, net_admin) and capability (`NET_ADMIN`) of its entry in `init.anorak.rc`. The supervisor reads that entry as Android's init does: `init.rc` imports `/vendor/etc/init/hw/init.${ro.hardware}.rc` (`init.panther.rc`), which imports `init.anorak.rc`. On this board the daemon does not keep calibration data: there is no cold boot calibration (no calibration messages from cnss2, `Host BDF config: ... CalDB: 0`, and the daemon's configuration `cnss_plat: MAC: 0 HW_TRC: 0 CAL: 0`). It answers the WLAN driver over the cld80211 netlink family and cnss2's platform QMI service: gateway neighbour reachability for roaming, throughput levels, hang events, and the list of access points with power save problems (`/data/vendor/wifi/iotap_ps.bin`). `q3s-androidbase` keeps `/data/vendor/wifi` across boots in `/var/lib/q3s/android/data/vendor/wifi` (moved from `/home/.q3s/android` with task 43; wifi:wifi 0770, as `init.anorak.rc` makes it); the rest of the base's `/data` stays in RAM. The MAC address does not come from the daemon: the driver reads `wlan/qca_cld/wlan_mac.bin`, which Meta's vendor partition links to `/persist/wlan_mac.bin`.
6. **Backend and WPA3:** Steam chooses the backend. Its client setting `steamos_wifi_force_wpa_supplicant` (Settings, Developer, "Force WPA Supplicant", off by default) is applied at every start through steamos-manager's `WifiBackend` property, which writes `/etc/NetworkManager/conf.d/99-valve-wifi-backend.conf` and restarts NetworkManager; steamos-manager has no default of its own and no device file key for it. iwd 2.17 cannot do WPA3's SAE on this driver: the driver has only `connect` (no `authenticate` command) and hands SAE to user space with `NL80211_CMD_EXTERNAL_AUTH`, which iwd does not implement (`SAE unsupported: %s needs CMD_EXTERNAL_AUTH for SAE`); wpa_supplicant 2.10 does. On the Frame iwd does SAE itself on its driver. So WPA2 and WPA2/WPA3 networks work with Steam's default (iwd), and WPA3-only networks need "Force WPA Supplicant", which Steam keeps in the home and applies at every start.
7. **Saved networks:** NetworkManager keeps them in `/etc/NetworkManager/system-connections`, iwd in `/var/lib/iwd`. As on the Frame, `/var` and `/etc` are kept across boots (initramfs/init, `setup_var_etc`): `/var` is `/home/.q3s/var` (the Frame's var partition), `/etc` is an overlay on `/var/lib/overlays/etc` with the options of SteamOS's initramfs hook `etc_overlay`, and SteamOS's offload mounts (`/var/log`, `/var/tmp`, `/var/lib/flatpak`, ...) bind their folders of `/home/.steamos/offload`.

## Verification

- **W1, kernel.** CRC gate: 0 mismatches over the 382 vendor modules. iwd starts and stays running (it refuses to start without DES).
- **W2, driver.** `wlan0` appears within a few seconds of the service; the firmware reports ready; the driver takes the MAC address from `wlan_mac.bin` (the same as on Android).
- **W3, scan.** NetworkManager shows `wlan0` as disconnected (not unavailable) and `nmcli dev wifi list` lists the networks around the headset.
- **W4, connect.** The headset joins the user's network from Steam's network settings and reaches the internet over it with the USB link's route still present. Needs the user (the network's password).
- **W6, cnss-daemon.** The daemon runs as on Android (user, groups, capability), cnss2 logs `CNSS Daemon connected`, the scan still works, and `/data/vendor/wifi` is the folder in the home, still there after a reboot.
- **W7, saved networks.** A saved network, Steam's backend file and the Bluetooth pairings are still there after a reboot; the home mounts with no ext4 recovery.
- **W5, no regression.** Bluetooth (same chip) still works, with Wi-Fi up; the headset returns to Android and Wi-Fi works there.

## Result (2026-12-14)

- W1: CRC gate 0 mismatches and 0 unresolved over the 382 vendor modules (kernel s38); iwd starts and stays running.
- W2: `q3s-wlan.service` loads the driver; `wlan0` appears about 2 s later, the firmware reports ready, and `wlan0` has the MAC address from persist (`Intf0MacAddress` in `wlan_mac.bin`, compared on the headset without printing it). It keeps it when iwd stops and starts again.
- W3: NetworkManager shows `wlan0` as disconnected; the scan lists the networks around the headset (16 to 75, WPA2, WPA2/WPA3 and WPA3 among them). With wpa_supplicant as the backend (set by hand for the check) the WPA3 networks are listed as such.
- W4: left for the user (the network's password).
- W5: Bluetooth runs with Wi-Fi up on the same chip. Android's Wi-Fi after a return is still to be checked.
- W6 (live, 2026-12-14, before the image): cnss-daemon runs as uid 1000 with groups 1010, 3003, 3005 and CapEff 0x1000 (NET_ADMIN); it connects to the WLPS and CNSS platform QMI services and registers; cnss2 logs `CNSS Daemon connected` and `MAC: 0 HW_TRC: 0 CAL: 0`; its socket `cnss_user_server` is in the kept folder; the scan lists 12 networks; head tracking unaffected. Fresh boot of root image 33: the same, with `CNSS Daemon connected` 19 s after boot, and the folder made before the reboot still in the home. On Android after the return, Wi-Fi is enabled and in connect mode (W5).
- W7 (2026-12-14, boot v33/v34, root image 34): first boot seeded `/home/.q3s/var`, moved the BlueZ pairings in, mounted the `/etc` overlay and made the offload folders; a test profile (`nmcli con add`, no password) and `99-valve-wifi-backend.conf` were in `/var/lib/overlays/etc/upper` and came back after `systemctl reboot` (through the reboot helper); both paired controllers kept; `EXT4-fs (nbd1)` mounted with no recovery after both reboots; NetworkManager, iwd, q3s-wlan, the Android base and BlueZ active; the only failed unit is the known `steamvr-v4l2loopback`. The earlier journal (`/home/.q3s/journal`, 1 GB) is merged into the offloaded `/var/log/journal` (19 boots listed).

## WPA3 join on 2.4 and 5 GHz (2026-12-14)

With wpa_supplicant 2.12 the headset joined the Wi-Fi 7 network on 6 GHz, but every join on 2.4 or 5 GHz failed (both the Wi-Fi 7 and the Wi-Fi 6 network, WPA3), and auto-connect failed at each boot.

Findings:
- The supplicant answers each `NL80211_CMD_EXTERNAL_AUTH` with an SAE commit, and the driver accepts the frame. qcacld then logs `Auth TX: fail (3)` for it and for each of its own retries: 3 is `WMI_MGMT_TX_COMP_TYPE_COMPLETE_NO_ACK`. The access point never acknowledges the frame, even at -50 dBm on 2.4 GHz, so no reply can come. The firmware then tries the next BSS of the network itself (a second `EXTERNAL_AUTH` for another BSSID), with the same result.
- Excluded: the frequency hint of 2.12 (qcacld sends a station's SAE frames on the session channel and ignores it, `lim_tx_mgmt_frame`); the TX rate (left to the firmware for SAE); the regulatory domain (GB, ETSI rules); the board data (the device tree's `cal-file-prefix` is `panther_pvt1.2_`, as on Android, so `panther_pvt1.2_bdwlan.elf` is loaded); NetworkManager's random scan MAC alone (joins work with it, see below).
- After `wlan0` was down for more than 250 ms, the driver's idle timer (`gInterfaceChangeWait`) powered the firmware down (`Psoc idle timeout elapsed; starting psoc shutdown`, cnss2 QMI disconnect), and the next `up` started it again. From then on every join worked: the Wi-Fi 6 network on 5 GHz (WPA3, 160 MHz HE-MCS 11, 2.4 Gbit/s, connectivity full) and the Wi-Fi 7 network on 6 GHz (the same rate), with `Auth TX: success (0)`, also with the random scan MAC on.
- At boot NetworkManager takes `wlan0` up about 0.3 s after the driver load, so the first firmware start is used. On Android, init loads the driver early and the framework turns Wi-Fi on later, so the idle timer powers the first start down before any use: Android's kernel log has the first start at 8.3 s (cnss2 state 0x3e00011), the idle power-down at 9.3 s, the second start at 13.7 s (state 0x3e00141, as ours after the restart) and the join on 6 GHz at 19.2 s with `Auth TX: success`. Why the first start does not work is inside the firmware; the design follows Android's order instead.

Design: `q3s-wlan.service` waits after the driver load, at most 10 s, until the idle timer has powered the first firmware start down (its log line, then cnss2's QMI disconnect); NetworkManager starts after the service and takes `wlan0` up on the second start.

Checks: (C1) on a cold boot of the image the service logs the power-down, and NetworkManager joins the saved network by itself with `Auth TX: success`; (C2) the same after a second boot; (C3) Android's own boot shows the idle power-down before Wi-Fi comes up.

Results: C1 and C2 passed on root image 42 (three cold boots): `q3s-wlan: first firmware start powered down after 1 s`, then NetworkManager joined the saved network by itself with `Auth TX: success`, 160 MHz HE-MCS 11 (2.4 Gbit/s), connectivity full. C3 passed (Android's log above).

## Backend on a new home, and the network chosen at boot (2026-12-14)

- New home: a new, empty home image served instead of the user's. The init copied the image's `/home` in, so `config.vdf` had `SteamOS/WifiForceWPASupplicant 1`. Steam started, wrote its own sections into the same file and kept the key, and logged `Set wifi force wpa supplicant: 1` twice. `99-valve-wifi-backend.conf` stayed `wifi.backend=wpa_supplicant`, NetworkManager started once (no backend switch), and iwd stayed inactive. Then the user's home was served again.
- Network at boot: NetworkManager starts the autoconnect profile that was used last (all priorities 0), as on SteamOS. The tests had left the Wi-Fi 6 profile as the last used. The Wi-Fi 7 profile was joined again, and a profile with an earlier wrong password for the same network (it can never connect) was deleted. On the next cold boot the headset joined the Wi-Fi 7 network by itself on 6 GHz (2.4 Gbit/s, connectivity full).

## Boot ordering (2026-12-16)

The wait above delayed the login session: NetworkManager and wpa_supplicant were ordered after `q3s-wlan.service`, both come before `network.target`, and the stock `systemd-user-sessions.service` comes after `network.target`, so sddm started about 4 s later at every boot.

Research: the two firmware starts are cnss2's driver probe (state bit `CNSS_DRIVER_LOADING`, 0x3e00011) and qcacld's idle restart (`CNSS_DRIVER_IDLE_RESTART` and `CNSS_DRIVER_PROBED`, 0x3e00141). Cold boot calibration is not in play: the device tree enables it (`qcom,wlan-cbc-enabled`) only for Meta's WCN7851 boards, and the log shows no calibration step. Both starts send the MAC address from `wlan_mac.bin` to the firmware the same way (`sme_set_custom_mac_addr`). The failed joins happen only on 2.4 and 5 GHz; the cause stays inside the firmware, and Android uses the same double start.

Design: NetworkManager and wpa_supplicant start at once. A udev rule (`/etc/udev/rules.d/87-q3s-wlan-nm.rules`) sets `NM_UNMANAGED=1` on `wlan0`, `p2p0` and `wifi-aware0` while `/run/q3s-wlan-ready` is missing. After the power-down the unit creates the flag, sends a udev change event (the property leaves udev's database, so a later NetworkManager restart keeps the interfaces managed) and tells NetworkManager with `nmcli device set wlan0 managed yes` (NetworkManager reads the property only when an interface appears). iwd manages interfaces by itself and still waits for the unit.

Result on image 89 (commit d7db9b3): userspace 5.8 s instead of 9.8 s, sddm at 20.3 s instead of 24.9 s, the sensor lock prompt at 26.3 s instead of 30.5 s; the join used the second firmware start (`Auth TX: success`) and Wi-Fi was connected at 31.6 s, as before. After a reset without a shutdown (sysrq, a crash, power loss) the access point still holds the old protected (PMF) association: it answers the first association with a comeback, the retry times out once, and the join takes about 2 s longer. A normal reboot deauthenticates on the way down (wpa_supplicant, reason 3) and the next join works at the first attempt (checked with systemctl reboot: Wi-Fi up at 29.5 s instead of 31.6 s); the development return to Android now signs off first (`nmcli device disconnect wlan0` before the sysrq reset; checked: first attempt, up at 29.75 s). After a real crash only the access point's own timeout can clear the old association.
