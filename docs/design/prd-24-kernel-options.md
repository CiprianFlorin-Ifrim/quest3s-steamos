---
type: Design Document
title: Kernel options for Steam
description: Which kernel options Steam and its sandbox need, and how to turn them on without breaking Meta's prebuilt vendor modules.
status: stable
tags: [quest3s-steamos, design, kernel]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T19:07:05Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T19:07:05Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Kernel options for Steam (task 24)

Task 24 (with 18.6): turn on the kernel options that the Steam client and its sandbox need, as the Steam Frame's own kernel has them, without breaking Meta's prebuilt vendor modules.

## Goal

The Steam client runs its programs in Valve's container runtime (pressure-vessel, on bubblewrap) and its web UI (steamwebhelper, Chromium) in Chromium's namespace sandbox. Both need namespaces that our kernel does not have. The Frame's kernel has every option below; ours must have the ones the Steam client and the Frame's session use, and the vendor modules (382, from the vendor ramdisk, vendor_dlkm and odm_dlkm) must keep loading, which with MODVERSIONS means that no symbol CRC they check may change.

## What the Frame has and we lack

The Frame's kernel (6.18.0-gfbdbca41fd45, configuration read from its image's IKCONFIG) against the running v17 kernel (5.10.205):

| Option | Frame | Ours | Used by |
|---|---|---|---|
| USER_NS | y | n | bubblewrap and pressure-vessel: the Frame's `/usr/bin/bwrap` is not setuid, so the sandbox needs unprivileged user namespaces; Chromium's namespace sandbox; the Android base in its own user namespace (18.6) |
| PID_NS | y | n | Chromium's namespace sandbox (a new PID namespace inside the user namespace); bubblewrap `--unshare-pid` |
| POSIX_MQUEUE | y | n | POSIX message queues (`mq_open`): Wine and some games; systemd's `dev-mqueue.mount` |
| FANOTIFY (and FANOTIFY_ACCESS_PERMISSIONS) | y | n | file system event monitoring (`fanotify_init`) |
| CHECKPOINT_RESTORE | y | n | in 5.10 this also builds `kcmp()` (Mesa uses it to tell whether two file descriptors are the same file), `/proc/<pid>/map_files` and `clone3` with `set_tid` |
| CGROUP_PIDS | y | n | the pids controller: systemd's `TasksMax=` |
| CGROUP_DEVICE | y | n | the cgroup v1 devices controller |
| CGROUP_PERF, CGROUP_HUGETLB | y | n | perf and huge page cgroups |

Already equal: SYSVIPC (task 24.1, patch 0002), IPC_NS, UTS_NS, NET_NS, CGROUP_BPF, SECCOMP_FILTER, MEMCG, CPUSETS, CGROUP_FREEZER. SteamOS mounts only cgroup2 here.

## What each option changes for the vendor modules

From the 5.10 headers (Meta's v71 tree with patches 0001 and 0002):
- USER_NS: inline functions only for the modules' view. CRC gate already done: 0 mismatches over 382 modules (18.6).
- PID_NS: inline functions in `pid_namespace.h` only.
- CHECKPOINT_RESTORE: `struct ipc_ids` gets `next_id` (inside `struct ipc_namespace`); seccomp code.
- POSIX_MQUEUE: `struct user_struct` gets `mq_bytes`. `user_struct` is reached from `struct cred`, which nearly every module's symbols reach, so the CRCs ripple (this and FANOTIFY are where most of the 1640 mismatches of the first try came from, together with the cgroup controllers).
- FANOTIFY: `struct user_struct` gets `fanotify_listeners`, and the private union at the end of `struct fsnotify_group` gets `fanotify_data`. No vendor module imports an fsnotify symbol, but genksyms reaches `fsnotify_group` through `inode` and `super_block`.
- CGROUP_PIDS, CGROUP_DEVICE, CGROUP_PERF, CGROUP_HUGETLB: each adds a cgroup subsystem, which grows `CGROUP_SUBSYS_COUNT` and with it the `subsys[]` arrays at the start of `struct css_set` and inside `struct cgroup`. That moves real fields that modules read through inline helpers: a layout break, not only a CRC change, and no padding can absorb it.

## Options

| Option | What | For | Against |
|---|---|---|---|
| A | Turn on USER_NS, PID_NS, CHECKPOINT_RESTORE, POSIX_MQUEUE and FANOTIFY; keep the CRCs with KABI padding where a structure changes (patch 0003: `user_struct`'s two reserved slots hold `fanotify_listeners` and `mq_bytes`, as patch 0002 did for SysV IPC; if needed, `fanotify_data` hidden from genksyms only), each checked by the CRC gate; leave the four cgroup controllers off | Everything the Steam client and its sandbox use; the prebuilt modules stay Meta's own; the method already worked for SYSVIPC | Not one-to-one with the Frame for the four cgroup controllers |
| B | Build all vendor modules from Meta's source, then turn on everything the Frame has | One-to-one with the Frame's options | Weeks: 382 modules, some (camera, display, audio DSP glue) may not build or behave as Meta's binaries; every module becomes ours to keep working; the tracking stack depends on exact module behaviour |
| C | Only USER_NS and PID_NS | Smallest change | Leaves Wine's message queues, kcmp and fanotify out though they cost little |

Recommendation: A. The four cgroup controllers are not needed by the Steam client or the session: on cgroup2, systemd's device rules use BPF (CGROUP_BPF, already on; `device_cgroup.h` builds the device check with either option), and without the pids controller systemd only cannot cap the number of tasks per unit. If a later need appears, option B remains possible.

## Checks

| Id | Expectation | Test |
|---|---|---|
| K1 | No vendor module CRC changes | `kernel/check_module_crcs.py` over the 382 modules for each build: 0 mismatches, 0 unresolved; `asm-offsets` unchanged |
| K2 | The kernel boots SteamOS as v17 does | boot from RAM (`fastboot boot`, nothing flashed): same module loads, no oops, display, tracking stack, SteamVR, the USB link |
| K3 | The namespaces work | `/proc/self/ns/{user,pid}`; `unshare -Urpf --mount-proc true` as user steamos; `bwrap --unshare-all --uid 0 true` as steamos; `mq_open`; `fanotify_init`; `kcmp` |
| K4 | Return to Android works | `echo b > /proc/sysrq-trigger`, `adb shell getprop sys.boot_completed` = 1 |

## Safety

Only `fastboot boot` from RAM; nothing is flashed. The patches change only where fields live inside structures that keep their size; compile-time checks pin the sizes. The kernel image stays our own build of Meta's v71 source.

## Order of work

1. Build A1 (USER_NS, PID_NS, CHECKPOINT_RESTORE) and run K1.
2. Patch 0003, build A2 (plus POSIX_MQUEUE, FANOTIFY), run K1.
3. The user approves; boot image v18 from RAM; K2, K3, K4.
4. Record; then the Steam client and the Frame's session (task 30).

## Results so far (2026-12-13)

- A1 (`out/s24-a`: the v17 options plus USER_NS, PID_NS, CHECKPOINT_RESTORE): K1 passed, 0 CRC mismatches and 0 unresolved symbols over 382 modules (21319 references, 14055 kernel exports).
- A2 (`out/s24-b`: A1 plus POSIX_MQUEUE, FANOTIFY, FANOTIFY_ACCESS_PERMISSIONS, with `kernel/patches/0003`): K1 passed, 0 mismatches, 0 unresolved; `asm-offsets.h` identical to v17's. The `fsnotify_group` union change did not reach any vendor module's CRCs, so `fanotify_data` needs no genksyms guard; `user_struct` was the only obstacle. The fragments `kernel/steamos-1.config` plus `kernel/steamos-2a.config` equal A2's.
- Boot image v18 (`images/boot_steamos-12a-task24-kernel_initramfs-v16_nbd-root.img`): v17 with only the kernel replaced (A2's Image, SHA-256 f01afd2c...), ramdisk v16 and command line unchanged, checked by a second unpack. Not booted yet (K2 to K4 wait for the user).

## Result (2026-12-13)

The user approved option A. Boot image v18 from RAM (commit 50513d6):
- K2 passed: SteamOS "running" with no failed units; modules 78, 182 (the 2 known lzo failures) and 20, as on v17; display bound; the Android base, head tracking (803 states a second), SteamVR at 89 to 90 frames a second, the USB link and its internet. The user checked the panel: the scene shows and stays fixed in the room.
- K3 passed: as user steamos, `unshare -Urpf --mount-proc` (uid 0, pid 1, only its own processes visible) and `bwrap --unshare-all --uid 0` run; `mq_open` works and systemd mounts `/dev/mqueue`; `kcmp(KCMP_FILE)` works; `fanotify_init` works as root and is refused to a user, as upstream 5.10 does (unprivileged fanotify came in 5.13).
- K4 passed: `echo b > /proc/sysrq-trigger`, Android booted (`sys.boot_completed` 1, slot a).

Found on the way, not caused by the kernel: after a reboot the RAM overlay loses what was set up by hand. SteamVR needs the current q3sgpu Mesa (the v16 ramdisk carries a copy from before mesa patches 0003 to 0005; the compositor then fails with "WaitForPendingPresent"), its user settings with `drivers/cv` hidden (else the compositor stops at the Frame's SM8650 check), and linger for steamos (else SteamVR stops when the last session ends; now done by `tools/deploy-tracking.sh`). The Mesa and the settings go into the boot image with task 30.

## Later sets (2026-12-14)

- `kernel/steamos-3.config` (kernel s38, commit 8b8528f): the drivers the Frame's kernel has and Meta's lacks: CRYPTO_DES (iwd refuses to start without it), HID_STEAM, XPAD force feedback and LEDs, HID_PID, JOYDEV, HIDDEV, USB Ethernet (USBNET with CDC ECM and NCM, ASIX, LAN78xx, Realtek ECM), exFAT, ISO 9660, UDF, FAT UTF-8, WireGuard. The Frame's netfilter and nftables options stay off: CONFIG_NF_TABLES adds its state to struct net.
- `kernel/steamos-4.config` (kernel s39, commit b60d89f): what firewalld's iptables backend needs: IPv6 NAT and masquerade (struct netns_ipv6 already holds the table's pointer), the IPv4 reverse path filter and ipset.
- Both: the CRC gate shows 0 mismatches and 0 unresolved symbols over the 382 vendor modules; the kernel builds in docker with the build volume mounted at its own path, because the kernel tree is a git worktree.
