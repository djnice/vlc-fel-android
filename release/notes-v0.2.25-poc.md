**Proof of concept**: an experimental build for enthusiasts. It installs kernel modules on your player; use it at your own risk.

New in 0.2.25:

- **S928X: the module `dvfel 2026.12.06.1`**, as in the Dune HD plugin `2026.12.06.1-0.2.24`: no hitch about every 40 s in FEL films on firmware 261128. On R22 / R24 VLC FEL installs it with the first FEL film (root question); on r25 the firmware's plugin keeps providing the module.
- **FEL kept after a seek, a chapter skip or a start in the middle.** When the decoder dropped more pictures before the target than libdvfelplay looked ahead (64 pending EL packets), the frames could miss their EL for the rest of the playback, and only the base layer was shown. A frame that matches none of them three times in a row is now searched for in all pending packets.
- **Other S928X Android firmwares** ([#9](https://github.com/djnice/vlc-fel-android/issues/9)): the `dvfel` module builds for a 5.15 `common_drivers` kernel with the EL import, routes the video composer through itself by default (`vc_path=2`), and logs an EL frame it refuses. libdvfelplay uses the OMX EL decoder or, if there is none, Codec2's `c2.amlogic.hevc.decoder`. On a firmware that is not Dune HD's, it uses the module the firmware loaded and offers no installation and no root question. With Codec2, the EL decoder's double write must be off while VLC FEL plays (`vendor.media.c2.vdec.doublewrite=0`); only the firmware can set that. Thanks to serg7461 for the patch and the Codec2 details.
- **The sound no longer runs ahead of the picture after a long pause** (VLC patch 0070). On an Amlogic box the AudioTrack's position can keep counting through a pause; after the resume the sound then played about 2 s ahead until the playback stopped. The position is now rebased when it runs ahead again.
- VLC patches 0068 (`--dvdnav-menu-codec`) and 0069 (`--truehd-ac3-core`) add options that are off by default and not used by this app.

libVLC is `3.0.24-104-gcfd7cb0947`. libdvfelplay is `2026.12.08.1`; it bundles the S928X module `2026.12.06.1` and the S905X4 module `2026.10.31.1` (unchanged). libmvc3dplay, the mvc3d modules and the app patches are the same as in 0.2.24.

**Tested** on a Dune HD Pro One 8K Plus (S928X, firmware `261205` r25, with the `2026.12.06.1` plugin), with this APK:
- profile 7 FEL composed with the firmware plugin's module;
- after three 10 s seeks, at most two frames per seek without EL, then paired again;
- a 60 s pause and resume.

The 5.15 module build was compile-checked against a 5.15 Amlogic kernel tree. For the Dune 5.4 kernel the changes compile to the same code (only source line numbers differ), so the bundled module stays `2026.12.06.1`.

**Not tested:**
- the 5.15 module and the Codec2 EL decoder on a real Android 14 box;
- the "not a Dune HD firmware" path on a box;
- R22 / R24 and the S905X4.

### Install / update
Install `VLC-FEL-0.2.25-poc-armeabi-v7a.apk` over an older version, or as a new install. `README.txt` (Hungarian / English) has the details, notes and uninstall steps.

Source: this repository (GPL-2.0-or-later; edge264-mvc BSD-2-Clause):
- kernel modules `dvfel` (S928X: `kernel/`, S905X4: `kernel/sc2/`) and `mvc3d` (`kernel/mvc3d`, `kernel/mvc3d/sc2`);
- libdvfelplay and libmvc3dplay;
- VLC patches 0001–0058 and 0060–0070 against VLC 3.0.x (`84177b2273`, libvlcjni-3.x `0b8dc65`); 0059 was left out;
- the libvlcjni patches `vlc/jni-patches/0001` and `0002`;
- the app patches `vlc/android-patches/0001`–`0004` against vlc-android `fc5fa1f`.
