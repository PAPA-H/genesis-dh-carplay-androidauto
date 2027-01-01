#!/bin/sh
# Wired Native CarPlay (dhwc) session runner invoked ONLY by dh-arbiter.py.
# Inherits unique DH_SESSION=<token> so arbiter STOPPING guarantees zero leftover processes.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
D=$(cd "$(dirname "$0")" && pwd)
LOG=${DHWC_LOG:-$D/dhwc.log}
export DHWC_LOG=$LOG
export AAHU_HUD_MODE=wc
export AAHU_HUD_LOG=$D/hud.log

# Rotate dhwc.log at 512KB
if [ -f "$LOG" ]; then
  SZ=$(wc -c < "$LOG" 2>/dev/null)
  [ "${SZ:-0}" -gt 524288 ] 2>/dev/null && cp -f "$LOG" "$LOG.old" 2>/dev/null && : > "$LOG"
fi

# Ensure MFi and lockdown directories have strict 0700 permissions (never exported in logs!)
(
  umask 077
  mkdir -p "$D/mfi" "$D/lockdown" 2>/dev/null || true
  chmod 700 "$D/mfi" "$D/lockdown" 2>/dev/null || true
  for f in accessory.p7b accessory.pk8; do
    if [ -f "/navi/WC_INSTALL/mfi/$f" ] && [ ! -f "$D/mfi/$f" ]; then
      cp "/navi/WC_INSTALL/mfi/$f" "$D/mfi/.$f.tmp.$$" 2>/dev/null && \
        chmod 600 "$D/mfi/.$f.tmp.$$" 2>/dev/null && \
        mv -f "$D/mfi/.$f.tmp.$$" "$D/mfi/$f" 2>/dev/null || rm -f "$D/mfi/.$f.tmp.$$" 2>/dev/null
    fi
  done
)

# Safe optional config loader (BOM-safe, syntax-checked via sh -n)
load_conf() {
  CF="$1"
  [ -r "$CF" ] || return 0
  TMP_CF="/tmp/.wc-conf.$$"
  sed '1s/^\xef\xbb\xbf//' "$CF" | tr -d '\r' > "$TMP_CF" 2>/dev/null || { rm -f "$TMP_CF"; return 0; }
  if /bin/sh -n "$TMP_CF" >/dev/null 2>&1; then
    . "$TMP_CF"
  else
    echo "$(date) run-dhwc: skipped invalid config $CF" >> "$LOG"
  fi
  rm -f "$TMP_CF"
}
load_conf "$D/wc.conf"
load_conf /navi/WC_INSTALL/wc.conf

# Apply WC_CLUSTER_MEDIA AFTER wc.conf is loaded (fixed config load ordering!)
if [ "${WC_BT_AUDIO:-0}" = "0" ] && [ "${WC_CLUSTER_MEDIA:-1}" != "0" ]; then
  export AAHU_CLUSTER_MEDIA=1
fi

# Discover X11 DISPLAY/XAUTHORITY (same as run-dhcp.sh) so dh-ui.py wc & video sink attach to :0
export DISPLAY=:0
for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
  P=$(pidof "$app" 2>/dev/null | cut -d' ' -f1)
  [ -n "$P" ] && [ -r "/proc/$P/environ" ] || continue
  XA=$(tr '\0' '\n' < "/proc/$P/environ" 2>/dev/null | sed -n 's/^XAUTHORITY=//p' | head -n 1)
  [ -n "$XA" ] && export XAUTHORITY="$XA" && break
done
[ -z "${XAUTHORITY:-}" ] && [ -r /home/meego/.Xauthority ] && export XAUTHORITY=/home/meego/.Xauthority

# Auto-detect touchscreen event device (same proven awk as run-dhcp.sh, never hardcode event0)
EV=${WC_TOUCH:-$(awk '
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
' /proc/bus/input/devices 2>/dev/null)}
EV=${EV#/dev/input/}
TOUCH_DEV="/dev/input/${EV:-event0}"

# Helper: lock/restore Apple USB nodes so uid=500 AppMediaPlayer cannot steal iPhone into config #2 mid-session!
lock_apple_usb_nodes() {
  MODE_P="$1"
  for sd in /sys/bus/usb/devices/*; do
    [ -r "$sd/idVendor" ] || continue
    V=$(cat "$sd/idVendor" 2>/dev/null)
    [ "$V" = "05ac" ] || continue
    BN=$(cat "$sd/busnum" 2>/dev/null)
    DN=$(cat "$sd/devnum" 2>/dev/null)
    [ -n "$BN" ] && [ -n "$DN" ] || continue
    DEVN=$(printf '/dev/bus/usb/%03d/%03d' "$BN" "$DN" 2>/dev/null)
    PROCN=$(printf '/proc/bus/usb/%03d/%03d' "$BN" "$DN" 2>/dev/null)
    [ -e "$DEVN" ] && chmod "$MODE_P" "$DEVN" 2>/dev/null || true
    [ -e "$PROCN" ] && chmod "$MODE_P" "$PROCN" 2>/dev/null || true
  done
}

# Temporarily block OEM AppMediaPlayer (uid=500 meego) from grabbing Apple USB while dhwc owns it
if [ -d /dev/.udev/rules.d ] || mkdir -p /dev/.udev/rules.d 2>/dev/null; then
  cat > /dev/.udev/rules.d/10-dh-wc-noipod.rules <<'EOF'
ACTION=="add|change", SUBSYSTEM=="usb", ATTR{idVendor}=="05ac", OWNER:="root", GROUP:="root", MODE:="0600", ENV{UDISKS_IGNORE}="1"
EOF
  command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules >/dev/null 2>&1 || true
fi
lock_apple_usb_nodes 0600

FIFO=/tmp/wc.fifo
rm -f "$FIFO" 2>/dev/null
mkfifo -m 0600 "$FIFO" 2>/dev/null || true

UIPID=""
DAEMON_PID=""
cleanup() {
  [ -n "$DAEMON_PID" ] && kill -TERM "$DAEMON_PID" 2>/dev/null || true
  [ -n "$DAEMON_PID" ] && wait "$DAEMON_PID" 2>/dev/null || true
  [ -n "$UIPID" ] && kill -TERM "$UIPID" 2>/dev/null || true
  [ -n "$UIPID" ] && wait "$UIPID" 2>/dev/null || true
  if [ -f /dev/.udev/rules.d/10-dh-wc-noipod.rules ]; then
    rm -f /dev/.udev/rules.d/10-dh-wc-noipod.rules 2>/dev/null
    command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules >/dev/null 2>&1 || true
  fi
  lock_apple_usb_nodes 0666
  rm -f /tmp/dhwc-active "$FIFO" 2>/dev/null
}
trap 'cleanup; exit 143' INT TERM
trap 'cleanup' EXIT

# Launch dh-ui.py in dedicated 'wc' mode (skip overlay/touch grab when WC_AUTH_ONLY=1)
if [ "${WC_AUTH_ONLY:-0}" != "1" ] && [ -x /usr/bin/python ] && [ -f "$D/dh-ui.py" ]; then
  /usr/bin/python "$D/dh-ui.py" wc $$ "$FIFO" "$TOUCH_DEV" 1280 720 "$D/dh-ui.log" "$LOG" "${WC_BT_AUDIO:-0}" </dev/null >/dev/null 2>&1 &
  UIPID=$!
fi

export DHCP_AUDIO_DEV=${WC_AUDIO_DEV:-plughw:0,0}
VID_CMD=""
[ -x /rw_data/dhcp/cp-video.sh ] && VID_CMD="/rw_data/dhcp/cp-video.sh"
[ -z "$VID_CMD" ] && [ -x /rw_data/aahu/aa-video.sh ] && VID_CMD="/rw_data/aahu/aa-video.sh"
[ -z "$VID_CMD" ] && echo "$(date) run-dhwc: WARN no video sink (cp-video.sh/aa-video.sh missing)" >> "$LOG"
AUD_CMD=""
MIX_CMD=""
MIC_CMD=""
if [ "${WC_BT_AUDIO:-0}" = "0" ]; then
  [ -x /rw_data/dhcp/cp-audio.sh ] && AUD_CMD="/rw_data/dhcp/cp-audio.sh"
  if [ -x /usr/bin/python ] && [ ! -e "$D/disable-mix" ] && [ ! -e /navi/WC_INSTALL/disable-mix ]; then
    if [ -x /rw_data/dhcp/aa-mix.py ]; then
      MIX_CMD="/usr/bin/python /rw_data/dhcp/aa-mix.py"
    elif [ -x /rw_data/aahu/aa-mix.py ]; then
      MIX_CMD="/usr/bin/python /rw_data/aahu/aa-mix.py"
    fi
  fi
  if [ "${WC_MIC:-1}" != "0" ]; then
    [ -x /rw_data/dhcp/cp-mic.sh ] && MIC_CMD="/rw_data/dhcp/cp-mic.sh"
    [ -z "$MIC_CMD" ] && [ -x /rw_data/aahu/aa-mic.sh ] && MIC_CMD="/rw_data/aahu/aa-mic.sh"
  fi
fi
HUD_CMD=""
if [ "${WC_HUD:-1}" != "0" ] && [ -x /usr/bin/python ] && [ -f "$D/aa-hud.py" ]; then
  HUD_CMD="/usr/bin/python $D/aa-hud.py"
fi

echo $$ > /tmp/dhwc-active
set -- -p "${WC_DPI:-180}" -s /tmp/dhwc-status.txt -m "$D/mfi" -l "$D/lockdown" -P "$FIFO"
[ "${WC_PROBE_I2C:-1}" != "0" ] && set -- --probe-i2c "$@"
[ "${WC_AUTH_ONLY:-0}" = "1" ] && set -- --auth-only "$@"
[ "${WC_BT_AUDIO:-0}" = "1" ] && set -- --bt-audio "$@"
[ -n "$VID_CMD" ] && set -- "$@" -V "$VID_CMD"
[ -n "$AUD_CMD" ] && set -- "$@" -A "$AUD_CMD"
[ -n "$MIX_CMD" ] && set -- "$@" -X "$MIX_CMD"
[ -n "$MIC_CMD" ] && set -- "$@" -M "$MIC_CMD"
[ -n "$HUD_CMD" ] && set -- "$@" -H "$HUD_CMD"

"$D/dhwc" "$@" >> "$LOG" 2>&1 &
DAEMON_PID=$!
wait "$DAEMON_PID"
RC=$?
DAEMON_PID=""
exit "$RC"
