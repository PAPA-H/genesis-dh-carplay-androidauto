#!/bin/bash
# Copy the built bundle next to the sources (androidauto/car/dist/AA_INSTALL) so Windows can copy it to the SD card.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
D="$HERE/dist"
rm -rf "$D/AA_INSTALL"
mkdir -p "$D"
cp -r "$HOME/.cache/dh-lab/aa/bundle/AA_INSTALL" "$D/"
cd "$D/AA_INSTALL" && md5sum -c MD5SUMS
