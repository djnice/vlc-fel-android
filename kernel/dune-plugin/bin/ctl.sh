#!/bin/sh

plugin_install_dir=`dirname "$0"`/..
plugin_install_dir=`cd "$plugin_install_dir"; pwd`
plugin_name=`basename "$plugin_install_dir"`
plugin_tmp_dir="$FS_PREFIX/tmp/plugins/$plugin_name"

log_file="$plugin_tmp_dir/ctl.log"
echo "plugin_install_dir = '$plugin_install_dir', Logging into '$log_file'"
exec >>"$log_file" 2>&1
echo "===== START"

legacy_boot_script="$FS_PREFIX/config/boot/dvfel.sh"
my_dv_ko="$plugin_install_dir/dvfel.ko"
my_dv_lib="$plugin_install_dir/libdvfelplay.so"
installed_dv_lib="$FS_PREFIX/config/libdvfelplay.so"
restart_needed_flag="$plugin_tmp_dir/restart_needed_flag"

Log() {
    echo $(date +'%F %T'): "$*"
}

Do() {
    Log "$*"
    "$@"
}

DoRoot() {
    Log "$*"
    /system/dunehd/dunehd_service "do" "$@"
}

Version() {
    strings "$1" | grep '^version=' | sed 's/^version=//'
}

Cksum() {
    cksum "$1" | awk '{print $1}'
}

# S928X: the Mali GPU interrupts off CPU0, where the Dolby Vision control path
# of dovi.ko 2.6 runs in the vsync interrupt (several ms on some frames) and
# delays the GPU's job completions; see bin/gpu_irq.sh
GpuIrqMask() {
    [ "$platform" = s5 ] || return 0
    DoRoot sh "$plugin_install_dir/bin/gpu_irq.sh" "$1" || Log "GPU interrupts not moved"
}

# S928X: SurfaceFlinger and the hardware composer off CPU0 for the same reason
# (else a composer thread waiting there makes SurfaceFlinger skip a video frame
# now and then); see bin/display_cpus.sh
DisplayCpus() {
    [ "$platform" = s5 ] || return 0
    DoRoot sh "$plugin_install_dir/bin/display_cpus.sh" "$1" || Log "display threads not moved"
}

# S928X: a frame dvfel takes from the video composer later than this after a vsync counts as released mid-period
# (shown a vsync later). With dovi.ko 2.6 the composer hands frames over 9-10 ms after the vsync in long runs (its
# vsync interrupt takes 2-11 ms): past the module's 6 ms they were pushed a vsync later, its pts chain mends only 16
# in a row - then one vsync showed no new frame and a later one two (a hitch about every 40 s in FEL films).
# 15 ms: none in 150 s on a Pro One 8K Plus (4 at 6 ms). A runtime parameter of the module (0644)
LeadPhase() {
    [ "$platform" = s5 ] || return 0
    p=/sys/module/dvfel/parameters/lead_phase_us
    if [ ! -e "$p" ]; then
        Log "lead_phase_us: not a parameter of this module"
        return 0
    fi
    DoRoot sh "$plugin_install_dir/bin/lead_phase.sh" "$1" || Log "lead_phase_us not set"
    Log "lead_phase_us: $(cat $p)"
}

Install()
{
    GpuIrqMask 2
    DisplayCpus nocpu0

    if [ -e "$legacy_boot_script" ]; then
       Log "Removing legacy boot script: '$legacy_boot_script'"
       DoRoot rm -f "$legacy_boot_script"
    fi

    my_version=$(Version "$my_dv_ko")
    Log "$my_dv_ko version: '$my_version'"
    actual_version=
    if [ -e /sys/module/dvfel/version ]; then
        actual_version=$(cat /sys/module/dvfel/version)
        Log "Kernel module is already loaded, version: '$actual_version'"
        if [ "$actual_version" != "$my_version" ]; then
            Log "Bad version, unloading"
            DoRoot rmmod dvfel
            actual_version=
        fi
    else
        Log "Kernel module is not loaded"
    fi
    if [ "$actual_version" = "" ]; then
        DoRoot insmod "$my_dv_ko"
        i=0; while [ ! -e /dev/dvfel ] && [ $i -lt 50 ]; do sleep 0.1; i=$((i + 1)); done
        DoRoot chmod 666 /dev/dvfel
    fi
    LeadPhase 15000

    my_cksum=$(Cksum "$my_dv_lib")
    Log "$my_dv_lib cksum: '$my_cksum'"
    if [ -e "$installed_dv_lib" ]; then
        actual_cksum=$(Cksum "$installed_dv_lib")
        Log "$installed_dv_lib exists, cksum: '$actual_cksum'"
    else
        actual_cksum=
        Log "$installed_dv_lib does not exist"
    fi
    if [ "$actual_cksum" != "$my_cksum" ]; then
        Log "Copying $my_dv_lib into $installed_dv_lib"
        Do rm -f "$installed_dv_lib.tmp"
        Do cp "$my_dv_lib" "$installed_dv_lib.tmp"
        Do mv -f "$installed_dv_lib.tmp" "$installed_dv_lib"
        if [ "$action" != boot ]; then
            if [ "$actual_cksum" != "" ]; then
                Log "lib updated from other version => restart needed"
                Do touch "$restart_needed_flag"
            else
                Log "lib installed from scratch => restart not needed" 
                Do rm -f "$restart_needed_flag"
            fi
        fi
        Do sync
    else
        Log "Keeping $installed_dv_lib"
    fi
}

Uninstall()
{
    Do rm -f "$installed_dv_lib"
    DoRoot rmmod dvfel
    GpuIrqMask all
    DisplayCpus all
    sync
}

Log "$0 $*"

platform=$(getprop ro.board.platform)
case "$platform" in
    s5)
        ;;
    sc2)
        my_dv_ko="$plugin_install_dir/dvfel_sc2.ko"
        ;;
    *)
        Log "Unsupported platform '$platform': this plugin requires S928X (s5) or S905X4 (sc2)"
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
