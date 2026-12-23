#!/bin/sh
# CarPlay vehicle microphone capture wrapper (v7.7, shares Android Auto's mic auto-selection):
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
  rm -f "$RCF" "${RCF}.ar"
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

REC_RATE=16000
REC_FMT=S16_LE
case "$DEV" in
  S16_BE:48000:*)
    REC_FMT=S16_BE; REC_RATE=48000; DEV="${DEV#S16_BE:48000:}"
    ;;
  S16_BE:16000:*)
    REC_FMT=S16_BE; REC_RATE=16000; DEV="${DEV#S16_BE:16000:}"
    ;;
  48000:*)
    REC_RATE=48000; DEV="${DEV#48000:}"
    ;;
esac
# Never use known bad-clock digital-noise subdevice plughw:1,0,3 at 16kHz LE (returns 3x rate rms=20852)
if [ "$DEV" = "plughw:1,0,3" ] && [ "$REC_RATE" = "16000" ] && [ "$REC_FMT" = "S16_LE" ] && [ -z "${DHCP_MIC_DEV:-}" ] && [ ! -r /rw_data/dhcp/mic-dev ] && [ ! -r /rw_data/aahu/mic-dev ]; then
  DEV="plughw:1,0"
fi

# Enable IEC958 Capture Switch ONLY when card 0 numid=10 is confirmed to be IEC958 and currently off.
# Arm IEC_RESTORE=1 BEFORE cset on so SIGTERM mid-cset still restores it to off!
if [ "$DEV" = "plughw:0,1" ] && command -v amixer >/dev/null 2>&1; then
  CGET=$(amixer -c 0 cget numid=10 2>/dev/null || true)
  if printf '%s\n' "$CGET" | grep -q 'IEC958' && printf '%s\n' "$CGET" | grep -q 'values=off'; then
    IEC_RESTORE=1
    amixer -c 0 -q cset numid=10 on >/dev/null 2>&1 || IEC_RESTORE=0
  fi
fi

run_rec() {
  RDEV="$1"
  RRATE="${2:-16000}"
  RFMT="${3:-S16_LE}"
  rm -f "$RCF" "${RCF}.ar"
  echo "$(date 2>/dev/null) [cp-mic] opening $RDEV rate=$RRATE fmt=$RFMT" >> "$MLOG" 2>/dev/null
  if [ "$RRATE" = "48000" ] || [ "$RFMT" = "S16_BE" ]; then
    DECIM=1
    [ "$RRATE" = "48000" ] && DECIM=3
    IN_END="<"
    [ "$RFMT" = "S16_BE" ] && IN_END=">"
    { ( ( arecord -q -D "$RDEV" -t raw -f S16_LE -r "$RRATE" -c 1 --period-time=32000 --buffer-time=128000 - 2>&4 3>&- 4>&-; echo $? > "${RCF}.ar" ) \
        | python -c 'import os,signal,struct,sys; signal.signal(signal.SIGPIPE,signal.SIG_DFL); dec=int(sys.argv[1]); endi=sys.argv[2]; b=""; rf=sys.stdin.fileno(); wf=sys.stdout.fileno(); step=2*dec
while True:
 c=os.read(rf,3072)
 if not c: break
 b+=c; n=(len(b)//step)*step
 if n:
  v=struct.unpack("%s%dh"%(endi,n//2),b[:n]); b=b[n:]
  out=v if dec==1 else [(v[i]+v[i+1]+v[i+2])//3 for i in range(0,len(v),3)]
  os.write(wf,struct.pack("<%dh"%len(out),*out))' "$DECIM" "$IN_END" 1>&3 2>/dev/null 3>&- 4>&-; echo $? > "$RCF" ) 4>&1 \
      | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/cp-mic-err.log"; close("/tmp/cp-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
    ARVAL=$(cat "${RCF}.ar" 2>/dev/null || echo 1)
    PYVAL=$(cat "$RCF" 2>/dev/null || echo 1)
    rm -f "$RCF" "${RCF}.ar"
    [ "$ARVAL" = "0" ] && return "$PYVAL"
    return "$ARVAL"
  else
    { ( arecord -q -D "$RDEV" -t raw -f S16_LE -r 16000 -c 1 --period-time=32000 --buffer-time=128000 - 1>&3 3>&-; echo $? > "$RCF" ) 2>&1 \
      | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/cp-mic-err.log"; close("/tmp/cp-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
    RVAL=$(cat "$RCF" 2>/dev/null || echo 1)
    rm -f "$RCF"
    return "$RVAL"
  fi
}

rm -f /tmp/cp-mic-err.log
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
run_rec "$DEV" "$REC_RATE" "$REC_FMT"
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))

if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && { [ "$DEV" != "plughw:1,0" ] || [ "$REC_RATE" != "16000" ] || [ "$REC_FMT" != "S16_LE" ]; }; then
  echo "[cp-mic] $DEV (r=$REC_RATE f=$REC_FMT) failed (rc=$RC dt=${DT}s), trying fallback plughw:1,0" >> /tmp/cp-mic-err.log 2>/dev/null
  echo "$(date 2>/dev/null) [cp-mic] $DEV r=$REC_RATE f=$REC_FMT failed rc=$RC dt=${DT}s -> fallback plughw:1,0" >> "$MLOG" 2>/dev/null
  cleanup_mic
  # Restore INT/TERM trap after cleanup_mic so fallback stop is immediate (no 400ms SIGKILL delay)
  trap 'cleanup_mic; exit 0' INT TERM
  run_rec "plughw:1,0" 16000 S16_LE
  RC=$?
fi
exit "$RC"
