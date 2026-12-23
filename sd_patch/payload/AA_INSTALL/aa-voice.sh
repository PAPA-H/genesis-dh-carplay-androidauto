#!/bin/sh
# Android Auto AA-first on-demand voice/system audio sink wrapper (v7.9):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Ensures ALSA card 0 Line-Out Playback Switch (numid=3) is unmuted (on,on) because stock AppNavi
#    sets Line-Out=off,off on mute/StopWave, which hardware-mutes plughw:0,0!
# 3. Uses 320ms ALSA buffer (40ms period) to eliminate mid-start silence gaps while keeping stutter-free playback,
#    and logs bounded genuine ALSA errors (EBUSY...) to /tmp/aa-voice-err.log.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
DEV=${AAHU_VOICE_DEV:-plughw:0,0}
case "$DEV" in
  plughw:0*|hw:0*|default)
    if command -v amixer >/dev/null 2>&1; then
      if amixer -c 0 cget numid=3 2>/dev/null | grep -q 'values=off'; then
        amixer -c 0 -q cset numid=3 on,on >/dev/null 2>&1 || true
      fi
    fi
    ;;
esac
aplay -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 --buffer-time=320000 --period-time=40000 - 2>&1 >/dev/null \
  | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && !/Calling My Poll/ && ++n <= 40 { print substr($0, 1, 200) >> "/tmp/aa-voice-err.log"; close("/tmp/aa-voice-err.log") }' >/dev/null 2>&1
exit 0
