---
type: Design Document
title: A light image
description: Which processes and services on SteamOS and in the Android base cost CPU, memory and wakeups, and what to trim.
status: draft
tags: [quest3s-steamos, design, performance]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-16T06:29:47Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-16T06:29:47Z
---

# A light image (task 75)

## Need

The Steam Frame is much more powerful than the Quest 3S. SteamOS and our services must use as little CPU, memory and power as possible, so the headset's headroom goes to SteamVR and games: find unneeded or unoptimised processes and services, remove or tune them, and measure before and after.

## First measurement (2026-12-16, image 84, idle)

Conditions: SteamOS just booted (3 min), Meta's sensor lock engaged (camera services warm in STANDBY, no tracking), the headset lying on the desk (SteamVR in standby), the Mac's USB supply.

- **Load and memory:** load average 0.88; 3591 MiB used of 7756 MiB, 4165 MiB available.
- **CPU over 5 s:** Steam's web helpers 5.2 % and 4.0 %, vrserver 2.0 %, steam 1.4 %, vrwebhelper 1.2 %, mangoapp 1.0 %, vrcompositor 1.0 %, two more vrwebhelpers 1.0 % each, gamescope 0.8 %; everything of ours under 0.5 %.
- **Memory (RSS):** Steam's web helpers (Chromium, 9 processes) about 1.3 GiB; SteamVR's vrwebhelper (Chromium, 9 processes: dashboard, system UI, keyboard, bindings, notifications, desktop settings) about 1 GiB; steam 214 MiB; vrcompositor 162 MiB; mangoapp 83 MiB; Xwayland 75 MiB.
- **The Android base:** 487 MiB in all, of which trackingservice 128, mrsystemservice 80, the sensors HAL 63, the audio HAL 21, trackingfidelityservice 17, Meta's telemetry HAL 16, the flicker HAL 14, calibration_svr 11; our own programs 2 to 3 MiB each.
- **System services running:** avahi-daemon, bluetooth, dbus-broker, debug-shell (ours: a rescue shell on the USB serial gadget only, 61 KiB), firewalld, gpu-trace (Valve's GPU performance capture, a Python daemon, 25 MiB resident, idle after start), NetworkManager, polkit, our q3s units, rtkit, sddm, seatd, softapmanager (the Frame's hotspot manager), sshd, steamos-manager, systemd's own, udisks2 (13 MiB), upower, wpa_supplicant.
- **User services running:** the Frame's gamescope session (gamescope, ibus, at-spi accessibility bus, portals, pidbridge, steam-notif-daemon, steamos-powerbuttond, steamvr, steamvr-logs, steamvr-proxmicmute, steamvr-v4l2cam), PipeWire with WirePlumber and pipewire-pulse, and ours (q3s-speakers, q3s-microphones, q3s-passthrough, q3s-sensorlock-prompt, q3s-charge-notify).

## Reading

- At idle the image is already light on CPU: what runs is Steam's and SteamVR's own interface (Chromium) and the compositor. Our services and the Android base use little CPU; the base's memory is mostly Meta's tracking stack, which SteamOS needs.
- The large memory users are Valve's (Steam's and SteamVR's web helpers). They are the same on the Frame; changing them means changing how Steam and SteamVR start their interfaces.

## Candidates (decisions for the user; none removed yet)

1. **gpu-trace** (Valve's GPU performance capture daemon): 25 MiB and a Python start-up at every boot; used only when a performance trace is captured. Option: start it on demand instead of at boot.
2. **SteamVR's desktop settings web helper** (vrwebhelper_settings_desktop) and the binding helpers: needed only when opened. Option: find whether SteamVR can start them on demand.
3. **Meta's telemetry HAL** (16 MiB, task 72): nothing uploads here; option: keep it from starting.
4. **avahi-daemon, softapmanager, udisks2, the at-spi accessibility bus:** small; the Frame runs them for network discovery, its hotspot, storage and accessibility. Keep for the Frame's features unless the user prefers otherwise.

## Next

- Measure under load (worn, tracking, the dashboard, a game) with the CPU clusters' time per process and the wakeups per second, which matter more than idle numbers.
- The user's decisions on the candidates above.
