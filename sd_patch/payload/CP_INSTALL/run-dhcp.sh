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
# HUD experiment, default off (see dhcp.conf.example)
[ -n "${DHCP_DASHINFO:-}" ] && export DHCP_DASHINFO
if [ "${DHCP_BT_AUDIO:-0}" = 1 ]; then
  AUDIO="exec cat >/dev/null"
else
  AUDIO=${DHCP_AUDIO:-"$D/cp-audio.sh %r %c"}
fi

# Do NOT default DHCP_MIC_DEV (plughw:0,0 records silence): cp-mic.sh auto-selects the vehicle mic
# (mic-dev files -> AA boot probe result -> plughw:1,0). Only an explicit dhcp.conf value is exported.
[ -n "${DHCP_MIC_DEV:-}" ] && export DHCP_MIC_DEV
MIC_OPT=""
if [ "${DHCP_MIC-default}" != "off" ] && [ -n "${DHCP_MIC-default}" ]; then
  if [ "${DHCP_MIC-default}" = "default" ]; then
    MIC_CMD="$D/cp-mic.sh"
  else
    MIC_CMD="$DHCP_MIC"
  fi
  MIC_OPT="-M"
  # CarPlay-only boots: run AA's one-time 8-path capture probe in the background ONLY in USB audio mode + os mic
  if [ "${DHCP_BT_AUDIO:-0}" != 1 ] && [ "${DHCP_MIC_OWNER:-os}" = "os" ] && [ "${DHCP_MIC-default}" = "default" ] \
     && [ -x /rw_data/aahu/aa-mic.sh ] && [ ! -e /tmp/aa-mic-probed ] && [ -z "${DHCP_MIC_DEV:-}" ] \
     && [ ! -s /rw_data/dhcp/mic-dev ] && [ ! -s /rw_data/aahu/mic-dev ]; then
    ( /rw_data/aahu/aa-mic.sh --probe-boot </dev/null >/dev/null 2>&1 & )
  fi
fi

# Extra dhcp flags: -B (BT audio: dongle audio stays on the car's Bluetooth) or -X speaker mix helper
BT_OPT=""
MIX_OPT=""
MIX_CMD=""
if [ "${DHCP_BT_AUDIO:-0}" = 1 ]; then
  BT_OPT="-B"
elif [ -x /usr/bin/python ] && [ ! -e /rw_data/dhcp/disable-mix ] && [ ! -e /navi/CP_INSTALL/disable-mix ]; then
  if [ -x "$D/aa-mix.py" ]; then
    MIX_OPT="-X"
    MIX_CMD="/usr/bin/python $D/aa-mix.py"
  elif [ -x /rw_data/aahu/aa-mix.py ]; then
    MIX_OPT="-X"
    MIX_CMD="/usr/bin/python /rw_data/aahu/aa-mix.py"
  fi
fi

APP=${DHCP_APP-DHSwitchHostCP}
# Disable Linux 2.6.37 USB autosuspend so CarLinkit dongle is never suspended mid-session
for pc in /sys/bus/usb/devices/*/power/control; do [ -w "$pc" ] && echo on > "$pc" 2>/dev/null; done
for pa in /sys/bus/usb/devices/*/power/autosuspend; do [ -w "$pa" ] && echo -1 > "$pa" 2>/dev/null; done

echo "video: $VIDEO (${DHCP_VIDEO_CUSTOM:-auto xv->ximage})" >&2
echo "audio: $AUDIO (bt=${DHCP_BT_AUDIO:-0})" >&2
echo "mic: ${MIC_CMD:-disabled}" >&2
echo "mix: ${MIX_CMD:-disabled} bt-flag: ${BT_OPT:-none}" >&2
echo "front app: ${APP:-<always shown>} (fifo=$FIFO)" >&2
# -U accepts any CarLinkit PID on VID 1314; -d logs control events ("dongle command 3" for native Exit)
# v7.8: default 20 FPS (eliminates 53.4% queue drops on single-core Atom) + 120 DPI (crisper UI density)
set -- -U -d -W "$SCR" -f "${DHCP_FPS:-20}" -p "${DHCP_DPI:-120}"
[ -n "$APP" ] && set -- "$@" -D "$APP"
set -- "$@" -P "$FIFO" -V "$VIDEO" -A "$AUDIO"
[ -n "$MIC_OPT" ] && set -- "$@" -M "$MIC_CMD"
[ -n "$BT_OPT" ] && set -- "$@" "$BT_OPT"
[ -n "$MIX_OPT" ] && set -- "$@" "$MIX_OPT" "$MIX_CMD"
set -- "$@" -w "${DHCP_WIFI:-5}" -m "${DHCP_MIC_OWNER:-os}"
exec "$D/dhcp" "$@" >>"$LOG" 2>&1
