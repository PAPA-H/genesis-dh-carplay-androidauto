#!/bin/sh
# Android Auto video sink wrapper:
# 1. Closes all inherited FDs >= 3 (strictly < 10 for POSIX dash safety).
# 2. Uses ffdec_h264 (auto-enabling max-threads=2 if supported) -> xvimagesink sync=false qos=false
#    (HW YUV overlay, clean colors on DH Intel EMGD) -> ximagesink fallback.
#    Queue capped at 128KB to absorb IDR keyframes without accumulating touch lag.
#    Note: EMGD vaapidecode ! vaapisink causes a pink upper-half chroma bug on real DH unit;
#    override with AAHU_VIDEO in aahu.conf only for testing.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${AAHU_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$AAHU_VIDEO_CUSTOM"
fi
DEC_OPT=""
if command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
  DEC_OPT="max-threads=2"
fi
nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false \
  || exec nice -n -3 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! ximagesink sync=false qos=false
