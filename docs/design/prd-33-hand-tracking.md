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

## Design (next steps)

1. **Bridge:** request `FEATURE_HANDS` at the level Horizon OS uses for hands while SteamVR runs (and set it back to off when the bridge stops), and serve the hand region to driver_q3s as it serves the head region.
2. **Layout:** the header (sequence numbers, time, per-hand validity and confidence) and the joint order, from Meta's 3S binaries (the hand pose prediction in `libposeprediction.so` and the OS SDK's hand readers), confirmed with the user's hands in view.
3. **Driver:** two hand devices with skeletal input (Meta's joints mapped to OpenVR's 31-bone hand), a pointing pose, and pinch as trigger, so the dashboard and Steam can be used without controllers.

## Verification

- **H1.** The hand region's validity changes when a hand is held in front of the headset (user).
- **H2.** SteamVR shows two tracked hands whose fingers follow (user).
- **H3.** Pointing and pinching work in SteamVR's dashboard and Steam's interface (user).
