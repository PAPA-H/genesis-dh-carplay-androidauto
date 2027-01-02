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
load_aahu_conf() {
  _cf="$1"
  [ -f "$_cf" ] && [ -r "$_cf" ] || return 0
  _tmp="/tmp/.aa-conf.$$"
  _err="/tmp/.aa-conf-err.$$"
  _vars="/tmp/.aa-conf-vars.$$"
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
    for _k in AAHU_TOUCH AAHU_SCREEN AAHU_DPI AAHU_APP AAHU_MIXVIDEO AAHU_XV_PORT DH_XV_PORT AAHU_VIDEO \
              LIBVA_DRIVER_NAME AAHU_VOICE_DEV AAHU_MIC_DEV AAHU_NAVI_MUTE AAHU_HUD AAHU_LOG; do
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
load_aahu_conf "$D/aahu.conf"
load_aahu_conf /navi/AA_INSTALL/aahu.conf
[ -n "${AAHU_DPI:-}" ] && export AAHU_DPI
[ -n "${AAHU_MIXVIDEO:-}" ] && export AAHU_MIXVIDEO
echo "$(date) start from $D; X: DISPLAY=$DISPLAY XAUTHORITY=$XAUTHORITY (from ${FOUND_APP:-none})" >&2

GST_DIR="$D/.gst"
mkdir -p "$GST_DIR"
chmod 700 "$GST_DIR" 2>/dev/null || true
export GST_REGISTRY="$GST_DIR/aa-registry.bin"
for p in coreelements ffmpeg ffmpegcolorspace ximagesink xvimagesink videoscale typefindfunctions videoparsersbad h264parse vaplugin mixvideoplugin; do
  [ -e "/usr/lib/gstreamer-0.10/libgst$p.so" ] && [ ! -L "$GST_DIR/libgst$p.so" ] && ln -sf "/usr/lib/gstreamer-0.10/libgst$p.so" "$GST_DIR/" 2>/dev/null
done
for vp in /usr/lib/gstreamer-0.10/libgst*vaapi*.so; do
  if [ -e "$vp" ]; then
    vbase=${vp##*/}
    [ -L "$GST_DIR/$vbase" ] || ln -sf "$vp" "$GST_DIR/" 2>/dev/null
  fi
done
export GST_PLUGIN_SYSTEM_PATH="$GST_DIR"
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-emgd}

# Pre-warm GStreamer plugin cache + probe HW vaapidecode/vaapidownload/mixvideoplugin & ffdec_h264 ONCE per boot
VLOG="$D/video-mode.log"
if [ -f "$VLOG" ] && [ "$(wc -c < "$VLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$VLOG" > "$VLOG.tmp" 2>/dev/null && mv -f "$VLOG.tmp" "$VLOG" 2>/dev/null
fi
if [ ! -f /tmp/aa-gst-probed ]; then
  if command -v gst-inspect-0.10 >/dev/null 2>&1; then
    DEC_OPT=""
    FFINS=$(gst-inspect-0.10 ffdec_h264 2>/dev/null || true)
    printf '%s\n' "$FFINS" | grep -q 'max-threads' && DEC_OPT="max-threads=2"
    printf '%s\n' "$FFINS" | grep -q 'direct-rendering' && DEC_OPT="${DEC_OPT:+$DEC_OPT }direct-rendering=true"
    printf '%s' "$DEC_OPT" > /tmp/aa-gst-dec.opt.tmp 2>/dev/null && mv -f /tmp/aa-gst-dec.opt.tmp /tmp/aa-gst-dec.opt 2>/dev/null
    HAS_VD=0; HAS_VDL=0; HAS_MIXDEC=0; HAS_MIXSINK=0
    gst-inspect-0.10 vaapidecode >/dev/null 2>&1 && HAS_VD=1
    gst-inspect-0.10 vaapidownload >/dev/null 2>&1 && HAS_VDL=1
    if [ -e "$GST_DIR/libgstmixvideoplugin.so" ]; then
      gst-inspect-0.10 MixVideoDecoderH264 >/dev/null 2>&1 && HAS_MIXDEC=1
      gst-inspect-0.10 MixVideoSink >/dev/null 2>&1 && HAS_MIXSINK=1
    fi
    echo "$(date 2>/dev/null) boot probe: vaapidecode=$HAS_VD vaapidownload=$HAS_VDL mixdec=$HAS_MIXDEC mixsink=$HAS_MIXSINK dec_opt='$DEC_OPT'" >> "$VLOG" 2>/dev/null
    if [ "$HAS_MIXDEC" = 1 ] && [ "$HAS_MIXSINK" = 1 ]; then
      : > /tmp/aa-has-mixvideo 2>/dev/null
      gst-inspect-0.10 MixVideoSink 2>/dev/null | grep -E 'Factory Details:|Long name:|sync|force-aspect|window|fullscreen|color|colorkey|overlay|port|display' | head -n 16 >> "$VLOG" 2>/dev/null || true
    else
      rm -f /tmp/aa-has-mixvideo
    fi
    if [ "$HAS_VD" = 1 ] && [ "$HAS_VDL" = 1 ]; then
      : > /tmp/aa-has-vaapi 2>/dev/null
      echo "gst probe: vaapidecode+vaapidownload present (HD VA-API eligible), dec_opt='$DEC_OPT'" >&2
    else
      rm -f /tmp/aa-has-vaapi
      echo "no_vaapi_plugin" > /tmp/aa-hwdec-failed 2>/dev/null
      echo "gst probe: no vaapidecode/vaapidownload -> direct 720p Native/SW, dec_opt='$DEC_OPT'" >&2
    fi
  else
    # Fallback when gst-inspect-0.10 binary is absent: check .so presence directly
    if ls "$GST_DIR"/libgst*vaapi*.so >/dev/null 2>&1; then
      : > /tmp/aa-has-vaapi 2>/dev/null
      echo "gst probe: gst-inspect absent, vaapi .so present (HD VA-API eligible)" >&2
    else
      rm -f /tmp/aa-has-vaapi
      echo "no_vaapi_so" > /tmp/aa-hwdec-failed 2>/dev/null
      echo "gst probe: gst-inspect absent & no vaapi .so -> direct 720p Native/SW" >&2
    fi
  fi
  : > /tmp/aa-gst-probed 2>/dev/null || true
fi

# Capture full ALSA card 0 & card 1 mixer inventory once at boot (double-forked so init reaps cleanly: zero zombie!)
if [ ! -f /tmp/aa-audio-hw.txt ]; then
  (
    (
      {
        echo "=== /etc/asound.conf ==="; cat /etc/asound.conf 2>/dev/null || true
        echo "=== vr_chan ALSA defs ==="; grep -rn "vr_chan" /etc/asound* /usr/share/alsa/ /home/meego/.asoundrc 2>/dev/null | head -n 30 || true
        echo "=== arecord -L ==="; arecord -L 2>/dev/null | head -n 40 || true
        echo "=== arecord -l ==="; arecord -l 2>/dev/null || true
        echo "=== aplay -l ==="; aplay -l 2>/dev/null || true
        echo "=== amixer -c 0 scontrols ==="; amixer -c 0 scontrols 2>/dev/null || true
        echo "=== amixer -c 0 contents ==="; amixer -c 0 contents 2>/dev/null | head -n 120 || true
        echo "=== amixer -c 1 scontrols ==="; amixer -c 1 scontrols 2>/dev/null || true
        echo "=== amixer -c 1 contents ==="; amixer -c 1 contents 2>/dev/null | head -n 80 || true
      } > /tmp/aa-audio-hw-boot.tmp 2>/dev/null && mv -f /tmp/aa-audio-hw-boot.tmp /tmp/aa-audio-hw.txt 2>/dev/null
    ) </dev/null >/dev/null 2>&1 &
  )
fi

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

# Start floating [Android Auto] button + VideoFocus kickstarter + MT Protocol B touch bridge (double-forked)
if [ -x "$D/dh-ui.py" ] && [ -x /usr/bin/python ]; then
  ( /usr/bin/python "$D/dh-ui.py" aa "$$" "$FIFO" "${EV:+/dev/input/$EV}" "$W" "$H" "$D/dh-ui.log" "$LOG" 0 </dev/null >>"$D/dh-ui.log" 2>&1 & )
fi

TR="-s /dev/ttyS0"
[ -e "$D/use-usb" ] && TR="-u"
echo "transport: $TR" >&2

export AAHU_VOICE_DEV=${AAHU_VOICE_DEV:-plughw:0,0}
# 1 = hold plughw:0,0 (mix OFF) while AA is shown so stock AppNavi cannot talk over AA or lock EBUSY for 18s
if [ -e "$D/disable-navi-mute" ] || [ -e /navi/AA_INSTALL/disable-navi-mute ]; then
  export AAHU_NAVI_MUTE=0
else
  export AAHU_NAVI_MUTE=${AAHU_NAVI_MUTE:-1}
fi
# No default here: an exported device switches off the automatic choice in aa-mic.sh
[ -n "${AAHU_MIC_DEV:-}" ] && export AAHU_MIC_DEV
SPEECH="$D/aa-voice.sh speech"
SYSTEM="$D/aa-voice.sh system"

if [ -n "${AAHU_XV_PORT:-}" ]; then
  export DH_XV_PORT="$AAHU_XV_PORT"
elif [ -n "${DH_XV_PORT:-}" ]; then
  export DH_XV_PORT
fi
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
  echo "mic capture: $MIC_OPT (dev=${AAHU_MIC_DEV:-auto})" >&2
  # Voice uses Bluetooth hands-free now; AAHU_MIC_PROBE=1 looks for a live car microphone once per boot as before
  if [ "${AAHU_MIC_PROBE:-0}" = "1" ] && [ -z "${AAHU_MIC_DEV:-}" ] && [ ! -s /rw_data/aahu/mic-dev ] && [ ! -e /tmp/aa-mic-probed ]; then
    ( "$D/aa-mic.sh" --probe-boot </dev/null >/dev/null 2>&1 & )
  fi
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
