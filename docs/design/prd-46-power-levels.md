---
type: Design Document
title: CPU and GPU performance levels
description: How SteamOS applies Meta's VR levels for the GPU and the CPU while the headset is worn, so that SteamVR holds its frame rate.
status: stable
tags: [quest3s-steamos, design, power]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T13:06:54Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T13:06:54Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# CPU and GPU performance levels (task 46)

## Need

SteamVR must hold its frame rate at Meta's full eye-buffer resolution in games, as Horizon OS holds its apps' rates, without running the chip hotter than Meta does. Today the GPU scales freely between 285 and 690 MHz under Qualcomm's `msm-adreno-tz` governor; during a frame-timing run it sat at 350 MHz and 80 percent busy, and dropped frames rose with it. SteamVR rated the GPU slow (GPU speed 450) partly for the same reason.

## What Meta's Android does (measured on this headset, firmware v71, 2026-12-14)

From Meta's power HAL configuration, `/vendor/etc/powerhint.cfg` (TOML, 943 lines), and adb readings in Android (logs/android-power-snapshot.txt in the work folder):

- **VR levels:** `[clocks_cpu]` VR_MODE_0..5 = 691.2, 1094.4, 1382.4, 1651.2, 1920.0, 2054.4 MHz; `[clocks_gpu]` VR_MODE_0..7 = 285, 350, 456, 492, 545, 599, 640, 690 MHz. Meta's VR power manager (`vrpowermanager`, `oculus.internal.power.IVrPowerManager/default`, `vrdevice`) applies the level a VR app asks for.
- **With Horizon's home active** (20 s after boot): the GPU pinned at one clock, minimum = maximum = 456 MHz (level 2); the little CPU cluster with a minimum of 1382.4 MHz (level 2); the big cluster raised too (boot boost); `idle_timer` 80, `bus_split` 1.
- **Idle on the desk** (108 s, not worn): the GPU released to its full range (285 to 690, at 285); the little cluster pinned at 1382.4 MHz; the big cluster on schedutil over its full range.
- **Scheduler:** `sched_swqueue` = 1 and WALT not loaded: Meta's `init.anorak.rc` loads `sched-walt` only with `vendor.scheduler.schedutil=false`; with `true` it keeps schedutil and turns on Meta's swqueue. This firmware runs the schedutil branch. The scheduler tunables equal powerhint.cfg's default block (latency 10 ms, minimum granularity 2.25 ms, wakeup granularity 2 ms, migration cost 0, util clamp min RT 0, energy aware 1). DDR's bandwidth monitor minimum 547.2 MHz.
- **Also matched already:** C4 off on all six CPUs (task 44), msm_irqbalance (the display interrupt on CPU 5).

## SteamOS on the Quest today (2026-12-14)

| Setting | SteamOS here | Meta (powerhint.cfg default) |
|---|---|---|
| sched_swqueue | 0 | 1 |
| sched_latency_ns | 18 ms | 10 ms |
| sched_wakeup_granularity_ns | 3 ms | 2 ms |
| sched_migration_cost_ns | 0.5 ms | 0 |
| sched_util_clamp_min_rt_default | 1024 | 0 |
| sched_pelt_multiplier | 1 | 2 |
| sched_cfs_bandwidth_slice_us | 3000 (Valve's sysctl.d) | 5000 |

`sched_util_clamp_min_rt_default` matters most: at 1024 every real-time thread (SteamVR's compositor at SCHED_RR 80) asks for the highest CPU clock; Meta sets 0 and instead gives VR its clock floors (the little cluster at 1382.4 MHz) and pins its timewarp thread to CPU 5 (`ro.ovr.timewarpCpuAffinity` 5). So the scheduler values go together with the VR levels (design 2), measured together; one of them (the CFS bandwidth slice) overrides a Valve choice and needs a reason to.

## What the Steam Frame does

steamos-manager's device file for the Frame (`/usr/share/steamos-manager/devices/steam-frame.toml`) gives CPU caps per performance profile (Performance, Balanced, Powersave) and a GPU devfreq range with `min_freq` 500 for Steam's manual GPU clock setting; the Frame's SteamVR settings name the profiles (`performanceSteamOSManagerCustomProfile`, `powersaveSteamOSManagerCustomProfile`). The Quest 3S has no device file yet (task 40), so Steam's performance settings do nothing.

## Design (the user chose Horizon's pinning on 2026-12-15; see Implementation)

1. **Scheduler as Meta runs it:** `sched_swqueue` 1 and powerhint.cfg's default scheduler tunables, at boot (they apply with or without VR).
2. **VR levels while SteamVR runs and the headset is worn:** a GPU floor at Meta's home level (456 MHz, VR_MODE_2) with the governor free to go up to 690 MHz, and the little cluster's floor at 1382.4 MHz, as Meta applies for its home; released (Meta's idle state) when SteamVR stops or the headset is taken off (proximity, task 35). Unlike Meta's pinning, a floor lets the governor go higher for heavy games, which SteamVR cannot ask for (SteamVR offers no performance-level API: its runtime has XR_META_performance_metrics, not XR_EXT_performance_settings).
3. **steamos-manager device file (task 40):** the Quest's CPU policies and GPU devfreq range in the Frame's format, with profiles from Meta's levels, so Steam's performance settings work.
4. **Thermals:** Meta's thermal limits stay in force (the kernel's thermal zones and Meta's thermal configuration module); any floor is dropped when a thermal zone throttles.

## Checks

- Frame timing (tools/frametiming) in a game at 1680x1760 and 90 Hz: dropped frames and compositor GPU time, before and after.
- Temperatures (thermal zones) over 30 minutes against the same run on Android.
- The floor is released when SteamVR stops and when the headset is taken off.

## Measured worn (2026-12-14, the user wearing it in Android)

Sampled every 5 s through adb (sysfs: kgsl devfreq, cpufreq policy0 and policy2):

| State (top activity) | GPU | Little cluster (policy0) | Big cluster (policy2) | GPU load |
|---|---|---|---|---|
| Unworn, idle | 285-690 MHz, governor free | pinned 1382.4 MHz | 691.2-2361.6 MHz | 0 % |
| Lock screen (SensorLockActivity), just worn | pinned 456 MHz | 1382.4-2054.4 MHz | 2054.4-2361.6 MHz | 2-3 % |
| Horizon home and the Store (ShellEnvActivity, StoreActivity) | pinned 545 MHz (min = max) | pinned 1920 MHz (min = max) | 1920-2361.6 MHz | 21-37 % |

So while the headset is worn, Horizon pins the GPU and the little cluster at a fixed level per state instead of letting the governors move, and lifts the big cluster's floor. 545 MHz is between the 456 and 690 MHz steps seen idle; the levels follow the app state, not the load (load stayed under 40 %). This is the reference for the design above.

## Implementation (2026-12-15)

The user chose Horizon's pinning. `tools/power/q3s-power.c` (root, `systemd/q3s-power.service`) is the only writer of the clock limits. It holds Horizon's two measured states:

| State | GPU (devfreq) | Little cluster (policy0) | Big cluster (policy2) |
|---|---|---|---|
| Idle (not worn, or SteamVR not running) | 285-690 MHz, governor free | pinned 1382.4 MHz | 691.2-2361.6 MHz |
| Worn while SteamVR runs | pinned 545 MHz (powerhint.cfg VR_MODE_4) | pinned 1920 MHz | 1920-2361.6 MHz |

It starts idle. driver_q3s connects to `/run/q3s-power.sock` (group steamos) and sends `1` or `0` whenever its worn state changes, and checks the link once a second, so a restarted service gets the state again. When the connection closes (SteamVR stops or crashes) the idle levels apply. Each change opens the range, then writes the maximum, then the minimum, so every write keeps min <= max. Thermal protection keeps priority: KGSL clamps the GPU level to its thermal level after min and max (kgsl_pwrctrl.c), and cpufreq lowers a minimum above the thermal maximum (cpufreq_verify_within_limits). Meta's VR sections also cap the thermal cooling devices (`cdev0_upper_limit`); that is not copied, so throttling may go deeper than on Horizon. Meta's file names `cpu2` (the 4-core cluster) for the pinned CPU level, but the measurement on this headset showed policy0 pinned at 1920 MHz and policy2's floor at 1920 MHz; the measurement is followed.

Results on the headset (2026-12-15): SteamVR start pins the worn levels; not worn gives the idle levels, worn again the worn levels; the driver's disconnect gives idle; a service restart is idle until the driver reconnects within a second and sends worn. Frame timing in SteamVR's home, 30 s each: compositor GPU time 7.55 ms a frame and 19 dropped frames with the governor (the GPU at 285 MHz), about 4.5 ms and 1 dropped frame with the worn levels.

## GPU levels that match Steam's slider (decided with the user 2026-12-15, postponed until tested, task 73)

- Steam's manual GPU clock slider moves in 100 MHz steps counted from ManualGpuClockMin (steamos-manager's interface carries only the clock, its minimum and its maximum; no level list or step). Meta's GPU levels (kgsl gpu_available_frequencies, v71) are 285, 317, 350, 421, 456, 492, 545, 599, 640 and 690 MHz, each paired with a voltage corner. Checked live: q3s-power applies every request (285 to 690 MHz) and returns to the worn level at Steam's default range; Steam writes the minimum and the maximum separately, so the worn level shows for a moment between the two writes.
- Decision: new GPU levels on Steam's steps, 300, 400, 500, 600 and 700 MHz, with ManualGpuClockMin 300 and ManualGpuClockMax 700, so the slider labels are the real clocks. Each new level takes the voltage corner of the nearest official level: 300 the corner of 317 (under it), 400 the corner of 421 (under it), 500 the corner of 492 (8 MHz above it), 600 the corner of 599 (1 MHz above it), 700 the corner of 690 (10 MHz above it, above Meta's top level). The levels go into the device tree of our boot image (Meta's prebuilt KGSL and the GMU build their table from it), each with the bus vote of its corner's official level.
- Tests before keeping them: each level under a sustained GPU load and at high temperature (no GPU faults, no resets, no throttling surprises), the measured clock at each slider step, and the power draw against the official neighbours. Alternative if a level fails: q3s-power snaps Steam's requests to the nearest official level (the labels then stay in Steam's steps).
- Also to do with it: q3s-power waits a few milliseconds after a request change before applying it, so the two separate writes of one slider change apply once.
