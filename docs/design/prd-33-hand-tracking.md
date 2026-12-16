---
type: Design Document
title: Hand tracking
description: How Meta's hand tracking reaches SteamVR as skeletal input, so that Steam and SteamVR work with bare hands.
status: draft
tags: [quest3s-steamos, design, hands]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T07:58:40Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T07:58:40Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Hand tracking (task 33)

## Need

The user has no Quest controllers. SteamVR and Steam must be usable with bare hands, as on Horizon OS: hand poses and finger joints for apps (OpenVR skeletal input), and pointing, pinching to click and scrolling for SteamVR's dashboard, Steam's interface and its keyboard.

## What the headset has

- **Tracker:** Meta's tracking service (in our Android base) runs hand tracking when the tracking fidelity service applies `FEATURE_HANDS`. It publishes the `HAND_TRACKER` region of the memory broker (type 6, 7024 bytes, 7008 data bytes at offset 16) and serves `oculus.internal.tracking.IHandTrackingService/default` (settings only: microgesture mode, hand tracking version, fast motion handling).
- **Fidelity service:** `oculus.internal.ITrackingFidelityService/default`. `setFeatureFidelity(feature, fidelity)` is transaction 1 (two ints in, status and a bool out, from the proxy in `libossdk.oculus.so`). Found on the headset: feature 1 is `FEATURE_HANDS`, fidelity 5 is `FIDELITY_LEVEL_HIGH`. The setting is global and stays after the caller exits. `dumpsys oculus.internal.ITrackingFidelityService/default` (in the base) shows the requested and applied fidelities and the camera mux mode.
- **The Frame side:** SteamVR's skeletal input (`/input/skeleton/left|right`, 31 bones per hand) and input profiles, through driver_q3s.

## Findings (2026-12-14)

- With `FEATURE_HANDS` at `FIDELITY_LEVEL_HIGH`, the world-tracking cameras switch to `handsAndControllersFlood`, hands are applied at `MEDIUM_HIGH` (controller constellation too), and the hand region fills (from 41 to 178 nonzero 16-byte rows: per-joint quaternions after a header of sequence numbers and a timestamp, which change between reads). Head tracking keeps running.
- The tracker logs `MrHandClient: MrSystemServiceClientImpl failed to connect ... MrSystemService` repeatedly; to look at (mixed reality hand features, probably not needed for poses).

## HandTrackingState layout (2026-12-15, task 33.1)

Read from Meta's 3S binaries: the OS SDK hand reader in `libossdk.oculus.so` (createHands; 0xb9dc0, 0xbb000, 0xbb768) and the test client `/system_ext/bin/trackinginterface_cli` (`gethandtrackingdata`, which prints every field by name; print code 0xa6a0 to 0xb100), then checked live with hands enabled.

- **Region:** broker region type 6, 7008 data bytes. A seqlock as in the head region: u32 sequence at data +0x18, u32 index at data +0x1c; two copies of the 3448-byte (0xd78) HandTrackingState at data +0x20 + 0xd78 x (index & 1). The OS SDK copies one state and retries while the sequence changes; it returns the raw state to its callers.
- **Per hand (584 bytes, 0x248; left at state +0, right at +584):** +0 u32 HandTrackingStatus; +8 double timestamp and +16 double output timestamp (seconds); +24 root rotation (x, y, z, w floats); +40 root translation (x, y, z, metres); +52 22 joint angles (floats; per finger two angles at the base joint and one at each of the other two, plus two); +140 19 bone rotations (x, y, z, w; the 19 skinnable bones of Meta's hand skeleton, named WristRoot, ForearmStub, ... in the client); +448 5 finger confidences; +468 5 pinch finger occlusions; +488 ML pinch confidence; +496 u32 hand tracked version (the OS SDK checks that both hands carry the same); +500 21 landmark sigmas (floats), to +584.
- **Elsewhere in the state:** +0xc60 visibility predictions, 21 int8 per hand (left, then right at +0xc75), value / 100; bytes at +3292 and +3293 read together by the OS SDK (0xbb784); up to six 128-byte records from +0x650 with a count at +0x950 (passed to the hand listener with the state).
- **Live, hands enabled (FEATURE_HANDS HIGH for 12 s, then OFF again), no hand in view:** both hands status 4, the same default skeleton (bone 0 and 1 identity, thumb bones rotated), root translation (-0.043, -0.034, 0.263), finger and pinch confidences -1, tracked version 2, timestamps 664.250 and 664.545. The left root rotation is the right one turned 180 degrees about x (Meta's mirrored left hand).
- **Left for H1 (user's hand in view):** the status values (4 without a hand), the frame of the root pose (tracking space or head), and the joint angle order.

## Meta's rest skeleton and joint angles (2026-12-15)

Meta's runtime takes the hand skeleton from `/system/etc/handtracking/runtime/common/defaultfbx_restSkeletons.msgpack` (read by `libvrruntimeservice.so`, `HandSkeletonData.cpp`; 4827 bytes of MessagePack, present in our base's system root, so a program can read it at run time and nothing of Meta's goes into this repository). It holds two skeletons (entry 0 with positive x translations, entry 1 mirrored: the same rotations and joint axes, all translations negated), each with `header.version` 1, `bones` (19: rotation `r` x, y, z, w and translation `t` in millimetres from the parent; x along the bone), `joints` (22 axes in the bone frames) and `jalimits` (22 [min, max] in radians).

- The rest rotations are the ones the tracker writes with no hand in view (bone 2 (0.375, 0.425, -0.008, 0.824), bone 3 (0.260, 0.024, 0.126, 0.957), ...), so the default pose is the rest pose. Example translations (mm): index proximal 96.0, 7.3, -23.6 from the wrist; index middle 37.9 along x; middle proximal 95.6, 2.5, -1.7.
- The 22 joint angles of the hand state are angles about these axes: 0 wrist about y and 1 about z (+-45 degrees); 2 and 3 the thumb base (axes (0.35, 0, 0.94), +-180 degrees, and about -y, +-35 degrees); 4 and 5 the thumb's outer two joints about z (0 to 74 and -15 to 62 degrees); then for each finger in the order index, middle, ring, little: spread about y (index -19 to 28 degrees), and flexion about z at the three joints (index -16 to 77, 0 to 108, 0 to 82 degrees).
- So Meta's bones follow the same convention as SteamVR's reference hand (resources/skeletons/vr_glove_*_skeleton.glb: x along the bone, flexion about z, the same signs for both hands; SteamVR mirrors only x between the hands, Meta all three axes).

Consequence for 33.3: the skeleton can be driven by Meta's joint angles directly: each OpenVR finger joint is SteamVR's bind rotation followed by Meta's spread (about y, at the base joint) and flexion (about z), with SteamVR's bone lengths; the thumb's four Meta joints map onto OpenVR's three. This needs no guess about Meta's bone frames; the wrist pose (the root pose's frame) is the one point left for the user's hand test.

## Skeleton by retarget (2026-12-15, option 3, commits 2c823ca and e114b32)

The user chose option 3 first (option 1, the joint angles, may follow behind a setting). Per bone: D = (Meta's rotation now) x (Meta's rest rotation)^-1, both relative to the wrist; D turned into SteamVR's root frame (q^-1 D q, q = SteamVR's root in Meta's wrist frame: left columns (-y, -z, +x), right (-y, +z, -x)); SteamVR's bone relative to the root = D x its bind rotation; bones without a Meta counterpart take their parent's change; SteamVR's bone lengths; aux bones = the distal joints (4, 9, 14, 19, 24) in root space. Meta bone to OpenVR bone: thumb metacarpal, proximal, distal to OpenVR thumb 0-2; index, middle, ring proximal to distal to OpenVR 1-3 of each (their metacarpals stay at bind); little 0-3 to OpenVR's little metacarpal and 0-2. The rest skeleton comes from the bridge ('S', a read-only descriptor of the base's file). Checked: a Python model of the retarget puts Meta's rest joints within 9 to 33 mm of SteamVR's for both hands, as mirror images, and moves the fingertips like Meta's under synthetic bends (within about 10 percent, cos 0.85 to 1.00); a host build of hands.h equals the model to four decimals. Left for the hand test: a tracked hand, the wrist pose frame, the rest-pose offsets.

## Skeleton modes and the pointer (2026-12-15, commits 38de264 and 5b3d65e)

- driver_q3s.handSkeleton: "retarget" (default, option 3), "angles" (option 1: each joint angle turns its axis from the rest skeleton's "joints" after SteamVR's bind rotation; thumb angles 2-5 onto OpenVR thumb 0, 0, 1, 2; per finger spread and first flexion onto the proximal joint, then middle and distal; wrist angles left out), "open". The angle-to-bone mapping is read from the file's order and limits; the recording tool checks it against the reported bone rotations.
- driver_q3s.handPointer: SteamVR's laser follows the device pose's -z, so the device pose is a pointer pose and the skeleton's root and aux bones carry the wrist relative to it. "aim" (default): from an estimated shoulder (17 cm to the side, 25 cm below the head, turned with the head's heading) through the knuckles (8 cm along the fingers); "hand": along the fingers.
- Test tools (outside the repository): a recorder of head and hand states at 30 Hz on the headset; an analysis script reports tracking and status values, the wrist frame (tracking space or head-relative), the hand time against the clock, and the angle mapping error per bone.

## Design (next steps)

1. **Bridge:** request `FEATURE_HANDS` at the level Horizon OS uses for hands while SteamVR runs (and set it back to off when the bridge stops), and serve the hand region to driver_q3s as it serves the head region.
2. **Layout:** the header (sequence numbers, time, per-hand validity and confidence) and the joint order, from Meta's 3S binaries (the hand pose prediction in `libposeprediction.so` and the OS SDK's hand readers), confirmed with the user's hands in view.
3. **Driver:** two hand devices with skeletal input (Meta's joints mapped to OpenVR's 31-bone hand), a pointing pose, and pinch as trigger, so the dashboard and Steam can be used without controllers.

## Verification

- **H1.** The hand region's validity changes when a hand is held in front of the headset (user).
- **H2.** SteamVR shows two tracked hands whose fingers follow (user).
- **H3.** Pointing and pinching work in SteamVR's dashboard and Steam's interface (user).
