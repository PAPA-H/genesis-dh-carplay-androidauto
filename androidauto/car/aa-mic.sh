#!/bin/sh
# Android Auto vehicle microphone capture wrapper (v7.4: Gemini / Google Assistant voice input):
# 1. aahu.c already closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Unmutes Cirrus Analog capture ONCE per boot (only caches /tmp/aa-mic-inited if at least one
#    control was found) without overwriting factory BT AEC gain.
# 3. Captures 16 kHz mono S16LE raw PCM from default plughw:0,0; if plughw:0,0 fails immediately
#    (<=2s, non-zero exit), logs exact ALSA error and auto-falls back to plughw:1,0 (ml7213i2s)!
# 4. Sends filtered stderr to RAM tmpfs (/tmp/aa-mic-err.log, capped 80 lines).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
DEV=${AAHU_MIC_DEV:-plughw:0,0}
RCF="/tmp/aa-mic-rc.$$"
trap 'rm -f "$RCF"' EXIT
trap 'rm -f "$RCF"; exit 0' INT TERM

if [ ! -f /tmp/aa-mic-inited ] || [ -n "${AAHU_MIC_VOL:-}" ]; then
  FOUND_CTL=0
  if command -v amixer >/dev/null 2>&1; then
    for c in 'Capture' 'Mic' 'Internal Mic' 'Front Mic' 'ADC'; do
      SGET=$(amixer -c 0 sget "$c" 2>/dev/null) || continue
      printf '%s\n' "$SGET" | grep -q 'Capture' || continue
      FOUND_CTL=1
      if [ -n "${AAHU_MIC_VOL:-}" ]; then
        amixer -c 0 -q sset "$c" capture cap "$AAHU_MIC_VOL" 2>/dev/null || true
      elif ! printf '%s\n' "$SGET" | grep 'Capture' | grep -q '\[[1-9][0-9]*%\]'; then
        amixer -c 0 -q sset "$c" capture cap 80% 2>/dev/null || true
      else
        amixer -c 0 -q sset "$c" cap 2>/dev/null || true
      fi
    done
    if [ -n "${AAHU_MIC_VOL:-}" ]; then
      amixer -c 0 -q sset 'Digital' capture cap "$AAHU_MIC_VOL" 2>/dev/null || true
    fi
  fi
  # Cache unconditionally after 1-time probe so real-car card 0 (no analog capture ctls) never forks 5x per open
  rm -f /tmp/aa-mic-inited
  : > /tmp/aa-mic-inited 2>/dev/null || true
fi

MLOG=/rw_data/aahu/mic-diag.log
if [ -f "$MLOG" ] && [ "$(wc -c < "$MLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$MLOG" > "$MLOG.tmp" 2>/dev/null && mv -f "$MLOG.tmp" "$MLOG" 2>/dev/null
fi

run_rec() {
  RDEV="$1"
  rm -f "$RCF"
  echo "$(date 2>/dev/null) [aa-mic] opening $RDEV" >> "$MLOG" 2>/dev/null
  { ( arecord -q -D "$RDEV" -t raw -f S16_LE -r 16000 -c 1 - 1>&3 3>&-; echo $? > "$RCF" ) 2>&1 \
    | awk '!/pcm\.c:24/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-mic-err.log"; close("/tmp/aa-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
  RVAL=$(cat "$RCF" 2>/dev/null || echo 1)
  rm -f "$RCF"
  return "$RVAL"
}

rm -f /tmp/aa-mic-err.log
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
run_rec "$DEV"
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))

if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && [ "$DEV" = "plughw:0,0" ]; then
  echo "[aa-mic] plughw:0,0 failed (rc=$RC dt=${DT}s), trying fallback plughw:1,0" >> /tmp/aa-mic-err.log 2>/dev/null
  echo "$(date 2>/dev/null) [aa-mic] $DEV failed rc=$RC dt=${DT}s -> fallback plughw:1,0" >> "$MLOG" 2>/dev/null
  run_rec "plughw:1,0"
  RC=$?
fi
exit "$RC"
