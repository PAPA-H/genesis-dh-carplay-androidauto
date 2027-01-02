#!/bin/sh
# CarPlay video sink wrapper (v7.6: shared native dh-h264dec -> legacy gst-launch):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Writes /tmp/cp-active-dec (custom|native|gst) so dhcp routes stalls/errors accurately.
# 3. Persists diagnostics to /rw_data/dhcp/video-mode.log (rotated at 32KB).
# 4. Shares /rw_data/aahu/dh-h264dec (dynamic adaptive FPS + Overlay2 single-in-flight) exactly like
#    aa-video.sh / im-video.sh. Kill switches: /tmp/cp-nativedec-failed, /rw_data/aahu/disable-nativedec,
#    /rw_data/dhcp/disable-nativedec, /navi/CP_INSTALL/disable-nativedec.
# 5. Caches ffdec_h264 options once per boot (/tmp/cp-gst-dec.opt) instead of running gst-inspect per spawn.
# 6. Uses nice -n 0 (keeps Xorg/USB RX even with decode and audio at -10 / FIFO at -5 above decode; AppNavi is at +10).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done

set_active_dec() {
  printf '%s\n' "$1" > /tmp/cp-active-dec.tmp 2>/dev/null && mv -f /tmp/cp-active-dec.tmp /tmp/cp-active-dec 2>/dev/null || true
}

if [ -n "${DHCP_VIDEO_CUSTOM:-}" ]; then
  set_active_dec custom
  exec sh -c "$DHCP_VIDEO_CUSTOM"
fi

D=$(cd "$(dirname "$0")" && pwd)
VLOG=/rw_data/dhcp/video-mode.log
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi

# Stock Intel EMGD HW H.264 pipeline (MixVideoDecoderH264 ! MixVideoSink sync=false).
# On by default since R1.4.24. Off: disable-mixvideo in /rw_data/dhcp or /navi/CP_INSTALL, or DHCP_MIXVIDEO=0.
# Auto-blacklists for the rest of this boot (/tmp/cp-mixvideo-failed) and falls back to dh-h264dec on error/stall.
MIX_REQ=1
if [ "${DHCP_MIXVIDEO:-1}" = "0" ] \
   || [ -e /rw_data/dhcp/disable-mixvideo ] \
   || [ -e /navi/CP_INSTALL/disable-mixvideo ]; then
  MIX_REQ=0
fi
if [ "$MIX_REQ" = 1 ] \
   && [ ! -f /tmp/cp-mixvideo-failed ] \
   && [ ! -e /rw_data/dhcp/disable-hwdec ] \
   && [ ! -e /navi/CP_INSTALL/disable-hwdec ] \
   && { [ -f /tmp/aa-has-mixvideo ] || [ ! -f /tmp/aa-gst-probed ]; }; then
  T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  set_active_dec mixvideo
  MIXWIN="$D/libdh-mixwin.so"
  [ -r "$MIXWIN" ] || MIXWIN=/rw_data/aahu/libdh-mixwin.so
  echo "$(date 2>/dev/null) trying CarPlay MixVideo: h264parse ! MixVideoDecoderH264 ! MixVideoSink sync=false (mixwin=$([ -r "$MIXWIN" ] && echo 1 || echo 0))" >> "$VLOG" 2>/dev/null
  if [ -r "$MIXWIN" ]; then
    LD_PRELOAD="$MIXWIN" nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! h264parse ! video/x-h264 ! MixVideoDecoderH264 ! MixVideoSink sync=false 2>>"$VLOG"
  else
    nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! h264parse ! video/x-h264 ! MixVideoDecoderH264 ! MixVideoSink sync=false 2>>"$VLOG"
  fi
  RC=$?
  T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  DT=$((T1 - T0))
  # Exit 0/130/143 may be a clean intentional stop (HOME/camera/disconnect); unintentional rc=0
  # is always blacklisted by dhcp.c (which knows intentional==0), while non-zero crashes blacklist here too.
  case "$RC" in
    0|130|143) [ "$DT" -ge 5 ] && rm -f /tmp/cp-mixvideo-retried; exit 0 ;;
  esac
  # The video chip can refuse an opening ("Failed to init mixvideo", once in the car, the next 20 starts were fine).
  # One more try before the rest of this boot goes without it: with this name the daemon only restarts the sink.
  if [ "$DT" -lt 5 ] && [ ! -e /tmp/cp-mixvideo-retried ]; then
    : > /tmp/cp-mixvideo-retried 2>/dev/null
    set_active_dec mixvideo_retry
    echo "$(date 2>/dev/null) MixVideo did not start (rc=$RC dt=${DT}s) -> one more try" >> "$VLOG" 2>/dev/null
    exit 1
  fi
  printf 'mixvideo_rc=%s_dt=%s\n' "$RC" "$DT" > /tmp/cp-mixvideo-failed.tmp 2>/dev/null && mv -f /tmp/cp-mixvideo-failed.tmp /tmp/cp-mixvideo-failed 2>/dev/null || true
  echo "$(date 2>/dev/null) CarPlay MixVideo failed (rc=$RC dt=${DT}s) -> blacklisted for boot, falling back to dh-h264dec" >> "$VLOG" 2>/dev/null
  exit 1
fi

N="$D/dh-h264dec"
[ -x "$N" ] || N=/rw_data/aahu/dh-h264dec
F=/tmp/cp-nativedec-failed
FT=/tmp/cp-nativedec-transient
if [ -x "$N" ] \
   && [ ! -f "$F" ] \
   && [ ! -e /rw_data/aahu/disable-nativedec ] \
   && [ ! -e /rw_data/dhcp/disable-nativedec ] \
   && [ ! -e /navi/CP_INSTALL/disable-nativedec ]; then
  set_active_dec native
  # Default: 1-thread low-latency decode (-t 1 -l default; CarPlay stream is nonref=0 and -T frame adds +1 frame lag).
  # Override via DHCP_DEC_OPTS in dhcp.conf if testing experimental options.
  DEC_ARGS="${DHCP_DEC_OPTS:--t 1 -l default}"
  echo "$(date 2>/dev/null) running native CarPlay: dh-h264dec -w 1280 -h 720 $DEC_ARGS (nice=0)" >> "$VLOG" 2>/dev/null
  nice -n 0 "$N" -w 1280 -h 720 $DEC_ARGS 2>>"$VLOG"
  RC=$?
  case "$RC" in
    0|130|143)
      rm -f "$FT" 2>/dev/null || true
      exit 0
      ;;
    31)
      echo "$(date 2>/dev/null) dh-h264dec transient restart (rc=31) -> keeping native enabled" >> "$VLOG" 2>/dev/null
      exit 31
      ;;
    21|23|30)
      if [ -f "$FT" ]; then
        printf 'native_rc=%s_twice\n' "$RC" > "$F.tmp" 2>/dev/null && mv -f "$F.tmp" "$F" 2>/dev/null || true
        echo "$(date 2>/dev/null) dh-h264dec transient rc=$RC twice -> disabled for boot, falling back to gst-launch" >> "$VLOG" 2>/dev/null
      else
        : > "$FT" 2>/dev/null || true
        echo "$(date 2>/dev/null) dh-h264dec transient rc=$RC (1st strike) -> retrying native" >> "$VLOG" 2>/dev/null
      fi
      exit 1
      ;;
    *)
      printf 'native_rc=%s\n' "$RC" > "$F.tmp" 2>/dev/null && mv -f "$F.tmp" "$F" 2>/dev/null || true
      echo "$(date 2>/dev/null) dh-h264dec failed (rc=$RC) -> disabled for boot, falling back to gst-launch" >> "$VLOG" 2>/dev/null
      exit 1
      ;;
  esac
fi

# Legacy gst-launch-0.10 fallback (ffdec_h264 -> xvimagesink -> ximagesink)
DEC_OPT=""
if [ -r /tmp/cp-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/cp-gst-dec.opt 2>/dev/null)
elif [ ! -f /tmp/cp-gst-probed ]; then
  if command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
    DEC_OPT="max-threads=2"
  fi
  printf '%s' "$DEC_OPT" > /tmp/cp-gst-dec.opt.tmp 2>/dev/null && mv -f /tmp/cp-gst-dec.opt.tmp /tmp/cp-gst-dec.opt 2>/dev/null
  : > /tmp/cp-gst-probed 2>/dev/null || true
fi
set_active_dec gst
echo "$(date 2>/dev/null) running legacy SW: ffdec_h264 $DEC_OPT ! xvimagesink (nice=0)" >> "$VLOG" 2>/dev/null
nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false \
  || exec nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! ximagesink sync=false qos=false
