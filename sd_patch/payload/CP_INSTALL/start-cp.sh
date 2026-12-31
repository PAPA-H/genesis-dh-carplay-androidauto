#!/bin/sh
# Idempotent arbiter shim for CarLinkit CCPA CarPlay (preserved for /home/meego/myip.sh compatibility).
# All 3 modes (AA, CCPA CarPlay, Wired CarPlay) are coordinated by one lifetime-flocked arbiter.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
if [ -f /rw_data/dh-arbiter.py ]; then
  exec /usr/bin/python /rw_data/dh-arbiter.py
elif [ -f "$D/dh-arbiter.py" ]; then
  exec /usr/bin/python "$D/dh-arbiter.py"
fi
exit 0
