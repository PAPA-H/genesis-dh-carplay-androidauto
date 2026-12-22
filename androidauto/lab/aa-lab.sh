#!/bin/bash
# Restart the fake-Micom VM with aahu installed and attach the fake phone to its serial port.
# The fake phone log goes to ~/.cache/dh-lab/aa/test/vmphone.log.
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
FM="$HERE/../../meego/fakemicom"
OS=$HOME/.cache/dh-lab/os
AA=$HOME/.cache/dh-lab/aa
bash "$HERE/../build.sh" | grep built
cd "$OS"
[ -f fake.pid ] && kill "$(cat fake.pid)" 2>/dev/null && sleep 2 || true
pkill -f 'fakephone.py unix:' 2>/dev/null || true
rm -f aa.sock cmd.sock fakeqmp.sock
bash "$FM/mkfake.sh" | grep -E 'ok  /app/share/aahu|original'
bash "$FM/fake.sh" start
for i in $(seq 50); do [ -S aa.sock ] && break; sleep 0.2; done
if [ "${AA_USB:-}" = 1 ]; then echo "VM started, real phone on USB ${AA_USB_PORT:-1-1}"; exit 0; fi
cd "$AA/test"
# setsid: survive the end of the wsl command that started it
setsid nohup "$AA/venv/bin/python" -u "$HERE/../test/fakephone.py" "unix:$OS/aa.sock" phone.pem phone.key test.h264 3000 \
  > vmphone.log 2>&1 < /dev/null &
sleep 1
pgrep -f 'fakephone.py unix:' >/dev/null && echo "VM started, fake phone waiting on aa.sock"
