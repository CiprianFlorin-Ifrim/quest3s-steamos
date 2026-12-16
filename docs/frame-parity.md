---
type: Reference Table
title: Steam Frame parity on the Quest 3S
description: A feature by feature comparison of the Steam Frame's SteamOS with the Quest 3S port, with the task or design for each gap.
status: draft
tags: [quest3s-steamos, parity]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T13:17:29Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T13:17:29Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:51:15Z
---

# Steam Frame parity on the Quest 3S

The objective is a Steam Frame experience on the Quest 3S. This page compares the Frame's image (SteamOS 20260922.5152327) with SteamOS on the Quest 3S feature by feature, and points to the task in [tasks.md](tasks.md) or the design in [design/](design/) for each gap. Updated 2026-12-16.

## Services

Every unit that the Frame's image enables is enabled on the Quest 3S too (compared on root image 105), except 12, and each of those is accounted for:

| Frame unit | On the Quest 3S |
|---|---|
| `adbd`, `adbd-pre`, `adbd-post`, `usb-gadget` | the Frame's USB device personality; the Quest's USB link is the init's |
| `etc.mount` | the init mounts the /etc overlay, as the Frame's initrd does (prd-15 W7) |
| `iris-driver-rebind`, `setubootenv`, `steamos-initrd-log-import`, `steamos-dump-info` | Frame hardware, U-Boot and its initrd |
| `steamvr-program-ble` | programs the Frame's own controller radio (`roy`, over SPI); the Quest has none |
| `steamvr-set-kernel-thread-priorities` | knows only the Frame's display threads; `q3s-display-priorities` does it for the Quest's |
| `systemd-timesyncd` | replaced by `q3s-timesync`, which steps the clock as Android does (prd-44) |

Added on the Quest 3S for its own hardware: `q3s-android` (Meta's services in the Android base), `q3s-wlan`, `q3s-bluetooth`, `q3s-speakers`, `q3s-microphones`, `q3s-power`, `q3s-charger`, `q3s-charge-notify`, `q3s-led`, `q3s-passthrough`, `q3s-sensorlock-guard`, `q3s-sensorlock-prompt`, `q3s-display-priorities`, `q3s-timesync`, `q3s-rtc-offset`, `q3s-screenshot`, `q3s-reboot-to-steamos`, and for development `sshd`, `systemd-networkd` (the USB link) and `debug-shell` (serial).

`steamvr-proxmicmute` (the Frame's proximity microphone mute) failed at start while the Quest had no sound card; now that the microphones work it starts and runs (checked on root image 105).

## Features

| Feature | Frame | Quest 3S now | Next |
|---|---|---|---|
| Display, lens, timing | its panels and lenses | Meta's lens model, Meta's eye buffer 1680x1760, Meta's photon timing, hidden area; black background as on the Frame | done (prd-31, prd-14) |
| Refresh rates | per app and in general | 72, 80, 90, 120 Hz; a change asks for a SteamVR restart, as on the Frame (vrcompositor cannot switch modes live) | the user checks each rate on the panel (task 51, postponed) |
| IPD | eye tracking and motorised lenses | the IPD slider read as Meta reads it; the lens stop follows live | the user's comparison at 58 mm (task 32, postponed) |
| Head tracking | its own SLAM | Meta's tracker in the Android base, 800 states/s, crash-free since q3s-timesync; live the moment the sensor lock opens (Meta's tracker waits warm in standby) | the drop to the floor's height a few seconds after the press (task 16.4.2; prd-18, prd-44, prd-16) |
| Sensor lock (cameras and microphones) | none | Meta's TrustZone sensor lock, as on Horizon: engaged at every cold start, Horizon's prompt in SteamVR, one press of the power button opens it | done (prd-16) |
| Floor and play space | per relocalized map, room setup | a standing universe on Meta's floor estimate, recenter works; the estimate sits below the real floor; no room setup | room setup and a universe per room (task 45, prd-45) |
| Controllers | Frame controllers | no Quest controllers here: the 3S firmware refuses Quest Pro controllers at pairing; gamepads over Bluetooth | task 17 with Touch Plus controllers (prd-17) |
| Hands | Frame hand tracking | two hand devices in SteamVR (skeleton retargeted from Meta's bones, pointer pose, pinch as trigger); Meta's hand engine at 60 Hz | the user's hand tests and a hand model (tasks 33.4 to 33.6, prd-33) |
| Headset button | dashboard, room view, head-gaze click | the Action button, plus hold to recenter | done (commit 7afe7f7) |
| Wear detection | its proximity sensor | worn and not worn from Meta's activity monitor, as on Horizon; SteamVR's standby follows | done (prd-35) |
| Passthrough, room view | its cameras through driver_cv and XRService, with a depth mesh of the room | the colour cameras through Meta's camera service (`q3s-passthrough`), natural colours, at the cameras' rate; a flat projection, so the two cameras' views meet in seams and depth looks wrong | a depth mesh from EVA's depth from stereo (task 49.3, prd-49) |
| Headset view camera | `steamvr-v4l2loopback` loads v4l2loopback (`/dev/video99`, "SteamVR"); `steamvr-v4l2cam` writes the headset view to it, so other programs can use what the wearer sees as a camera | v4l2loopback 0.13.2 built for our kernel (`kernel/build-v4l2loopback.sh`), the I/O model of the Frame's module; both units active on root image 105; when a program of the session user opens `/dev/video99`, v4l2cam writes the headset view (about 20 frames a second, 1920x1080); it carries the scene layer only, without the dashboard and overlays | whether the Frame's view includes overlays, which needs a Frame (task 47, postponed) |
| Audio | its codec | speakers through Meta's audio HAL as a PipeWire sink with Meta's volume curve; Steam's sounds and the volume keys work; microphones as a PipeWire source once the sensor lock is open | live speech and a 30-minute drift test (tasks 16.4.6, 16.5.3; prd-16) |
| Foveated rendering | eye-tracked FDM | SteamVR offers XR_FB_foveation and friends; Turnip has the FDM extensions | an end-to-end test with a foveated game (task 53, postponed) |
| Performance levels | steamos-manager profiles | Horizon's GPU and CPU levels while worn, released when not | Steam's 100 MHz GPU slider steps in the device tree, after stability tests (task 73, postponed; prd-46) |
| Steam's device settings | steamos-manager device file | a device file for the Quest 3S, with profiles from Meta's levels | done (prd-40) |
| Wi-Fi | iwd, WPA3 | Meta's driver; WPA3 on 2.4, 5 and 6 GHz; the saved network joins at boot | done (prd-15) |
| Bluetooth | its chip | the QCA6490, gamepads and BLE advertising work, pairings kept | pairing from Steam's own page, Switch-type pads (task 37, prd-37) |
| Battery and charging | its charger and status LED | the level in Steam and SteamVR, charge tiers (slow, normal, fast), a notice when a charger is plugged in, the charging state on the status LED while not worn | a check with a real charger (task 50.2, prd-50) |
| Time | NTP | stepped as Android does | done (prd-44) |
| Hardware video decoding | its decoder | V4L2 decoding on Meta's msm_vidc through a DMA-BUF shim: FFmpeg H.264 and HEVC and GStreamer H.264, bit-exact | GStreamer HEVC and VP9, FFmpeg VP9 (task 71.1, prd-71) |
| Android apps (Lepton) | podman containers, binder | the kernel has user/PID/net namespaces, binder and binderfs, overlayfs, FUSE, veth, TUN, BPF; not nf_tables; the Frame names its binder devices `anbox-*`, here binderfs can make them | a test once Steam installs Lepton for an Android title (task 57, prd-57) |
| PC VR streaming (VR Link) | the headset as a VR Link client over Wi-Fi | not tried; SteamVR's client decodes through V4L2, which the 3S has in hardware | a test with a PC running SteamVR (task 56, prd-56) |
| Motion estimation (motion smoothing, frame extrapolation) | vrcompositor loads `libArcturusPerception.so`, a client that sends the frames over Valve's private IPC to `XRService`, which computes the motion vectors on the Frame's DSP and EVA | off: "Failed to initialize motion estimation system!"; XRService cannot run here (SM8650 check, Valve's signed DSP images) | our own server for Valve's protocol, with motion vectors from Meta's EVA (task 52, prd-52) |
| Sleep and power button | suspend and resume; a tap sleeps, a hold opens the power menu | logind ignores the key as on the Frame; a tap that sleeps and a 1 s hold that opens Steam's power menu in VR are built and wait on the user's tests | Horizon's sleep with real power management (task 42, prd-42) |
