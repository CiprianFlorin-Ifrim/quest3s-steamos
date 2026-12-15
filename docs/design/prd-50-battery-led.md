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
