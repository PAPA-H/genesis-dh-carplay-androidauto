#!/bin/bash
# Reconnect test: one aahu (daemon mode, i386 build on guest libs) serves three phone sessions:
#  1. full session ending with a phone shutdown request
#  2. phone killed in the middle of live streaming (aahu must notice and wait again)
#  3. full session again
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
AA=$HOME/.cache/dh-lab/aa
W=$AA/test; cd "$W"
PY="$AA/venv/bin/python"
PORT=$((20000 + RANDOM % 20000))
"$PY" "$HERE/fakephone.py" $PORT phone.pem phone.key test.h264 > rc1.log 2>&1 &
P1=$!; sleep 0.5
"$AA/build/aahu-i386-guesttest" -t 127.0.0.1:$PORT -V "cat > /dev/null" > rchu.log 2>&1 &
HU=$!
wait $P1; r1=$?
"$PY" "$HERE/fakephone.py" $PORT phone.pem phone.key test.h264 60 > rc2.log 2>&1 &
P2=$!
for i in $(seq 100); do grep -q 'ok   video' rc2.log && break; sleep 0.2; done
sleep 1; kill $P2; wait $P2 2>/dev/null
"$PY" "$HERE/fakephone.py" $PORT phone.pem phone.key test.h264 > rc3.log 2>&1 &
P3=$!
timeout 40 tail --pid=$P3 -f /dev/null; wait $P3; r3=$?
kill $HU 2>/dev/null
grep -E 'session|TLS up' rchu.log
ok=1
[ $r1 = 0 ] && grep -q PASS rc1.log || { echo "session 1 failed"; ok=0; }
grep -q 'ok   video' rc2.log || { echo "session 2 never streamed"; ok=0; }
[ $r3 = 0 ] && grep -q PASS rc3.log || { echo "session 3 failed"; tail -5 rc3.log; ok=0; }
[ "$(grep -c 'TLS up' rchu.log)" = 3 ] || { echo "expected 3 TLS sessions"; ok=0; }
[ $ok = 1 ] && echo RECONNECT PASS
