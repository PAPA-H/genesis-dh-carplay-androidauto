#!/bin/sh
# iPhone USB Mirror video sink wrapper (beta-v1.1: shared native dh-h264dec -k -> legacy gst-launch):
# 1. Closes inherited FDs 3..9 (strictly < 10 for POSIX dash safety).
# 2. Preserves aspect ratio (-k / force-aspect-ratio=true) so portrait iPhones display cleanly with
#    black pillarboxes instead of stretching sideways.
# 3. Shares /rw_data/aahu/dh-h264dec when installed & enabled; falls back safely to gst-launch-0.10.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
for fd in /proc/$$/fd/*; do
  f=${fd##*/}
  case "$f" in ''|*[!0-9]*) continue ;; esac
  [ "$f" -gt 2 ] && [ "$f" -lt 10 ] && eval "exec $f>&-" 2>/dev/null
done
if [ -n "${IMIRROR_VIDEO_CUSTOM:-}" ]; then
  exec sh -c "$IMIRROR_VIDEO_CUSTOM"
fi

VLOG=/rw_data/imirror/video-mode.log
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi

N=/rw_data/aahu/dh-h264dec
F=/tmp/im-nativedec-failed
FT=/tmp/im-nativedec-transient
if [ -x "$N" ] \
   && [ ! -f "$F" ] \
   && [ ! -e /rw_data/aahu/disable-nativedec ] \
   && [ ! -e /rw_data/imirror/disable-nativedec ] \
   && [ ! -e /navi/IM_INSTALL/disable-nativedec ]; then
  echo "$(date 2>/dev/null) running native mirror: dh-h264dec -w 1280 -h 720 -k -t 1 -l default (nice=0)" >> "$VLOG" 2>/dev/null
  nice -n 0 "$N" -w 1280 -h 720 -k -t 1 -l default 2>>"$VLOG"
  RC=$?
  case "$RC" in
    0|130|143)
      rm -f "$FT" 2>/dev/null || true
      exit 0
      ;;
    31)
      echo "$(date 2>/dev/null) mirror dh-h264dec transient restart (rc=31) -> keeping native enabled" >> "$VLOG" 2>/dev/null
      exit 31
      ;;
    21|23|30)
      if [ -f "$FT" ]; then
        printf 'native_rc=%s_twice\n' "$RC" > "$F.tmp" 2>/dev/null && mv -f "$F.tmp" "$F" 2>/dev/null || true
        echo "$(date 2>/dev/null) mirror dh-h264dec transient rc=$RC twice -> disabled for boot, falling back to gst" >> "$VLOG" 2>/dev/null
      else
        : > "$FT" 2>/dev/null || true
        echo "$(date 2>/dev/null) mirror dh-h264dec transient rc=$RC (1st strike) -> retrying native" >> "$VLOG" 2>/dev/null
      fi
      exit 1
      ;;
    *)
      printf 'native_rc=%s\n' "$RC" > "$F.tmp" 2>/dev/null && mv -f "$F.tmp" "$F" 2>/dev/null || true
      echo "$(date 2>/dev/null) mirror dh-h264dec failed (rc=$RC) -> disabled for boot, falling back to gst" >> "$VLOG" 2>/dev/null
      exit 1
      ;;
  esac
fi

DEC_OPT=""
if [ -r /tmp/im-gst-dec.opt ]; then
  DEC_OPT=$(cat /tmp/im-gst-dec.opt 2>/dev/null)
elif [ ! -f /tmp/im-gst-probed ]; then
  if command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
    DEC_OPT="max-threads=2"
  fi
  printf '%s' "$DEC_OPT" > /tmp/im-gst-dec.opt.tmp 2>/dev/null && mv -f /tmp/im-gst-dec.opt.tmp /tmp/im-gst-dec.opt 2>/dev/null
  : > /tmp/im-gst-probed 2>/dev/null || true
fi
nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! xvimagesink sync=false qos=false force-aspect-ratio=true \
  || exec nice -n 0 gst-launch-0.10 fdsrc fd=0 blocksize=16384 ! queue max-size-bytes=131072 max-size-buffers=0 max-size-time=0 ! h264parse ! ffdec_h264 $DEC_OPT ! ffmpegcolorspace ! videoscale ! ximagesink sync=false qos=false force-aspect-ratio=true
