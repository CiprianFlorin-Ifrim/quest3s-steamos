---
type: Design Document
title: steamos-manager device file for the Quest 3S
description: How a steamos-manager device file gives Steam's performance settings the Quest 3S's GPU and CPU levels.
status: stable
tags: [quest3s-steamos, design, power]
generated:
  by: claude-code/opus-5.5
  at: 2026-12-15T02:55:36Z
supervised:
  by: human:ciprian-florin_ifrim
  at: 2026-12-15T02:55:36Z
edited:
  by: claude-code/opus-5.5
  at: 2026-12-16T20:40:44Z
---

# steamos-manager device file for the Quest 3S (task 40)

## Need

Steam's performance settings (the GPU clock level, the performance profile) work on the Frame through steamos-manager, which reads a per-device file in `/usr/share/steamos-manager/devices/`. On the Quest 3S no file matches, so steamos-manager starts with no GPU or profile driver and Steam shows none of those settings. The user wants Steam's settings to work as on the Frame, so that a heavy game can raise the clocks, on top of the Horizon levels that task 46 pins (prd-46).

## What the Frame does

`steam-frame.toml` (Frame root, steamos-manager 26.4.1-2, a Valve build with devfreq support that the public 26.4.1 tag does not have; the devfreq code is on steamos-manager's main branch, commits 47fa72e, 137f665, bc07379):

- **Match:** `dt.compatible = "qcom,sm8650"`, `dt.present = ["board-info/board_revision"]`, device `steam_frame`, variant `Deckard`, friendly name "Steam Frame".
- **GPU:** driver `devfreq`, `sysfs_path` = the GPU's devfreq directory, `min_freq = 500` (MHz, the floor of the automatic level). steamos-manager reads `available_frequencies` and `cur_freq` there and writes `min_freq` and `max_freq` (Hz): at start the automatic range, then whatever level the user picks (automatic: the range; manual: one clock, min = max, widening before narrowing).
- **Profiles:** `platform_profile_driver = "custom"`, default "Performance"; each profile writes `scaling_max_freq` (and `scaling_min_freq` if given) of the listed cpufreq policies, and `gpufreq_limit` caps the GPU's automatic range (Powersave: all clusters at 2035.2 MHz, GPU at 629 MHz).

## The Quest 3S

- Device tree: `oculus,panther-pvt1.2`, `oculus,panther`, `qcom,anorak`.
- GPU: KGSL's devfreq node `/sys/class/devfreq/3d00000.qcom,kgsl-3d0` (governor msm-adreno-tz), 285 to 690 MHz in ten steps. KGSL clamps the level to its thermal level after the devfreq limits (kgsl_pwrctrl.c), so thermal protection keeps priority whatever is written.
- CPU: two cpufreq policies, policy0 (CPUs 0-1, 691.2 to 2054.4 MHz) and policy2 (CPUs 2-5, 691.2 to 2361.6 MHz).

## The conflict with task 46

q3s-power is today the only writer of exactly the files steamos-manager writes: the GPU devfreq `min_freq` and `max_freq`, and `scaling_min_freq` and `scaling_max_freq` of both policies. With both running, the last writer wins: a SteamVR worn change would undo the user's Steam setting, and a Steam setting would undo Horizon's VR pin until the next worn change. So the file alone is not enough; one program must own the limits.

## Options

1. **The file without GPU and profile sections.** No conflict, but Steam's performance settings stay missing. Rejected: it is not what the Frame offers.
2. **steamos-manager owns everything, q3s-power goes.** As on the Frame, with Horizon's VR level as the automatic floor (`min_freq = 545`, as the Frame's 500). Loses Horizon's idle levels (the GPU freed and the little cluster capped while not worn) and the worn CPU floors that the frame timing of task 46 measured. Rejected: it gives up measured behaviour.
3. **q3s-power owns the kernel limits, steamos-manager's writes come to it (recommended).** steamos-manager keeps its own logic unchanged; only where it writes moves:
   - GPU: the device file's `sysfs_path` is `/run/q3s-power/gpu`, a directory that q3s-power makes with `available_frequencies` (a copy), `cur_freq` (a link to the real node, so Steam's clock read-out stays live) and the regular files `min_freq` and `max_freq`.
   - CPU: steamos-manager's root service gets a drop-in with `BindPaths=` that binds q3s-power's files over the four `scaling_*_freq` files of policy0 and policy2, in steamos-manager's mount namespace only (its path is fixed in its code, `/sys/devices/system/cpu/cpufreq/policyN`).
   - q3s-power watches those files (inotify, close after write) and merges them with its state levels into the real nodes, in the order it already uses (open the range, maximum, minimum).
   - **Merge rule:** with Steam on its defaults (automatic GPU level, default profile) the state levels of task 46 apply unchanged. A Steam choice is the user's intent and wins where it is explicit: a manual GPU clock is pinned as asked; a profile's maximum caps the state's maximum (and so a state floor above the cap is lowered to the cap, as cpufreq itself does). Thermal limits stay above both, in the kernel.

## Profiles for the 3S

Named and ordered as on the Frame, with the clocks from Meta's VR levels (powerhint.cfg `[clocks_cpu]`, `[clocks_gpu]`):

| Profile | policy0 max | policy2 max | GPU cap |
|---|---|---|---|
| Performance (default) | 2054.4 MHz | 2361.6 MHz | none (690 MHz) |
| Balanced | 2054.4 MHz | 1920.0 MHz (VR_MODE_4) | none |
| Powersave | 1651.2 MHz (VR_MODE_3) | 1651.2 MHz | 456 MHz (VR_MODE_2) |

GPU section: driver `devfreq`, `sysfs_path = "/run/q3s-power/gpu"`, `min_freq = 285` (the hardware floor: the VR floor stays q3s-power's worn level, so it is not given twice).

## Checks

1. steamos-manager matches the file at boot (its log names the device; `steamosctl get-all-properties` lists the GPU level and the profiles).
2. With Steam's defaults, task 46's results hold: worn pins GPU 545 MHz and policy0 1920 MHz; not worn gives the idle levels.
3. `steamosctl` (the same D-Bus calls as Steam's settings): manual GPU clock 690 MHz while worn pins 690; back to automatic gives the worn level again; each profile writes its caps into the real nodes, and a worn change keeps them.
4. q3s-power restart and steamos-manager restart in either order end in the same merged limits.
5. Steam's own settings page shows the levels (needs the user's eyes once the system is complete; postponed like task 51).
