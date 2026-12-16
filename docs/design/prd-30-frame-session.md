---
type: Design Document
title: Frame session
description: How the Quest 3S boots into the Steam Frame's own session, with everything the session needs carried in the boot image.
status: stable
tags: [quest3s-steamos, design, session]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T19:41:45Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T19:41:45Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Frame session (task 30)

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

The user approved the design with two decisions: Steam's files live on the Mac (S2), and Frame-only parts are removed from the system, not masked; where the Quest has the hardware, Meta's part or ours takes the place. Removal happens in our own root image, built from the Frame's (the user rejected a first version that only hid the parts in the RAM layer at each boot).

1. Our root image: `tools/build-rootfs.sh` copies the Frame's SteamOS root image (the source, never changed) to a working image on the build volume, mounts the copy read-write in a privileged container on the build VM, runs `rootfs/customize.sh`, and sets the btrfs read-only property again, as SteamOS ships it. `/etc/q3s-release` records the repository version. The same image is what task 23 later puts on the headset.
2. What `customize.sh` removes, keeps or guards:
   - Removed with the image's own pacman (its database at `/usr/lib/holo/pacmandb` stays true): the Frame hardware packages `deckard-audio-config`, `deckard-boot-images`, `deckard-charger`, `deckard-eeprom`, `deckard-fan-control`, `deckard-fpga`, `deckard-hw-support`, `deckard-led-control`, `deckard-power-monitor`, `deckard-typec-logger`; its boot and slot tools `deckard-uboot`, `deckard-uboot-splctl`, `uboot-tools`, `steamos-efi`; its kernel `linux-618-deckard` with `linux-618-v4l2loopback-deckard`; its firmware `linux-firmware-deckard`; its factory reset `steamos-reset`; its partition updater `rauc`, `atomupd-daemon`, `steamos-atomupd-client`; its USB gadget stack `usb-gadget-tools`. Nothing that stays depends on them, except `steamos-systemreport` and `discover`, which only call `rauc` and `atomupd`. 226 MiB.
   - Removed from packages that stay: SteamVR's Frame drivers (`cv`, `frame_hmd`, `frame_controller`, `deckard`); the Frame's partition layout (its `fstab` lines and the mount units for `/home`, `/etc`, `/efi`, `/esp` and the `/var` binds); its `adbd` and gadget units; the U-Boot ramdisk `/boot/initrd.uImage` (owned by no package) and the EFI mount points.
   - Kept, because they are generic SteamOS or SteamVR parts: `steamvr-proxmicmute` (it reads presence through `IVRSystem` and sets the capture volume through ALSA, so it works with driver_q3s's `/proximity`), `steamvr-v4l2cam` and `steamvr-v4l2loopback` (they forward cameras from SteamVR's passthrough interface; they wait for passthrough and a `v4l2loopback` module for Meta's kernel), `gpu-trace`, `steamvr-web-debug-portforward`, `steamos-manager` (no device file matches the Quest, so its hardware controls stay unconfigured).
   - Guarded, not Frame hardware: stubs for the remaining generic tools that could change boot or partition state (`steamos-update`, `steamos-factory-reset-config`, and the polkit helpers for update, factory reset, reboot to the other slot, formatting and BIOS update); masked `systemd-repart` (the Frame's partition layout), `steamos-post-update`, `steamos-log-submitter` (it sends logs to Valve); udisks ignores the UFS partitions.
   - Added: q3sgpu (our Mesa with the five patches, over the Frame's at the same paths), the Android base programs and driver_q3s at `/usr/lib/q3s` with `q3s-android.service` enabled, driver_q3s in the image's `openvrpaths.vrpath` (which the Frame's `steamvr_first_init.sh` copies into a new home), linger for `steamos`, the device rules (KGSL, dma-buf heaps, backlight), `q3s-display-priorities.service` in place of the Frame's kernel thread script, the USB link (networkd address and route through the Mac, NetworkManager leaves usb0 alone, sshd on 10.42.0.1, a debug shell on the USB serial port), and `graphical.target` as the default.
3. With the Frame's drivers gone, driver_q3s is the only headset driver, so no `forcedDriver` or per-driver settings are needed. The headset's SteamVR settings (`motionSmoothing` off, `preferredRefreshRate` 90, `enableLinuxVulkanAsync`, `useFacetRenderer`) live in driver_q3s's `q3s_additional.vrsettings`, as the Frame keeps its headset's settings in `frame_hmd_additional.vrsettings`.
4. The session is the Frame's own: sddm logs `steamos` in to `gamescope-session.target`; the Frame's `steamvr.service` runs SteamVR, health check included (guarded). `q3s-steamvr.service` is retired; `tools/deploy-tracking.sh` updates the stack on a running headset and restarts the Frame's `steamvr.service`.
5. The init does only boot-time work: the USB link, the root over NBD under a RAM overlay, the headset's `vendor` and `persist` partitions, the SSH key from the ramdisk, and the home. Boot ramdisk v17 carries busybox, the init, the NBD client and the key (3.2 MB).
6. Home on the Mac (S2): `tools/make-home-image.sh` made a sparse 64 GiB ext4 image (label `q3s-home`) on the Mac's build volume; `tools/serve-home.sh` serves it read-write with qemu-nbd on 10.42.0.2:10810 (export `home`), bound to the USB link only. With `q3s.home=nbd:10.42.0.2:10810:home` on the command line, the init attaches it on `/dev/nbd1` and mounts it at `/home` (ext4, `noatime`, `errors=remount-ro`); on first use it copies the image's `/home` skeleton with owners kept. Without the option, or if the server does not answer, `/home` stays in RAM. The NBD client marks its server process with `@` so that systemd's shutdown spares it. The headset must be shut down cleanly or rebooted after `sync`.
7. Boot image v19: kernel v18 (task 24) with ramdisk v17 and `q3s.home=...` on the command line; the Mac serves our image instead of the Frame's.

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
2. Our root image (`tools/build-rootfs.sh`), ramdisk v17, the Mac tools for the home.
3. Boot image v19 from RAM: F1, F2.
4. F3 and F4 with the user.

## Result (2026-12-13)

Our root image (`tools/build-rootfs.sh`, commit 288d089) boots with kernel A3 and ramdisk v19 (boot image v22, `images/boot_steamos-12a-task24-vt-kernel_initramfs-v19_nbd-root-home.img`):
- F1 passed: the Frame's slot and boot tools are gone from the image, the remaining tools are guards, `systemd-repart` and the log submitter are masked.
- F2 passed with no manual step: SSH 44 s after `fastboot boot`; the home from the Mac mounted (Steam's 2.5 GB installation and the journal persist); sddm logs `steamos` in on tty1; gamescope, SteamVR, Steam and `steamos-manager` run; head tracking is live; 84 to 90 frames a second. Only `steamvr-v4l2loopback` fails (no `v4l2loopback` module yet), and `proxmicmute` and `v4l2cam` wait for audio and passthrough.
- F3 passed after a session restart: the user sees Steam's first-run controller pairing panel in front of the SteamVR home, and the pointer follows the head.
- F4 passed: Android boots afterwards.

Found on the way:
- The kernel needed virtual terminals (sddm's VT 1 session, pam_systemd); kernel A3 adds the Frame's VT options (commit 3ba42d8, CRC gate 0 mismatches).
- gamescope's session exports `ENABLE_GAMESCOPE_WSI=1` to the user manager, and its layer fails SteamVR's direct-mode presents ("Gamescope WSI Layer Error: QueuePresentKHR: Attempting to present to a non-hooked swapchain"). The image sets the layer's own `DISABLE_GAMESCOPE_WSI=1` for `steamvr.service`.
- A headset reset never closes NBD connections; the home server (one client) then refused the next boot, and the client's handshake had no timeout. Both servers now restart with the headset's link, and the client gives up after 10 s.
- The power button powers the headset off (SteamOS's sleep on a short press; sleep does not work on the Quest yet).
- `mangoapp` (the session's performance overlay) crashes and is restarted by gamescope's reaper.

Fresh-boot dark panel (fixed, `mesa/patches/0006`): after a fresh boot the first session showed a dark panel and a restarted session worked, with any choice of planes. Meta's display driver keeps the bootloader's setup through the first commit on the screen (continuous splash): it does not program the timing engine, send the panel's on commands or set up the compression (`is_skip_op_required` in `dsi_display.c`, the splash branch of `sde_encoder_phys_vid.c`). Read on the headset before the session starts, the bootloader runs the same 90 Hz frame (432 x 4915 lines) but its fetch start is line 3673 where the driver programs line 4804, and its active window start is 0 where the driver programs 0xd80. When the last program closes the display, the driver turns the screen off and clears its mode, so a restarted session gets the driver's full power-on. A commit that turns the screen off while it is in the splash state changes nothing, because the driver reports the splash screen as off. Patch 0006 makes Mesa end the splash state with a commit in the current mode and all planes off, then turn the screen off, so that the bring-up switches it on from off. It runs only when the screen is on at bring-up. Verified on a fresh boot: the timing engine holds the driver's values after the takeover, and the user saw Steam's panels and the controller setup with no manual step.

## Result, Steam's first-run setup (2026-12-14)

Steam's setup looped back to its start after its network and update steps. The causes, each fixed in the root image:
- NetworkManager left usb0 unmanaged (its rule for USB gadget interfaces, and ours), so Steam saw no network. usb0 is now observed only: managed, no profile, "connected (externally)" (commit 8e38835).
- The guarded `steamos-update` exited 1, which Steam's update step treats as a failure. It now answers as the Frame's script does when there is no update: "No update available", exit 7 (commit 3698b3e).
- Every boot started at the image's date, so TLS failed until NTP. The init now sets the time from the PMIC clock and an offset kept in the home (commit 1566627).
- The real loop: the Frame's image is a factory image (`/etc/steamos-oobe-image`), and on a factory image Steam never counts its setup as finished and its update step restarts the system. The image ships without the marker. `steamos-select-branch` (it wrapped the removed update client, 127) answers from client.conf, and `jupiter-initial-firmware-update check` reports the one-time firmware step as done (commit 3698b3e).

Result: `CompletedOOBEStage1` in Steam's registry; the headset boots straight to Steam's home, which asks to sign in (user). The "Restarting PC" Steam shows after a client update lands in Android, because the headset boots SteamOS from RAM.

Found later: removing `deckard-hw-support` as a whole lost generic SteamOS parts that Steam uses (polkit actions and helpers, storage scripts, device permissions, the tracefs access whose absence made `mangoapp` abort about 8 times a second, sysctls for Proton). The package now stays and only its Frame-only parts are removed (task 39).
