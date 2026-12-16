---
type: Design Document
title: Bluetooth and a gamepad
description: How SteamOS on the Quest 3S runs Bluetooth on the QCA6490, so that a gamepad pairs, works and reconnects.
status: draft
tags: [quest3s-steamos, design, bluetooth]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T23:04:08Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T23:04:08Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Bluetooth and a gamepad (task 37)

## Need

SteamOS on the Quest 3S has no input device. Steam's first-run setup stops on its first page ("plug in a controller"), and the Steam client and SteamVR cannot be used. The user has the headset and a Bluetooth gamepad, but not the Quest's controllers. So the first input is a Bluetooth gamepad, paired from Steam as on the Frame. The Quest controllers (task 17) follow in their own design: they reach the headset through Meta's own radio (SyncBoss), not Bluetooth.

## What the headset has

- **Chip:** Qualcomm QCA6490 (Wi-Fi and Bluetooth), device tree node `bt_qca6490` (`compatible = "qcom,qca6490"`), with its reset, software control and power rails.
- **Power:** Meta's `btpower` module (`drivers/bluetooth/btpower.c`, loaded from vendor_dlkm) owns those rails and pins. It offers two ways in: an rfkill switch named `bt_power` (unblocked = on), and the ioctl `BT_CMD_PWR_CTRL` (0xbfad) on `/dev/btpower`. Each keeps its own power state, and neither knows the other's.
- **UART:** `/dev/ttyHS0`, the port Meta's Bluetooth HAL (`android.hardware.bluetooth@1.0-impl-qti.so`) opens.
- **Firmware:** `/vendor/bt_firmware/image/`: `hpbtfw20.tlv`, `hpbtfw21.tlv` (patches), `hpnv20.bin`, `hpnv20g.bin`, `hpnv21.bin`, `hpnv21g.bin` (NVM configuration, two variants per chip version: the `g` files are for the chips from a second foundry). These are the names mainline Linux uses for this chip generation.
- **On Android**, Meta's HAL powers the chip through the `bt_power` rfkill switch (`PowerManager::ControlRfkill`, which writes the switch's `state`), loads the patch and the NVM over the UART itself, and gives the HCI to Android's Bluetooth stack.

## What SteamOS has

- **Kernel (our build of Meta's 5.10):** BlueZ's core and the Qualcomm UART driver are built in (`CONFIG_BT_HCIUART_QCA`, `CONFIG_BT_QCA`), with HID over Bluetooth and uhid. Its `hci_qca` knows the QCA6390 (`htbtfw*.tlv`), not this chip. Mainline Linux supports it as `QCA_WCN6855`.
- **The Frame's image:** BlueZ 5.79 (`bluetooth.service`, `btattach`, `bluetoothctl`), as on the Frame, and Steam's own Bluetooth settings and pairing screens, which talk to BlueZ over D-Bus.
- Nothing attaches the chip, so there is no `hci0`.

## Design

1. **Kernel: backport this chip's support into `hci_qca` and `btqca`** (built in, so the vendor modules' interfaces do not change; the CRC gate must still pass), from mainline 6.6:
   - a soc type `QCA_WCN6855`, handled as `QCA_QCA6390` is in our 5.10 code, with mainline's three additions for it: read the firmware build info, turn the chip's logging off, an HCI reset after the NVM;
   - the firmware names `qca/hpbtfw%02x.tlv` and `qca/hpnv%02x.bin`, and the `g` NVM when the SoC ID's upper byte is 0x12 (made by GlobalFoundries), as Linux 6.18 chooses (`qca_get_nvm_name_by_board`). Linux 6.18 also looks for a per-board NVM (`hpnv21g.bNN`) first; Meta ships none, so the backport takes the plain names;
   - the attach path without a device tree node (line discipline, `btattach`): `hci_qca` assumes the oldest chip (ROME) there. A parameter of the built-in driver, `hci_uart.qca_soc=wcn6855` on the kernel command line, selects the chip. Power stays with `btpower`;
   - in-band sleep and deep sleep off (the NVM's HCI tag 17 bit 7 and tag 27 bit 0 cleared, and no in-band sleep at the host): with them on, the chip timed out the first commands from BlueZ after its setup. The chip stays awake while the service runs. The UART must then stay awake too: the service sets its runtime power management to `on` (it suspended after 150 ms, and events from the chip were lost) and back to `auto` when it stops.
2. **SteamOS: `q3s-bluetooth.service`**, before `bluetooth.service`:
   - power the chip on through the `bt_power` rfkill switch, as Meta's HAL does (`q3s-bt power on|off` writes the switch's state and reads it back, because rfkill keeps the old state when the driver fails), and off when the service stops. The ioctl is never used: Steam runs `rfkill unblock bluetooth` whenever its Bluetooth setting is on, and with the chip powered through the ioctl that unblock powered it a second time; the second power on fails on the reset GPIO, and btpower's error path then frees the GPIO and turns the clock, the regulators and the shared ICNSS pins off under the running controller (the headset hung and reset about 75 s later);
   - follow the switch when someone else changes it (`q3s-bt-rfkill`, run by udev on a change of `bt_power`): a block (airplane mode, `rfkill block bluetooth`) cuts the chip's power, so the service stops; an unblock starts the service again, which loads the firmware fresh. The service's own changes happen while it starts or stops and are ignored;
   - `btattach -B /dev/ttyHS0 -P qca -S 115200`; `hci_qca` then loads the firmware and switches the UART to 3 Mbit/s;
   - the headset's own address in the NVM, as Qualcomm's HAL does: `q3s-bt nvm` writes the address from `/persist/bluetooth/.bt_nv.bin` (read by Meta's libbtnv; one item, id 1, 6 bytes, in the NVM's byte order, checked against the address Android reports) into the BD_ADDR tag (2) of copies of Meta's NVM files, in place of the links, before the chip loads them. The copies are in the root's RAM layer. Without it the controller keeps the default address in Meta's NVM, the same on every headset. Setting the address later through the kernel's management interface would need the controller powered off and on again after its setup; the controller did not answer the management interface after that on this kernel.
   - The service is started by `multi-user.target`: `bluetooth.target` starts only when a Bluetooth device exists, which this service makes.
   - The firmware is found through links in the root image, `/usr/lib/firmware/qca/hp*` to `/vendor/bt_firmware/image/hp*`: Meta's files stay on the headset and are not copied into the image.
3. **Pairing and use:** BlueZ and Steam as on the Frame: the gamepad is paired from Steam's Bluetooth settings (or `bluetoothctl`), and Steam Input reads it through hidraw and evdev.


## Verification

- **G1, kernel.** The CRC gate shows no change for the vendor modules; the kernel boots as before.
- **G2, controller.** `hci0` appears; the kernel log shows the patch and the NVM that Meta's HAL uses, and "QCA setup on UART is completed"; `bluetoothctl show` reports the controller powered.
- **G3, scan and pair.** A scan lists nearby devices; the user's gamepad, in pairing mode, pairs and connects, and an input device appears for it.
- **G4, Steam.** The gamepad moves through Steam's first-run setup on the headset. Only the user's confirmation counts.
- **G5, no regression.** The boot time, the boot logo, the session and tracking are as before; the headset returns to Android, and Bluetooth still works on Android.

## Result (2026-12-14)

- G1: the CRC gate shows 0 mismatches over the 382 vendor modules; the kernel boots as before (boot image v25e, `hci_uart.qca_soc=wcn6855` on its command line).
- G2: `hci0` comes up about 1.5 s after the service starts: SoC 0x400c0210, ROM 0x201, so `qca/hpbtfw21.tlv` and `qca/hpnv21.bin` (not the GlobalFoundries variant), firmware build BTFW.HSP.2.1.0, "QCA setup on UART is completed". The controller has the headset's own address (the same as in persist and on Android). Powering it off and on through BlueZ works.
- G3: an 8 s scan finds 21 devices; the user's gamepad ("Pro Controller", class 0x2508) pairs, bonds and connects over BR/EDR with HID, and an input device and a hidraw node appear for it. Bonding works with the Frame's own BlueZ configuration (no `AlwaysPairable`).
- G4: the gamepad moves through Steam's first-run setup on the headset (user).
- Left for later: in-band sleep that works (less power while Bluetooth is on), and pairing from Steam's own Bluetooth settings.

Tried first and dropped: setting the address after the setup through the kernel's management interface (Set Public Address), with the controller held unconfigured. On this kernel the controller then needed a power off and on after its setup, and after that it did not answer.


## Result, the resets (2026-12-14)

The headset reset itself (PMIC: PS_HOLD, hard reset; pstore empty) about 75 s after Bluetooth was switched on from Steam. A bisect over the root image and the boot image (rounds with and without the clock step of v26) seemed to clear both, because none of its rounds ran an `rfkill unblock`. The hang logs showed the cause: Steam's `rfkill unblock bluetooth`, then `bt_configure_gpios: unable to request gpio 409 (-16)` and `bt_power gpio config failed`, then camera, SPI and I2C timeouts. The design above (power through the switch, follow the switch) fixed it (commit a9c98a3). Checked on the headset: Steam's unblock (seen five times) and one by hand change nothing; a block stops the service and an unblock brings `hci0` back with the firmware loaded in 1.2 s; BlueZ power on succeeds; a scan finds 19 devices; no GPIO failure and no bus timeout in 6 minutes.

## Result, LE advertising (2026-12-14)

The adapter had no LE advertising manager (only the central role; bluetoothd: "Failed to read advertising features: Not Supported"). Valve's `main.conf` enables the kernel's experimental LL privacy (`KernelExperimental = 15c0a148-...`), and on 5.10 that disables LE advertising (`read_adv_features` in `net/bluetooth/mgmt.c`). The image comments that line out (commit after cb3bba8); `Privacy = device` stays, with host-based random addresses. After a fresh boot: LEAdvertisingManager1 with 16 instances, central and peripheral roles. Steam's BLE login advertisement (a non-connectable broadcast with 128-bit service data, rotated about every 21 s) now registers, but most rotations were refused with Invalid Parameters (0x0d). btmon: LE Set Extended Advertising Enable failed with Invalid HCI Command Parameters (0x12), because 5.10's `use_ll_privacy()` follows the controller's capability alone, so the kernel advertised with own address type 0x03 (controller-resolved, with no local IRK in the resolving list) and sent no LE Set Advertising Set Random Address. Kernel patch 0005 uses LL privacy only when enabled (kernel s41): 13 rotations, 0 failures, an advertisement active in every sample, own address type 0x01 with the set's random address.
