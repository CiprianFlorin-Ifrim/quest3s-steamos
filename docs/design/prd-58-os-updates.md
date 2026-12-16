---
type: Design Document
title: OS updates for the port
description: How a new build of the port would reach the headset safely, as SteamOS updates reach the Frame, without touching Meta's firmware.
status: draft
tags: [quest3s-steamos, design, updates]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T04:14:10Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T04:14:10Z
---

# OS updates for the port (task 58)

## Need

A new build of the port must reach the headset safely, the way SteamOS updates reach the Frame, without touching the headset's own firmware.

## What the Frame does

- `steamos-atomupd-client` and `atomupd-daemon` ask Valve's update server for a newer image; RAUC (`/etc/rauc/system.conf`, compatible `steamos-aarch64`, a custom bootloader backend) installs it into the inactive root slot (`/dev/disk/by-partsets/A|B/rootfs`, raw) with `desync`, seeded from the running root's index (`/var/lib/steamos-atomupd/rootfs.caibx`), so only the changed chunks download; the bootloader backend then switches the slot, and `steamos-bootconf` keeps the boot attempts.
- Our image removes all of this (`rauc`, `atomupd-daemon`, `steamos-atomupd-client`) and stubs the boot configuration tools, because on the 3S they would write the headset's storage (task 30.3).

## The port today

- The root image is built on the Mac (`tools/build-rootfs.sh`) and served over the USB link (NBD, read only, a RAM overlay); the boot image is booted from RAM (`fastboot boot`). An update is a new image file on the Mac and a reboot through Android; nothing on the headset changes.
- The home is the only state that persists, plus /var and /etc inside it (SteamOS's overlay), so the image can be replaced freely; stale /etc copies of our units are cleared at boot (commit ebd095d).

## Once the root is on the headset (tasks 23 and 55, the user's decisions)

The same A/B idea as the Frame, with the port's own slots and source:

1. **Slots:** the empty slot b group in `super` (about 4.7 GiB) can hold two root images only if each stays below about 2.3 GiB (today 4.2 GB), so one slot plus the Mac copy as the fallback is the realistic first step; two slots need either a smaller image or the space task 20 would free.
2. **Source:** images from the Mac (USB or Wi-Fi), signed with the user's key, checked before they are written; Valve's update server is never used (its images are the Frame's).
3. **Writer:** a small service that writes only the inactive slot's dm device (never a partition table, never the boot chain), verifies the written image against the signed hash, and only then changes which slot the next boot uses.
4. **Fallback:** a boot that does not reach SteamOS falls back to the previous slot, as `steamos-bootconf` counts boot attempts on the Frame.

## Decision

Nothing to build until the root moves onto the headset (tasks 23 and 55). Until then an update is a new image on the Mac, which already works.
