#!/usr/bin/python
# -*- coding: utf-8 -*-
# DH Head Unit X11 Controller for Dongle-Free iPhone USB Screen Mirroring (View-Only, Python 2.6, pure ASCII).
#
# Safety & UX guarantees:
# - PASSIVE ON PLUG-IN: Never touches USB iPhone until user taps floating [ iPhone Mirror ] button!
# - EXCLUSIVE ARBITRATION: Writes /tmp/im-active and waits for idle aahu to exit BEFORE starting mirror.
# - REARVIEW CAMERA FIRST: SubstructureNotifyMask detects AppCamera in <=40ms, immediately unmaps all
#   windows, releases event0 EVIOCGRAB, sends 'stop' to imirror, and clears /tmp/im-active.
# - VIEW-ONLY TOUCH SAFETY: Grabs event0 ONLY while mirror video is shown (never mid-touch, NEVER grabs
#   event1/event2!). Any tap shows a 3s top-right [ X Exit ] pill; tapping Exit or pressing DIS HOME/BACK
#   exits cleanly and restores stock UI.
# - PAIRING BANNER: Displays /tmp/im-status.txt prompts ("Unlock iPhone / Tap [Trust]") cleanly on screen.

import os, sys, time, glob, fcntl, select, signal, struct, ctypes, threading

try:
    os.closerange(3, 64)
except Exception:
    pass

PARENT_PID  = int(sys.argv[1]) if len(sys.argv) > 1 else 0
FIFO_PATH   = sys.argv[2] if len(sys.argv) > 2 else '/tmp/im.fifo'
TOUCH_DEV   = sys.argv[3] if len(sys.argv) > 3 else '/dev/input/event0'
SCR_W       = int(sys.argv[4]) if len(sys.argv) > 4 else 1280
SCR_H       = int(sys.argv[5]) if len(sys.argv) > 5 else 720
LOG_PATH    = sys.argv[6] if len(sys.argv) > 6 else '/rw_data/imirror/im-ui.log'
STATUS_PATH = sys.argv[7] if len(sys.argv) > 7 else '/tmp/im-status.txt'
ACTIVE_FLAG = '/tmp/im-active'

BTN_X, BTN_Y, BTN_W, BTN_H = 152, 8, 135, 76
EXIT_X, EXIT_Y, EXIT_W, EXIT_H = 1116, 14, 148, 48
BAN_X, BAN_Y, BAN_W, BAN_H = 260, 290, 760, 120

state_lock = threading.Lock()

state = {
    'running': True,
    'ui_shown': False,
    'btn_visible': False,
    'exit_visible': False,
    'exit_until': 0.0,
    'trigger_start': False,
    'trigger_stop': False,
    'stop_reason': '',
    'last_tap_ts': 0.0,
    'user_active': False,
    'pending_start': False,
}

_wake_r, _wake_w = -1, -1
try:
    _wake_r, _wake_w = os.pipe()
    for _fd in (_wake_r, _wake_w):
        _fl = fcntl.fcntl(_fd, fcntl.F_GETFL)
        fcntl.fcntl(_fd, fcntl.F_SETFL, _fl | os.O_NONBLOCK)
except Exception:
    _wake_r, _wake_w = -1, -1

def wake_touch():
    if _wake_w >= 0:
        try: os.write(_wake_w, b'w')
        except Exception: pass

def set_ui_shown(val):
    val = bool(val)
    if state['ui_shown'] != val:
        state['ui_shown'] = val
        wake_touch()

def _on_sig(s, f):
    state['running'] = False
    wake_touch()

signal.signal(signal.SIGTERM, _on_sig)
signal.signal(signal.SIGINT, _on_sig)

def log(msg):
    try:
        if os.path.exists(LOG_PATH) and os.path.getsize(LOG_PATH) > 131072:
            try: os.rename(LOG_PATH, LOG_PATH + '.old')
            except Exception: pass
        f = open(LOG_PATH, 'a')
        f.write('[im-ui %.2f] %s\n' % (time.time(), msg))
        f.close()
    except Exception:
        pass

def parent_alive():
    if PARENT_PID <= 0:
        return True
    try:
        os.kill(PARENT_PID, 0)
        return True
    except Exception:
        return False

def set_active_flag(on):
    try:
        if on:
            tmp = ACTIVE_FLAG + '.tmp'
            f = open(tmp, 'w')
            f.write('%d\n' % os.getpid())
            f.close()
            os.rename(tmp, ACTIVE_FLAG)
        else:
            if os.path.exists(ACTIVE_FLAG):
                os.unlink(ACTIVE_FLAG)
    except Exception:
        pass

def has_proc_named(name):
    try:
        for p in os.listdir('/proc'):
            if not p.isdigit():
                continue
            try:
                argv0 = open('/proc/%s/cmdline' % p, 'r').read().split('\0')[0]
                if argv0 == name or argv0.endswith('/' + name):
                    return True
            except Exception:
                continue
    except Exception:
        pass
    return False

def usb_state():
    has_cp = False
    has_ip = False
    for vf in glob.glob('/sys/bus/usb/devices/*/idVendor'):
        try:
            vid = open(vf, 'r').read().strip().lower()
            if vid == '1314':
                has_cp = True
            elif vid == '05ac':
                d = os.path.dirname(vf)
                pid_s = open(os.path.join(d, 'idProduct'), 'r').read().strip().lower()
                pid = int(pid_s, 16)
                if 0x1290 <= pid <= 0x12af:
                    has_ip = True
        except Exception:
            continue
    return has_ip, has_cp

def read_status():
    try:
        return open(STATUS_PATH, 'r').read().strip()
    except Exception:
        return ''

def send_fifo(line, retries=5):
    tries = max(1, retries)
    for i in range(tries):
        try:
            fd = os.open(FIFO_PATH, os.O_WRONLY | os.O_NONBLOCK)
            try:
                os.write(fd, line.encode('ascii'))
                return True
            finally:
                os.close(fd)
        except Exception:
            if i + 1 < tries:
                time.sleep(0.05)
    return False

# ---------- X11 bindings (pure ctypes, c_void_p for XFree safety) ----------
try:
    libx = ctypes.CDLL('libX11.so.6')
except Exception:
    log('FATAL: cannot load libX11.so.6')
    sys.exit(0)

c_ulong, c_long, c_void_p, c_int, c_uint, c_char_p = (
    ctypes.c_ulong, ctypes.c_long, ctypes.c_void_p, ctypes.c_int, ctypes.c_uint, ctypes.c_char_p)

class XWinAttr(ctypes.Structure):
    _fields_ = [
        ('x', c_int), ('y', c_int), ('width', c_int), ('height', c_int),
        ('border_width', c_int), ('depth', c_int), ('visual', c_void_p),
        ('root', c_ulong), ('c_class', c_int), ('bit_gravity', c_int),
        ('win_gravity', c_int), ('backing_store', c_int),
        ('backing_planes', c_ulong), ('backing_pixel', c_ulong),
        ('save_under', c_int), ('colormap', c_ulong), ('map_installed', c_int),
        ('map_state', c_int), ('all_event_masks', c_long),
        ('your_event_mask', c_long), ('do_not_propagate_mask', c_long),
        ('override_redirect', c_int), ('screen', c_void_p),
    ]

class XSetWinAttr(ctypes.Structure):
    _fields_ = [
        ('background_pixmap', c_ulong), ('background_pixel', c_ulong),
        ('border_pixmap', c_ulong), ('border_pixel', c_ulong),
        ('bit_gravity', c_int), ('win_gravity', c_int),
        ('backing_store', c_int), ('backing_planes', c_ulong),
        ('backing_pixel', c_ulong), ('save_under', c_int),
        ('event_mask', c_long), ('do_not_propagate_mask', c_long),
        ('override_redirect', c_int), ('colormap', c_ulong), ('cursor', c_ulong),
    ]

class XWinChanges(ctypes.Structure):
    _fields_ = [
        ('x', c_int), ('y', c_int), ('width', c_int), ('height', c_int),
        ('border_width', c_int), ('sibling', c_ulong), ('stack_mode', c_int),
    ]

class XClassHintSet(ctypes.Structure):
    _fields_ = [('res_name', c_char_p), ('res_class', c_char_p)]

class XClassHintGet(ctypes.Structure):
    _fields_ = [('res_name', c_void_p), ('res_class', c_void_p)]

class XAnyEvent(ctypes.Structure):
    _fields_ = [
        ('type', c_int), ('serial', c_ulong), ('send_event', c_int),
        ('display', c_void_p), ('window', c_ulong), ('pad', c_long * 24),
    ]

class XKeyEvent(ctypes.Structure):
    _fields_ = [
        ('type', c_int), ('serial', c_ulong), ('send_event', c_int),
        ('display', c_void_p), ('window', c_ulong),
        ('root', c_ulong), ('subwindow', c_ulong), ('time', c_ulong),
        ('x', c_int), ('y', c_int), ('x_root', c_int), ('y_root', c_int),
        ('state', c_uint), ('keycode', c_uint), ('same_screen', c_int),
    ]

class XErrorEvent(ctypes.Structure):
    _fields_ = [
        ('type', c_int), ('display', c_void_p), ('resourceid', c_ulong), ('serial', c_ulong),
        ('error_code', ctypes.c_ubyte), ('request_code', ctypes.c_ubyte), ('minor_code', ctypes.c_ubyte),
    ]

ERRCB = ctypes.CFUNCTYPE(c_int, c_void_p, c_void_p)
xerr_state = {'code': 0}
def _ignore_err(d, e):
    try:
        if e:
            xerr_state['code'] = int(XErrorEvent.from_address(e).error_code)
    except Exception:
        pass
    return 0
_err_cb = ERRCB(_ignore_err)

libx.XOpenDisplay.restype = c_void_p; libx.XOpenDisplay.argtypes = [c_char_p]
libx.XDefaultScreen.restype = c_int; libx.XDefaultScreen.argtypes = [c_void_p]
libx.XDefaultDepth.restype = c_int; libx.XDefaultDepth.argtypes = [c_void_p, c_int]
libx.XDefaultRootWindow.restype = c_ulong; libx.XDefaultRootWindow.argtypes = [c_void_p]
libx.XBlackPixel.restype = c_ulong; libx.XBlackPixel.argtypes = [c_void_p, c_int]
libx.XWhitePixel.restype = c_ulong; libx.XWhitePixel.argtypes = [c_void_p, c_int]
libx.XSetErrorHandler.argtypes = [ERRCB]
libx.XCreateSimpleWindow.restype = c_ulong
libx.XCreateSimpleWindow.argtypes = [c_void_p, c_ulong, c_int, c_int, c_uint, c_uint, c_uint, c_ulong, c_ulong]
libx.XChangeWindowAttributes.argtypes = [c_void_p, c_ulong, c_ulong, ctypes.POINTER(XSetWinAttr)]
libx.XConfigureWindow.argtypes = [c_void_p, c_ulong, c_uint, ctypes.POINTER(XWinChanges)]
libx.XSelectInput.argtypes = [c_void_p, c_ulong, c_long]
libx.XSetClassHint.argtypes = [c_void_p, c_ulong, ctypes.POINTER(XClassHintSet)]
libx.XGetClassHint.argtypes = [c_void_p, c_ulong, ctypes.POINTER(XClassHintGet)]
libx.XStoreName.argtypes = [c_void_p, c_ulong, c_char_p]
libx.XFetchName.argtypes = [c_void_p, c_ulong, ctypes.POINTER(c_void_p)]
libx.XMapWindow.argtypes = [c_void_p, c_ulong]
libx.XMapRaised.argtypes = [c_void_p, c_ulong]
libx.XUnmapWindow.argtypes = [c_void_p, c_ulong]
libx.XMoveResizeWindow.argtypes = [c_void_p, c_ulong, c_int, c_int, c_uint, c_uint]
libx.XQueryTree.argtypes = [c_void_p, c_ulong, ctypes.POINTER(c_ulong), ctypes.POINTER(c_ulong), ctypes.POINTER(ctypes.POINTER(c_ulong)), ctypes.POINTER(c_uint)]
libx.XGetWindowAttributes.argtypes = [c_void_p, c_ulong, ctypes.POINTER(XWinAttr)]
libx.XCreateGC.restype = c_void_p; libx.XCreateGC.argtypes = [c_void_p, c_ulong, c_ulong, c_void_p]
libx.XSetForeground.argtypes = [c_void_p, c_void_p, c_ulong]
libx.XFillRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_uint, c_uint]
libx.XDrawRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_uint, c_uint]
libx.XDrawString.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_char_p, c_int]
libx.XPending.restype = c_int; libx.XPending.argtypes = [c_void_p]
libx.XNextEvent.argtypes = [c_void_p, ctypes.POINTER(XAnyEvent)]
libx.XFree.argtypes = [c_void_p]
libx.XSync.argtypes = [c_void_p, c_int]
libx.XFlush.argtypes = [c_void_p]
libx.XConnectionNumber.restype = c_int; libx.XConnectionNumber.argtypes = [c_void_p]
libx.XGrabKey.argtypes = [c_void_p, c_int, c_uint, c_ulong, c_int, c_int, c_int]
libx.XUngrabKey.argtypes = [c_void_p, c_int, c_uint, c_ulong]
libx.XUngrabKeyboard.argtypes = [c_void_p, c_ulong]

def pack_rgb(depth, r, g, b):
    if depth == 16:
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
    return (r << 16) | (g << 8) | b

# ---------- Stock-look status bar button (same size, colours and corner as the stock Home button) ----------
# Icons are 4-bit alpha masks made by androidauto/lab/gen_btn_icons.py
ICON_W, ICON_H = 56, 50
BTN_ICONS = {
    'im': (
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000005cffffffffffffffffffffffffffffffffd60000'
        '0000000000000005ffffffffffffffffffffffffffffffffffff6000'
        '000000000000000cffffffffffffffffffffffffffffffffffffd000'
        '000000000000000fffe888888888888888888888888888888efff100'
        '000000000000000fff80000000000000000000000000000007fff100'
        '000000000000000fff80000000000000000000000000000007fff100'
        '000000000000000fff80000000000000000000000000000007fff100'
        '000000000000000fff80000000000000049400000000000007fff100'
        '000000000000000000000000000000001efe40000000000007fff100'
        '000000000000000000000000000000001efff5000000000007fff100'
        '00005cffffffffffffd600000000000004efff500000000007fff100'
        '0005ffffffffffffffff600000000000003efff60000000007fff100'
        '000cffffffffffffffffd00001898888888bffff7000000007fff100'
        '000ffffffffffffffffff10008fffffffffffffff500000007fff100'
        '000fff200000000002fff10008fffffffffffffff500000007fff100'
        '000fff000000000000eff10001899999999bffff8000000007fff100'
        '000fff000000000000eff10000000000003efff70000000007fff100'
        '000fff000000000000eff1000000000004efff600000000007fff100'
        '000fff000000000000eff100000000001efff6000000000007fff100'
        '000fff000000000000eff100000000001eff50000000000007fff100'
        '000fff000000000000eff10000000000049400000000000007fff100'
        '000fff000000000000eff10000000000000000000000000007fff100'
        '000fff000000000000eff10000000000000000000000000007fff100'
        '000fff000000000000eff10000000000000000000000000007fff100'
        '000fff000000000000eff1067777777777777777777777777efff100'
        '000fff000000000000eff10effffffffffffffffffffffffffffe000'
        '000fff000000000000eff10effffffffffffffffffffffffffff7000'
        '000fff000000000000eff10effffffffffffffffffffffffffe70000'
        '000fff000000000000eff1011111ffffffffffff2111111111000000'
        '000fff000000000000eff1000000ffffffffffff1000000000000000'
        '000fff000000000000eff1000000ffffffffffff1000000000000000'
        '000fff000000000000eff1008ffffffffffffffffff9000000000000'
        '000fff000000000000eff100ffffffffffffffffffff100000000000'
        '000fff977777777778fff100dffffffffffffffffffe000000000000'
        '000ffffffffaaffffffff10038888888888888888883000000000000'
        '000fffffffa00afffffff10000000000000000000000000000000000'
        '000dffffffa00affffffe00000000000000000000000000000000000'
        '0006fffffffaafffffff700000000000000000000000000000000000'
        '00006dffffffffffffe7000000000000000000000000000000000000'
        '00000011111111111100000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
    ),
}
# Red channel per row, read off the stock Home button (green = red + 24, blue = red + 53)
BTN_ROWS = (42, 42, 42, 42, 41, 41, 41, 40, 40, 39, 38, 38, 37, 37, 36, 35, 35, 34, 33, 33, 32, 31, 31, 30, 29, 28, 28, 27,
            26, 25, 24, 24, 14) + (5,) * 24 + (6, 6, 6, 7, 8, 9, 10, 11, 12, 13, 14, 16, 19, 22, 25, 28, 31)

def button_pixels(kind, w, h):
    # Returns rows of (r, g, b)
    icon = BTN_ICONS[kind]
    ox, oy = (w - ICON_W) // 2, (h - ICON_H) // 2
    bar, line, light = (14, 19, 24), (28, 28, 29), (129, 144, 158)
    def cover(x, y, inset, rad):
        # Coverage 0..1 of a rounded rectangle at the pixel centre
        x0 = min(x + 0.5, w - x - 0.5) - inset
        y0 = min(y + 0.5, h - y - 0.5) - inset
        if x0 < rad and y0 < rad:
            d = rad - ((rad - x0) ** 2 + (rad - y0) ** 2) ** 0.5
        else:
            d = min(x0, y0)
        return max(0.0, min(1.0, d + 0.5))
    def mix(a, b, t):
        return tuple([int(a[i] + (b[i] - a[i]) * t + 0.5) for i in (0, 1, 2)])
    def alpha(x, y):
        if 0 <= x < ICON_W and 0 <= y < ICON_H:
            return int(icon[y * ICON_W + x], 16) / 15.0
        return 0.0
    out = []
    for y in range(h):
        i = y - 2
        r = BTN_ROWS[max(0, min(len(BTN_ROWS) - 1, i))]
        fill = (r, r + 24, r + 53)
        g = max(140, min(252, 252 - (y - oy - 4) * 5 // 2))
        row = []
        for x in range(w):
            c = fill
            if x < 10 or x >= w - 10 or y < 3 or y >= h - 2:
                inner = cover(x, y, 1.0, 9.0)
                if y < 10:
                    c = mix(fill, light, max(0.0, inner - cover(x, y - 1, 1.0, 9.0)))
                c = mix(mix(bar, line, cover(x, y, 0.0, 10.0)), c, inner)
            ix, iy = x - ox, y - oy
            if 0 <= ix < ICON_W and -1 <= iy < ICON_H:
                a = alpha(ix, iy)
                if a < 1.0:
                    c = mix(c, (2, 3, 4), alpha(ix, iy + 1) * 0.85)
                c = mix(c, (g, g, g), a)
            row.append(c)
        out.append(row)
    return out

class XImageHead(ctypes.Structure):
    _fields_ = [('width', c_int), ('height', c_int), ('xoffset', c_int), ('format', c_int), ('data', c_void_p),
                ('byte_order', c_int), ('bitmap_unit', c_int), ('bitmap_bit_order', c_int), ('bitmap_pad', c_int),
                ('depth', c_int), ('bytes_per_line', c_int), ('bits_per_pixel', c_int)]

def set_button_look(dpy, scr, depth, win, kind, w, h):
    # The picture becomes the window background, so X repaints it by itself without flicker.
    # Returns False when anything fails: the caller then keeps the plain drawn button.
    try:
        libx.XDefaultVisual.restype = c_void_p
        libx.XDefaultVisual.argtypes = [c_void_p, c_int]
        libx.XCreateImage.restype = ctypes.POINTER(XImageHead)
        libx.XCreateImage.argtypes = [c_void_p, c_void_p, c_uint, c_int, c_int, c_void_p, c_uint, c_uint, c_int, c_int]
        libx.XCreatePixmap.restype = c_ulong
        libx.XCreatePixmap.argtypes = [c_void_p, c_ulong, c_uint, c_uint, c_uint]
        libx.XPutImage.argtypes = [c_void_p, c_ulong, c_void_p, c_void_p, c_int, c_int, c_int, c_int, c_uint, c_uint]
        libx.XSetWindowBackgroundPixmap.argtypes = [c_void_p, c_ulong, c_ulong]
        libx.XClearWindow.argtypes = [c_void_p, c_ulong]
        libx.XFreePixmap.argtypes = [c_void_p, c_ulong]
        libx.XFreeGC.argtypes = [c_void_p, c_void_p]
        if depth not in (16, 24, 32):
            return False
        img = libx.XCreateImage(dpy, libx.XDefaultVisual(dpy, scr), depth, 2, 0, None, w, h, 32, 0)
        if not img:
            return False
        bpp, bpl = img.contents.bits_per_pixel, img.contents.bytes_per_line
        if bpp not in (16, 32) or img.contents.byte_order != 0:
            libx.XFree(img)
            return False
        n = bpp // 8
        buf = (ctypes.c_ubyte * (bpl * h))()
        y = 0
        for row in button_pixels(kind, w, h):
            p = y * bpl
            for c in row:
                v = pack_rgb(depth, c[0], c[1], c[2])
                for k in range(n):
                    buf[p + k] = (v >> (8 * k)) & 255
                p += n
            y += 1
        libx.XSync(dpy, 0)
        xerr_state['code'] = 0
        img.contents.data = ctypes.addressof(buf)
        pm = libx.XCreatePixmap(dpy, win, w, h, depth)
        pgc = libx.XCreateGC(dpy, pm, 0, None)
        libx.XPutImage(dpy, pm, pgc, img, 0, 0, 0, 0, w, h)
        libx.XSetWindowBackgroundPixmap(dpy, win, pm)
        libx.XSync(dpy, 0)
        img.contents.data = None
        libx.XFree(img)
        libx.XFreeGC(dpy, pgc)
        libx.XFreePixmap(dpy, pm)
        return xerr_state['code'] == 0
    except Exception:
        return False

def x_fetch_name(dpy, w):
    ptr = c_void_p(0)
    if not libx.XFetchName(dpy, w, ctypes.byref(ptr)) or not ptr.value:
        return ''
    try:
        raw = ctypes.string_at(ptr.value)
        try: return raw.decode('ascii', 'ignore')
        except Exception: return str(raw)
    finally:
        libx.XFree(ptr.value)

def x_get_classes(dpy, w):
    ch = XClassHintGet()
    if not libx.XGetClassHint(dpy, w, ctypes.byref(ch)):
        return ('', '')
    c, n = '', ''
    try:
        if ch.res_class:
            try: c = ctypes.string_at(ch.res_class).decode('ascii', 'ignore')
            except Exception: pass
        if ch.res_name:
            try: n = ctypes.string_at(ch.res_name).decode('ascii', 'ignore')
            except Exception: pass
    finally:
        if ch.res_name: libx.XFree(ch.res_name)
        if ch.res_class: libx.XFree(ch.res_class)
    return (c, n)

# ---------- View-Only Evdev Touch & DIS Hard-Key Observer ----------
EVIOCGRAB = 0x40044590
EVIOCGABS_BASE = 0x80184540
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
SYN_REPORT, SYN_DROPPED = 0, 3
BTN_LEFT, BTN_TOUCH = 0x110, 0x14a
ABS_X, ABS_Y = 0x00, 0x01
ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID = 0x2f, 0x35, 0x36, 0x39
EVENT_STRUCT = struct.Struct('IIHHi')

def get_abs_info(fd, code, default_max):
    try:
        res = fcntl.ioctl(fd, EVIOCGABS_BASE + code, b'\x00' * 24)
        val, mn, mx, _, _, _ = struct.unpack('6i', res)
        if mx > mn:
            return True, val, mn, mx
        return False, val, 0, default_max
    except Exception:
        return False, 0, 0, default_max

def touch_loop():
    if os.path.basename(TOUCH_DEV) in ('event1', 'event2'):
        log('SAFETY: refusing to grab hard-key/DIS device %s' % TOUCH_DEV)
        return
    if not TOUCH_DEV or not os.path.exists(TOUCH_DEV):
        log('touch device missing: %s' % TOUCH_DEV)
        return
    fd = -1
    try:
        fd = os.open(TOUCH_DEV, os.O_RDONLY | os.O_NONBLOCK)
    except Exception:
        log('cannot open touch %s (continuing with DIS key observer only)' % TOUCH_DEV)

    is_mt = False
    init_x, min_x, max_x = 0, 0, SCR_W - 1
    init_y, min_y, max_y = 0, 0, SCR_H - 1
    dual_y = False
    init_slot = 0
    if fd >= 0:
        ok_mx, init_x, min_x, max_x = get_abs_info(fd, ABS_MT_POSITION_X, SCR_W - 1)
        ok_my, init_y, min_y, max_y = get_abs_info(fd, ABS_MT_POSITION_Y, SCR_H - 1)
        is_mt = bool(ok_mx and ok_my)
        if not is_mt:
            _, init_x, min_x, max_x = get_abs_info(fd, ABS_X, SCR_W - 1)
            _, init_y, min_y, max_y = get_abs_info(fd, ABS_Y, SCR_H - 1)
        dual_y = (min_x == 0 and min_y == 0 and max_x in (SCR_W, SCR_W - 1) and max_y in (SCR_H * 2, SCR_H * 2 - 1))
        if dual_y:
            max_x, max_y = SCR_W - 1, SCR_H - 1
        _, init_slot, _, _ = get_abs_info(fd, ABS_MT_SLOT, 0)

    # Read-only DIS hard-key observer for HOME(37) / BACK(36) clean exit (NEVER grabbed!)
    key_fd = -1
    if os.path.exists('/dev/input/event1') and TOUCH_DEV != '/dev/input/event1':
        try: key_fd = os.open('/dev/input/event1', os.O_RDONLY | os.O_NONBLOCK)
        except Exception: key_fd = -1

    if fd < 0 and key_fd < 0:
        return

    grabbed = False
    slot = init_slot if is_mt else 0
    slots = {}
    st_rx, st_ry, st_down = init_x, init_y, False
    was_down = False
    press_pt = (0, 0)
    last_pt = (0, 0)

    def scale(raw, mn, mx, span):
        if mx <= mn: return 0
        v = int((raw - mn) * span // (mx - mn + 1))
        return max(0, min(span - 1, v))

    def in_rect(px, py, rx, ry, rw, rh):
        return (rx <= px < rx + rw) and (ry <= py < ry + rh)

    try:
        while state['running'] and parent_alive():
            if fd >= 0:
                want_grab = bool(state['ui_shown'])
                any_down = st_down or any(s.get('tid', -1) >= 0 for s in slots.values())
                if want_grab and (not grabbed) and (not any_down):
                    try:
                        fcntl.ioctl(fd, EVIOCGRAB, 1)
                        grabbed = True
                        log('touch EVIOCGRAB=1 (view-only swallow)')
                    except Exception:
                        pass
                elif (not want_grab) and grabbed:
                    try:
                        fcntl.ioctl(fd, EVIOCGRAB, 0)
                        grabbed = False
                        log('touch EVIOCGRAB=0')
                    except Exception:
                        pass

            sel = []
            if fd >= 0: sel.append(fd)
            if _wake_r >= 0: sel.append(_wake_r)
            if key_fd >= 0: sel.append(key_fd)
            r, _, _ = select.select(sel, [], [], 0.15)

            if key_fd >= 0 and (key_fd in r):
                try: kdata = os.read(key_fd, 16 * 16)
                except Exception: kdata = b''
                koff = 0
                while koff + 16 <= len(kdata):
                    _, _, kt, kc, kv = EVENT_STRUCT.unpack_from(kdata, koff)
                    koff += 16
                    if kt == EV_KEY and kv == 1 and kc in (36, 37, 38):
                        with state_lock:
                            if state['user_active'] or state['pending_start']:
                                lbl = 'HOME' if kc == 37 else ('BACK' if kc == 36 else 'MENU')
                                state['stop_reason'] = 'DIS %s key' % lbl
                                state['trigger_stop'] = True
                                state['trigger_start'] = False

            if _wake_r >= 0 and (_wake_r in r):
                try: os.read(_wake_r, 64)
                except Exception: pass
                if fd >= 0 and (bool(state['ui_shown']) != grabbed):
                    continue

            if fd < 0 or (fd not in r):
                continue
            try: data = os.read(fd, 16 * 32)
            except Exception: continue
            off = 0
            while off + 16 <= len(data):
                _, _, et, ec, ev = EVENT_STRUCT.unpack_from(data, off)
                off += 16
                if et == EV_SYN and ec == SYN_DROPPED:
                    slots.clear(); st_down = False
                elif et == EV_ABS:
                    if ec == ABS_MT_SLOT: slot = ev
                    elif ec == ABS_MT_TRACKING_ID:
                        s = slots.setdefault(slot, {'tid': -1, 'rx': init_x, 'ry': init_y})
                        s['tid'] = ev
                    elif ec == ABS_MT_POSITION_X:
                        s = slots.setdefault(slot, {'tid': -1, 'rx': ev, 'ry': init_y})
                        s['rx'] = ev
                    elif ec == ABS_MT_POSITION_Y:
                        s = slots.setdefault(slot, {'tid': -1, 'rx': init_x, 'ry': ev})
                        s['ry'] = ev
                    elif (not is_mt) and ec == ABS_X: st_rx = ev
                    elif (not is_mt) and ec == ABS_Y: st_ry = ev
                elif et == EV_KEY and ec in (BTN_TOUCH, BTN_LEFT):
                    st_down = (ev != 0)
                elif et == EV_SYN and ec == SYN_REPORT:
                    cur_pt = None
                    if is_mt:
                        for sid in sorted(slots.keys()):
                            s = slots[sid]
                            if s['tid'] >= 0 and ((not dual_y) or s['ry'] < SCR_H):
                                cur_pt = (scale(s['rx'], min_x, max_x, SCR_W), scale(s['ry'], min_y, max_y, SCR_H))
                                break
                    elif st_down and ((not dual_y) or st_ry < SCR_H):
                        cur_pt = (scale(st_rx, min_x, max_x, SCR_W), scale(st_ry, min_y, max_y, SCR_H))

                    if cur_pt:
                        if not was_down:
                            press_pt = cur_pt
                        last_pt = cur_pt
                    elif was_down:
                        px, py = press_pt
                        rx, ry = last_pt
                        now_t = time.time()
                        if state['ui_shown']:
                            if state['exit_visible'] and in_rect(px, py, EXIT_X, EXIT_Y, EXIT_W, EXIT_H) and in_rect(rx, ry, EXIT_X, EXIT_Y, EXIT_W, EXIT_H):
                                with state_lock:
                                    state['stop_reason'] = '[X Exit] tapped'
                                    state['trigger_stop'] = True
                                    state['trigger_start'] = False
                            else:
                                # Reveal 3-second [ X Exit ] overlay on any screen tap
                                state['exit_until'] = now_t + 3.0
                        elif state['btn_visible'] and in_rect(px, py, BTN_X, BTN_Y, BTN_W, BTN_H) and in_rect(rx, ry, BTN_X, BTN_Y, BTN_W, BTN_H):
                            if now_t - state['last_tap_ts'] >= 0.8:
                                state['last_tap_ts'] = now_t
                                log('[iPhone Mirror] button tapped')
                                with state_lock:
                                    state['trigger_start'] = True
                    was_down = bool(cur_pt)
    finally:
        if key_fd >= 0:
            try: os.close(key_fd)
            except Exception: pass
        if grabbed and fd >= 0:
            try: fcntl.ioctl(fd, EVIOCGRAB, 0)
            except Exception: pass
        if fd >= 0:
            try: os.close(fd)
            except Exception: pass

def main():
    log('starting im-ui parent=%d fifo=%s touch=%s' % (PARENT_PID, FIFO_PATH, TOUCH_DEV))
    set_active_flag(False)
    libx.XSetErrorHandler(_err_cb)
    dpy = None
    for _ in range(40):
        if (not state['running']) or (not parent_alive()):
            return
        dpy = libx.XOpenDisplay(None)
        if dpy: break
        time.sleep(0.5)
    if not dpy:
        log('FATAL: XOpenDisplay failed')
        return

    scr = libx.XDefaultScreen(dpy)
    depth = libx.XDefaultDepth(dpy, scr)
    root = libx.XDefaultRootWindow(dpy)
    black = libx.XBlackPixel(dpy, scr)
    white = libx.XWhitePixel(dpy, scr)
    libx.XSelectInput(dpy, root, 1 << 19)
    x_fd = libx.XConnectionNumber(dpy)

    swa = XSetWinAttr(); swa.override_redirect = 1

    # 1. Floating [ iPhone Mirror ] button in top statusbar dead-space
    btn_bg = pack_rgb(depth, 0x45, 0x27, 0xa0)
    btn_win = libx.XCreateSimpleWindow(dpy, root, BTN_X, BTN_Y, BTN_W, BTN_H, 0, white, btn_bg)
    libx.XChangeWindowAttributes(dpy, btn_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, btn_win, (1 << 15) | (1 << 3))
    libx.XStoreName(dpy, btn_win, b'DHIMirrorBtn')
    btn_gc = libx.XCreateGC(dpy, btn_win, 0, None)
    btn_look = set_button_look(dpy, scr, depth, btn_win, 'im', BTN_W, BTN_H)
    def draw_btn():
        if btn_look:
            libx.XClearWindow(dpy, btn_win)
            libx.XFlush(dpy)
            return
        libx.XSetForeground(dpy, btn_gc, btn_bg)
        libx.XFillRectangle(dpy, btn_win, btn_gc, 0, 0, BTN_W, BTN_H)
        libx.XSetForeground(dpy, btn_gc, white)
        libx.XDrawRectangle(dpy, btn_win, btn_gc, 1, 1, BTN_W - 3, BTN_H - 3)
        lbl = b'iPhone Mirror'
        libx.XDrawString(dpy, btn_win, btn_gc, 28, 43, lbl, len(lbl))
        libx.XFlush(dpy)

    # 2. Auto-hiding [ X Exit ] button while mirroring
    exit_bg = pack_rgb(depth, 0xc6, 0x28, 0x28)
    exit_win = libx.XCreateSimpleWindow(dpy, root, EXIT_X, EXIT_Y, EXIT_W, EXIT_H, 2, white, exit_bg)
    libx.XChangeWindowAttributes(dpy, exit_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, exit_win, 1 << 15)
    libx.XStoreName(dpy, exit_win, b'DHIMirrorExit')
    exit_gc = libx.XCreateGC(dpy, exit_win, 0, None)
    def draw_exit():
        libx.XSetForeground(dpy, exit_gc, exit_bg)
        libx.XFillRectangle(dpy, exit_win, exit_gc, 0, 0, EXIT_W, EXIT_H)
        libx.XSetForeground(dpy, exit_gc, white)
        libx.XDrawRectangle(dpy, exit_win, exit_gc, 1, 1, EXIT_W - 3, EXIT_H - 3)
        lbl = b'[ X  EXIT ]'
        libx.XDrawString(dpy, exit_win, exit_gc, 40, 29, lbl, len(lbl))
        libx.XFlush(dpy)

    # 3. Centered Pairing / Status Banner (hidden as soon as video appears or AppCamera opens)
    ban_bg = pack_rgb(depth, 0x16, 0x1e, 0x2b)
    ban_ac = pack_rgb(depth, 0x7e, 0x57, 0xc2)
    ban_win = libx.XCreateSimpleWindow(dpy, root, BAN_X, BAN_Y, BAN_W, BAN_H, 3, ban_ac, ban_bg)
    libx.XChangeWindowAttributes(dpy, ban_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, ban_win, 1 << 15)
    libx.XStoreName(dpy, ban_win, b'DHIMirrorBanner')
    ban_gc = libx.XCreateGC(dpy, ban_win, 0, None)
    ban_lines = ['', '']
    last_ban_drawn = None
    def draw_ban():
        libx.XSetForeground(dpy, ban_gc, ban_bg)
        libx.XFillRectangle(dpy, ban_win, ban_gc, 0, 0, BAN_W, BAN_H)
        libx.XSetForeground(dpy, ban_gc, ban_ac)
        libx.XDrawRectangle(dpy, ban_win, ban_gc, 2, 2, BAN_W - 5, BAN_H - 5)
        libx.XSetForeground(dpy, ban_gc, white)
        l1 = ban_lines[0].encode('ascii', 'ignore')
        l2 = ban_lines[1].encode('ascii', 'ignore')
        libx.XDrawString(dpy, ban_win, ban_gc, 40, 48, l1, len(l1))
        libx.XDrawString(dpy, ban_win, ban_gc, 40, 82, l2, len(l2))
        libx.XFlush(dpy)

    # 4. Proxy host & stack marker
    host_win = libx.XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, host_win, 1 << 9, ctypes.byref(swa))
    ch_h = XClassHintSet(b'DHSwitchHostIM', b'DHSwitchHostIM')
    libx.XSetClassHint(dpy, host_win, ctypes.byref(ch_h))
    libx.XStoreName(dpy, host_win, b'DHSwitchHostIM')

    marker_win = libx.XCreateSimpleWindow(dpy, root, -2, -2, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, marker_win, 1 << 9, ctypes.byref(swa))
    libx.XStoreName(dpy, marker_win, b'DHIMStackMarker')

    our_wins = set([btn_win, exit_win, ban_win, host_win, marker_win])
    win_cls_cache = {}
    KNOWN_STOCK_CLASSES = set([
        'AppHomeMenu', 'AppNavi', 'AppCamera', 'AppMediaPlayer', 'AppRadio', 'AppSettings',
        'AppStandBy', 'AppPhone', 'AppBluetooth', 'AppDmb', 'AppMobileTv', 'UIStateManagerDaemon',
        'StatusBar', 'AppStatusBar', 'AppClimate', 'AppVehicle', 'AppBlueLink', 'AppVoice', 'AppVR', 'AppSXM',
    ])
    last_aahu_chk_ts = 0.0
    aahu_alive_cached = True

    touch_th = threading.Thread(target=touch_loop)
    touch_th.daemon = True
    touch_th.start()

    btn_mapped = False
    exit_mapped = False
    ban_mapped = False
    host_mapped = False
    marker_mapped = False
    bg_stock_wins = set()
    usb_miss_since = 0.0
    last_usb_check = 0.0
    was_connected = False
    last_scan_ts = 0.0
    last_raise_ts = 0.0
    last_vid_resize_ts = 0.0
    pending_start_ts = 0.0
    activate_grace_until = 0.0
    terminal_err_ts = 0.0

    def query_tree():
        r = c_ulong(0); p = c_ulong(0); kids = ctypes.POINTER(c_ulong)(); n = c_uint(0)
        out = []
        if libx.XQueryTree(dpy, root, ctypes.byref(r), ctypes.byref(p), ctypes.byref(kids), ctypes.byref(n)):
            for i in range(n.value): out.append(kids[i])
            if kids: libx.XFree(kids)
        return out

    def hide_overlays():
        state['exit_visible'] = False
        state['exit_until'] = 0.0
        if exit_mapped: libx.XUnmapWindow(dpy, exit_win)
        if ban_mapped: libx.XUnmapWindow(dpy, ban_win)
        return False, False

    # X11 passive grab ONLY for the 6 DIS nav keys (Click 82, Back 36, Tilt 72/80/75/77 -> evdev + 8)
    # while iMirror video is shown so clicking DIS never triggers hidden OEM Radio/MediaPlayer.
    # NEVER touches HOME(37), MAP(33), POWER, CAMERA, or evdev EVIOCGRAB (event1 BACK/HOME still exits).
    DIS_X11_KEYCODES = (90, 44, 80, 88, 83, 85)
    dis_xgrab_on = [False]
    grabbed_dis_kcs = set()
    dis_grab_logged = ['']
    dis_key_seen = [False]
    def set_dis_xgrab(want):
        w = bool(want)
        if w == dis_xgrab_on[0]:
            return
        dis_xgrab_on[0] = w
        try:
            if w:
                failed = []
                libx.XSync(dpy, 0)
                for kc in DIS_X11_KEYCODES:
                    xerr_state['code'] = 0
                    libx.XGrabKey(dpy, kc, 1 << 15, root, 0, 1, 1)  # AnyModifier, GrabModeAsync
                    libx.XSync(dpy, 0)
                    err = xerr_state['code']
                    if err == 0:
                        grabbed_dis_kcs.add(kc)
                    else:
                        failed.append('%d:%s' % (kc, 'BadAccess' if err == 10 else 'error %d' % err))
                res = 'ok=%s failed=%s' % (sorted(grabbed_dis_kcs), failed)
                if res != dis_grab_logged[0]:
                    dis_grab_logged[0] = res
                    log('DIS key grab (X keycode = evdev + 8): %s' % res)
            elif grabbed_dis_kcs:
                for kc in list(grabbed_dis_kcs):
                    libx.XUngrabKey(dpy, kc, 1 << 15, root)
                libx.XUngrabKeyboard(dpy, 0)
                grabbed_dis_kcs.clear()
                libx.XSync(dpy, 0)
        except Exception:
            log('DIS key grab(%d) error: %s' % (1 if w else 0, sys.exc_info()[1]))

    def note_dis_keypress(ev):
        if ev.type == 2 and not dis_key_seen[0]:
            dis_key_seen[0] = True
            kc = int(XKeyEvent.from_address(ctypes.addressof(ev)).keycode)
            log('first grabbed DIS KeyPress on root: keycode=%d (evdev %d)' % (kc, kc - 8))

    def stop_mirror(reason, fast_camera=False):
        with state_lock:
            was_act = state['user_active'] or state['pending_start']
            state['user_active'] = False
            state['pending_start'] = False
        set_ui_shown(False)
        set_dis_xgrab(False)
        if host_mapped: libx.XUnmapWindow(dpy, host_win)
        if marker_mapped: libx.XUnmapWindow(dpy, marker_win)
        em, bm = hide_overlays()
        if fast_camera:
            libx.XSync(dpy, 0)
        if was_act or host_mapped or marker_mapped:
            log('stop mirror: %s' % reason)
        send_fifo('stop\n', retries=(1 if fast_camera else 5))
        set_active_flag(False)
        return False, False, em, bm

    try:
        while state['running'] and parent_alive():
            dt = time.time() - last_scan_ts
            if 0.0 <= dt < 0.04:
                time.sleep(0.04 - dt)
            last_scan_ts = time.time()

            while libx.XPending(dpy) > 0:
                ev = XAnyEvent()
                libx.XNextEvent(dpy, ctypes.byref(ev))
                if ev.window == btn_win:
                    if ev.type == 12: draw_btn()
                    elif ev.type == 5 and state['btn_visible']:
                        with state_lock:
                            state['trigger_start'] = True
                elif ev.window == exit_win and ev.type == 12 and exit_mapped:
                    draw_exit()
                elif ev.window == ban_win and ev.type == 12 and ban_mapped:
                    draw_ban()
                elif ev.window == root and ev.type == 2:
                    note_dis_keypress(ev)

            # 0s IMMEDIATE yield on CarLinkit (1314); 15.0s grace ONLY for 0x52 iPhone re-enumeration
            now = time.time()
            if (now - last_usb_check >= 0.5) or (now < last_usb_check):
                last_usb_check = now
                has_ip, has_cp = usb_state()
                if has_cp:
                    was_connected = False
                    usb_miss_since = 0.0
                elif has_ip:
                    usb_miss_since = 0.0
                    was_connected = True
                elif was_connected:
                    if usb_miss_since <= 0.0:
                        usb_miss_since = now
                    elif now - usb_miss_since >= 15.0:
                        was_connected = False
                        usb_miss_since = 0.0

            if not was_connected:
                set_dis_xgrab(False)
                pending_start_ts = 0.0
                if state['user_active'] or btn_mapped or host_mapped or exit_mapped or ban_mapped:
                    host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror('iPhone disconnected or CarLinkit preempted')
                    if btn_mapped: libx.XUnmapWindow(dpy, btn_win); btn_mapped = False
                    state['btn_visible'] = False
                    libx.XSync(dpy, 0)
                time.sleep(0.5)
                continue

            wins = query_tree()
            win_set = set(wins)
            for old_w in list(win_cls_cache.keys()):
                if old_w not in win_set:
                    del win_cls_cache[old_w]
            camera_up = False
            real_video = 0
            real_video_viewable = False
            cur_stock_full = []
            cur_stock_classes = {}
            seen_marker = False
            stock_above_marker = False
            stock_above_marker_clss = set()
            top_view = 0

            for w in wins:
                if w == marker_win:
                    if marker_mapped: seen_marker = True
                    continue
                if w in our_wins:
                    if (w == btn_win and btn_mapped) or (w == exit_win and exit_mapped) or (w == ban_win and ban_mapped):
                        top_view = w
                    continue
                wa = XWinAttr()
                if not libx.XGetWindowAttributes(dpy, w, ctypes.byref(wa)):
                    continue
                viewable = (wa.map_state == 2)
                if viewable: top_view = w
                # SAFETY-CRITICAL: Never trust cached WM_CLASS on viewable fullscreen windows (a window
                # that mutates its WM_CLASS to AppCamera must be detected immediately!), and never cache empty.
                is_full = (wa.width >= SCR_W - 80 and wa.height >= SCR_H - 40)
                wpair = None if (viewable and is_full) else win_cls_cache.get(w)
                if not wpair:
                    c1, c2 = x_get_classes(dpy, w)
                    if c1 or c2:
                        wpair = (c1, c2)
                        win_cls_cache[w] = wpair
                    else:
                        wpair = ('', '')
                c1, c2 = wpair
                if c1 or c2:
                    if (c1 in KNOWN_STOCK_CLASSES) or (c2 in KNOWN_STOCK_CLASSES):
                        if viewable:
                            if c1 == 'AppCamera' or c2 == 'AppCamera':
                                camera_up = True
                            elif wa.width >= SCR_W and wa.height >= SCR_H:
                                cur_stock_full.append(w)
                                cur_stock_classes[w] = (c1 or c2)
                                if seen_marker:
                                    stock_above_marker = True
                                    stock_above_marker_clss.add(c1 or c2)
                        continue
                wname = x_fetch_name(dpy, w)
                if wname.startswith('gst-launch') and wa.width >= 200 and wa.height >= 200:
                    real_video = w
                    real_video_viewable = viewable
                    if state['user_active'] and viewable and (wa.x != 0 or wa.y != 0 or wa.width != SCR_W or wa.height != SCR_H):
                        if now - last_vid_resize_ts >= 1.0:
                            libx.XMoveResizeWindow(dpy, w, 0, 0, SCR_W, SCR_H)
                            last_vid_resize_ts = now
                elif viewable and (c1 or c2) and wa.width >= SCR_W and wa.height >= SCR_H:
                    # Only OEM windows with non-empty WM_CLASS count as stock fullscreen (never early classless gst-launch!)
                    cur_stock_full.append(w)
                    cur_stock_classes[w] = (c1 or c2)
                    if seen_marker:
                        stock_above_marker = True
                        stock_above_marker_clss.add(c1 or c2)

            # SAFETY-CRITICAL: Immediate AppCamera preemption (XUnmap + XSync FIRST, zero blocking FIFO wait!)
            if camera_up:
                pending_start_ts = 0.0
                set_ui_shown(False)
                if real_video and real_video_viewable:
                    libx.XUnmapWindow(dpy, real_video)
                    libx.XFlush(dpy)
                set_dis_xgrab(False)
                if btn_mapped:
                    libx.XUnmapWindow(dpy, btn_win)
                    btn_mapped = False
                state['btn_visible'] = False
                with state_lock:
                    state['trigger_start'] = False
                    state['trigger_stop'] = False
                if state['user_active'] or state['pending_start'] or host_mapped or exit_mapped or ban_mapped:
                    host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror('AppCamera active', fast_camera=True)
                else:
                    libx.XSync(dpy, 0)
                time.sleep(0.2)
                continue

            with state_lock:
                do_stop = state['trigger_stop']
                stop_rsn = state['stop_reason']
                state['trigger_stop'] = False
                state['stop_reason'] = ''
                if do_stop:
                    state['trigger_start'] = False
            if do_stop:
                pending_start_ts = 0.0
                host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror(stop_rsn or 'user exit')

            # Non-blocking activation state machine (keeps 40ms AppCamera detection alive while aahu yields!)
            with state_lock:
                do_start = state['trigger_start']
                state['trigger_start'] = False
                if do_start and (not state['user_active']) and pending_start_ts <= 0.0:
                    state['pending_start'] = True
                    claimed_start = True
                else:
                    claimed_start = False
            if claimed_start:
                log('user activated iPhone Mirror -> claiming /tmp/im-active (non-blocking aahu yield)')
                set_active_flag(True)
                if btn_mapped: libx.XUnmapWindow(dpy, btn_win); btn_mapped = False
                state['btn_visible'] = False
                pending_start_ts = now
                last_aahu_chk_ts = 0.0
                aahu_alive_cached = True
                ban_lines = ['iPhone Mirror: Preparing display...', 'Waiting for background service to yield (HOME to cancel)']
                libx.XMapRaised(dpy, ban_win); draw_ban(); ban_mapped = True; last_ban_drawn = tuple(ban_lines)

            if pending_start_ts > 0.0:
                if (now - last_aahu_chk_ts >= 0.25) or (now < last_aahu_chk_ts):
                    last_aahu_chk_ts = now
                    aahu_alive_cached = has_proc_named('aahu')
                if not aahu_alive_cached:
                    with state_lock:
                        if state['trigger_stop'] or (not state['pending_start']) or (not state['running']):
                            cancelled = True
                            state['pending_start'] = False
                            state['trigger_stop'] = False
                            cancel_rsn = state['stop_reason'] or 'cancelled during yield'
                            state['stop_reason'] = ''
                        else:
                            cancelled = False
                            state['pending_start'] = False
                            state['user_active'] = True
                    pending_start_ts = 0.0
                    if cancelled:
                        log('mirror start cancelled before FIFO start (%s)' % cancel_rsn)
                        set_active_flag(False)
                        if ban_mapped: libx.XUnmapWindow(dpy, ban_win); ban_mapped = False
                    else:
                        activate_grace_until = time.time() + 0.35
                        bg_stock_wins = set(cur_stock_full)
                        if cur_stock_full:
                            libx.XMapWindow(dpy, marker_win)
                            wc = XWinChanges(); wc.sibling = cur_stock_full[-1]; wc.stack_mode = 0
                            libx.XConfigureWindow(dpy, marker_win, (1 << 5) | (1 << 6), ctypes.byref(wc))
                            marker_mapped = True
                        libx.XMapRaised(dpy, host_win); host_mapped = True
                        libx.XSync(dpy, 0)
                        state['exit_until'] = time.time() + 4.0
                        if not send_fifo('start\n'):
                            log('ERROR: failed to write start to %s -> aborting mirror safely' % FIFO_PATH)
                            host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror('fifo start failed')
                elif now - pending_start_ts >= 20.0:
                    log('timeout waiting for aahu to yield -> aborting mirror start safely')
                    pending_start_ts = 0.0
                    with state_lock:
                        state['pending_start'] = False
                    set_active_flag(False)
                    if ban_mapped: libx.XUnmapWindow(dpy, ban_win); ban_mapped = False

            if state['user_active']:
                cur_s = set(cur_stock_full)
                st_chg = (cur_s != bg_stock_wins) or stock_above_marker
                if st_chg and (time.time() < activate_grace_until):
                    bg_stock_wins = cur_s
                    st_chg = False
                if st_chg and (not real_video_viewable):
                    # Do NOT self-abort if OEM AppMediaPlayer pops up or re-raises during connect/re-enum!
                    new_wins = cur_s - bg_stock_wins
                    new_clss = set(cur_stock_classes.get(xw, '') for xw in new_wins)
                    is_media_new = bool(new_wins and new_clss.issubset(set(['AppMediaPlayer'])))
                    is_media_raise = bool((not new_wins) and stock_above_marker and stock_above_marker_clss == set(['AppMediaPlayer']))
                    if is_media_new or is_media_raise:
                        log('absorbed OEM AppMediaPlayer iPod popup during connect/re-enum')
                        bg_stock_wins = cur_s
                        if cur_stock_full:
                            libx.XMapWindow(dpy, marker_win)
                            wc = XWinChanges(); wc.sibling = cur_stock_full[-1]; wc.stack_mode = 0
                            libx.XConfigureWindow(dpy, marker_win, (1 << 5) | (1 << 6), ctypes.byref(wc))
                            marker_mapped = True
                        libx.XMapRaised(dpy, host_win)
                        if ban_mapped: libx.XMapRaised(dpy, ban_win)
                        st_chg = False
                if st_chg:
                    host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror('stock UI switched')
                elif real_video and real_video_viewable:
                    set_ui_shown(True)
                    set_dis_xgrab(True)
                    if ban_mapped: libx.XUnmapWindow(dpy, ban_win); ban_mapped = False
                    want_exit = (time.time() < state['exit_until'])
                    if want_exit:
                        state['exit_visible'] = True
                        if (not exit_mapped) or (top_view != exit_win and now - last_raise_ts >= 0.5):
                            libx.XMapRaised(dpy, exit_win); draw_exit(); exit_mapped = True; last_raise_ts = now
                    elif exit_mapped:
                        libx.XUnmapWindow(dpy, exit_win); exit_mapped = False; state['exit_visible'] = False
                else:
                    set_ui_shown(False)
                    set_dis_xgrab(False)
                    st = read_status()
                    is_term = (st == 'USER_DENIED' or st.startswith('ERROR'))
                    if is_term:
                        if terminal_err_ts <= 0.0:
                            terminal_err_ts = now
                    else:
                        terminal_err_ts = 0.0
                    if st == 'PAIRING_WAIT':
                        ban_lines = ['iPhone Mirror: Tap [Trust] on your iPhone', 'Enter iPhone passcode to save trust for future drives (HOME to cancel)']
                    elif st == 'UNLOCK_PHONE':
                        ban_lines = ['iPhone Mirror: Please unlock your iPhone', 'Waiting for unlocked screen... (Press HOME to cancel)']
                    elif st == 'USER_DENIED':
                        ban_lines = ['iPhone Mirror: Trust was denied on iPhone', 'Returning to standby shortly (replug or tap button to retry)']
                    elif st.startswith('ERROR'):
                        ban_lines = ['iPhone Mirror error: ' + st, 'Returning to standby shortly (or press HOME now)']
                    else:
                        ban_lines = ['iPhone Mirror: Connecting to iPhone USB...', 'Keep iPhone unlocked (Audio stays on Car Bluetooth)']
                    if is_term and (now - terminal_err_ts >= 4.0):
                        terminal_err_ts = 0.0
                        host_mapped, marker_mapped, exit_mapped, ban_mapped = stop_mirror('terminal: ' + st)
                    elif (not ban_mapped) or (top_view != ban_win and now - last_raise_ts >= 0.5):
                        libx.XMapRaised(dpy, ban_win); draw_ban(); ban_mapped = True; last_raise_ts = now; last_ban_drawn = tuple(ban_lines)
                    elif tuple(ban_lines) != last_ban_drawn:
                        draw_ban(); last_ban_drawn = tuple(ban_lines)
            elif pending_start_ts <= 0.0:
                terminal_err_ts = 0.0
                set_ui_shown(False)
                set_dis_xgrab(False)
                state['btn_visible'] = True
                if (not btn_mapped) or (top_view != btn_win and now - last_raise_ts >= 0.5):
                    libx.XMapRaised(dpy, btn_win); draw_btn(); btn_mapped = True; last_raise_ts = now

            libx.XFlush(dpy)
            if x_fd >= 0:
                end_w = time.time() + 0.15
                while state['running']:
                    if state['trigger_start'] or state['trigger_stop']: break
                    rem = end_w - time.time()
                    if rem <= 0.0: break
                    if libx.XPending(dpy) == 0:
                        try: rw, _, _ = select.select([x_fd], [], [], rem)
                        except Exception: break
                        if not rw: break
                    ext = False
                    while libx.XPending(dpy) > 0:
                        ev = XAnyEvent()
                        libx.XNextEvent(dpy, ctypes.byref(ev))
                        if ev.window == btn_win:
                            if ev.type == 12: draw_btn()
                            elif ev.type == 5 and state['btn_visible']:
                                now_x = time.time()
                                if now_x - state['last_tap_ts'] >= 0.8:
                                    state['last_tap_ts'] = now_x
                                    with state_lock:
                                        state['trigger_start'] = True
                                    ext = True
                        elif ev.window == exit_win and ev.type == 12 and exit_mapped: draw_exit()
                        elif ev.window == ban_win and ev.type == 12 and ban_mapped: draw_ban()
                        elif ev.window == root and ev.type == 2: note_dis_keypress(ev)
                        elif ev.window == root and 16 <= ev.type <= 26:
                            if ctypes.c_ulong(ev.pad[0]).value not in our_wins: ext = True
                    if ext: break
            else:
                time.sleep(0.15)
    finally:
        state['running'] = False
        try:
            touch_th.join(0.7)
        except Exception:
            pass
        set_dis_xgrab(False)
        set_ui_shown(False)
        send_fifo('stop\n', retries=2)
        set_active_flag(False)
        for w in (btn_win, exit_win, ban_win, host_win, marker_win):
            try: libx.XUnmapWindow(dpy, w)
            except Exception: pass
        try: libx.XSync(dpy, 0)
        except Exception: pass
        log('im-ui exited cleanly')

if __name__ == '__main__':
    main()
