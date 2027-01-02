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
# Default: sound, Siri and calls stay on the car's Bluetooth (the stock system opens the microphone by itself)
WC_BT_AUDIO=${WC_BT_AUDIO:-1}
[ "$WC_BT_AUDIO" = "2" ] && { WC_BT_AUDIO=1; WC_NAV_SPLIT=0; }     # R1.4.19 name for "everything on Bluetooth"
# WC_NAV_SPLIT=1 (needs WC_BT_AUDIO=1): navigation prompts over the cable to the stock navi channel, the rest on Bluetooth.
# dhwc notes in $SPLIT_OFF when the iPhone moved music/Siri to the cable: then it stays off. 2 = on, forget that note.
SPLIT_OFF="$D/nav-split-off"
SPLIT_VER="R1.4.20"
NAV_SPLIT=0
if [ "$WC_BT_AUDIO" = "1" ]; then
  case "${WC_NAV_SPLIT:-0}" in
    1) if [ "$(cat "$SPLIT_OFF" 2>/dev/null)" = "$SPLIT_VER" ]; then
         echo "$(date) run-dhwc: nav split is off, the iPhone had moved music/Siri to the cable (WC_NAV_SPLIT=2 tries again)" >> "$LOG"
       else
         rm -f "$SPLIT_OFF" 2>/dev/null; NAV_SPLIT=1
       fi ;;
    2) rm -f "$SPLIT_OFF" 2>/dev/null; NAV_SPLIT=1 ;;
  esac
fi

# Apply WC_CLUSTER_MEDIA AFTER wc.conf is loaded (fixed config load ordering!)
if [ "${WC_BT_AUDIO:-0}" = "0" ] && [ "${WC_CLUSTER_MEDIA:-1}" != "0" ]; then
  export AAHU_CLUSTER_MEDIA=1
fi

# Curated GStreamer-0.10 plugin dir + cached registry + EMGD VA-API driver (matches run-dhcp.sh!)
# Eliminates 3-4s full /usr/lib/gstreamer-0.10 plugin scan stall on cold video sink spawn.
GST_DIR=/rw_data/dhcp/.gst
[ -d /rw_data/dhcp ] || GST_DIR="$D/.gst"
mkdir -p "$GST_DIR" 2>/dev/null || true
chmod 700 "$GST_DIR" 2>/dev/null || true
export GST_REGISTRY="$GST_DIR/dhcp-registry.bin"
for p in coreelements ffmpeg ffmpegcolorspace h264parse videoparsersbad videoscale typefindfunctions xvimagesink ximagesink vaplugin mixvideoplugin; do
  [ -e "/usr/lib/gstreamer-0.10/libgst$p.so" ] && [ ! -e "$GST_DIR/libgst$p.so" ] && ln -sf "/usr/lib/gstreamer-0.10/libgst$p.so" "$GST_DIR/" 2>/dev/null || true
done
for vp in /usr/lib/gstreamer-0.10/libgst*vaapi*.so; do
  [ -e "$vp" ] && [ ! -e "$GST_DIR/$(basename "$vp")" ] && ln -sf "$vp" "$GST_DIR/" 2>/dev/null || true
done
export GST_PLUGIN_SYSTEM_PATH="$GST_DIR"
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-emgd}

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

ORIG_PERMS_FILE=/tmp/dhwc-usb-orig-perms.txt
ORIG_AP_FILE=/tmp/dhwc-orig-autoprobe
FIFO=/tmp/wc.fifo
UIPID=""
DAEMON_PID=""

restore_saved_perms() {
  if [ -r "$ORIG_PERMS_FILE" ]; then
    # Restore regular files/nodes first (is_dir=0), then directories (is_dir=1)
    for PASS in 0 1; do
      while IFS='|' read -r P OU OG OM IDIR; do
        [ -n "$P" ] && [ "${IDIR:-0}" = "$PASS" ] && [ -e "$P" ] || continue
        chown "$OU:$OG" "$P" 2>/dev/null || true
        chmod "$OM" "$P" 2>/dev/null || true
      done < "$ORIG_PERMS_FILE"
    done
    rm -f "$ORIG_PERMS_FILE" 2>/dev/null || true
  fi
}

cleanup() {
  [ -n "$DAEMON_PID" ] && kill -TERM "$DAEMON_PID" 2>/dev/null || true
  [ -n "$DAEMON_PID" ] && wait "$DAEMON_PID" 2>/dev/null || true
  [ -n "$UIPID" ] && kill -TERM "$UIPID" 2>/dev/null || true
  [ -n "$UIPID" ] && wait "$UIPID" 2>/dev/null || true
  if [ -f /run/udev/rules.d/99-dh-wc-noipod.rules ] || [ -f /dev/.udev/rules.d/99-dh-wc-noipod.rules ] || [ -f /dev/.udev/rules.d/10-dh-wc-noipod.rules ]; then
    rm -f /run/udev/rules.d/99-dh-wc-noipod.rules /dev/.udev/rules.d/99-dh-wc-noipod.rules /dev/.udev/rules.d/10-dh-wc-noipod.rules 2>/dev/null
    command -v udevadm >/dev/null 2>&1 && udevadm control --reload-rules >/dev/null 2>&1 || true
  fi
  if [ -w /sys/bus/usb/drivers_autoprobe ]; then
    if [ -r "$ORIG_AP_FILE" ]; then
      APV=$(cat "$ORIG_AP_FILE" 2>/dev/null)
      [ "$APV" = "0" ] && echo 0 > /sys/bus/usb/drivers_autoprobe 2>/dev/null || echo 1 > /sys/bus/usb/drivers_autoprobe 2>/dev/null
      rm -f "$ORIG_AP_FILE" 2>/dev/null || true
    fi
  fi
  restore_saved_perms
  rm -f /tmp/dhwc-active "$FIFO" 2>/dev/null
}
# Install traps BEFORE mutating ANY permissions or udev rules!
trap 'cleanup; exit 143' INT TERM
trap 'cleanup' EXIT

# Detect Apple USB bus number(s) (default to bus 002 on DH front console if re-enumerating)
APPLE_BUSES=""
for sd in /sys/bus/usb/devices/*; do
  [ -r "$sd/idVendor" ] || continue
  V=$(cat "$sd/idVendor" 2>/dev/null)
  [ "$V" = "05ac" ] || continue
  BN=$(cat "$sd/busnum" 2>/dev/null)
  [ -n "$BN" ] || continue
  B3=$(printf '%03d' "$BN" 2>/dev/null)
  case " $APPLE_BUSES " in
    *" $B3 "*) ;;
    *) APPLE_BUSES="${APPLE_BUSES:+$APPLE_BUSES }$B3" ;;
  esac
done
[ -z "$APPLE_BUSES" ] && [ -d /dev/bus/usb/002 ] && APPLE_BUSES="002"

# Record original owner/mode ONCE to supervisor-owned ledger (skip locking if stat fails!)
record_and_lock_path() {
  P="$1"
  NEW_MODE="$2"
  IDIR="$3"
  [ -e "$P" ] || return 0
  if [ ! -f "$ORIG_PERMS_FILE" ] || ! awk -F'|' -v p="$P" '$1==p{f=1} END{exit !f}' "$ORIG_PERMS_FILE" 2>/dev/null; then
    OU=$(stat -c '%u' "$P" 2>/dev/null || echo "")
    OG=$(stat -c '%g' "$P" 2>/dev/null || echo "")
    OM=$(stat -c '%a' "$P" 2>/dev/null || echo "")
    [ -n "$OU" ] && [ -n "$OG" ] && [ -n "$OM" ] || return 0
    printf '%s|%s|%s|%s|%s\n' "$P" "$OU" "$OG" "$OM" "$IDIR" >> "$ORIG_PERMS_FILE" 2>/dev/null || return 0
  fi
  chown 0:0 "$P" 2>/dev/null || true
  chmod "$NEW_MODE" "$P" 2>/dev/null || true
}

# Helper: lock existing Apple USB device nodes (uid=0, mode=0600) with exact original-mode recording
lock_apple_usb_nodes() {
  for sd in /sys/bus/usb/devices/*; do
    [ -r "$sd/idVendor" ] || continue
    V=$(cat "$sd/idVendor" 2>/dev/null)
    [ "$V" = "05ac" ] || continue
    BN=$(cat "$sd/busnum" 2>/dev/null)
    DN=$(cat "$sd/devnum" 2>/dev/null)
    [ -n "$BN" ] && [ -n "$DN" ] || continue
    DEVN=$(printf '/dev/bus/usb/%03d/%03d' "$BN" "$DN" 2>/dev/null)
    PROCN=$(printf '/proc/bus/usb/%03d/%03d' "$BN" "$DN" 2>/dev/null)
    record_and_lock_path "$DEVN" 0600 0
    record_and_lock_path "$PROCN" 0600 0
  done
}

# Temporarily block OEM AppMediaPlayer (uid=500 meego) from grabbing Apple USB or resetting USB port #2 while dhwc owns it
rm -f /dev/.udev/rules.d/10-dh-wc-noipod.rules /run/udev/rules.d/10-dh-wc-noipod.rules 2>/dev/null || true
UDEV_RULE_CONTENT='ACTION=="add|change", SUBSYSTEM=="usb", ENV{DEVTYPE}=="usb_device", ATTR{idVendor}=="05ac", OWNER:="root", GROUP:="root", MODE:="0600", ENV{UDISKS_IGNORE}="1"'
UDEV_TARGETS=""
if [ -d /run/udev ]; then
  mkdir -p /run/udev/rules.d 2>/dev/null || true
  if [ -d /run/udev/rules.d ]; then
    printf '%s\n' "$UDEV_RULE_CONTENT" > /run/udev/rules.d/99-dh-wc-noipod.rules 2>/dev/null && UDEV_TARGETS="${UDEV_TARGETS} /run/udev/rules.d/99-dh-wc-noipod.rules"
  fi
fi
if [ -d /dev/.udev/rules.d ] || mkdir -p /dev/.udev/rules.d 2>/dev/null; then
  printf '%s\n' "$UDEV_RULE_CONTENT" > /dev/.udev/rules.d/99-dh-wc-noipod.rules 2>/dev/null && UDEV_TARGETS="${UDEV_TARGETS} /dev/.udev/rules.d/99-dh-wc-noipod.rules"
fi
UDEV_VER=$(udevadm --version 2>/dev/null || echo "none")
UDEV_RELOAD=$(udevadm control --reload-rules 2>&1 || echo "err")

# Zero-race gate: lock bus dir (/dev/bus/usb/002 & /proc/bus/usb/002) to 0700 root:root BEFORE wIndex=4 re-enum!
for B3 in $APPLE_BUSES; do
  record_and_lock_path "/dev/bus/usb/$B3" 0700 1
  record_and_lock_path "/proc/bus/usb/$B3" 0700 1
done
record_and_lock_path /proc/dh_usb_port_reset 0600 0
lock_apple_usb_nodes

# Compact 1-line forensic proof of udev, bus lock, and AppMediaPlayer privileges
AMP_PID=$(pidof AppMediaPlayer 2>/dev/null | cut -d' ' -f1)
AMP_CREDS="none"
if [ -n "$AMP_PID" ] && [ -r "/proc/$AMP_PID/status" ]; then
  AMP_CREDS=$(awk '/^(Uid|Groups|CapEff):/{gsub(/[ \t]+/," "); printf "%s; ", $0}' "/proc/$AMP_PID/status" 2>/dev/null)
fi
BUS_LS=$(ls -ld /run/udev /dev/.udev /dev/bus/usb/002 /proc/bus/usb/002 /proc/dh_usb_port_reset 2>/dev/null | tr '\n' '|' )
echo "$(date) run-dhwc R1.4.24: udev_ver=${UDEV_VER} rules=[${UDEV_TARGETS}] reload=[${UDEV_RELOAD}] buses=[${APPLE_BUSES}] amp_pid=${AMP_PID:-none} amp=[${AMP_CREDS}] ls=[${BUS_LS}]" >> "$LOG"

rm -f "$FIFO" /tmp/dhwc-status.txt 2>/dev/null
mkfifo -m 0600 "$FIFO" 2>/dev/null || true

# Launch dh-ui.py in dedicated 'wc' mode (skip overlay/touch grab when WC_AUTH_ONLY=1)
if [ "${WC_AUTH_ONLY:-0}" != "1" ] && [ -x /usr/bin/python ] && [ -f "$D/dh-ui.py" ]; then
  /usr/bin/python "$D/dh-ui.py" wc $$ "$FIFO" "$TOUCH_DEV" 1280 720 "$D/dh-ui.log" "$LOG" "${WC_BT_AUDIO:-0}" </dev/null >/dev/null 2>&1 &
  UIPID=$!
fi

export DHCP_AUDIO_DEV=${WC_AUDIO_DEV:-plughw:0,0}
# The stock hardware decoder is on by default, this folder can switch it off for this mode
if [ -e "$D/disable-mixvideo" ] || [ -e /navi/WC_INSTALL/disable-mixvideo ]; then
  export DHCP_MIXVIDEO=0
fi
VID_CMD=""
[ -x /rw_data/dhcp/cp-video.sh ] && VID_CMD="/rw_data/dhcp/cp-video.sh"
[ -z "$VID_CMD" ] && [ -x /rw_data/aahu/aa-video.sh ] && VID_CMD="/rw_data/aahu/aa-video.sh"
[ -z "$VID_CMD" ] && echo "$(date) run-dhwc: WARN no video sink (cp-video.sh/aa-video.sh missing)" >> "$LOG"
AUD_CMD=""
MIX_CMD=""
MIC_CMD=""
# The player is set up in both modes: it only starts when the iPhone really opens a sound stream over USB
[ -x /rw_data/dhcp/cp-audio.sh ] && AUD_CMD="/rw_data/dhcp/cp-audio.sh"
if [ -x /usr/bin/python ] && [ ! -e "$D/disable-mix" ] && [ ! -e /navi/WC_INSTALL/disable-mix ]; then
  if [ -x /rw_data/dhcp/aa-mix.py ]; then
    MIX_CMD="/usr/bin/python /rw_data/dhcp/aa-mix.py"
  elif [ -x /rw_data/aahu/aa-mix.py ]; then
    MIX_CMD="/usr/bin/python /rw_data/aahu/aa-mix.py"
  fi
fi
if [ "$WC_BT_AUDIO" = "0" ] && [ "${WC_MIC:-1}" != "0" ]; then
  [ -x /rw_data/dhcp/cp-mic.sh ] && MIC_CMD="/rw_data/dhcp/cp-mic.sh"
  [ -z "$MIC_CMD" ] && [ -x /rw_data/aahu/aa-mic.sh ] && MIC_CMD="/rw_data/aahu/aa-mic.sh"
fi
HUD_CMD=""
if [ "${WC_HUD:-1}" != "0" ] && [ -x /usr/bin/python ] && [ -f "$D/aa-hud.py" ]; then
  HUD_CMD="/usr/bin/python $D/aa-hud.py"
fi

echo $$ > /tmp/dhwc-active
set -- -p "${WC_DPI:-180}" -s /tmp/dhwc-status.txt -m "$D/mfi" -l "$D/lockdown" -P "$FIFO"
[ "${WC_PROBE_I2C:-1}" != "0" ] && set -- --probe-i2c "$@"
[ "${WC_AUTH_ONLY:-0}" = "1" ] && set -- --auth-only "$@"
[ "${WC_BT_AUDIO:-0}" = "1" ] && [ "$NAV_SPLIT" = "0" ] && set -- --bt-audio "$@"
[ "$NAV_SPLIT" = "1" ] && set -- --nav-split "$SPLIT_OFF" "$@"
[ "${WC_PRESTART:-1}" = "0" ] && set -- --no-prestart "$@"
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
