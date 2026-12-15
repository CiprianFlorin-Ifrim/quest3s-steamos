# Motion smoothing (task 52)

## Need

When a game misses frames, SteamVR's motion smoothing synthesizes the missing ones from motion vectors, so the picture stays at the panel's rate. On the Frame this works; on the 3S it is off, because the service that computes the motion vectors does not run here. The user chose a replacement service that speaks Valve's protocol, if research shows that is the right design.

## What the Frame does (Frame root, SteamVR 2.17.10)

- **vrcompositor** has motion smoothing built in (`vrmotionvectors.cpp`, `CMotionVectors`), and its motion estimation is `CVPMotionEstimation` (`common/vrcommon/cvpmotionestimation.cpp`): a processing thread at real-time priority, `InitCVPOpticalFlow`, `CalculateMotion`, `[CVP::CalculateMotionShared]`. CVP is Qualcomm's Computer Vision Processor (the EVA block of the SoC).
- **The compositor does not drive the CVP itself.** It `dlopen`s `libArcturusPerception.so` from the cv driver's folder (`/opt/steamvr/drivers/cv/bin/linuxarm64`) and connects "XRSession to XRService" ("[CVPMotionEstimator] Failed to connect XRSession to XRService").
- **libArcturusPerception.so** (Valve's Perception Engine SDK, `arcturus-xr/sdk/PerceptionEngine`) holds both sides of Valve's XRService protocol (`PE_XRIPC.cpp`, `PE_XRIPCClient.cpp`, `PE_XRIPCServer.cpp`, `PE_XRIPCSession.cpp`). The client's calls include, for motion: `call_CalculateMotionEstimationShared(w, h, XRMotionEstimationSharedTexture x5, ...)`, `call_CalculateMotionEstimation(...)`, `call_DestroyMotionEstimationResources()`; and for tracking and rooms: `call_ReadWorldPoses`, `call_PredictWorldPose`, `call_UltraLowLatencyPredictWorldPose`, `call_OnEnterStandby`, `call_OnLeaveStandby`, `call_StartChaperoneSetup`, `call_AcceptChaperoneSetup`, `call_CancelChaperoneSetup`, `call_RelocalizedChaperoneSetup`, `call_RemoveCurrentChaperone`, `call_GetWorldAndUniverseIds`, `call_GetRoomLayout`, `call_GetPlaneAnchorSamples`, `call_GetLastSegmentationResult`.
- **XRService** itself checks for the Frame's SoC and uses Valve's camera driver and signed DSP images, so it cannot run on the 3S (prd-18).

## The 3S

- The same class of hardware: the XR2 Gen 2 has the EVA block (firmware `evass.mbn`), the kernel has the CVP driver (`include/uapi/media/msm_cvp_private.h`), and Meta's vendor partition ships Qualcomm's EVA userspace (`libeva.so`, `libevadsp_3_0.so`), which Meta's tracker already uses. These are bionic libraries, so they run in our Android base, as the tracking services do.

## Design (proposed)

`q3s-xrservice`: our own server for Valve's XRService protocol, so that vrcompositor and Valve's `libArcturusPerception.so` run unchanged, as on the Frame.

1. **Transport and session:** the same socket and session handshake as XRService (to read from `PE_XRIPC*` in the library: `XRIPCClient::initialize`, `call_Trigger`, `handleReturn_*`, the function ids `XRIPCFunctionId`).
2. **Motion estimation:** `CalculateMotionEstimationShared` takes shared textures (the previous and current eye images and the outputs); the server imports them (dma-buf) and computes the motion vectors and confidence on the EVA through Qualcomm's library, in the base; a Vulkan compute path on the GPU is the fallback when the EVA path is not usable. `DestroyMotionEstimationResources` frees them.
3. **Everything else answers as "not available"** at first (errors the client already handles), until each call has a 3S implementation.

Beyond motion smoothing, the same server is where the play space (prd-45) could meet SteamVR exactly as on the Frame: the chaperone and universe calls are part of this protocol, between driver_cv and XRService. Whether driver_q3s keeps its own universes (prd-45) or Valve's driver_cv runs on top of `q3s-xrservice` is a decision for after R1 and R2.

## Valve's server in the same library (2026-12-15)

`libArcturusPerception.so` exports Valve's whole XRService server: `PE::XRIPCServer::XRIPCServer(PE::XRIPCServer::SessionDelegate*)`, `initialize()`, `start()`, `stop()`, `callClient_*` for the calls back to the client, and `XRIPCServer::That::handleCall(const PE::XRIPCCall&)`, which decodes each call and invokes a virtual method of the `SessionDelegate`. So `q3s-xrservice` needs no protocol of its own: it loads Valve's library from SteamVR on the headset (as vrcompositor does), runs Valve's server code unchanged, and implements a `SessionDelegate`. The wire protocol, the shared memory and the version check stay Valve's.

`handleCall`'s jump table (39 function ids, table at 0x12d6b40) gives each id's delegate slot (byte offset in the vtable) and its decoded arguments, for example: 1 -> 8, 2 -> 32, 3 -> 16, 4 -> 64, 8 and 9 (timestamp, frame of reference) -> 24, 10 -> 48, 11 -> 56, 12 and 37 -> 40, 16 -> 208, 17 -> 216, 18 -> 80, 19 -> 192, 20 -> 72, 21 -> 96, 22 (a colour frame) -> 104, 24 -> 120, 27, 29 and 31 -> 160, 30 -> 168, 33 -> 184, 34 -> 232, 38 -> 88; ids 5, 6, 7, 13, 14, 15 are not handled. The client sends `CalculateMotionEstimationShared` as id 36: the server decodes width and height (u32 each), six 32-byte `XRMotionEstimationSharedTexture` descriptors, a u32 and a variable-length block, then calls the delegate at byte offset 248 (index 31) as `bool (uint32 a, uint32 b, const XRMotionEstimationSharedTexture& t0 ... t5, uint32 size, const void* data)`, the same argument list as the client's call (two u32 values from the call header, six descriptors, a sized block). The descriptors reach the delegate unchanged (no file descriptor conversion in that path), so they refer to buffers shared earlier through another call; which call shares them, and the descriptor's fields, are the next open point (R2).

Function ids from the client's `call_*` functions (the id passed to `XRIPCPeer::call`), with the delegate slot from the server's table where it was read: 2 Reset, 3 IsRunning (16), 4 SetTrackerAndPreprocessorPaused (64), 7 ReadLastWorldPose, 8 PredictWorldPose (24), 9 UltraLowLatencyPredictWorldPose (24), 10 GetSparseMap (48), 11 GetGlobalSparseLineMap (56), 12 GetRoomLayout (40), 16 SetNumericalProperty (208), 17 GetNumericalProperty (216), 18 GetTrackingMetrics (80), 19 SetDynamicOptions (192), 20 SetLighthouseWorldAlignmentFromDriverCV (72), 21 GetPlaneAnchorSamples (96), 22 GetLastSegmentationResult (104), 23 StartChaperoneSetup, 24 CancelChaperoneSetup (120), 25 AcceptChaperoneSetup, 26 RelocalizedChaperoneSetup, 27 RemoveCurrentChaperone (160), 28 FailToRestoreRelocalizedChaperone, 29 GetWorldAndUniverseIds (160), 30 OnEnterStandby (168), 31 OnLeaveStandby (160), 32 CalculateMotionEstimation, 33 StoreRoyDongleSerial (184), 34 GetVersionString (232), 35 SetDatasetRecordingEnabled, 36 CalculateMotionEstimationShared (248), 37 DestroyMotionEstimationResources (40), 38 GetControllerTrackingMetrics (88). Start, Stop, LastError and ReadWorldPoses take other paths. (Slot numbers marked by the first call found after each jump target; a few may belong to a shared tail and are to be confirmed before the delegate is written.)

## Valve's library refuses the 3S (2026-12-15, tested)

With only `libArcturusPerception.so` placed in `drivers/cv/bin/linuxarm64` (no driver manifest, in the RAM layer), vrcompositor loaded it and aborted at start: "FATAL ERROR: Expecting only to run on either SM8650 or SM8250 but got platform Panther (PVT1.2)". The library reads `/proc/device-tree/model` and accepts only those two SoCs, in the compositor's own process (the client half), so a server of ours behind it would never be reached. Making it pass would mean feeding the compositor a false device model, which is not a design. Side effect of the test: the abort put steamvr.service into a restart loop and Valve's health check ran its Steam repair six times in two minutes (re-extracting the Steam bootstrap, clearing `~/.steam` but `registry.vdf`) and asked for the other OS slot (`steamos-bootconf` is not in our image, so nothing happened). The library was removed and SteamVR restarted.

## Design, revised: our own libArcturusPerception.so

vrcompositor resolves only five functions from the library (names found in its binary): `createXRIPCSession`, `initializeXRIPCSession`, `releaseXRIPCSession`, `calculateMotionEstimationShared` and `destroyMotionEstimationResources`. Our own library with these five C functions, in `drivers/cv/bin/linuxarm64` (and no driver there), computes the motion vectors in the compositor's process (Qualcomm's EVA or Vulkan compute) from the six shared textures, with no XRService, no IPC and no platform check. Valve's protocol is kept at the library interface the compositor uses. Steps: (1) a stub that logs the five calls and their arguments and returns success for the session and failure for the motion call, to read the descriptors live, tested with Valve's health check held back for that run (a compositor crash loop would repeat the Steam repairs); (2) the motion estimation itself.

## Open points (research before the implementation)

- **R1:** the transport and the function ids. Found so far (2026-12-15): the client meets XRService through POSIX shared memory named `/xrservice-ipc` ("Failed to initialize shared mem with XRService", "No running XRService instance found"); the library imports `shm_open`, `memfd_create`, `mmap`, `ftruncate`, `socket`, `socketpair`, `connect`, `sendmsg` and `recvmsg` (descriptor passing, so buffers and textures go across as file descriptors), process-shared condition variables (`pthread_cond_*`, `pthread_cond_clockwait`) and `syscall`; the client starts "reverse dispatcher" threads (calls from the server back to the client); client and server compare a `clientServerInteractionBehaviorVersion` and refuse a mismatch. Left: the segment's layout, the socket address and the call framing (`XRIPCFunctionId`, `XRIPCReturn`), from `PE_XRIPC*` in the library.
- **R2:** the layout of `XRMotionEstimationSharedTexture` and the expected output (vector format, resolution, confidence), from the client and vrcompositor's `vrmotionvectors.cpp` use.
- **R3:** Qualcomm's EVA optical flow (DME) interface in `libeva.so` on the 3S, and its cost at 2x 1832x1920 at 72 to 120 Hz; otherwise the GPU path's cost next to the compositor's budget.
- **R4:** the setting that turns motion smoothing on in SteamVR on the Frame (today `motionSmoothing` is off in our settings) and how vrcompositor decides that the estimator is present.

## Verification

1. vrcompositor logs a working CVP motion estimator (no "Failed to initialize CVP Motion Estimator").
2. With a game held below the panel's rate (frame cap), SteamVR reports motion smoothing active and the frame timing shows synthesized frames.
3. The user sees smooth motion in that game (needs the user; postponed like tasks 51 and 53).
