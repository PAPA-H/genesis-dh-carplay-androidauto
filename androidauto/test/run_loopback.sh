#!/bin/bash
# Loopback test: aahu (host build) against fakephone.py over TCP.
# Checks protocol steps and that the H.264 that reaches the video sink is byte-identical.
set -u
HERE="$(cd "$(dirname "$0")" && pwd)"
AA=$HOME/.cache/dh-lab/aa
W=$AA/test; mkdir -p "$W"; cd "$W"
[ -f phone.pem ] || openssl req -x509 -newkey rsa:2048 -nodes -keyout phone.key -out phone.pem -days 3650 -subj /CN=phone 2>/dev/null
if [ ! -s test.h264 ]; then
  $HOME/.cache/dh-lab/ffmpeg -v error -y -f lavfi -i testsrc=size=1280x720:rate=30 -t 2 \
    -pix_fmt yuv420p -c:v libx264 -profile:v baseline -bsf:v h264_mp4toannexb -f h264 test.h264
fi
[ -s test.h264 ] || { echo "no test video"; exit 1; }
rm -f got.h264 got.pcm got-speech.pcm mix.log
PORT=$((20000 + RANDOM % 20000))
"$AA/venv/bin/python" "$HERE/fakephone.py" $PORT phone.pem phone.key test.h264 > phone.log 2>&1 &
PH=$!
sleep 0.5
# AAHU_GUEST=1: run the head-unit i386 binary with the guest rootfs loader and libraries
if [ "${AAHU_GUEST:-}" = 1 ]; then
  # Same i386 build, relinked with the guest rootfs loader as interpreter and guest libs as rpath,
  # so it runs as a normal exec (running ld.so by hand hands the program a broken environ).
  HUBIN=("$AA/build/aahu-i386-guesttest")
else
  HUBIN=("$AA/build/aahu-host")
fi
# AAHU_AUDIO=1: audio over AA (-a); default: audio stays on Bluetooth (no AA audio channels)
AUD=(); [ "${AAHU_AUDIO:-}" = 1 ] && AUD=(-a -A "cat > $W/got.pcm")
timeout 30 "${HUBIN[@]}" -1 -t 127.0.0.1:$PORT -V "cat > $W/got.h264" "${AUD[@]}" \
  -S "cat >> $W/got-speech.pcm" -M "cat >> $W/mix.log" > hu.log 2>&1
HU=$?
wait $PH; P=$?
cat phone.log
echo "--- head unit log (tail)"; tail -8 hu.log
echo "--- aahu exit $HU, fakephone exit $P"
# 40 KB extra NAL sent after the file
want=$(( $(stat -c %s test.h264) + 4 + 1 + 40000 ))
got=$(stat -c %s got.h264 2>/dev/null || echo 0)
if cmp -n $(stat -c %s test.h264) test.h264 got.h264 && [ "$got" = "$want" ]; then echo "video sink: identical ($got bytes)"; else echo "video sink: MISMATCH got $got want $want"; exit 1; fi
if [ "${AAHU_AUDIO:-}" = 1 ]; then
  [ "$(stat -c %s got.pcm)" = 4096 ] && echo "audio sink: 4096 bytes" || { echo "audio sink: wrong size"; exit 1; }
else
  [ ! -e got.pcm ] && grep -q 'media over Bluetooth' hu.log && echo "audio: Bluetooth mode, no AA audio sink" || { echo "audio mode check failed"; exit 1; }
fi
# guidance voice: both prompts reach the speech player in order, speaker mix opened/closed per prompt
want_sp=$( { head -c 9600 /dev/zero | tr '\0' '\1'; head -c 9600 /dev/zero | tr '\0' '\2'; } | md5sum)
[ "$(md5sum < got-speech.pcm 2>/dev/null)" = "$want_sp" ] && echo "speech sink: 2 prompts, 19200 bytes" || { echo "speech sink: wrong data"; exit 1; }
[ "$(tr '\n' ' ' < mix.log 2>/dev/null)" = "on 5 off 5 on 5 off 5 " ] && echo "speaker mix: on/off per prompt" || { echo "speaker mix: wrong ($(tr '\n' ' ' < mix.log 2>/dev/null))"; exit 1; }
n=$($HOME/.cache/dh-lab/ffmpeg -v error -f h264 -i got.h264 -map 0:v -f framecrc - 2>/dev/null | grep -c '^0,')
echo "video sink decodes: $n frames"
[ "$n" -ge 60 ] || { echo "decode check failed"; exit 1; }
$HOME/.cache/dh-lab/ffmpeg -v error -y -f h264 -i got.h264 -vf 'select=eq(n\,30)' -frames:v 1 "$HERE/frame30.png"
[ $HU = 0 ] && [ $P = 0 ] && echo LOOPBACK PASS
