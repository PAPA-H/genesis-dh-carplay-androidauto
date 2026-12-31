#!/bin/bash
# Assemble the car install bundle CP_INSTALL (run in WSL after build.sh). Output: <cp>/bundle/CP_INSTALL
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
CP=$HOME/.cache/dh-lab/cp
OUT=$CP/bundle/CP_INSTALL
rm -rf "$OUT"; mkdir -p "$OUT"
cp "$CP/build/dhcp-i386" "$OUT/dhcp"
strip "$OUT/dhcp"          # drop debug info: the head unit only needs the code
cp "$HERE/run-dhcp.sh" "$HERE/dh-arbiter.py" "$HERE/libdh-mixwin.so" "$OUT/"
cp "$HERE/start-cp.sh" "$HERE/install.sh" "$HERE/uninstall.sh" "$HERE/cp-video.sh" "$HERE/cp-audio.sh" "$HERE/cp-mic.sh" "$HERE/aa-mix.py" "$HERE/aa-hud.py" "$HERE/dh-ui.py" "$HERE/dhcp.conf.example" "$HERE/README-설치.txt" "$OUT/"
src_sum=$(cat "$HERE/../src/dhcp.c" | md5sum | cut -c1-8)
echo "dhcp $(date +%Y-%m-%d) src-$src_sum" > "$OUT/VERSION"
chmod 755 "$OUT/dhcp" "$OUT/libdh-mixwin.so" "$OUT"/*.sh "$OUT/dh-arbiter.py" "$OUT/aa-mix.py" "$OUT/aa-hud.py" "$OUT/dh-ui.py"
# DOS line endings would break the scripts on the head unit
if grep -l $'\r' "$OUT"/*.sh "$OUT/dh-arbiter.py" "$OUT/aa-mix.py" "$OUT/aa-hud.py" "$OUT/dh-ui.py" "$OUT/dhcp.conf.example"; then echo "CRLF found"; exit 1; fi
for s in "$OUT"/*.sh; do sh -n "$s"; done
(cd "$OUT" && md5sum install.sh dhcp libdh-mixwin.so dh-arbiter.py run-dhcp.sh start-cp.sh cp-video.sh cp-audio.sh cp-mic.sh aa-mix.py aa-hud.py dh-ui.py uninstall.sh dhcp.conf.example VERSION > MD5SUMS)
# AppUpgrade bootstrap goes NEXT TO CP_INSTALL (at the SD-card root = /navi), not inside it: the stock
# UIStateManagerDaemon runs /navi/AppUpgrade as root via the sudoers /tmp/AppUpgrade whitelist, and it
# then finds and runs CP_INSTALL/install.sh. Staged into bundle/ so stage-dist.sh copies it to the root.
cp "$HERE/AppUpgrade" "$CP/bundle/AppUpgrade"
chmod 755 "$CP/bundle/AppUpgrade"
if grep -l $'\r' "$CP/bundle/AppUpgrade"; then echo "CRLF in AppUpgrade"; exit 1; fi
sh -n "$CP/bundle/AppUpgrade"
file "$OUT/dhcp"
ls -la "$OUT"
echo "--- SD root also gets: $CP/bundle/AppUpgrade ---"
cat "$OUT/VERSION"
