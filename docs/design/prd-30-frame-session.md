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

The user approved the design with two decisions: Steam's files live on the Mac (S2), and Frame-only parts are removed, not masked; where the Quest has the hardware, Meta's part takes the place (as with `drivers/cv` and Meta's tracking stack). Removal happens on the RAM overlay (a whiteout or a rewritten file); the root image itself never changes.

1. What is removed, kept or guarded:
   - Removed (Frame hardware and its partition layout): the system units `deckard-*` (audio setup, boot images, charger, fan, FPGA, FPGA resume, LEDs, power monitor, Type-C logger), `steamvr-program-ble` (the Frame's controller radio), `steamvr-set-kernel-thread-priorities` (the Frame's kernel thread names; the init's `q3s-display-priorities.service` already gives the Quest's SDE threads real-time priority), `setubootenv`; the Frame's partition lines in `/etc/fstab` (`syspersist`, `efi`, `esp`, `home`) and its offload mounts (`home`, `efi`, `esp`, `etc`, `var-*` mount units); its USB gadget stack and `adbd` (the Quest's USB link is the init's); SteamVR's Frame drivers `cv`, `frame_hmd`, `frame_controller` and `deckard`.
   - Kept, because they are generic SteamOS or SteamVR parts: `steamvr-proxmicmute` (it reads presence through `IVRSystem` and sets the capture volume through ALSA, so it works with driver_q3s's `/proximity`), `steamvr-v4l2cam` and `steamvr-v4l2loopback` (they forward cameras from SteamVR's passthrough interface; they wait for passthrough and the `v4l2loopback` module, which Meta's kernel lacks), `gpu-trace`, `steamvr-web-debug-portforward`, `steamos-manager` (no device file matches the Quest, so its hardware controls stay unconfigured).
   - Guarded (masked or stubbed for safety, not because they are Frame hardware): `systemd-repart` (it would apply the Frame's partition layout), `rauc`, `atomupd`, `steamos-post-update`, `steamos-log-submitter` (it sends logs to Valve), and the stubs of commit `f296eb7`.
2. With the Frame's drivers gone, driver_q3s is the only headset driver, so no `forcedDriver` or per-driver settings are needed. The headset's SteamVR settings (`motionSmoothing` off, `preferredRefreshRate` 90, `enableLinuxVulkanAsync`, `useFacetRenderer`) live in driver_q3s's `q3s_additional.vrsettings`, as the Frame keeps its headset's settings in `frame_hmd_additional.vrsettings`. No user settings file is written.
3. Boot ramdisk v17 from the current `initramfs/` (guards, USB route) carries q3sgpu built from the current Mesa stage (all five patches; the 58 paths the init installs), the Android base programs, `supervisor.conf`, driver_q3s and the system units. `prepare_root` installs them at the paths `tools/deploy-tracking.sh` uses (`/usr/lib/q3s`, `/etc/systemd/system`) and enables `q3s-android.service`; the image's `/usr/share/deckard/openvrpaths.vrpath` (which the Frame's `steamvr_first_init.sh` copies into a new home) names driver_q3s under `external_drivers`, and an existing home's copy is updated the same way.
4. The session is the Frame's own: `default.target` becomes `graphical.target` (sddm autologin into `gamescope-session.target`). `q3s-steamvr.service` retires; the Frame's `steamvr.service` runs SteamVR, health check included (guarded). `tools/deploy-tracking.sh` no longer installs a SteamVR unit and restarts the Frame's.
5. Home on the Mac (S2): `tools/make-home-image.sh` makes a sparse ext4 image (label `q3s-home`) next to the other files on the Mac; `tools/serve-home.sh` serves it read-write with qemu-nbd on 10.42.0.2:10810 (export `home`), bound to the USB link only. With `q3s.home=nbd:10.42.0.2:10810:home` on the command line, the init attaches it on `/dev/nbd1` and mounts it at `/home` (ext4, `noatime`, `errors=remount-ro`); on first use it copies the image's `/home` skeleton into it with owners kept. Without the option, or if the attach fails, `/home` stays on the RAM overlay. The headset must be shut down cleanly or rebooted after `sync`, as now.
6. Boot image v19: kernel v18 (task 24) with ramdisk v17 and `q3s.home=...` on the command line.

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

1. Approved, S2 chosen, removal instead of masks (2026-12-13).
2. Ramdisk v17, the init changes, the Mac tools for the home.
3. Boot image v19 from RAM: F1, F2.
4. F3 and F4 with the user.
