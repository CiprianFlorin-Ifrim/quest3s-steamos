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

## Decision on the sensor lock (2026-12-15)

The user's rule: port Meta's TrustZone path only if TrustZone also serves other parts of SteamOS and it can be proven never to write; otherwise our own driver, as close as possible to Meta's.

**What TrustZone would serve here.** The TrustZone apps on the 3S (vendor and odm, v71) and their users: `sensorlock64` (the sensor lock, `sensorlock.ko`), `ovrtz64` (Meta's device certificate service, `vendor.oculus.hardware.devicecert@1.0-service.anorak`, for Horizon accounts), `ovrfwupdate64` (Meta's firmware updater, `libovrfwupdate.so`, which must never run here), `widevine`, `hdcp*`, `attestation64`, `eyetz64` and `loadalgota64` (no user found in the system), and Qualcomm's DSP, GPU and video images (loaded by the kernel without the listeners, already working). Head tracking, the cameras and Wi-Fi already run without `qseecomd`. Steam on Linux uses no TrustZone DRM. So TrustZone serves nothing else that SteamOS needs, and by the rule the sensor lock gets our own driver.

**What Meta's driver does** (`sensorlock.ko` strings and the device tree node `/vendor/sensorlock`, compatible `meta,sensorlock`): one interrupt, `sensorlock_power_irq` (GPIO 106, the power key's signal to TrustZone); a regulator `dmic-sensorlock` (child `regulators/dmic`, `vin-supply` L11B) whose enable and disable are requests to the TrustZone app (`reg_dmic_toggle`); a character device whose reads return the lock state, with a wait queue for changes; the app is loaded at probe (`sensorlock64.mbn`, through smcinvoke's app loader). So the lock is TrustZone's guarantee that the microphones' clock supply is off while the power state says so, and Linux can only ask.

**Our driver (`q3s-sensorlock`, a kernel module built against our kernel with the CRC gate):** it binds `meta,sensorlock` in place of Meta's module (blocklisted), provides the same regulator `dmic-sensorlock` from its `vin-supply`, and takes the same interrupt: while the power key's signal says the headset sleeps, the regulator is held off and the codec's enable is refused, as TrustZone does; it offers the same character device semantics (state read, wait for change) so userspace sees the lock as on Horizon. What cannot be the same: the guarantee comes from Linux, not from TrustZone.

**Rejected:** Meta's `qseecomd` (RPMB and the TrustZone storage partition, with writes possible); our own read-only RPMB listener (provably no writes: it would answer only the read frames and refuse key programming and data writes), which the rule rejects because TrustZone serves nothing else.

**Before the driver:** measure on Android, read only, what the app does: the L11B state and GPIO 106 with the microphones in use and after a power key press (debugfs regulator and gpio summaries through adb root), so the replacement matches it.
