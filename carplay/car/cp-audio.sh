#!/bin/sh
# CarPlay audio sink wrapper:
# - Closes inherited FDs 3..9 (never holds dhcp's video_fd or mic_fd open after dhcp exits!).
# - Brief settle pause (50ms) so a previous aplay killed during 48kHz<->16kHz switch releases plughw:0,0.
# - Inherits nice -10 from dhcp's awr_thread (do NOT apply a second relative nice -n -10!) with 320ms ALSA buffer.
# - dhcp's async audio writer closes this sink after ~2s of silence, so plughw:0,0 is never held idle.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
RATE=${1:-44100}
CH=${2:-2}
ADEV="${DHCP_AUDIO_DEV:-plughw:0,0}"
case "$ADEV" in
  plughw:0*|hw:0*|default)
    if command -v amixer >/dev/null 2>&1; then
      if amixer -c 0 cget numid=3 2>/dev/null | grep -q 'values=off'; then
        amixer -c 0 -q cset numid=3 on,on >/dev/null 2>&1 || true
      fi
    fi
    ;;
esac
sleep 0.05 2>/dev/null || usleep 50000 2>/dev/null || true
exec aplay -q -D "$ADEV" -t raw -f S16_LE -r "$RATE" -c "$CH" --buffer-time=320000 --period-time=40000 - 2>/dev/null
