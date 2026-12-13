# Lens Model Design

Task 31: give driver_q3s the real description of the Quest 3S optics, so that SteamVR's picture matches the lenses: the distortion (geometric and per colour), the field of view, the lens centres, and the display timing.

## Goal

When the user turns the head, the scene must stay put across the whole view, and straight lines must stay straight to the edges. Today the driver has a placeholder: no distortion correction and a 90 degree field of view per eye. The user sees a stretched, fisheye-like smear at the sides while moving (not motion blur, confirmed): the rendered angles do not match the lens, worst at the edges, so the scene slides across the view at the wrong speed when the head turns (pupil swim).

## What SteamVR needs

The OpenVR display component (`IVRDisplayComponent`) is the whole interface, and the driver already implements it:
- `GetProjectionRaw(eye)`: the tangents of the eye's field of view (left, right, top, bottom).
- `ComputeDistortion(eye, u, v)`: for a point (u, v) of the eye's area on the panel, the point of the rendered eye image to show there, separately for red, green and blue. vrcompositor samples it on a grid and builds its distortion mesh from it (`Prop_DistortionMeshResolution_Int32`, default 49 x 49).
- `GetRecommendedRenderTargetSize`, and the properties for the IPD, the eye to head transform and the time from vsync to photons.

## What the Steam Frame does

Valve's Frame HMD driver (`drivers/cv/bin/linuxarm64/driver_cv.so`, read from the Frame image) loads a per-unit device JSON, lighthouse style: `distortion`, `distortion_red`, `distortion_blue` with a model type and coefficients (`DISTORT_DPOLY3`, `DISTORT_EXTENDED_FTHETA`, `DISTORT_BSPLINE`, ...), `intrinsics` and `eye_to_head`, and evaluates it in its own library (`vortexlib/distortion.cpp`) behind `ComputeDistortion`. So SteamVR on the Frame takes the lens model from the driver through the same interface; only the model differs.

## What the Quest 3S firmware has

Corrects task 31.1 and prd-14 (V6), which said that Meta's runtime is not in the firmware partitions:
- Meta's VR runtime is in the system partition, inside `system/priv-app/VrDriver/VrDriver.apk`: `lib/arm64-v8a/libvrruntimeservice.so` (9.6 MB, the compositor and timewarp) and `libvrapiimpl.so` (7.4 MB, the client VrApi). The earlier search looked for loose `.so` files only.
- The lens model is built in code, per device. `libvrruntimeservice.so` has `BuildDistortionBuffer` (it logs the device model, the display size in metres and pixels, the lens separation, the lens to screen offsets, the per-eye field of view, and a distortion type with 13 coefficients), a prebuilt distortion buffer per device, a binary distortion definition format ("DDEF"), and the classes `RTechRadialDistortion`, `RTechMeshDistortion` and `RTechMeshSmall`. `libvrapiimpl.so` has the HMD configuration function with a branch per device (`panther` is the Quest 3S; `hollywood` the Quest 2, `eureka` the Quest 3) and two radial curves, `CatmullRom10` and `RTech16` (the debug property `debug.oculus.distCurve` overrides the curve; the value is stored at offset 0x18 of the lens configuration: 2 CatmullRom10, 4 RTech16).
- Meta's timewarp works in tangent-angle space with a radial lookup table indexed by the squared radius (`inTan * texture(DistortionLUTTexture, normalizedRsq)`).
- Per unit, in persist (read only): `calibration/display/screen_offset.json` holds the eye decenter at the three IPD stops (about 58, 63 and 68 mm) and per-eye offsets; `uniformity.json` is the panel uniformity. No lens curve is stored per unit.
- The display engine's own chromatic correction constants are in `vendor/build.prop` (`vendor.display.cac_*`: red scale 1.006, blue 0.990, pixel pitch 0.03285 mm, ...). Meta's composer can use them in the SDE hardware; we do not use that path.
- `system/etc/display.conf` holds only scan-out timing (global shutter, swap timings) and night display settings.
- Panel: 1920 x 3664, eyes stacked, each eye 1832 x 1920 as the user sees it (rotated by 270 degrees), the same eye panel as the Quest 2.

## What the Quest ports did

- Quest 1 (`sources/Quest1-SteamOS/docs/quest1-lens.md`): read Meta's model from the same `libvrruntimeservice.so`: the Oculus SDK `LensConfig` with the CatmullRom10 curve (11 K values), MaxR, MetersPerTanAngleAtCenter 0.0389 m, radial chromatic terms for red and blue, the panel size in metres, the lens to screen offsets and the per-eye field of view. They regenerated Meta's shipped `distortion-mesh.bin` from these numbers and matched every vertex (maximum error 4e-5 tan units). Lesson: Meta's model can be read from the runtime exactly and checked against Meta's own output.
- Quest 2 (`sources/quest2-steamos/image/src/hmd/driver_q2hmd.cpp`): the same model from `libvrapiimpl.so`'s Quest 2 branch (the same K table), the eye panel 1832 x 1920 px = 0.06018 x 0.06307 m, the lens 1.25 mm above the eye panel centre and, per IPD slider stop, 2.6, 1.1 and -2.0 mm toward the nose (fitted to the runtime's per-IPD field of view table), implemented in `ComputeDistortion` and `GetProjectionRaw`. A finer mesh (193 x 193) kept every sample under half a pixel.

## Options

| Option | What | For | Against |
|---|---|---|---|
| A | Meta's own model for `panther`, read from the firmware's runtime (curve, coefficients, chromatic terms, panel geometry, lens offsets and field of view per IPD stop), evaluated in the driver, and checked against Meta's own code | The real lens model, exactly as Meta renders for this headset; both ports proved the method; verifiable | Reverse engineering of the panther branch (a known function, a known structure) |
| B | Measure through the lens with a camera and a chart | Independent of Meta's code | Weeks of work, needs a calibrated camera rig, less exact than Meta's design data |
| C | Take the Quest 2 port's numbers (the same eye panel) | Fast | The 3S lens may differ (the 3S runtime has a panther branch); a guess, not the correct model |

Recommendation: A.

## Design (option A)

1. Read the panther branch of the HMD configuration function in v71's `libvrapiimpl.so` (and the matching code in `libvrruntimeservice.so` if the panther case takes the prebuilt or RTech path): the curve type and coefficients, MaxR, MetersPerTanAngleAtCenter, the red and blue chromatic terms, the panel size in metres and pixels, the lens separation and lens to screen offsets, and the field of view per eye and IPD stop.
2. Check the numbers with Meta's own code before using them: a scratch program in the Android base calls the runtime's distortion builder for `panther` (as the head tracking work called Meta's extrapolation function, with the library's build ID checked), and its mesh is compared with ours vertex by vertex. No Android boot is needed.
3. driver_q3s evaluates the model in `ComputeDistortion` for the three colours (screen point to tangent, then tangent to the rendered image's coordinates), with the panel rotation it already handles. `GetProjectionRaw` gives the runtime's field of view. The render target size follows the field of view and Meta's pixel density at the centre. The mesh resolution is raised as far as needed for half-pixel accuracy (measured, as the Quest 2 port did).
4. Per unit: the eye decenter from `/persist/calibration/display/screen_offset.json` (read only), for the current IPD stop.
5. The IPD stop (task 32) changes the lens centres and the field of view. Until task 32 reads the slider (the IAD HAL already runs in the base and reads the ak09973 Hall sensor), the middle stop (63 mm) is used; the design leaves one input for it.
6. Display timing: the time from vsync to photons from `/sys/class/drm/card0-sde-crtc-0/backlight_timing` (the panel's backlight flash), and the refresh rates the panel offers (72, 80, 90, 120 Hz) as prd-14 lists.

### Where the numbers live (needs the user's choice)

- A1: the numbers (a few dozen floats: the curve table, scale, chromatic terms, panel geometry, lens offsets, field of view) are written into the driver source with their provenance (firmware version, library, function address), as both Quest ports did. They are physical facts about the lens design, not Meta code and not a binary. Simple and robust; tied to what v71 says.
- A2: a tool reads them from the device's own `VrDriver.apk` when the driver is installed and writes a lens file that the driver loads; the repository holds the reading code, not the numbers. Follows Meta's updates only if the code layout stays the same (it reads constants out of machine code), so it is fragile.

Recommendation: A1, with the check of step 2 kept as a tool, so that a new firmware can be compared.

## Checks

| Id | Expectation | Test |
|---|---|---|
| L1 | Our mesh equals Meta's for panther | step 2: every vertex, every colour, within 1e-4 tan units |
| L2 | The model lands on the panel correctly | SteamVR's own test views; the eye images fill the lens without black edges or cut corners |
| L3 | No smear or swim | the user turns the head: the scene stays put to the edges, straight lines stay straight, no colour fringes at the edges |

## Safety

Read only: the firmware partitions and persist are read, nothing is written; the scratch check runs in the Android base like the other base programs. Nothing from Meta goes into the repository as a binary.

## Order of work

1. The user chooses A1 or A2 (and approves A).
2. Read the panther lens configuration from v71 (step 1).
3. The check program; L1.
4. The driver change; L2.
5. L3 with the user.
6. Display timing; then task 32 (IPD) feeds the IPD stop.

## Result (2026-12-13)

Option A with A1, approved by the user. Meta's own code was run inside the Android base (internal functions called by address, guarded by the library's build ID):
- `libvrapiimpl.so` HMD configuration (0x51ed54) for device code 0x112 (`panther`; the name table maps "panther" and "quest3s" to 0x112). It read the IPD slider through the IAD HAL (64.85 mm) and built: curve type 2 (CatmullRom10), K = 1.0, 1.0374, 1.081, 1.133, 1.197, 1.2754, 1.3771, 1.5133, 1.7018, 1.9732, 2.3, MaxR 1, MetersPerTanAngleAtCenter 0.0389 m; chromatic type 2 with red 1.006 and blue 0.99; panel 3664 x 1920 px, 0.1203617 x 0.063072 m (eye 1832 x 1920, 0.06018085 x 0.063072 m); lens at x = +-31.70042 mm, y = -1.2483 mm, z = 43.922 mm; field of view up 48, down 50, outer 49, inner 45 degrees (IPD stop 60 to 66 mm; below 60 mm outer 52 and inner 42; above 66 mm outer 43 and inner 45); recommended eye buffer 1680 x 1760; mesh 57 x 60.
- `libvrruntimeservice.so` mesh builder (0x652420): the runtime's own distortion mesh for 0x112 (283136 bytes, magic 0x56347807, 2 eyes x 58 x 61 vertices x 10 floats). Its log: "SetLensPositions - iad=0.063, left offset=-0.000200424,-0.0012483": the decenter correction snaps the IPD to the stop, and lensToScreen.x = -+(31.70042 mm - stop/2). The per-unit decenter added nothing on this unit.
- The mesh has the same values for red, green and blue: on the headset the colour correction is done after the mesh, by the display engine (`vendor.display.cac_*`) or the runtime's post-process shader (`POST_PROCESS_CAC_RAD2`: `samplePos = opticalCenter + diff / scale`, scale = c0 + c1 r^2 + c2 r^4 + c3 r^6). The driver does it in `ComputeDistortion` around the lens axis (the display engine's own centre settings could not be decoded without Qualcomm's display driver; for a round lens the lens axis is the physical centre, and a 100 px centre difference would move red against green by less than a pixel).
- Mesh resolution: with SteamVR's default 49 x 49 grid the interpolated mapping is off by up to 3.7 eye-texture pixels in the visible area; 129 gives 0.54, 193 gives 0.25. The driver asks for 193.

Checks: L1 passed: the driver's code against Meta's runtime mesh, every vertex of both eyes, largest difference 0.0038 eye-texture pixels (`tools/lenscheck/run.sh`, which takes Meta's library from the headset's own firmware each time). L2 and L3 passed with the user: "the smear is completely gone, and I see no issues with colours or otherwise". SteamVR: "HMD driver recommended: 1680x1760", "Creating/Updating distortion surfaces (mesh resolution 193)", warp mesh covers 86.33% of each eye's viewport.

Open (step 6): the time from vsync to photons is still the placeholder (one frame); SteamVR predicts the head pose to that time, so a wrong value overshoots or lags in fast turns (quest2-steamos measured theirs for the same reason). The user notices some motion blur. The panel strobes its backlight (`backlight_timing` 285,4250,352; the kernel's panel entry is the bootloader's, as on Android, and the Quest 2 port found the strobe follows the panel entry), so the timing from Meta's backlight description is next, with the refresh rates.

## Display timing (31.2)

SteamVR predicts the head pose for the moment the frame's light reaches the eye: the vsync at which the frame starts to scan out, plus `Prop_SecondsFromVsyncToPhotons_Float`. The driver still gives one frame (11.11 ms at 90 Hz) as a placeholder. This section takes the real value from Meta's own description of the panel.

### Sources

- Meta's kernel source for the 3S display (`oculus-linux-kernel-quest3s/techpack/display`), checked against the running `msm_drm.ko` (v71 vendor_dlkm) where it matters:
  - `sde_crtc.c`: `vsync_timing` is `<V sync pulse + VBP>,<V active>,<VFP>@<refresh rate>` of the current mode (now `8,3664,1243@90`); `backlight_timing` is `<BL pulse duration>,<slice 0 scanline>,<slice 1 scanline>` from the panel's backlight configuration (now `285,4243,345`). Both are world-readable.
  - `dsi_panel.c`, `dsi_panel_stark_olivia_set_pwm` (the panel `sharp DVT 4k 90Hz video mode dsc dsi panel` has `qcom,mdss-dsi-bl-pmic-control-type = bl_ctrl_stark_olivia`): the panel has two backlight units, one per eye. Lines count from the start of the vsync pulse. The left unit flashes at `vsync + VBP + V active + settling time` (the settling time comes from a temperature table, so it drifts a few lines); the right eye's half is scanned first, and its unit flashes earlier by the device tree's `meta,max-blu-stereo-offset-us` (2300 us), but no earlier than half the active lines before the left one. Slice 0 is the right unit, slice 1 the left unit; a line past the frame end is written modulo vtotal. Pulse length = brightness x vtotal x `blu-default-duty-cycle` (58) / 10^6. The kernel recomputes this at every mode change (`dsi_display.c`, after the mode set) and from the temperature task.
  - `sde_encoder.c`, `sde_encoder_calc_last_vsync_timestamp`, and `sde_hw_catalog.c` (SDE 9.3, "anorak": `has_precise_vsync_ts`, `SDE_INTF_MDP_VSYNC_TS`, `min_prefill_lines` 60, `delay_prg_fetch_start`): the vblank timestamp of the DRM events (the time vrcompositor gets from Mesa's display code) and of `vsync_event` is the display engine's hardware MDP vsync. With programmable fetch this is the fetch start, not the panel's vsync: `sde_encoder_phys_vid.c`, `programmable_fetch_get_num_lines`, starts the fetch `F = min(VFP, 60 x 120 / 60 - (VBP + vsync pulse)) - 1` lines before the vsync pulse (120 is the largest rate in the panel's `qcom,dsi-supported-dfps-list`; the last 1 is the delayed fetch start). At 90 Hz F = 111 lines.
  - Cross-check of F on the headset: the line interrupt is programmed at `lineptr default - F` = `-16 - 111` = line -127 (the device tree's `qcom,sde-lineptr-scanline-advance` is 16, and `lineptr_event` reports `@-127/4915`), so it must come 16 lines (36 us) before the vsync timestamp. Measured over 8 frames: 37 to 41 us. The vsync timestamps are 11.1111 ms apart within 0.1 us, so they are hardware timestamps.
- Meta's runtime, `libvrruntimeservice.so` in v71's VrDriver.apk (build ID 79b4c2adc97c746a762a62fe67aedefdbd97ac64): it opens both files (0x4a45e4), parses `%d,%d,%d@%d` into `a, b, c, hz` with vtotal `a+b+c` (0x4af890), and parses `%d,%d,%d` into the pulse length and the two slice lines, adding vtotal to slice 1 when it is smaller than slice 0 (0x4be038). For device 0x112 it then puts each eye's photon time at the middle of its unit's pulse: `slice + pulse / 2` lines, measured from its own frame reference (0x4bdca0). On the 3S its frame reference is the line interrupt (`lineptr_event`, 0x531d00; `debug.oculus.forceVsyncEventSource` switches it to `vsync_event`).
- The Frame: `driver_cv` reads its panel's vsync-to-photons from the kernel at run time (`panel_vsync_to_photons_usec`), writes it to `Prop_SecondsFromVsyncToPhotons_Float`, and writes it again when the display changes. Its settings default (`driver_cv.vsyncToPhotonsMS`) is 12.85 ms for its own panel. It sets `Prop_SecondsFromPhotonsToVblank_Float` only from a per-unit factory file, which is not in the image; we leave that property unset, as driver_cv does without the value.

### Model

From the DRM vsync timestamp, in lines of `1 / (vtotal x hz)` seconds:
- `vtotal = a + b + c`; `F = min(c, 120 - a) - 1` (the three cases of `programmable_fetch_get_num_lines`, with Meta's constants for this SoC and panel).
- slice 1 += vtotal if slice 1 < slice 0 (Meta's rule).
- eye photon time `t = F + slice + pulse / 2`; right eye from slice 0, left eye from slice 1.
- SteamVR takes one value for both eyes: the driver gives the mean of the two eyes. Meta's timewarp corrects each eye separately; OpenVR has no per-eye time, so each eye is off by half the stereo offset (about 1.15 ms at 90 Hz). This is a limit of the interface.

At 90 Hz now (`8,3664,1243@90`, `285,4243,345`): line 2.2606 us, F 111, right eye 4496.5 lines = 10.165 ms, left eye 5513.5 lines = 12.464 ms, mean 11.315 ms. The placeholder (11.111 ms) is only 0.2 ms short. That moves the image by less than 0.05 degrees at 200 degrees per second, so the placeholder is not the cause of the motion blur the user notices. The design still replaces it, because the value changes with the refresh rate and with the panel temperature.

### Design

1. The driver reads both files when the HMD is activated and once a second from `RunFrame` (two small sysfs reads), computes the model above, and writes `Prop_SecondsFromVsyncToPhotons_Float` whenever the result changes; it logs the inputs and the per-eye times. If the files cannot be read, it keeps one frame, as now, and logs the error.
2. Refresh rates (needs the user's choice): vrcompositor already lists the panel's four modes (`1920x3664` at 90, 120, 80 and 72 Hz) and picks the one that matches `Prop_DisplayFrequency_Float` (90).
   - R1: as the Frame: the driver sets `Prop_DisplaySupportsMultipleFramerates_Bool` (driver_cv's `display_multiframerate`), and `q3s_additional.vrsettings` takes the Frame's per-app rate settings (`enablePerAppFPS`, `unifiedPerAppRefreshRateAndThrottling`, `defaultPerAppRefreshRate` 72). Apps start at 72 Hz, and the user picks 72, 80, 90 or 120 Hz per app in SteamVR's settings; the photon time follows each mode through step 1.
   - R2: the same, but with the default rate kept at 90 Hz.
   - R3: one fixed rate (90 Hz), as now.
   Recommendation: R1, because it is what the Frame does and it uses the panel's modes as Meta's kernel defines them. Each rate is checked on the panel with the user before it is relied on.

### Checks

| Id | Expectation | Test |
|---|---|---|
| P1 | F from the kernel's rule matches the hardware | lineptr to vsync gap = 127 - F lines (done above: 16 lines expected, 37 to 41 us measured) |
| P2 | The driver computes Meta's value | driver log against a hand calculation from the two files; the property in vrserver's log |
| P3 | The value follows the panel | the log shows a new value when the temperature moves the slices, and at each mode change |
| P4 | Fast head turns look right at 90 Hz | the user turns the head fast: no overshoot or lag of the scene |
| P5 | Each refresh rate works (R1 or R2) | per rate: the compositor log selects the mode, the panel shows a stable picture, the photon time is recomputed for that mode, the user checks the picture |

### Order of work

1. The user approves the timing model and chooses R1, R2 or R3.
2. Step 1 in the driver; P2 and P3 (temperature part).
3. P4 with the user.
4. The refresh rates (if R1 or R2); P3 (mode part) and P5 with the user.

### Result of step 1 (2026-12-13)

The user approved the timing model and chose R1, with one addition: the general refresh rate must also be selectable in SteamVR's settings (for example 120 Hz for everything), not only per app.

Step 1 is in driver_q3s (commit 41ee7e1). Checks:
- P1 passed (see Sources).
- P2 passed: the driver's log "vsync to photons 11.240 ms (right eye 10.090, left eye 12.390); panel 8,3664,1243@90, backlight 285,4210,312, fetch 111 lines" equals the hand calculation; `timing::Compute` also equals it for a 120 Hz case (front porch 14, F 13).
- P3, temperature part, passed: the flashes moved by 3 to 4 lines a second while the panel warmed up (slice 0 from 4243 to 4189), and the property followed each second.
- P4 passed: the user turned the head fast and saw nothing worse; on reflection the user sees no real blur.

Frame pacing (`tools/frametiming/run.sh`, SteamVR's own frame timing and the kernel's committed frame count): in the compositor's home environment, 2737 frames in 30 s, 1 dropped (the kernel's count shows the same second), 0 mispresented, 0 reprojected (only the async reprojection mode flag, 0x004), compositor GPU time 8.08 ms a frame of the 11.11 ms budget. So frame pacing is not a cause of blur either. The compositor's GPU time is high for the home scene alone; it is to be watched when apps run.

Open: the refresh rates (R1 with the general rate setting), P3 mode part and P5.
