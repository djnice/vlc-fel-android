**Proof of concept** – experimental build for enthusiasts. Use at your own risk.

A Dune HD firmware plugin that brings the dvfel module itself (r25, plugin `s928x_dvfel`, shown as *DV FEL (S928X, S905X4)*). Same kernel modules and libdvfelplay as `2026.12.02.1-0.2.24` (S928X `dvfel 2026.10.29.2`, S905X4 `dvfel 2026.10.31.1`, libdvfelplay `2026.11.17.1`); only `bin/ctl.sh` changed, and `bin/display_cpus.sh` is new.

New: **the occasional dropped frame in FEL films on the Dune HD firmware `261128_0347_r25` (S928X) fixed.** With `2026.12.02.1` the regular stutter was gone, but in FEL films a single frame could still be lost now and then, about one every 4–8 s. It did not happen in every playback, which is why it was missed at first.

The cause is the same as before: with `dovi.ko` 2.6, the Dolby Vision processing in the vsync interrupt keeps CPU0 busy for 6–17 ms at every vsync. When the hardware composer's thread happened to run on CPU0, it handed the next video frame to the video composer only after that, and SurfaceFlinger skipped a frame. The plugin now keeps every thread of SurfaceFlinger and of the hardware composer off CPU0 (S928X only; `ctl.log` lists them), in addition to moving the GPU interrupts to CPU1. Uninstalling the plugin gives both back to all CPUs.

Measured on a Dune HD Pro One 8K Plus (S928X, firmware `261128_0347_r25`), Dune HD player, 44 s runs, frames lost per run (`video_composer` `player_drop_cnt`):

| | before | with this plugin |
|---|---|---|
| profile 7 FEL, `dovi.ko` 2.6 | 3–28 (9 runs) | **0, 0, 0** |
| profile 7 MEL | 0–1 | 0 |
| SDR 1080p24 | 0 | 0 |

(For comparison: profile 7 FEL with `dovi.ko` 2.4: 0–1.)

**Tested:** the plugin copied into `flashdata/plugins` as root on the Pro One 8K Plus; after a reboot `ctl.sh` moved the GPU interrupts and the SurfaceFlinger (24) and hardware composer (16) threads, loaded the module and kept the library; the measurements above. Not tested: installing through the Dune HD user interface, the S905X4 (nothing changes there), and a restart of SurfaceFlinger or the composer service during use (their threads would then run on all CPUs again until the next boot).

### Install
Copy `dune_plugin_s928x_dvfel-2026.12.02.2-0.2.24.zip` to a drive or network share the player reaches, open it in the player's file browser and confirm (it overwrites an installed *DV FEL* plugin). Restart the player afterwards.

Source: this repository, `libdvfelplay/`, `kernel/`, `kernel/sc2/` and `kernel/dune-plugin/` (GPL-2.0-or-later; `build-plugin.sh` builds the zip). The plugin is built on Dune HD's `s928x_dvfel` plugin (`bin/ctl.sh` of firmware `261128_0347_r25`, `dune_plugin.xml`).
