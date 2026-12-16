---
type: Design Document
title: Boot logo
description: How the Quest 3S shows the Steam Frame's boot logo, pre-distorted for the lenses, until SteamVR takes the panel.
status: stable
tags: [quest3s-steamos, design, display, boot]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T22:22:32Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T22:22:32Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-13T22:53:51Z
---

# Boot logo (task 36)

## Need

On a fresh boot the panel shows Meta's logo from the bootloader, then stays dark until SteamVR's compositor draws Steam's home, about 30 s after power-on. The Steam Frame shows its own boot logo through that time. The Quest 3S port must do the same: Meta's logo, then the Frame's boot logo, then the SteamVR home.

## How the Frame does it

The Frame's image has the package `deckard-boot-images` (removed from our image with the other Frame hardware packages, task 30):

- `usr/lib/deckard-boot-images/images/`: `bg.png` (2048 x 2048, a dark purple and blue glow, corner colour 9,6,37), `logo.png` (2048 x 2048 RGBA, the logo in a 160-pixel square at the centre), `logo_battery_low.png`, `logo_console.png`.
- `predistort_images.sh`, run by `deckard-boot-images.service`: SteamVR's `vrcalib` puts each logo over the background (`/over`), then pre-distorts the result for the Frame's lenses (`/predistort /persist/device_config.json`, `/hmdconfig-framedefaults`, `/interpolation 1`, `/bgcolorpixel 0 0`) with the image pose `/withimagepose 1 0 0 0 0 1 0 0 0 0 1 -2.0 4.0 0.0625`. vrcalib's own help gives the meaning: a 3x4 pose (no rotation, 2.0 m in front of the eyes), the image width (4.0 m) and the IPD (62.5 mm). The results go to the ESP as `logo*.bmp.gz`, and the Frame's U-Boot shows them while it boots.

So the Frame's logo is a flat image 4 m wide, 2 m in front of the user, seen through the lenses. The logo itself is 0.31 m wide there, about 9 degrees.

## Design

Meta's bootloader on the Quest cannot be changed (we only boot from RAM and never flash), so the logo comes from our init, as soon as the display driver is up.

1. **Lens model shared with the driver.** The `lens` namespace and the panel constants of `driver_q3s.cpp` (Meta's model, prd-31) move to a header, `steamvr/driver_q3s/src/lens.h`, unchanged. The driver includes it. So does the new tool. The logo is warped by the same code that SteamVR's distortion uses, so the two match.
2. **`tools/bootlogo`**, run when the boot image is built. Inputs: `bg.png` and `logo.png`, taken from the Frame's root image at build time (Valve's images are never committed). Python with PIL puts the logo over the background, as `vrcalib /over` does, and writes raw RGBA. The C++ tool then does what `vrcalib /predistort` does, with our lens:
   - For each panel pixel: the eye from the half of the panel (left eye on the upper half, as `GetEyeOutputViewport`), the viewport coordinates (u, v), and the panel point `px = (0.5 - v) * kEyeWidth`, `py = (0.5 - u) * kEyeHeight`, as `ComputeDistortion`.
   - `lens::ToTexture` gives the eye texture coordinates; with `lens::Projection` they become the tangents of a ray from the eye.
   - The ray starts at the eye (x = -IPD/2 or +IPD/2, IPD the driver's stop) and meets the plane 2.0 m ahead. The image is 4.0 m wide there and centred. Bilinear sampling (vrcalib's interpolation 1); outside the image, the colour of pixel (0, 0) (vrcalib's `/bgcolorpixel 0 0`).
   - Red and blue come from the colour-corrected panel points around the lens axis, as `ComputeDistortion` does, so the colours line up as they do under SteamVR.
   - Output: the whole panel, 1920 x 3664 XRGB8888, gzip-compressed, in the ramdisk as `/bootlogo.xrgb.gz`.
3. **`q3s-kms splash <file>`**, a new command of our KMS tool, started by the init in the background after the vendor and ODM modules have loaded:
   - Wait for `/dev/dri/card0` with the DSI connector connected (10 s at most).
   - Take over from the bootloader's splash as `mesa/patches/0006` does: a commit in the current mode with all planes off, then the CRTC off, then on in the panel's 90 Hz mode with the image on two planes, one per half of the width, as our Mesa scans out. Meta's driver otherwise keeps the bootloader's timing and the panel stays dark (prd-30).
   - Then drop DRM master, so that SteamVR's compositor can take the display, and keep the device open: if the last client closed it, Meta's driver would turn the screen off. It keeps running through the switch to systemd.
   - It exits when another program has replaced its planes or after 120 s.
4. **Hand-over to SteamVR.** The compositor finds the CRTC on and does patch 0006's takeover: the screen goes dark for about a second, then shows the SteamVR home. The sequence the user sees: Meta's logo, a short dark moment, the Frame's logo, a short dark moment, the home.

Out of scope: the low-battery and console logos (the Quest has no charging boot path of ours), the Frame's VR terminal font.

## Verification

- **B1, mapping.** The tool and the driver compute the same texture coordinate for the same panel point (shared header; a check in the tool compares a grid of points against the driver's `ComputeDistortion` formula).
- **B2, what the user sees.** On a fresh boot the user sees Meta's logo, then the Frame's logo: one logo (not doubled), straight, sharp, centred, on the purple glow, until the SteamVR home. Only the user's confirmation counts.
- **B3, timing.** The init log gives the time the logo is on the panel. The session still starts at about 30 s, and SteamVR's compositor takes the display.
- **B4, no regression.** The SteamVR home and tracking work, and the headset returns to Android.

## Result (2026-12-13)

- B1: the driver and the tool share `lens::Distort` (lens.h). Moving the code out of the driver changed no output: the same red, green and blue coordinates, bit for bit, over a 401 x 401 grid of both eyes.
- B2: on a fresh boot the user saw Meta's logo, then the Frame's logo, then the SteamVR home. The user keeps the Frame's logo.
- B3: the display driver was up 0.8 s after the logo job started waiting; the take-over and the power-on took 0.82 s; the logo was on the panel at 8.6 s after the kernel started, and SteamVR's compositor replaced it at 24.6 s (ready at 25.8 s). The ramdisk grew from 3.5 MB to 6.8 MB.
- B4: the SteamVR home and head tracking work; the headset returns to Android.

Steam's own startup movie is a separate matter: Steam's UI plays `steamframe_startup_450x450.webm` when the Steam client reports the device type Steam Frame (`eGamingDeviceType`), which also drives the Frame's first-run steps. How the client decides the type on ARM is not yet known.
