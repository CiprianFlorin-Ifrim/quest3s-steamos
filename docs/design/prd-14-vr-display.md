---
type: Design Document
title: VR display
description: How SteamVR's compositor drives the Quest 3S panel in direct mode through Mesa Turnip on KGSL, as on the Steam Frame.
status: stable
tags: [quest3s-steamos, design, display]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T06:17:51Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T06:17:51Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# VR display (task 14)

Built in tasks 25 to 31.

Status: approved 2026-12-13. Corrected 2026-12-13: one 1920-wide plane does not show correctly on this panel; `wsi_display` needs a two-plane split (task 26.7).

## Goal

SteamVR's compositor shows VR frames on the Quest 3S panel the way it does on the Steam Frame, and gamescope brings Steam's interface and flat apps into VR as overlays, as on the Frame. A flat desktop on the panel is not a goal.

Rule for every part: use what Meta's Quest 3S firmware or the Frame image already provides; else change configuration; write new code only for the gaps.

## How the Frame does it

Evidence: the Frame's root file system (rootfs-A of the Steam Frame image).

- **vrcompositor owns the display through Vulkan direct mode.** It uses `VK_KHR_display`, `VK_EXT_acquire_drm_display`, `VK_EXT_display_control` and `VK_EXT_display_surface_counter`, with its vblank thread on `vkRegisterDisplayEventEXT`. Mesa Turnip's display code (`wsi_display`) does the KMS work: atomic commits, page-flip events and CRTC sequence events on `card0` (upstream `drm/msm`). No display daemon and no extra Vulkan layer sit in this path.
- **gamescope runs `--backend openvr`** and never touches KMS. Steam's interface and flat games become SteamVR overlays. It is started by `gamescope-session.service`; SteamVR by `steamvr.service` (`vrcmd --background --waitforquit`); Steam by `steam.service` with `-deckard -gamepadui -steamos3 -vrgamepadui`.
- **SteamVR 2.17.10 is in the image** at `/opt/steamvr`. The HMD driver `drivers/cv/driver_cv.so` is tied to Frame hardware. Per-unit calibration comes from `/persist/device_config.json`.
- **vrcompositor runs with** `TU_DEBUG=sysmem,preempt` and CAP_SYS_NICE for high-priority queues. A script sets real-time priority on the display and GPU kernel threads.

## Designs we do not follow

A display design with our own program in charge of the panel (a KMS daemon) and a fake `VK_KHR_display` given to vrcompositor from a Vulkan layer would need what the 3S does not: on the 3S we measured with `q3s-kms` that two half-width planes show a correct picture, an atomic modeset works from the off state, and flips are exact at 90, 120, 80 and 72 Hz. One 1920-wide plane does not show correctly (correction of 2026-12-13, see below). Mesa's real display code with only the changes the panel needs is the Frame's own design, so we keep it.

Rules we keep for the display path: free a scanout buffer only after the next flip (SDE reads the lower half after the flip event); lock pacing to real flip times; change rate only through the driver's own modes; real-time priority for the display path; KGSL for the GPU, because its draw-level preemption keeps the compositor on time; SteamVR's Frame checks (`drivers/cv`, the SM8650 model string) need handling.

## Chosen design: real direct mode, as on the Frame

vrcompositor drives the panel itself through Mesa's `wsi_display`, on our Turnip with the KGSL backend. Checked against the sources:

- `wsi_display` makes one atomic commit with one full-screen plane (`src/vulkan/wsi/wsi_common_display.c`, `drm_atomic_commit`). SDE accepts that commit but shows only a strip of the frame: the panel needs one plane per layer mixer, two half-width planes, as Android's composer uses. So `wsi_display` must split its scanout across two planes (task 26.7). This is a change inside Mesa's display code, and vrcompositor still drives the panel itself.
- Without `IN_FORMATS` (SDE planes have none), `wsi_display` uses no modifiers and adds the framebuffer without them, which SDE accepts for linear buffers.
- `wsi_display` uses `drmCrtcQueueSequence` for vblank events. SDE implements `enable_vblank` and calls `drm_crtc_handle_vblank` (`techpack/display/msm/sde/sde_crtc.c:3316`, `msm_drv.c:892`). The flip events had no timestamp in our test only because nothing had enabled vblank interrupts; the sequence ioctls enable them. To verify (V2).

## Parts

### Use as it is

| Part | Source |
|---|---|
| Display driver, panel, DSC, backlight strobing, refresh modes 72-120 Hz | Meta's `msm_drm` and odm_dlkm modules (already loading) |
| GPU kernel driver, GPU firmware | Meta's `msm_kgsl`, `a740v3_*`, `gmu_gen70200.bin` |
| Hardware vsync and backlight timing | Meta's sysfs: `/sys/class/drm/card0-sde-crtc-0/{vsync_event,backlight_timing,vsync_timing}` |
| Per-unit calibration | `/persist/calibration/display/screen_offset.json` (eye decenter at three IPDs), `uniformity.json` |
| CAC constants | `vendor_a/build.prop` (`vendor.display.cac_*`) |
| SteamVR, gamescope, Steam, session units | Frame image (`/opt/steamvr`, `gamescope-session.service`, `steamvr.service`, `steam.service`) |
| Brightness | `panel0-backlight` (works, confirmed by eye) |

### Configuration

1. **Init:** keep `vendor_a` (GPU firmware) and `persist` (calibration) mounted read only in SteamOS. Today `/vendor` is gone after `switch_root`.
2. **Device permissions:** udev rules so user `steamos` can open `/dev/kgsl-3d0` (root 0600 today) and write `panel0-backlight`, as the Frame's `99-gpu-permissions.rules` and `99-backlight.rules` do for its devices.
3. **Real-time priorities:** the Frame's `set_kernel_thread_priorities.sh`, with the SDE thread names (`crtc_event`, `crtc_commit`, `kgsl` workers).
4. **Session:** boot to the Frame's `gamescope-session.target` as user `steamos` instead of `multi-user.target`, with our masks kept for Frame-only hardware services. SteamVR must run in the user's systemd manager, as the Frame's `steamvr.service` does: SDL asks rtkit (the Frame's `rtkit-limits.conf`, maximum priority 80) for the compositor's real-time threads only when a session bus exists.
5. **SteamVR settings:** a driver settings file with `forcedDriver`, `motionSmoothing` off, refresh rate, and the compositor's `TU_DEBUG` (start from the Frame's `sysmem,preempt`). Hide `drivers/cv` and handle the SM8650 model check in SteamVR's mount namespace. The HMD driver names an additional settings file (`Prop_AdditionalDeviceSettingsPath_String`, as the Frame's `frame_hmd_additional.vrsettings`) that turns on `enableLinuxVulkanAsync`: vrcompositor fetches its compute queue only in async mode.
6. **Mesa build:** Valve's Mesa commit (`26.3.0-devel 8aa73b4b19`) if it is public, else the nearest upstream, built with `-Dfreedreno-kmds=msm,kgsl` plus zink, installed over the Frame's Mesa in the root overlay.
7. **Kernel options:** `CONFIG_SYSVIPC` for SteamVR's semaphores, kept CRC-compatible by `kernel/patches/0002` (the `task_struct` fields go into the KABI padding).

### New code

| Part | Language | What it does |
|---|---|---|
| Turnip KGSL display support (done, `mesa/patches/0001`) | C++ (Mesa's file language) | Accept instances with `VK_KHR_display` (stock KGSL Turnip refuses them, `tu_knl_kgsl.cc:2108`). Open `card0` as the display fd when the instance enables it, as the msm backend does. Report `card0` and `renderD128` through `VK_EXT_physical_device_drm`, found by driver name `msm_drm`, not by environment variables. Let the WSI treat that node as its own. Replaces the test patch from today. |
| Turnip KGSL shared timeline semaphores (done, `mesa/patches/0003`) | C++ | `OPAQUE_FD` export and import of timeline semaphores, which SteamVR needs between processes. Back them with KGSL's kernel timelines (`IOCTL_KGSL_TIMELINE_*`; IDs are global per device, fences come out as sync files), not with polled shared memory. |
| Turnip KGSL queue priorities (done, `mesa/patches/0004`) | C++ | `VK_EXT_global_priority` mapped to KGSL context priority, so vrcompositor's queue preempts Steam's rendering. Today Turnip KGSL has one priority (`submitqueue_priority_count = 1`). |
| Display WSI split | C | `wsi_display` scans out one plane per layer mixer when SDE's `mode_properties` blob names a dual-pipe topology (done, `mesa/patches/0002`). |
| Display WSI bring-up (done, `mesa/patches/0005`) | C | `wsi_display` turns the panel on when the swapchain is created, not at the first present. The panel takes 454 ms to turn on; inside the first present, vrcompositor's real-time render thread waited that long for a vblank and got SIGXCPU. |
| Query wait in the kernel (done, `mesa/patches/0007`) | C | Turnip waited for a query result by busy polling; right after a standby the GPU first had to wake, the wait ran over 100 ms, and vrcompositor's real-time render thread (RLIMIT_RTTIME 100 ms) got SIGXCPU, which restarted the session. Now it blocks on each queue's last submission (KGSL timestamp wait). 40 of 40 wakes passed; 2 of 20 crashed before. |
| Mesa loader mapping | C | `msm_drm` maps to zink, so GBM, EGL and GLX (Xwayland, Steam's CEF) run on Turnip. |
| dma-buf sync-file ioctls (done, `kernel/patches/0001`) | C (kernel) | Backport of Linux 6.0's `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` and `IMPORT_SYNC_FILE` into the built-in dma-buf code. gamescope and the Vulkan WSI need them. Must pass the CRC gate (no exported structure changes). |
| SteamVR HMD driver (first stage done, `steamvr/driver_q3s`) | C++ (the OpenVR driver interface is C++ only) | The display component: 1920x3664, eyes stacked (left in the upper half), rotation 270, FOV, the lens distortion with per-channel CAC, the decenter from `screen_offset.json`, the EDID vendor and product so vrcompositor picks DSI-1, refresh rates, vsync to photons from `backlight_timing`. Poses come later from tracking (tasks 17, 18). |

### Not done, with the reason

- No KMS daemon and no fake `VK_KHR_display` layer: the real path works on SDE (see above).
- No gamescope DRM backend: on the Frame, gamescope does not touch KMS.
- No splash takeover, masked suspend or panel-timing patches: the 3S measurements make them unnecessary. The two-plane split is needed, inside `wsi_display`.
- `q3s-kms` stays a test and bring-up tool. It is not in the VR path.
- Hardware CAC planes and display foveation in SDE: possible later as GPU savings. Meta's composer uses them (four planes per mixer half); `wsi_display` will use two (one per mixer half).

## Checks before each part

Each is a short test of a stated expectation, not an exploration.

| Id | Expectation | Test |
|---|---|---|
| V1 | `msm_drm` imports a Turnip-KGSL dma-buf (PRIME) and scans out a linear image from it | `vkcube --wsi display` from the Frame image, with Turnip display support |
| V2 | Flip events carry timestamps once vblank interrupts are on; they match `/sys/class/drm/card0-sde-crtc-0/vsync_event` | `q3s-kms flip` with a CRTC sequence request first |
| V3 | No stale lower-half picture when `wsi_display` reuses a buffer after one flip | `vkcube --wsi display` and SteamVR's compositor, by eye |
| V4 | A KGSL timeline created by one process can be waited on and signalled by another | Read `kgsl_timeline.c` access rules first, then a two-process test |
| V5 | vrcompositor selects DSI-1 by the EDID values the HMD driver reports | vrcompositor log. Result 2026-12-13: vrcompositor 2.17.10 selects by the window size from `GetWindowBounds` (or a display named "Valve Corporation"), not by EDID; it selects DSI-1 at 1920x3664 at 90 Hz and shows the SteamVR scene (screen grab, and confirmed by the user on the panel) |
| V6 | The lens model | Not per unit. Corrected 2026-12-13: Meta's runtime is in the system partition, inside `system/priv-app/VrDriver/VrDriver.apk` (`libvrruntimeservice.so`, `libvrapiimpl.so`); see prd-31. Earlier note: Meta's runtime is the updatable app `com.oculus.vrruntimeservice` on userdata. Persist holds the per-unit decenter for the three IPD stops (`screen_offset.json`); `vendor_a/build.prop` holds the SDE hardware CAC constants (`vendor.display.cac_*`). Derive the geometric model from the runtime app (read from Android) or measure it. Open: method to be chosen by the user |

## Order of work

1. Init configuration (vendor and persist mounts), device permissions.
2. Mesa from Valve's commit with the Turnip KGSL display patch; checks V1, V2, V3.
3. dma-buf sync-file backport, CRC gate, boot test.
4. Turnip KGSL shared timeline semaphores (check V4 first) and queue priorities.
5. Mesa loader mapping to zink.
6. SteamVR settings and the Frame session; vrcompositor up in direct mode with a minimal HMD driver (fixed pose); check V5.
7. HMD driver display and lens model (V6), then tracking and controllers (tasks 17, 18).
