#!/bin/sh
# CarPlay mic source wrapper:
# - Closes inherited FDs 3..9 (critical: prevents arecord from holding dhcp's video_fd open!).
# - Caches one-time card 0 amixer probe per boot (/tmp/cp-mic-inited) so Siri activations avoid
#   repeated amixer/grep forks.
# - Falls back to plughw:1,0 (ml7213i2s) if plughw:0,0 fails immediately (<=2s).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
DEV=${DHCP_MIC_DEV:-plughw:0,0}
if [ ! -f /tmp/cp-mic-inited ] && command -v amixer >/dev/null 2>&1; then
  for c in 'Capture' 'Mic' 'Internal Mic' 'Front Mic' 'ADC'; do
    SGET=$(amixer -c 0 sget "$c" 2>/dev/null) || continue
    printf '%s\n' "$SGET" | grep -q 'Capture' || continue
    if ! printf '%s\n' "$SGET" | grep 'Capture' | grep -q '\[[1-9][0-9]*%\]'; then
      amixer -c 0 -q sset "$c" capture cap 80% 2>/dev/null || true
    else
      amixer -c 0 -q sset "$c" cap 2>/dev/null || true
    fi
  done
  : > /tmp/cp-mic-inited 2>/dev/null || true
fi
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
arecord -q -D "$DEV" -t raw -f S16_LE -r 16000 -c 1 - 2>/dev/null
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))
if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && [ "$DEV" = "plughw:0,0" ]; then
  exec arecord -q -D "plughw:1,0" -t raw -f S16_LE -r 16000 -c 1 - 2>/dev/null
fi
exit "$RC"
