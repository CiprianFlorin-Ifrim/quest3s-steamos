---
type: Design Document
title: PC VR streaming, VR Link
description: How the Quest 3S could be a VR Link client, streaming SteamVR from a PC with hardware video decoding.
status: draft
tags: [quest3s-steamos, design, streaming]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T04:13:34Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T04:13:34Z
---

# PC VR streaming, VR Link (task 56)

## Need

On the Frame, Steam Link for VR ("VR Link") streams SteamVR from a PC to the headset. The port should do the same.

## What the Frame has (Frame root, 2026-12-15)

- SteamVR's tool `opt/steamvr/tools/vrlink`: `vrlink` (the headset client), `vrlinkquery`, launch scripts (`run_vrlink_udp.sh <PC address>` runs `run_vrlink.sh -c <address>`), its icons and a controller binding for the Frame's controllers.
- Video: `vrlink` decodes the PC's stream with the kernel's stateful V4L2 decoder API (`SVLCodecV4L2`: memory-to-memory multiplanar queues, source change events, `DISPLAY_DELAY` controls, a reset after 800 ms without progress and a new key frame asked after 300 ms); the device path is found at run time (no fixed node in the binary). Encoding (`Encode`, "SE Encode") is there too, for the other direction.

## The Quest 3S

- Qualcomm's `msm_video` driver is loaded (vendor_dlkm), with `/dev/video32` = `msm_vidc_decoder` (memory-to-memory multiplanar; bitstreams H.264, HEVC, VP9, AV1 and HEIC; frames NV12, NV21 and Qualcomm's compressed Q12C) and `/dev/video33` = `msm_vidc_encoder` (NV12 in, H.264 and HEVC out). So the decoder VR Link needs is in hardware, on the same API family as the Frame's.
- Unknown until a test: how `vrlink` picks its device (by driver name, card or capabilities) and whether msm_vidc accepts the controls it sets (`DISPLAY_DELAY`, `DISPLAY_DELAY_ENABLE`); NV12 frames into SteamVR's compositor (dma-buf import into Turnip).
- `vrlinkquery` run alone crashed (segmentation fault): it is started by SteamVR with a partner, not by hand.
- Network: Wi-Fi 6E and 7 work (task 15).

## Plan

1. With a PC running SteamVR and Steam signed in on both: start VR Link from the headset's dashboard and follow `vrlink`'s log (device choice, codec setup).
2. If `vrlink` does not find or accept msm_vidc: a udev rule or link that gives it the name it looks for, or the missing controls handled, decided from that log.
3. Frame pacing and latency against the Frame's numbers.

## Verification

A PC game streams to the headset through VR Link with hardware decoding (needs the user's PC and Steam login).
