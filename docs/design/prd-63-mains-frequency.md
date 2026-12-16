---
type: Design Document
title: Mains frequency for the tracking cameras
description: Why Meta's tracker logs camera timestamp errors, and how the cameras would follow the local mains frequency as on Horizon.
status: draft
tags: [quest3s-steamos, design, tracking, cameras]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T05:24:34Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T05:24:34Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-15T14:05:48Z
---

# Mains frequency for the tracking cameras (task 63)

## Need

Meta's tracker logs camera frame timestamp errors for the whole session ("[worldTracking] 38 FrameSets had unexpected timestamps ... observed period: 20.000ms, expected period: 16.666ms", about once a second). The cameras must run at the mains frequency (to avoid flicker from room lights), and the tracker's frame collator must expect the same rate, from the first frame, as on Horizon.

## What happens in the base today

From the base journal of one boot (2026-12-15):

- Meta's camera mux config (`vendor/etc/cameramuxmode/configv2.json`) gives both camera systems, `worldTracking` (cameras 0 to 2) and `color` (cameras 4 and 5), the frame rate variant `utility`: their rate follows the mains frequency.
- 21.8 s: `worldTracking` applies its mux mode with a collator period of 16.666 ms; trackingfidelityservice logs "Updating utility frequency to 60Hz from default".
- 24.2 s: the flicker sensor (VD628x) measures 100 Hz flicker, so trackingfidelityservice switches to "50Hz from flicker_sensor"; only the colour system logs the change ("[color] Setting utility frequency to 50", period 20 ms).
- 24.3 s: the first collator error. The camera timing is now on a 50 Hz grid, but `worldTracking`'s mux mode is not applied again, so its collator keeps 16.666 ms for the rest of the session.

## What Horizon has that the base does not

trackingfidelityservice takes the frequency from several sources in order: the user's setting, a detected value, the last value from the light sensor, the geolocation, and the flicker sensor. The first ones are preferences, read through Meta's OS SDK (`createPreferencesManager`), which talks to the binder service `PreferencesService` (`vros.preferences.IPreferencesService`, 41 calls: typed get and set calls for integer, long, float, double, boolean and string values, in plain, "Current" and per-user variants, plus `getType`, `reset`, `registerListener`, `unregisterListener`, `profile`). On Horizon a system service serves it; the base has none, so every preference read fails ("IOT:PreferenceManager: Failed to fetch key: travel_mode" from trackingservice too) and the frequency starts from the default, 60 Hz. The preference keys for the frequency are `electric_grid_line_frequency` (the user's choice), `detected_electric_grid_line_frequency` and `last_als_utility_frequency`.

## Design

A `PreferencesService` stand-in in `q3s-standins`, next to the other stand-ins for Meta's system services:

1. **Calls:** all 41 calls of `vros.preferences.IPreferencesService` with Meta's transaction codes (1 setInteger ... 41 profile, from the OS SDK's proxy), descriptor `vros.preferences.IPreferencesService`, service name `PreferencesService`. Typed values; numeric reads convert between the numeric types; a read of a missing key fails with an error status (as the callers already handle today when the service is missing, so they keep their own defaults; what Horizon's service returns for a missing key is not known); `getType` is refused and logged until its numbering is known; listeners (`vros.preferences.IPreferencesListener`, `onChanged(vector<String16>)`, one way) are told when their keys change.
2. **Kept across boots:** the values live in `/data/vendor/q3s/preferences` in the base, which is SteamOS's `/var/lib/q3s/android/data/vendor/q3s` (the same mechanism that keeps Wi-Fi's `/data/vendor/wifi`). What Meta's services write, such as the light sensor's last frequency, is there at the next boot before the cameras start, as on Horizon. A new file is written and renamed on each change.
3. **The user's setting:** `/etc/q3s/mains-frequency` on SteamOS (50 or 60), when the user writes one, becomes `electric_grid_line_frequency` (Horizon's user setting) through q3s-androidbase and the supervisor's property `ro.q3s.mains_frequency_user`; without the file the key is removed.

So from the second boot on, `worldTracking` starts with the measured period and the flicker sensor only confirms it; with the user's setting, from the first boot.

### Rejected

- **The time zone as the location:** SteamOS keeps its default zone (America/Los_Angeles, a 60 Hz zone) until the user sets one; on this headset, in a 50 Hz country, it would give the wrong value.
- **Applying `worldTracking`'s mux mode again after a frequency change** (from our side, through `ICameraProvider::applyMuxModeByName`): trackingfidelityservice owns the mux modes and would fight a second writer, and it hides the cause instead of giving the tracker the source Horizon gives it.
- **A fixed 50 Hz:** wrong for 60 Hz countries; the frequency has to follow the place, as on Horizon.

## Open

- Which keys trackingfidelityservice writes after a flicker measurement (the stand-in logs every set call); if it writes none, the stand-in has to keep the measured value itself.

## Verification

1. On the second boot, trackingfidelityservice logs the frequency "from" a preference source before `worldTracking` starts, with 50 Hz here.
2. No "unexpected timestamps" collator errors over 10 minutes of tracking (today about one a second).
3. trackingservice's preference reads (`travel_mode`) no longer fail.
4. Head tracking unchanged (the bridge's pose rate and the compositor's frame timing as before).

Results (2026-12-15, image 59, lights on, 17.8 minutes): 2 passes: worldTracking's collator moves from 16.666 ms to 20 ms two seconds after the flicker sensor reports 50 Hz, and only 16 single-frame gaps were logged instead of about one error a second. 4 passes (788 to 794 head states a second). 1 is not met: trackingfidelityservice reads `electric_grid_line_frequency` and `detected_electric_grid_line_frequency` but writes neither after its measurement, so the next boot again starts at 60 Hz and switches after the flicker sensor; the stand-in would have to keep the measured value itself (open). 3: `travel_mode` was missing; the stand-in now stores Horizon's value (off) when the key is absent.


Check 1 on later boots (2026-12-15, images 60 and 61): it passes from the second boot on. trackingfidelityservice stores `last_als_utility_frequency` (50 here) through the stand-in after its first measurement, and at the next start it reads it and applies 50 Hz 12 ms later (log source "flicker_sensor", the light sensor's stored value; a fresh measurement took 2.4 s on the first boot), before `worldTracking` starts: its collator starts at 20 ms ("started at 25.34") with no 60 Hz step. Collator reports: 0 in the first minutes of the image 61 boot, 51 over about 3.5 hours of the image 60 boot, against about one a second before the stand-in. The earlier "not met" came from the first boot after the stand-in, when nothing was stored yet.