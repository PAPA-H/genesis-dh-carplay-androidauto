#!/bin/sh
# imirror launcher on the head unit (/rw_data/imirror).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
LOG=${IMIRROR_LOG:-/rw_data/imirror/imirror.log}
exec 2>>"$LOG"
export DISPLAY=:0
for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
  P=$(pidof $app 2>/dev/null | cut -d' ' -f1)
  [ -n "$P" ] && [ -r "/proc/$P/environ" ] || continue
  rm -f /tmp/.im-xenv.$$
  tr '\0' '\n' < "/proc/$P/environ" | grep -E '^(DISPLAY|XAUTHORITY|DBUS_SESSION_BUS_ADDRESS)=' > /tmp/.im-xenv.$$ 2>/dev/null
  while IFS= read -r kv; do [ -n "$kv" ] && export "$kv"; done < /tmp/.im-xenv.$$
  rm -f /tmp/.im-xenv.$$
  [ -n "${XAUTHORITY:-}" ] && break
done
[ -z "${XAUTHORITY:-}" ] && [ -r /home/meego/.Xauthority ] && export XAUTHORITY=/home/meego/.Xauthority
[ -f "$D/imirror.conf" ] && . "$D/imirror.conf"

GST_DIR="$D/.gst"
mkdir -p "$GST_DIR" "$D/lockdown"
chmod 700 "$GST_DIR" "$D/lockdown" 2>/dev/null || true
export GST_REGISTRY="$GST_DIR/im-registry.bin"
for p in coreelements ffmpeg ffmpegcolorspace ximagesink xvimagesink videoscale typefindfunctions videoparsersbad h264parse; do
  [ -e "/usr/lib/gstreamer-0.10/libgst$p.so" ] && [ ! -L "$GST_DIR/libgst$p.so" ] && ln -sf "/usr/lib/gstreamer-0.10/libgst$p.so" "$GST_DIR/" 2>/dev/null
done
export GST_PLUGIN_SYSTEM_PATH="$GST_DIR"
if [ ! -f /tmp/im-gst-probed ]; then
  DEC_OPT=""
  if command -v gst-inspect-0.10 >/dev/null 2>&1 && gst-inspect-0.10 ffdec_h264 2>/dev/null | grep -q 'max-threads'; then
    DEC_OPT="max-threads=2"
  fi
  printf '%s' "$DEC_OPT" > /tmp/im-gst-dec.opt.tmp 2>/dev/null && mv -f /tmp/im-gst-dec.opt.tmp /tmp/im-gst-dec.opt 2>/dev/null
  : > /tmp/im-gst-probed 2>/dev/null || true
fi

EV=${IMIRROR_TOUCH:-$(awk '
  /^N: Name=/{n=($0 ~ /[Tt]ablet|[Tt]ouch|[Mm]xt|[Aa]tmel|TRAIS|[Tt]rais|_ts/); ev=""; has_abs=0}
  /^H: Handlers=/{if(match($0, /event[0-9]+/)) ev=substr($0, RSTART, RLENGTH)}
  /^B: ABS=/{has_abs=1}
  /^$/{
    if(ev != "" && n && first_name == "") first_name=ev
    if(ev != "" && has_abs && first_abs == "") first_abs=ev
  }
  END{
    if(ev != "" && n && first_name == "") first_name=ev
    if(ev != "" && has_abs && first_abs == "") first_abs=ev
    if(first_name != "") print first_name; else if(first_abs != "") print first_abs
  }
' /proc/bus/input/devices)}

SCR=${IMIRROR_SCREEN:-1280x720}
SW=${SCR%x*}
SH=${SCR#*x}
REQ_RES=${IMIRROR_DISPLAY_SIZE:-1280x720}
RW=${REQ_RES%x*}
RH=${REQ_RES#*x}

FIFO=/tmp/im.fifo
STATUS=/tmp/im-status.txt
rm -f "$FIFO" "$STATUS"
mkfifo -m 0600 "$FIFO" 2>/dev/null

if [ -x "$D/im-ui.py" ] && [ -x /usr/bin/python ]; then
  ( /usr/bin/python "$D/im-ui.py" "$$" "$FIFO" "${EV:+/dev/input/$EV}" "$SW" "$SH" "$D/im-ui.log" "$STATUS" </dev/null >>"$D/im-ui.log" 2>&1 & )
fi

if [ -n "${IMIRROR_VIDEO:-}" ]; then
  export IMIRROR_VIDEO_CUSTOM="$IMIRROR_VIDEO"
fi
exec "$D/imirror" -u -D DHSwitchHostIM -P "$FIFO" -L "$D/lockdown" -S "$STATUS" -W "$RW" -H "$RH" -V "$D/im-video.sh" >>"$LOG" 2>&1
