# Steam Frame parity on the Quest 3S

The objective is a Steam Frame experience on the Quest 3S. This page compares the Frame's image (SteamOS 20260922.5152327) with SteamOS on the Quest 3S feature by feature, and points to the task or design for each gap. Updated 2026-12-14.

## Services

Of the Frame's 159 enabled systemd units, the Quest's image has all but 12, and each of those is accounted for:

| Frame unit | On the Quest 3S |
|---|---|
| `adbd`, `adbd-pre`, `adbd-post`, `usb-gadget` | the Frame's USB device personality; the Quest's USB link is the init's |
| `etc.mount` | the init mounts the /etc overlay, as the Frame's initrd does (prd-15 W7) |
| `iris-driver-rebind`, `setubootenv`, `steamos-initrd-log-import`, `steamos-dump-info` | Frame hardware, U-Boot and its initrd |
| `steamvr-program-ble` | programs the Frame's own controller radio (`roy`, over SPI); the Quest has none |
| `steamvr-set-kernel-thread-priorities` | knows only the Frame's display threads; `q3s-display-priorities` does it for the Quest's |
| `systemd-timesyncd` | replaced by `q3s-timesync`, which steps the clock as Android does (prd-44) |

Failing at start, by design until their feature exists: `steamvr-proxmicmute` (needs the sound card).

## Features

| Feature | Frame | Quest 3S now | Next |
|---|---|---|---|
| Display, lens, timing | its panels and lenses | Meta's lens model, Meta's eye buffer 1680x1760, Meta's photon timing, hidden area | done (prd-31, prd-14) |
| Refresh rates | per app and in general | 72, 80, 90, 120 Hz; a change asks for a SteamVR restart, as on the Frame (vrcompositor cannot switch modes live) | the user checks each rate on the panel |
| IPD | eye tracking and motorised lenses | the IPD slider read as Meta reads it; the lens stop follows live | the user's check (task 32) |
| Head tracking | its own SLAM | Meta's tracker in the Android base, 800 states/s, crash-free since q3s-timesync | done (prd-18, prd-44) |
| Floor and play space | per relocalized map | none yet: windows at the wrong height, recenter has nothing to reset | prd-45, the user's choice and a worn test |
| Controllers | Frame controllers | no Quest controllers here; gamepads over Bluetooth | task 17 when controllers are available |
| Hands | Frame hand tracking | Meta's hand tracker runs; not yet in SteamVR | task 33, a test with the user's hands |
| Headset button | dashboard, room view, head-gaze click | the Action button, plus hold to recenter | done (commit 7afe7f7) |
| Proximity | its sensor | Meta's sensor service read, events enabled | the user's wear test (prd-35) |
| Passthrough, room view | its cameras through v4l2cam | none | the Quest's cameras through Meta's camera stack to SteamVR's camera interface (new task) |
| Headset view camera | `steamvr-v4l2loopback` loads v4l2loopback (`/dev/video99`, "SteamVR"); `steamvr-v4l2cam` writes the headset view to it, so other programs can use what the wearer sees as a camera | both units active: v4l2loopback 0.13.2 built for our kernel (`kernel/build-v4l2loopback.sh`), the I/O model of the Frame's module; v4l2cam acquires the headset view and writes frames; vrcompositor fills the headset view only while its overlay `system.HeadsetView` is visible, which nothing does here yet, so the frames are black; shown by a test client, the frames carry a picture (layouts and cross-process sharing checked) | confirm the picture with the headset worn, then find what shows the overlay on the Frame (task 47) |
| Audio | its codec | blocked on Meta's microphone privacy lock | the user's decision (prd-16) |
| Foveated rendering | eye-tracked FDM | SteamVR offers XR_FB_foveation and friends; Turnip has the FDM extensions | an end-to-end test with a foveated game |
| Performance levels | steamos-manager profiles | the GPU scales freely | prd-46, a worn reference in Android, then floors |
| Steam's device settings | steamos-manager device file | none | task 40, with the device identity decision |
| Wi-Fi | iwd, WPA3 | Meta's driver; WPA3-only needs Steam's "Force WPA Supplicant"; networks kept | the user's join test; the default backend decision |
| Bluetooth | its chip | the QCA6490, gamepads and BLE advertising work | done (prd-37) |
| Time | NTP | stepped as Android does | done (prd-44) |
| Android apps (Lepton) | podman containers, binder | the kernel has user/PID/net namespaces, binder and binderfs, overlayfs, FUSE, veth, TUN, BPF; not nf_tables; the Frame names its binder devices `anbox-*`, here binderfs can make them | a test once Steam installs Lepton for an Android title |
| PC VR streaming (VR Link) | the headset as a VR Link client over Wi-Fi | not tried; the client side is in SteamVR's own compositor and vrserver | a test with a PC running SteamVR |
| Motion estimation (motion smoothing, frame extrapolation) | Qualcomm CVP/EVA through `libArcturusPerception.so` (in the Frame's `drivers/cv`) | off: vrcompositor logs "Could not load .../drivers/cv/bin/linuxarm64/libArcturusPerception.so" and "Failed to initialize motion estimation system!"; the library left with the Frame's tracking driver; the XR2 Gen 2 has the CVP (EVA) block, which Meta's tracker in the Android base also uses | research: whether the library runs on this CVP and can share it with Meta's tracker |
| Sleep and power button | suspend and resume | the power button powers off | task 42 |
