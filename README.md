---
type: Repository Guide
title: Quest 3S SteamOS
description: Port of the Steam Frame build of SteamOS to the Meta Quest 3S, for headsets with an unlocked bootloader.
status: draft
tags: [steamos, meta-quest-3s, linux, arm64]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-12T23:35:02Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-12T23:35:02Z
---

# Quest 3S SteamOS

This repository ports the Steam Frame build of SteamOS to the Meta Quest 3S, whose board name is `panther`. The port targets the small number of Quest 3S units in circulation with an unlocked bootloader. Unfortunately, a retail unit ships with a locked bootloader, and the port, therefore, does not apply to it. Do note the work in this repo is done in part manually and in part through agentic workflows and coding agents.

The usual way to play Steam games on a Quest is to stream them from a PC. This port runs SteamOS on the headset itself, with the same root file system as the Steam Frame. FEX translates x86 code to ARM64, Proton runs Windows games, and Mesa Turnip drives the Adreno 740 GPU.

The headset uses the Qualcomm XR2 Gen 2 chip, which Qualcomm names `anorak`. The nearest chip with mainline Linux support is the SM8550. Meta publishes the GPL kernel source for the Quest 3S, with the device trees for each board revision. Every write to the headset starts from a verified backup of every partition, and every new image boots from memory first.

| Area | Coverage |
|---|---|
| Headset | Meta Quest 3S, board `panther`, with an unlocked and critical unlocked bootloader |
| Firmware | Horizon OS userdebug builds and user builds, on either A/B slot |
| Kernel | Meta's GPL kernel for the Quest 3S, branch `oculus-quest3s-kernel-master` of `facebookincubator/oculus-linux-kernel` |
| Root file system | The SteamOS root file system of the Steam Frame, with Steam, SteamVR, gamescope, FEX and Mesa Turnip |
| Boot | An Android boot image, which the bootloader loads with `fastboot boot` |

## 1. Headset Check

    adb shell getprop ro.build.type               # userdebug or user
    adb shell getprop ro.boot.flash.locked        # 0 on an unlocked unit
    adb shell getprop ro.boot.verifiedbootstate   # orange on an unlocked unit
    adb reboot bootloader
    fastboot oem device-info                      # Device unlocked: true, Device critical unlocked: true
    fastboot getvar unlocked-reboot-count
    fastboot reboot

Each command reads a value and changes nothing. The check reboots the headset two times. The Android platform tools give `adb` and `fastboot`.

## 2. Concepts

**Unlocked unit.** A Quest 3S whose bootloader reports `Device unlocked: true`. The bootloader reads the unlock from a token that Meta signs for one serial number. Only Meta can make a token, and the token lets the bootloader load an image that Meta did not sign.

**Unlocked boot count.** The token carries a count of unlocked boots, and `fastboot oem device-info` reports it. The bootloader relocks the unit when the count reaches 0. On the reference unit, the count stayed at 99 after four reboots.

**Slot.** The headset holds two copies of its firmware, in slot `a` and slot `b`. The bootloader starts the active slot. Both slots share the `userdata` partition, and a user build of Android 14 cannot read the data of an Android 12 build.

## 3. Hardware

The reference unit is a `panther` PVT1.2 board. The live device tree and the drivers of Horizon OS v71 give each row.

| Block | Part | Mainline Linux |
|---|---|---|
| SoC | Qualcomm XR2 Gen 2, `qcom,anorak`, soc id 549, 6 Cortex-A78C cores | Not supported. The SM8550 is the nearest supported chip |
| GPU | Adreno 740v3, chip id `0x43050b00` | Mesa lists it as `FD740v3` |
| Display | One LCD, 1920x3664, two DSI links with DSC, 72 to 120 Hz | The `msm` driver supports DSI and DSC. A panel driver is absent |
| Backlight | A Meta backlight controller, with `mp3314a` and `tps65132` | Not supported |
| Wi-Fi | Qualcomm QCA6490, PCI `17cb:1103` | `ath11k` |
| Audio | Two `max98388` amplifiers, with the ADSP | `max98388` |
| USB | DWC3, with `pmic_glink` and `ucsi_glink` | Supported on the SM8550 |
| Battery | `bq27z561` fuel gauge | `bq27xxx` |
| SyncBoss | A Nordic nRF52833 on SPI, for the IMU, the controllers and camera sync | Not supported |

## 4. Rules

**Never relock the bootloader.** A relock needs a new token from Meta to undo, and a relocked unit with a userdebug build is reported to stop at boot.

**Never send these bootloader commands: `oem lock`, `oem lock critical`, `oem set-retail-device`, `oem set-production-mode`, `oem set-sensorlock`, `oem reset-devinfo`.** The strings of the bootloader show that they relock the unit, write a fuse or erase the unlock state.

**Back up every partition before the first write to the headset.** The `persist`, `frp` and `keystore` partitions are unique to each unit, and no firmware package holds them.

**Test each new image with `fastboot boot` before a flash.** The command loads the image into memory and writes nothing. A reboot returns the headset to its installed firmware.

**Never run the flash scripts of the Steam Frame image against the headset.** They are Qualcomm emergency download (EDL) tools, and they rewrite whole storage units of a different device.

**Never commit a binary from Valve or Meta.** The Steam Frame image and the Horizon OS firmware are proprietary. Each user supplies their own copy.

## 5. Status

SteamOS boots from memory with `fastboot boot`, with its root file system and home served from a Mac over the USB link. The designs and results are in `docs/design/`.

| Part | State |
|---|---|
| Display | SteamVR's compositor drives the panel in direct mode with Meta's lens model and the Frame's boot logo |
| Head tracking | Full 6DoF from Meta's tracking stack, which runs from the headset's own partitions in an isolated Android base |
| Steam | The Frame's session starts by itself; Steam's first-run setup finishes |
| Bluetooth | BlueZ on the QCA6490; gamepads pair from Steam and reconnect after a reboot |
| Wi-Fi | NetworkManager on Meta's WLAN driver, with the headset's own MAC address |
| Network over USB | The Mac's internet connection, as an alternative to Wi-Fi |
| Clock | Kept across boots from the hardware clock and an offset |
| Firewall | firewalld with the Frame's zones, on its iptables backend |
| Restart | A SteamOS restart comes back to SteamOS when the Mac runs `tools/reboot-to-steamos.py` |
| Worn and standby | Worn and not worn as Horizon decides them (Meta's activity monitor, the head pose for the pick-up); SteamVR goes to standby when the headset is put down and wakes when it is picked up |
| Clock levels | Horizon's GPU and CPU levels per state (worn, idle); Steam's performance settings (GPU level, profiles) through steamos-manager, merged with them |
| Link to the Mac | The root and home reconnect by themselves after a drop of the USB link; suspend is refused while they come over the link, and the serial console runs from memory |
| Crash files | A core file for every crash, kept 7 days in `/var/lib/q3s/cores` |
| Audio | The speakers play SteamOS's sound (PipeWire sink "Quest 3S Speakers" through Meta's audio HAL in the Android base); the microphones wait for a decision on Meta's sensor lock, which gates them in TrustZone |
| Cameras | The colour cameras feed SteamVR's room view through its own passthrough interface, as XRService does on the Frame (q3s-cambridge in the Android base, q3s-passthrough in the session): the dashboard's Room View button is enabled, and the compositor takes the frames at the camera rate, about 15 ms after capture; the cameras run only while the room view is on. The picture and its alignment are not checked yet |
| Floor | SteamVR's floor is the tracker's own floor estimate, so heights are above the real floor in every session; SteamVR runs in the Frame's chaperone universe, and a recenter updates its zero pose. Room setup is not checked yet |
| Mains frequency | The cameras and the tracker follow Meta's flicker sensor (50 or 60 Hz); from the second boot on the measured value is used from the start |
| IPD | The IPD panel; the lens model per IPD stop is being checked |
| Controllers | Quest Pro controllers cannot pair with the 3S (its firmware refuses them). Two Touch Plus devices with Valve's Oculus Touch profile wait, off, for the 3S's own controllers; poses are wired, buttons and haptics are not, and none of it is tested (no controller at hand) |
| Hands | Two SteamVR hand devices on Meta's hand tracking: an aim pose for the laser, a pinch as the trigger, and finger skeletons retargeted from Meta's hand onto SteamVR's reference hand. Not checked with a hand in view yet |
| Battery | Steam reads the charge and the charger state the Frame way (Valve's /run/vpower files, written by q3s-charger), so a plugged-in headset counts as on AC; the power LED waits for a decision |
| Room memory | The tracker's map store is kept across boots; saving a room map (an anchor through Meta's tracking console) waits for a test in a lit room |
| Sleep | Not yet: suspend is refused while the root comes over the USB link |

## 6. Running

Build, on a Mac with Docker (Colima) and a case-sensitive volume for the kernel tree:

    kernel/build-v71.sh                 # Meta's kernel with kernel/patches and kernel/steamos-*.config (inside docker/kernel-build)
    initramfs/build.sh <ramdisk.cpio>   # the init, the NBD client, the boot logo tool and the domain mapper
    tools/build-rootfs.sh <Frame root image> <root image>
    tools/make-home-image.sh <home image>

The kernel and the ramdisk go into a boot image made from the headset's own boot image (its header and command line, with `hci_uart.qca_soc=wcn6855` added). Run, with the headset on USB:

    tools/serve-rootfs.sh <root image>          # keep running; never stop it while SteamOS runs from it
    tools/serve-home.sh <home image>            # keep running
    tools/reboot-to-steamos.py <boot image>     # optional: SteamOS reboots come back to SteamOS
    tools/usb-internet.sh on                    # optional: the Mac's internet over the USB link
    fastboot boot <boot image>                  # from the bootloader (adb reboot bootloader)

To return to Android, reboot without `reboot-to-steamos.py` running, or power the headset off.

## 7. Limitations

| Limitation | Reason |
|---|---|
| Retail units are out of scope | A retail unit ships with a locked bootloader, and no public method unlocks it |
| The Steam Frame kernel does not boot on the headset | It supports the SM8650 alone, and it does not include `ath11k` for the QCA6490 |
| Head and controller tracking depend on Meta's software | Meta's tracking is closed software that runs in Horizon OS, and Meta does not publish its source |
| The repository holds no kernel, boot or root image | Each user builds them from their own copy of the Steam Frame image and the headset's firmware |
| USB devices cannot be plugged into the headset yet | The USB-C port carries the link to the Mac that serves the root file system |
