#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# s928x_dvfel_vp: the video processor module dvfel_vp (dynamic tone mapping, scene colour, black bars), loaded at
# every boot beside the Dolby Vision FEL module (the firmware's plugin s928x_dvfel, or ours) - not in its place.
# The FEL plugin's GPU interrupt and display thread moves are not repeated here: they are for the FEL compositor.

plugin_install_dir=`dirname "$0"`/..
plugin_install_dir=`cd "$plugin_install_dir"; pwd`
plugin_name=`basename "$plugin_install_dir"`
plugin_tmp_dir="$FS_PREFIX/tmp/plugins/$plugin_name"
mkdir -p "$plugin_tmp_dir"

log_file="$plugin_tmp_dir/ctl.log"
echo "plugin_install_dir = '$plugin_install_dir', Logging into '$log_file'"
exec >>"$log_file" 2>&1
echo "===== START"

my_ko="$plugin_install_dir/dvfel_vp.ko"

Log() {
    echo $(date +'%F %T'): "$*"
}

DoRoot() {
    Log "$*"
    /system/dunehd/dunehd_service "do" "$@"
}

Version() {
    strings "$1" | grep '^version=' | sed 's/^version=//'
}

Install()
{
    my_version=$(Version "$my_ko")
    Log "$my_ko version: '$my_version'"
    # (a dvfel with the video processor built in, 2026.12.13.1 .. 2026.12.18.x: that one serves, dvfel_vp would refuse)
    if [ -e /sys/module/dvfel/parameters/dtm_on ]; then
        Log "the loaded dvfel $(cat /sys/module/dvfel/version) has the video processor built in: dvfel_vp not loaded"
        return 0
    fi
    actual_version=
    if [ -e /sys/module/dvfel_vp/version ]; then
        actual_version=$(cat /sys/module/dvfel_vp/version)
        Log "dvfel_vp already loaded, version: '$actual_version'"
        if [ "$actual_version" != "$my_version" ]; then
            Log "Bad version, unloading"
            DoRoot rmmod dvfel_vp
            actual_version=
        fi
    fi
    if [ "$actual_version" = "" ]; then
        DoRoot insmod "$my_ko"
        i=0; while [ ! -e /dev/dvfel_vp ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
        DoRoot chmod 666 /dev/dvfel_vp
        Log "dvfel_vp $(cat /sys/module/dvfel_vp/version 2>/dev/null) loaded"
    fi
}

Uninstall()
{
    DoRoot rmmod dvfel_vp
    sync
}

Log "$0 $*"

platform=$(getprop ro.board.platform)
case "$platform" in
    s5)
        ;;
    *)
        Log "Unsupported platform '$platform': this plugin requires S928X (s5)"
        exit 1
        ;;
esac

action="$1"
case "$action" in
    boot|install)
        Install
        ;;
    uninstall)
        Uninstall
        ;;
    *)
        echo "Usage: $0 (boot|install|uninstall)"
        exit 1
        ;;
esac
