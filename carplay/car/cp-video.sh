#!/bin/sh
# CarPlay video sink wrapper (optimized priority + cached gst-inspect):
# 1. Closes all inherited FDs >= 3 (strictly < 10 for POSIX dash safety).
# 2. Caches ffdec_h264 options once per boot (/tmp/cp-gst-probed) instead of running gst-inspect per spawn.
# 3. Uses nice -n 0 (keeps audio at -10 above video decode on single-core Atom E6xx).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${DHCP_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$DHCP_VIDEO_CUSTOM"
fi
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
nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false \
  || exec nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=262144 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! ximagesink sync=false qos=false
