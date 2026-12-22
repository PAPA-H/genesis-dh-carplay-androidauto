#!/bin/sh
# VM-ONLY CarPlay picture test. No real dongle: cp-vmfeed.py plays a colour-bar H.264 into dhcp
# over a pipe, dhcp decodes it on the stock GStreamer/vaapi and paints it fullscreen on X :0,
# so a QEMU screendump can confirm the CarPlay video path end to end. Staged by mkfake (CP_ON=1)
# at /app/share/cp and launched from the boot hook. NOT for the real car (that uses run-dhcp.sh).
D=$(cd "$(dirname "$0")" && pwd)
LOG=${CP_LOG:-/tmp/cp-vmtest.log}
exec 2>>"$LOG"
echo "=== $(date) cp-vmtest start from $D ===" >&2

# borrow the stock X session cookie (same as run-dhcp.sh)
export DISPLAY=:0
for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
  P=$(pidof $app | cut -d' ' -f1)
  [ -n "$P" ] || continue
  for kv in $(tr '\0' '\n' < /proc/$P/environ | grep -E '^(DISPLAY|XAUTHORITY|DBUS_SESSION_BUS_ADDRESS)='); do export "$kv"; done
  break
done
echo "X: DISPLAY=$DISPLAY XAUTHORITY=$XAUTHORITY (from $app)" >&2

# GStreamer 0.10 plugin set (HW decode via vaapi; ximagesink as the safe sink in the VM)
export GST_REGISTRY=/tmp/cp-registry.bin
mkdir -p /tmp/cpgst
for p in coreelements ffmpeg ffmpegcolorspace h264parse videoparsersbad vaapi xvimagesink ximagesink; do
  ln -sf /usr/lib/gstreamer-0.10/libgst$p.so /tmp/cpgst/ 2>/dev/null
done
export GST_PLUGIN_SYSTEM_PATH=/tmp/cpgst
export LIBVA_DRIVER_NAME=${LIBVA_DRIVER_NAME:-emgd}

# pick a decoder: vaapidecode if a VA display comes up, else software ffdec_h264
if gst-launch-0.10 videotestsrc num-buffers=1 ! vaapidecode ! fakesink >/dev/null 2>&1; then
  DEC="vaapidecode ! ffmpegcolorspace"
  echo "decoder: vaapidecode (HW)" >&2
else
  DEC="ffdec_h264 ! ffmpegcolorspace"
  echo "decoder: ffdec_h264 (SW fallback)" >&2
fi

# dhcp runs this gst pipeline as its video sink and writes raw Annex-B H.264 to its stdin (fd 0).
# ximagesink paints it on X; force-aspect-ratio off so it fills the stock 1280x720.
VIDEO_SINK="gst-launch-0.10 fdsrc fd=0 ! h264parse ! $DEC ! ximagesink sync=false force-aspect-ratio=false"

# cp-vmfeed.py is the fake dongle: it starts dhcp (-t pipe transport) and streams colorbar.h264.
# dhcp gets -V so it spawns the sink above; no -D so the video is fullscreen (not gated on an app).
echo "launching feeder+dhcp; sink: $VIDEO_SINK" >&2
python "$D/cp-vmfeed.py" "$D/colorbar.h264" "$D/dhcp" -V "$VIDEO_SINK" -g -W 1280x720 >>"$LOG" 2>&1 &
FEEDPID=$!
echo "feeder pid=$FEEDPID" >&2
trap 'kill $FEEDPID 2>/dev/null' INT TERM
wait $FEEDPID
