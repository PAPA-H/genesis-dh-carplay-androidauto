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
# Safe config loader for both /rw_data/dhcp/dhcp.conf and /navi/CP_INSTALL/dhcp.conf (Windows Notepad safe):
# - Rejects UTF-16/binary files; strips CR (\r) and UTF-8 BOM (EF BB BF) under LC_ALL=C; ensures EOF newline.
# - Validates with /bin/sh -n AND an isolated PATH="" set -e subshell dry-run so syntax errors, "VAR = val",
#   unquoted trailing notes, or "exit" skip the bad file cleanly and can NEVER abort run-dhcp.sh.
# - Extracts only whitelisted DHCP_* / LIBVA_DRIVER_NAME variables so D, LOG, PATH cannot be clobbered.
load_dhcp_conf() {
  _cf="$1"
  [ -f "$_cf" ] && [ -r "$_cf" ] || return 0
  _tmp="/tmp/.cp-conf.$$"
  _err="/tmp/.cp-conf-err.$$"
  _vars="/tmp/.cp-conf-vars.$$"
  rm -f "$_tmp" "$_err" "$_vars"
  _raw_n=$(wc -c < "$_cf" 2>/dev/null | tr -d ' \t')
  _nul_n=$(tr -d '\000' < "$_cf" 2>/dev/null | wc -c | tr -d ' \t')
  if [ "$_raw_n" != "$_nul_n" ] || ! LC_ALL=C awk 'NR==1 && (/^\377\376/ || /^\376\377/) { exit 1 }' "$_cf" 2>/dev/null; then
    echo "$(date) WARNING: ignoring $_cf (UTF-16/binary encoding; save as UTF-8)" >&2
    return 0
  fi
  if ! tr -d '\r' < "$_cf" 2>/dev/null | LC_ALL=C awk 'NR==1{sub(/^\357\273\277/,"")} {print}' > "$_tmp" 2>/dev/null; then
    rm -f "$_tmp" "$_err" "$_vars"
    return 0
  fi
  _chk=$(
    /bin/sh -n "$_tmp" 2>"$_err" || exit 1
    PATH=""
    set -e
    . "$_tmp" >/dev/null 2>>"$_err"
    printf 'OK'
  )
  if [ "$_chk" != "OK" ] || [ -s "$_err" ]; then
    echo "$(date) WARNING: ignoring invalid $_cf: $(head -n 1 "$_err" 2>/dev/null)" >&2
    rm -f "$_tmp" "$_err" "$_vars"
    return 0
  fi
  (
    _sp="$PATH"
    PATH=""
    . "$_tmp" >/dev/null 2>&1
    PATH="$_sp"
    for _k in DHCP_TOUCH DHCP_SCREEN DHCP_FPS DHCP_DPI DHCP_APP DHCP_DEC_OPTS DHCP_MIXVIDEO DHCP_XV_PORT DH_XV_PORT DHCP_VIDEO LIBVA_DRIVER_NAME \
              DHCP_AUDIO_DEV DHCP_AUDIO DHCP_MIC_DEV DHCP_MIC DHCP_BT_AUDIO DHCP_WIFI DHCP_MIC_OWNER \
              DHCP_DASHINFO DHCP_HUD DHCP_NAVI_MUTE; do
      eval "_set=\${$_k+set}; _val=\${$_k-}"
      if [ "$_set" = "set" ]; then
        _esc=$(printf '%s' "$_val" | LC_ALL=C sed "s/'/'\\\\''/g")
        printf "%s='%s'\n" "$_k" "$_esc"
      fi
    done
  ) > "$_vars" 2>/dev/null
  [ -s "$_vars" ] && . "$_vars"
  rm -f "$_tmp" "$_err" "$_vars"
}
load_dhcp_conf "$D/dhcp.conf"
load_dhcp_conf /navi/CP_INSTALL/dhcp.conf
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
EV=${EV#/dev/input/}
echo "touch device: ${EV:-none}" >&2

case "${DHCP_SCREEN:-1280x720}" in
  *[!0-9x]*|x*|*x|*x*x*|'')
    echo "$(date) WARNING: invalid DHCP_SCREEN='${DHCP_SCREEN:-}', using 1280x720" >&2
    SCR=1280x720
    ;;
  *x*) SCR=${DHCP_SCREEN:-1280x720} ;;
  *)   SCR=1280x720 ;;
esac
export DHCP_W=${SCR%x*}
export DHCP_H=${SCR#*x}
FIFO=/tmp/cp.fifo
rm -f "$FIFO"
mkfifo -m 0600 "$FIFO" 2>/dev/null

export AAHU_HUD_MODE=cp
# Start floating [CarPlay] button + VideoFocus kickstarter + vaapisink tagger + MT bridge + Exit/BT tailer
if [ -x "$D/dh-ui.py" ] && [ -x /usr/bin/python ]; then
  /usr/bin/python "$D/dh-ui.py" cp "$$" "$FIFO" "${EV:+/dev/input/$EV}" "$DHCP_W" "$DHCP_H" "$D/dh-ui.log" "$LOG" "${DHCP_BT_AUDIO:-0}" </dev/null >>"$D/dh-ui.log" 2>&1 &
fi

[ -n "${DHCP_DEC_OPTS:-}" ] && export DHCP_DEC_OPTS
[ -n "${DHCP_MIXVIDEO:-}" ] && export DHCP_MIXVIDEO
if [ -n "${DHCP_XV_PORT:-}" ]; then
  export DH_XV_PORT="$DHCP_XV_PORT"
elif [ -n "${DH_XV_PORT:-}" ]; then
  export DH_XV_PORT
fi
if [ -n "${DHCP_VIDEO:-}" ]; then
  export DHCP_VIDEO_CUSTOM="$DHCP_VIDEO"
fi
VIDEO="$D/cp-video.sh"

export DHCP_AUDIO_DEV=${DHCP_AUDIO_DEV:-plughw:0,0}
# Ask the dongle for route guidance data (needed for the HUD); see dhcp.conf.example
export DHCP_DASHINFO=${DHCP_DASHINFO:-7}
# 1 = stock navi cannot speak while the CarPlay picture is in front (dhcp keeps the audio device)
if [ -e "$D/disable-navi-mute" ] || [ -e /navi/CP_INSTALL/disable-navi-mute ]; then
  export DHCP_NAVI_MUTE=0
else
  export DHCP_NAVI_MUTE=${DHCP_NAVI_MUTE:-1}
fi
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
  # CarPlay-only boots: run one-time stock GPIO+stereo capture probe ONLY in USB audio mode + os mic
  if [ "${DHCP_BT_AUDIO:-0}" != 1 ] && [ "${DHCP_MIC_OWNER:-phone}" = "os" ] && [ "${DHCP_MIC-default}" = "default" ] \
     && [ ! -e /tmp/aa-mic-probed ] && [ -z "${DHCP_MIC_DEV:-}" ] \
     && [ ! -s /rw_data/dhcp/mic-dev ] && [ ! -s /rw_data/aahu/mic-dev ]; then
    if [ -x /rw_data/aahu/aa-mic.sh ]; then
      ( /rw_data/aahu/aa-mic.sh --probe-boot </dev/null >/dev/null 2>&1 & )
    elif [ -x "$D/cp-mic.sh" ]; then
      ( "$D/cp-mic.sh" --probe-boot </dev/null >/dev/null 2>&1 & )
    fi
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

# HUD: the same helper Android Auto uses, fed with CarPlay route data. Off: DHCP_HUD=0 or a "disable-hud" file.
HUD_CMD=""
if [ "${DHCP_HUD:-1}" = 1 ] && [ -x "$D/aa-hud.py" ] && [ -x /usr/bin/python ] \
   && [ ! -e "$D/disable-hud" ] && [ ! -e /navi/CP_INSTALL/disable-hud ]; then
  export AAHU_HUD_LOG="$D/hud.log"
  export AAHU_HUD_MODE=cp
  HUD_CMD="exec /usr/bin/python $D/aa-hud.py"
fi

APP=${DHCP_APP-DHSwitchHostCP}
# Disable Linux 2.6.37 USB autosuspend so CarLinkit dongle is never suspended mid-session
for pc in /sys/bus/usb/devices/*/power/control; do [ -w "$pc" ] && echo on > "$pc" 2>/dev/null; done
for pa in /sys/bus/usb/devices/*/power/autosuspend; do [ -w "$pa" ] && echo -1 > "$pa" 2>/dev/null; done

echo "video: $VIDEO (${DHCP_VIDEO_CUSTOM:-auto xv->ximage})" >&2
echo "audio: $AUDIO (bt=${DHCP_BT_AUDIO:-0})" >&2
echo "mic: ${MIC_CMD:-disabled}" >&2
echo "hud: ${HUD_CMD:-disabled}" >&2
echo "mix: ${MIX_CMD:-disabled} bt-flag: ${BT_OPT:-none}" >&2
echo "front app: ${APP:-<always shown>} (fifo=$FIFO)" >&2
# -U accepts any CarLinkit PID on VID 1314; -d logs control events ("dongle command 3" for native Exit)
# v7.8: default 20 FPS (eliminates 53.4% queue drops on single-core Atom) ; R1.1.0: 180 DPI (matches Android Auto)
set -- -U -d -W "$SCR" -f "${DHCP_FPS:-20}" -p "${DHCP_DPI:-180}"
[ -n "$APP" ] && set -- "$@" -D "$APP"
set -- "$@" -P "$FIFO" -V "$VIDEO" -A "$AUDIO"
[ -n "$MIC_OPT" ] && set -- "$@" -M "$MIC_CMD"
[ -n "$BT_OPT" ] && set -- "$@" "$BT_OPT"
[ -n "$MIX_OPT" ] && set -- "$@" "$MIX_OPT" "$MIX_CMD"
[ -n "$HUD_CMD" ] && set -- "$@" -N "$HUD_CMD"
set -- "$@" -w "${DHCP_WIFI:-5}" -m "${DHCP_MIC_OWNER:-phone}"
exec "$D/dhcp" "$@" >>"$LOG" 2>&1
