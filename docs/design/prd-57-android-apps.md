---
type: Design Document
title: Android apps
description: How Steam's Android container, Lepton, could run on the Quest 3S, and what the kernel and the guest graphics need.
status: draft
tags: [quest3s-steamos, design, android]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T04:11:55Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T04:11:55Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-15T04:15:33Z
---

# Android apps (task 57)

## Need

The Steam Frame runs Android apps from Steam in a container ("Lepton"). The port should do the same.

## What the Frame has (Frame root, 2026-12-15)

- **Containers:** podman, podman-remote, crun, `pidbridge` (user unit `pidbridge.service`, "Host PID bridge for Lepton containers") and a podman drop-in `lepton-podman-timeout.conf` that runs `podman system service --time=0`.
- **Android-side graphics:** `deckard-mesa-android-aarch64` installs Mesa for the guest in `/usr/share/guestos/android/vendor/lib64` (EGL and GLES from Mesa, `hw/vulkan.freedreno.so`), with `deckard-vulkan-layers-android-aarch64`; `/usr/share/guestos/fex-mesa` for the x86 emulator FEX (`FEXBash` is in the image).
- **Steam:** the client carries `androidarm64` (its libraries for inside the guest, 53 MB in this home) and `steamclient.so` names `lepton-stable`, so the container runtime comes as a Steam tool, as Proton does, when an Android app is installed. Nothing of the Android guest is in the OS image.

## The Quest 3S

- **Kernel (s41):** binder and binderfs, ashmem, user, PID, network, IPC and UTS namespaces, overlayfs, FUSE, seccomp, BPF cgroups (cgroup v2 device control), memcg, veth, bridge, TUN, NAT, POSIX message queues, checkpoint and restore and PSI are on. Off: `CGROUP_PIDS` (podman's pids limit) and the xt `addrtype` match (container networking, if podman uses iptables).
- **GPU in the guest:** the Frame's guest Mesa drives the GPU through the msm DRM driver; the 3S has KGSL, so the guest needs a Mesa build with Turnip on KGSL for Android (our patches 0001-0007 apply to the same Mesa tree), built against the guest's bionic, installed where the Frame installs its own.
- **Binder for the guest:** our Android base already mounts a private binderfs for Meta's services; the guest gets its own binderfs instance, so the two do not meet.

## Plan

1. Containers without the pids controller: `CGROUP_PIDS` adds a cgroup subsystem and so moves fields of `struct css_set` and `struct cgroup` that Meta's prebuilt modules read (prd-24), so it stays off; podman gets `pids_limit = 0` in containers.conf. The addrtype match only if podman's network needs it.
2. Android guest Mesa for KGSL (Turnip, EGL through Zink or Freedreno's GL as on the Frame), packaged into `/usr/share/guestos/android/vendor`.
3. With the user signed in to Steam: install a small Android app from Steam, let Steam fetch `lepton-stable`, and follow the container start (podman logs, pidbridge) to the first frame.

## Verification

An Android app from Steam starts, draws and takes input in SteamVR's dashboard as on the Frame (needs the user's Steam login).
