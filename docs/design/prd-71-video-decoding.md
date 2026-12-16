# Hardware video decoding (task 71)

## Need

VR Link, Steam's streaming (Remote Play, Steam Link), general video and games should decode video in hardware, as on the Steam Frame, instead of on the CPU, which the 3S has less of.

## The hardware and the driver

- `/dev/video32`: Meta's downstream `msm_vidc` decoder (V4L2 memory-to-memory, multiplanar). Bitstreams: H264, HEVC, VP90, AV10 (AV1), HEIC. Pictures: Q12C (Qualcomm's compressed UBWC layout, listed first), NV12, NV21. At least 6 bitstream and 10 picture buffers. `/dev/video33` (`/dev/video-enc0`): the encoder (NV12, NV21, Q12C in).
- The driver accepts only buffers that the client allocates and hands over as DMA-BUF (`V4L2_MEMORY_DMABUF`); it refuses MMAP ("Cannot allocate memory"), which is what generic clients ask for. DMA-BUF heaps: `/dev/dma_heap/system` and Qualcomm's.
- On a stream's first sequence header the driver sends its source change event and flags a picture buffer LAST, also when the size is the one already set, and waits; a decoder command START (with that buffer queued again) lets it continue.

## Measured (2026-12-16, image 72)

- A 1080p60 H.264 test clip (5 s, FFmpeg testsrc2, libx264): FFmpeg's `h264_v4l2m2m` failed to open the decoder; GStreamer's `v4l2h264dec` failed in every buffer mode.
- Probe with heap buffers on both queues (work dir tmp-vidc/vidc-probe.c): 300 of 300 frames, 1920x1088 NV12, in 0.24 s (about 1280 fps), 0.05 s of CPU. Software decoding (FFmpeg): 0.43 s on all cores, 1.0 s on one.

## The shim

`tools/video/q3s-vidc-shim.c`, `libq3s-vidc-shim.so`, loaded with `LD_PRELOAD`: for msm_vidc file descriptors only, it turns the MMAP model into heap DMA-BUFs (REQBUFS, QUERYBUF with cookies, mmap of the cookies, QBUF and DQBUF converted, EXPBUF as a duplicate of the heap buffer), hides Q12C and refuses picture formats the driver would replace with it, and absorbs the unchanged-size resolution change (requeue and START, EAGAIN to the client). Other devices and calls pass through.

- FFmpeg's own `h264_v4l2m2m`, unchanged, through the shim: 300 frames in 0.31 s (21.6 times real time); every frame equal to FFmpeg's software decoder (PSNR infinite).
- GStreamer's `v4l2h264dec` through the shim: hangs (not looked into yet).

## Steam

Steam's streaming client (`steamrtarm64/streaming_client`) has Valve's own V4L2 decoder (`CV4L2Accel`, `v4l2accel.cpp`, with DRM, EGL and Vulkan frame paths) for the Frame, whose mainline driver accepts MMAP. On the 3S it meets the same refusal; with the shim it may work unchanged. Steam's bundled libavcodec has VA-API decoders and the v4l2_m2m code.

## Next

1. The user's decision: load the shim for Steam (steam.service Environment=LD_PRELOAD, which reaches the streaming client), or only for programs that ask; it hooks ioctl, mmap and close in every process it is loaded into and returns at once for anything that is not msm_vidc.
2. A Steam Remote Play or Steam Link test from a PC with the shim loaded (the user has the PC).
3. GStreamer's V4L2 elements through the shim.
4. HEVC, VP9 and AV1 through the same path; the encoder for the headset view recording.
