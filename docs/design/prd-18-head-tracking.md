---
type: Design Document
title: Head tracking
description: How Meta's tracking stack runs in an Android base on SteamOS and gives SteamVR its head poses through driver_q3s.
status: draft
tags: [quest3s-steamos, design, tracking]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-13T12:58:05Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-13T12:58:05Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Head tracking (task 18)

Status: approach approved by the user on 2026-12-13 (option A, as a system component with a binder client). The details below follow the research of the same day; the risks in "Open points" are checked first.

## Goal

Full 6DoF head tracking in SteamVR, from the headset's cameras and IMU, with the quality of the real headset. IMU rotation alone (3DoF) is not the goal. Controllers (task 17) and hands (task 33) use the same tracking system later.

## What the Steam Frame does

The Frame tracks with Valve's own stack in `opt/steamvr/drivers/cv`: `XRService` (50 MB) and `libArcturusPerception.so` (SLAM), with `libmediapipe_linux_arm64.so` and `libonnxruntime_linux_arm64.so` for its neural models. It depends on Frame hardware at every level:

- It runs only on SM8650 or SM8250: it reads `/proc/device-tree/model` and stops on anything else.
- It reads the cameras through Valve's own V4L2 camera driver, with a private ioctl (`VIDIOC_PRIV_G_EEPROM_DATA`) for the per-camera calibration.
- It reads the IMU over SPI (`/dev/spi-geni-ctrl-2694000.spi`, `/dev/spidev0.1`) and Valve's FPGA (`/sys/devices/platform/fpga/valve`).
- It runs parts of the SLAM on the DSPs with Valve's own signed DSP images (`cdsp_sm8650.mbn`, `adsp_sm8650.mbn`, `evass.mbn`, `CAMERA_ICP.mbn`). The Quest's DSPs boot Meta's signed images, and a different image cannot be loaded.

So the Frame's tracking cannot run on the Quest 3S. On the Quest it would need a different SoC, other camera and IMU drivers, and other DSP firmware.

## What the Quest 3S firmware has

Meta's own tracking stack is in the v71 partitions, and the Linux kernel we already run is Meta's kernel with Meta's drivers:

| Part | Where | Status on our SteamOS boot |
|---|---|---|
| SyncBoss (the microcontroller behind the IMU and the controllers) | kernel modules `syncboss_spi`, `syncboss_miscfifo`, `syncboss_direct_channel`, `syncboss_powerstate`, `syncboss_nsync` | loaded: `/dev/syncboss0`, `syncboss_stream0`, `syncboss_control0`, `syncboss_directchannel0`, `syncboss_powerstate0` |
| Cameras | Qualcomm camera driver (`camera` module, `camcc_anorak`) | loaded: `/dev/media0..2`, `/dev/video0..1`, 20 `v4l-subdev` nodes |
| Computer vision engine | `msm_eva`, `synx_driver_v2` | loaded: `/dev/cvp` |
| DSPs | remoteproc, FastRPC | the ADSP and the CDSP are up with Meta's images (`adsprpc-smd`) |
| Binder | kernel | `binder` file system available |
| Power vote device | `powerstate_mgr` | `/dev/powerstate_mgr0` |
| Sensors service | `odm/bin/hw/vendor.oculus.hardware.sensors@1.0-service` (1.4 MB) | on the Android partitions |
| Tracking service | `system_ext/bin/trackingservice` (1.8 MB), with `libheadtracker.oculus.so`, `libtrackingengines.so`, `libmrengine.so` | on the Android partitions |
| Helpers it asks for | `mrsystemservice`, `cameramuxmodeservice` (system_ext), `cdsprpcd`, the service managers | on the Android partitions |
| Pose format | `libposeprediction.so`: `HeadTrackingStateV5`, `ControllerTrackingStateV6`; the tracking service publishes the head state in shared memory named `TSHeadTracker` | fixed layouts checked in R4 |
| Calibration | `/persist/calibration/camera_calibration.json`, `imu_calibration.json`, `online/<id>` | mounted read only |

## Options

| Option | For | Against |
|---|---|---|
| A. Meta's tracking stack from the headset's own partitions, run on Linux | The real headset's tracking (the same quality); the firmware first, as the project's rules ask; every kernel part is already loaded | Meta's Android programs need a small Android environment (linker, binder, service managers, properties, logging); Meta's code does the tracking, so its behaviour is a black box |
| B. Valve's `XRService` | The Frame's own stack | Cannot run: SoC check, Valve's camera driver and SPI IMU, Valve's signed DSP images |
| C. An open SLAM (Basalt in Monado) on the raw cameras and IMU | Open code | Needs our own camera capture for the 3S cameras and our own IMU reader on SyncBoss; open SLAM is below Meta's tracking quality; SteamVR would need a bridge from Monado |

Chosen: option A. Meta's programs are ordinary arm64 Linux programs built against bionic, so they run directly on our kernel at full speed; what they need around them is bionic and Meta's libraries (from the read-only partitions), binder (already in our kernel), the binder name services, and Android properties and logging. Running them in glibc processes (as libhybris does) would still need binder between them and would mix two C libraries in one process; recompiling needs Meta's source.

## The client interface

`trackingservice` has a proper client path, which Meta's own runtime uses:

- It serves `oculus.internal.tracking.IMemoryBrokerService/default` itself. `IMemoryBrokerService::getSharedMemoryFileDescriptor(ITrackingServiceClient, SharedMemoryType, ...)` returns a file descriptor for a shared-memory region; `registerSharedMemory` and `unregisterClient` manage clients, and `IMemoryBrokerClient::onMemoryReallocation` tells a client when a region moves.
- The region types (`SharedMemoryType`) are `HEAD_TRACKER`, `CONTROLLER`, `HAND_TRACKER`, `BODY_TRACKER`, `EYE_TRACKER`, `FACE_TRACKER` and more. The head region holds `HeadTrackingStateV5` entries (`libposeprediction.so`: `checkHeadTrackingStateValidV5`, `extrapolateHeadTrackingStateToTimeV5`); the controller region holds `ControllerTrackingStateV6`.
- Meta ships the client side as `system_ext/lib64/libmemorybrokerclient.so` (`memorybroker::ClientConnection(name)`, `ClientConnection::getSharedMemory(SharedMemoryType, size)`) and `memorybrokerservice-aidl-V2-ndk_platform.so`.
- The call on the wire (NDK AIDL, V2): code 1, the client binder (descriptor `oculus.internal.tracking.ITrackingServiceClient`, no methods) and the region type as a byte (`HEAD_TRACKER` 7, `HAND_TRACKER` 6, `CONTROLLER` 3); the reply is the status, a non-null marker and a `MemoryAllocation` {size, file descriptor, total size, data size, data offset}. For the head region on v71: an ashmem region of 5568 bytes, 5552 bytes of data at offset 16.

### The head region

Read from Meta's reader, `system_ext/lib64/libheadtracker.oculus.so` (`getSharedMemory(HEAD_TRACKER, 5552)`), and checked with live data. Offsets are from the data start:

| Offset | Content |
|---|---|
| 0x0000 | u32 sequence, u32 sequence copy: the seqlock of the newest state |
| 0x0008 | `HeadTrackingStateV5[2]`, 0xa0 bytes each: the newest state, double buffered; bit 0 of the sequence copy picks the copy to read, and the read is good when the sequence still matches afterwards (else read the other copy and check again) |
| 0x0148 | the history that Meta's reader interpolates in (not used yet) |
| 0x15a0 | u32 sequence, u32 sequence copy, i32[2]: the tracking status, read the same way |

`HeadTrackingStateV5`: valid byte at 0x00, orientation quaternion (x, y, z, w) at 0x10, position in metres at 0x20, time in nanoseconds of the tracking clock at 0x60 (R4). The sequence counts writes: 803 per second, the IMU rate.

## Client checks in trackingservice

Read from the 3S `trackingservice` (disassembly and strings):

- To identify a client, it asks the `permission` service (`IPermissionController`, which the Java system server provides on Android) for the packages of the caller's UID. With no package (a native client) it reads `/proc/<pid>/cmdline` and uses that as the client's name. Without the `permission` service, or with no name at all, it stops with a fatal assert ("Cannot get permission service", "Unknown native client with uid: %d, pid: %d").
- It uses `checkCallingPermission` for named permissions. The named list covers maps, anchors, colocation, eye, face and avatar data (`com.oculus.permission.ACCESS_TRACKING_ENV`, `USE_ANCHOR_API`, `EYE_TRACKING`, `FACE_TRACKING`, `CODEC_AVATAR` and others) and `android.permission.DUMP` and `RECORD_AUDIO`. Head and controller poses are not in it.
- It uses AppOps (`AppOpsManager::startOpNoThrow`, `checkOp`) for some operations ("Access denied. Failed to start AppOp %d for package %s").
- It also looks up `oculus.internal.power.IVrPowerManager/default` (the tracker waits for its RUNNING state) and `OVRRemoteService` (the controller list), two framework services that the base must stand in for.

So native `permission` and `appops` services are required (R2 below), and the power manager and the remote service must answer. These are small native services in our supervisor, not a Java framework.

## Design

All new code is ours and written for the 3S. It is in C (OpenVR's driver interface is C++, so the driver is C++). The bridge speaks the broker's NDK interface itself through Meta's `libbinder_ndk`, so it needs no C++ client library.

### Components

| Component | Language | Runs as | What it does |
|---|---|---|---|
| `q3s-lpmap` | C (static) | SteamOS side, before the base | Reads the liblp metadata of `super` (read only) and maps the slot's logical partitions as read-only device-mapper devices (built, `androidbase/q3s-lpmap.c`) |
| `q3s-androidbase` | C (static) | SteamOS side, root | Builds the root in a private mount namespace: `system_<slot>` as `/`, the other partitions over their mount points, the needed APEX payloads (runtime, i18n, tzdata, statsd for `libstatssocket`, VNDK) loop-mounted read only from the stored zip entry, `apex-info-list.xml`, a new `/dev` with ueventd's modes and a private binderfs, Android's cpuset hierarchy (see Performance), RAM folders, persist read only, selinuxfs (see SELinux below), our tools read only on `/postinstall`; the firmware folders and the VINTF manifest folders filtered (see Safety and the HALs the base never runs, below); then chroots and runs the supervisor (built, `androidbase/q3s-androidbase.c`) |
| `q3s-supervisor` | C (bionic: the NDK's sysroot with Ubuntu's clang) | inside the base, as Android's `init` would be | Writes the property context index (`property_info`, one context) and fills the properties through bionic's own writer (`__system_property_area_init`, `__system_property_add`) from the `build.prop` files; the property service socket (ro.* fixed; `ctl.start` only for the allow list); the log socket (`/dev/socket/logdw`, lines to the journal); the environment from `/init.environ.rc`; `linkerconfig`; makes the cpusets of its configuration; starts and restarts the allow-listed services with the user, groups, capabilities, I/O priority, `oneshot` and the cpuset part of the task profiles of their `.rc` entries, and an open-file limit of 32768; starts our own programs with the user, group and capabilities its configuration gives; refuses every other start request; removes its cpusets when it stops (built, `androidbase/q3s-supervisor.c`) |
| Native stand-ins | C (bionic, Meta's libbinder_ndk) | `q3s-standins`, one process started by the supervisor | `IMaintenanceBoot` (Meta's maintenance-boot HAL writes the misc partition; the stand-in reports not enabled, not booted for maintenance, ignores setters), `permission` (as in Android: uid 0 and system hold every permission, nothing else does; no UID has a package, so native clients are named by their command line), `appops` (as Android's defaults for root and system: allowed for uid 0 and 1000, ignored for every other UID), `IVrPowerManager` (a registered client is told STANDBY, then RUNNING; locks and idle notices accepted), `vrfocus` (`IVrFocusService`: VR focus for one process only, `/postinstall/q3s-trackbridge`, found by its command line), `OVRRemoteService` (no devices yet; pairing, unpairing and update checks refused; no firmware path). All built, `androidbase/q3s-standins.c` |
| `q3s-vrdevice` | C (bionic, Meta's libbinder_ndk and libosutils) | started by the supervisor as system with only `SYS_NICE` | The thread policy part of Meta's VR device manager (`vrdevice`, `oculus.internal.IVrDeviceManagerService`, code 1 `setThreadPolicy(policy, level, tid)`). Meta's tracking engines ask it for the priority of every worker thread and stop when the call fails. Same rules as Meta's `vrdevicemanagerserver` (read from its binary): seven policies (BACKGROUND, COMPUTE, NORMAL, ELEVATED, ISOCHRONOUS, LATENCY_CRITICAL, GRAPHICS_CRITICAL), their values from `/system/etc/threadpolicy.conf` (ELEVATED: SCHED_FIFO 47) or else from Meta's own priority table (`/vendor/etc/thread_priority.cfg`, read through `libosutils`' `PriorityFixture`), applied with CPU affinity and `sched_setattr` (reset on fork); any thread for uid 0 and system, else only the caller's own threads. Built, `androidbase/q3s-vrdevice.c` |
| Meta's and Android's services | their binaries | inside the base | Running (`androidbase/q3s-tracking.conf`): `servicemanager`, `hwservicemanager`, `vndservicemanager`, `system_suspend` (Android's wakelock service; `/sys/power` is a RAM copy in the base), Meta's telemetry HAL (on request, local only), Qualcomm's display allocator (camera buffers only), Meta's flicker sensor HAL, IAD (IPD) HAL and light HAL (on request), Meta's sensors HAL, Qualcomm's `cdsprpcd`, Meta's `cameramuxmodeservice`, `mrsystemservice`, `trackingservice` and `trackingfidelityservice`. Each service gets the resource limits Android's init gives every process (nice 40, open files 32768, locked memory 64 MiB) |
| `q3s-trackbridge` | C (bionic, Meta's libbinder_ndk) | inside the base, as system, the client that has VR focus | Creates its `ITrackingServiceClient` binder, asks the broker for the `HEAD_TRACKER` region (later `CONTROLLER`, `HAND_TRACKER`), maps it read only and reads the newest state with Meta's seqlock rule (see The head region). For check T3 it prints the state twice a second; with the driver it hands the descriptor to SteamVR's side over a Unix socket (`SCM_RIGHTS`), again after a reallocation. Built, `androidbase/q3s-trackbridge.c` |
| `driver_q3s` | C++ (OpenVR) | in vrserver | Receives the descriptor, maps the region read only, reports every new valid `HeadTrackingStateV5` as soon as it is written (orientation, position, velocities, accelerations, age) so that SteamVR predicts, holds the last pose marked out of range when states stop, and connects again when the bridge comes back. Before the first state the pose is fixed. A statistics line once a minute: states reported a second, states skipped, mean age (built, `steamvr/driver_q3s/src/driver_q3s.cpp`) |

The pose path is zero-copy: Meta's tracker writes the state into the region and the driver reads it from the same memory. No program copies poses, and no program reads another process's memory. The hand-off (built): the bridge serves the descriptor on the abstract socket `@q3s-trackbridge` (SOCK_SEQPACKET, peers with uid 0 or 1000 only, one message with the mapping size, data offset and clock, `include/q3s_headregion.h`); the driver maps it read only and reports every state at Meta's rate: the region has no notification and OpenVR drivers push poses, so the driver sleeps until the next state is due (the last state's time plus the measured period, 1.25 ms at Meta's 800 Hz IMU rate from `vendor/etc/sensorservice.cfg`, plus 0.2 ms) and reads it then. Measured: 803 states a second reported, 0 to 7 skipped in 8000, mean age 1.5 ms (mostly Meta's own time from the IMU sample to the written state). The IMU rate stays Meta's: its tracking filter is tuned for it, and SteamVR predicts each frame to photon time from the newest state. The clock of the state times is CLOCK_MONOTONIC (measured: the newest state 2 ms behind). Frames, from Meta's extrapolation function run on the headset: angular velocity and acceleration in the head frame (rotated into driver space by the driver), linear velocity and acceleration in tracking space.

### Camera mode and 6DoF

On this firmware (CMMv2) the camera mux mode service leaves the camera modes to Meta's tracking fidelity service (`trackingfidelityservice`): clients ask it for features at a fidelity level (`FEATURE_IOT`, `FEATURE_HANDS`, `FEATURE_CONTROLLER_CONSTELLATION`, ...), and it chooses the camera mode of each camera system (worldTracking: `lowLightController` by default; color: `ocalOff`). Without it no mode is set ("mux: --") and the inside-out tracker stays in Standby at 3DoF.

When the tracking cameras start, Meta's sensors HAL asks Meta's light HAL (`light-hal-2-0`) to switch the status LED off (`UtilityLedManager`). The light HAL drives only the status LED (red, green, blue) and the white camera indicator; it gets the files of these four LEDs that Android's ueventd and its init script give to system (owner only: SteamOS's `leds` group keeps access; the camera torch LEDs are not touched). It also opens the panel backlight at start, for Android's backlight light: SteamOS owns the display, so it gets a RAM copy. The supervisor restores the four LED values when the base stops.

With both, the cameras start and the tracker runs at 6DoF ("HMD Tracking switching to 6dof (from 3dof) - Engine State: Running").

### HALs the base never runs

Some services that Meta's programs look for control hardware that SteamOS owns, so the base never runs them:

- Meta's `perf_service` (power, thermal and clock HALs: CPU, GPU and DDR clocks, power hints) and `vrdevicemanagerserver` (which waits for those HALs and the display composer at start), the display composers (Meta's and Qualcomm's) and Meta's GPU control HAL. The Linux kernel and SteamOS own clocks, thermal control and the display.
- Meta's sensor lock HAL (see Safety).
- Android's `statsd` stats HAL: there is no telemetry collection here.

A HAL that is declared in the VINTF manifest makes a client's HIDL `getService()` wait for it forever (the tracker's perf lock hook waited for `IPower` this way and the tracker's state machine timed out). So the base does not declare them: `q3s-androidbase` hides their manifest fragments (`perfservice.xml`, the composer and GPU control fragments, the sensor lock fragment, `android.frameworks.stats@1.0-service.xml`), and the clients get no service at once, which they handle ("Could not connect to power HAL"). The manifest the base shows describes the base. Only the thread policy part of `vrdevicemanagerserver` is needed, and `q3s-vrdevice` provides it.

### SELinux

The kernel has SELinux built in with no policy loaded (contexts read `kernel`); in that state it allows every access. Android's libselinux needs selinuxfs mounted and writable (it treats a read-only selinuxfs as SELinux disabled, and `servicemanager` then stops at `selinux_status_open`), and with no policy every class is unknown, which `deny_unknown` (1) turns into a refusal before the kernel is asked. So the base mounts selinuxfs in its own namespace and binds a file reading 0 over `deny_unknown` there. With no policy, selinuxfs also lists no class, so libselinux could not name the classes that the service managers check (`service_manager`, `hwservice_manager`) and logged "Unknown class" on every request: about 280 lines a second, 31 MB of the 64 MB `/run` in 25 minutes. In the namespace the base now lists the class and permission names of Android's own policy (`plat_sepolicy.cil`: 102 classes, values in `classorder` order, common permissions first) on a tmpfs over `/sys/fs/selinux/class`; libselinux names them and asks the kernel, which still allows. Those lines are gone (whole log: about 75 lines a second, normal service output). SteamOS has no selinuxfs mounted, the kernel state is unchanged, and only root can change SELinux state through selinuxfs; Meta's services run as their own non-root users, and nothing in the base loads a policy.

### Isolation

- The base runs in its own mount namespace and a user namespace. Android's `system` user is UID 1000, which is `steamos` on SteamOS, so the namespace maps Android's UIDs onto a dedicated range on SteamOS. The running kernel has no `CONFIG_USER_NS`; with it added to the SteamOS kernel options, the CRC gate passes (0 mismatches over the 382 vendor modules, 0 unresolved). Until that kernel is booted, the services run as UID 1000 in the mount namespace only.
- udev rules give that range access to the devices the services need, and nothing more: the SyncBoss nodes, the camera nodes (`media*`, `video*`, `v4l-subdev*`), `cvp`, the FastRPC and DSP nodes, `kgsl-3d0`, `dma_heap`, `powerstate_mgr0`, `vd6281`.
- Meta's services never see the SteamOS root or the display; SteamVR keeps the panel.

### Performance

- Meta's scheduling for the tracker: `ioprio rt 4` and `capabilities SYS_NICE` come from `trackingservice.rc` through the supervisor; thread priorities from `q3s-vrdevice` (above) and Meta's `libosutils`, as on the headset.
- Cpusets as on Android: `q3s-androidbase` mounts Android's cpuset hierarchy at `/dev/cpuset` (cgroup v1, cpuset only, `noprefix`, owned by system) and writes `/dev/cgroup_info/cgroup.rc` (the headset's `libcgrouprc` format: header {1, count}, then {version, flags, name[16], path[32]}, flag 1 mounted) with cpuset as the only controller, so Android's `libprocessgroup` in Meta's programs works. The supervisor makes the cpusets of Android's `init.rc` and Meta's `init.anorak.cgroup.rc` and `mrsystemservice.rc` with their CPUs (`tracking` 0-5, `syncboss_events` 0-2 with wake affinity, `mrsystem` 0-2, ...), and each service joins the cpuset of its task profiles (`trackingPolicy`: `tracking`); the tracker moves its own threads into `syncboss_events` and others. systemd keeps the cgroup v2 tree and every other controller. SteamOS enables no cpuset controller in v2 (no unit uses `AllowedCPUs`), which is why the kernel lets cpuset be bound to this v1 hierarchy; the binding is kernel-wide, so the supervisor removes its cpusets when it stops, and cpuset goes back to the v2 tree (checked: `cgroup.controllers` lists it again).
- The `cpu` controller parts of the task profiles (`xr`, `soft-rt` groups) are not applied: systemd owns that controller. The base runs in its own slice, `q3s-android.slice`, with systemd's default CPU weight, as Meta gives its tracking groups the default share (`init.anorak.cgroup.rc` sets `cpu.shares` only for `idle`). Measured: trackingservice about 5% CPU, the sensors HAL about 3%, the service about 405 MB of memory.
- The DSP and EVA offload works as on Android, through Meta's `cdsprpcd` and the kernel's `msm_eva`.
- Each service gets the resource limits Android's init gives every process: open files 32768 (the tracker holds many camera buffers; systemd's default of 1024 is too low), nice 40, locked memory 64 MiB.

### Lifecycle

- Units (built, `systemd/`): `q3s-android.service` in `q3s-android.slice` unmaps a mapping left by a crash, maps the slot's partitions (`q3s-lpmap`), runs `q3s-androidbase` with the supervisor, and unmaps again after the stop. On SIGTERM the supervisor stops its services, removes its cpusets and restores the files it saved (`KillMode=mixed`). It restarts on failure. Inside, the supervisor restarts each service after 5 s; when `trackingservice` dies, the bridge exits too and comes back with the new region. The slot suffix is given once, in the unit (`SLOT=_a`); `q3s-androidbase` passes it to the supervisor, which sets `ro.boot.slot_suffix`.
- SteamVR runs as the user unit `q3s-steamvr.service`, with the steps and helpers of the Frame's own `steamvr.service` (Valve's `select_steamvr.sh` and `mesavars.sh`). The Frame's unit itself needs the Frame's gamescope session, health check and LED controller, which do not run yet (boot image and session task).
- No ordering between the two is needed: vrserver can start before tracking and survive its restarts. The driver keeps the fixed pose until the bridge hands over a region, holds the last pose marked out of range when states stop, and connects again when the bridge comes back.
- Checked 2026-12-13: stop (cpuset back in the v2 tree, no mapping left, LED restored, `/run/q3s-android` gone, the driver released the region), start (the driver connected again by itself), `trackingservice` killed (bridge and tracker restarted, 6DoF again, the driver connected again, 0 states skipped).
- Install: `tools/deploy-tracking.sh` puts the programs in `/usr/lib/q3s` and the units in `/etc/systemd`, on the running headset (RAM). Starting at boot needs them in the boot image (later task), with linger for `steamos` or the Frame session.
- No watchdog yet: the supervisor runs in the chroot and has no systemd notify socket there. systemd restarts the base when the supervisor exits.

### Later tasks on the same base

The same client path gives `CONTROLLER` (task 17), `HAND_TRACKER` (task 33, with `oculus.internal.tracking.IHandTrackingService`) and `BODY_TRACKER`.

## Safety

These are part of the design, not options:

- **No firmware update.** Meta's `fw_init` (`odm/bin/fw_init`) is never started; the property it sets after its check (`vendor.syncbosshal.fw_update_complete=true`) comes from the supervisor's configuration. Inside the base the firmware folders are read-only copies without any SyncBoss, controller or update image (on v71: the ten images of `/odm/firmware` and `ovrfwupdate64.mbn`); the sensors HAL looks for its controller archives and finds none. `/dev/null` is bound over SyncBoss's `swd/update_firmware` (the file that makes the kernel flash the nRF microcontroller), checked after mounting. The supervisor refuses any request to start a service that is not listed, and the `OVRRemoteService` stand-in will have no firmware, OTA or pairing calls.
- **No power control.** `/sys/power/state`, `wakeup_count`, `wake_lock` and `wake_unlock` are RAM copies inside the base, so Android's suspend service cannot suspend the headset or hold kernel wakelocks.
- **SyncBoss controls.** The base gives the SyncBoss `spi/control` files to `system` as Meta's `init.anorak.rc` does (8 of its 13 files exist on this kernel); they are kernel attributes, so until the user namespace exists SteamOS's uid 1000 has the same controls.
- **No sensor lock.** `vendor.oculus.hardware.sensorlock-service` is never started, and the supervisor refuses requests for it; its manifest fragment is hidden. The tracking fidelity service's sensor lock manager then finds no HAL and stays off ("[Sensor Lock] HAL service unavailable on device").
- **No display control.** The panel backlight is a RAM copy inside the base; the display composers are never run.
- **Status LED.** Meta's light HAL drives the status LED and the camera indicator while the base runs; the supervisor restores their values at stop. SteamOS's own `deckard-led-control.service` is masked on the Quest 3S (a Frame service); if it is used later, the two must not both drive the LEDs.
- **No writes to the headset's storage.** The partitions are mounted read only; `/data`, `/vision` and Meta's scratch areas are RAM folders; persist stays read only (`blockdev --setro`).
- **Allow lists everywhere.** Only the listed services start; only the listed clients and permissions are granted.
- **One step at a time,** with the checks below; each step can be stopped and leaves nothing behind.
- **Nothing from Meta in the repository.** Meta's programs and libraries run from the headset's own partitions at run time; ours are built from source.

## Open points

Answered from the 3S binaries on 2026-12-13 (task 18.1):

| Id | Question | Answer |
|---|---|---|
| R1 | Does `getSharedMemoryFileDescriptor` serve a native client? | Yes, through Meta's normal client path, with an access check. `libmemorybrokerclient.so` creates a `BnTrackingServiceClient` binder for the process, connects to `IMemoryBrokerService/default`, asks `getSharedMemoryFileDescriptor` per region and maps the result; `ITrackingService` itself has no methods. In `trackingservice` (function at 0x95d30) the broker looks the caller up by its client binder ("client %d not found" if it has none), and returns a duplicate of the region's descriptor when the client's access flag is set; otherwise it refuses: "client %s (%d) does not have access (app ops or VR focus)". A client is named by its package or, for a native client, its `/proc/<pid>/cmdline` (function around 0x93c50, which needs the `permission` service). |
| R2 | Where is AppOps used, and does head tracking need it? | Yes: the client's access flag (record offset 0x58) is set by an access monitor. The AppOps monitor (around 0x94c48) grants access only if `AppOpsManager::checkOp(op, uid, name)` allows every op on its list, and `finishOp`s them when access goes; without an `appops` service, Android's `AppOpsManager` answers "ignored", which is a refusal. The other monitor is VR focus (around 0x958d8, by pid, from the power and focus services). `trackingservice` uses one of the two (`(!vrFocusMonitor_) == (!trackingAccessMonitor_)`, "VrFocusMonitor is used."). So the supervisor provides `appops`, and the `IVrPowerManager` stand-in can give the bridge focus. `mrsystemservice` uses AppOps for apps that read camera images (`com.oculus.permission.ACCESS_CAMERA_DATA`); not needed for poses. |
| R3 | What do `cameramuxmodeservice` and `mrsystemservice` need from the framework? | `cameramuxmodeservice` links only Meta's sensors HAL (`vendor.oculus.hardware.sensors@1.0`, through `libvrsensors-hidlwrapper.so`) and Meta's OS SDK library; it waits for `permission` at start. `mrsystemservice` uses AppOps (above), checks `vendor.meta.parfait.ITrigger/default` (telemetry, `AServiceManager_checkService`, which does not wait), and wants its own `mrsystem` cpuset on CPUs 0 to 2 (`mrSystemPolicy`). |
| R4 | What is the 3S `HeadTrackingStateV5` layout? | The fields that `checkHeadTrackingStateValidV5` reads are at: valid flag (byte) at +0x00, orientation quaternion at +0x10, time (signed 64-bit, must not be negative) at +0x60, reference quaternion at +0x80 (both quaternions must have a squared length above about 1e-10). Position at +0x20, the velocities and the size 0xa0 are checked with live values in T3. |

From the headset (task 18.4): `trackingservice` uses the VR focus monitor ("MemoryBroker: createService: VrFocusMonitor is used"), so AppOps is not asked for head data; the `vrfocus` stand-in gives focus to the bridge, and the broker hands it the region. The size 0xa0 of `HeadTrackingStateV5` and the position at +0x20 are confirmed by Meta's reader and the live data (The head region, above).

## Checks

| Id | Expectation | Test |
|---|---|---|
| T1 | The base mounts the 3S partitions read only from `super`, and the service managers run under the supervisor | `service list` answers; no write to any partition. Passed 2026-12-13: `service list` shows `manager`, `lshal` lists the HIDL managers |
| T2 | The sensors service opens SyncBoss and the cameras and streams IMU data, with no firmware update | its log; the SyncBoss state; the firmware sysfs files untouched. 2026-12-13: passed except the IMU stream: SyncBoss ready (firmware v1.2.0, as the HAL), 7 cameras, all HAL interfaces registered (`IImu`, `ICameraProvider`, `IControllerProvider`, `IExternalTimingProvider`, `ISensors` 2.0, ...), `swd/update_status` idle, no firmware path used. The IMU stream starts when a client subscribes; checked with the tracking service in T3 |
| T3 | `trackingservice` reaches RUNNING and the bridge gets the `HEAD_TRACKER` descriptor | the bridge prints a valid, changing `HeadTrackingStateV5` when the headset moves. 2026-12-13, headset still on the desk: every tracker observer reaches RUNNING; the IMU streams (SyncBoss SPI transactions about 800 per second); the bridge gets the descriptor (ashmem, 5568 bytes) and reads valid states at 803 Hz, unit quaternion, time following the clock, orientation steady within noise; tracking level 3DoF. Motion test, the user rotating the headset by hand for about a minute: the quaternion follows (w from 0.99 down to 0.24, about 150 degrees, in every axis, smooth from sample to sample, |q|^2 1.00000), 803 Hz throughout. The position moves only with the rotation (up to about 0.15 m) and the status stays 0: a head model from the orientation, not camera tracking. 6DoF, later the same day: with the tracking fidelity service and the light HAL, all cameras start and the tracker runs at 6DoF; headset still on the desk: position steady within about 1 mm, 803 Hz, no abort in 75 s; trackingservice about 5% CPU, sensors HAL about 3%. Translation test, the user moving the headset in straight lines for about a minute: the position follows (up to 0.57 m and back; side to side from -0.44 to +0.36 m at a steady height; forward and back from -0.30 to +0.21 m) while the orientation stays nearly level, 803 Hz, no abort. T3 passed |
| T4 | SteamVR follows the head | the view moves with the head, by the user's eyes. Passed 2026-12-13: the Steam Home scene stays fixed while the user turns and moves; `vrcmd --pollposes` shows the poses (Meta's position plus the 1.6 m origin). The user sees a stretched, fisheye-like smear at the sides only while moving: the placeholder lens model (no distortion correction, an assumed 90 degree field of view), task 31 |

## Order of work

1. Answer R1 to R4 from the 3S binaries (done 2026-12-13).
2. `q3s-lpmap`, `q3s-androidbase` and `q3s-supervisor` with the service managers; check T1 (done 2026-12-13, without the user namespace).
3. The stand-ins the sensors service needs and the sensors service; check T2 (done 2026-12-13, IMU stream left for T3).
4. `trackingservice` and `q3s-trackbridge`; check T3 (done 2026-12-13: 3DoF and 6DoF, confirmed by the user's motion tests).
5. The driver change and the systemd units; check T4 (done 2026-12-13).


## Result, calibration and mixed reality services (2026-12-14)

Meta's calibration server (`calibration_svr`, service `HMDCalibration`) was missing from the base. Without it mrsystemservice exited about every 100 s ("Failed to get factory calibration") until the supervisor stopped it after 20 restarts, the tracker could not publish its online calibration ("Failed to obtain a CalibrationProducer instance"), and its hand client logged connection errors without end. The base now runs it (persist stays read-only, so its online calibration saves fail without harm). mrsystemservice then needed Qualcomm's synx fence device, which the base's `/dev` now has with Meta's ueventd mode. After a fresh boot (root image 32): all three services stay up, the errors stop after startup, head tracking about 780 states a second.
