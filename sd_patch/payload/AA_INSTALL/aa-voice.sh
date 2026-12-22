#!/bin/sh
# Android Auto AA-first persistent voice/system audio sink wrapper (v7.5-beta):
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

ERR=/tmp/aa-voice-err.log
if [ -f "$ERR" ] && [ "$(wc -c < "$ERR" 2>/dev/null)" -gt 16384 ]; then
  tail -n 20 "$ERR" > "$ERR.tmp" 2>/dev/null && mv -f "$ERR.tmp" "$ERR" 2>/dev/null
fi
exec nice -n -10 aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 --buffer-time=320000 --period-time=40000 - 2>>"$ERR"
