# Passthrough and room view (task 49)

## Need

SteamVR's room view (the outside world on the panel, from the dashboard's toggle or the boundary) works on the Frame. The port should show the 3S's colour cameras the same way.

## What the Frame does (SteamVR 2.17.10 in the Frame root)

- **driver_cv** implements SteamVR's camera interfaces `IVRCameraComponent_003` (frames and calibration of the tracked cameras, "tracked_cameras" in its device JSON, stereo pair extrinsics) and `IVRCameraPassthroughInternal_001`.
- **XRService** provides a room mesh through shared block queues (`/xrservice/roomview3d/meshData`, `meshLayout`), so the compositor projects the camera images with depth (`Prop_SupportsRoomViewDepthProjection_Bool`, `Prop_Hmd_SupportsRoomViewDirect_Bool`).
- **vrcompositor** renders the room view itself (`RenderedRoomView`, `VRApplication_RoomView`, a `PassthroughQualityManager`, "PassthroughPortal Stencil" passes), toggled by `/actions/system/in/ToggleRoomView`.

## The Quest 3S

- Two colour cameras (imx471) and four tracking cameras (og0ve1b), all through Meta's camera stack in our Android base; the tracker already receives camera streams there (CameraStream clients: hand, constellation, iobt, object, ocal; trackingservice sets up `IOTcompositeStream` and `IOTColorCompositeStream`).
- Meta's passthrough on Horizon is composed by its own services (mrsystemservice and the VR runtime), which our base does not run; the colour stream's client interface is what driver_q3s would use instead.

## Design (proposed)

1. **Frames:** a client of Meta's camera stream service in the base (like the bridge for the head region) asks for the colour composite stream and hands its buffers (dma-buf) to driver_q3s, zero copy.
2. **SteamVR side:** driver_q3s implements `IVRCameraComponent_003` with the stereo pair's intrinsics and extrinsics from the headset's own calibration (persist) and the frames above; room view without depth first (`Prop_SupportsRoomViewDepthProjection_Bool` false).
3. **Depth later:** a mesh from Meta's tracker (its scene and floor data) into the same block queue layout that driver_cv fills, for depth projection as on the Frame.

## Open points

- The camera stream service's client interface. Found (2026-12-15, `system_ext/lib64/vendor.oculus.hardware.sensors@1.0.so`, HIDL): `ICameraProvider` (`getChannels`, `setChannels`, `applyMuxMode`, ...) and `ICameraStream` with `prepareStream(ISensorClient, MQDescriptor<...>, ...)`, `streamControl(ISensorClient, StreamCommand)`, `getConfiguration`, `getMetadata`, `setResolution`, `setExposureGain`, `setCameraSyncMode`, `setPhaseOffset`, `setConfigUpdateHandling`, `start/stopOverridingExposureSettings`; also `ICameraProviderClient`, `ICameraStreamController`, `ICameraStreamControlTarget`. Frames come through a HIDL fast message queue (MQDescriptor), so our raw HIDL helper (`androidbase/q3s-hidl.h`) needs FMQ descriptors (grantors and the native handle) for this. Left: the colour stream's name, format and rate, and the message layout in the queue.
- The queue and buffers (2026-12-15, from the proxy code and Meta's own client library): `prepareStream` sends the standard 32-byte MQDescriptor (grantors, native handle, quantum, flags; flavour SynchronizedReadWrite) and an `FmqConfig` of 24 bytes (a hidl_handle and two 32-bit values, the queue's event flag setup); the server answers with its own descriptor and config. One queue message is a `FrameSet` of 904 bytes (one entry per camera of the stream, with a cap that the client checks: "numCameras > kMaxFrameSetSize"). The pixels do not travel in the queue: Meta's client builds an `ImageBuffer` from two native handles (`libimagebuffer.so`, ashmem regions), so the queue carries frame metadata and buffer references only.
- Meta ships a C++ client for this service on the system partition, `libvrsensors-hidlwrapper.so` (`OVR::Sensors::HidlWrapper::CameraProvider::getStreamByPurpose(name, purpose)`, `CameraStream::start/stop/getConfiguration`, `StreamCompositor::createCompositeStream`, a `FrameSetStreamHandle` that owns the queue). Using it in the base, as the bridge uses Meta's broker client, saves writing FMQ support in `q3s-hidl.h`; its classes are only reachable through their C++ ABI (libc++ of the base), so the client must be built against the base's libc++. Left for 49.1: the FrameSet fields (camera id, timestamp, buffer index, exposure), the stream purpose name of the colour pair, and whether the wrapper or raw HIDL is the better fit.
- The colour stream's name (2026-12-15, `vendor/etc/cameramuxmode/configv2.json`, Meta's camera mux config): camera system `color` with cameras 4 and 5 in one slot; purposes `passthrough`, `ocal` (online calibration) and `active_slots`; modes `default` (frame rate from the mains utility frequency) and `defaultDisplay` (configuration `display`: frame rate tied to the display, multiplier 72), each with a `low_latency_pt` fidelity that is on only in `defaultDisplay`. So the room view asks for purpose `passthrough` of system `color` and selects mode `defaultDisplay`, which keeps the camera frames in step with the panel. The tracking system `worldTracking` (cameras 0 to 2 in three slots) runs from the utility frequency too, which fits the 50 Hz grid seen in task 63.
- The colour cameras' calibration on persist (`calibration/online/*`, extrinsics to the head).
- The status LED rule (prd-50) applies while cameras run anyway.

## Verification

The room view toggle shows the outside world, aligned and at the panel's rate (needs the user's eyes).
