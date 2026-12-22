#!/usr/bin/python
# -*- coding: utf-8 -*-
# DH Head Unit X11 Switch Overlay + VideoFocus Deadlock Breaker + Multitouch Bridge + Volume OSD
# (Python 2.6+/3, pure ASCII, MeeGo 1.2 i686 / Linux 2.6.37 / dhavn_wm)
#
# Hardened against Carbon design verification:
# - Uses c_void_p + ctypes.string_at + raw XFree (zero PyMalloc SIGABRT).
# - Uses immutable 24-byte b'\x00'*24 for fcntl.ioctl EVIOCGABS (Python 2.6 compatible).
# - Safety-critical AppCamera (Rearview) & dhavn_wm below-statusbar restack detection via 1x1 marker_win.
# - Floating button placed in top statusbar dead-space (160, 22, 132x48) - never covers [Back].
# - Never acquires EVIOCGRAB mid-touch; ButtonRelease + strict press/release hitbox.
# - Performance optimized for Atom i686: zero /proc scans while video live, cached WM_CLASS, 1Hz USB poll,
#   60Hz touch drag, os.nice(-5) touch priority.
# - Live Volume OSD overlay (440x62 top-center) driven by zero-polling uid=500 D-Bus watcher
#   (--vol-watch child) listening to SetVolumeStatus / audioif.EventMessage / LgeDBus_AudioMuteCtrl.

import os, sys, time, glob, fcntl, select, signal, struct, ctypes, threading, subprocess, re

try:
    os.closerange(3, 64)
except Exception:
    pass

# ---------- Optional zero-polling uid=500 D-Bus Volume Watcher mode ----------
# Invoked as: dh-ui.py --vol-watch <parent_pid> <osd_file> <log_file>
def _vol_watch_main(parent_pid, osd_path, log_path):
    # Break inherited -5 touch priority so background D-Bus watcher never preempts touch or video decode
    try:
        os.nice(10)
    except Exception:
        pass
    running = [True]
    def _stop(s, f):
        running[0] = False
    signal.signal(signal.SIGTERM, _stop)
    signal.signal(signal.SIGINT, _stop)

    def vlog(msg):
        try:
            f = open(log_path, 'a')
            f.write('[dh-vol %.2f] %s\n' % (time.time(), msg))
            f.close()
        except Exception:
            pass

    def p_alive():
        return (parent_pid <= 0) or (os.getppid() == parent_pid)

    # Join UIStateManagerDaemon session bus (uid 500)
    joined = False
    for _ in range(30):
        if not running[0] or not p_alive():
            return
        for p in os.listdir('/proc'):
            if not p.isdigit():
                continue
            try:
                argv0 = open('/proc/%s/cmdline' % p).read().split('\0')[0]
                if not (argv0 == 'UIStateManagerDaemon' or argv0.endswith('/UIStateManagerDaemon')):
                    continue
                env = dict(kv.split('=', 1) for kv in open('/proc/%s/environ' % p).read().split('\0') if '=' in kv)
                st = os.stat('/proc/%s' % p)
            except Exception:
                continue
            if env.get('DBUS_SESSION_BUS_ADDRESS'):
                os.environ['DBUS_SESSION_BUS_ADDRESS'] = env['DBUS_SESSION_BUS_ADDRESS']
            if os.getuid() == 0 and st.st_uid != 0:
                try:
                    os.setgroups([])
                except Exception:
                    pass
                os.setgid(st.st_gid)
                os.setuid(st.st_uid)
            joined = True
            break
        if joined:
            break
        time.sleep(0.5)

    if not joined:
        vlog('UIStateManagerDaemon bus not found; volume OSD disabled')
        return

    vlog('volume watcher started uid=%d' % os.getuid())

    def write_osd(label, cur, mx, mute):
        tmp = osd_path + '.tmp'
        try:
            f = open(tmp, 'w')
            f.write('%.3f %s %d %d %d\n' % (time.time(), label, cur, mx, 1 if mute else 0))
            f.close()
            os.rename(tmp, osd_path)
        except Exception:
            pass

    NIGHT_PATH = '/tmp/dh-night.state'
    def write_night(is_night):
        tmp = NIGHT_PATH + '.tmp'
        try:
            f = open(tmp, 'w')
            f.write('%d\n' % (1 if is_night else 0))
            f.close()
            os.rename(tmp, NIGHT_PATH)
            return True
        except Exception:
            return False

    # Targeted match rules so dbus-monitor wakes up ONLY on volume/mute/mix/day-night events (0% idle CPU)
    matches = [
        "member='SetVolumeStatus'",
        "type='signal',interface='com.lge.car.micom.audioif',member='EventMessage'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_AudioMuteCtrl'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_AudioMixCHCtrl'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_EventDayNightStatus'",
        "type='signal',interface='com.lge.car.micom.lcd',member='LgeDBus_EventLCDSetupInfo'",
    ]
    cmd = ['dbus-monitor', '--session'] + matches
    proc = None
    dn_err = None
    try:
        dn_err = open('/dev/null', 'w')
        proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=dn_err, close_fds=True)
        # If targeted args fail immediately on older dbus-monitor, fallback to unfiltered session monitor
        time.sleep(0.25)
        if proc.poll() is not None:
            vlog('targeted dbus-monitor exited %s; falling back to unfiltered' % str(proc.returncode))
            try:
                proc.stdout.close()
            except Exception:
                pass
            proc = subprocess.Popen(['dbus-monitor', '--session'], stdout=subprocess.PIPE, stderr=dn_err, close_fds=True)

        # Query initial LCD day/night setup + live illumination state once (matches BIN/AppNavi 0x080cdd90/0x080cdf50)
        _nbus = None
        _dbus_ll = None
        def ask_car_info_night():
            if _nbus is None or _dbus_ll is None:
                return
            try:
                _cm = _dbus_ll.MethodCallMessage('com.lge.car.micom', '/System', 'com.lge.car.micom.system', 'LgeDBus_CarInfoInitialRequest')
                _cm.set_no_reply(True)
                _nbus.send_message(_cm)
                _nbus.flush()
            except Exception:
                pass
        try:
            import dbus, dbus.lowlevel
            _nbus = dbus.SessionBus()
            _dbus_ll = dbus.lowlevel
            _nm = _dbus_ll.MethodCallMessage('com.lge.car.micom', '/Lcd', 'com.lge.car.micom.lcd', 'LgeDBus_AskLcdSetInfoValue')
            _nm.set_no_reply(True)
            _nbus.send_message(_nm)
            ask_car_info_night()
        except Exception:
            pass

        fd = proc.stdout.fileno()
        fl = fcntl.fcntl(fd, fcntl.F_GETFL)
        fcntl.fcntl(fd, fcntl.F_SETFL, fl | os.O_NONBLOCK)

        buf = ''
        cur_member = ''
        cur_ints = []
        cur_hex = []
        in_bytes = False
        # lcd_mode: 0=Forced Night, 1=Forced Day, 2=Auto ILL (verified from BIN/APPNAVI 0x080cdd90)
        # ill_night: from LgeDBus_EventDayNightStatus (0=Night, 1=Day; verified from BIN/APPNAVI 0x080cdcd0)
        st = {'mix': False, 'vol': -1, 'max': 45, 'svs_ts': 0.0, 'dbg': 0, 'lcd_mode': 2, 'ill_night': 0, 'last_night': -1}

        def apply_night():
            if st['lcd_mode'] == 0:
                eff = 1
            elif st['lcd_mode'] == 1:
                eff = 0
            else:
                eff = st['ill_night']
            if eff != st['last_night']:
                if write_night(eff):
                    st['last_night'] = eff
                    vlog('auto day/night -> %s (lcd_mode=%d ill_night=%d)' % ('NIGHT' if eff else 'DAY', st['lcd_mode'], st['ill_night']))

        def flush_msg():
            if not cur_member:
                return
            now = time.time()
            if cur_member == 'LgeDBus_EventDayNightStatus':
                # Verified from BIN/APPNAVI 0x080cdcd0: byte 0 == 0 -> NIGHT, != 0 -> DAY
                val = cur_ints[0] if cur_ints else (cur_hex[0] if cur_hex else -1)
                if val >= 0:
                    st['ill_night'] = 1 if (val == 0) else 0
                    apply_night()
            elif cur_member == 'LgeDBus_EventLCDSetupInfo':
                # Verified from BIN/APPNAVI 0x080cdd90: byte 0: 0=Night, 1=Day, 2=Auto ILL
                val = cur_hex[0] if cur_hex else (cur_ints[0] if cur_ints else -1)
                if val in (0, 1, 2):
                    st['lcd_mode'] = val
                    if val == 2:
                        ask_car_info_night()
                    apply_night()
            elif cur_member == 'LgeDBus_AudioMixCHCtrl':
                if len(cur_hex) >= 2 and cur_hex[0] == 0x70:
                    st['mix'] = (cur_hex[1] != 0)
            elif cur_member == 'LgeDBus_AudioMuteCtrl':
                muted = (len(cur_hex) >= 2 and cur_hex[1] != 0) or (len(cur_hex) == 1 and cur_hex[0] != 0)
                if st['dbg'] < 12:
                    vlog('mute event bytes=%s' % str(cur_hex))
                    st['dbg'] += 1
                lbl = 'MUTED' if muted else ('NAVI' if st['mix'] else 'VOL')
                write_osd(lbl, max(0, st['vol']), st['max'], muted)
            elif cur_member == 'SetVolumeStatus':
                # SetVolumeStatus(uint32 sourceType, uint32 defaultVolume, uint32 currentVolume)
                if len(cur_ints) >= 3:
                    src, defv, curv = cur_ints[0], cur_ints[1], cur_ints[2]
                    mx = 45 if curv <= 45 else 100
                    st['vol'] = curv
                    st['max'] = mx
                    st['svs_ts'] = now
                    if st['dbg'] < 12:
                        vlog('SetVolumeStatus src=%d def=%d cur=%d mix=%d' % (src, defv, curv, 1 if st['mix'] else 0))
                        st['dbg'] += 1
                    lbl = 'NAVI' if (st['mix'] or src in (3, 4, 5)) else 'VOL'
                    write_osd(lbl, curv, mx, curv == 0)
            elif cur_member == 'EventMessage':
                # Strictly match Micom Audio Volume Step (0x8310) / Volume Control (0x0113) ONLY
                is_vol = (cur_ints and cur_ints[0] in (0x8310, 0x0113)) or (
                    (not cur_ints) and len(cur_hex) >= 3 and ((cur_hex[0] << 8) | cur_hex[1]) in (0x8310, 0x0113))
                if is_vol:
                    if st['dbg'] < 12:
                        vlog('audioif EventMessage ints=%s hex=%s' % (str(cur_ints[:6]), str(cur_hex[:8])))
                        st['dbg'] += 1
                    if now - st['svs_ts'] > 0.25:
                        v = -1
                        if len(cur_ints) >= 3 and 0 <= cur_ints[2] <= 45:
                            v = cur_ints[2]
                        elif len(cur_ints) >= 2 and 0 <= cur_ints[1] <= 45:
                            v = cur_ints[1]
                        elif len(cur_hex) >= 3 and 0 <= cur_hex[2] <= 45:
                            # Byte 0..1 are opcode (0x83 0x10 or 0x01 0x13); byte 2 is volume payload
                            v = cur_hex[2]
                        if v >= 0:
                            st['vol'] = v
                            lbl = 'NAVI' if st['mix'] else 'VOL'
                            write_osd(lbl, v, st['max'], v == 0)

        re_hdr = re.compile(r'^(method call|signal|method return|error)\b.*member=([^\s;]+)')
        re_int = re.compile(r'\b(?:u?int32|u?int16|byte)\s+(-?\d+)\b')
        re_hex = re.compile(r'^[0-9a-fA-F]{2}(?:\s+[0-9a-fA-F]{2})*$')

        while running[0] and p_alive():
            if proc.poll() is not None:
                break
            # 20ms flush window while assembling a message, 1.0s 0%-CPU idle otherwise
            r, _, _ = select.select([fd], [], [], 0.02 if cur_member else 1.0)
            if not r:
                if cur_member and (not in_bytes):
                    flush_msg()
                    cur_member = ''
                    cur_ints = []
                    cur_hex = []
                continue
            try:
                chunk = os.read(fd, 8192)
            except OSError:
                continue
            if not chunk:
                break
            if not isinstance(chunk, str):
                chunk = chunk.decode('ascii', 'ignore')
            buf += chunk
            while '\n' in buf:
                line, buf = buf.split('\n', 1)
                s = line.strip()
                if not s:
                    continue
                m = re_hdr.match(s)
                if m:
                    flush_msg()
                    mem = m.group(2)
                    if mem in ('SetVolumeStatus', 'EventMessage', 'LgeDBus_AudioMuteCtrl', 'LgeDBus_AudioMixCHCtrl',
                               'LgeDBus_EventDayNightStatus', 'LgeDBus_EventLCDSetupInfo'):
                        cur_member = mem
                    else:
                        cur_member = ''
                    cur_ints = []
                    cur_hex = []
                    in_bytes = False
                    continue
                if not cur_member:
                    continue
                # MeeGo 1.2 D-Bus 1.4 print_ay prints single-line ASCII string when all bytes are 32..126
                if s.startswith('array of bytes "'):
                    q2 = s.rfind('"')
                    if q2 >= 16:
                        for ch in s[16:q2]:
                            cur_hex.append(ord(ch))
                        if '+ \\0' in s[q2 + 1:]:
                            cur_hex.append(0)
                    continue
                if 'array of bytes [' in s:
                    in_bytes = (not s.endswith(']'))
                    continue
                if in_bytes:
                    if s.startswith(']'):
                        in_bytes = False
                    elif re_hex.match(s):
                        for hx in s.split():
                            try:
                                cur_hex.append(int(hx, 16))
                            except Exception:
                                pass
                    continue
                mi = re_int.search(s)
                if mi:
                    try:
                        cur_ints.append(int(mi.group(1)))
                    except Exception:
                        pass
        flush_msg()
    except Exception:
        vlog('volume watcher error: %s' % sys.exc_info()[1])
    finally:
        if proc is not None:
            try:
                proc.terminate()
                proc.wait()
            except Exception:
                try: proc.kill()
                except Exception: pass
            try:
                proc.stdout.close()
            except Exception:
                pass
        if dn_err is not None:
            try:
                dn_err.close()
            except Exception:
                pass

if len(sys.argv) >= 5 and sys.argv[1] == '--vol-watch':
    _vol_watch_main(int(sys.argv[2]), sys.argv[3], sys.argv[4])
    sys.exit(0)

# Raise touch bridge priority so touch events preempt background AppNavi & H.264 decode
try:
    os.nice(-5)
except Exception:
    pass

# Usage: dh-ui.py <aa|cp> <parent_pid> <fifo_path> <touch_dev> <width> <height> <log_path> [daemon_log] [bt_audio]
MODE       = sys.argv[1] if len(sys.argv) > 1 else 'aa'
PARENT_PID = int(sys.argv[2]) if len(sys.argv) > 2 else 0
FIFO_PATH  = sys.argv[3] if len(sys.argv) > 3 else '/tmp/aa.fifo'
TOUCH_DEV  = sys.argv[4] if len(sys.argv) > 4 else '/dev/input/event0'
SCR_W      = int(sys.argv[5]) if len(sys.argv) > 5 else 1280
SCR_H      = int(sys.argv[6]) if len(sys.argv) > 6 else 720
LOG_PATH   = sys.argv[7] if len(sys.argv) > 7 else '/tmp/dh-ui.log'
DAEMON_LOG = sys.argv[8] if len(sys.argv) > 8 else ''
BT_AUDIO   = (sys.argv[9] == '1') if len(sys.argv) > 9 else False

# Empty black dead-space in dhavn_wm status bar between [Home] (8..140) and center clock (555..735)
BTN_X, BTN_Y, BTN_W, BTN_H = 160, 22, 132, 48
# Live Right-Side Vertical Volume OSD (76x420 on right edge: completely clear of AA left dock & top bar!)
VOL_X, VOL_Y, VOL_W, VOL_H = 1192, 150, 76, 420
VOL_OSD_PATH = '/tmp/dh-vol-%s.osd' % MODE

state = {
    'ui_shown': False,
    'btn_visible': False,
    'trigger_activate': False,
    'last_tap_ts': 0.0,
    'running': True,
    'send_bt_audio': False,
}

# Nonblocking self-pipe wakes touch_loop in <1ms on AppCamera/visibility changes (eliminates 100ms grab lag!)
_wake_r, _wake_w = -1, -1
try:
    _wake_r, _wake_w = os.pipe()
    for _wfd in (_wake_r, _wake_w):
        _fl = fcntl.fcntl(_wfd, fcntl.F_GETFL)
        fcntl.fcntl(_wfd, fcntl.F_SETFL, _fl | os.O_NONBLOCK)
except Exception:
    _wake_r, _wake_w = -1, -1

def wake_touch():
    if _wake_w >= 0:
        try:
            os.write(_wake_w, b'w')
        except Exception:
            pass

def set_ui_shown(val):
    val = bool(val)
    if state['ui_shown'] != val:
        state['ui_shown'] = val
        wake_touch()

def _on_sig(signum, frame):
    state['running'] = False
    wake_touch()

signal.signal(signal.SIGTERM, _on_sig)
signal.signal(signal.SIGINT, _on_sig)

def log(msg):
    try:
        if os.path.exists(LOG_PATH) and os.path.getsize(LOG_PATH) > 262144:
            try:
                os.rename(LOG_PATH, LOG_PATH + '.old')
            except Exception:
                pass
        f = open(LOG_PATH, 'a')
        f.write('[dh-ui/%s %.2f] %s\n' % (MODE, time.time(), msg))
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

_usb_tuned = set()
def disable_usb_suspend(dev_dir):
    if dev_dir in _usb_tuned:
        return
    for name, val in (('control', 'on\n'), ('autosuspend', '-1\n')):
        p = os.path.join(dev_dir, 'power', name)
        try:
            f = open(p, 'w')
            f.write(val)
            f.close()
        except Exception:
            pass
    _usb_tuned.add(dev_dir)

_last_dmesg_ts = [0.0]
def dump_dmesg_usb(tag):
    now = time.time()
    if now - _last_dmesg_ts[0] < 30.0:
        return
    _last_dmesg_ts[0] = now
    try:
        p = subprocess.Popen(['dmesg'], stdout=subprocess.PIPE, stderr=subprocess.PIPE, close_fds=True)
        out, _ = p.communicate()
        if not out:
            return
        if not isinstance(out, str):
            out = out.decode('ascii', 'ignore')
        lines = out.splitlines()
        keys = ('usb', 'ehci', 'ohci', 'uhci', 'hub', 'over-current', 'reset', 'disconnect', 'ucs', '18d1', '04e8', '1314')
        hit = [ln for ln in lines if any(k in ln.lower() for k in keys)]
        tail = hit[-12:] if hit else lines[-8:]
        for ln in tail:
            log('dmesg(%s): %s' % (tag, ln))
    except Exception:
        pass

def is_usb_connected():
    for vf in glob.glob('/sys/bus/usb/devices/*/idVendor'):
        try:
            f = open(vf, 'r')
            vid = f.read().strip().lower()
            f.close()
            d = os.path.dirname(vf)
            if MODE == 'cp':
                if vid == '1314':
                    disable_usb_suspend(d)
                    return True
            else:
                if vid == '18d1':
                    pf = os.path.join(d, 'idProduct')
                    f2 = open(pf, 'r')
                    pid = f2.read().strip().lower()
                    f2.close()
                    if pid in ('2d00', '2d01'):
                        disable_usb_suspend(d)
                        return True
        except Exception:
            continue
    return False

def has_gst_process():
    try:
        for p in os.listdir('/proc'):
            if not p.isdigit():
                continue
            try:
                f = open('/proc/%s/cmdline' % p, 'r')
                raw = f.read()
                f.close()
                if 'gst-launch' in raw:
                    return True
            except Exception:
                continue
    except Exception:
        pass
    return False

# ---------- X11 bindings (libX11.so.6 via ctypes; c_void_p for ALL XFree'd pointers!) ----------
try:
    libx = ctypes.CDLL('libX11.so.6')
except Exception:
    log('FATAL: cannot load libX11.so.6')
    sys.exit(0)

c_ulong  = ctypes.c_ulong
c_long   = ctypes.c_long
c_void_p = ctypes.c_void_p
c_int    = ctypes.c_int
c_uint   = ctypes.c_uint
c_char_p = ctypes.c_char_p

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
        ('display', c_void_p), ('window', c_ulong),
        ('pad', c_long * 24),
    ]

ERRCB = ctypes.CFUNCTYPE(c_int, c_void_p, c_void_p)
def _ignore_err(d, e):
    return 0
_err_cb = ERRCB(_ignore_err)

libx.XOpenDisplay.restype = c_void_p
libx.XOpenDisplay.argtypes = [c_char_p]
libx.XDefaultScreen.restype = c_int
libx.XDefaultScreen.argtypes = [c_void_p]
libx.XDefaultDepth.restype = c_int
libx.XDefaultDepth.argtypes = [c_void_p, c_int]
libx.XDefaultRootWindow.restype = c_ulong
libx.XDefaultRootWindow.argtypes = [c_void_p]
libx.XBlackPixel.restype = c_ulong
libx.XBlackPixel.argtypes = [c_void_p, c_int]
libx.XWhitePixel.restype = c_ulong
libx.XWhitePixel.argtypes = [c_void_p, c_int]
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
libx.XCreateGC.restype = c_void_p
libx.XCreateGC.argtypes = [c_void_p, c_ulong, c_ulong, c_void_p]
libx.XSetForeground.argtypes = [c_void_p, c_void_p, c_ulong]
libx.XFillRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_uint, c_uint]
libx.XDrawRectangle.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_uint, c_uint]
libx.XDrawString.argtypes = [c_void_p, c_ulong, c_void_p, c_int, c_int, c_char_p, c_int]
libx.XPending.restype = c_int
libx.XPending.argtypes = [c_void_p]
libx.XNextEvent.argtypes = [c_void_p, ctypes.POINTER(XAnyEvent)]
libx.XFree.argtypes = [c_void_p]
libx.XSync.argtypes = [c_void_p, c_int]
libx.XFlush.argtypes = [c_void_p]
libx.XConnectionNumber.restype = c_int
libx.XConnectionNumber.argtypes = [c_void_p]

def pack_rgb(depth, r, g, b):
    if depth == 16:
        return ((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3)
    return (r << 16) | (g << 8) | b

def x_fetch_name(dpy, w):
    ptr = c_void_p(0)
    ok = libx.XFetchName(dpy, w, ctypes.byref(ptr))
    if not ok or not ptr.value:
        return ''
    try:
        raw = ctypes.string_at(ptr.value)
        try:
            return raw.decode('ascii', 'ignore')
        except Exception:
            return str(raw)
    finally:
        libx.XFree(ptr.value)

def x_get_classes(dpy, w):
    ch = XClassHintGet()
    if not libx.XGetClassHint(dpy, w, ctypes.byref(ch)):
        return ('', '')
    c, n = '', ''
    try:
        if ch.res_class:
            raw = ctypes.string_at(ch.res_class)
            try: c = raw.decode('ascii', 'ignore')
            except Exception: c = str(raw)
        if ch.res_name:
            raw = ctypes.string_at(ch.res_name)
            try: n = raw.decode('ascii', 'ignore')
            except Exception: n = str(raw)
    finally:
        if ch.res_name:
            libx.XFree(ch.res_name)
        if ch.res_class:
            libx.XFree(ch.res_class)
    return (c, n)

# ---------- Multitouch / Evdev bridge (Linux 2.6.37 i386, Python 2.6 compatible) ----------
EVIOCGRAB = 0x40044590
EVIOCGABS_BASE = 0x80184540
EV_SYN, EV_KEY, EV_ABS = 0, 1, 3
SYN_REPORT, SYN_DROPPED = 0, 3
BTN_LEFT, BTN_TOUCH = 0x110, 0x14a
ABS_X, ABS_Y = 0x00, 0x01
ABS_MT_SLOT, ABS_MT_POSITION_X, ABS_MT_POSITION_Y, ABS_MT_TRACKING_ID = 0x2f, 0x35, 0x36, 0x39
EVENT_STRUCT = struct.Struct('IIHHi')  # 16 bytes on i386

def get_abs_info(fd, code, default_max):
    try:
        res = fcntl.ioctl(fd, EVIOCGABS_BASE + code, b'\x00' * 24)
        val, mn, mx, fuzz, flat, resolution = struct.unpack('6i', res)
        if mx > mn:
            return True, val, mn, mx
        return False, val, 0, default_max
    except Exception:
        log('EVIOCGABS(0x%x) failed: %s' % (code, sys.exc_info()[1]))
        return False, 0, 0, default_max

class FifoWriter(object):
    def __init__(self, path):
        self.path = path
        self.fd = -1
    def ensure(self):
        if self.fd >= 0:
            return True
        try:
            self.fd = os.open(self.path, os.O_WRONLY | os.O_NONBLOCK)
            return True
        except Exception:
            return False
    def send(self, line):
        if not self.ensure():
            return False
        try:
            os.write(self.fd, line.encode('ascii'))
            return True
        except Exception:
            try: os.close(self.fd)
            except Exception: pass
            self.fd = -1
            return False
    def close(self):
        if self.fd >= 0:
            try: os.close(self.fd)
            except Exception: pass
            self.fd = -1

def touch_loop():
    writer = FifoWriter(FIFO_PATH)
    NIGHT_PATH = '/tmp/dh-night.state'
    night_sig = (0, 0)
    last_night_sent = -1

    def sync_night(cur_sig, cur_val):
        try:
            stn = os.stat(NIGHT_PATH)
            sig = (stn.st_ino, stn.st_mtime)
            if sig != cur_sig:
                f = open(NIGHT_PATH, 'r')
                val = int(f.read().strip())
                f.close()
                nv = 1 if val else 0
                if writer.send('n %d\n' % nv):
                    return sig, nv
        except Exception:
            pass
        return cur_sig, cur_val

    fd = -1
    if not TOUCH_DEV or not os.path.exists(TOUCH_DEV):
        log('touch device missing: %s (running FIFO night/BT control loop only)' % TOUCH_DEV)
    else:
        try:
            fd = os.open(TOUCH_DEV, os.O_RDONLY | os.O_NONBLOCK)
        except Exception:
            log('cannot open touch %s: %s (running FIFO night/BT control loop only)' % (TOUCH_DEV, sys.exc_info()[1]))
            fd = -1

    if fd < 0:
        try:
            while state['running'] and parent_alive():
                if writer.fd < 0:
                    night_sig = (0, 0)
                if writer.ensure():
                    night_sig, last_night_sent = sync_night(night_sig, last_night_sent)
                if state['send_bt_audio'] and MODE == 'cp':
                    if writer.send('c 22\n'):
                        log('sent c 22 (audioTransferOn -> car Bluetooth)')
                        state['send_bt_audio'] = False
                time.sleep(0.5)
        finally:
            writer.close()
        return

    ok_mx, init_x, min_x, max_x = get_abs_info(fd, ABS_MT_POSITION_X, SCR_W - 1)
    ok_my, init_y, min_y, max_y = get_abs_info(fd, ABS_MT_POSITION_Y, SCR_H - 1)
    is_mt = bool(ok_mx and ok_my)
    if not is_mt:
        _, init_x, min_x, max_x = get_abs_info(fd, ABS_X, SCR_W - 1)
        _, init_y, min_y, max_y = get_abs_info(fd, ABS_Y, SCR_H - 1)
    # Genesis DH Dual Display evdev reports x=0..1280, y=0..1440 (front 0..719 + rear 720..1439);
    # front LCD raw coordinates are already 1:1 pixels (0..1279, 0..719)
    dual_y = False
    if min_x == 0 and min_y == 0 and max_x in (SCR_W, SCR_W - 1) and max_y in (SCR_H * 2, SCR_H * 2 - 1):
        max_x = SCR_W - 1
        max_y = SCR_H - 1
        dual_y = True
    ok_slot, init_slot, _, max_slot = get_abs_info(fd, ABS_MT_SLOT, 0)
    num_slots = min(10, max(1, (max_slot + 1) if (ok_slot and max_slot >= 0) else 2))
    _, init_tid, _, _ = get_abs_info(fd, ABS_MT_TRACKING_ID, -1)
    log('touch %s is_mt=%d dual_y=%d range x=%d..%d y=%d..%d slot=%d/%d' % (
        TOUCH_DEV, 1 if is_mt else 0, 1 if dual_y else 0, min_x, max_x, min_y, max_y, init_slot, num_slots))

    grabbed = False
    slot = init_slot if is_mt else 0
    # True multi-touch slot table (supports 2-finger pinch-to-zoom on AA + locked single-finger on CP!)
    slots = {}
    prev_active = []       # list of (slot_id, px, py) currently pressed & forwarded on front LCD
    cp_primary_slot = None
    drop_until_syn = False
    st_rx, st_ry = init_x, init_y
    st_down = False
    press_in_btn = False
    last_drag_ts = 0.0
    pend_move = None       # list of (slot_id, px, py) waiting for 8ms coalesced deadline
    sample_logs = 0

    # Passive READ-ONLY DIS Jog Dial (event2) & Hard Keys (event1) keycode collector (NO grab, max 40 logs, 0% CPU after)
    obs_fds = {}
    for evn in ('event1', 'event2'):
        p = '/dev/input/' + evn
        if p != TOUCH_DEV and os.path.exists(p):
            try:
                obs_fds[os.open(p, os.O_RDONLY | os.O_NONBLOCK)] = evn
            except Exception:
                pass
    obs_logs = 0

    def set_grab(want):
        if want == grabbed:
            return grabbed
        try:
            fcntl.ioctl(fd, EVIOCGRAB, 1 if want else 0)
            log('touch EVIOCGRAB=%d' % (1 if want else 0))
            return want
        except Exception:
            log('touch EVIOCGRAB(%d) failed: %s' % (1 if want else 0, sys.exc_info()[1]))
            return grabbed

    def scale(raw, mn, mx, span):
        if mx <= mn:
            return 0
        v = int((raw - mn) * span // (mx - mn + 1))
        if v < 0: v = 0
        if v >= span: v = span - 1
        return v

    def in_btn(px, py):
        return (BTN_X <= px < (BTN_X + BTN_W)) and (BTN_Y <= py < (BTN_Y + BTN_H))

    def emit_mt(act, idx, pts):
        if not pts:
            return True
        pts = pts[:5]
        if idx >= len(pts):
            idx = len(pts) - 1
        if MODE == 'cp':
            # CarPlay single-pointer: only emit DOWN/UP/MOVE for the locked primary finger
            if act in (5, 6):
                return True
            _, px, py = pts[0]
            xn = float(px) / float(max(SCR_W - 1, 1))
            yn = float(py) / float(max(SCR_H - 1, 1))
            return writer.send('t %d %.4f %.4f\n' % (act, xn, yn))
        else:
            # Always emit explicit pointer_id via 'm' format so lifting Finger 0 before Finger 1 never corrupts pointer_id!
            parts = ['m', str(act), str(idx), str(len(pts))]
            for sid, px, py in pts:
                parts.append(str(sid))
                parts.append(str(px))
                parts.append(str(py))
            return writer.send(' '.join(parts) + '\n')

    def unwind_active(active_list):
        if not active_list:
            return
        working = list(active_list)
        while len(working) > 1:
            emit_mt(6, len(working) - 1, working)
            working.pop()
        emit_mt(1, 0, working)

    try:
        while state['running'] and parent_alive():
            if writer.fd < 0:
                night_sig = (0, 0)
            if writer.ensure():
                night_sig, last_night_sent = sync_night(night_sig, last_night_sent)
            if state['send_bt_audio'] and MODE == 'cp':
                if writer.send('c 22\n'):
                    log('sent c 22 (audioTransferOn -> car Bluetooth)')
                    state['send_bt_audio'] = False

            want_grab = bool(state['ui_shown'])
            any_raw_down = st_down or any(s.get('tid', -1) >= 0 for s in slots.values())
            if want_grab and not grabbed:
                if (not any_raw_down) and (not prev_active):
                    grabbed = set_grab(True)
            elif (not want_grab) and grabbed:
                pend_move = None
                if prev_active:
                    unwind_active(prev_active)
                    prev_active = []
                cp_primary_slot = None
                grabbed = set_grab(False)

            # Flush coalesced drag move on exact 8ms deadline (backward-clock safe!)
            sel_to = 0.1
            if pend_move is not None:
                dt = time.time() - last_drag_ts
                if not (0.0 <= dt < 0.008):
                    if state['ui_shown'] and grabbed:
                        emit_mt(2, 0, pend_move)
                    last_drag_ts = time.time()
                    pend_move = None
                else:
                    sel_to = max(0.001, 0.008 - dt)

            sel_fds = [fd]
            if _wake_r >= 0:
                sel_fds.append(_wake_r)
            if obs_fds:
                sel_fds.extend(obs_fds.keys())
            r, _, _ = select.select(sel_fds, [], [], sel_to)

            # Passive read-only keycode logging for event1 (hard keys) / event2 (DIS jog dial)
            for ofd in list(obs_fds.keys()):
                if ofd in r:
                    try:
                        odata = os.read(ofd, 16 * 16)
                    except Exception:
                        odata = b''
                    ooff = 0
                    while ooff + 16 <= len(odata):
                        _, _, otype, ocode, oval = EVENT_STRUCT.unpack_from(odata, ooff)
                        ooff += 16
                        if otype != EV_SYN and obs_logs < 40:
                            log('keyobs %s type=%d code=%d val=%d' % (obs_fds[ofd], otype, ocode, oval))
                            obs_logs += 1
                    if obs_logs >= 40:
                        for cfd in list(obs_fds.keys()):
                            try: os.close(cfd)
                            except Exception: pass
                        obs_fds.clear()
                        break

            # CRITICAL (C5): if wake pipe fired (AppCamera/hide), drain & restart loop immediately
            # so grab release + synthetic UP ALWAYS run before processing new evdev records!
            if _wake_r >= 0 and (_wake_r in r):
                try:
                    os.read(_wake_r, 64)
                except Exception:
                    pass
                if bool(state['ui_shown']) != grabbed:
                    continue

            if fd not in r:
                continue
            try:
                data = os.read(fd, 16 * 32)
            except Exception:
                continue
            if not data:
                continue
            off = 0
            nlen = len(data)
            while off + 16 <= nlen:
                _, _, etype, ecode, eval_ = EVENT_STRUCT.unpack_from(data, off)
                off += 16
                if etype == EV_SYN and ecode == SYN_DROPPED:
                    # Per Linux evdev spec: discard events until next SYN_REPORT, then resync safely.
                    # CRITICAL: init tracking-id query buffer with -1 (NEVER 0!) and limit to actual num_slots
                    # so devices with <10 slots never invent phantom fingers at (0,0)!
                    drop_until_syn = True
                    pend_move = None
                    _, slot, _, _ = get_abs_info(fd, ABS_MT_SLOT, 0)
                    resynced = False
                    if is_mt and num_slots >= 1:
                        try:
                            ns = num_slots
                            req = 0x8000450a | ((4 + 4 * ns) << 16)
                            tbuf = fcntl.ioctl(fd, req, struct.pack('i' + 'i' * ns, ABS_MT_TRACKING_ID, *([-1] * ns)))
                            xbuf = fcntl.ioctl(fd, req, struct.pack('i' + 'i' * ns, ABS_MT_POSITION_X, *([0] * ns)))
                            ybuf = fcntl.ioctl(fd, req, struct.pack('i' + 'i' * ns, ABS_MT_POSITION_Y, *([0] * ns)))
                            tids = struct.unpack('i' + 'i' * ns, tbuf)[1:]
                            xs = struct.unpack('i' + 'i' * ns, xbuf)[1:]
                            ys = struct.unpack('i' + 'i' * ns, ybuf)[1:]
                            slots.clear()
                            for i in range(ns):
                                if tids[i] >= 0:
                                    slots[i] = {'tid': tids[i], 'rx': xs[i], 'ry': ys[i]}
                            resynced = True
                        except Exception:
                            resynced = False
                    if not resynced:
                        slots.clear()
                        if state['ui_shown'] and grabbed and prev_active:
                            unwind_active(prev_active)
                        prev_active = []
                        cp_primary_slot = None
                    st_down = False
                    continue
                if drop_until_syn:
                    if etype == EV_SYN and ecode == SYN_REPORT:
                        drop_until_syn = False
                    continue
                if etype == EV_ABS:
                    if ecode == ABS_MT_SLOT:
                        slot = eval_
                    elif ecode == ABS_MT_TRACKING_ID:
                        s = slots.get(slot)
                        if s is None:
                            s = {'tid': -1, 'rx': init_x, 'ry': init_y}
                            slots[slot] = s
                        s['tid'] = eval_
                    elif ecode == ABS_MT_POSITION_X:
                        s = slots.get(slot)
                        if s is None:
                            s = {'tid': -1, 'rx': eval_, 'ry': init_y}
                            slots[slot] = s
                        s['rx'] = eval_
                    elif ecode == ABS_MT_POSITION_Y:
                        s = slots.get(slot)
                        if s is None:
                            s = {'tid': -1, 'rx': init_x, 'ry': eval_}
                            slots[slot] = s
                        s['ry'] = eval_
                    elif (not is_mt) and ecode == ABS_X:
                        st_rx = eval_
                    elif (not is_mt) and ecode == ABS_Y:
                        st_ry = eval_
                elif etype == EV_KEY and ecode in (BTN_TOUCH, BTN_LEFT):
                    st_down = (eval_ != 0)
                elif etype == EV_SYN and ecode == SYN_REPORT:
                    # Build current active front-LCD pointer list (capped to 5, keeping already-active slots first)
                    cur_active = []
                    if is_mt:
                        prev_ids = set(p[0] for p in prev_active)
                        cand = []
                        for sid in sorted(slots.keys()):
                            s = slots[sid]
                            if s['tid'] >= 0 and ((not dual_y) or s['ry'] < SCR_H):
                                cand.append((sid, scale(s['rx'], min_x, max_x, SCR_W), scale(s['ry'], min_y, max_y, SCR_H)))
                        if MODE == 'cp':
                            # Lock onto one primary finger until it lifts so lifting Finger 0 never teleports to Finger 1
                            if cp_primary_slot is not None:
                                prim = [c for c in cand if c[0] == cp_primary_slot]
                                if prim:
                                    cur_active = prim
                                else:
                                    cp_primary_slot = None
                                    cur_active = []
                            elif cand:
                                cp_primary_slot = cand[0][0]
                                cur_active = [cand[0]]
                        elif len(cand) > 5:
                            kept = [c for c in cand if c[0] in prev_ids]
                            extra = [c for c in cand if c[0] not in prev_ids]
                            cur_active = sorted((kept + extra)[:5], key=lambda t: t[0])
                        else:
                            cur_active = cand
                    elif st_down and ((not dual_y) or st_ry < SCR_H):
                        cur_active.append((0, scale(st_rx, min_x, max_x, SCR_W), scale(st_ry, min_y, max_y, SCR_H)))

                    if sample_logs < 6 and cur_active:
                        sid0, px0, py0 = cur_active[0]
                        log('touch sample fingers=%d p0=(%d,%d) shown=%d grab=%d' % (
                            len(cur_active), px0, py0, 1 if state['ui_shown'] else 0, 1 if grabbed else 0))
                        sample_logs += 1

                    if state['ui_shown'] and grabbed:
                        prev_map = dict((p[0], p) for p in prev_active)
                        cur_map = dict((p[0], p) for p in cur_active)
                        added = [p for p in cur_active if p[0] not in prev_map]
                        removed = [p for p in prev_active if p[0] not in cur_map]

                        if added or removed:
                            if pend_move is not None:
                                emit_mt(2, 0, pend_move)
                                pend_move = None
                            # Emit removals first (6=POINTER_UP while others remain, 1=UP for final finger)
                            working = list(prev_active)
                            for rp in removed:
                                ridx = 0
                                for i, wp in enumerate(working):
                                    if wp[0] == rp[0]:
                                        ridx = i
                                        break
                                if len(working) == 1:
                                    emit_mt(1, 0, working)
                                    working = []
                                else:
                                    emit_mt(6, ridx, working)
                                    working.pop(ridx)
                            # Emit additions (0=DOWN for first finger, 5=POINTER_DOWN for 2nd+ finger)
                            for ap in added:
                                working.append(ap)
                                working.sort(key=lambda t: t[0])
                                aidx = 0
                                for i, wp in enumerate(working):
                                    if wp[0] == ap[0]:
                                        aidx = i
                                        break
                                if len(working) == 1:
                                    emit_mt(0, 0, working)
                                else:
                                    emit_mt(5, aidx, working)
                            last_drag_ts = time.time()
                        elif cur_active and cur_active != prev_active:
                            now_t = time.time()
                            dt = now_t - last_drag_ts
                            if not (0.0 <= dt < 0.008):
                                emit_mt(2, 0, cur_active)
                                last_drag_ts = now_t
                                pend_move = None
                            else:
                                pend_move = list(cur_active)
                    else:
                        pend_move = None
                        if cur_active and (not prev_active):
                            _, px0, py0 = cur_active[0]
                            press_in_btn = bool(state['btn_visible'] and in_btn(px0, py0))
                        elif (not cur_active) and prev_active:
                            _, px0, py0 = prev_active[0]
                            if press_in_btn and state['btn_visible'] and in_btn(px0, py0):
                                now_tap = time.time()
                                if now_tap - state['last_tap_ts'] >= 0.8:
                                    state['last_tap_ts'] = now_tap
                                    log('floating button tapped at (%d,%d)' % (px0, py0))
                                    state['trigger_activate'] = True
                            press_in_btn = False
                    prev_active = cur_active
    finally:
        for cfd in list(obs_fds.keys()):
            try: os.close(cfd)
            except Exception: pass
        if grabbed:
            try: fcntl.ioctl(fd, EVIOCGRAB, 0)
            except Exception: pass
        writer.close()
        try: os.close(fd)
        except Exception: pass

class LogTailer(object):
    def __init__(self, path):
        self.path = path
        self.pos = 0
        self.ino = 0
        if path and os.path.exists(path):
            try:
                st = os.stat(path)
                self.pos = st.st_size
                self.ino = st.st_ino
            except Exception:
                pass
    def poll_lines(self):
        if not self.path or not os.path.exists(self.path):
            return []
        try:
            st = os.stat(self.path)
            if st.st_ino != self.ino or st.st_size < self.pos:
                self.pos = 0
                self.ino = st.st_ino
            if st.st_size == self.pos:
                return []
            f = open(self.path, 'r')
            f.seek(self.pos)
            data = f.read(65536)
            self.pos = f.tell()
            f.close()
            return data.splitlines()
        except Exception:
            return []

def main():
    log('starting mode=%s parent=%d fifo=%s touch=%s bt=%d' % (MODE, PARENT_PID, FIFO_PATH, TOUCH_DEV, 1 if BT_AUDIO else 0))

    # Launch clean uid=500 D-Bus volume watcher BEFORE XOpenDisplay / touch_loop (zero inherited FDs!)
    # Ensure LOG_PATH is writable by uid=500 so --vol-watch diagnostics are never lost to EACCES
    try:
        os.chmod(LOG_PATH, 0x1b6)
    except Exception:
        pass
    vol_proc = None
    for _tp in (VOL_OSD_PATH, '/tmp/dh-night.state'):
        try:
            if os.path.exists(_tp):
                os.unlink(_tp)
        except Exception:
            pass
    def start_vol_watcher():
        try:
            dn_r = open('/dev/null', 'r')
            dn_w = open('/dev/null', 'w')
            try:
                return subprocess.Popen(
                    [sys.executable, os.path.abspath(sys.argv[0]), '--vol-watch', str(os.getpid()), VOL_OSD_PATH, LOG_PATH],
                    stdin=dn_r, stdout=dn_w, stderr=dn_w, close_fds=True)
            finally:
                dn_r.close()
                dn_w.close()
        except Exception:
            return None

    vol_proc = start_vol_watcher()
    last_vol_respawn_ts = time.time()

    libx.XSetErrorHandler(_err_cb)
    dpy = None
    for _ in range(40):
        if (not state['running']) or (not parent_alive()):
            return
        dpy = libx.XOpenDisplay(None)
        if dpy:
            break
        time.sleep(0.5)
    if not dpy:
        log('FATAL: XOpenDisplay failed')
        return

    scr = libx.XDefaultScreen(dpy)
    depth = libx.XDefaultDepth(dpy, scr)
    root = libx.XDefaultRootWindow(dpy)
    black = libx.XBlackPixel(dpy, scr)
    white = libx.XWhitePixel(dpy, scr)
    # Subscribe to root SubstructureNotifyMask (1<<19) so AppCamera/app changes wake select(x_fd) in <5ms!
    libx.XSelectInput(dpy, root, 1 << 19)
    x_fd = libx.XConnectionNumber(dpy)

    # 1. Floating toggle button in top status bar dead-space (160, 22, 132x48)
    bg_color = pack_rgb(depth, 0x15, 0x65, 0xc0) if MODE == 'aa' else pack_rgb(depth, 0x00, 0x79, 0x6b)
    btn_win = libx.XCreateSimpleWindow(dpy, root, BTN_X, BTN_Y, BTN_W, BTN_H, 2, white, bg_color)
    swa = XSetWinAttr()
    swa.override_redirect = 1
    libx.XChangeWindowAttributes(dpy, btn_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, btn_win, (1 << 15) | (1 << 3))  # ExposureMask | ButtonReleaseMask
    libx.XStoreName(dpy, btn_win, b'DHSwitchBtn')
    gc = libx.XCreateGC(dpy, btn_win, 0, None)
    label = b'Android Auto' if MODE == 'aa' else b'CarPlay'

    def draw_btn():
        libx.XSetForeground(dpy, gc, bg_color)
        libx.XFillRectangle(dpy, btn_win, gc, 0, 0, BTN_W, BTN_H)
        libx.XSetForeground(dpy, gc, white)
        libx.XDrawRectangle(dpy, btn_win, gc, 1, 1, BTN_W - 3, BTN_H - 3)
        tx = 24 if MODE == 'aa' else 38
        libx.XDrawString(dpy, btn_win, gc, tx, 29, label, len(label))
        libx.XFlush(dpy)

    # 2. Right-Side Vertical Volume OSD window (76x420, override_redirect above xvimagesink)
    #    Draws crisp vector 7-segment digits + thick vertical bar (readable at a glance while driving!)
    vol_bg   = pack_rgb(depth, 0x10, 0x15, 0x1e)
    vol_trk  = pack_rgb(depth, 0x2b, 0x35, 0x45)
    vol_tick = pack_rgb(depth, 0x60, 0x70, 0x85)
    vol_blue = pack_rgb(depth, 0x29, 0x79, 0xff)
    vol_navi = pack_rgb(depth, 0xff, 0x91, 0x00)
    vol_red  = pack_rgb(depth, 0xe5, 0x39, 0x35)
    vol_win = libx.XCreateSimpleWindow(dpy, root, VOL_X, VOL_Y, VOL_W, VOL_H, 2, white, vol_bg)
    libx.XChangeWindowAttributes(dpy, vol_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, vol_win, 1 << 15)  # ExposureMask
    libx.XStoreName(dpy, vol_win, b'DHVolOSD')
    vol_gc = libx.XCreateGC(dpy, vol_win, 0, None)
    vol_state = {'label': 'VOL', 'cur': 0, 'max': 45, 'mute': 0, 'until': 0.0, 'mapped': False, 'sig': (0, 0)}

    # 7-segment bitmasks: a(top)=1, b(tr)=2, c(br)=4, d(bot)=8, e(bl)=16, f(tl)=32, g(mid)=64
    _SEG7 = (0x3F, 0x06, 0x5B, 0x4F, 0x66, 0x6D, 0x7D, 0x07, 0x7F, 0x6F)
    def draw_digit7(x, y, d):
        m = _SEG7[d % 10]
        w, h, t = 18, 30, 4
        hh = h // 2
        if m & 1:  libx.XFillRectangle(dpy, vol_win, vol_gc, x + 2, y, w - 4, t)
        if m & 2:  libx.XFillRectangle(dpy, vol_win, vol_gc, x + w - t, y + 2, t, hh - 3)
        if m & 4:  libx.XFillRectangle(dpy, vol_win, vol_gc, x + w - t, y + hh + 1, t, hh - 3)
        if m & 8:  libx.XFillRectangle(dpy, vol_win, vol_gc, x + 2, y + h - t, w - 4, t)
        if m & 16: libx.XFillRectangle(dpy, vol_win, vol_gc, x, y + hh + 1, t, hh - 3)
        if m & 32: libx.XFillRectangle(dpy, vol_win, vol_gc, x, y + 2, t, hh - 3)
        if m & 64: libx.XFillRectangle(dpy, vol_win, vol_gc, x + 2, y + hh - 2, w - 4, t)

    def draw_vol():
        libx.XSetForeground(dpy, vol_gc, vol_bg)
        libx.XFillRectangle(dpy, vol_win, vol_gc, 0, 0, VOL_W, VOL_H)
        lbl = vol_state['label']
        cur = max(0, min(99, vol_state['cur']))
        mx = max(1, vol_state['max'])
        mute = vol_state['mute']
        accent = vol_red if mute else (vol_navi if lbl == 'NAVI' else vol_blue)
        # Outer border + colored top header band
        libx.XSetForeground(dpy, vol_gc, accent)
        libx.XFillRectangle(dpy, vol_win, vol_gc, 2, 2, VOL_W - 4, 24)
        libx.XSetForeground(dpy, vol_gc, white)
        libx.XDrawRectangle(dpy, vol_win, vol_gc, 1, 1, VOL_W - 3, VOL_H - 3)
        htxt = ('MUTE' if mute else ('NAVI' if lbl == 'NAVI' else 'VOL')).encode('ascii')
        hx = (VOL_W - len(htxt) * 6) // 2
        libx.XDrawString(dpy, vol_win, vol_gc, hx, 19, htxt, len(htxt))

        # Big crisp 7-segment volume value (y=36..66)
        libx.XSetForeground(dpy, vol_gc, vol_red if mute else white)
        if mute:
            draw_digit7(16, 36, 0)
            draw_digit7(42, 36, 0)
        elif cur >= 10:
            draw_digit7(16, 36, cur // 10)
            draw_digit7(42, 36, cur % 10)
        else:
            draw_digit7(29, 36, cur)

        # Tall vertical progress bar (bottom -> top, x=20..56, y=82..382, height=300)
        bx, by, bw, bh = 20, 82, 36, 300
        libx.XSetForeground(dpy, vol_gc, vol_trk)
        libx.XFillRectangle(dpy, vol_win, vol_gc, bx, by, bw, bh)
        if not mute:
            fill_h = int(bh * min(cur, mx) // mx)
            if fill_h > 0:
                libx.XSetForeground(dpy, vol_gc, accent)
                libx.XFillRectangle(dpy, vol_win, vol_gc, bx, by + bh - fill_h, bw, fill_h)
        # Quarter tick marks for instant glance readability
        libx.XSetForeground(dpy, vol_gc, vol_tick)
        for q in (1, 2, 3):
            ty = by + (bh * q) // 4
            libx.XFillRectangle(dpy, vol_win, vol_gc, bx - 6, ty, 5, 2)
            libx.XFillRectangle(dpy, vol_win, vol_gc, bx + bw + 1, ty, 5, 2)
        libx.XSetForeground(dpy, vol_gc, white)
        libx.XDrawRectangle(dpy, vol_win, vol_gc, bx, by, bw, bh)
        mtxt = ('/%d' % mx).encode('ascii')
        libx.XDrawString(dpy, vol_win, vol_gc, (VOL_W - len(mtxt) * 6) // 2, 405, mtxt, len(mtxt))
        libx.XFlush(dpy)

    def hide_vol():
        if vol_state['mapped']:
            libx.XUnmapWindow(dpy, vol_win)
            vol_state['mapped'] = False
        vol_state['until'] = 0.0

    # 3. 1x1 override_redirect proxy host window (unique class per mode so stock AppMediaPlayer never fights AppCamera!)
    host_win = libx.XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, host_win, 1 << 9, ctypes.byref(swa))
    hcls = b'DHSwitchHost' if MODE == 'aa' else b'DHSwitchHostCP'
    ch_host = XClassHintSet(hcls, hcls)
    libx.XSetClassHint(dpy, host_win, ctypes.byref(ch_host))
    libx.XStoreName(dpy, host_win, hcls)

    # 4. 1x1 override_redirect VideoFocus kickstarter ("gst-launch-init" ONLY while waiting for video)
    init_win = libx.XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, init_win, 1 << 9, ctypes.byref(swa))
    libx.XStoreName(dpy, init_win, b'DHInitIdle')

    # 5. 1x1 override_redirect stacking marker placed right above active stock app (below dhavn_wm bar)
    marker_win = libx.XCreateSimpleWindow(dpy, root, -2, -2, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, marker_win, 1 << 9, ctypes.byref(swa))
    libx.XStoreName(dpy, marker_win, b'DHStackMarker')

    our_wins = set([btn_win, vol_win, host_win, init_win, marker_win])

    def query_tree():
        r = c_ulong(0); p = c_ulong(0)
        kids = ctypes.POINTER(c_ulong)(); n = c_uint(0)
        out = []
        if libx.XQueryTree(dpy, root, ctypes.byref(r), ctypes.byref(p), ctypes.byref(kids), ctypes.byref(n)):
            for i in range(n.value):
                out.append(kids[i])
            if kids:
                libx.XFree(kids)
        return out

    initial_wins = set(query_tree())
    tagged_vaapi = set()
    win_cls_cache = {}
    tailer = LogTailer(DAEMON_LOG) if MODE == 'cp' else None

    th = threading.Thread(target=touch_loop)
    th.daemon = True
    th.start()

    btn_mapped = False
    host_mapped = False
    init_mapped = False
    marker_mapped = False
    user_active = False
    bg_stock_wins = set()
    activate_ts = 0.0
    init_start_ts = 0.0
    init_pulsed = False
    init_pulse_resume_at = 0.0
    last_deactivate_ts = 0.0
    video_was_live = False
    stock_dismissed = False
    usb_miss_since = 0.0
    last_usb_check = 0.0
    was_connected = False
    prev_connected = False
    auto_activate_pending = False
    camera_resume_pending = False
    camera_resume_at = 0.0
    camera_exit_cls = ''
    was_camera_up = False
    aa_manual_exit = False
    session_lost = False
    wait_limit = 12.0
    last_stock_switch_ts = 0.0
    last_scan_ts = 0.0
    last_btn_raise_ts = 0.0
    last_vol_raise_ts = 0.0
    last_vid_resize_ts = 0.0
    prev_home_up = False
    prev_real_video = 0
    KNOWN_STOCK_CLASSES = set([
        'AppHomeMenu', 'AppNavi', 'AppCamera', 'AppMediaPlayer', 'AppRadio', 'AppSettings',
        'AppStandBy', 'AppPhone', 'AppBluetooth', 'AppDmb', 'AppMobileTv', 'UIStateManagerDaemon',
        'StatusBar', 'AppStatusBar', 'AppClimate', 'AppVehicle', 'AppBlueLink', 'AppVoice', 'AppSXM',
    ])

    def set_init(on):
        if on:
            libx.XStoreName(dpy, init_win, b'gst-launch-init')
            libx.XMapRaised(dpy, init_win)
            return True
        else:
            if init_mapped:
                libx.XStoreName(dpy, init_win, b'DHInitIdle')
                libx.XUnmapWindow(dpy, init_win)
            return False

    def set_btn(on, top_view_win):
        if on:
            now_b = time.time()
            state['btn_visible'] = True
            if (not btn_mapped) or (top_view_win != btn_win and (now_b - last_btn_raise_ts >= 0.5)):
                libx.XMapRaised(dpy, btn_win)
                draw_btn()
                return True, now_b
            return True, last_btn_raise_ts
        else:
            if btn_mapped:
                libx.XUnmapWindow(dpy, btn_win)
            state['btn_visible'] = False
            return False, last_btn_raise_ts

    def place_marker(top_stock_win):
        if top_stock_win:
            libx.XMapWindow(dpy, marker_win)
            wc = XWinChanges()
            wc.sibling = top_stock_win
            wc.stack_mode = 0  # Above
            libx.XConfigureWindow(dpy, marker_win, (1 << 5) | (1 << 6), ctypes.byref(wc))
            return True
        return False

    def deactivate(reason):
        if user_active or host_mapped or init_mapped or marker_mapped:
            log('deactivate: %s' % reason)
        set_ui_shown(False)
        hide_vol()
        if host_mapped: libx.XUnmapWindow(dpy, host_win)
        if marker_mapped: libx.XUnmapWindow(dpy, marker_win)
        return False, False, set_init(False), False, False, time.time()

    try:
        while state['running'] and parent_alive():
            # 40ms minimum inter-scan floor caps CPU <2% even under X11 event storms while catching AppCamera <=40ms
            dt_scan = time.time() - last_scan_ts
            if 0.0 <= dt_scan < 0.04:
                time.sleep(0.04 - dt_scan)
            last_scan_ts = time.time()

            # Drain X11 events (Expose + ButtonRelease fallback + SubstructureNotify)
            while libx.XPending(dpy) > 0:
                ev = XAnyEvent()
                libx.XNextEvent(dpy, ctypes.byref(ev))
                if ev.window == btn_win:
                    if ev.type == 12:
                        draw_btn()
                    elif ev.type == 5:
                        now_tap = time.time()
                        if state['btn_visible'] and (now_tap - state['last_tap_ts'] >= 0.8):
                            state['last_tap_ts'] = now_tap
                            log('floating button X11 ButtonRelease')
                            state['trigger_activate'] = True
                elif ev.window == vol_win and ev.type == 12 and vol_state['mapped']:
                    draw_vol()

            # Tail dhcp.log for CarPlay native Exit, iPhone disconnect, & BT audio
            cp_exit_requested = False
            if tailer is not None:
                for line in tailer.poll_lines():
                    if re.search(r'\bdongle command 3\b', line) or ('phone unplugged' in line) or ('phone disconnected' in line):
                        cp_exit_requested = True
                    if BT_AUDIO and ('phone plugged' in line or 'session running' in line):
                        state['send_bt_audio'] = True

            # Poll USB at most every 0.5s with exact elapsed-time 11.0s debounce (immune to X11 event storms!)
            now_usb = time.time()
            if (now_usb - last_usb_check >= 0.5) or (now_usb < last_usb_check):
                last_usb_check = now_usb
                if is_usb_connected():
                    usb_miss_since = 0.0
                    was_connected = True
                else:
                    if was_connected:
                        if usb_miss_since <= 0.0 or now_usb < usb_miss_since:
                            usb_miss_since = now_usb
                        elif now_usb - usb_miss_since >= 11.0:
                            was_connected = False
                            usb_miss_since = 0.0
            # Self-heal volume/night D-Bus watcher if it ever exits unexpectedly
            if vol_proc is not None and vol_proc.poll() is not None and (now_usb - last_vol_respawn_ts >= 10.0):
                log('vol-watch exited (%s); restarting' % str(vol_proc.returncode))
                vol_proc = start_vol_watcher()
                last_vol_respawn_ts = now_usb
            connected = was_connected
            if (not prev_connected) and connected and MODE == 'aa':
                auto_activate_pending = True
                aa_manual_exit = False
            if prev_connected and (not connected):
                auto_activate_pending = False
                camera_resume_pending = False
                camera_resume_at = 0.0
                aa_manual_exit = False
                session_lost = False
                dump_dmesg_usb('usb_drop')
            prev_connected = connected

            if not connected:
                _usb_tuned.clear()
                if user_active or state['ui_shown'] or btn_mapped or host_mapped or init_mapped or vol_state['mapped']:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('USB disconnected')
                    btn_mapped, last_btn_raise_ts = set_btn(False, 0)
                    state['trigger_activate'] = False
                    stock_dismissed = False
                    libx.XSync(dpy, 0)
                time.sleep(0.5)
                continue

            wins = query_tree()
            win_set = set(wins)
            tagged_vaapi.intersection_update(win_set)
            # Prune destroyed XIDs from WM_CLASS cache
            for old_w in list(win_cls_cache.keys()):
                if old_w not in win_set:
                    del win_cls_cache[old_w]

            top_view_win = 0
            # Only scan /proc for gst-launch when we are actually waiting to tag a brand-new video window!
            need_gst_scan = (user_active or (not stock_dismissed)) and (prev_real_video == 0)
            gst_running = has_gst_process() if need_gst_scan else False

            real_video = 0
            real_video_viewable = False
            stock_media_up = False
            home_up = False
            top_stock_cls = ''
            camera_up = False
            cur_stock_full = []
            stock_above_marker = False
            seen_marker = False

            for w in wins:
                if w == marker_win:
                    if marker_mapped:
                        seen_marker = True
                    continue
                if w in our_wins:
                    if (w == btn_win and btn_mapped) or (w == vol_win and vol_state['mapped']):
                        top_view_win = w
                    continue
                attr = XWinAttr()
                if not libx.XGetWindowAttributes(dpy, w, ctypes.byref(attr)):
                    continue
                viewable = (attr.map_state == 2)
                if viewable:
                    top_view_win = w

                # SAFETY-CRITICAL: Never trust cached WM_CLASS on viewable fullscreen windows (a window
                # that mutates its WM_CLASS to AppCamera must be detected immediately!), and never cache empty.
                is_full = (attr.width >= SCR_W - 80 and attr.height >= SCR_H - 40)
                wpair = None if (viewable and is_full) else win_cls_cache.get(w)
                if not wpair:
                    c_cls, c_name = x_get_classes(dpy, w)
                    if c_cls or c_name:
                        wpair = (c_cls, c_name)
                        win_cls_cache[w] = wpair
                    else:
                        wpair = ('', '')
                c_cls, c_name = wpair
                wcls = c_cls or c_name

                # Skip XFetchName ONLY for known OEM stock window classes (never blinds gst-launch windows that set WM_CLASS!)
                if wcls and ((c_cls in KNOWN_STOCK_CLASSES) or (c_name in KNOWN_STOCK_CLASSES)):
                    if viewable:
                        if c_cls == 'AppCamera' or c_name == 'AppCamera':
                            camera_up = True
                        elif (c_cls == 'AppMediaPlayer' or c_name == 'AppMediaPlayer') and MODE != 'aa':
                            stock_media_up = True
                        if attr.width >= SCR_W and attr.height >= SCR_H:
                            cur_stock_full.append(w)
                            top_stock_cls = wcls
                            if seen_marker:
                                stock_above_marker = True
                    continue

                # Classless or non-OEM window (could be gst-launch / alternate video sink / unnamed stock surface)
                # SAFETY-CRITICAL: Never rename unnamed ('') windows as gst-launch (prevents mistaking early AppCamera!)
                wname = x_fetch_name(dpy, w)

                if viewable and gst_running and wname and (w not in initial_wins) and (w not in tagged_vaapi):
                    wnl = wname.lower()
                    is_gst_like = ('vaapi' in wnl) or ('gstreamer' in wnl) or (wnl.startswith('gst'))
                    if is_gst_like and (not wname.startswith('gst-launch')) and attr.width >= 320 and attr.height >= 240:
                        libx.XStoreName(dpy, w, b'gst-launch-0.10')
                        libx.XMoveResizeWindow(dpy, w, 0, 0, SCR_W, SCR_H)
                        tagged_vaapi.add(w)
                        wname = 'gst-launch-0.10'
                        log('tagged gstreamer window 0x%x as gst-launch-0.10' % w)

                if wname.startswith('gst-launch') and attr.width >= 320 and attr.height >= 240:
                    real_video = w
                    real_video_viewable = viewable
                    if viewable and (attr.x != 0 or attr.y != 0 or attr.width != SCR_W or attr.height != SCR_H):
                        now_r = time.time()
                        if now_r - last_vid_resize_ts >= 1.0:
                            libx.XMoveResizeWindow(dpy, w, 0, 0, SCR_W, SCR_H)
                            last_vid_resize_ts = now_r
                elif viewable and attr.width >= SCR_W and attr.height >= SCR_H:
                    cur_stock_full.append(w)
                    top_stock_cls = wcls
                    if seen_marker:
                        stock_above_marker = True

            home_up = (top_stock_cls == 'AppHomeMenu')
            prev_real_video = real_video

            # SAFETY-CRITICAL: Always yield immediately to Rearview Backup Camera (AppCamera),
            # and remember to auto-return to Android Auto once reversing finishes!
            if camera_up:
                camera_resume_at = 0.0
                if not was_camera_up:
                    recent_sw = (0.0 <= time.time() - last_stock_switch_ts <= 1.5)
                    if user_active or recent_sw or (MODE == 'aa' and (auto_activate_pending or (home_up and not aa_manual_exit))):
                        camera_resume_pending = True
                        log('AppCamera entered: armed auto-resume to %s after reverse' % MODE)
                    was_camera_up = True
                if real_video and real_video_viewable:
                    libx.XUnmapWindow(dpy, real_video)
                if user_active or state['ui_shown'] or host_mapped or init_mapped or btn_mapped or vol_state['mapped'] or (real_video and real_video_viewable):
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('AppCamera active')
                    btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    state['trigger_activate'] = False
                    libx.XSync(dpy, 0)
                time.sleep(0.25)
                continue

            if was_camera_up:
                was_camera_up = False
                if camera_resume_pending:
                    camera_resume_at = time.time() + 0.6
                    camera_exit_cls = top_stock_cls

            if not stock_media_up:
                stock_dismissed = False

            # Auto-resume AA after Rearview Camera (R -> D/P) once V4L2 overlay settles
            if camera_resume_pending and camera_resume_at > 0.0:
                if camera_exit_cls and top_stock_cls and (top_stock_cls != camera_exit_cls):
                    # User explicitly switched to another stock app during the 0.6s settle delay: respect it
                    camera_resume_pending = False
                    camera_resume_at = 0.0
                    camera_exit_cls = ''
                elif time.time() >= camera_resume_at:
                    camera_resume_pending = False
                    camera_resume_at = 0.0
                    camera_exit_cls = ''
                    aa_manual_exit = False
                    stock_dismissed = False
                    if (not user_active) and (not stock_media_up):
                        log('auto-resuming %s after AppCamera exit' % MODE)
                        state['trigger_activate'] = True

            # Android Auto = default Main screen when USB connected:
            # - On fresh USB plug-in / boot -> immediately enter AA.
            # - Returning to AppHomeMenu (e.g. pressing HOME after visiting Settings/Radio/Navi) ->
            #   automatically return to AA (unless user explicitly tapped AA Exit on this Home visit).
            if MODE == 'aa':
                if not home_up:
                    # User navigated into another stock app (Settings/Radio/Navi); next HOME press returns to AA!
                    if prev_home_up and aa_manual_exit:
                        aa_manual_exit = False
                elif (not prev_home_up) and (not user_active) and (not aa_manual_exit) and (not camera_resume_pending):
                    log('AppHomeMenu entered while AA connected -> auto-activating AA as main screen')
                    state['trigger_activate'] = True
            prev_home_up = home_up

            # Auto-activate AA once on fresh USB plug-in (disarms Samsung Gearhead 40s ProjectionStartupWatchdog)
            if auto_activate_pending and cur_stock_full and (not camera_resume_pending):
                if (not user_active) and (not stock_media_up):
                    log('auto-activating aa on USB plug-in (disarms 40s startup watchdog)')
                    state['trigger_activate'] = True
                auto_activate_pending = False

            # Handle floating button / auto-resume activation (retain trigger across 0.5s cooldown so aahu clears dismissed=0)
            just_activated = False
            if state['trigger_activate']:
                if user_active:
                    state['trigger_activate'] = False
                elif time.time() - last_deactivate_ts >= 0.5:
                    state['trigger_activate'] = False
                    log('activating %s via switch/auto' % MODE)
                    user_active = True
                    just_activated = True
                    aa_manual_exit = False
                    video_was_live = False
                    activate_ts = time.time()
                    wait_limit = 45.0 if session_lost else 12.0
                    session_lost = False
                    init_start_ts = 0.0
                    init_pulsed = False
                    init_pulse_resume_at = 0.0
                    bg_stock_wins = set(cur_stock_full)
                    btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    marker_mapped = place_marker(cur_stock_full[-1] if cur_stock_full else 0)
                    libx.XMapRaised(dpy, host_win)
                    host_mapped = True

            # Detect stock UI switch while user_active
            if user_active and (not just_activated):
                cur_set = set(cur_stock_full)
                stock_changed = (cur_set != bg_stock_wins) or stock_above_marker
                if stock_changed:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('stock UI switched (hard key / app change)')
                    last_stock_switch_ts = last_deactivate_ts
                    if home_up:
                        aa_manual_exit = True
                elif cp_exit_requested:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('CarPlay Exit icon (C_HOSTUI=3)')
                elif video_was_live and (not real_video_viewable):
                    # Real AA Exit unmaps video (real_video != 0); cable drop / session reset destroys gst window (real_video == 0)
                    lost = (MODE == 'aa' and real_video == 0)
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                        'AA session dropped' if lost else 'video unmapped (AA Exit pressed)')
                    if lost:
                        session_lost = True
                        auto_activate_pending = True
                    else:
                        aa_manual_exit = True

            if stock_media_up and (not user_active):
                if cp_exit_requested or (video_was_live and not real_video_viewable):
                    stock_dismissed = True
                    video_was_live = False

            want_video = (not camera_resume_pending) and (user_active or (stock_media_up and not stock_dismissed))

            if want_video:
                # Ensure proxy host_win (DHSwitchHost / DHSwitchHostCP) is mapped whenever want_video is True
                if not host_mapped:
                    libx.XMapRaised(dpy, host_win)
                    host_mapped = True
                now = time.time()
                if real_video:
                    init_mapped = set_init(False)
                    init_start_ts = 0.0
                    init_pulse_resume_at = 0.0
                    if real_video_viewable:
                        video_was_live = True
                        set_ui_shown(True)
                        if btn_mapped: btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    else:
                        set_ui_shown(False)
                        if user_active and (now - activate_ts > wait_limit):
                            user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('timeout waiting for unmapped video')
                else:
                    if init_pulse_resume_at > 0.0:
                        if now >= init_pulse_resume_at:
                            init_mapped = set_init(True)
                            init_pulse_resume_at = 0.0
                            init_pulsed = True
                    elif not init_mapped:
                        log('mapping 1x1 gst-launch-init to trigger VideoFocus')
                        init_mapped = set_init(True)
                        if init_start_ts == 0.0:
                            init_start_ts = now
                    elif (not init_pulsed) and (now - init_start_ts >= 3.5):
                        # Non-blocking 0.5s VideoFocus pulse (never blocks AppCamera detection!)
                        log('pulsing VideoFocus to request fresh H.264 IDR keyframe')
                        init_mapped = set_init(False)
                        init_pulse_resume_at = now + 0.5
                        libx.XSync(dpy, 0)

                    if user_active and (now - activate_ts > wait_limit):
                        init_pulse_resume_at = 0.0
                        user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('timeout waiting for video')
            else:
                set_ui_shown(False)
                video_was_live = False
                hide_vol()
                if host_mapped: libx.XUnmapWindow(dpy, host_win); host_mapped = False
                if marker_mapped: libx.XUnmapWindow(dpy, marker_win); marker_mapped = False
                init_mapped = set_init(False)
                init_pulse_resume_at = 0.0
                btn_mapped, last_btn_raise_ts = set_btn(True, top_view_win)

            # Live Volume OSD polling (1 fast stat() in tmpfs; st_ino catches sub-second knob clicks!)
            if state['ui_shown']:
                now_v = time.time()
                try:
                    st_osd = os.stat(VOL_OSD_PATH)
                    osd_sig = (st_osd.st_ino, st_osd.st_mtime)
                    if osd_sig != vol_state['sig']:
                        vol_state['sig'] = osd_sig
                        f = open(VOL_OSD_PATH, 'r')
                        parts = f.read().strip().split()
                        f.close()
                        if len(parts) >= 5:
                            ev_ts = float(parts[0])
                            if now_v - ev_ts < 3.0:
                                vol_state['label'] = parts[1][:10]
                                vol_state['cur'] = int(parts[2])
                                vol_state['max'] = int(parts[3])
                                vol_state['mute'] = int(parts[4])
                                vol_state['until'] = now_v + 2.5
                                libx.XMapRaised(dpy, vol_win)
                                vol_state['mapped'] = True
                                draw_vol()
                except Exception:
                    pass
                if vol_state['mapped'] and now_v >= vol_state['until']:
                    hide_vol()
                elif vol_state['mapped'] and top_view_win != vol_win and (now_v - last_vol_raise_ts >= 0.5):
                    libx.XMapRaised(dpy, vol_win)
                    draw_vol()
                    last_vol_raise_ts = now_v
            elif vol_state['mapped']:
                hide_vol()

            # Event-driven wait on X11 fd (SubstructureNotifyMask wakes in <=40ms on AppCamera / app switches;
            # ignores self-generated SubstructureNotify events so our own XMapRaised never causes a CPU spin!)
            libx.XFlush(dpy)
            wait_s = 0.10 if (vol_state['mapped'] or init_pulse_resume_at > 0.0) else 0.25
            if x_fd >= 0:
                end_w = time.time() + wait_s
                while state['running']:
                    rem = end_w - time.time()
                    if rem <= 0.0:
                        break
                    if libx.XPending(dpy) == 0:
                        try:
                            rw, _, _ = select.select([x_fd], [], [], rem)
                        except Exception:
                            time.sleep(min(rem, 0.05))
                            break
                        if not rw:
                            break
                    # Check if pending X11 events include any external window or Expose/ButtonRelease
                    ext_ev = False
                    while libx.XPending(dpy) > 0:
                        ev = XAnyEvent()
                        libx.XNextEvent(dpy, ctypes.byref(ev))
                        if ev.window == btn_win:
                            if ev.type == 12:
                                draw_btn()
                            elif ev.type == 5:
                                now_tap = time.time()
                                if state['btn_visible'] and (now_tap - state['last_tap_ts'] >= 0.8):
                                    state['last_tap_ts'] = now_tap
                                    log('floating button X11 ButtonRelease')
                                    state['trigger_activate'] = True
                                    ext_ev = True
                        elif ev.window == vol_win and ev.type == 12 and vol_state['mapped']:
                            draw_vol()
                        elif ev.window == root and 16 <= ev.type <= 26:
                            child_xid = ctypes.c_ulong(ev.pad[0]).value
                            if child_xid not in our_wins:
                                ext_ev = True
                    if ext_ev:
                        break
            else:
                time.sleep(wait_s)
    finally:
        state['running'] = False
        set_ui_shown(False)
        if vol_proc is not None:
            try:
                vol_proc.terminate()
                for _ in range(10):
                    if vol_proc.poll() is not None:
                        break
                    time.sleep(0.05)
                if vol_proc.poll() is None:
                    vol_proc.kill()
                vol_proc.wait()
            except Exception:
                pass
        try:
            libx.XStoreName(dpy, init_win, b'DHInitIdle')
            libx.XUnmapWindow(dpy, btn_win)
            libx.XUnmapWindow(dpy, vol_win)
            libx.XUnmapWindow(dpy, host_win)
            libx.XUnmapWindow(dpy, init_win)
            libx.XUnmapWindow(dpy, marker_win)
            libx.XSync(dpy, 0)
        except Exception:
            pass
        log('exited cleanly')

if __name__ == '__main__':
    main()
