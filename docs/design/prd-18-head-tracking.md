# Head Tracking Design

Status: proposed 2026-12-13, waiting for the user's approval. Task 18 in TASKS.md.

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
| Pose format | `libposeprediction.so`: `HeadTrackingStateV5`, `ControllerTrackingStateV6`; the tracking service publishes the head state in shared memory named `TSHeadTracker` | the same formats as on the Quest 2 |
| Calibration | `/persist/calibration/camera_calibration.json`, `imu_calibration.json`, `online/<id>` | mounted read only |

## What the Quest ports did

quest2-steamos runs Meta's tracking services on Linux. It mounts the headset's Android partitions read only in a private mount namespace, starts Meta's service managers, sensors service, tracking service and a few helpers in a chroot with Android's linker, and gives them stand-ins for two Meta system services. A small program reads the head and controller states from the tracking service's shared memory (read only, through `/proc/<pid>/mem`) and writes them to `/dev/shm` for its SteamVR driver. Its own camera tracker (`q2camd`, `q2blobs`) was dropped because Meta's tracker works better. OQVR (Quest 2) does option C below: Basalt SLAM in Monado, fed by its own camera tool (`userspace/oqvr-cam`) and the factory calibration from persist; its documentation rates 6DoF head tracking as "works with limits", and its SteamVR driver as not working yet. Quest1-SteamOS documents no 6DoF tracking.

## Options

| Option | For | Against |
|---|---|---|
| A. Meta's tracking stack from the headset's own partitions, run on Linux | The real headset's tracking (the same quality); the firmware first, as the project's rules ask; every kernel part is already loaded; proven on the Quest 2 with the same state formats | Meta's Android programs need a small Android environment (linker, binder, service managers, properties, logging); Meta's code does the tracking, so its behaviour is a black box |
| B. Valve's `XRService` | The Frame's own stack | Cannot run: SoC check, Valve's camera driver and SPI IMU, Valve's signed DSP images |
| C. An open SLAM (Basalt in Monado, as OQVR) on the raw cameras and IMU | Open code; OQVR shows it works on a Quest 2 | Needs our own camera capture for the 3S cameras and our own IMU reader on SyncBoss; OQVR rates its result "works with limits"; SteamVR would need a bridge from Monado |

Recommendation: option A.

## Design for option A

All new code is ours, written for the 3S, in C (shell only for mounts and the start sequence). quest2-steamos is the reference for what is needed, not a source to copy.

1. **Island.** A start script mounts the headset's `system_a`, `system_ext_a`, `vendor_a`, `odm_a` and `product_a` read only (from `super` through device-mapper, as dm-linear tables read from the partition metadata) in a private mount namespace, with `/data`, `/vision` and `/dev/socket` as RAM folders. Nothing is written to a headset partition, and persist stays read only.
2. **Android services.** In a chroot with Android's linker: `servicemanager`, `hwservicemanager`, `vndservicemanager`, `cdsprpcd`, the graphics allocator, the sensors service, `cameramuxmodeservice`, `mrsystemservice`, `trackingservice`. Only these are started. Android's `init` is never run, so no `.rc` script runs.
3. **Shim.** A preload library in C for what Android's `init` gives a service: system properties, the log socket, and refusal of any request for a service that is not on the list.
4. **Pose reader.** A C program that reads `TSHeadTracker` read only, picks the newest valid `HeadTrackingStateV5`, and publishes it in `/dev/shm` with a seqlock. Layout to be confirmed from the 3S `libposeprediction.so`.
5. **SteamVR driver.** `driver_q3s` reads the pose from `/dev/shm`, predicts it to the time SteamVR asks for, and reports it with `TrackedDevicePoseUpdated`. It falls back to the fixed pose when no fresh pose comes.

## Safety

These are part of the design, not options:

- **No firmware update.** Meta's `fw_init` (`odm/bin/fw_init`) is never started. The firmware folders are covered so that no SyncBoss, controller or camera firmware image is visible, and the SyncBoss firmware-update sysfs files are bound to `/dev/null`. The shim refuses `syncboss_input_update_firmware` and any request to start `fw_init`.
- **No sensor lock.** `vendor.oculus.hardware.sensorlock-service` is never started, and the shim refuses requests for it.
- **No writes to the headset's storage.** Partitions mounted read only; `/data`, `/vision` and Meta's scratch areas are RAM folders; persist stays read only (`blockdev --setro`).
- **Isolation.** A private mount namespace; everything it mounts goes away when it stops.
- **One step at a time.** First the service managers only, then the sensors service with a 60 s limit and its log checked, then the tracking service.
- **Nothing from Meta in the repository.** Meta's programs run from the headset's own partitions at run time.

## Checks

| Id | Expectation | Test |
|---|---|---|
| T1 | The 3S partitions mount read only from `super`, and Meta's programs start under Android's linker in the chroot | `servicemanager` stays up; `service list` answers |
| T2 | The sensors service opens SyncBoss and the cameras and streams IMU data, with no firmware update | its log; `/sys/.../syncboss0` state; no write to firmware sysfs files |
| T3 | `trackingservice` publishes `TSHeadTracker` with valid `HeadTrackingStateV5` entries | the pose reader prints a valid, changing pose when the headset moves |
| T4 | SteamVR follows the head | the view moves with the head, by the user's eyes |

## Order of work

1. Partition mounts from `super` (read only) and the island skeleton; check T1.
2. Shim and the service list; the sensors service; check T2.
3. `trackingservice` and the pose reader; check T3.
4. The driver change; check T4.
