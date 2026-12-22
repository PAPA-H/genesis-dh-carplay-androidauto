#!/bin/sh
# CarPlay audio sink wrapper:
# - Closes inherited FDs >= 3 (never holds dhcp's video_fd or mic_fd open after dhcp exits!).
# - Brief settle pause so a previous aplay killed during 48kHz<->16kHz switch releases plughw:0,0.
# - Silences LGE libasound "Calling My Poll" stderr spam.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
RATE=${1:-44100}
CH=${2:-2}
sleep 0.15 2>/dev/null || usleep 150000 2>/dev/null || true
exec aplay -q -D "${DHCP_AUDIO_DEV:-plughw:0,0}" -t raw -f S16_LE -r "$RATE" -c "$CH" - 2>/dev/null
