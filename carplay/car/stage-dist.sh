#!/bin/bash
# Copy the built bundle next to the sources (carplay/car/dist/CP_INSTALL) so Windows can copy it to the SD card.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
D="$HERE/dist"
rm -rf "$D/CP_INSTALL" "$D/AppUpgrade"
mkdir -p "$D"
cp -r "$HOME/.cache/dh-lab/cp/bundle/CP_INSTALL" "$D/"
# AppUpgrade sits at the SD-card root, beside CP_INSTALL (the stock update slot the daemon runs)
cp "$HOME/.cache/dh-lab/cp/bundle/AppUpgrade" "$D/AppUpgrade"
chmod 755 "$D/AppUpgrade"
( cd "$D/CP_INSTALL" && md5sum -c MD5SUMS )
echo "staged: $D/CP_INSTALL and $D/AppUpgrade"
echo "copy BOTH to the SD-card root (E:\\): AppUpgrade and the CP_INSTALL folder"
