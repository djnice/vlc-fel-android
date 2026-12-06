#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# WSL: the Dune HD plugin zip "s928x_dvfel". DVFEL_KO, DVFEL_KO_SC2: the modules (kernel/, kernel/sc2/);
# DVFELPLAY_SO: libdvfelplay.so. bin/ctl.sh is Dune HD's s928x_dvfel plugin script plus the GPU interrupt move.
set -e
S=$(dirname "$(readlink -f "$0")")
V=$(sed -n 's#.*<version>\(.*\)</version>.*#\1#p' "$S/dune_plugin.xml")
OUT=${OUT:-$S}
T=$(mktemp -d)
mkdir "$T/bin"
for f in ctl.sh gpu_irq.sh display_cpus.sh lead_phase.sh; do tr -d '\r' < "$S/bin/$f" > "$T/bin/$f"; chmod 755 "$T/bin/$f"; done
tr -d '\r' < "$S/dune_plugin.xml" > "$T/dune_plugin.xml"
cp "$DVFEL_KO" "$T/dvfel.ko"
cp "$DVFEL_KO_SC2" "$T/dvfel_sc2.ko"
cp "$DVFELPLAY_SO" "$T/libdvfelplay.so"
(cd "$T" && rm -f "$OUT/dune_plugin_s928x_dvfel-$V.zip" && zip -q -X "$OUT/dune_plugin_s928x_dvfel-$V.zip" bin/ bin/ctl.sh bin/gpu_irq.sh bin/display_cpus.sh bin/lead_phase.sh dune_plugin.xml dvfel.ko dvfel_sc2.ko libdvfelplay.so)
rm -rf "$T"
(cd "$OUT" && sha256sum "dune_plugin_s928x_dvfel-$V.zip" | tee "dune_plugin_s928x_dvfel-$V.zip.sha256")
unzip -l "$OUT/dune_plugin_s928x_dvfel-$V.zip"
