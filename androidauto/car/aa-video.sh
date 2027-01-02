#!/bin/sh
# Android Auto video sink wrapper (v7.5-beta: VA-API -> native FFmpeg 4.4 XvShm -> legacy gst-launch):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. force-aspect-ratio=false so 800x480 stretches cleanly to 1280x720 with 0px touch offset.
# 3. Writes /tmp/aa-active-dec (vaapi|native|gst) so aahu.c routes stalls/errors accurately.
# 4. Persists diagnostics to /rw_data/aahu/video-mode.log (rotated at 32KB).
# 5. Native dh-h264dec kill-switch: /rw_data/aahu/disable-nativedec or /navi/AA_INSTALL/disable-nativedec.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${AAHU_VIDEO_CUSTOM:-}" ]; then
  printf 'custom\n' > /tmp/aa-active-dec.tmp 2>/dev/null && mv -f /tmp/aa-active-dec.tmp /tmp/aa-active-dec 2>/dev/null || true
  exec sh -c "$AAHU_VIDEO_CUSTOM"
fi

set_active_dec() {
  printf '%s\n' "$1" > /tmp/aa-active-dec.tmp 2>/dev/null && mv -f /tmp/aa-active-dec.tmp /tmp/aa-active-dec 2>/dev/null || true
}

VLOG=/rw_data/aahu/video-mode.log
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi

ACT_RES=720p
if [ -r /tmp/aa-active-res ]; then
  R=$(cat /tmp/aa-active-res 2>/dev/null)
  case "$R" in 480*) ACT_RES=480p ;; *) ACT_RES=720p ;; esac
fi

# 1. Legacy GStreamer VA-API is opt-in ONLY (/rw_data/aahu/enable-vaapi): real-car EMGD 1.18
#    libva 0.32.0 vaapidecode crashes with SIGSEGV (rc=137), so default straight to native dh-h264dec!
if [ "$ACT_RES" = "720p" ] \
   && [ -e /rw_data/aahu/enable-vaapi ] \
   && [ -f /tmp/aa-has-vaapi ] \
   && [ ! -f /tmp/aa-hwdec-failed ] \
   && [ ! -e /rw_data/aahu/disable-hwdec ] \
   && [ ! -e /navi/AA_INSTALL/disable-hwdec ]; then
  T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  set_active_dec vaapi
  echo "$(date 2>/dev/null) trying 720p VA-API: vaapidecode ! vaapidownload ! xvimagesink" >> "$VLOG" 2>/dev/null
  nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! vaapidecode ! vaapidownload ! xvimagesink sync=false qos=false force-aspect-ratio=false 2>>"$VLOG"
  RC=$?
  T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  DT=$((T1 - T0))
  if [ "$RC" -eq 0 ] && [ "$DT" -ge 5 ]; then
    exit 0
  fi
  echo "hwdec_exit rc=$RC dt=$DT" > /tmp/aa-hwdec-failed 2>/dev/null
  echo "$(date 2>/dev/null) VA-API failed (rc=$RC dt=${DT}s) -> exiting so aahu restarts clean SW from SPS/PPS+IDR" >> "$VLOG" 2>/dev/null
  exit 1
fi

# 1b. Stock Intel EMGD HW H.264 pipeline (MixVideoDecoderH264 ! MixVideoSink sync=false).
#     On by default since R1.4.24. Off: disable-mixvideo in /rw_data/aahu or /navi/AA_INSTALL, or AAHU_MIXVIDEO=0.
#     Auto-blacklists for the rest of this boot (/tmp/aa-mixvideo-failed) and falls back to dh-h264dec
#     if gst-launch crashes, exits quickly (<5s) without SIGTERM/SIGINT, or stalls (3s watchdog in aahu).
MIX_REQ=1
if [ "${AAHU_MIXVIDEO:-1}" = "0" ] \
   || [ -e /rw_data/aahu/disable-mixvideo ] \
   || [ -e /navi/AA_INSTALL/disable-mixvideo ]; then
  MIX_REQ=0
fi
if [ "$MIX_REQ" = 1 ] \
   && [ ! -f /tmp/aa-mixvideo-failed ] \
   && [ ! -e /rw_data/aahu/disable-hwdec ] \
   && [ ! -e /navi/AA_INSTALL/disable-hwdec ] \
   && { [ -f /tmp/aa-has-mixvideo ] || [ ! -f /tmp/aa-gst-probed ]; }; then
  T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  set_active_dec mixvideo
  MIXWIN="$D/libdh-mixwin.so"
  [ -r "$MIXWIN" ] || MIXWIN=/rw_data/aahu/libdh-mixwin.so
  echo "$(date 2>/dev/null) trying MixVideo ($ACT_RES): h264parse ! MixVideoDecoderH264 ! MixVideoSink sync=false (mixwin=$([ -r "$MIXWIN" ] && echo 1 || echo 0))" >> "$VLOG" 2>/dev/null
  if [ -r "$MIXWIN" ]; then
    LD_PRELOAD="$MIXWIN" nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! h264parse ! video/x-h264 ! MixVideoDecoderH264 ! MixVideoSink sync=false 2>>"$VLOG"
  else
    nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! h264parse ! video/x-h264 ! MixVideoDecoderH264 ! MixVideoSink sync=false 2>>"$VLOG"
  fi
  RC=$?
  T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  DT=$((T1 - T0))
  # Exit 0/130/143 may be a clean intentional stop (HOME/camera/disconnect); unintentional rc=0
  # is always blacklisted by aahu.c (which knows intentional==0), while non-zero crashes blacklist here too.
  case "$RC" in
    0|130|143) [ "$DT" -ge 5 ] && rm -f /tmp/aa-mixvideo-retried; exit 0 ;;
  esac
  # The video chip can refuse an opening ("Failed to init mixvideo", once in the car, the next 20 starts were fine).
  # One more try before the rest of this boot goes without it: with this name the daemon only restarts the sink.
  if [ "$DT" -lt 5 ] && [ ! -e /tmp/aa-mixvideo-retried ]; then
    : > /tmp/aa-mixvideo-retried 2>/dev/null
    set_active_dec mixvideo_retry
    echo "$(date 2>/dev/null) MixVideo did not start (rc=$RC dt=${DT}s) -> one more try" >> "$VLOG" 2>/dev/null
    exit 1
  fi
  printf 'mixvideo_rc=%s_dt=%s\n' "$RC" "$DT" > /tmp/aa-mixvideo-failed.tmp 2>/dev/null && mv -f /tmp/aa-mixvideo-failed.tmp /tmp/aa-mixvideo-failed 2>/dev/null || true
  echo "$(date 2>/dev/null) MixVideo failed (rc=$RC dt=${DT}s) -> blacklisted for boot, falling back to dh-h264dec" >> "$VLOG" 2>/dev/null
  exit 1
fi

# 2. Try standalone native FFmpeg 4.4.9 SSSE3 + XvShm decoder (BOTH 720p and 480p)
if [ -x "$D/dh-h264dec" ] \
   && [ ! -f /tmp/aa-nativedec-failed ] \
   && [ ! -e /rw_data/aahu/disable-nativedec ] \
   && [ ! -e /navi/AA_INSTALL/disable-nativedec ]; then
  set_active_dec native
  echo "$(date 2>/dev/null) running native ($ACT_RES): dh-h264dec -w 1280 -h 720 -t 1 -l nonref (nice=0)" >> "$VLOG" 2>/dev/null
  nice -n 0 "$D/dh-h264dec" -w 1280 -h 720 -t 1 -l nonref 2>>"$VLOG"
  RC=$?
  case "$RC" in
    0|143|130)
      rm -f /tmp/aa-nativedec-transient 2>/dev/null || true
      exit 0
      ;;
    31)
      echo "$(date 2>/dev/null) dh-h264dec transient restart (rc=31) -> keeping native enabled" >> "$VLOG" 2>/dev/null
      exit 31
      ;;
    21|23|30)
      if [ -f /tmp/aa-nativedec-transient ]; then
        printf 'native_rc=%s_twice\n' "$RC" > /tmp/aa-nativedec-failed.tmp 2>/dev/null && mv -f /tmp/aa-nativedec-failed.tmp /tmp/aa-nativedec-failed 2>/dev/null || true
        echo "$(date 2>/dev/null) dh-h264dec transient rc=$RC twice -> disabled for boot, restarting into gst-launch" >> "$VLOG" 2>/dev/null
      else
        : > /tmp/aa-nativedec-transient 2>/dev/null || true
        echo "$(date 2>/dev/null) dh-h264dec transient rc=$RC (1st strike) -> retrying native" >> "$VLOG" 2>/dev/null
      fi
      exit 1
      ;;
    *)
      printf 'native_rc=%s\n' "$RC" > /tmp/aa-nativedec-failed.tmp 2>/dev/null && mv -f /tmp/aa-nativedec-failed.tmp /tmp/aa-nativedec-failed 2>/dev/null || true
      echo "$(date 2>/dev/null) dh-h264dec failed (rc=$RC) -> disabled for boot, restarting into gst-launch" >> "$VLOG" 2>/dev/null
      exit 1
      ;;
  esac
fi

# 3. Legacy gst-launch-0.10 fallback (ffdec_h264 -> xvimagesink -> ximagesink)
DEC_OPT=""
if [ -r /tmp/aa-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/aa-gst-dec.opt 2>/dev/null)
elif command -v gst-inspect-0.10 >/dev/null 2>&1; then
  INS=$(gst-inspect-0.10 ffdec_h264 2>/dev/null || true)
  printf '%s\n' "$INS" | grep -q 'max-threads' && DEC_OPT="max-threads=2"
  printf '%s\n' "$INS" | grep -q 'direct-rendering' && DEC_OPT="${DEC_OPT:+$DEC_OPT }direct-rendering=true"
fi
set_active_dec gst
echo "$(date 2>/dev/null) running legacy SW ($ACT_RES): ffdec_h264 $DEC_OPT ! xvimagesink (nice=0, force-aspect-ratio=false)" >> "$VLOG" 2>/dev/null
nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false force-aspect-ratio=false \
  || exec nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! videoscale ! ximagesink sync=false qos=false force-aspect-ratio=false
