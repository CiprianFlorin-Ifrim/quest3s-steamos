---
type: Design Document
title: Battery, charging and the status LED
description: How Steam and SteamVR show the Quest 3S battery and charging state, and how the status LED follows them.
status: draft
tags: [quest3s-steamos, design, power, battery]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T04:05:50Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T04:05:50Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Battery, charging and the status LED (task 50)

## Need

Steam shows the battery level and the charging state, and the headset's status LED shows the power and charging state, as on the Frame.

## Battery and charging in Steam (done for the level)

- Steam reads UPower's display device. UPower shows one battery, the fuel gauge `bq27z561-0`, as Android's battery service reports it (commit 469a0fc hides the PMIC charger's duplicate node `battery` from upowerd). The level is correct.
- On the Mac's USB port (5 V, about 0.64 A) the gauge reads "discharging" at 100 % with a few milliamps out, so Steam counts the headset as on battery (its battery idle-sleep timer applies, task 38). Charging with a real USB-PD charger is not checked yet.

## What the Frame does with its LED

`deckard-led-control.service` runs Valve's `ledcontrol`: it drives the multicolour LED class device `/sys/class/leds/rgb:status` (`multi_index`, `multi_intensity`, `brightness`, `hw_pattern` for the throb) with the colours off, dim green, dim white, white, bright white, white throb, red, yellow, bright yellow and yellow throb. Its inputs are files in `/run/deckardcharger` written by the Frame's charger daemon and by `steamvr.service` (`ac_status`, `battery_status`, `battery_percent`, `vr_state`, `power_event`), and logind's sleep and shutdown signals. Both the charger daemon and the LED service are Frame-only packages, removed from our image.

## The Quest 3S

- The status LED is three separate class devices, `red`, `green` and `blue` (0 to 255), plus `white:indicator`; there is no multicolour `rgb:status`.
- **Meta's rule:** the sensors HAL's `UtilityLedManager` switches the status LED off while the cameras run (seen in the Android base, task 18: the LED went off at the camera start and stayed off). Horizon shows LED states only while the cameras are off (sleep, charging while not in use).
- On this port the cameras run whenever SteamOS is up, standby included, because head tracking keeps running in standby for the pick-up wake (task 35). So under Meta's rule the LED stays off in SteamOS.
- Also seen: `led:torch_2` and `led:torch_3` at 140 of 140 with the trigger `default-on`. To check in Android whether Meta's userspace switches them off (if they are illuminators, they draw power all the time here).

## Options (decision for the user)

1. **Meta's rule (recommended):** no LED states while the cameras run, as now; the LED shows only what the firmware shows outside SteamOS (charging while powered off). Faithful to the hardware's design.
2. **The Frame's LED states while in use:** a small service (C) writes the Frame's colours to the three LEDs from the power supply state and SteamVR's state, against Meta's rule, accepting a possible effect on tracking (to measure with the tracker's quality metrics before choosing).
3. **States only in standby with tracking paused:** would need standby to stop the cameras, which breaks the pick-up wake.

## Next

- The charging state with a real charger (user).
- The torch LEDs' state in Android.
- The LED decision.

## Charger state for Steam, the Frame way (2026-12-15)

- How Steam's client finds the battery (steamclient.so, CBatteryStateManager, ThreadedComputeBestBatteryQueryMode): query mode 4 with -batterytestmode, else mode 3 when /run/vpower answers (battery_percent and the other files), else mode 2 (/sys/class/power_supply/BAT`<n>`), else mode 1 (SDL3's SDL_GetPowerInfo). Steam's logs on this port: "Initialized battery manager with query mode: 1". SDL reads every battery node, sees the fuel gauge's "Discharging" at 100 % on the Mac's USB supply, and reports on-battery, so Steam logged "BIsOnBattery = true" and "k_EACState_Disconnected" and ran its battery idle sleep (task 38) while plugged in.
- On the Frame, Valve's deckard-charger.service links /run/vpower to /run/deckardcharger, where deckard_charge_daemon writes (each file through .tmpfile and rename, no newline):
  - ac_status: "Disconnected" when USB is offline; "Connected slow" when the USB PD contract is under 40 W (voltage in uV x current in uA x 1e-12); "Connected" otherwise.
  - battery_status: the charger's status (Unknown, Charging, Discharging, Not charging, Full, the kernel's order); "Full" while USB is online above 93 %; "Not charging" while online, the status is Discharging and the battery current is between 0 and -10 mA.
  - battery_percent ("%0.01f"), secs_until_shutdown_request and secs_until_battery_full ("%d", from the battery's time_to_empty_avg and time_to_full_avg), typec_contract ("Valid=%i, Voltage=%imV, Current=%imA").
  Valve's LED controller reads the same folder.
- Design: q3s-charger (C, tools/power/q3s-charger.c) and q3s-charger.service, the same unit shape as Valve's (RuntimeDirectory deckardcharger, the /run/vpower link, before basic.target), the same files, rules and formats, every 2 s. Sources: the PMIC charger's node (battery: status, time estimates), the fuel gauge (bq27z561-0: capacity as Android's battery service and UPower show it, current), usb (online) and the ucsi source node (the PD contract). Rejected: renaming or adding a BAT0 node (mode 2 has no AC state) and changing SDL's view (Steam's own idle rules should see what the Frame shows).
- First run (scratch folder, Mac USB-C port): ac_status "Connected slow", battery_status "Full", battery_percent "100.0", secs_until_battery_full "0", secs_until_shutdown_request "-1", typec_contract "Valid=1, Voltage=5000mV, Current=3000mA".

## Decided design (2026-12-15, with the user)

Charge tiers and Steam:
- q3s-charger sorts the negotiated USB-PD power into three tiers: slow under 18 W (Meta's minimum for the Quest 3S, its in-box adapter is 18 W), normal from 18 to 40 W, fast from 40 W (Valve's limit) up to the 45 W of Meta's dock adapter. The thresholds are named constants.
- Valve's files stay as they are for Steam: ac_status is "Connected slow" for slow and "Connected" for normal and fast (Steam's client knows only Connected, ConnectedSlow, Disconnected and Unknown), so Steam's standard battery icons apply unchanged. A new file next to them, charge_speed ("none", "slow", "normal", "fast"), carries the three tiers for our own users.
- A small SteamVR client of ours shows a SteamVR notification (the public IVRNotifications interface) when a charger is plugged in and when its tier changes ("Slow charger", "Charging", "Fast charging"). Steam itself is not changed (its notification list is not open to other programs). The client waits for changes of the charge files and renders nothing itself, so its cost is negligible.

Power LED, only while the headset is not worn (off while worn, as Meta's sensors HAL keeps it while the cameras run):
- yellow breathing: slow charging; green breathing: normal charging; cyan breathing: fast charging; green static: full (the charger's "Full" state, not exactly 100 %);
- red double flash (on, off, on, long pause): plugged in but not charging (heat pause, or a supply too weak for the load);
- no charger: off; no charger and under 20 % (off again above 22 %): red static;
- low battery with a charger: the charging colour wins; headset powered off: the firmware's own charging light.
- Breathing and flashing by the LED hardware's patterns where the driver offers them (no CPU wakeups), a slow software pattern otherwise. A tier must hold for a few seconds before the colour changes. Moderate brightness.
- Architecture as on the Frame: q3s-charger writes the state files, a separate small LED service reads them and drives the red, green and blue LEDs (as Valve's ledcontrol reads /run/deckardcharger); q3s-androidbase no longer gives the LED files to Meta's services, so the two cannot fight over the LED.
- Brightness: a driver setting (as the hand modes), changed in SteamVR's settings file or by command. Valve's own "Status LED brightness" slider (SteamOS/StatusLEDBrightness) is limited to the Steam Deck OLED by a board check, and enabling it would mean posing as a Steam Deck; left aside unless a way is found that Steam client updates do not undo.

To check with the user: the negotiation with Meta's 18 W and a 45 W adapter in SteamOS and in Horizon (the contract voltage and current, the battery current, the time to full); the LED driver's hardware pattern support.

## Implemented (2026-12-16)

- **Tiers:** q3s-charger writes charge_speed ("none", "slow", "normal", "fast") from the USB PD contract, a new tier only after it held for two reads (4 s); Valve's files are unchanged. On the Mac's USB-C port (15 W): "slow".
- **LED hardware:** Qualcomm's tri-LED driver on the PMXR2230, three channels (red, green, blue) with brightness, breath and a timer trigger. "breath" runs the LPG's lookup table from pmxr2230.dtsi (0 to 100 % and back in 20 steps of 100 ms: a 2 s breath, peak 100 %), shared by the three channels, so yellow and cyan breathe in step. The table is fixed in the device tree, so the breathing peak cannot be dimmed at run time.
- **LED service:** q3s-led reads charge_speed, battery_status and battery_percent, and q3s-power's /run/q3s-power/worn (written from the driver's worn reports), and shows the decided states while not worn; static colours at 64 of 255; the double flash in software; a new state must hold for 0.5 s (the inputs are several files). q3s-androidbase gives only the camera indicator's LED files to system, so Meta's services cannot switch the status LED off.
- **Notification:** q3s-charge-notify shows "Slow charger", "Charging" or "Fast charging" through IVRNotifications on plug-in and tier change.
- **Open:** the brightness as a driver setting; the check with real 18 W and 45 W chargers (50.2.4).
