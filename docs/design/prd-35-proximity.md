---
type: Design Document
title: Proximity sensor
description: How SteamVR learns whether the Quest 3S is worn, from Meta's activity monitor, so that the panel sleeps when it is taken off.
status: stable
tags: [quest3s-steamos, design, power]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T09:27:40Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T09:27:40Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-15T01:49:13Z
---

# Proximity sensor (task 35)

## Need

SteamVR turns the panel off when the headset is taken off, and back on when it is put on, from the headset's proximity sensor (`/proximity`), as on the Frame. Until now driver_q3s held `/proximity` at "worn", so the panel stayed on with the headset on the desk (3 hours seen by the user).

## What the headset has

- **Sensor:** a TMD2635 proximity sensor behind SyncBoss, the microcontroller behind the IMU and the controllers. Linux does not see it directly: SyncBoss reports powerstate events on `/dev/syncboss_powerstate0`.
- **Meta's reader:** the sensors HAL `/odm/bin/hw/vendor.oculus.hardware.sensors@1.0-service`, which already runs in our Android base. It owns `/dev/syncboss_powerstate0` through `libsyncboss.so` (`syncboss_powerstate_init`, `syncboss_powerstate_wait`, and the `syncboss_prox_*` calibration and enable calls) and serves `vendor.oculus.hardware.sensors_java@1.0::IPowerstate/default` over HIDL:

| Code | Method | Notes |
| --- | --- | --- |
| 1 | `registerPowerstateCallback(IPowerstateCallback)` | the new callback first gets the current state (`bootstrap with PROX_ON event`) |
| 2 | `unregisterPowerstateCallback(IPowerstateCallback)` | |
| 3 | `isMounted() -> bool` | true in the IgnoreProx modes, else the last PROX_ON/PROX_OFF |
| 4 | `setBackoff(int seconds) -> bool` | |
| 5 | `setEnabled(bool)` | the HAL drops every SyncBoss event until a client enables them |

- **Callback:** `IPowerstateCallback::notifyPowerstateEvent(int32)`, code 1, one way. Events, from Meta's framework (`com.oculus.os.platform.jar`): 0 SYSTEM_UP, 1 SYSTEM_DOWN, 2 PROX_ON, 3 PROX_OFF, 4 GENERIC_WAKE, 5 BUTTONS, 6 IMU_MOTION, 7 HMD_CONNECT, 8 PAIRING, 11 HMD_DISCONNECT, 12 STANDBY, 13 PAIRED, 14 UNPAIRED.
- **Meta's framework:** `oculus.internal.MountEventNotifier` registers a callback, maps PROX_ON to worn and PROX_OFF to not worn, and drops repeated events. Meta's `trackingservice` also registers one at boot.
- **The HAL's code (sensors service, aarch64):** the reader thread logs each event, then goes on only when the enabled flag is set: PROX_ON and PROX_OFF set the mounted flag, then the listeners are told (PROX_ON dropped in IgnoreProx mode, PROX_OFF dropped in IgnoreProxDoff mode). `setEnabled` logs `Client %d enabling|disabling powerstate.`, sets that flag, and resets the last event to PROX_OFF; it touches no hardware. No Java code in the system calls it; on Horizon OS a native Meta component does.
- **Diagnosis:** `lshal debug vendor.oculus.hardware.sensors_java@1.0::IPowerstate/default` (in the base) prints the last event, a timed event history and the registered callbacks.

## Design

1. **Bridge (`androidbase/q3s-trackbridge.c`):** at start, it gets `IPowerstate/default` from hwservicemanager, calls `setEnabled(true)`, registers its own callback, and asks for a death notice. A HAL death ends the bridge, and the supervisor starts it again (as for the tracker). Events arrive on the bridge's own poll loop, which already serves the head region, so there is no extra thread.
2. **HIDL without libhidlbase (`androidbase/q3s-hidl.h`):** the base programs are built with the NDK, which has no HIDL library, and the platform's `libhidlbase` is C++ with an ABI tied to the platform's libc++. The bridge therefore speaks the HIDL wire format directly on `/dev/hwbinder`: interface tokens, int32 and bool values, `hidl_string` as a buffer object with an embedded buffer (`BC_TRANSACTION_SG`), one local callback object (with IBase `ping` and `interfaceDescriptor` answered), and death notices.
3. **Hand-off:** after the region message, the bridge sends `q3s_presence_msg` (`include/q3s_headregion.h`: magic `Q3SP`, worn, time) on the same connection at each change, and once at connect when the state is known.
4. **Driver (`steamvr/driver_q3s`):** it reads presence messages on the bridge connection and sets `/proximity`. Without a message, or when the bridge is gone, the headset counts as worn, so the panel never goes dark because a reader is missing.

## Verification

- **P1.** The bridge enables the events, registers, and gets the current state; the driver keeps its connection and head tracking (done 2026-12-14: `isMounted 1`, bootstrap PROX_ON, the HAL's last event PROX_OFF after setEnabled, head 788 states/s).
- **P2.** Taking the headset off gives PROX_OFF in the HAL's history and `q3s: the headset is not worn` in vrserver.txt; putting it on gives PROX_ON and `worn` (user).
- **P3.** SteamVR turns the panel off after the headset is taken off and on when it is put back on (user).

## Wear test result and cause (2026-12-14 afternoon)

The user put the headset on and took it off twice: Meta's sensor service delivered no proximity event, only the bootstrap PROX_ON it gives each client at registration. The cause is below the service:
- Meta's sensors service gets proximity from the SyncBoss powerstate events (`SyncbossEventHandler`, `/dev/syncboss_powerstate0`).
- The kernel's `syncboss_powerstate` driver (`drivers/staging/oculus/mcu/syncboss/syncboss_powerstate.c`) pushes the proximity calibration and the enable message to the MCU, and forwards proximity state, only when its device-tree node has `meta,syncboss-has-prox` (`has_prox`); with `meta,syncboss-has-no-prox-cal` it uses dummy calibration, else it loads `PROX_PS_CAL_VERSION`, `PROX_PS_CANC`, `PROX_PS_THDL` and `PROX_PS_THDH` through the firmware loader.
- In our boot the node `/soc/spi@a88000/syncboss_nrf@0/powerstate@0` has only `compatible` and `name`: no `has-prox`, so proximity is never armed and no event can arrive. No `PROX_PS_*` file exists in persist, vendor or odm either, and the firmware path is `/vendor/firmware` only.
- Android detects wearing, so its running device tree must differ (an overlay from the dtbo partition, or another board selection). Next: read the same node's properties under Android, and where the calibration files come from there; then give our boot the same device tree properties and calibration path, rather than faking events.

## Horizon's actual wear detection on the Quest 3S, and ours (2026-12-14 evening)

Under Android the device tree is the same (no `meta,syncboss-has-prox`), and no `PROX_PS_*` calibration exists: the MCU's proximity is not used on this device. Meta's `VrPowerManagerService` (`oculus-system-services.jar`) shows how Horizon decides instead, in its own event log: "sensor changed" (the bootstrap PROX_ON every client gets) moves it to HEADSET_MOUNTED, and "Device Idle notification received" (73 s after boot with the headset on a desk) moves it to WAITING_FOR_SLEEP and STANDBY. The idle notices come from trackingservice's activity monitor over `oculus.internal.power.IVrPowerManager` (`notifyDeviceIdle`, `notifyDeviceNotIdle`, `notifyDeviceAlmostIdle`); a not-idle notice or a wake event brings the headset back to mounted.

Design: q3s-standins already serves `IVrPowerManager` in the base, so trackingservice sends it those notices. It now logs them and passes idle (`'0'`) and active (`'1'`) to the bridge as one-byte datagrams on the abstract socket `@q3s-activity`; the bridge accepts only root and system senders (SCM_CREDENTIALS), keeps the proximity state and the activity state, and tells the driver "worn" unless proximity says off or the headset is idle, changes only (`q3s_presence_msg`). A restarted bridge assumes active until the next notice.

Check P2 (done 2026-12-14): base restarted with the headset on a desk: PROX_ON at registration (worn), trackingservice sent notifyDeviceNotIdle four times and notifyDeviceIdle 64 s after start; the bridge reported "not worn (lying still)", the driver set /proximity off, and SteamVR entered standby 10 s later (activity level 3, the panel black in a screenshot). Check P3 (needs the user): pick the headset up and put it on: notifyDeviceNotIdle, "worn (moving again)", the picture back.

## Standby again after a wake (2026-12-14, 2026-12-15)

Found: after one idle notice and a wake, the headset never went to standby again. trackingservice's activity monitor sets a "PowerManager notified" flag (offset 0x109 of its object) when it sends notifyDeviceIdle, then feeds no more samples to its heuristics, and nothing clears the flag: the monitor is built again only when trackingservice's power state goes back to RUNNING. On Horizon that is the VR power manager's cycle: an idle notice while HEADSET_MOUNTED goes to WAITING_FOR_SLEEP_MSG, then (goToSleep, or 5 s) STANDBY, and the wake goes back to HEADSET_MOUNTED (`VrPowerManagerService`, `VrpmStateMachine`: 1 HEADSET_MOUNTED, 2 HEADSET_UNMOUNTED, 3 STANDBY, 4 WAITING_FOR_SLEEP_MSG; `onEnterState` sends each state to every client). Our stand-in sent 1, then 2 at registration (taken for STANDBY and RUNNING), and never changed state.

Checked on the headset (a test socket in the stand-in): 2 is a no-op for trackingservice (it stays RUNNING); 3 puts it in STANDBY (its sensor clients SLEEP), and head tracking still runs there (about 797 head states a second); 3 then 1 brings it back to RUNNING, and the monitor reports again (not idle, then idle after the headset lies still).

Design: q3s-standins keeps its registered clients and Horizon's state machine, as far as it applies here. HEADSET_MOUNTED at start, and a new client gets the current state. notifyDeviceIdle while mounted goes to WAITING_FOR_SLEEP_MSG, which clients ignore ("VrPowerMonitor, unhandled state: 4"), so trackingservice stays RUNNING and head tracking keeps running while SteamVR is in standby. A wake goes through STANDBY to HEADSET_MOUNTED: the STANDBY to RUNNING step builds trackingservice's activity monitor again, so the next idle notice comes. The wake is the head pose: the SteamVR driver sees it move and the bridge sends one byte '1' on the abstract socket `@q3s-vrpm` (root or system only). Horizon stays in STANDBY after the idle notice and suspends, and its MCU wakes the system on motion; here the SoC does not suspend, and in trackingservice's STANDBY head tracking stopped after about 3 minutes (17 states a second, then none), so a pick-up could not be seen. That is why the stand-in does not stay in STANDBY.

Checks: P4 with a test client as the driver: two idle and wake cycles, each followed by a new idle notice. A wake within the 5 s after an idle notice (the edge case that once left the headset awake for good): 4 -> 3 -> 1, then a new idle notice. With the user: two pick-ups after 80 to 90 s on the desk woke the headset at once and standby came again; after 11.5 minutes of standby (head states 793 to 801 a second throughout) SteamVR left standby and the driver reported the move within a second of the pick-up, and the picture was already on when the user put the headset on.

The black, grey and purple screens the user saw at one wake were the compositor's render thread killed by its real-time limit inside Turnip's wait for a query result, not this design; fixed by Mesa patch 0007 (prd-14).
