#!/bin/sh
# Android Auto AA-first persistent voice/system audio sink wrapper (v7.4):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Does NOT touch shared OEM ALSA controls (Line-Out / Master) so stock AppNavi volume is
#    100% untouched; AA Navi volume is controlled cleanly via real-time SW PCM gain in aahu.c.
# 3. Streams continuous 16kHz mono S16LE PCM into plughw:0,0 (120ms ALSA buffer / 30ms period)
#    for the entire AA session (serialized in aahu.c voice_thread -> zero EBUSY fork storms,
#    zero cutoffs, zero DMA repeat loops, 100% AA priority over stock AppNavi).
# 4. Filters LGE libasound pcm.c:24 debug spam while preserving ALSA errors in /tmp/aa-voice-err.log.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
DEV=${AAHU_VOICE_DEV:-plughw:0,0}

if [ -f /tmp/aa-voice-err.log ] && [ "$(wc -l < /tmp/aa-voice-err.log 2>/dev/null)" -ge 60 ]; then
  tail -n 20 /tmp/aa-voice-err.log > /tmp/aa-voice-err.tmp 2>/dev/null && mv -f /tmp/aa-voice-err.tmp /tmp/aa-voice-err.log 2>/dev/null
fi
aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 --buffer-time=120000 --period-time=30000 - 2>&1 \
  | awk '!/pcm\.c:24/ && ++n <= 20 { print substr($0, 1, 200) >> "/tmp/aa-voice-err.log"; close("/tmp/aa-voice-err.log") }' >/dev/null 2>&1
