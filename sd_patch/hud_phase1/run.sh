#!/bin/sh
# Phase 1 READ-ONLY HUD/Cluster TBT Passive Discovery Script (Genesis DH 9.2" DIS)
# Strictly zero-TX: copies 3 read-only system libs/binaries and runs 75s passive CAN + D-Bus capture.
# Triggered one-shot by AppUpgrade ONLY when /navi/HUD_CAPTURE/ARMED exists (removed immediately).
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
DIR=$(cd "$(dirname "$0")" && pwd)
[ -f "$DIR/ARMED" ] || exit 0
# Per-boot RAM lock prevents duplicate runs during this boot, while keeping ARMED on SD
# until the full 75s capture finishes (survives reboot right after AppUpgrade!).
mkdir /tmp/hud-capture.lock 2>/dev/null || exit 0

SDROOT=$(dirname "$DIR")
[ -w "$SDROOT" ] || mount -o remount,rw "$SDROOT" 2>/dev/null
OUT="$SDROOT/HUD_DIAG"
mkdir -p "$OUT" 2>/dev/null || exit 0
LOG="$OUT/capture.log"
echo "=== HUD Phase 1 READ-ONLY Capture $(date) ===" > "$LOG"

show_msg() {
  [ -x /usr/bin/python ] || return 0
  B_BG="$1"; B_L1="$2"; B_L2="$3"; B_SEC="$4"
  export DISPLAY=:0
  for app in AppHomeMenu UIStateManagerDaemon AppStandBy; do
    P=$(pidof "$app" 2>/dev/null | cut -d' ' -f1)
    [ -n "$P" ] && [ -r "/proc/$P/environ" ] || continue
    XAUTH=$(tr '\0' '\n' < "/proc/$P/environ" 2>/dev/null | sed -n 's/^XAUTHORITY=//p' | head -n 1)
    [ -n "$XAUTH" ] && export XAUTHORITY="$XAUTH" && break
  done
  [ -z "${XAUTHORITY:-}" ] && [ -r /home/meego/.Xauthority ] && export XAUTHORITY=/home/meego/.Xauthority
  /usr/bin/python - "$B_BG" "$B_L1" "$B_L2" "$B_SEC" <<'PYEOF' >/dev/null 2>&1
# -*- coding: utf-8 -*-
import sys, time, ctypes
try:
    mode = sys.argv[1]
    l1 = sys.argv[2].encode('ascii', 'ignore')
    l2 = sys.argv[3].encode('ascii', 'ignore')
    dur = float(sys.argv[4])
    libx = ctypes.CDLL('libX11.so.6')
    c_ulong, c_long, c_void_p, c_int, c_char_p = ctypes.c_ulong, ctypes.c_long, ctypes.c_void_p, ctypes.c_int, ctypes.c_char_p
    class XSetWinAttr(ctypes.Structure):
        _fields_ = [
            ('background_pixmap', c_ulong), ('background_pixel', c_ulong),
            ('border_pixmap', c_ulong), ('border_pixel', c_ulong),
            ('bit_gravity', c_int), ('win_gravity', c_int), ('backing_store', c_int),
            ('backing_planes', c_ulong), ('backing_pixel', c_ulong),
            ('save_under', c_int), ('event_mask', c_long), ('do_not_propagate_mask', c_long),
            ('override_redirect', c_int), ('colormap', c_ulong), ('cursor', c_ulong),
        ]
    libx.XOpenDisplay.argtypes = [c_char_p]; libx.XOpenDisplay.restype = c_void_p
    libx.XDefaultScreen.argtypes = [c_void_p]; libx.XDefaultScreen.restype = c_int
    libx.XDefaultDepth.argtypes = [c_void_p, c_int]; libx.XDefaultDepth.restype = c_int
    libx.XDefaultRootWindow.argtypes = [c_void_p]; libx.XDefaultRootWindow.restype = c_ulong
    libx.XWhitePixel.argtypes = [c_void_p, c_int]; libx.XWhitePixel.restype = c_ulong
    libx.XCreateSimpleWindow.argtypes = [c_void_p, c_ulong, c_int, c_int, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, c_ulong, c_ulong]
    libx.XCreateSimpleWindow.restype = c_ulong
    libx.XChangeWindowAttributes.argtypes = [c_void_p, c_ulong, c_ulong, ctypes.POINTER(XSetWinAttr)]
    libx.XCreateGC.argtypes = [c_void_p, c_ulong, c_ulong, c_void_p]; libx.XCreateGC.restype = c_void_p
    libx.XSetForeground.argtypes = [c_void_p, c_void_p, c_ulong]
    libx.XFillRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, ctypes.c_uint, ctypes.c_uint]
    libx.XDrawRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, ctypes.c_uint, ctypes.c_uint]
    libx.XDrawString.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_char_p, c_int]
    libx.XMapRaised.argtypes = [c_void_p, c_ulong]
    libx.XUnmapWindow.argtypes = [c_void_p, c_ulong]
    libx.XDestroyWindow.argtypes = [c_void_p, c_ulong]
    libx.XSync.argtypes = [c_void_p, c_int]
    libx.XCloseDisplay.argtypes = [c_void_p]
    dpy = libx.XOpenDisplay(None)
    if not dpy:
        sys.exit(0)
    scr = libx.XDefaultScreen(dpy)
    depth = libx.XDefaultDepth(dpy, scr)
    root = libx.XDefaultRootWindow(dpy)
    white = libx.XWhitePixel(dpy, scr)
    r, g, b = (0x0d, 0x47, 0xa1) if mode == 'blue' else (0x1b, 0x5e, 0x20)
    bg = (((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)) if depth <= 16 else ((r << 16) | (g << 8) | b)
    W, H = 720, 104
    win = libx.XCreateSimpleWindow(dpy, root, 280, 130, W, H, 3, white, bg)
    swa = XSetWinAttr(); swa.override_redirect = 1
    libx.XChangeWindowAttributes(dpy, win, 1 << 9, ctypes.byref(swa))
    gc = libx.XCreateGC(dpy, win, 0, None)
    t0 = time.time()
    while time.time() - t0 < dur:
        libx.XMapRaised(dpy, win)
        libx.XSetForeground(dpy, gc, bg)
        libx.XFillRectangle(dpy, win, gc, 0, 0, W, H)
        libx.XSetForeground(dpy, gc, white)
        libx.XDrawRectangle(dpy, win, gc, 4, 4, W - 9, H - 9)
        libx.XDrawString(dpy, win, gc, 28, 44, l1, len(l1))
        libx.XDrawString(dpy, win, gc, 28, 74, l2, len(l2))
        libx.XSync(dpy, 0)
        time.sleep(0.25)
    libx.XUnmapWindow(dpy, win)
    libx.XDestroyWindow(dpy, win)
    libx.XSync(dpy, 0)
    libx.XCloseDisplay(dpy)
except Exception:
    pass
PYEOF
}

# 1. Read-only snapshot of CAN/MOST/Micom libs & system interfaces
{
  echo "=== uname ==="; uname -a
  echo "=== ifconfig -a ==="; ifconfig -a 2>/dev/null
  echo "=== lsmod ==="; lsmod 2>/dev/null
  echo "=== /proc/net/can ==="; cat /proc/net/can/stats /proc/net/can/rcvlist_all 2>/dev/null
  echo "=== /dev can/micom ==="; ls -la /dev/can* /dev/micom* /dev/ttyAM* 2>/dev/null
  echo "=== find QCAN/micom/MOST ==="; find /usr/lib /app /bin /sbin -maxdepth 3 \( -name '*QCAN*' -o -name 'micommanager*' -o -name '*MOSTManager*' \) 2>/dev/null
  echo "=== ps ==="; ps 2>/dev/null
} > "$OUT/sysinfo.txt" 2>&1

for f in /usr/lib/libDHAVN_QCANController.so.1 /app/bin/micommanager_userspace /app/bin/DHAVN_MOSTManager /usr/bin/micommanager_userspace /usr/bin/DHAVN_MOSTManager; do
  if [ -r "$f" ]; then
    BN=$(basename "$f")
    cp -L "$f" "$OUT/$BN" 2>/dev/null && echo "copied $f -> $OUT/$BN" >> "$LOG"
  fi
done
sync

# 2. Wait until stock UI is settled (in case triggered during boot/restart)
n=0
while [ $n -lt 60 ]; do
  pidof AppHomeMenu >/dev/null 2>&1 && pidof UIStateManagerDaemon >/dev/null 2>&1 && break
  sleep 2; n=$((n + 1))
done
sleep 5

show_msg blue "HUD PHASE-1 CAPTURE STARTED (75s, READ-ONLY)" "While PARKED(P): Start a route in Stock Navi, wait 30s, then Cancel!" 5

# 3. Run 75-second passive CAN + D-Bus listeners in parallel (ZERO TX)
/usr/bin/python "$DIR/can-sniff.py" "$OUT/can-capture.log" 75 >> "$LOG" 2>&1 &
PID_CAN=$!
/usr/bin/python "$DIR/dbus-sniff.py" "$OUT/dbus-capture.log" 75 >> "$LOG" 2>&1 &
PID_DBUS=$!

wait "$PID_CAN" 2>/dev/null
wait "$PID_DBUS" 2>/dev/null
# Disarm ONLY after the full 75s capture completes so a mid-capture reboot cleanly retries
rm -f "$DIR/ARMED" 2>/dev/null
rmdir /tmp/hud-capture.lock 2>/dev/null
sync

echo "=== HUD Phase 1 Capture Done $(date) ===" >> "$LOG"
ls -la "$OUT" >> "$LOG" 2>&1
sync

show_msg green "HUD PHASE-1 CAPTURE COMPLETE!" "Safe to remove SD and bring HUD_DIAG folder to PC." 5
