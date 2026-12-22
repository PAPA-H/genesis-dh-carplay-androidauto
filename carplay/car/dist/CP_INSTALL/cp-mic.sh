#!/bin/sh
# CarPlay mic source wrapper:
# - Closes inherited FDs >= 3 (critical: prevents arecord from holding dhcp's video_fd open!).
# - Unmutes capture without clobbering factory BT AEC gain; silences LGE libasound poll spam.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if command -v amixer >/dev/null 2>&1; then
  for c in 'Capture' 'Mic' 'Internal Mic' 'Front Mic' 'ADC'; do
    SGET=$(amixer -c 0 sget "$c" 2>/dev/null) || continue
    printf '%s\n' "$SGET" | grep -q 'Capture' || continue
    if ! printf '%s\n' "$SGET" | grep 'Capture' | grep -q '\[[1-9][0-9]*%\]'; then
      amixer -c 0 -q sset "$c" capture cap 80% 2>/dev/null || true
    else
      amixer -c 0 -q sset "$c" cap 2>/dev/null || true
    fi
  done
fi
exec arecord -q -D "${DHCP_MIC_DEV:-plughw:0,0}" -t raw -f S16_LE -r 16000 -c 1 - 2>/dev/null
