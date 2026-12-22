#!/bin/sh
# iPhone USB Mirror video sink wrapper (beta-v1.0):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Uses force-aspect-ratio=true (MANDATORY so 9:19.5 portrait iPhones display cleanly with
#    pillarboxes instead of stretching 3.85x sideways!).
# 3. Defaults to software ffdec_h264 (zero MSVDX hardware contention with AppCamera).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${IMIRROR_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$IMIRROR_VIDEO_CUSTOM"
fi
DEC_OPT=""
if [ -r /tmp/im-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/im-gst-dec.opt 2>/dev/null)
elif command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
  DEC_OPT="max-threads=2"
fi
nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false force-aspect-ratio=true \
  || exec nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! videoscale ! ximagesink sync=false qos=false force-aspect-ratio=true
