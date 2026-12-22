#!/bin/bash
# Hot-plug (or unplug) the real phone into the running lab VM through QMP, like plugging it in the car.
#   bash vm-plug.sh [in|out] [bus-port]     default: in 1-1 (the WSL USB port usbipd attached the phone to)
# The host port is matched, not VID:PID, so the phone stays attached across its AOA re-enumeration.
set -eu
ACT=${1:-in}; P=${2:-${AA_USB_PORT:-1-1}}
QMP=$HOME/.cache/dh-lab/os/fakeqmp.sock
python3 - "$QMP" "$ACT" "${P%-*}" "${P#*-}" <<'EOF'
import json, socket, sys
path, act, bus, port = sys.argv[1:]
s = socket.socket(socket.AF_UNIX); s.connect(path); f = s.makefile('rw')
def cmd(c, **a):
    f.write(json.dumps({'execute': c, 'arguments': a} if a else {'execute': c}) + '\n'); f.flush()
    while True:
        r = json.loads(f.readline())
        if 'return' in r or 'error' in r: return r
f.readline(); cmd('qmp_capabilities')
if act == 'in':
    r = cmd('device_add', driver='usb-host', bus='ehci.0', hostbus=bus, hostport=port, id='phone')
else:
    r = cmd('device_del', id='phone')
print(act, 'host port %s-%s:' % (bus, port), r.get('error', {}).get('desc', 'ok'))
EOF
