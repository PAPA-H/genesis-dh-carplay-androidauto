#!/bin/bash
# Real Android phone test on the PC (WSL): phone on USB (attached to WSL with usbipd) -> aahu -u.
# The picture opens in a window (WSLg); mouse clicks are touches. Log: <aa>/pc-phone.log
# Run as root (libusb needs the phone's /dev/bus/usb node):
#   wsl -u root -e bash .../androidauto/lab/pc-phone.sh            real phone over USB
#   wsl -u root -e bash .../androidauto/lab/pc-phone.sh -t HOST:PORT   fake phone (viewer check)
set -u
HERE="$(cd "$(dirname "$0")/.." && pwd)"
U_HOME=$(getent passwd 1000 | cut -d: -f6)          # the WSL user who owns the build
AA=${AA:-$U_HOME/.cache/dh-lab/aa}
FIFO=/tmp/aahu-touch.fifo
LOG=$AA/pc-phone.log
[ -x "$AA/build/aahu-host" ] || { echo "build first: bash $HERE/build.sh (as the normal user)"; exit 1; }
# WSLg display for the viewer window (root's environment may lack it)
export DISPLAY=${DISPLAY:-:0} WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-wayland-0} XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/mnt/wslg/runtime-dir}
TR=(-u)
[ "${1:-}" = -t ] && TR=(-t "$2")
if [ "${TR[0]}" = -u ]; then
    echo "USB devices WSL can see:"; lsusb 2>/dev/null | grep -v 'root hub' || echo "  (none: attach the phone with usbipd first)"
fi
# AAHU_EXTRA: extra aahu options, e.g. AAHU_EXTRA='-a -A "cat >/dev/null"'
eval "set -- ${AAHU_EXTRA:-}"
"$AA/build/aahu-host" "${TR[@]}" "$@" -v -P "$FIFO" -V "python3 $HERE/test/viewer.py $FIFO" 2>&1 | tee "$LOG"
