#!/bin/sh
# Android Auto video sink wrapper (v7.5-beta: HD 720p default, user HD/480 toggle, NEVER auto-480p):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. force-aspect-ratio=false so 800x480 stretches cleanly to 1280x720 with 0px touch offset.
# 3. Persists diagnostics to /rw_data/aahu/video-mode.log (survives reboot, rotated at 32KB).
# 4. Runs gst-launch-0.10 at nice -n 0 so audio (nice -n -10) and touch (-5) ALWAYS preempt video!
# 5. On 720p HD, tries VA-API (vaapidecode ! vaapidownload ! xvimagesink) first; if it fails (<5s
#    or non-zero), sets ONLY /tmp/aa-hwdec-failed and stays in 720p SW ffdec_h264 (never drops to 480p!).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${AAHU_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$AAHU_VIDEO_CUSTOM"
fi

VLOG=/rw_data/aahu/video-mode.log
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi

ACT_RES=720p
if [ -r /tmp/aa-active-res ]; then
  R=$(cat /tmp/aa-active-res 2>/dev/null)
  case "$R" in 480*) ACT_RES=480p ;; *) ACT_RES=720p ;; esac
fi

DEC_OPT=""
if [ -r /tmp/aa-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/aa-gst-dec.opt 2>/dev/null)
elif command -v gst-inspect-0.10 >/dev/null 2>&1; then
  INS=$(gst-inspect-0.10 ffdec_h264 2>/dev/null || true)
  printf '%s\n' "$INS" | grep -q 'max-threads' && DEC_OPT="max-threads=2"
  printf '%s\n' "$INS" | grep -q 'direct-rendering' && DEC_OPT="${DEC_OPT:+$DEC_OPT }direct-rendering=true"
fi

# Try VA-API HW decode on 720p HD unless disabled or already failed this boot
if [ "$ACT_RES" = "720p" ] \
   && [ -f /tmp/aa-has-vaapi ] \
   && [ ! -f /tmp/aa-hwdec-failed ] \
   && [ ! -e /rw_data/aahu/disable-hwdec ] \
   && [ ! -e /navi/AA_INSTALL/disable-hwdec ]; then
  T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  echo "$(date 2>/dev/null) trying 720p VA-API: vaapidecode ! vaapidownload ! xvimagesink" >> "$VLOG" 2>/dev/null
  nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! vaapidecode ! vaapidownload ! xvimagesink sync=false qos=false force-aspect-ratio=false 2>>"$VLOG"
  RC=$?
  T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  DT=$((T1 - T0))
  if [ "$RC" -eq 0 ] && [ "$DT" -ge 5 ]; then
    exit 0
  fi
  echo "hwdec_exit rc=$RC dt=$DT" > /tmp/aa-hwdec-failed 2>/dev/null
  echo "$(date 2>/dev/null) VA-API failed (rc=$RC dt=${DT}s) -> exiting so aahu restarts clean 720p SW from SPS/PPS+IDR" >> "$VLOG" 2>/dev/null
  exit 1
fi

echo "$(date 2>/dev/null) running SW ($ACT_RES): ffdec_h264 $DEC_OPT ! xvimagesink (nice=0, force-aspect-ratio=false)" >> "$VLOG" 2>/dev/null
nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false force-aspect-ratio=false \
  || exec nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! videoscale ! ximagesink sync=false qos=false force-aspect-ratio=false
