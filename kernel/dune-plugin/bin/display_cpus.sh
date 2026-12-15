#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# display_cpus.sh nocpu0|all: keeps every thread of SurfaceFlinger and of the
# hardware composer service off CPU0 (nocpu0), or lets them run anywhere again
# (all). Run as root by ctl.sh. Threads created later inherit the mask.
#
# Why: with the firmware's dovi.ko 2.6 (Dune firmware 261128) the Dolby Vision
# processing in the vsync interrupt keeps CPU0 busy for 6-17 ms per vsync. A
# composer thread that happens to run on CPU0 then hands the next video frame
# to the video composer only after that, and SurfaceFlinger skips a frame: with
# FEL about one every 4-8 s. Off CPU0 none is lost.
what="$1"
last=$(sed 's/.*-//' /sys/devices/system/cpu/possible)
all=$(printf '%x' $(( (1 << (last + 1)) - 1 )))
case "$what" in
    nocpu0) mask=$(printf '%x' $(( 0x$all & ~1 ))) ;;
    all) mask=$all ;;
    *) echo "usage: $0 nocpu0|all"; exit 1 ;;
esac
n=0
for name in surfaceflinger $(ls /proc/*/cmdline 2>/dev/null | while read -r f; do
        # (cat first: toybox's tr never ends on a process that went away after the open - the boot hung here once,
        # no module loaded, 2026-12-15)
        c=$(cat "$f" 2>/dev/null | tr '\0' ' ')
        case "$c" in */android.hardware.graphics.composer*) basename "${c%% *}" ;; esac
    done | sort -u); do
    for pid in $(pidof "$name"); do
        t=0
        for task in /proc/$pid/task/*; do
            taskset -p "$mask" "${task##*/}" >/dev/null 2>&1 && t=$((t + 1))
        done
        echo "$name (pid $pid): $t thread(s) set to CPU mask $mask"
        [ $t -gt 0 ] && n=$((n + 1))
    done
done
[ $n -gt 0 ]
