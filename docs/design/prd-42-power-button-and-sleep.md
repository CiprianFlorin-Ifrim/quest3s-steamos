---
type: Design Document
title: Power button and sleep
description: How the Quest 3S sleeps and wakes as Horizon does, with Steam's own sleep and real power management.
status: draft
tags: [quest3s-steamos, design, power]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-16T19:30:49Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-16T19:30:49Z
---

# Power button and sleep (task 42)

## Need

The power button behaves as on Horizon and on the Steam Frame: a tap puts the headset to sleep and the next tap wakes it, a hold opens Steam's power menu (sleep, shut down, restart). Sleep is real power management, as Horizon does it: the screen off, Meta's tracking and cameras asleep, and the system suspended, so the battery lasts; at the wake everything comes back in about a second and the dashboard is in front of the user where they look.

**Storage (user, 2026-12-16).** During development the root file system and the home come from the Mac over the USB link (served into the headset's RAM). The finished port is flashed and runs standalone from the headset's own storage. So the design targets real suspend; the USB root only limits what can be tested now, and is not a reason to design around it.

## What Horizon does (Meta's firmware v71, oculus-system-services, `oculus.internal.VrPowerManagerService`)

- The power key goes to Android's PowerManager: `goToSleep()` turns the screen off and sends `SCREEN_OFF`. The VR power manager's state machine (`HmdVrpmStateMachine`) follows: STANDBY. Its clients get each state; trackingservice maps it to its own power state (state 3, standby, is its SLEEP: cameras and SLAM off; see q3s-standins and prd-16). Android then suspends.
- At the wake `wakeUp()` turns the screen on, the state machine leaves STANDBY (it calls `wakeUp` again, "VrPwMng:leave-standby"), enters HEADSET_MOUNTED (tracking RUNNING) and resets the screen brightness.
- Autosleep: taken off, the headset goes to UNMOUNTED, then after the autosleep timeout to WAITING_FOR_SLEEP_MSG, which calls `goToSleep()`; a further 5 s timeout (`WAITING_FOR_SLEEP_MSG_TO_STANDBY_TIMEOUT`) moves it on to standby.

## What the Steam Frame does

- logind ignores the power key (`10-logind-no-powerbutton.conf`); Valve's `steamos-powerbuttond` (a user unit of the VR session) sends `steam://shortpowerpress` on a tap and `steam://longpowerpress` while held.
- Steam's client (steamui.so) turns the short press into its sleep (`OnPowerButtonPressedShort`, `SleepManager.NotifyRequestSuspend`): Steam's sleep flow, then logind's Suspend. The long press sends `SleepManager.NotifyShowPowerMenu` to Steam's UI.
- In VR the power menu is Steam's VR gamepad UI: SteamVR's dashboard asks for it with the VRGamepadUI request `ShowPowerMenu#1` (an empty `CVRGamepadUI_Message_ShowPowerMenu_Request`), sent as a mailbox message `{type "vrgamepadui_message", header, payload}` to `web_steam_mailbox`; the header is `CVRGamepadUI_Message_Header` (name 1, message_id 2, response_to_message_id 3, is_error_response 4).

## The Quest 3S today (2026-12-16, images 92 to 103)

- `q3s-powerbuttond` (tools/power) replaces Valve's daemon, as its hold time is built in: the device is the one udev tags `STEAMOS_POWER_BUTTON` (the PMIC key); while Meta's sensor lock is engaged `q3s-sensorlock-guard` holds it, so the unlocking press does nothing else.
- Steam's two addresses reach Steam and show nothing: the long press opens the menu in Steam's flat main window, which is not shown in VR, and Steam's sleep cannot suspend (our sleep configuration refuses it while the root is on USB).
- The hold (1 s, the user found 2 s too long) now renames `q3s-powermenu` into the session's runtime folder and `q3s-sensorlock-prompt` sends the dashboard's `ShowPowerMenu#1` through vrserver's web socket: Steam's power menu shows in VR (Sleep, Shutdown, Restart Device, Restart SteamVR, Change Account, Sign Out, Cancel).
- The tap toggles `q3s-sleep`, and driver_q3s turns the panel's backlight off and reports the headset as not worn (SteamVR's standby); the next tap turns the backlight back on and reports worn, and SteamVR places the dashboard in front. This is an interim sleep: the system stays awake and Meta's tracking keeps running.

## Design (decided with the user, 2026-12-16): Horizon's sleep with real power management

The tap goes back to Steam's own sleep (`steam://shortpowerpress`), so the tap and the power menu's Sleep are one path, with Steam's sleep animation and its sleep and wake notices. Steam asks logind to suspend; logind is allowed to for the session user (polkit), and the suspend step itself is ours.

**Stage 1, standby (the system stays up).** `systemd-suspend.service`'s ExecStart is replaced by `q3s-standby` (C). While it runs logind has sent `PrepareForSleep(true)` (SteamVR's vrserver and NetworkManager act on it) and holds other power actions; when it exits logind sends `PrepareForSleep(false)`. It:

1. turns the panel's backlight off at once;
2. puts Meta's tracking to sleep as Horizon does: q3s-standins sets the VR power state to STANDBY, so trackingservice goes to SLEEP (cameras, their LEDs and SLAM off) and mrsystemservice stops its streams;
3. drops the CPU and GPU to their lowest levels (q3s-power's idle levels, prd-46) and puts Wi-Fi into power save;
4. waits for the power key (a tap wakes; the guard and q3s-powerbuttond leave the key to it while it runs);
5. at the wake: the VR power state to HEADSET_MOUNTED (tracking RUNNING; its IMU part took 0.43 to 0.66 s from STANDBY on images 95 and 98, about 0.6 s more from SLEEP), the backlight back to its value, the clock levels back, then exits; SteamVR resumes and the driver reports worn, so the dashboard is placed in front of the user.

**Stage 2, real suspend.** The same program, after steps 1 to 3, suspends the kernel (`/sys/power/state`), with the power key as the wake source, and runs step 5 after the resume. This is the battery saving; Meta's kernel supports it (Horizon suspends every day). Before it is the default it needs, in order:

- a timed suspend and wake (RTC alarm, 42.2) that brings back the display, the GPU, Wi-Fi, Bluetooth, sound (the ADSP), SyncBoss and Meta's tracking (which must be asleep before the suspend, 42.5);
- the power key as the wake source (42.3);
- the root and home on the headset's storage (the finished, flashed port); during development the USB root may not survive the USB link's suspend, so stage 2 is an opt-in test until then.

**Also as Horizon:** autosleep when the headset is taken off (not worn for the autosleep time, then the same standby), and later the pick-up wake if SyncBoss offers one.

## Checks

- A tap: the screen goes black at once, Meta's tracking reports SLEEP (trackingservice log), the cameras stop; the next tap: the view is back within about a second with 6DoF, and the dashboard is in front of where the user looks.
- The power menu's Sleep does the same as a tap; Shutdown and Restart Device work.
- Power: the battery current in standby (stage 1) and in suspend (stage 2) against awake and idle.
- Stage 2: ten suspend and wake cycles with every device back (display, GPU, Wi-Fi, Bluetooth, sound, tracking, controllers).
