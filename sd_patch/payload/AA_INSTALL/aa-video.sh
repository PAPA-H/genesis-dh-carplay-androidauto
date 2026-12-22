#!/bin/sh
# Android Auto video sink wrapper (v7.4: Mode B HW decode -> Mode A SW auto-fallback):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. force-aspect-ratio=false on xvimagesink/ximagesink so Mode A (800x480) stretches cleanly
#    across the full 1280x720 LCD with 0px touch offset (no 40px pillarbox bars).
# 3. Mode B (720p): tries vaapidecode ! vaapidownload ! xvimagesink first (avoids vaapisink pink bug).
#    If Mode B exits non-zero or within <5s, arms /tmp/aa-hwdec-failed + /tmp/aa-res-480p +
#    /rw_data/aahu/auto-480p and immediately falls back to ffdec_h264 while aahu renegotiates Mode A.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${AAHU_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$AAHU_VIDEO_CUSTOM"
fi

VLOG=/tmp/aa-video-mode.log
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 16384 ]; then
  tail -n 40 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi

DEC_OPT=""
if [ -r /tmp/aa-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/aa-gst-dec.opt 2>/dev/null)
elif command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
  DEC_OPT="max-threads=2"
fi

# Try Mode B (HW vaapidecode + vaapidownload -> xvimagesink) unless disabled or already failed
if [ -f /tmp/aa-has-vaapi ] \
   && [ ! -f /tmp/aa-hwdec-failed ] \
   && [ ! -f /tmp/aa-res-480p ] \
   && [ ! -e /rw_data/aahu/auto-480p ] \
   && [ ! -e /rw_data/aahu/disable-hwdec ] \
   && [ ! -e /navi/AA_INSTALL/disable-hwdec ] \
   && [ ! -e /rw_data/aahu/force-480p ] \
   && [ ! -e /navi/AA_INSTALL/force-480p ]; then
  T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  echo "$(date 2>/dev/null) trying Mode B: vaapidecode ! vaapidownload ! xvimagesink" >> "$VLOG" 2>/dev/null
  nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! vaapidecode ! vaapidownload ! xvimagesink sync=false qos=false force-aspect-ratio=false 2>>"$VLOG"
  RC=$?
  T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
  DT=$((T1 - T0))
  if [ "$RC" -eq 0 ] && [ "$DT" -ge 5 ]; then
    exit 0
  fi
  echo "hwdec_exit rc=$RC dt=$DT" > /tmp/aa-hwdec-failed 2>/dev/null
  echo "hwdec_exit rc=$RC dt=$DT" > /tmp/aa-res-480p 2>/dev/null
  echo "hwdec_exit rc=$RC dt=$DT" > /rw_data/aahu/auto-480p 2>/dev/null
  echo "$(date 2>/dev/null) Mode B failed (rc=$RC dt=${DT}s) -> fallback ffdec_h264 + arm Mode A (480p)" >> "$VLOG" 2>/dev/null
fi

echo "$(date 2>/dev/null) running SW/Mode A: ffdec_h264 $DEC_OPT ! xvimagesink (force-aspect-ratio=false)" >> "$VLOG" 2>/dev/null
nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false force-aspect-ratio=false \
  || exec nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! videoscale ! ximagesink sync=false qos=false force-aspect-ratio=false
