#!/bin/sh
# aahu launcher on the head unit (car: /rw_data/aahu). Paths are relative to this script's folder.
# Settings can be overridden in <folder>/aahu.conf (sourced if present).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
LOG=${AAHU_LOG:-/tmp/aahu.log}
exec 2>>"$LOG"
export DISPLAY=:0
FOUND_APP=""
for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
  P=$(pidof $app 2>/dev/null | cut -d' ' -f1)
  [ -n "$P" ] && [ -r "/proc/$P/environ" ] || continue
  rm -f /tmp/.aa-xenv.$$
  tr '\0' '\n' < "/proc/$P/environ" | grep -E '^(DISPLAY|XAUTHORITY|DBUS_SESSION_BUS_ADDRESS)=' > /tmp/.aa-xenv.$$ 2>/dev/null
  while IFS= read -r kv; do
    [ -n "$kv" ] && export "$kv"
  done < /tmp/.aa-xenv.$$
  rm -f /tmp/.aa-xenv.$$
  FOUND_APP="$app"
  [ -n "${XAUTHORITY:-}" ] && break
done
[ -z "${XAUTHORITY:-}" ] && [ -r /home/meego/.Xauthority ] && export XAUTHORITY=/home/meego/.Xauthority
[ -f "$D/aahu.conf" ] && . "$D/aahu.conf"
echo "$(date) start from $D; X: DISPLAY=$DISPLAY XAUTHORITY=$XAUTHORITY (from ${FOUND_APP:-none})" >&2

GST_DIR="$D/.gst"
mkdir -p "$GST_DIR"
chmod 700 "$GST_DIR" 2>/dev/null || true
export GST_REGISTRY="$GST_DIR/aa-registry.bin"
for p in coreelements ffmpeg ffmpegcolorspace ximagesink xvimagesink videoscale typefindfunctions videoparsersbad h264parse vaplugin mixvideoplugin; do
  [ -e "/usr/lib/gstreamer-0.10/libgst$p.so" ] && ln -sf "/usr/lib/gstreamer-0.10/libgst$p.so" "$GST_DIR/" 2>/dev/null
done
for vp in /usr/lib/gstreamer-0.10/libgst*vaapi*.so; do
  [ -e "$vp" ] && ln -sf "$vp" "$GST_DIR/" 2>/dev/null
done
export GST_PLUGIN_SYSTEM_PATH="$GST_DIR"
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-emgd}

EV=${AAHU_TOUCH:-$(awk '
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
echo "touch device: ${EV:-none}" >&2

SCR=${AAHU_SCREEN:-1280x720}
W=${SCR%x*}
H=${SCR#*x}
FIFO=/tmp/aa.fifo
rm -f "$FIFO"
mkfifo -m 0600 "$FIFO" 2>/dev/null

# Start floating [Android Auto] button + VideoFocus kickstarter + MT Protocol B touch bridge
if [ -x "$D/dh-ui.py" ] && [ -x /usr/bin/python ]; then
  /usr/bin/python "$D/dh-ui.py" aa "$$" "$FIFO" "${EV:+/dev/input/$EV}" "$W" "$H" "$D/dh-ui.log" "$LOG" 0 </dev/null >>"$D/dh-ui.log" 2>&1 &
fi

TR="-s /dev/ttyS0"
[ -e "$D/use-usb" ] && TR="-u"
echo "transport: $TR" >&2

export AAHU_VOICE_DEV=${AAHU_VOICE_DEV:-plughw:0,0}
export AAHU_MIC_DEV=${AAHU_MIC_DEV:-plughw:0,0}
SPEECH="$D/aa-voice.sh speech"
SYSTEM="$D/aa-voice.sh system"

if [ -n "${AAHU_VIDEO:-}" ]; then
  export AAHU_VIDEO_CUSTOM="$AAHU_VIDEO"
fi
VIDEO="$D/aa-video.sh"

APP=${AAHU_APP-DHSwitchHost}
DOPT=""
[ -n "$APP" ] && DOPT="-D $APP"
QUIET=${AAHU_QUIET:--q}
# Disable Linux 2.6.37 USB autosuspend so phone USB link is never suspended mid-session
for pc in /sys/bus/usb/devices/*/power/control; do [ -w "$pc" ] && echo on > "$pc" 2>/dev/null; done
for pa in /sys/bus/usb/devices/*/power/autosuspend; do [ -w "$pa" ] && echo -1 > "$pa" 2>/dev/null; done

echo "video: $VIDEO (${AAHU_VIDEO_CUSTOM:-auto xv->ximage})" >&2
echo "front app: ${APP:-<always shown>} (fifo=$FIFO)" >&2
MIC_OPT=""
if [ -x "$D/aa-mic.sh" ] && [ ! -e "$D/disable-mic" ] && [ ! -e /navi/AA_INSTALL/disable-mic ]; then
  MIC_OPT="$D/aa-mic.sh"
  echo "mic capture: $MIC_OPT (dev=${AAHU_MIC_DEV:-plughw:0,0})" >&2
fi
if [ -x "$D/aa-hud.py" ] && [ -x /usr/bin/python ] && [ ! -e "$D/disable-hud" ] && [ ! -e /navi/AA_INSTALL/disable-hud ]; then
  echo "hud helper: $D/aa-hud.py (enabled)" >&2
  if [ -n "$MIC_OPT" ]; then
    exec "$D/aahu" $TR $QUIET $DOPT -P "$FIFO" \
      -V "$VIDEO" -S "$SPEECH" -Y "$SYSTEM" -M "/usr/bin/python $D/aa-mix.py" -N "/usr/bin/python $D/aa-hud.py" -I "$MIC_OPT" \
      >>"$LOG" 2>&1
  else
    exec "$D/aahu" $TR $QUIET $DOPT -P "$FIFO" \
      -V "$VIDEO" -S "$SPEECH" -Y "$SYSTEM" -M "/usr/bin/python $D/aa-mix.py" -N "/usr/bin/python $D/aa-hud.py" \
      >>"$LOG" 2>&1
  fi
else
  if [ -n "$MIC_OPT" ]; then
    exec "$D/aahu" $TR $QUIET $DOPT -P "$FIFO" \
      -V "$VIDEO" -S "$SPEECH" -Y "$SYSTEM" -M "/usr/bin/python $D/aa-mix.py" -I "$MIC_OPT" \
      >>"$LOG" 2>&1
  else
    exec "$D/aahu" $TR $QUIET $DOPT -P "$FIFO" \
      -V "$VIDEO" -S "$SPEECH" -Y "$SYSTEM" -M "/usr/bin/python $D/aa-mix.py" \
      >>"$LOG" 2>&1
  fi
fi
