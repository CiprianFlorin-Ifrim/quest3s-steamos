# Frame Session Design

Task 30 (30.1 and 30.3): boot SteamOS on the Quest 3S into the Steam Frame's own session, so that the Steam client runs in VR as on the Frame, and put everything the session needs into the boot image, so that a reboot loses nothing that was set up by hand.

## Goal

After `fastboot boot`, with no manual step: the Android base with Meta's tracking, SteamVR on our driver, gamescope on its OpenVR backend, and the Steam client, whose Big Picture UI shows as a SteamVR overlay. The user logs in to Steam (the QR code login needs no keyboard) and sees the library.

## How the Frame starts its session

From the Frame's root file system (SteamOS VR 0.3.0):
- `graphical.target` starts sddm, which logs `steamos` in automatically (`/etc/sddm.conf.d/steamos.conf`: `Session=gamescope-wayland.desktop`, `Relogin=true`, Wayland display server).
- The session runs `start-gamescope-session gamescope-session.target`, which starts the user target and waits on it.
- `gamescope-session.target` requires `gamescope-session.service` (`/usr/lib/steamos/gamescope-session`: `gamescope --backend openvr --vr-session-manager --steam ...`, with the overlay keys `valve.steam.gamepadui.fallback` and `valve.steam.desktopgame`), and wants `steamvr.service`, `steam.service`, `steamvr-logs`, `steamvr-proxmicmute`, `steamvr-v4l2cam`, `steam-notif-daemon` and `ibus-gamescope`. `gamescope-session.service` wants `pidbridge` and `steamos-manager`; `steamvr.service` wants `steamos-powerbuttond` and `steamos-scheduler`.
- `steamvr.service` runs `steamvr_first_init.sh` (openvrpaths and the OpenXR runtime link), the setpath and overlay merges, `steamvr-health-check --track-started`, `vrstartup`, then `vrcmd --background --waitforquit`; after a stop, `steamvr-health-check --track-stopped`.
- `steam.service` unpacks and starts the Steam client from `/usr/lib/steam/steam.tar.zst` (700 MB, in the image) through `select_steam.sh`, with its own `steam-health-check`.

## What is unsafe or does not fit on the Quest

- The health checks: after three short SteamVR sessions the Frame wipes Steam, after four it calls `steamos-bootconf set-mode reboot-other`; Steam's check resets its installation. The init's guards (commit `f296eb7`: `steamos-bootconf`, `splctl`, `fw_setenv`, `rauc`, `steamos-update`, the format and factory reset helpers become logging stubs; `rauc` and `atomupd` masked; udisks ignores `sd*`) make the slot switch a logged no-op. They are in the init but not yet in a boot image: the running v16 ramdisk does not have them. So the session must not start before a ramdisk with the guards boots.
- Frame hardware in the session: `steamvr-v4l2cam` (the Frame's camera forwarder), `steamvr-proxmicmute` (the Frame's proximity sensor), `drivers/cv` (the Frame's tracking driver, which stops at its SM8650 check).
- `steamos-manager` matches its device files by DMI or device tree; the Quest matches none, so its TDP, fan and GPU controls stay unconfigured.

## What a reboot loses today

All set up by hand on the RAM overlay: the current q3sgpu Mesa (the v16 ramdisk carries an older build without mesa patches 0003 to 0005), the Android base programs and driver_q3s with their units (`tools/deploy-tracking.sh`), SteamVR's user settings (our driver forced, the Frame's drivers off, motion smoothing off, 90 Hz), `drivers/cv` hidden, and the headset's route through the Mac (the init change of task 34 is not in a ramdisk yet).

## Design

1. Boot ramdisk v17 from the current `initramfs/` (guards, USB route) carries:
   - q3sgpu built from the current Mesa stage (`mesa/build-mesa.sh` with all five patches), the 58 paths the init installs;
   - the Android base programs, `supervisor.conf` and driver_q3s, as `tools/deploy-tracking.sh` installs them, and the two system units and the slice;
   - the SteamVR settings above as a file for `steamos`.
2. `prepare_root` installs them at the same paths as the deploy script (`/usr/lib/q3s`, `/etc/systemd`), enables `q3s-android.service`, registers driver_q3s in `steamos`'s `openvrpaths.vrpath` (`external_drivers`), writes `steamvr.vrsettings`, and removes `opt/steamvr/drivers/cv` from the overlay (a whiteout: the directory is hidden, nothing on the image changes).
3. The session is the Frame's own: `default.target` becomes `graphical.target` (sddm autologin into `gamescope-session.target`). Our `q3s-steamvr.service` retires; the Frame's `steamvr.service` runs SteamVR as on the Frame, health check included (guarded). Masked for `steamos` (`/etc/systemd/user`): `steamvr-v4l2cam` and `steamvr-proxmicmute` (Frame hardware). Linger stays on (harmless with a session).
4. Where Steam's files live (needs the user's choice):
   - S1: on the RAM overlay as now, with the overlay raised from 3 to 5 GiB (6.4 GB of 7.7 GB are free with everything running). Steam unpacks, updates and asks for the login again at every boot; downloads go to RAM.
   - S2: a writable home for `steamos` on the Mac, a second NBD export of a sparse image file next to the root image, mounted at `/home/steamos` by the init. Steam's installation, its login and SteamVR's settings survive reboots; nothing is written to the headset. A cut USB link stops writes until the next boot (the file system is checked at mount).
   - S3: on the headset's free space in `super` (task 23), before the session.
   Recommendation: S2 for now. It is quick, reversible (delete the file), keeps the headset untouched, and lets Steam settle once instead of at every boot. Task 23 later moves root and home onto the headset.
5. Boot image v19: kernel v18 (task 24) with ramdisk v17.

## Checks

| Id | Expectation | Test |
|---|---|---|
| F1 | The guards are active before any session unit runs | `steamos-bootconf` is the stub, `rauc` and `atomupd` masked, the udev rule present; journal shows `q3s-guard` for any call |
| F2 | The stack comes up by itself after boot | no SSH step: `q3s-android.service` active, sddm autologin, `gamescope-session.target` active, `steamvr.service` and `gamescope-session.service` running, SteamVR's log shows driver_q3s and tracking, 90 Hz on the panel |
| F3 | Steam runs in VR | `steam.service` running, the Big Picture overlay visible on the panel (the user checks), the QR login offered |
| F4 | Nothing else regresses | photon time and lens as before; Android still boots afterwards |

## Safety

Only `fastboot boot` from RAM. The guards must be in the ramdisk before the session is ever enabled (F1 first). Nothing is written to the headset's partitions. S2 writes only to a file on the Mac.

## Order of work

1. The user approves the design and chooses S1, S2 or S3.
2. Ramdisk v17 and the init changes; S1 or S2 support.
3. Boot image v19 from RAM: F1, F2.
4. F3 and F4 with the user.
