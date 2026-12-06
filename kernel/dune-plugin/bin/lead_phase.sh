#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# dvfel's lead_phase_us (us): a frame taken from the video composer later than this after a vsync counts as released
# mid-period; run as root by ctl.sh (Dune HD's "do" passes its words one by one: no redirect in the call itself)
p=/sys/module/dvfel/parameters/lead_phase_us
[ -e "$p" ] || { echo "no $p"; exit 1; }
echo "$1" > "$p" || exit 1
echo "lead_phase_us set to $(cat "$p")"
