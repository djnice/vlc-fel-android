**Proof of concept**: an experimental build for enthusiasts. It installs kernel modules on your player; use it at your own risk.

New in 0.2.26:

- **Dual-track Dolby Vision MP4 over the network** (VLC patch 0079, [cinefuze#188](https://github.com/djnice/cinefuze/issues/188)). The enhancement layer track of a dual-track MP4 was read one sample per picture: a jump to the EL and back for every frame. Over a network share or HTTP each jump made VLC read its stream buffer again, so the input ran at several times the film's bitrate, late pictures piled up and the playback buffered after seeks. The EL is now read a chunk at a time.
- **1080i VC-1 / MPEG-2 on Amlogic Codec2 decoders** (VLC patch 0078, [cinefuze#179](https://github.com/djnice/cinefuze/issues/179)). A decoder that gives a frame's two fields as two pictures (Android 12+ firmwares, e.g. Homatics') got two times from a list that holds one per frame: half the pictures were dropped and the rest came out of step. The second field now gets the first one's time plus the field.
- VLC patch 0071: a Blu-ray folder on a network share is read through VLC's own access. 0072 (Android before 7) and 0073 (an app's forced-captions flag file) are not used by this app.

libVLC is `3.0.24-109-g6bb71a3631`. libdvfelplay (`2026.12.08.1`, with the S928X module `2026.12.06.1` and the S905X4 module `2026.10.31.1`), libmvc3dplay and the app patches are the same as in 0.2.25. The `dvfel 2026.12.10.1` source in `kernel/` ([#9](https://github.com/djnice/vlc-fel-android/issues/9)) is not in this build yet; it comes with the next libdvfelplay.

**Tested** on a Dune HD Pro 8K Plus (S928X, r25):
- this APK: a dual-track profile 7 FEL MP4 composed with the firmware plugin's module `2026.12.06.1`, no late pictures;

and with a build of the same patches:
- a 2-minute dual-track profile 7 FEL MP4 over HTTP: 534 HTTP requests in 70 s instead of 2579, no late pictures instead of 170;
- the same patches in CineFuze: a 55 Mbit/s dual-track UHD MP4 over SMB read at 60–120 Mbit/s instead of 350–390.

0078 was tested in CineFuze on a Homatics R 4K Plus (Android 14): 1080i25 VC-1 shows all 50 fields a second at 50 Hz.

### Install / update
Install `VLC-FEL-0.2.26-poc-armeabi-v7a.apk` over an older version, or as a new install. `README.txt` (Hungarian / English) has the details, notes and uninstall steps.

Source: this repository (GPL-2.0-or-later; edge264-mvc BSD-2-Clause):
- kernel modules `dvfel` (S928X: `kernel/`, S905X4: `kernel/sc2/`) and `mvc3d` (`kernel/mvc3d`, `kernel/mvc3d/sc2`);
- libdvfelplay and libmvc3dplay;
- VLC patches 0001–0058, 0060–0073, 0078 and 0079 against VLC 3.0.x (`84177b2273`, libvlcjni-3.x `0b8dc65`); 0059 and 0074–0077 are not in this set;
- the libvlcjni patches `vlc/jni-patches/0001` and `0002`;
- the app patches `vlc/android-patches/0001`–`0004` against vlc-android `fc5fa1f`.
