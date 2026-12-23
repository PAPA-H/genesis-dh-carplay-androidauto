#!/bin/sh
# CarPlay vehicle microphone capture wrapper (v7.6, shares Android Auto's mic auto-selection):
# 1. dhcp closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Records at once and NEVER probes (a Siri press may last only 1s). A running boot probe of
#    aa-mic.sh (/tmp/aa-mic-probe.pid) is stopped first so Siri never races it.
# 3. Device priority: DHCP_MIC_DEV env (only if set) -> /rw_data/dhcp/mic-dev -> /rw_data/aahu/mic-dev
#    -> /tmp/aa-mic-best-dev (AA 8-path boot probe) -> plughw:1,0.  (plughw:0,0 delivers peak=0 forever.)
# 4. plughw:0,1 (Cirrus Digital) needs the IEC958 Capture Switch (numid=10): turned on ONLY while
#    recording and put back to off on EXIT/INT/TERM (same lifecycle as aa-mic.sh).
# 5. Filters LGE libasound pcm.c:24/pcm.c:67 stderr spam into /tmp/cp-mic-err.log (<= 80 lines);
#    device opens/fallbacks go to /rw_data/dhcp/mic-diag.log (rotated at 32KB).
# 6. A chosen device that fails within 2s (and is not plughw:1,0) falls back to plughw:1,0.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
MLOG=/rw_data/dhcp/mic-diag.log
if [ -f "$MLOG" ] && [ "$(wc -c < "$MLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$MLOG" > "$MLOG.tmp" 2>/dev/null && mv -f "$MLOG.tmp" "$MLOG" 2>/dev/null
fi

# Give runtime recording strict priority over any in-flight boot probe (validate cmdline before SIGTERM!)
if [ -r /tmp/aa-mic-probe.pid ]; then
  PPID_PR=$(head -n 1 /tmp/aa-mic-probe.pid 2>/dev/null | tr -d ' \t\r\n')
  case "$PPID_PR" in
    ''|*[!0-9]*) ;;
    *)
      if [ -r "/proc/$PPID_PR/cmdline" ] && tr '\0' ' ' < "/proc/$PPID_PR/cmdline" 2>/dev/null | grep -qE 'python|aa-mic'; then
        kill -TERM "$PPID_PR" 2>/dev/null || true
        i=0
        while [ "$i" -lt 10 ] && kill -0 "$PPID_PR" 2>/dev/null; do
          sleep 0.05 2>/dev/null || usleep 50000 2>/dev/null || sleep 1
          i=$((i + 1))
        done
      fi
      ;;
  esac
fi

RCF="/tmp/cp-mic-rc.$$"
IEC_RESTORE=0
cleanup_mic() {
  # Ignore INT/TERM while restoring IEC958 so a process-group SIGTERM cannot kill amixer mid-cset!
  trap '' INT TERM
  rm -f "$RCF"
  if [ "$IEC_RESTORE" -eq 1 ]; then
    amixer -c 0 -q cset numid=10 off >/dev/null 2>&1 || true
    IEC_RESTORE=0
  fi
}
trap 'cleanup_mic' EXIT
trap 'cleanup_mic; exit 0' INT TERM

DEV="${DHCP_MIC_DEV:-}"
if [ -z "$DEV" ] && [ -r /rw_data/dhcp/mic-dev ]; then
  DEV=$(head -n 1 /rw_data/dhcp/mic-dev 2>/dev/null | tr -d ' \t\r\n')
fi
if [ -z "$DEV" ] && [ -r /rw_data/aahu/mic-dev ]; then
  DEV=$(head -n 1 /rw_data/aahu/mic-dev 2>/dev/null | tr -d ' \t\r\n')
fi
if [ -z "$DEV" ] && [ -r /tmp/aa-mic-best-dev ]; then
  read -r DEV < /tmp/aa-mic-best-dev || true
fi
[ -n "$DEV" ] || DEV="plughw:1,0"

# One-time card 0 capture-gain init per boot (only useful for the card 0 paths)
case "$DEV" in
  plughw:0,*)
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
    ;;
esac

if [ "$DEV" = "plughw:0,1" ] && command -v amixer >/dev/null 2>&1; then
  if amixer -c 0 cget numid=10 2>/dev/null | grep -q 'values=off'; then
    amixer -c 0 -q cset numid=10 on >/dev/null 2>&1 && IEC_RESTORE=1
  fi
fi

run_rec() {
  RDEV="$1"
  rm -f "$RCF"
  echo "$(date 2>/dev/null) [cp-mic] opening $RDEV" >> "$MLOG" 2>/dev/null
  { ( arecord -q -D "$RDEV" -t raw -f S16_LE -r 16000 -c 1 - 1>&3 3>&-; echo $? > "$RCF" ) 2>&1 \
    | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/cp-mic-err.log"; close("/tmp/cp-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
  RVAL=$(cat "$RCF" 2>/dev/null || echo 1)
  rm -f "$RCF"
  return "$RVAL"
}

rm -f /tmp/cp-mic-err.log
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
run_rec "$DEV"
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))

if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && [ "$DEV" != "plughw:1,0" ]; then
  echo "[cp-mic] $DEV failed (rc=$RC dt=${DT}s), trying fallback plughw:1,0" >> /tmp/cp-mic-err.log 2>/dev/null
  echo "$(date 2>/dev/null) [cp-mic] $DEV failed rc=$RC dt=${DT}s -> fallback plughw:1,0" >> "$MLOG" 2>/dev/null
  cleanup_mic
  run_rec "plughw:1,0"
  RC=$?
fi
exit "$RC"
