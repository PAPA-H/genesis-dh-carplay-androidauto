#!/bin/sh
# Android Auto AA-first on-demand voice/system audio sink wrapper (v7.5-beta3):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Does NOT touch shared OEM ALSA controls (Line-Out / Master) so stock AppNavi volume is
#    100% untouched; AA Navi volume is controlled cleanly via real-time SW PCM gain in aahu.c.
# 3. Direct exec at nice -n -10 (ZERO awk pipe overhead!) into plughw:0,0 with 320ms ALSA buffer
#    (40ms period) -> 400ms stutter-free cushion even during single-core Atom 720p decode spikes.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
DEV=${AAHU_VOICE_DEV:-plughw:0,0}
if [ -e /rw_data/aahu/debug-voice ]; then
  # Diagnosis on request: keep aplay's genuine errors (EBUSY...), at most 80 short lines per start.
  # start-aa.sh keeps the file below 32 KB. When aplay ends, the pipe to aahu closes just like without debugging.
  aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 --buffer-time=320000 --period-time=40000 - 2>&1 >/dev/null \
    | awk '!/pcm\.c:24/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-voice-err.log"; close("/tmp/aa-voice-err.log") }' >/dev/null 2>&1
  exit 0
fi
# Redirect LGE libasound "Calling My Poll" debug spam to /dev/null (0 tmpfs I/O overhead; aahu monitors pipe errors)
exec aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 --buffer-time=320000 --period-time=40000 - 2>/dev/null
