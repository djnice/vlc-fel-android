**Proof of concept** – experimental build for enthusiasts. Use at your own risk.

A Dune HD firmware plugin that brings the dvfel module itself (r25, plugin `s928x_dvfel`, shown as *DV FEL (S928X, S905X4)*). Same kernel modules and libdvfelplay as `2026.11.17.1-0.2.22` (S928X `dvfel 2026.10.29.2`, S905X4 `dvfel 2026.10.31.1`, libdvfelplay `2026.11.17.1`); only `bin/ctl.sh` changed, and `bin/gpu_irq.sh` is new.

New: **FEL stutter on the Dune HD firmware `261128_0347_r25` (S928X) fixed.** That firmware brings a new Dolby Vision library, `dovi.ko` 2.6 (2.4 before). Its control path runs in the vsync interrupt on CPU0 and for some frames takes up to ~5 ms there; the Mali GPU's interrupts also go to CPU0, so the GPU's job completions waited and the FEL composition lost 4–6 ms per frame. With the firmware's built-in plugin (0.2.17) a 4K profile 7 FEL film then needed ~39–43 ms per frame (p95) for a 41.7 ms 24p frame: the picture stuttered. The plugin now moves the GPU interrupts to CPU1 at every start (S928X only; `ctl.log` lists them), and, with the faster libdvfelplay of 0.2.22, the composition takes ~28–30 ms (p95) again with `dovi.ko` 2.6.

Measured on a Dune HD Pro One 8K Plus (S928X, firmware `261128_0347_r25`), Dune HD player, two 4K profile 7 FEL samples, GPU time per frame (p95):

| | GPU interrupts on CPU0 | on CPU1 |
|---|---|---|
| libdvfelplay 2026.10.31.1 (firmware 261128) | 39–43 ms | 36–39 ms |
| libdvfelplay 2026.11.17.1 (this plugin) | 33–36 ms | **28–30 ms** |

(`dovi.ko` 2.4, for comparison: 36–38 ms with the old library and the interrupts on CPU0.)

**Tested:** the plugin installed on the Pro One 8K Plus over the firmware's built-in *DV FEL* plugin: at boot `ctl.sh` moved the three GPU interrupts to CPU1, loaded the module and installed the library; FEL films play at 24/24 with no late picture. Not tested: the S905X4 (nothing changes there: the interrupts are moved on the S928X only) and installing through the Dune HD user interface (the files were copied into place as root).

### Install
Copy `dune_plugin_s928x_dvfel-2026.12.02.1-0.2.24.zip` to a drive or network share the player reaches, open it in the player's file browser and confirm (it overwrites an installed *DV FEL* plugin). Install it while nothing plays and restart the player afterwards. Uninstalling the plugin gives the GPU interrupts back to all CPUs.

Source: this repository, `libdvfelplay/`, `kernel/`, `kernel/sc2/` and `kernel/dune-plugin/` (GPL-2.0-or-later; `build-plugin.sh` builds the zip). The plugin is built on Dune HD's `s928x_dvfel` plugin (`bin/ctl.sh` of firmware `261128_0347_r25`, `dune_plugin.xml`).
