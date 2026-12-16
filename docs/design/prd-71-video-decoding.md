---
type: Design Document
title: Hardware video decoding
description: How V4L2 clients decode video in hardware on Meta's msm_vidc through a DMA-BUF shim, for streaming, video and games.
status: draft
tags: [quest3s-steamos, design, video]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-16T06:42:32Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-16T06:42:32Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# Hardware video decoding (task 71)

## Need

VR Link, Steam's streaming (Remote Play, Steam Link), general video and games should decode video in hardware, as on the Steam Frame, instead of on the CPU, which the 3S has less of.

## The hardware and the driver

- `/dev/video32`: Meta's downstream `msm_vidc` decoder (V4L2 memory-to-memory, multiplanar). Bitstreams: H264, HEVC, VP90, AV10 (AV1), HEIC. Pictures: Q12C (Qualcomm's compressed UBWC layout, listed first), NV12, NV21. At least 6 bitstream and 10 picture buffers. `/dev/video33` (`/dev/video-enc0`): the encoder (NV12, NV21, Q12C in).
- The driver accepts only buffers that the client allocates and hands over as DMA-BUF (`V4L2_MEMORY_DMABUF`); it refuses MMAP ("Cannot allocate memory"), which is what generic clients ask for. DMA-BUF heaps: `/dev/dma_heap/system` and Qualcomm's.
- On a stream's first sequence header the driver sends its source change event and flags a picture buffer LAST, also when the size is the one already set, and waits; a decoder command START (with that buffer queued again) lets it continue. START before that LAST buffer gets EBUSY (msm_vidc_allow_start needs the DRC and DRC_LAST_BUFFER sub-states; the driver sets them before it hands over the buffer, whose data size it always sets to 0).
- Until it has read the stream header, the driver reports its picture format as 384x256 (stride 384, 147456 bytes), also after S_FMT on the bitstream queue (1920x1088).
- The driver does not check the size of picture buffers against the frame size. Picture buffers allocated from the placeholder format and filled with 1920x1088 frames gave an IOMMU fault, after which the video firmware does not boot again until the headset restarts ("Error booting up vidc firmware"). The firmware's internal reference buffers (DPB) are sized from the picture format the driver has at START; with the placeholder size the same fault followed.

## Measured (2026-12-16, image 72)

- A 1080p60 H.264 test clip (5 s, FFmpeg testsrc2, libx264): FFmpeg's `h264_v4l2m2m` failed to open the decoder; GStreamer's `v4l2h264dec` failed in every buffer mode.
- Probe with heap buffers on both queues (a probe): 300 of 300 frames, 1920x1088 NV12, in 0.24 s (about 1280 fps), 0.05 s of CPU. Software decoding (FFmpeg): 0.43 s on all cores, 1.0 s on one.

## The shim

`tools/video/q3s-vidc-shim.c`, `libq3s-vidc-shim.so`, loaded with `LD_PRELOAD`; installed in the image as `/usr/lib/q3s/libq3s-vidc-shim.so`. For msm_vidc file descriptors only:

- MMAP becomes heap DMA-BUFs: REQBUFS, QUERYBUF with cookies, mmap of the cookies, QBUF and DQBUF converted, EXPBUF as a duplicate of the heap buffer. Index and plane checks are unsigned: GStreamer probes EXPBUF with index and plane -1.
- Q12C is hidden, and picture formats the driver would replace with it are refused.
- Picture buffers get the larger of the driver's size and the size from the bitstream queue's resolution (stride aligned to 128, height to 32, msm_vidc's NV12 layout; 3133440 bytes for 1920x1088). A picture buffer smaller than the driver's current frame is refused at QBUF, so that the decoder never writes past a buffer.
- While the driver shows its placeholder picture format, G_FMT, TRY_FMT and S_FMT report the layout the driver gives after the header (width and height of the bitstream queue, stride aligned to 128). GStreamer reads the format right after it sends the header and keeps that stride; with 384 it read 1920-wide frames wrongly (PSNR 9 dB). The driver itself must get the real size (see the DPB fault above).
- The LAST buffer of a resolution change is absorbed (queued again, START, EAGAIN to the client) only when the driver's new picture format has the same layout as the one the client got last, and the buffers are big enough; any other change reaches the client, which reconfigures.
- A START after a SOURCE_CHANGE event that the driver refuses with EBUSY is reported as done, and the shim sends it when the LAST buffer comes. A blocking retry stalled FFmpeg, whose one thread then cannot queue the picture buffers the firmware needs to return the LAST buffer.
- `Q3S_VIDC_DEBUG=1` writes one line per decision to stderr.

Other devices and calls pass through.

Results (image 85, test scripts outside the repository, each frame compared with FFmpeg's software decoders):

- FFmpeg's own `h264_v4l2m2m`, unchanged: 300 frames in 0.31 s (21.5 times real time); 25 of 25 runs bit-exact.
- FFmpeg's `hevc_v4l2m2m` (2 s 1080p60 libx265 clip): bit-exact when it runs, but not every run: 25 of 25, then 9 of 10, 9 of 12, 16 of 20 and 12 of 20 in later sets on the same boot. A failed run decodes no frame. Two failures in the kernel log: the firmware stops the session at the start ("h265DecCalcBufReq: num of col buffer not enough. host 4 < fw 7", session error 0x4000003; the driver counts co-located buffers from the minimum picture buffer count, 4 before the header), or the resolution change after the first header never ends ("msm_vidc_process_stop_done: drc last flag pkt not received"). Both come from the picture queue running before the first header (msm_vidc's mid-stream resolution change, DRC).
- GStreamer's `v4l2h264dec`: 25 of 25 runs bit-exact (before: a crash in the shim on the EXPBUF probe, then a wrong stride).
- Not working yet: GStreamer's `v4l2h265dec` (stops after the source change), GStreamer's `v4l2vp9dec` (one frame), FFmpeg's `vp9_v4l2m2m` (one frame more than the software decoder).
- GStreamer HEVC, tried without success (an experiment patch outside the repository): the picture queue held until the first SOURCE_CHANGE, V4L2_FMT_FLAG_DYN_RESOLUTION added to the bitstream formats (GStreamer 1.24 then waits for the event before it sets up the picture queue, the interface's order), the decoder state shared between dup'd descriptors (kcmp; GStreamer sends DEC_CMD_STOP on the other one). The firmware then takes 7 bitstream buffers and returns no picture (debugfs FBD 0), also in the interface's order.

## Steam

Steam's streaming client (`steamrtarm64/streaming_client`) has Valve's own V4L2 decoder (`CV4L2Accel`, `v4l2accel.cpp`, with DRM, EGL and Vulkan frame paths) for the Frame, whose mainline driver accepts MMAP. On the 3S it meets the same refusal; with the shim it may work unchanged. Steam's bundled libavcodec has VA-API decoders and the v4l2_m2m code.

## Next

1. The user's decision: load the shim for Steam (steam.service Environment=LD_PRELOAD, which reaches the streaming client), or only for programs that ask; it hooks ioctl, mmap and close in every process it is loaded into and returns at once for anything that is not msm_vidc.
2. A Steam Remote Play or Steam Link test from a PC with the shim loaded (the user has the PC).
3. GStreamer HEVC and VP9, FFmpeg VP9, AV1; the encoder for the headset view recording.
