#!/system/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# gpu_irq.sh <cpu mask>: moves the Mali GPU interrupts (fe400000.valhall on
# the S928X) to the given CPUs. Run as root by ctl.sh.
#
# Why: the Dolby Vision control path of the firmware's dovi.ko 2.6 (Dune
# firmware 261128) runs in the vsync interrupt on CPU0 and takes up to ~5 ms
# for some frames; all interrupts, the GPU's too, go to CPU0, so the GPU's
# job completions wait and the FEL composition loses 4-6 ms per frame.
# With the GPU interrupts on CPU1 it is as fast as with dovi.ko 2.4.
mask="$1"
[ -n "$mask" ] || exit 1
if [ "$mask" = all ]; then
    # every possible CPU (the kernel's default), e.g. 0-4 -> 1f
    last=$(sed 's/.*-//' /sys/devices/system/cpu/possible)
    mask=$(printf '%x' $(( (1 << (last + 1)) - 1 )))
fi
n=0
for irq in $(awk '$NF ~ /\.valhall$/ { sub(":", "", $1); print $1 }' /proc/interrupts); do
    if [ -w "/proc/irq/$irq/smp_affinity" ]; then
        echo "$mask" > "/proc/irq/$irq/smp_affinity" && n=$((n + 1))
        echo "irq $irq ($(awk -v i="$irq:" '$1 == i { print $NF }' /proc/interrupts)): smp_affinity $(cat /proc/irq/$irq/smp_affinity), effective $(cat /proc/irq/$irq/effective_affinity 2>/dev/null)"
    fi
done
echo "$n GPU interrupt(s) set to CPU mask $mask"
[ $n -gt 0 ]
