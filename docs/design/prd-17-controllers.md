---
type: Design Document
title: Quest controllers
description: Why Quest Pro controllers cannot pair with the 3S firmware, and how the 3S's own Touch Plus controllers would reach SteamVR.
status: draft
tags: [quest3s-steamos, design, controllers]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T04:50:56Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T04:50:56Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Quest controllers (task 17)

## Need

SteamVR on the Quest 3S needs the headset's own controllers (Touch Plus, Meta's "Ruby"), with tracked poses, buttons, sticks, triggers, touch sensing and haptics, as Meta's Horizon OS gives them to apps. The user has no controllers at hand, so this design separates what can be checked without them from what needs them.

## What the headset has

- **Radio and microcontroller:** the controllers talk to SyncBoss (the nRF microcontroller behind the IMU and camera sync) over Meta's own 2.4 GHz link, not Bluetooth. Meta's sensors HAL (`vendor.oculus.sensors-hal-1-0`, `libsyncboss.so`) runs in our Android base for head tracking (task 18) and already serves `vendor.oculus.hardware.sensors@1.0::IControllerProvider`.
- **Controller types** known to the 3S tracking service: `CONTROLLER_RUBY_LEFT/RIGHT` (Touch Plus, the 3S's own), `RUBYPRQ`, `JEDI` (Quest 2), `LCON` (Quest 1), `MPUT`. Controller tracking uses the cameras (the controllers' infrared LEDs, "constellation") plus the controllers' IMUs; the tracking service already loads its constellation configuration (`Constellation_RUBY_ICM42686.conf`).
- **Data paths** in Meta's OS SDK client (`libossdk.oculus.so`): `createControllers` (poses, `ControllerTrackingStateV6`, validated by `checkControllerTrackingStateValidV6`), `createControllerInput` (buttons, axes, touch), `createInputHub` (the list of controllers), `createHaptics`, and `createMountSensor` (whether the headset is worn). The memory broker also serves a `CONTROLLER` shared memory region (type 3), as it serves the head region the bridge uses now.
- **Pairing:** done in Horizon OS. During task 18 the sensors HAL found no paired controllers in our base. Android keeps its controller data in `/data` (encrypted); whether the microcontroller also keeps a pairing list is open.
- **The Frame side:** SteamVR's input profiles for the Frame's controllers and Valve's generic profiles; driver_q3s is the headset's driver and can add controller devices.

## Design

1. **Bridge (q3s-trackbridge):** map the `CONTROLLER` region next to the head region, and read the inputs and the controller list through the OS SDK's interfaces (`createControllerInput`, `createInputHub`) or their binder services. The layouts come from the 3S binaries, by the same method as the head state (prd-18, R4).
2. **Driver (driver_q3s):** two controller devices (left and right) with an input profile for Touch Plus (buttons A/B/X/Y, menu, system, thumbstick with click and touch, trigger and grip as analog values with touch, thumb rest touch), poses with velocities and the pose age as the head has, and haptics back through `createHaptics`. The devices stay disconnected until the input hub lists a controller.
3. **Pairing:** first, find out whether controllers paired in Horizon OS connect in our base without Android's `/data` (needs the controllers). If not, pairing from SteamOS needs Meta's pairing service (`OVRRemoteService`, which our stand-in answers today) and its calls to the sensors HAL; that is a separate step, with the user.

## Verification

- **C1, without controllers.** The bridge maps the `CONTROLLER` region and reads a valid empty state; SteamVR shows two controller devices as disconnected; nothing else changes (head tracking, frame timing).
- **C2, with controllers (user).** The controllers connect after a button press; poses follow the hands; every input reaches SteamVR's input test; haptics work.
- **C3, pairing (user).** A new pairing works, or the limit is documented.

## Status (2026-12-14)

- C1, first part: `q3s-trackbridge --probe 3` (run in the base as the bridge, with VR focus) gets the `CONTROLLER` region from the broker: 14224 bytes, 14208 data bytes at offset 16; with no controllers every slot holds the empty marker (fields of 0xff). The same probe gets `HAND_TRACKER` (type 6, task 33): 7024 bytes, 7008 at offset 16, two hand blocks with identity values and invalid markers (no hand feature requested yet). Head tracking was not disturbed.
- `ControllerTrackingStateV6` from `libposeprediction.so` (v71): 0x68 bytes. `checkControllerTrackingStateValidV6`: valid byte +0x00, orientation quaternion +0x08 (valid when its squared length is above about 1e-10), time in nanoseconds +0x58 (not negative). `interpolateControllerTrackingStateToTimeV6` copies 0x68 bytes, takes +0x04 from one state, slerps the quaternion (and the vector at +0x18 in the same helper) and blends the 3-float vectors at +0x24, +0x30, +0x3c and +0x48: in the head state's order, position, linear and angular velocity, linear and angular acceleration; to be confirmed with live data. In the probed region the empty markers repeat every 0x68 bytes, so the region holds rings of these states after a header, as the head region does.
- Next: the header and ring layout with a controller connected (user), then the driver's two disconnected devices (rest of C1).

## Quest Pro controllers (Touch Pro) on the 3S (2026-12-15)

The user has only Touch Pro controllers. Meta supports them on the Quest Pro, Quest 3 and Quest 2, not on the 3S, and gives no reason. Touch Pro controllers track themselves (three cameras and their own SoC in each controller), so the headset's cameras and LED tracking are not needed for them. What the 3S's firmware (v71) shows:

- **Meta's VR runtime knows them:** `libvrapiimpl.so` (VrDriver.apk, the same runtime on every Quest) has `TouchProLeftDevice`, `TouchProRightDevice`, "Meta Quest Touch Pro Controller" and the OpenXR profile `/interaction_profiles/meta/touch_pro_controller`.
- **The 3S's device firmware does not:** the sensors HAL (`vendor.oculus.hardware.sensors@1.0-service`, odm) and trackingservice know four controller types only: RUBY and RUBYPRQ (Touch Plus), JEDI (Quest 2 Touch) and LCON (Quest 1 Touch). The odm partition carries controller firmware for RUBY and RUBYPRQ only.
- **The radio checks the type:** the SyncBoss microcontroller's firmware (`odm/firmware/syncboss-app.bin`) runs Meta's controller radio ("Pulsar": whitelist, ECDH pairing) and refuses unknown device types ("Pairing invalid device type", "Adding invalid device type to pairing").

So it is not a camera or sensor limit: the Quest 2, with older hardware, takes them. The limit is in the 3S's firmware: the SyncBoss firmware would have to accept the Touch Pro device type, and the sensors HAL would have to deliver self-tracked controller poses. Changing either means running another headset's Meta firmware on this one, and the SyncBoss firmware lives in the microcontroller's flash, so it means flashing, which the safety rules exclude. Decision (the user's rule for this case): port the 3S's own controller path (Touch Plus, the design above) and close it untested.

## The CONTROLLER region's layout (2026-12-15, from Meta's OS SDK)

Meta's OS SDK (`libossdk.oculus.so`, v71) reads poses (`createControllers`), buttons (`createControllerInput`), haptics and the input hub from one broker region, type 3, 14208 bytes. Offsets from the data start, read from its reader functions (disassembly):

- **Device records, three slots** at 0x950 + 0x114 x slot: u32 sequence, u32 sequence copy, then two 0x80-byte copies (the copy is chosen by the low bit of the sequence copy, Meta's seqlock rule as in the head region). Each copy starts with the device's u64 id; the readers find a controller by searching the three slots for its id, so the slot order is not fixed. Bytes 100 to 127 of a record are one 28-byte block that the input side returns as a unit (not decoded yet).
- **Pose block per slot** at 0xe48 x slot: u32 sequence at +0xc90, u32 copy at +0xc94, then two 0x78-byte buffers from +0xc98 (same seqlock rule); each buffer holds a `ControllerTrackingStateV6` (0x68 bytes) and a u32 status at +0x68 (0: the state is good). A history ring for time-interpolated reads starts at +0xd88.
- **ControllerTrackingStateV6** (`libposeprediction.so` interpolation): +0x00 u8 valid, +0x04 u32 flags, +0x08 f32[4] orientation (x, y, z, w), +0x18 f32[3] position, +0x24 angular velocity, +0x30 linear velocity, +0x3c angular acceleration, +0x48 linear acceleration (the order of Meta's pose state, as in ovrPoseStatef), +0x58 i64 time (ns), +0x60 8 bytes.
- **Input block per slot** at 0x318 x slot (the three blocks fill 0x000 to 0x948, before the device records): the input getters of the newest `ControllerInput` interface (vtable at 0x100710) each find the slot by id, then read their own seqlocked group inside the block: +0x1a0 to +0x1b4, +0x1c8 to +0x1f0, +0x218 to +0x226 (bytes at +0x220, +0x221, +0x226), +0x230 to +0x258, +0x298 to +0x2c9.
- So the whole region: 0x000 input (3 x 0x318), 0x950 device records (3 x 0x114), 0xc90 + 0xe48 x slot pose blocks with their history rings, to 14208 bytes.
- Not decoded yet: which input group is buttons, touches, triggers, grips and thumbsticks (by the getters' output types), the device type and handedness inside the record, the haptics area.
- Input getters (vtable at 0x100710, nine entries; each finds the slot by the device id, then reads one seqlocked group with two copies): +0x1a0 (copies of 0x10 bytes: u64, u32, u8), +0x1c8 (copies of 0x24 bytes, read by two getters with 0x18 and 0x24 byte results), +0x218 (single bytes at +0x220, +0x221, +0x226), +0x230 (copies of 0x28 bytes), +0x298 (copies of 0x31 bytes: three 16-byte values and one byte). The first getter returns the device record's bytes 100 to 127 (16 bytes, a 20-bit field and 8 bytes). The block's first 0x1a0 bytes are read by the experimental interface only.
- Input vocabulary of Meta's runtime (its counters in the VR runtime service, read only for names): trigger, gripTrigger, touchpad (the thumbstick on Touch controllers), button0 and button1 (A/B or X/Y), home, back (the menu button), volumeUp and volumeDown, the touch state of trigger, button0, button1 and thumbrest, and proximity for the same parts. Each input carries an update count. The runtime asks the OS SDK for the button properties of a controller first, so the set of inputs is per controller type.
- Still open: which group holds which input. The getters copy whole groups without naming them, and the writer is the sensors HAL; without a controller the values cannot be compared with presses. The driver maps the groups when a controller can be tested; until then driver_q3s exposes the Touch Plus profile with the devices disconnected.

## Driver devices, untested (2026-12-15, task 17.2)

- Device record copy, from the OS SDK's InputHub (vtable at 0x100840: the device list at 0x7eb50, a per-device query at 0x7efa0): u64 id at 0 (0 or all 0xff: no device), 8 bytes at 8, a u32 at 0x10, four 20-byte strings at 0x14, 0x28, 0x3c and 0x50, then the 28-byte block at 100. Each slot also has a small seqlocked block at +0x108 (u32 sequence, u32 copy, two u16 values; the query returns its high byte when the low byte is set). Which field gives the type and the hand is not known without a controller.
- Bridge: 'C' answers with the CONTROLLER region (commit 92e6a2d). Driver (steamvr/driver_q3s/src/controllers.h, commit 1be889e): two controllers with Valve's Oculus Touch input profile ({oculus}/input/touch_profile.json, controller type oculus_touch: games' Touch bindings apply) and the oculus_quest_plus_controller render models; off until a slot lists a device id; pose from the slot's ControllerTrackingStateV6 with Meta's validity check; the hand from a side named in the record's strings, else the slot order; each new record logged with its fields. Not mapped: buttons, axes, touch, haptics.
- Check without controllers (image 66, bridge 65 and driver 65 bound for one boot): the region arrives (14224 bytes, data at 16), both devices added and off, SteamVR parses the oculus_touch remapping, stable for 30 s.
- First test with a Touch Plus controller (when one is at hand): the logged record fields give the hand and the type; press each input and compare the five input groups to map buttons, axes and touch; check the pose against the render model (Valve's Touch models expect the Oculus driver's controller origin).
