#!/bin/sh
# dhcp (DH CarPlay) launcher on the head unit. Paths are relative to this script's folder.
# Settings can be overridden in <folder>/dhcp.conf (sourced if present).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
LOG=${DHCP_LOG:-/tmp/dhcp.log}
exec 2>>"$LOG"
export DISPLAY=:0
FOUND_APP=""
for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
  P=$(pidof $app 2>/dev/null | cut -d' ' -f1)
  [ -n "$P" ] && [ -r "/proc/$P/environ" ] || continue
  rm -f /tmp/.cp-xenv.$$
  tr '\0' '\n' < "/proc/$P/environ" | grep -E '^(DISPLAY|XAUTHORITY|DBUS_SESSION_BUS_ADDRESS)=' > /tmp/.cp-xenv.$$ 2>/dev/null
  while IFS= read -r kv; do
    [ -n "$kv" ] && export "$kv"
  done < /tmp/.cp-xenv.$$
  rm -f /tmp/.cp-xenv.$$
  FOUND_APP="$app"
  [ -n "${XAUTHORITY:-}" ] && break
done
[ -z "${XAUTHORITY:-}" ] && [ -r /home/meego/.Xauthority ] && export XAUTHORITY=/home/meego/.Xauthority
[ -f "$D/dhcp.conf" ] && . "$D/dhcp.conf"
echo "$(date) start from $D; X: DISPLAY=$DISPLAY XAUTHORITY=$XAUTHORITY (from ${FOUND_APP:-none})" >&2

GST_DIR="$D/.gst"
mkdir -p "$GST_DIR"
chmod 700 "$GST_DIR" 2>/dev/null || true
export GST_REGISTRY="$GST_DIR/dhcp-registry.bin"
for p in coreelements ffmpeg ffmpegcolorspace h264parse videoparsersbad videoscale typefindfunctions xvimagesink ximagesink vaplugin mixvideoplugin; do
  [ -e "/usr/lib/gstreamer-0.10/libgst$p.so" ] && ln -sf "/usr/lib/gstreamer-0.10/libgst$p.so" "$GST_DIR/" 2>/dev/null
done
for vp in /usr/lib/gstreamer-0.10/libgst*vaapi*.so; do
  [ -e "$vp" ] && ln -sf "$vp" "$GST_DIR/" 2>/dev/null
done
export GST_PLUGIN_SYSTEM_PATH="$GST_DIR"
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-emgd}

EV=${DHCP_TOUCH:-$(awk '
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

SCR=${DHCP_SCREEN:-1280x720}
export DHCP_W=${SCR%x*}
export DHCP_H=${SCR#*x}
FIFO=/tmp/cp.fifo
rm -f "$FIFO"
mkfifo -m 0600 "$FIFO" 2>/dev/null

# Start floating [CarPlay] button + VideoFocus kickstarter + vaapisink tagger + MT bridge + Exit/BT tailer
if [ -x "$D/dh-ui.py" ] && [ -x /usr/bin/python ]; then
  /usr/bin/python "$D/dh-ui.py" cp "$$" "$FIFO" "${EV:+/dev/input/$EV}" "$DHCP_W" "$DHCP_H" "$D/dh-ui.log" "$LOG" "${DHCP_BT_AUDIO:-0}" </dev/null >>"$D/dh-ui.log" 2>&1 &
fi

if [ -n "${DHCP_VIDEO:-}" ]; then
  export DHCP_VIDEO_CUSTOM="$DHCP_VIDEO"
fi
VIDEO="$D/cp-video.sh"

export DHCP_AUDIO_DEV=${DHCP_AUDIO_DEV:-plughw:0,0}
if [ "${DHCP_BT_AUDIO:-0}" = 1 ]; then
  AUDIO="exec cat >/dev/null"
else
  AUDIO=${DHCP_AUDIO:-"$D/cp-audio.sh %r %c"}
fi

export DHCP_MIC_DEV=${DHCP_MIC_DEV:-plughw:0,0}
MIC_OPT=""
if [ "${DHCP_MIC-default}" != "off" ] && [ -n "${DHCP_MIC-default}" ]; then
  if [ "${DHCP_MIC-default}" = "default" ]; then
    MIC_CMD="$D/cp-mic.sh"
  else
    MIC_CMD="$DHCP_MIC"
  fi
  MIC_OPT="-M"
fi

APP=${DHCP_APP-DHSwitchHostCP}
DOPT=""
[ -n "$APP" ] && DOPT="-D $APP"
# Disable Linux 2.6.37 USB autosuspend so CarLinkit dongle is never suspended mid-session
for pc in /sys/bus/usb/devices/*/power/control; do [ -w "$pc" ] && echo on > "$pc" 2>/dev/null; done
for pa in /sys/bus/usb/devices/*/power/autosuspend; do [ -w "$pa" ] && echo -1 > "$pa" 2>/dev/null; done

echo "video: $VIDEO (${DHCP_VIDEO_CUSTOM:-auto xv->ximage})" >&2
echo "audio: $AUDIO (bt=${DHCP_BT_AUDIO:-0})" >&2
echo "mic: ${MIC_CMD:-disabled}" >&2
echo "front app: ${APP:-<always shown>} (fifo=$FIFO)" >&2
# -U accepts any CarLinkit PID on VID 1314; -d logs control events ("dongle command 3" for native Exit)
if [ -n "$MIC_OPT" ]; then
  exec "$D/dhcp" -U -d -W "$SCR" -f "${DHCP_FPS:-30}" $DOPT -P "$FIFO" \
    -V "$VIDEO" -A "$AUDIO" -M "$MIC_CMD" -w "${DHCP_WIFI:-5}" -m "${DHCP_MIC_OWNER:-os}" \
    >>"$LOG" 2>&1
else
  exec "$D/dhcp" -U -d -W "$SCR" -f "${DHCP_FPS:-30}" $DOPT -P "$FIFO" \
    -V "$VIDEO" -A "$AUDIO" -w "${DHCP_WIFI:-5}" -m "${DHCP_MIC_OWNER:-os}" \
    >>"$LOG" 2>&1
fi
