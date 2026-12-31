#!/bin/bash
# Assemble the car install bundle AA_INSTALL (run in WSL after build.sh). Output: <aa>/bundle/AA_INSTALL
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
AA=$HOME/.cache/dh-lab/aa
OUT=$AA/bundle/AA_INSTALL
rm -rf "$OUT"; mkdir -p "$OUT"
cp "$AA/build/aahu-i386" "$OUT/aahu"
strip "$OUT/aahu"          # drop debug info: the head unit only needs the code
cp "$HERE/run-aahu.sh" "$HERE/dh-arbiter.py" "$HERE/aa-mix.py" "$HERE/aa-hud.py" "$HERE/aa-mic.sh" "$HERE/dh-h264dec" "$HERE/libdh-mixwin.so" "$OUT/"
cp "$HERE/start-aa.sh" "$HERE/install.sh" "$HERE/uninstall.sh" "$HERE/aa-video.sh" "$HERE/aa-voice.sh" "$HERE/dh-ui.py" "$HERE/aahu.conf.example" "$HERE/README-설치.txt" "$OUT/"
: > "$OUT/use-usb"
src_sum=$(cat "$HERE/../src/aahu.c" | md5sum | cut -c1-8)
echo "aahu $(date +%Y-%m-%d) src-$src_sum" > "$OUT/VERSION"
chmod 755 "$OUT/aahu" "$OUT/dh-h264dec" "$OUT/libdh-mixwin.so" "$OUT"/*.sh "$OUT/dh-arbiter.py" "$OUT/aa-mix.py" "$OUT/aa-hud.py" "$OUT/dh-ui.py"
# DOS line endings would break the scripts on the head unit
if grep -l $'\r' "$OUT"/*.sh "$OUT/dh-arbiter.py" "$OUT/aa-mix.py" "$OUT/aa-hud.py" "$OUT/dh-ui.py" "$OUT/aahu.conf.example"; then echo "CRLF found"; exit 1; fi
for s in "$OUT"/*.sh; do sh -n "$s"; done
(cd "$OUT" && md5sum install.sh aahu dh-h264dec libdh-mixwin.so dh-arbiter.py run-aahu.sh start-aa.sh aa-video.sh aa-voice.sh aa-mic.sh aa-mix.py aa-hud.py dh-ui.py uninstall.sh use-usb aahu.conf.example VERSION > MD5SUMS)
file "$OUT/aahu"
ls -la "$OUT"
cat "$OUT/VERSION"
