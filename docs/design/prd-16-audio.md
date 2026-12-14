# Audio (task 16)

## Need

SteamOS on the Quest 3S has no sound: PipeWire offers only its "Dummy Output". The headset must play through its two speakers and record from its microphones, with volume from Steam, as the Frame and Meta's Horizon OS do. Steam's first-run setup has an audio step, games and SteamVR need sound, and Steam's voice chat needs the microphones.

## What the headset has

- **DSP stack:** Qualcomm's AudioReach in Meta's kernel modules: `gpr`, `spf_core`, `audio_pkt` (the packet path between userspace and the DSP), `audio_prm`, `q6_notifier`, `machine_dlkm` (card "anorak-max98388-rev2-snd-card"), `lpass_cdc` with its macros, `wsa883x`, `wcd938x`, `max98388` (the two speaker amplifiers), `swr_*` (SoundWire), `pinctrl_lpi`. The DSP is the ADSP, whose audio domain (`msm/adsp/audio_pd`) hosts the Audio Processing Manager (APM).
- **Android's userspace:** Qualcomm's `pd-mapper` (class core, before the DSPs start), `audioadsprpcd audiopd` (the audio domain's FastRPC daemon), and the audio HAL service (`android.hardware.audio.service_64`), which hosts PAL (devices, use cases, calibration from `/vendor/etc/acdbdata/anorak_max98388`) and AGM (graphs on the DSP, through `audio_pkt`). AGM exposes a virtual card to its tinyalsa plugin (`/vendor/etc/card-defs.xml`: card 100 "kalamavirtualsndcard", PCM100 and up); the kernel card carries only the back ends and the mixer. PAL's devices (`/vendor/etc/resourcemanager_anorak_max98388.xml`) include the speaker, the handset microphones, Bluetooth A2DP and BLE, and USB. Test tools: `agmplay`, `agmcap`, `agmhostless`.
- **Meta's sensor lock:** `sensorlock.ko` (odm_dlkm) owns GPIO 106 and provides the regulator `dmic-sensorlock` (from L11B) that powers the digital microphones' clock. It loads a TrustZone app (`sensorlock64.mbn`) at probe. The LPASS codec (`lpass-cdc`) takes that regulator, so the kernel's device links hold the codec, and with it the sound card, until the sensor lock driver binds.

## Findings (2026-12-14)

- Without a domain mapper, the ADSP's audio domain never starts: `spf_core_platform` waits 30 s for the APM, then gives up ("apm is not up") and never retries. A mapper started later (Meta's, at 280 s) brings the domains up, but the APM stays down: it must be there while the ADSP boots. Android starts it in class core, before the DSPs. Fixed: the init starts the open-source pd-mapper (linux-msm, static) before it starts the DSPs (commit da2037a); "apm is up" at 6.8 s (Android: 7.6 s).
- The sound card is still deferred: `/sys/kernel/debug/devices_deferred` lists `lpass-cdc` and `sound`. `sensorlock` fails its probe: `smci_apploader_loadfrombuffer failed: 1` (the TA is found in `/vendor/firmware`). On Android, Qualcomm's `qseecomd` (TrustZone listener services: RPMB, time, output protection; it holds `/dev/smcinvoke` and the raw `/dev/block/sda1`) starts at 2.75 s, before the sensor lock module loads at 4.13 s, and the app loads there. QTEE checks a TA's anti-rollback version through the RPMB listener while it loads it, so the listener is the likely missing piece.
- Reading `/proc/tzdbg/qsee_log` on SteamOS hung the headset: QTEE's own log cannot be read here.

## Design

1. **The sensor lock (decision for the user).**
   - **(a) Meta's TrustZone listeners, as Android:** run Meta's `qseecomd` in the Android base before `sensorlock.ko` is loaded (the init would load it later, from SteamOS, after the listeners register). Faithful to Meta: the TA loads, the sensor lock works as on Android (its microphone gating and the GPIO). The cost: `qseecomd` gets the RPMB and the TrustZone storage partition (`sda1`), which Android's TrustZone apps also use. With the same firmware it reads the version table and should write nothing, but RPMB writes cannot be undone.
   - **(b) No TrustZone app:** a small replacement driver binds the sensor lock's device node after Meta's driver fails and provides the `dmic-sensorlock` regulator straight from L11B. TrustZone stays untouched; Meta's sensor lock function (which the TA enforces) is lost, and the microphones are powered whenever the codec asks.
2. **Meta's audio services in the Android base:** `audioadsprpcd audiopd` and the audio HAL service (PAL and AGM in it), from their `.rc` entries, as the tracking services run. The base already provides binder, the service managers and properties.
3. **The bridge, `q3s-audiobridge` (bionic, in the base):** a PAL client. It opens a playback stream (PAL deep-buffer use case) to `PAL_DEVICE_OUT_SPEAKER` and a capture stream from `PAL_DEVICE_IN_HANDSET_MIC`, and moves PCM between them and two FIFOs. PAL does the routing, Meta's calibration and the amplifier setup, as for Android's audio HAL.
4. **SteamOS side:** two PipeWire nodes from PipeWire's own `module-pipe-tunnel` (a sink "Quest 3S Speakers" and a source "Quest 3S Microphones", 48 kHz, S16LE stereo), in a PipeWire drop-in in the image. The FIFOs live in `/run/q3s-audio`, bound into the base. Steam, games and SteamVR see ordinary sinks and sources; volume is PipeWire's.
5. **Bluetooth audio:** PipeWire's own BlueZ support (A2DP, HFP), independent of the DSP; checked once a Bluetooth headset is at hand.

## Verification

- **A1, card.** `/proc/asound/cards` lists the anorak card after boot; no deferred audio devices.
- **A2, speakers.** `agmplay` (in the base) plays a test tone through the speakers. Only the user's ears count.
- **A3, microphones.** `agmcap` records with a level above the noise floor while the speakers play the tone (a loopback measurement that needs nobody).
- **A4, PipeWire.** `wpctl status` shows the speaker sink and the microphone source; Steam's sound settings list them; a test sound from Steam plays (user).
- **A5, no regression.** Tracking, display, Bluetooth and Wi-Fi as before; Android's sound works after a return.
