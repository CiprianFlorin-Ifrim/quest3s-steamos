---
type: Design Document
title: Tracking stability: time, CPU idle and interrupts
description: Why Meta's sensors HAL aborted every few minutes, and how clock steps, CPU idle states and interrupt balance keep tracking up.
status: stable
tags: [quest3s-steamos, design, tracking]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-14T11:24:17Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-14T11:24:17Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-14T18:13:56Z
---

# Tracking stability: time, CPU idle and interrupts (task 44)

## Need

Meta's sensors HAL aborted every few minutes in some boots (17 times in one boot), taking head tracking down with it: SteamVR hid its view, Steam's windows jumped, and tests could not be trusted. Head tracking must stay up for the whole session, as on Horizon OS.

## Findings

- **The abort:** `kernel reported offset calculation error for MCU offset`, after the kernel's `syncboss_nsync: nsync offset drift has exceeded limit N consecutive times`.
- **Meta's check** (`syncboss_nsync.ko` in odm_dlkm, `compute_offset_locked`, disassembled): at each update the growth of the offset between the processor's clock and the microcontroller's may not exceed 600 ppm of the elapsed time, plus 1 us (about 21 us per 33 ms update); only growth in the positive direction counts. After 26 over-limit updates in a row the driver reports error state 2, which the HAL reads and aborts on. The processor side is `ktime_get()`, CLOCK_MONOTONIC.
- **The trigger:** systemd-timesyncd corrects offsets under 0.4 s by slewing through the kernel's NTP loop, which pulls CLOCK_MONOTONIC at the offset divided by 2^(2 + time constant) per second, far over 600 ppm for seconds after a sync. A forward pull trips the driver, a backward pull does not. Every abort came seconds after a timesyncd adjustment: after the first sync of a boot, after NetworkManager restarts (which make timesyncd sync again), and two seconds after timesyncd was turned back on. With timesyncd stopped and the kernel frequency at 0, the steady over-limit count changed (29 to 105 a minute) but nothing aborted: the steady rate is not the trigger, the slewing bursts are. Whether a boot crashed depended on the sign of the boot-time error of the clock seeded from the hardware clock.
- **Android:** no daemon slews the clock. Its network time service steps the wall clock (a step of CLOCK_REALTIME leaves CLOCK_MONOTONIC alone), and Qualcomm's `time_daemon` keeps the hardware clock offset (our `q3s-rtc-offset`). The kernel's NTP status stays unsynchronized, so the kernel never tries to write the hardware clock (`CONFIG_RTC_SYSTOHC`), which this board refuses anyway.
- **CPU idle:** Meta's `init.anorak.debug.rc`, imported by `init.anorak.rc` on every build, turns off cpuidle `state2` (C4, 1.85 to 1.9 ms exit latency) on CPUs 0 to 5, all six cores, at early-init: "T184370261 - C4 CPU idle causes crashes if CPU tracing is used". The CoreSight ETM tracers (36 CoreSight devices) are in this kernel too.
- **Interrupts:** Meta runs Qualcomm's `msm_irqbalance` (class core, root) with `/vendor/etc/msm_irqbalance.conf`: every CPU priority 1, the arch timer, PMU and memory timer interrupts left alone. Without it every interrupt stayed on CPU 0, SyncBoss's (over 2 million) among them.
- **SyncBoss "bad magic from MCU (value: 0xcacacaca)":** not a fault. 0xcacacaca is the MCU's busy reply (`SPI_RX_DATA_MAGIC_NUM_MCU_BUSY`): Meta's driver (`syncboss_spi_core.c`, `spi_nrf_sanity_check_trans`) returns `-EAGAIN` and the transaction is retried. It logs only when a data-ready interrupt had fired, rate limited. The driver's counters (`spi0.0/control/stats`) on root image 39 after 21 minutes: 884 busy replies, 0 bad checksums, of 1,085,438 transactions (0.08 %). Under Android, worn (Horizon home and Store): 54 busy replies of about 102,700 transactions (0.05 %), 0 bad checksums; unworn Android tracking is idle and shows none. The same behaviour at a similar rate, so this is closed.

## Design

1. **Time (`timesync/q3s-timesync.c`, `systemd/q3s-timesync.service`):** a step-only SNTP client replaces systemd-timesyncd. It reads timesyncd's configuration (`NTP=`, else `FallbackNTP=`, else systemd's built-in Arch pool), asks one server four times per round and keeps the answer with the shortest round trip, and steps CLOCK_REALTIME when the offset is over 50 ms. It never calls adjtimex. Rounds every 15 minutes (the crystal can be about 100 ppm off, 0.36 s an hour), retries after 4, 8, ... 300 s. It keeps timesyncd's interface: user `systemd-timesync`, only `CAP_SYS_TIME`, timesyncd's sandboxing, `/run/systemd/timesync/synchronized` (systemd-time-wait-sync, `q3s-rtc-offset.path`), the mtime of `/var/lib/systemd/timesync/clock`, and `50-q3s-timesync.list` in `ntp-units.d`, so timedated (Steam's "set time automatically") turns it on and off. systemd-timesyncd is masked. As on Android, the kernel's NTP status stays unsynchronized, so `timedatectl` shows "System clock synchronized: no"; nothing in Steam or steamos-manager reads it.
2. **C4:** the init turns cpuidle state2 off on CPUs 0 to 5 right after it starts, as Meta's early-init does.
3. **msm_irqbalance:** `service vendor.msm_irqbalance` in the Android base, from Meta's own `init.anorak.rc` entry and configuration. The supervisor now splits init script words as Android's init does (quotes and backslashes): Meta's entry quotes its `-f` argument.

## Verification

- **T1, the trigger:** with the kernel's NTP loop cleared, the clock set 150 ms behind (the case that crashed under timesyncd): q3s-timesync stepped it +132.6 ms; the driver's longest over-limit run stayed at 4; no abort (2026-12-14).
- **T2, boots:** three boots of root image 35 and boot image v35: boot-time steps of +531, +381 and +666 ms (+381 is under timesyncd's 0.4 s step limit, so timesyncd would have slewed it forward); 0 aborts, longest over-limit run 2 (2026-12-14).
- **T3, soak:** 30 minutes after a boot (2026-12-14, 03:24 to 03:54 headset time): 0 aborts, 0 runs of 26, longest over-limit run 2; three rounds of q3s-timesync: the boot step (+666 ms), an offset of -29.9 ms (within the threshold) and a step of -60.2 ms (the crystal runs about 67 ppm fast).
- **T4, interface:** `timedatectl` NTP service active, timesyncd masked, the synchronized flag made, `q3s-rtc-offset` ran on it; C4 off on 6 of 6 CPUs; msm_irqbalance running ("msm-irq_balance (1.3) initialized"), the display interrupt moved off CPU 0.
