#!/bin/sh
# CarPlay audio sink wrapper:
# - Closes inherited FDs 3..9 (never holds dhcp's video_fd or mic_fd open after dhcp exits!).
# - Brief settle pause so a previous aplay killed during 48kHz<->16kHz switch releases plughw:0,0.
# - Prioritized at nice -n -10 with explicit 240ms ALSA buffer (40ms period) so audio never
#   starves under single-core Atom video decode spikes.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
RATE=${1:-44100}
CH=${2:-2}
sleep 0.15 2>/dev/null || usleep 150000 2>/dev/null || true
exec nice -n -10 aplay -q -D "${DHCP_AUDIO_DEV:-plughw:0,0}" -t raw -f S16_LE -r "$RATE" -c "$CH" --buffer-time=240000 --period-time=40000 - 2>/dev/null
