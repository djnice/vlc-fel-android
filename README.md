# VLC FEL for Android (Dune HD / R_volution, Amlogic S928X and S905X4)

[![Sponsor](https://img.shields.io/badge/Sponsor-%E2%98%95%20buy%20me%20a%20coffee-ea4aaa?logo=githubsponsors&logoColor=white)](https://github.com/sponsors/djnice)

> **Proof of concept.** Experimental build for enthusiasts. It installs a kernel module on your player –
> use at your own risk.

Dolby Vision **Profile 7 FEL** (full enhancement layer) playback at full quality on the Android firmware of
Amlogic S928X players (Dune HD, R_volution), in a modified VLC for Android ("VLC FEL",
`org.videolan.vlc.fel`, installs next to the official VLC). The S5 Dolby Vision hardware has no enhancement
layer input, so the two layers are composed on the GPU:

```
VLC demux ─ mediacodec module ─ libdvfelplay: RPU → profile 8.1 (no-op mapping), EL NAL units taken out
  ├─ BL: MediaCodec (Dolby Vision decoder) → HWC → video_composer.0
  │        → dvfel (kernel): VICP A, AFBC → linear 10-bit 4:4:4 ─┐
  └─ EL: 2nd MediaCodec (HEVC) → AImageReader → dmabuf (10-bit AFBC)
           → DVFEL_IOC_EL_IMPORT: VICP → linear 4:4:4 ─────────────┤
                                     GPU (felgpu): Lanczos-3 EL upscale, polynomial/MMR prediction,
                                     NLQ, 12-bit composition, dither ←──┘ (+ original RPU)
  → GPU writes the dvfel slot's display buffer (linear 10-bit 4:4:4)
  → dvfel holds it to its vsync (lead time) → video_render.0 → amvideo → Dolby Vision core (profile 8.1)
```

Since v0.2.0 it also plays **3D MVC (Blu-ray 3D)** in 3D – both views at full resolution, HDMI 1.4 frame
packing (1080p24) – on 3D displays and projectors, see [3D MVC](#3d-mvc-blu-ray-3d). Since v0.2.1 also from
Blu-ray **m2ts / .ssif** files, and profile 7 FEL from **dual track / dual PID** files (MP4, m2ts, Ultra HD
Blu-ray streams), see [Dual layer files](#dual-layer-files-dtdl). Since v0.2.2 a split screen **demo mode**
compares the FEL composition with the base layer, with measured brightness, see
[Demo mode](#demo-mode-fel-vs-base-layer). Since v0.2.8 the audio can go to the AV receiver as an **HDMI
bitstream** (passthrough): Dolby TrueHD (Atmos), DTS-HD MA / DTS:X, E-AC-3 (Atmos), AC-3, DTS, see
[Audio bitstream](#audio-bitstream-passthrough). Since v0.2.10 also on **Amlogic S905X4 (SC2) Dune HD
players**, where the SoC's own Dolby Vision core composes the two layers, see
[Amlogic S905X4](#amlogic-s905x4-sc2-dune-hd).

With a **lead time**: VLC presents every frame 3 vsyncs (125 ms at 24 Hz) early and the kernel module holds
the composed frame back to its vsync. The GPU has ~2.5 frame periods instead of ~1, so its time spikes during
playback (up to ~110 ms measured) no longer repeat or drop frames, and the picture is in sync with the audio
(before: 84 ms late). Measured, 4K 24p P7 FEL, 2 minutes each: 0 repeated or dropped frames on a Dune HD
Pro 8K Plus (R22, MMR chroma; without the lead time: ~25 a minute) and on a Dune HD Pro One 8K Plus (R24).

## Amlogic S905X4 (SC2, Dune HD)

The S905X4's Dolby Vision core takes an enhancement layer itself (as in the stream mode dual layer decoder),
but an Android player decodes with MediaCodec, which outputs the base layer only. VLC FEL decodes the EL with a second MediaCodec and the
`dvfel` SC2 kernel module (`kernel/sc2/`) hands each EL picture to the driver as its `dveldec` provider. No GPU
work, the RPU stays profile 7:

```
VLC demux ─ mediacodec module ─ libdvfelplay: EL NAL units taken out, the profile 7 RPU kept
  ├─ BL: MediaCodec (Dolby Vision decoder) ─ every access unit: pts + RPU CRC → dvfel (DVFEL_IOC_SC2_BL_HINT)
  └─ EL: 2nd MediaCodec (HEVC) → AImageReader → the picture to dvfel (DVFEL_IOC_SC2_EL_QUEUE), its image
           back to the decoder at once with a release fence (the decoder has 12 output buffers in all)
dvfel (SC2): kprobes on the driver's is_dovi_dual_layer_frame() / dolby_vision_parse_metadata(): the
  frame's RPU CRC names its pts, the EL picture of that pts goes to the head of the dveldec queue, the frame
  is marked dual layer; FEL switched on in the driver (enable_fel); the driver's missing FEL fixes applied
  → Dolby Vision core: BL + EL + RPU composed by the SoC
```

- **Driver fixes.** The Dolby Vision driver in the Dune S905X4 firmware's `aml_media.ko` (stock R24
  `260303_1721` and r25 `261021_0117`) lacks four fixes dual-layer FEL needs; since `2026.10.28.3` the module
  applies them at run time with kprobes on the driver's instructions, each found by the code around it:
  - `dolby_vision_update_metadata()` clears its BL/EL pairing table (`dolby_vision_clear_buf`) whenever
    `vf->omx_index == 0`, which it is on every frame, without putting the EL back: the EL decoder runs dry
    after a few pictures. The clear is skipped during a FEL playback.
  - two `DOLBY_PATH_CTRL` guards in the core1 setup (`apply_stb_core_settings()`: "vd2 to core1a", and the
    run-mode delay) leave out the S905X4 (the SC2 part of the known Amlogic FEL fix);
  - `dvel_swap_frame()` (inlined twice into `vsync_isr_in`) programs `vd_layer[0]` / `glayer_info[0]` (VD1)
    instead of `[1]` (VD2): the EL shows as a distorted strip over noise. The call gets layer 1.

  A driver that already has the fixes, or an unknown build, has no match: that fix stays off (the kernel log
  lists the ones applied, `dvfel: fix … at …`, and `/sys/kernel/debug/dvfel/stats` counts them). The proper
  place for these fixes is the firmware's driver.
- The `dvfel` SC2 module (`2026.10.31.1`) is bundled next to the S928X one; the installer picks it by the SoC
  (`ro.board.platform` `sc2`) and installs it the same way (R24, r25: `binit.sh` runs `config/boot`).
- Tested on a Dune HD Pro Vision 4K with the stock firmware `261021_0117_r25`, on the TV: playback of mp4, mkv
  and m2ts (all frames paired with their EL once the first EL key picture is in), pause, seeks, the update of an
  installed module with the root question and the load at boot. (0.2.10–0.2.11 were tested on a unit with a
  patched driver, which hid the missing fixes.)
- At the start of a playback the picture stays black until the EL comes steadily (0.3–4 s, at most 10 s): the
  base layer's first frames come before the EL decoder's pictures, and a FEL frame without its EL would show
  green.
- After a seek a few frames (up to about a second, until the EL's next key picture) show without the EL. During a pause the EL decoder logs a few fence wait timeouts.
- No [demo mode](#demo-mode-fel-vs-base-layer) there: the SoC composes, nothing to compare in the player (the
  menu item says *not available*).
- 3D MVC on the S905X4 (since v0.2.21): hardware decoder only, see [3D MVC](#3d-mvc-blu-ray-3d). Not tested with
  this app yet (the same library and module were tested in another player).
- R22 on the S905X4 is not tested.

## Demo mode (FEL vs. base layer)

A split screen comparison for profile 7 FEL: the left half with the full FEL composition, the right half as
the base layer converted to profile 8.1 shows it (what a player without FEL support shows). The top of each
half shows the brightness measured on the active picture (letterbox bars left out: RPU level 5, or bars found
in the picture) as a level 1 – maximum and average of max(R', G', B'), in nits:

```
FEL     MAX … AVG … NIT        BL      MAX … AVG … NIT
RPU L1  MAX … AVG … NIT        FEL-BL  MAX +… AVG +… NIT
AREA    3840X1600 L5
```

- **On / off during playback:** player menu (⋯) → *Dolby Vision demo: on / off* – shown while a FEL
  composition runs, for the current playback; every file starts without it.
- **Always on:** VLC option `--mediacodec-dovi-demo` (Settings → Advanced → Custom libVLC options).
- `RPU L1` is the level 1 the file's RPU carries (some files carry none or zeros there).
- S928X only: on the S905X4 the SoC's Dolby Vision core composes the FEL picture, the menu item shows
  *Dolby Vision demo: not available*.

## 3D MVC (Blu-ray 3D)

Decoder (since v0.2.21):

- **S928X**: Settings → Video → *3D MVC: hardware decoder*. Off by default: the software decoder (edge264). On: the
  SoC's MVC decoder, with the mvc3d module composing the frame packed picture. The setting is shown on the S928X only.
- **S905X4**: the hardware decoder only, no setting. Without it (no module, a decoder that does not start) MVC plays
  in 2D (base view).

H.264 MVC files are shown in 3D when the display reports 3D support (HDMI EDID), with both views at full
resolution as HDMI 1.4 **frame packing** (1920x2205, 1080p24). Sources:

- MKV / `.mk3d` (e.g. MakeMKV): the dependent view in the same track.
- Blu-ray **m2ts** with the dependent view on its own PID (stream type 0x20, e.g. tsMuxeR), and the disc's
  **`.ssif`** files (`BDMV/STREAM/SSIF/*.ssif`: the base and the dependent view file interleaved; rename to
  `.m2ts` if the file browser does not list them). VLC's ts demux merges the dependent view into the base
  view's access units (by DTS); for `.ssif` it drops the dependent view file's PMT and PCRs, keeps a dependent
  view access unit whole when its extent ends inside it, and, after a seek, reads back the dependent view extent
  the position needs.
- Not from Blu-ray ISO images / folders: VLC's Blu-ray access (libbluray) only gives the 2D base view.

```
VLC demux ─ mediacodec module ─┬─ MediaCodec H.264 (base view, the timing) → HWC → video_composer.0
                               │     → mvc3d (kernel): replaces every frame by its frame packed picture
                               │     → video_render.0 → amvideo
                               └─ libmvc3dplay (every access unit) ─ socket ─ mvc3dhelper (static aarch64)
                                     edge264-mvc: both views in software → L, 45 lines, R (8-bit 4:2:2)
HDMI: the firmware's auto frame rate sets 1080p24 (or 2160p24 on a 2160p desktop); mvc3d's probes in the
stock hdmitx21 make it 1080p24 frame packing (timing, 3D vendor infoframe).
```

- Pictures in sync with VLC's clock (1 vsync lead time), seeks and pause as usual. Measured on the
  projector (Optoma, 1080p24 3D): 1430 of 1432 frames shown in a minute, A/V 0 vsyncs; after a seek
  1–2 frames until the software decoder has caught up.
- Works from a 1080p and from a 2160p desktop (on 2160p the GUI is moved to where it is on 1080p).
- 2D displays: the base view in 2D (as before); VLC option `--mediacodec-mvc=1` forces 2D, `=2` 3D
  (Settings → Advanced → Custom libVLC options).
- Needs the `mvc3d` kernel module, installed by VLC FEL like `dvfel` (one root question), or the Dune HD plugin
  [`mvc3d`](kernel/mvc3d/dune-plugin) (no root question).
- The HDMI mode: with the hardware decoder the switch to frame packing comes about 8 s after the picture here.

## Dual layer files (DTDL)

Profile 7 with the enhancement layer (EL + RPU) in a track or PID of its own is turned into the single track
form by VLC's demux: each EL access unit is appended to the base layer access unit with the same DTS (every EL
NAL unit wrapped in a NAL unit of type 63, the RPU last), so it plays exactly like an STDL file.

- **MP4**: an EL track `dvhe`/`dvh1` at a quarter of the base layer's size next to the HEVC base layer track
  (the EL track gets no stream of its own; its parameter sets are added at IRAP pictures when not in-band).
- **m2ts / ts**: the Dolby Vision video stream descriptor without the base layer (its dependency PID), or
  Ultra HD Blu-ray's HEVC PID 0x1015 next to 0x1011 (also when the PMT spans several packets).
- Tested on an LG OLED (Dolby Vision): two DTDL MP4s, the same as m2ts, and a cut of an Ultra HD Blu-ray
  main movie m2ts (80 Mbps, FEL): all frames composed, pause and seeks.
- Also fixed on the way, in VLC's MP4 demux: with an edit list skipping the composition delay, the first
  pictures of B-frame streams got wrong (even duplicate) presentation times.

## Audio bitstream (passthrough)

Settings → Audio → *Digital audio output (passthrough)* (off by default) sends the audio undecoded, as IEC 61937,
over HDMI, for the formats both the HDMI output and the sink (EDID) accept. VLC 3.0's `android_audiotrack` module
could already do pass-through; what it lacked on these players:

- **TrueHD** was never offered: Android's HDMI device lists no `TRUEHD` encoding on the Amlogic HAL, although the
  sink's EDID has it. libvlcjni now also takes `ENCODING_DOLBY_MAT` and `ENCODING_E_AC3_JOC`, and on an HDMI device
  with IEC 61937 the `MAT` line of `/sys/class/amhdmitx/amhdmitx0/aud_cap` (readable by apps) as TrueHD
  (`vlc/jni-patches/0001`). TrueHD goes out as MAT on 8 channels, 192 kHz (HBR); the MAT framing now places every
  TrueHD frame by its input timing (as FFmpeg's `spdifenc`) instead of 24 fixed slots, which dropped a whole MAT
  frame (20 ms) whenever one frame did not fit.
- **DTS-HD MA / DTS:X** went out on the 2 channel 192 kHz carrier, where most MA tracks do not fit, so `tospdif`
  fell back to the DTS core for good. Now on 8 channels, 192 kHz (HBR, the repetition period counted in IEC 60958
  frames, 32768 byte bursts); DTS core only if the 8 channel IEC 61937 output cannot be created.
- **Sync:** in pass-through `TimeGet` reported no delay, so VLC played the audio ahead by what it buffered. The
  IEC 61937 output now reports its delay like PCM (`--no-audiotrack-passthrough-delay`: the old behaviour).
- **Fallback to PCM after a restart:** AudioFlinger does not give out a direct output just released for ~0.85 s
  (`status -38`), so the DTS packetizer's first restart and track changes fell back to PCM. A pass-through
  output restarted within 1.5 s now retries its primary format every 50 ms first.
- The current output is written to `<app files>/audioout` (`bitstream truehd 192000 8`, `pcm 48000 6`, `off`).

The packers' output was checked byte for byte against FFmpeg's `-f spdif` (DTS-HD MA 5.1, TrueHD 7.1). Tested on
a Dune HD Pro 8K Plus (R22): TrueHD (MAT 8 ch 192 kHz), DTS-HD MA (8 ch 192 kHz), E-AC-3, AC-3, DTS as reported
by the HDMI driver, track changes and seeks. A track change gives ~1.5 s of silence (VLC 3's restart, PCM too).

## Download

Releases: <https://github.com/djnice/vlc-fel-android/releases> (APK, read `README.txt`).

## Requirements

- Amlogic S928X Dune HD or R_volution player with the Dune HD **R22 or R24** Android firmware.
  Tested: Dune HD Pro 8K Plus, firmware `250815_1012_r22`; Dune HD Pro One 8K Plus, firmware
  `260303_1721_r24` and its 2026-08-27 R24 update (one module build for all; no symbol version differences): playback,
  pause / seek, the module installation (R22 with root access off, R24 with it on) and the module loading
  at boot.
- Or an Amlogic S905X4 Dune HD player with the **R24** Android firmware (kernel 5.4.125). Tested: Dune HD Pro
  Vision 4K, firmware `260303_1721_r24` (see [Amlogic S905X4](#amlogic-s905x4-sc2-dune-hd)); R22 not tested.
- Another Amlogic S928X Android firmware (e.g. an Android 14 port with a 5.15 kernel,
  [#9](https://github.com/djnice/vlc-fel-android/issues/9)): the firmware has to load a `dvfel` module built for its
  own kernel from `kernel/` (5.15 `common_drivers`) and let the app use `/dev/dvfel`; VLC FEL then uses that module
  and installs nothing. With Codec2 decoders the EL decoder's double write has to be off while VLC FEL plays
  (`vendor.media.c2.vdec.doublewrite=0`, set by the firmware: an app cannot). Not tested here.
- Profile 7 FEL files: single track (STDL, e.g. MKV remuxes) or dual track / dual PID (DTDL: MP4, m2ts).
- 3D MVC: MKV / `.mk3d`, m2ts with the dependent view PID, `.ssif`; a 3D display (frame packing 1080p24).
  Tested with an Optoma 1080p 3D projector on both players.
- Root access for the one-time module installation (the firmware's `sud`; VLC FEL asks to switch it on for
  the installation and switches it off again).
- USB / internal drives: the player's media index leaves them out, so on Android 11 only an app with "all files
  access" sees their files (the storage permission shows the folders only), and the firmware has no settings
  page for that access. Since v0.2.9 VLC FEL grants it to itself with root at its start (the root access
  switched on for under a second if it is off, then back as it was).

## How the module gets installed

libdvfelplay carries the `dvfel` kernel module. When VLC FEL plays the first profile 7 FEL file and the
module is not loaded (or older):

1. `su` – if the firmware's root access is off (`persist.vendor.root_access=0`), a dialog asks to switch it
   on for the installation ("Install" / "No"); the previous value is restored afterwards. A "No" is
   remembered (the file then plays without the enhancement layer, as profile 8.1).
2. The module is loaded. The firmware kernel only **warns** about symbol CRC mismatches and loads it
   anyway; such warnings go to the log (`adb logcat -s dvfelplay`, `tools/fwcheck.sh`).
3. The module goes to `<FS_PREFIX>/config/dvfel/dvfel.ko` and a boot script to
   `<FS_PREFIX>/config/boot/dvfel.sh`, which the firmware runs as root at every boot (R24: `binit.sh`,
   R22: the `dunehd_init` service script `/system/xbin/dunehd/init`). A newer module is never replaced
   by an older one.

On an S905X4 the same steps install the SC2 build of the module (`kernel/sc2/`) instead.

Not a Dune HD firmware (no `/system/dunehd`, no `/system/xbin/dunehd`): the bundled modules are built for the Dune
HD kernels, so nothing is installed and no root question comes; a `dvfel` module the firmware loaded itself is used,
whatever its version.

libmvc3dplay installs the `mvc3d` module the same way (`config/mvc3d/mvc3d.ko`, `config/boot/mvc3d.sh`) when
the first MVC file is to play in 3D.

## Repository

| Path | Content |
|---|---|
| `kernel/` | `dvfel` kernel module (GPL-2.0+): vfm node between video_composer and video_render, VICP A, EL import, GPU job interface with direct display buffers, lead time (`dvfel_uapi.h`). Builds for the Dune 5.4 GKI kernel, and for a 5.15 Amlogic `common_drivers` kernel (Android 14 ports: EL import included, `vc_path=2` by default on both). |
| `kernel/sc2/` | `dvfel` kernel module for the Amlogic S905X4 (SC2, GPL-2.0+): `dveldec` vframe provider for the Dolby Vision driver, BL/EL pairing by the player's hints (pts + RPU CRC), kprobes on the driver, EL release fences (`dvfel_sc2_uapi.h`). Builds for the Dune 5.4.125 SC2 kernel. |
| `kernel/dune-plugin/` | The Dune HD firmware plugin `s928x_dvfel` (r25): Dune HD's `bin/ctl.sh` (module at boot, libdvfelplay to `config/`) plus, on the S928X, `bin/gpu_irq.sh` (the GPU interrupts off CPU0) and `bin/display_cpus.sh` (SurfaceFlinger and the hardware composer off CPU0), `build-plugin.sh` for the zip. |
| `kernel/vp/` | `dvfel_vp`, the video processor (GPL-2.0+, S928X, Android 5.4 kernels): `dvfel_dtm.c` as a module of its own since 2026.12.20.1 (before, `dvfel` 2026.12.13.1–2026.12.18.x carried it) - dynamic tone mapping of HDR10 / HDR10+ films to SDR or HDR10, Dolby Vision tone mapping after the box's Dolby core (FEL and RPU kept), the scene's colour, the black bars live, an automatic black level. `/dev/dvfel_vp` takes the same commands as `dvfel_uapi.h` describes; it does not load beside a `dvfel` with the video processor built in. |
| `kernel/dune-plugin-vp/` | The Dune HD firmware plugin `s928x_dvfel_vp` (*DV video processor (S928X)*): `dvfel_vp.ko` loaded at boot beside the FEL module, `build-plugin.sh` for the zip. |
| `libdvfelplay/` | The player side as a C library (GPL-2.0+): access unit filter (P7 → P8.1, EL extraction), EL decoder, GPU composer (`felgpu`), BL/EL pairing, vsync-aligned render times, lead time, the S905X4 path (EL pictures to the SC2 module), the bundled modules and their installer. `include/dvfelplay.h` is the API. Builds with NDK r28c. |
| `kernel/mvc3d/` | `mvc3d` kernel module (GPL-2.0+): vfm node between video_composer and video_render that replaces the frames by user space's frame packed pictures (`mvc3d_uapi.h`), lead time, and the HDMI frame packing probes for the stock hdmitx21 (R22 and R24). |
| `libmvc3dplay/` | 3D MVC, player side (GPL-2.0+): the library in the player, `mvc3dhelper` (static aarch64: edge264-mvc decoding, frame packing), the bundled module and its installer, `edge264/` (edge264-mvc at `5757e71` + the picture tag patch). `include/mvc3dplay.h` is the API. |
| `vlc/patches/` | Patches for VLC 3.0.x (`84177b2273`, as libvlcjni-3.x `0b8dc65` takes it): 0001 Dolby Vision decoder + FEL composition, 0002 vsync-aligned render times, 0003 lead time, 0004 pictures released ahead of their time, 0005 module installation, 0006 3D MVC, 0007 3D MVC lead time, 0008 3D MVC module installation, 0009 3D MVC from m2ts / `.ssif` (ts demux, h264 packetizer), 0010 Dolby Vision dual track / dual PID merging (mp4 and ts demux, MP4 presentation time fix), 0011 the demo mode option, 0012 subtitles drawn at the display's size, 0013 pictures released at their time before the subtitles (no dropped frames at subtitle changes), 0014 the live level 1 / level 5 of the RPUs for a player's information panel (a file in the app's files dir, only while asked for), 0015 Dolby Vision pictures released 140 ms ahead up to 30 fps, 0016 those levels in time with the picture on the screen, 0017 a disabled track plays when no track of its kind is enabled (Matroska FlagEnabled 0, MP4 tkhd), 0018 HDMI pass-through of DTS-HD MA (HBR) and TrueHD (MAT by input timing), in sync, 0019 a pass-through output restarted at once retries the one just released, 0020 no base layer picture let go ahead of its dual PID enhancement layer (a use after free in the ts merge), 0021 slave ES (external subtitle and audio files) keep the demuxer's program (a TS or Blu-ray source no longer goes black when one is added), 0022 their timestamps put on that program's (external subtitles shown, and in time, on TS and Blu-ray), 0023 TrueHD passed to the audio HAL as it is (option `--audiotrack-truehd-raw`, off by default), 0024–0028 fixes from VLC 3.0.x (DynamicsProcessing failures non-fatal, Matroska infinite elements in a finite parent, converter payload size, Ogg 128-packet overflow, libsmb2 6.3.1), 0029 the Dolby Vision decoder told the stream's profile (Codec2 decoders), 0030 the Dolby Vision decoder told the stream's frame rate, 0031 VC-1 frames that carry their start code not given another one, 0032 every video decoder told the frame rate (`--mediacodec-fps` lets a player set its own), 0033 a `.ssif` dependent view access unit split across two extents kept whole, 0034 3D MVC with the hardware MVC decoder (libmvc3dplay `mvc3d_hw`, `--mediacodec-mvc-hw`), 0035 a `native` audio output device: mono / stereo PCM at the track's own sample rate (32 / 44.1 / 96 / 192 kHz) on Dune HD boxes whose firmware sends it to HDMI as it is (not used by the VLC FEL app yet), 0036 DSD and DST audio (DSF / DSDIFF) decoded by libavcodec, 0037 DSD to 88.2 / 96 kHz PCM, low-passed, +6 dB, 0038 HDR10+ as Dolby Vision profile 8.1 (option `--mediacodec-dovi-hdr10plus`, libdvfelplay `DVFP_MODE_HDR10PLUS`), 0039 AV1 with the hardware decoder (`video/av01`), 0040 a hybrid stream (Dolby Vision RPU + HDR10+) to the Dolby Vision decoder without its HDR10+ SEI (option `--mediacodec-dovi-no-hdr10plus`, for displays that take HDR10+ first), 0041 no delay reported for the `native` device's direct track (no silence inserted at a track's start or after a seek), 0042–0054 frame-exact stepping and precise seeks: 0042 a precise seek shows the target's picture (video preroll), 0043 a picture released far too early is shown at once with a time, 0044 a seek ends the next-frame mode, 0045 mediacodec's first picture after a preroll is forced (the core compared the Dolby Vision lead-shifted date), 0046 paused, a picture arriving during the buffering does not flush the one shown, 0047 Blu-ray (libbluray): a precise seek prerolls to its time, 0048 ts: a precise seek by time also without fast seek (SMB / HTTP), 0049 ts: a precise seek reads from 3 s before its time, 0050 the buffering's end told after the decoders' first picture, 0051 ts: the time search of a precise seek reads PCR and video DTS, 0052 debug messages of a precise seek's preroll (verbose only), 0053 Blu-ray: a precise seek from 3 s before its time, 0054 the video preroll by the pictures' own time (`decoder_t.i_picture_date_lead`), 0055 every picture of a direct rendering decoder released ahead of its time as Dolby Vision ones, for a time snapped between the vsyncs (option `--mediacodec-release-ahead`, on; no picture lost at subtitle changes), 0056 the release-ahead time by the decoder's own output rate (interlaced streams, deinterlaced to twice their rate: 40 / 80 ms), 0057 the pictures a decoder gives after a flush from before it dropped (a chapter jump on the Dolby Vision decoder), 0058 TagLib does not open a film (Matroska, MP4, TS, disc images) a second time (one SMB login less at each start); 0059 is left out; 0060–0067 see v0.2.23-poc under [Changes](#changes); 0068 DVD menus with decoders of their own (`--dvdnav-menu-codec`, off by default), 0069 a Blu-ray TrueHD track's AC-3 core passed on (`--truehd-ac3-core`, off by default), 0070 the audio clock rebased when the AudioTrack's position runs ahead again after a reset (sound ahead of the picture after a long pause); 0071–0073, 0078, 0079 see v0.2.26-poc, 0080 and 0084–0087 the entry above it under [Changes](#changes); 0081–0083 and 0088–0094 the CineFuze 2.0 entry there; 0074–0077 are not used (CineFuze 2.0's notes name 0088–0090 0074–0076, 0091 0088, 0092 0077, 0093 0089 and 0094 0090: the numbers they had before their place in the series was fixed). |
| `vlc/jni-patches/` | Patches for libvlcjni-3.x's Java side (`0b8dc65`): 0001 TrueHD / E-AC-3 JOC pass-through detection (Android's MAT and JOC encodings, the Amlogic HDMI sink's `aud_cap`), 0002 `MediaPlayer.nextFrame()` (libvlc_media_player_next_frame, frame by frame), 0003 events dispatched without the MediaPlayer's monitor (a start with pass-through sound could hang for good). |
| `vlc/android-patches/` | Patches for the vlc-android app (`fc5fa1f`): 0001 the player menu's *Dolby Vision demo* switch, 0002 "all files access" with root on Dune / R_volution players (their USB / internal drives' files), 0003 the HDMI rate set back when the Dune auto frame rate left the desktop's, 0004 the S928X 3D MVC decoder setting. |
| `vlc/build-in-docker.sh` | The APK build (vlc-android `fc5fa1f`, libvlcjni-3.x, armeabi-v7a) in VideoLAN's docker image; package `org.videolan.vlc.fel`, name "VLC FEL". |
| `tools/` | `kbuild.sh` (module build with the firmware's CRCs), `kbuild-sc2.sh` (the same for the S905X4 5.4.125 kernel), `modver.py` (CRC database/symvers from firmware modules), `fwcheck.sh` (does a build fit a player? trial load over adb), `sync.sh` (maintainer: copies the working sources here), `tests/` (cadence and pause/seek measurements, the stop / start / seek stress test `stopstart.sh`, over adb). |
| `docs/NOTES.md` | Technical notes and pitfalls of this firmware, the lead time, VLC. |

## Building (outline)

1. Module: `tools/kbuild.sh kernel/` – clang 11.0.1 (`LLVM=1`, as the firmware kernel), a kernel tree
   configured like the firmware, the Amlogic media headers matching the firmware's structures, and the
   firmware's symbol CRCs (`modver.py db/symvers` from its vendor modules and `aml_media.ko`).
   S905X4: `tools/kbuild-sc2.sh kernel/sc2` – the same compiler, a 5.4.125 Amlogic kernel tree configured
   like the S905X4 firmware (its Amlogic structures checked against the firmware's `aml_media.ko`) and the
   CRCs of its modules.
2. Library: `DVFEL_KO=kernel/dvfel.ko DVFEL_KO_SC2=kernel/sc2/dvfel.ko libdvfelplay/build.sh` – NDK r28c,
   libdovi (`LIBDOVI_DIR`, built for arm-linux-androideabi with cargo-c), API 26, armeabi-v7a (the players'
   userspace is 32-bit); `DVFEL_KO_SC2` is optional.
3. 3D MVC: `tools/kbuild.sh kernel/mvc3d`, `libmvc3dplay/edge264/build.sh`, `libmvc3dplay/build.sh`
   (NDK r28c for the library, a static capable aarch64 gcc for the helper).
4. VLC: `docker run -v vlcfel:/work -v $PWD:/src:ro -e PATCHES=/src/vlc/patches
   -e APATCHES=/src/vlc/android-patches -e JPATCHES=/src/vlc/jni-patches
   -e DVFELPLAY_SO=/src/libdvfelplay.so -e MVC3D_DIR=/src registry.videolan.org/vlc-debian-android-3.0:20260701183656
   bash /src/vlc/build-in-docker.sh` (copy `libdvfelplay.so`, `libmvc3dplay.so` and `libmvc3dhelper.so` to
   the repository root first; VLC's contribs are built from source the first time, which takes long), then
   sign the APK with your own key.

## Use / switches

- Plays like VLC; profile 7 FEL files (single or dual track) are composed, MEL and profile 7 without EL play as profile 8.1,
  other Dolby Vision profiles through the Dolby Vision decoder. VLC option `--no-mediacodec-dovi-fel`
  (Settings → Advanced → Custom libVLC options) turns FEL composition off. Since v0.2.22, there as well:
  `--mediacodec-dovi-hdr10plus` (HDR10+ films to the Dolby Vision decoder as profile 8.1, off by default),
  `--no-mediacodec-release-ahead` (pictures other than Dolby Vision / 3D MVC ones released at their time, as
  before v0.2.22).
- Test switches (`adb shell setprop`, read by libdvfelplay): `debug.dvfp.lead_ms` (lead time, 0: off),
  `debug.dvfp.profile` (2: GPU frame times and the release lead to the log every 5 s), `debug.dvfp.dither`
  (0 round, 1 dither, 2 half), `debug.dvfp.demo` (1: demo mode, like the menu switch), `debug.dvfp.rgb10`
  (0: the composer's former RGBA8 path; read at a playback's start).
- Kernel statistics: `adb shell cat /sys/kernel/debug/dvfel/stats` (root): display cadence, `vsync:`,
  `av: shown minus due vsync`; 3D MVC: `/sys/kernel/debug/mvc3d/stats` (jobs, frame packing state),
  `adb logcat -s mvc3dplay` (helper statistics every 10 s).

## Status / known limits

- Dual layer: MP4 (non-fragmented) and m2ts / ts; not from Blu-ray ISO images / folders (libbluray), not from
  fragmented MP4 or MKV with the EL in a second track.
- Proof of concept: three models (two S928X, one S905X4), four firmware builds tested. 4K 50/60p FEL is too
  heavy on the S928X (GPU time); on the S905X4 it is not tested.
- 32-bit (armeabi-v7a) only, like the players' userspace.
- The Dune auto frame rate does not switch back after stop until you return to the Dune home screen.
- After a seek, 1–2 frames may be shown with the RPU mapping only (no EL residual), and the first frames
  after a seek may be a vsync late while the chain fills.
- Subtitles and the OSD are VLC's as usual; Dolby Vision itself is shown by the player's DV core.
- 3D MVC: the GUI (VLC's controls, subtitles) shows in the left view only (the mvc3d module can put a player's GUI
  into both views, on the S928X since 2026.11.24.2 and on the S905X4 since 2026.11.26.4-sc2; VLC FEL does not ask for it yet); Blu-ray ISO images / folders play
  in 2D; frame packing only on the tested firmware builds (elsewhere: 2D); 1080p and 720p MVC only. After a
  seek into an open GOP (Blu-ray discs), up to ~1 s may show the base view twice (2D) until the next key
  picture. Some projectors drop the HDMI connection when switching from a 2160p desktop to frame packing,
  which stops playback: use a 1080p desktop then.

## Changes

- **In the source: [CineFuze 2.0.2](https://github.com/djnice/cinefuze/releases/tag/v2.0.2)** (its libVLC is 2.0.1's with
  VLC 0098; its libdvfelplay `2026.12.24.1` bundles `dvfel 2026.12.20.1` and `dvfel_vp 2026.12.24.1`):
  - `dvfel_vp 2026.12.24.1`, Dolby Vision tone mapping: the Dolby core's signal is full range, the module took it as
    limited - black was raised, what is darker than 0.1 nit was lost in it, and the peak stayed under the one asked for
    (535 nits for 800). HDR10 output: the film's MaxFALL is sent with the MaxCLL.
  - libdvfelplay: `dvfel_vp` installed before the root access goes back off (r24 and older firmware); a declined module is
    not left for the next start, one allowed over an older version holds after a boot.
  - 0098: the subpictures are drawn by a thread of their own, no picture waits for a subtitle's change - up to 24 pictures
    were lost in 40 s of a FEL film with PGS subtitles on a Zidoo, none or one now.
- **In the source: [CineFuze 2.0.1](https://github.com/djnice/cinefuze/releases/tag/v2.0.1)** (its libVLC is 2.0's with VLC
  0095–0097; its libdvfelplay `2026.12.23.1` bundles the same kernel modules):
  - libdvfelplay on Zidoo firmwares: a FEL picture is no longer released right when the display takes them - about one
    start or seek in ten lost a few pictures a second at 24 Hz until the next seek.
  - 0095: a decoder's picture of before a flush does not end the wait of a seek, so the clock starts with the new pictures.
  - 0096, Android: a seek's first picture is shown at once, not released for a date of the old clock.
  - 0097, live HLS: a playlist that goes on after a gap (a server or network outage) no longer ends the application.
- **In the source: CineFuze 2.0** (its libVLC is built from exactly VLC 0001–0058, 0060–0073, 0078–0094 and
  libvlcjni 0001–0003; its libdvfelplay `2026.12.20.1` bundles `dvfel 2026.12.20.1` and `dvfel_vp 2026.12.20.1`):
  - **The video processor as a kernel module of its own** (`kernel/vp/`, `dvfel_vp`): loaded beside the FEL module -
    the Dune HD r25 firmware's own, of any version - so it is updated on its own and a fault in it cannot take
    Dolby Vision FEL down. `dvfel 2026.12.20.1` is FEL only (the same FEL code as `2026.12.10.1`). libdvfelplay asks once,
    at a FEL film's start, whether it may load `dvfel_vp` (root access on for a moment); on r25 until the next boot (the
    player loads it again at its start), on R24 / R22 installed with a boot script. New Dune HD plugin `s928x_dvfel_vp`.
  - Dolby Vision tone mapping to SDR or HDR10 keeping the FEL and the RPU: the Dolby core's own target raised by the
    player, `dvfel_vp`'s curve inside its output (SDR white: the core's 100 nits).
  - libdvfelplay: Dolby Vision FEL on Zidoo firmwares (their `aml_dvfel` module, without root).
  - 0081–0083: `chanlevels`, each decoded channel's level for a player's speaker panel, a pass-through's too, and where
    an Atmos pass-through's objects are.
  - 0088–0090: Zidoo FEL - a flush restarts the decoder where libdvfelplay asks for it, FEL composed before the
    decoder's output released at most 40 ms ahead, a picture still in time for its display not dropped.
  - 0091: libsmb2's AES with the key schedule kept and the ARMv8 AES instructions (a share that signs, Windows 11).
  - 0092: AV1 Dolby Vision (profile 10) with the AV1 Dolby Vision decoder (option `--mediacodec-dovi-av1`).
  - 0093: VC-1 released 40 ms ahead when the app names no lead.
  - 0094: an AV1 Dolby Vision stream without its HDR10+ metadata for the Dolby Vision decoder.
- **In the source, not in a VLC FEL release yet** (the libVLC of [CineFuze 1.9.9](https://github.com/djnice/cinefuze/releases/tag/v1.9.9)
  is built from exactly these patches: VLC 0001–0058, 0060–0073, 0078–0080, 0084–0087 and libvlcjni 0001–0003):
  - 0080, dual-track Dolby Vision MP4: an enhancement layer chunk ahead of the stream is peeked, not seeked to (with 0079
    alone the seek back read the whole buffer again at each chunk).
  - 0084, SMB: no crash when the server cannot be reached (a NAS that is off).
  - 0085: how far ahead of their time pictures are released is an option (`--mediacodec-release-lead`, ms; 0: as before).
  - 0086, VC-1 / WMV9: a stream's skipped pictures, which the decoder does not give out, leave no times behind - every
    later picture was dated too early and some were dropped.
  - 0087, VC-1 with pts (a Blu-ray's m2ts): its pictures are dated by their own pts, in order, the skipped ones left out -
    Amlogic's OMX VC-1 decoder (S905X4, Android 11) gave them out of order and made some up: 2-4 pictures a second were
    "too late" and dropped from a 1080p VC-1 disc, while the same film as an MKV played evenly.
  - libvlcjni 0003: native events are dispatched without the MediaPlayer's monitor - the audio output's start could wait
    for a thread that waited for it.
- **v0.2.26-poc** (VLC patches 0071–0073, 0078, 0079; libdvfelplay `2026.12.08.1` with the S928X module
  `dvfel 2026.12.06.1`, the S905X4 modules, libmvc3dplay and the app patches unchanged):
  - **Dual-track Dolby Vision MP4 over the network** (0079, [cinefuze#188](https://github.com/djnice/cinefuze/issues/188)):
    the enhancement layer track is read a chunk at a time instead of one sample per picture. Each picture's jump to
    the EL and back made VLC read its stream buffer again: over a share or HTTP the input ran at several times the
    film's bitrate, and the playback buffered after seeks.
  - **1080i VC-1 / MPEG-2 on Amlogic Codec2 decoders** (0078, [cinefuze#179](https://github.com/djnice/cinefuze/issues/179)):
    a decoder that gives a frame's two fields as two pictures (Android 12+ firmwares such as Homatics') had half of
    them dropped; the second field now gets the first one's time plus the field.
  - 0071: a Blu-ray folder on a network share read through VLC's own access. 0072 (Android before 7) and 0073 (an
    app's forced-captions flag file) are not used by this app.
  - The `dvfel 2026.12.10.1` source in `kernel/` (#9) is **not** in this build yet: it comes with the next libdvfelplay.
- **v0.2.25-poc** (libdvfelplay `2026.12.08.1` with the S928X module `dvfel 2026.12.06.1`, VLC patches 0068–0070;
  the S905X4 modules, libmvc3dplay and the app patches unchanged):
  - **S928X: the module `2026.12.06.1`**, as in the Dune HD plugin `2026.12.06.1-0.2.24`: no FEL hitch about every
    40 s on firmware 261128. On R22 / R24 VLC FEL installs it at the first FEL film (root question); on r25 the
    firmware's plugin keeps providing the module.
  - **FEL kept after a seek, chapter skip or a start in the middle.** When the decoder dropped more pictures before
    the target than libdvfelplay looked ahead (64 pending EL packets), the frames could miss their EL for the rest
    of the playback (base layer only). A frame that matches none of them three times in a row is now searched for
    in all pending packets. Found with a UHD disc image resumed in the middle of the film.
  - **Other S928X Android firmwares** ([#9](https://github.com/djnice/vlc-fel-android/issues/9)): the module builds
    for a 5.15 `common_drivers` kernel with the EL import, routes `video_composer.0` by default (`vc_path=2`) and logs
    an EL frame it refuses; libdvfelplay takes the OMX EL decoder or else Codec2's `c2.amlogic.hevc.decoder`, and on
    a firmware that is not Dune HD's it uses the module the firmware loaded and offers no installation. Thanks to
    serg7461 for the patch and the Codec2 details.
  - **Sound ahead of the picture after a long pause** (VLC patch 0070): on an Amlogic box the AudioTrack's position
    can count on through a pause; after the resume the sound then played ~2 s ahead until the playback stopped. The
    position is now rebased when it runs ahead again.
  - VLC patches 0068 (`--dvdnav-menu-codec`) and 0069 (`--truehd-ac3-core`) add options that are off by default
    and not used by this app.
- **Dune HD plugin `2026.12.06.1-0.2.24`** (no new APK; new S928X module `dvfel 2026.12.06.1`, libdvfelplay
  unchanged): **the hitch about every 40 s in FEL films on firmware 261128 (S928X) fixed.** dvfel gives each frame
  the vsync it is due in from the moment it takes it from the video composer and from the frames' times; when these
  differed by a vsync it trusted the times only 16 frames in a row. With `dovi.ko` 2.6 the composer often hands the
  frames over 9–10 ms after the vsync for dozens of frames, so one vsync got no new frame and a later one two. Now a
  frame taken late in the period always goes by the times; one taken right after the vsync keeps its vsync. 12-minute
  profile 7 FEL runs on firmware 261128: 18 such hitches before, 0 now; on the older 261101 none either.
- **Dune HD plugin `2026.12.02.2-0.2.24`** (no new APK; modules and libdvfelplay unchanged): **the occasional
  dropped frame in FEL films on firmware 261128 (S928X) fixed.** With `2026.12.02.1` a single frame could still be
  lost now and then (about one every 4–8 s; not in every playback). With `dovi.ko` 2.6 the vsync interrupt keeps CPU0
  busy for 6–17 ms at every vsync; a hardware composer thread waiting on CPU0 handed the next video frame to the
  video composer late, and SurfaceFlinger skipped a frame. The plugin now also keeps every SurfaceFlinger and
  hardware composer thread off CPU0 (`bin/display_cpus.sh`, S928X only): 0 frames lost in 44 s FEL runs, before 3–28.
- **Dune HD plugin `2026.12.02.1-0.2.24`** (no new APK; modules and libdvfelplay `2026.11.17.1` as in 0.2.22):
  **FEL stutter on the Dune HD firmware `261128_0347_r25` (S928X) fixed.** That firmware brings `dovi.ko` 2.6,
  whose Dolby Vision control path runs in the vsync interrupt on CPU0 for up to ~5 ms on some frames; the GPU's
  interrupts were on CPU0 too, so the FEL composition lost 4–6 ms per frame (p95 ~39–43 ms for a 41.7 ms 24p frame
  with the firmware's built-in plugin). The plugin now moves the GPU interrupts to CPU1 at every start (S928X only):
  p95 ~28–30 ms again with this libdvfelplay. The interrupt move is system-wide, so VLC FEL on firmware 261128
  should gain the same with the plugin installed (measured with the Dune HD player only).
- **v0.2.24-poc** (mvc3d `2026.11.26.4-sc2` (S905X4) in libmvc3dplay; libVLC, libdvfelplay, the dvfel modules, the
  S928X mvc3d and the app patches unchanged): on the S905X4, a seek or chapter change in 3D no longer makes the
  firmware's Auto HDR set the HDMI mode again (the module reads back the colour format it expects while frame
  packing forces 8 bit 4:4:4); 3D works when the box was started before the TV; the module puts a player's GUI into
  both views on request, as on the S928X. New **Dune HD plugin `mvc3d 2026.11.26.1-0.2.24`** with this module.
- **v0.2.23-poc** (mvc3d `2026.11.24.2` (S928X), libmvc3dplay `2026.11.24.2`, VLC patches 0060–0067; libdvfelplay,
  the dvfel modules, the S905X4 mvc3d and the app patches unchanged): libVLC with VLC patches 0060–0067
  (`3.0.24-101-gd9645d814c`): HDR10+ on every picture for files that send it sparsely (0060), DTS-HD / DTS:X from
  MP4 as bitstream (0061), Blu-ray menu highlights redrawn (0062), libbluray 1.5.0 with SamuriHL's fixes (0063),
  exact fast seeks in TS / m2ts (0065); 0064, 0066 and 0067 are not used by this app. The mvc3d module can put a player's GUI
  into both views of frame packing (`gui2` on `/dev/mvc3dhw`). New **Dune HD plugin
  `mvc3d 2026.11.24.2-0.2.23`** with this module.
- **v0.2.22-poc** (libdvfelplay `2026.11.17.1`, VLC patches 0035–0058, libvlcjni patch 0002; the kernel modules,
  libmvc3dplay and the app patches unchanged): **S928X: FEL composition ~22% faster, bit for bit the same
  picture.** The GPU composer imports the frame buffers as `RGB10_A2` (their pixel word is `ABGR2101010`), so the
  separate EL unpack passes are gone: on a Dune HD Pro 8K Plus with a 4K profile 7 FEL film the GPU time per
  frame went from ~35 to ~27 ms on average (p95 ~38 → ~29 ms), and frames over one 24p frame time (41.7 ms) from 18
  to 1 per 90 s. Every mode composes the same picture as before, checked frame by frame with `tools/felbench`
  (reference frames and frames dumped during playback). If the driver refuses the 10-bit import, the library goes
  on with the former RGBA8 path; `debug.dvfp.rgb10` 0 forces that path. The Dune HD player gets the same library
  with the **Dune HD plugin `2026.11.17.1-0.2.22`**. The libVLC has VLC patches 0042–0058
  (`3.0.24-93-g0cb8157d28`): **precise seeks show their target's picture** (VLC seeks precisely unless *Always
  fast seek* is on; 0042–0054); **no picture lost at subtitle changes** in 4K SDR / HDR10 films: every picture is
  now released ahead of its time like the Dolby Vision ones (0055, `--no-mediacodec-release-ahead` turns it off);
  **interlaced streams without drops** (0056); **no lost pictures after a chapter jump** on the Dolby Vision
  decoder (0057); one SMB connection less at each start (0058, TagLib no longer reopens the film). Also new:
  DSD / DST audio (DSF / DSDIFF, as 88.2 / 96 kHz PCM; 0036, 0037), AV1 with the hardware decoder (0039),
  HDR10+ films as Dolby Vision profile 8.1 (0038, `--mediacodec-dovi-hdr10plus`, off by default; libdvfelplay
  `2026.11.10.1`'s `DVFP_MODE_HDR10PLUS`, the RPU made from each frame's HDR10+ metadata), hybrid Dolby Vision +
  HDR10+ streams without their HDR10+ SEI (0040, `--mediacodec-dovi-no-hdr10plus`). 0035 and 0041 (the `native`
  audio output device) and libvlcjni 0002 (`nextFrame()`) are not used by this app.
- **v0.2.21-poc** (mvc3d `2026.11.06.1` (S928X) and `2026.11.06.8-sc2` (S905X4), libmvc3dplay `2026.11.06.5`, VLC
  patch 0034, app patch 0004; libdvfelplay and the `dvfel` modules unchanged): **a 3D MVC decoder setting on the
  S928X** (Settings → Video → *3D MVC: hardware decoder*, off by default: the software decoder as before), **3D MVC
  on the S905X4** with the hardware decoder (no setting, no software decoder there; its DMA bug worked around in the
  module). New Dune HD plugin `mvc3d` (the module at boot, no root question). With the hardware decoder, frame
  packing starts about 8 s after the picture.
- **v0.2.20-poc** (VLC patch 0033; libdvfelplay, the kernel modules, libmvc3dplay and the app patches unchanged):
  **3D MVC from `.ssif`: no more right eye glitches.** A Blu-ray 3D `.ssif` interleaves the dependent (right) view
  and the base view in extents. VLC's ts demux took the right view's access unit in progress as complete when the
  next base view access unit started, but an extent can end inside an access unit: on Dune HD's BD3D_DEMO disc 19
  of 4899 right view access units (about one every 9.5 s) are split that way, and the right eye showed a blocky
  picture each time. Such an access unit is now kept whole until it really ends, that is until a packet padded by
  its adaptation field (0033). The decoder (edge264-mvc) decodes the whole disc correctly; only the demux was at
  fault. MKV / `.mk3d` and m2ts files with the dependent view PID were not affected.
- **v0.2.19-poc** (VLC patches 0023–0032; libdvfelplay, the kernel modules, the app patches and 3D MVC unchanged):
  **VC-1 Blu-ray remuxes without noise, the frame rate from the start.** A VC-1 film in Matroska (a Blu-ray remux)
  keeps its start codes in the frames; VLC added another one to each, and Amlogic's decoder showed noise and green
  blocks (0031). Every video decoder now gets the stream's frame rate (0030, 0032): without it Amlogic's decoder
  guessed one, and the automatic frame rate switched the display twice at the start of a film without timing in its
  stream (a 23.976 fps film to 24 Hz first; an iPhone 60 fps Dolby Vision video to 24 Hz on S905X4). The Dolby Vision
  decoder also gets the stream's profile (0029, Codec2 decoders of Android 12+). An option passes TrueHD to the audio
  HAL as it is (0023, `--audiotrack-truehd-raw`, off by default), and five fixes from VLC 3.0.x (0024–0028).
- **v0.2.18-poc** (VLC patches 0021 and 0022; libdvfelplay, the kernel modules, the app patches and 3D MVC
  unchanged): **external subtitles on TS and Blu-ray** ([#3](https://github.com/djnice/vlc-fel-android/issues/3)).
  An `.srt` (or an external audio file) added to a TS file or a Blu-ray folder, at the start or during playback,
  got a program 0 of its own that took the selection from the disc's program: the picture went black and the
  position ran ahead. It now joins the disc's program (0021). And its timestamps, counted from 0, are put on the
  program's own (0022): before, the subtitles never showed where the stream's timestamps do not start near 0 (a
  Blu-ray clip from 4200 s), and came early on other TS files. MKV, MP4 and the other single-program files are not
  changed.
- **v0.2.17-poc** (libdvfelplay `2026.10.31.1`, kernel module `dvfel 2026.10.31.1` (S905X4); the S928X module,
  the VLC and app patches and 3D MVC unchanged): **S905X4: no green or wrong picture at the start of a FEL
  playback.** The start of a FEL playback stays black until the EL comes steadily, but the video driver applies a
  mute one vsync after it is asked for. So the first picture without its EL, where the mute began, was on the screen
  for a vsync or two: green, or other wrong colours. It was hidden when the TV changed mode at the start, e.g. with
  frame rate matching. The mute now begins at the first base layer access unit, before any picture is decoded, and
  ends at most 10 s later even when no picture reaches the Dolby Vision driver.
- **v0.2.16-poc** (libdvfelplay `2026.10.30.1`; the kernel modules, the VLC and app patches and 3D MVC unchanged):
  **no more Dolby Vision stutter for a whole playback.** At some starts every 3rd–4th frame was lost until the end
  of the playback (about 15 of 24 frames per second); a restart cleared it. Profile 8, MEL and FEL alike. Every
  picture's display time is snapped to a vsync; the phase of the desired times to the vsync grid is random per
  start, and when it fell at the border between two vsync slots, the ~1 ms timestamp jitter of the file put frame
  after frame now in one slot, now in the other, so two frames shared a vsync. Near the border a frame now keeps
  the previous frame's cadence. The Dune HD player times its Dolby Vision pictures with the same library: on
  Dune HD r25 install the **Dune HD plugin `2026.10.30.1-0.2.16`**.
- **v0.2.15-poc** (libdvfelplay `2026.10.29.2`, kernel module `dvfel 2026.10.29.2` (S928X); the S905X4 module,
  the VLC and app patches and 3D MVC unchanged): **S928X: FEL could be lost for a whole playback after a quick
  compositor change.** When one FEL playback followed another within a second or two (a Blu-ray disc handed over
  from the Dune HD menu player to another player, or a quick restart), the module waited for its queues to empty
  before it reallocated the buffers of the former compositor, while every frame passed through into those queues
  (the 125 ms lead keeps 1–3 there): they never emptied, and the whole film played without the enhancement layer
  (also no demo mode). Now only the queued frames of its own buffers count. The demo mode also no longer shows
  for a second at a start when the previous playback ended with it on. On Dune HD r25 the firmware's module is
  used: update it with the **Dune HD plugin `2026.10.29.2-0.2.15`**.
- **v0.2.14-poc** (libdvfelplay `2026.10.29.1`, kernel module `dvfel 2026.10.29.1` (S905X4); the S928X module,
  the VLC and app patches and 3D MVC unchanged): **S905X4: no green picture at the start of a FEL playback, also
  after the first EL picture.** 0.2.13 unmuted the video at the first frame paired with its EL, but the EL
  decoder then pauses once more (its resolution change), and 1–2 s of frames without the EL still showed green
  (reported by Dune HD with their `fel_test.mp4`). The module now keeps the video muted until 6 frames in a row
  had their EL, and mutes it again if one is missing within the first 48 (at most 10 s in all). Seeks and pause
  are unchanged.
- **v0.2.13-poc** (libdvfelplay `2026.10.28.4`, kernel module `dvfel 2026.10.28.4` (S905X4); the S928X module,
  the VLC and app patches and 3D MVC unchanged): **S905X4: no green picture at the start of a FEL playback.** The
  player's first base layer frames come 0.3–4 s before the EL decoder's first picture, and the Dolby Vision core
  showed those FEL frames without their EL as a green picture. The module now keeps the video muted from the
  start of a playback until its first frame paired with its EL (at most 8 s); the end of a playback (or unloading
  the module) always unmutes. Seeks and pause are unchanged. Also with HDR10, SDR and Dolby Vision output.
- **v0.2.12-poc** (libdvfelplay `2026.10.28.3`, kernel module `dvfel 2026.10.28.3` (S905X4); the S928X module,
  the VLC and app patches and 3D MVC unchanged): **S905X4: FEL with the stock Dune firmware (R24, r25).** The
  Dolby Vision driver of the stock firmware lacks four FEL fixes (see
  [Amlogic S905X4](#amlogic-s905x4-sc2-dune-hd)); the module now applies them at run time. Without them the EL
  decoder ran out of buffers after a few pictures and the EL was missing (black, green or distorted picture).
  0.2.10–0.2.11 were tested on a unit that ran our own patched driver, which hid this. Tested on r25
  (`261021_0117`); the module binary interface needed no change for r25.
- **v0.2.11-poc** (libdvfelplay `2026.10.28.2`, kernel module `dvfel 2026.10.28.2` (S905X4); the S928X module,
  the VLC and app patches and 3D MVC unchanged): **S905X4: no green picture / missing EL after the player was
  killed** (force-stop, crash). When the player process died during FEL playback, the release fences of the EL
  pictures still on display were signalled only a second later (never when the next playback started within
  that second); by then the media codec service had torn the EL decoder down and kept 9 of its buffers (~28 MB)
  for good. After a few such stops the codec memory ran out, the EL decoder got no buffers, and FEL files showed
  a green picture (an empty EL) or no EL at all, until a reboot. The fences are now signalled at the end of the
  playback (the memory stays referenced until the display gives the picture back), and pictures an earlier
  playback left with the display go back after a second in any case. Each playback writes a summary line to
  the kernel log (`dvfel: session N: …`) and libdvfelplay a line every 5 s (`SC2 5 s: …`) for reports.
  With it the Dune HD plugin `dune_plugin_s928x_dvfel-2026.10.28.1-0.2.11.zip` (this libdvfelplay for the r25
  firmware; the module stays `dvfel 2026.10.23.3`).
- **Dune HD plugin `2026.10.25.1-0.2.10`** (libdvfelplay only; the module stays `dvfel 2026.10.23.3`): the
  firmware's copy of libdvfelplay is the one of v0.2.10-poc (`2026.10.25.2`), as the plugin
  `dune_plugin_s928x_dvfel-2026.10.25.1-0.2.10.zip`. Playback on the S928X as with the plugin before; restart the
  player after the installation (the library changed).
- **v0.2.10-poc** (libdvfelplay `2026.10.25.2`, kernel modules `dvfel 2026.10.23.3` (S928X) and `dvfel
  2026.10.25.4` (S905X4, new), VLC patch 0020, app patch 0001; 3D MVC unchanged): **Amlogic S905X4 Dune HD
  players** – profile 7 FEL composed by the SoC's Dolby Vision core, the EL decoded by VLC FEL and handed to
  the driver by the new SC2 module, see [Amlogic S905X4](#amlogic-s905x4-sc2-dune-hd); the demo mode's menu
  item says *not available* there. On the S928X the bundled module is now `2026.10.23.3`, the one of the Dune HD
  plugin below (its fixes are for the firmware's own player; VLC FEL plays as with `2026.10.15.1`), and on the
  Dune HD r25 firmware, which brings the module itself, the firmware's module is used: VLC FEL installs nothing
  there (the firmware unloads any other module version at every boot; with the newer bundled module VLC FEL
  would otherwise ask for root at every start). **Dual PID m2ts: no FEL drop outs** (VLC patch 0020, by
  @a1d4r): the ts demux let a base layer picture go on before its enhancement layer had come (a use after free in
  the merge, after an EL PES with no length), so now and then a picture played without its EL and RPU.
- **Dune HD plugin `dvfel 2026.10.23.3`** (kernel module only; the apps unchanged, their bundled module stays
  `2026.10.15.1`): for the Dune HD firmware that brings the module itself (r25), as the plugin
  `dune_plugin_s928x_dvfel-2026.10.23.3-0.2.10.zip`. In **Blu-ray menu mode** FEL is composed from the start of the
  main movie and after seeks: the player keeps one video composer session across the titles, so the compositor
  connected while the composer already played to the display and dvfel never got into the path (0 frames
  composed); dvfel now joins the running path. **No stutter in a MEL / SDR title after a FEL one** (e.g. a 4K
  59.94p MEL film after a FEL intro): dvfel stayed in the path without a compositor, copied every frame through
  VICP (~25 ms per 2160p frame, ~40% of the frames dropped) and, passed through, put them out in pairs; it now
  leaves the running path when the compositor is gone, so such titles play as without dvfel.
- **v0.2.9-poc** (app patch 0002; modules, libdvfelplay and the VLC patches unchanged): the **files of USB /
  internal drives** show (users' report: folders only). The player's media index leaves its drives out, and on
  Android 11 an app without "all files access" sees only indexed files there; the firmware has no page to allow
  it. VLC FEL now grants it to itself with root at its start: `su` if it is on, else the root access switched on
  for the moment (~0.7 s measured) and back to its value, also after a crash in between (at the next start).
- **v0.2.8-poc** (VLC patches 0018, 0019, libvlcjni patch 0001; modules and libdvfelplay unchanged): **audio as an
  HDMI bitstream** (passthrough) – TrueHD (MAT) and DTS-HD MA on 8 channel 192 kHz HBR (TrueHD was not offered
  before, of DTS-HD only the core went through), E-AC-3, AC-3, DTS; pass-through audio in sync with the picture; no
  fallback to PCM after a track change. See [Audio bitstream](#audio-bitstream-passthrough).
- **v0.2.7-poc** (libdvfelplay `2026.10.16.1`; modules and VLC patches unchanged): no **stutter in the FEL demo
  mode**. Its level 1 measurement was read back from the GPU synchronously every frame, which stalled the
  composition mid-frame; a heavy 4K 24p film went over its frame time in 30–39 of 100 frames. Now every 6th
  frame is measured and read back without waiting (the readout changes 4 times a second anyway).
- **v0.2.6-poc** (kernel module `dvfel 2026.10.15.1`, libdvfelplay `2026.10.15.3`; VLC patches unchanged): no
  more **kernel panics** after quick stop / start / seek actions. When the display buffers were reallocated at a
  playback start, dvfel could reserve a slot twice and hand the video composer its own copy of a frame; it now
  keeps its reserved slots and gives back each upstream frame exactly once (anything else is refused and logged).
  The boot script also turns off the Amlogic H.265 decoder's back-end fast check
  (`decode_timeout_back_fast_check`), whose race with the back-end interrupt panicked the kernel
  (`vh265_back_irq_cb`); the regular 200 ms back-end timeout still applies. **No flicker** with single track
  files whose access units partly lack the EL and the RPU (muxed from a dual layer source with another EL
  picture order): such a picture gets the last RPU again, and the EL decoder waits for its next key picture
  instead of stalling. Test: `tools/tests/stopstart.sh`.
- **v0.2.5-poc** (libdvfelplay `2026.10.15.1`, VLC patches 0016, 0017; kernel modules unchanged): no more
  stutter for the rest of the film after a seek – once in a while the FEL's enhancement layer decoder got stuck
  at a seek (pictures in it, nothing out); every frame then fell back to the base layer, late, and the next seek
  did not help either. A stuck EL decoder is now emptied after 1.5 s and starts again at its next key picture.
  libVLC: a track marked disabled (Matroska FlagEnabled 0, MP4 tkhd) is selected when no track of its kind is
  enabled (VLC FEL's player picked such a track itself; other players on this libVLC got no picture / sound).
- **v0.2.4-poc** (VLC patches 0014, 0015; libdvfelplay and kernel modules unchanged): no stutter with
  subtitles on a **2160p output** either – up to 30 fps Dolby Vision pictures are handed to the display 140 ms
  ahead (was 80 ms), so the 20–60 ms a subtitle change takes to render no longer costs a frame. With a 1080p
  output 0.2.3 already did; with 2160p it still dropped a frame at many subtitle changes.
- **v0.2.3-poc** (VLC patches 0012, 0013; libdvfelplay and kernel modules unchanged): no more stutter with
  subtitles on – FEL dropped a frame at most subtitle changes (measured ~40 per minute on a 4K film, now
  under 1). The subtitles are drawn at the display's size instead of the video's (3840x2160 → 1920x1080 on a
  1080p desktop), and a picture is handed to the display at its time before the subtitle is drawn, also when
  rendering the subtitle text took longer than its margin.
- **v0.2.2-poc** (libdvfelplay `2026.10.13.1`, kernel modules unchanged: `dvfel 2026.10.07.1`,
  `mvc3d 2026.10.12.3`): FEL demo mode – split screen with the measured level 1 of both halves and the RPU's
  level 1, switchable from the player menu during playback (or always on with `--mediacodec-dovi-demo`).
- **v0.2.1-poc** (kernel modules `dvfel 2026.10.07.1` (unchanged), `mvc3d 2026.10.12.3`, libmvc3dplay
  `2026.10.12` with the helper fix): profile 7 FEL from dual track MP4 and dual PID m2ts (incl. Ultra HD
  Blu-ray streams); 3D MVC from m2ts and `.ssif`; `mvc3d` finds the HDMI 3D flags in the firmware's code (the
  R24 2026-08-27 update played 3D in 2D with 0.2.0); the 3D helper no longer hangs after some seeks.
- **v0.2.0-poc** (kernel modules `dvfel 2026.10.07.1` (unchanged), `mvc3d 2026.10.12.2`, libmvc3dplay
  `2026.10.12`): 3D MVC (Blu-ray 3D) in 3D with HDMI 1.4 frame packing, both views at full resolution
  (software decoding of both views, the stock hdmitx21 made to output frame packing), from 1080p and 2160p
  desktops; bundled `mvc3d` module installer.
- **v0.1.0-poc** (kernel module `2026.10.07.1`, libdvfelplay `2026.10.07.1`): first release – VLC for
  Android 3.7.2 Beta 3 with FEL composition, lead time, vsync-aligned release, bundled module installer.

## License

GPL-2.0-or-later (VLC, libdvfelplay, libmvc3dplay and the kernel modules); edge264-mvc is BSD-2-Clause.
The dvfel and mvc3d kernel modules, libdvfelplay (including the `felgpu` GPU composer) and libmvc3dplay are
Copyright (C) 2026 djnice. Redistribution, also in firmware or in other products, must keep the copyright and
license notices and provide the complete corresponding source code as the GPL requires.
Dolby Vision is a trademark of Dolby Laboratories; this project is not affiliated with Dolby, Dune HD,
R_volution or VideoLAN.
