---
type: Design Document
title: Screenshots of both lenses
description: How q3s-screenshot captures both eyes exactly as the panel shows them, from the compositor's scanout framebuffer.
status: stable
tags: [quest3s-steamos, design, display, tools]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T19:04:22Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T19:04:22Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Screenshots of both lenses (task 77)

## Need

The user asked for screenshots like Horizon's capture of both lenses, so that what the headset shows can be shown instead of described. A capture must show exactly what the panel shows: both eyes, after the lens correction, at the panel's resolution.

## Findings

- SteamVR's compositor drives the panel directly (VK_KHR_display on our Mesa) and scans out one framebuffer for the whole panel: 1920 x 3664, XRGB8888, modifier 0 (linear), two planes each showing one half (debugfs `dri/0/state`). Linear memory needs no GPU copy: the CPU can read it.
- KMS hands a framebuffer's buffer handle only to CAP_SYS_ADMIN (`DRM_IOCTL_MODE_GETFB2`), and lists primary planes only after `DRM_CLIENT_CAP_UNIVERSAL_PLANES`. So the capture runs as root.
- The mapping is uncached: reading it column by column (to turn the eyes upright) took 0.4 s and tore. One sequential copy, then the rotation from RAM, is fast. The compositor writes a framebuffer only after the display has moved on from it, so a copy is consistent if the same framebuffer is still on screen when the copy ends.
- Steam's own screenshot (Steam + R1) captures the desktop game only; SteamVR's `vrcmd --screenshot` does nothing here; the LunarG screenshot layer takes only a fixed frame list at start.
- The Action button is gpio-keys key 227, volume up is on gpio-keys, volume down on pmic_resin, power on pmic_pwrkey. The volume control is one rocker (both volume keys cannot be pressed together), and the power key powers off.

## Design

- `tools/screenshot/q3s-screenshot.c` (root): finds the framebuffer on the active CRTC, exports it (PRIME), copies it between `DMA_BUF_IOCTL_SYNC` start and end, keeps the copy only if the framebuffer is still on screen (up to 20 tries), turns each eye upright as the user sees it (`lens.h` PanelPoint) and writes a 3664 x 1920 PNG, left eye on the left, to `/home/steamos/Pictures/Screenshots/q3s-<date>-<time>.png` (owned by the user). It refuses any framebuffer that is not the linear 1920 x 3664 panel image.
- `systemd/q3s-screenshot.socket` (`/run/q3s-screenshot.sock`, root and group steamos only, one service per connection) and `q3s-screenshot@.service` run `q3s-screenshot-request`: the screenshot, the path back on the connection, then a SteamVR notification "Screenshot saved" (or "Screenshot failed") through `q3s-notify` from the driver package.
- `q3s-notify` (`steamvr/driver_q3s/tools/q3s-notify.cpp`): an overlay application titled "Quest 3S" that posts one transient notification; it opens SteamVR's own `libopenvr_api.so` at run time.
- The driver: Action and volume down pressed together, in either order, request a screenshot. That press neither toggles the dashboard nor recenters (the recenter input is dropped at once; a hold of a second or more before volume down has already recentered). The request runs off the button thread, one at a time.

## Checks

- S1: the tool writes a 3664 x 1920 PNG matching the scene, with no tear (done 2026-12-14: Steam library window, bar and floor grid in both eyes; 3 captures, 1 to 3 copies each, about 0.5 s).
- S2: a connection to the socket as user steamos returns the path, the file belongs to steamos, the notification shows (done 2026-12-14: 0.43 s; the notification "Quest 3S / Screenshot saved" seen in a capture).
- S3: Action + volume down on the headset takes one screenshot, shows the notification, and neither toggles the dashboard nor recenters (needs the user).
- S4: after a reboot of the image built with it, the socket is listening and S2 passes.
