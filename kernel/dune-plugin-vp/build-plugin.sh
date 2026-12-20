#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# WSL: the Dune HD plugin zip "s928x_dvfel_vp" - the video processor module alone. DVFEL_VP_KO: dvfel_vp.ko (kernel/vp).
set -e
S=$(dirname "$(readlink -f "$0")")
V=$(sed -n 's#.*<version>\(.*\)</version>.*#\1#p' "$S/dune_plugin.xml")
OUT=${OUT:-$S}
T=$(mktemp -d)
mkdir "$T/bin"
tr -d '\r' < "$S/bin/ctl.sh" > "$T/bin/ctl.sh"; chmod 755 "$T/bin/ctl.sh"
tr -d '\r' < "$S/dune_plugin.xml" > "$T/dune_plugin.xml"
cp "$DVFEL_VP_KO" "$T/dvfel_vp.ko"
(cd "$T" && rm -f "$OUT/dune_plugin_s928x_dvfel_vp-$V.zip" && zip -q -X "$OUT/dune_plugin_s928x_dvfel_vp-$V.zip" bin/ bin/ctl.sh dune_plugin.xml dvfel_vp.ko)
rm -rf "$T"
(cd "$OUT" && sha256sum "dune_plugin_s928x_dvfel_vp-$V.zip" | tee "dune_plugin_s928x_dvfel_vp-$V.zip.sha256")
unzip -l "$OUT/dune_plugin_s928x_dvfel_vp-$V.zip"
