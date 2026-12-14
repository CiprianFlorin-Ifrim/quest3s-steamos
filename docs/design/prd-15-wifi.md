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
   - The driver leaves SAE (WPA3) to the supplicant through nl80211's external authentication, as Android's wpa_supplicant does it. iwd 2.17 does not support that ("SAE unsupported: cnss_pci needs CMD_EXTERNAL_AUTH"); wpa_supplicant 2.10 does. WPA2 and WPA2/WPA3 networks work with both backends; a WPA3-only network needs Steam's wpa_supplicant setting.

   `wlan0` is managed by default; Steam's network page lists the networks and connects. The USB link keeps its route metric 1024, so Wi-Fi (NetworkManager's 600) becomes the default route once it is up.
5. **cnss-daemon:** not run in this step. On this board it only keeps the cold boot calibration data between boots (`/data/vendor/wifi/wlfw_cal_*.bin`, served to cnss2 over its platform QMI service) and relays driver logs. Without it cnss2 calibrates at every boot. Running Meta's daemon needs the Android base (it is a bionic program); it is a separate step, with the calibration data kept in the home.

## Verification

- **W1, kernel.** CRC gate: 0 mismatches over the 382 vendor modules. iwd starts and stays running (it refuses to start without DES).
- **W2, driver.** `wlan0` appears within a few seconds of the service; the firmware reports ready; the driver takes the MAC address from `wlan_mac.bin` (the same as on Android).
- **W3, scan.** NetworkManager shows `wlan0` as disconnected (not unavailable) and `nmcli dev wifi list` lists the networks around the headset.
- **W4, connect.** The headset joins the user's network from Steam's network settings and reaches the internet over it with the USB link's route still present. Needs the user (the network's password).
- **W5, no regression.** Bluetooth (same chip) still works, with Wi-Fi up; the headset returns to Android and Wi-Fi works there.

## Result (2026-12-14)

- W1: CRC gate 0 mismatches and 0 unresolved over the 382 vendor modules (kernel s38); iwd starts and stays running.
- W2: `q3s-wlan.service` loads the driver; `wlan0` appears about 2 s later, the firmware reports ready, and `wlan0` has the MAC address from persist (`Intf0MacAddress` in `wlan_mac.bin`, compared on the headset without printing it). It keeps it when iwd stops and starts again.
- W3: NetworkManager shows `wlan0` as disconnected; the scan lists the networks around the headset (16 to 75, WPA2, WPA2/WPA3 and WPA3 among them). With wpa_supplicant as the backend (set by hand for the check) the WPA3 networks are listed as such.
- W4: left for the user (the network's password).
- W5: Bluetooth runs with Wi-Fi up on the same chip. Android's Wi-Fi after a return is still to be checked.
