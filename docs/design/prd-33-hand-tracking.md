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

## Design (next steps)

1. **Bridge:** request `FEATURE_HANDS` at the level Horizon OS uses for hands while SteamVR runs (and set it back to off when the bridge stops), and serve the hand region to driver_q3s as it serves the head region.
2. **Layout:** the header (sequence numbers, time, per-hand validity and confidence) and the joint order, from Meta's 3S binaries (the hand pose prediction in `libposeprediction.so` and the OS SDK's hand readers), confirmed with the user's hands in view.
3. **Driver:** two hand devices with skeletal input (Meta's joints mapped to OpenVR's 31-bone hand), a pointing pose, and pinch as trigger, so the dashboard and Steam can be used without controllers.

## Verification

- **H1.** The hand region's validity changes when a hand is held in front of the headset (user).
- **H2.** SteamVR shows two tracked hands whose fingers follow (user).
- **H3.** Pointing and pinching work in SteamVR's dashboard and Steam's interface (user).
