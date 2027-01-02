#!/usr/bin/python
# -*- coding: utf-8 -*-
# DH Head Unit X11 Switch Overlay + VideoFocus Deadlock Breaker + Multitouch Bridge + Volume OSD
# (Python 2.6+/3, pure ASCII, MeeGo 1.2 i686 / Linux 2.6.37 / dhavn_wm)
#
# Hardened against Carbon design verification:
# - Uses c_void_p + ctypes.string_at + raw XFree (zero PyMalloc SIGABRT).
# - Uses immutable 24-byte b'\x00'*24 for fcntl.ioctl EVIOCGABS (Python 2.6 compatible).
# - Safety-critical AppCamera (Rearview) & dhavn_wm below-statusbar restack detection via 1x1 marker_win.
# - Floating button placed in top statusbar dead-space (152, 8, 135x76, stock Home button look) - never covers [Back].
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

def _mono_time():
    """Monotonic seconds from /proc/uptime (Python 2.6 safe, immune to RTC SetHwRTCSet jumps)."""
    try:
        f = open('/proc/uptime', 'r')
        try:
            return float(f.read().split()[0])
        finally:
            f.close()
    except Exception:
        return time.time()

# ---------- Optional zero-polling uid=500 D-Bus Volume Watcher mode ----------
# Invoked as: dh-ui.py --vol-watch <parent_pid> <osd_file> <log_file> [bus_diag_file]
# dh-arbiter.py runs it with /tmp/dh-vol-idle.osd for the whole boot (voice guard, no volume or day/night work)
VOICE_LOCK_PATH = '/tmp/dh-voice.lock'           # shared by the watcher of a running phone mode; the guard stays out then
BT_CONN_PATH = '/tmp/dh-bt-conn'                 # '<boot id> <0|1>': last Bluetooth status, kept between phone modes

def _boot_id():
    try:
        f = open('/proc/sys/kernel/random/boot_id', 'r')
        b = f.read().strip()
        f.close()
        return b or '-'
    except Exception:
        return '-'

def _open_shared(path):
    fd = os.open(path, os.O_RDWR | os.O_CREAT, 0x1b6)
    try:
        os.chmod(path, 0x1b6)
    except Exception:
        pass
    return fd

def _write_small(path, text):
    try:
        tmp = '%s.%d.tmp' % (path, os.getpid())     # several processes write some of these files
        f = open(tmp, 'w')
        f.write(text)
        f.close()
        os.chmod(tmp, 0x1b6)
        os.rename(tmp, path)
        return True
    except Exception:
        return False

# While the voice key is handled the stock UI opens and closes its own screens (AppVR, map, home, phone) on top of our
# picture. dh-ui.py gives them an empty shape for that time (the "veil"), so nothing of it is drawn and nothing flickers.
# The list of these windows is kept in a file: if dh-ui.py dies meanwhile, every other helper puts the screens back.
VEIL_PATHS = ('/tmp/dh-veil-aa', '/tmp/dh-veil-cp', '/tmp/dh-veil-wc')
VEIL_VALID_S = 6.0

def _veil_shape(x, xe, dpy, w, hide):
    for kind in (0, 2):                                 # ShapeBounding, ShapeInput
        if hide:
            xe.XShapeCombineRectangles(dpy, w, kind, 0, 0, None, 0, 0, 0)
        else:
            xe.XShapeCombineMask(dpy, w, kind, 0, 0, 0, 0)

def _veil_rescue(x, xe, dpy, vlog):
    for path in VEIL_PATHS:
        if not os.path.exists(path):
            continue
        try:
            parts = open(path).read().split()
            pid, until, wins = int(parts[0]), float(parts[1]), [int(v) for v in parts[2:]]
        except Exception:
            continue                                    # being written right now
        alive = False
        try:
            alive = 'dh-ui' in open('/proc/%d/cmdline' % pid).read()
        except Exception:
            pass
        try:
            up_s = float(open('/proc/uptime').read().split()[0])
        except Exception:
            continue
        if alive and up_s < until:
            continue
        for w in wins:
            _veil_shape(x, xe, dpy, w, False)
        x.XSync(dpy, 0)
        try:
            os.unlink(path)
        except Exception:
            pass
        vlog('%d stock windows made visible again (dh-ui pid %d %s)' % (len(wins), pid, alive and 'stuck' or 'gone'))

def _hide_appvr_main(running, vlog):
    # The stock voice recognition screen must never be seen. Its window gets an empty shape: AppVR and the stock UI keep
    # working exactly as before (nothing is unmapped, moved or killed), only no pixel of it is drawn and touches pass
    # through. It lasts as long as the window; a reboot brings the stock screen back.
    class ClassHint(ctypes.Structure):
        _fields_ = [('res_name', ctypes.c_void_p), ('res_class', ctypes.c_void_p)]
    vp, ul, ci, cu = ctypes.c_void_p, ctypes.c_ulong, ctypes.c_int, ctypes.c_uint
    x = ctypes.CDLL('libX11.so.6')
    xe = ctypes.CDLL('libXext.so.6')
    x.XOpenDisplay.restype = vp
    x.XOpenDisplay.argtypes = [ctypes.c_char_p]
    x.XDefaultRootWindow.restype = ul
    x.XDefaultRootWindow.argtypes = [vp]
    x.XConnectionNumber.argtypes = [vp]
    x.XSelectInput.argtypes = [vp, ul, ctypes.c_long]
    x.XQueryTree.argtypes = [vp, ul, vp, vp, vp, vp]
    x.XGetClassHint.argtypes = [vp, ul, vp]
    x.XFree.argtypes = [vp]
    x.XPending.argtypes = [vp]
    x.XNextEvent.argtypes = [vp, vp]
    x.XSync.argtypes = [vp, ci]
    xe.XShapeQueryExtension.argtypes = [vp, vp, vp]
    xe.XShapeCombineMask.argtypes = [vp, ul, ci, ci, ci, ul, ci]
    xe.XShapeCombineRectangles.argtypes = [vp, ul, ci, ci, ci, vp, ci, ci, ci]
    err_t = ctypes.CFUNCTYPE(ci, vp, vp)
    _hide_appvr_main.err = err_t(lambda d, e: 0)        # windows may vanish at any time
    x.XSetErrorHandler.argtypes = [err_t]
    x.XSetErrorHandler(_hide_appvr_main.err)
    dpy = None
    tries = 0
    while running[0] and not dpy:
        dpy = x.XOpenDisplay(None)
        if not dpy:
            tries += 1
            if tries == 5:
                vlog('AppVR screen cannot be hidden yet: no access to display %s' % os.environ.get('DISPLAY', ''))
            time.sleep(1.0)
    if not dpy:
        return
    a, b = ci(0), ci(0)
    if not xe.XShapeQueryExtension(dpy, ctypes.byref(a), ctypes.byref(b)):
        vlog('AppVR screen cannot be hidden: no SHAPE extension')
        return
    root = x.XDefaultRootWindow(dpy)
    x.XSelectInput(dpy, root, 1 << 19)                  # SubstructureNotify: a new or shown window wakes this thread
    done = set()
    waiting = set()                                     # windows without a class yet: hide AppVR before it is shown
    hidden = set()
    ev = (ctypes.c_long * 24)()
    while running[0]:
        r, p, n = ul(0), ul(0), cu(0)
        kids = ctypes.POINTER(ul)()
        now_wins = set()
        fresh = False
        if x.XQueryTree(dpy, root, ctypes.byref(r), ctypes.byref(p), ctypes.byref(kids), ctypes.byref(n)):
            for i in range(n.value):
                w = int(kids[i])
                now_wins.add(w)
                if w in done:
                    continue
                h = ClassHint()
                if not x.XGetClassHint(dpy, w, ctypes.byref(h)):
                    if w not in waiting:
                        waiting.add(w)
                        x.XSelectInput(dpy, w, 1 << 22)     # PropertyChange
                        fresh = True                        # the class may have been set just before this
                    continue
                if w in waiting:
                    waiting.discard(w)
                    x.XSelectInput(dpy, w, 0)
                cls = h.res_class and ctypes.string_at(h.res_class) or ''
                for q in (h.res_name, h.res_class):
                    if q:
                        x.XFree(q)
                if cls == 'AppVR':
                    for kind in (0, 2):                 # ShapeBounding, ShapeInput
                        xe.XShapeCombineRectangles(dpy, w, kind, 0, 0, None, 0, 0, 0)
                    hidden.add(w)
                    vlog('stock voice recognition window 0x%x made invisible' % w)
                done.add(w)
            if kids:
                x.XFree(kids)
        done &= now_wins
        waiting &= now_wins
        hidden &= now_wins
        x.XSync(dpy, 0)
        end_w = time.time() + 10.0
        while running[0] and not fresh:
            while x.XPending(dpy) > 0:
                x.XNextEvent(dpy, ev)
                if (ev[0] & 0x7f) in (16, 19, 28):      # CreateNotify, MapNotify, PropertyNotify
                    fresh = True
            _veil_rescue(x, xe, dpy, vlog)
            left = end_w - time.time()
            if fresh or left <= 0.0 or left > 60.0:
                break
            try:
                select.select([x.XConnectionNumber(dpy)], [], [], min(left, 1.0))
            except Exception:
                time.sleep(0.5)
    for w in hidden:                                    # switched off: the stock screen works again without a reboot
        for kind in (0, 2):
            xe.XShapeCombineMask(dpy, w, kind, 0, 0, 0, 0)
    x.XSync(dpy, 0)

def _vol_watch_main(parent_pid, osd_path, log_path, diag_path=''):
    # guard = started by dh-arbiter.py for the whole boot: no stock voice recognition, even with no phone plugged in
    guard = osd_path.endswith('dh-vol-idle.osd')
    # Break inherited -5 touch priority so background D-Bus watcher never preempts touch or video decode
    try:
        os.nice(0 if guard else 10)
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

    def dlog(msg):
        # Key/VR/volume findings go to their own file: only the last 150 lines of dh-ui.log reach the SD card
        try:
            f = open(diag_path or log_path, 'a')
            f.write('[bus %.2f] %s\n' % (time.time(), msg))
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
            if guard:
                os.environ['DISPLAY'] = env.get('DISPLAY') or ':0'
                for ek in ('XAUTHORITY', 'HOME'):
                    if env.get(ek):
                        os.environ[ek] = env[ek]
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

    vlog('%s started uid=%d' % (guard and 'voice guard' or 'volume watcher', os.getuid()))
    if guard:
        def _hide():
            try:
                _hide_appvr_main(running, vlog)
            except Exception:
                vlog('hiding the AppVR screen failed: %s' % str(sys.exc_info()[1]))
        th = threading.Thread(target=_hide)
        th.setDaemon(True)
        th.start()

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

    # Targeted match rules so dbus-monitor wakes up ONLY on volume/mute/mix/day-night/key/VR events (0% idle CPU)
    matches = [
        "member='SetVolumeStatus'",
        "type='signal',interface='com.lge.car.micom.audioif',member='EventMessage'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_AudioMuteCtrl'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_AudioMixCHCtrl'",
        "type='signal',interface='com.lge.car.micom.sysinfo',member='LgeDBus_EventDayNightStatus'",
        # v7.9: FrontSpecialKey belongs to micom.system (micommanager_userspace introspection XML), not sysinfo
        "type='signal',interface='com.lge.car.micom.system'",
        # v7.10d: capture LgeDBus_SetPhoneMicControl (0x0165) & /System micom method calls (roof mic switch!)
        "type='method_call',interface='com.lge.car.micom.system'",
        # R1.0.0+: capture LgeDBus_AuxMicCompleteMsg (0x018B) & LgeDBus_AuxMicStatusEvent (0x8377) on micom.dtc
        "type='method_call',interface='com.lge.car.micom.dtc',member='LgeDBus_AuxMicCompleteMsg'",
        "type='signal',interface='com.lge.car.micom.dtc',member='LgeDBus_AuxMicStatusEvent'",
        # Every key/VR event that UISM hands to a stock app travels as afw ReceiveEvent(id, src, dst, ...)
        "interface='com.lge.car.afw.iface',member='ReceiveEvent'",
        "type='method_call',interface='com.lge.car.micom.audioif',member='ProcessAudioControlMessage'",
        "type='signal',interface='com.lge.car.micom.lcd',member='LgeDBus_EventLCDSetupInfo'",
        "member='LgeDBus_EventSWRCKey'",
        "member='LgeDBus_EventSteeringKey'",
        "member='EVT_NOTIFY_VR_STATUS'",
        "path='/AppVR'",
    ]
    if guard:
        matches = ["interface='com.lge.car.afw.iface',member='ReceiveEvent'"]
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

        # lcd_mode: 0=Forced Night, 1=Forced Day, 2=Auto ILL (verified from BIN/APPNAVI 0x080cdd90)
        # ill_night: from AskLcdSetInfoValue reply[1] / LgeDBus_EventDayNightStatus (0=Night, !=0=Day)
        st = {'mix': False, 'vol': -1, 'max': 45, 'main_vol': -1, 'main_max': 45, 'svs_ts': 0.0, 'dbg': 0, 'kdbg': 0, 'lcd_mode': 2, 'ill_night': 0, 'last_night': -1,
              'afw_n': 0, 'vcmd': 0, 'q_n': 0, 'q_due': 0.0, 'q_why': '', 'q_last': 0.0, 'q_raw': None, 'q_force': False,
              'v02': -1, 'v70': -1, 'main01': -1, 'nv_synced': 0, 'cmd_sig': None, 'cmd_s02': 0, 'cmd_s70': 0, 'ack_s02': 0, 'ack_s70': 0, 'cmd_sq': 0, 'fast_until': 0.0,
              'bt_vr': 0, 'bt_vr_conf': 0, 'bt_call': 0, 'bt_call_conf': 0, 'bt_vr_ts': 0.0, 'bt_vr_end': 0.0,
              'bt_conn': -1, 'bt_conn8': -9.0, 'vq_hit': -9.0, 'vq_conf': -9.0, 'vq_sig': None, 'vq_due': 0.0, 'vq_why': '', 'vq_wait': 0.0, 'vq_cancel': 0.0}
        voice_bt = os.environ.get('DH_VOICE_BT', '1') != '0'
        voice_req_path = osd_path.replace('dh-vol-', 'dh-voice-req-').replace('.osd', '')
        # The CarPlay dongle starts Siri itself ('c 5') and the iPhone then opens the Bluetooth voice channel (car log:
        # within 0.4 s). Wired CarPlay and Android Auto never do that: there the stock UI is asked right away.
        voice_delay = 1.5 if osd_path.endswith('dh-vol-cp.osd') else 0.05
        try:
            f = open(BT_CONN_PATH, 'r')
            cp_ = f.read().split()
            f.close()
            if len(cp_) == 3 and cp_[0] == _boot_id():
                if cp_[1] in ('0', '1'):
                    st['bt_conn'] = int(cp_[1])
                if cp_[2] == '1':
                    st['bt_call'] = st['bt_call_conf'] = 1      # the phone was plugged in during a call
        except Exception:
            pass
        bt_saved = [(st['bt_conn'], st['bt_call_conf'])]
        voice_lock = None
        try:
            voice_lock = _open_shared(VOICE_LOCK_PATH)
        except Exception:
            vlog('voice lock: %s' % str(sys.exc_info()[1]))

        def ui_visible():
            try:
                f = open(osd_path.replace('dh-vol-', 'dh-ui-shown-').replace('.osd', ''), 'r')
                v = f.read().strip()
                f.close()
                return v == '1'
            except Exception:
                return False

        def own_notice():
            # no phone by Bluetooth: our notice on CarPlay / Android Auto, otherwise the stock UI's own message
            return st['bt_conn'] == 0 and (not guard) and ui_visible()

        def voice_mine():
            # the guard acts only while no phone mode has its own watcher
            if not guard:
                return True
            try:
                fcntl.flock(voice_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                fcntl.flock(voice_lock, fcntl.LOCK_UN)
                return True
            except Exception:
                return False

        afw_seen = {}       # (event id, dst) -> times logged
        trc = {'n': 0, 'pre': []}

        def trace_audio(line):
            # Repeated audio commands are left out of the log, except around voice recognition or a phone mic request
            now = time.time()
            try:
                near = abs(now - os.stat('/tmp/dh-mic-open').st_mtime) < 20.0
            except Exception:
                near = False
            trc['pre'] = [x for x in trc['pre'] if 0.0 <= now - x[0] < 3.0][-11:] + [(now, line)]
            if (near or st['bt_vr'] == 1 or st['vq_wait'] > 0.0) and trc['n'] < 200:
                for ts, ln in trc['pre']:
                    trc['n'] += 1
                    dlog('trace at %.2f: %s' % (ts, ln))
                trc['pre'] = []
        navivol_cmd = osd_path.replace('dh-vol-', 'dh-navivol-cmd-').replace('.osd', '')
        navivol_state = osd_path.replace('dh-vol-', 'dh-navivol-state-').replace('.osd', '')
        bt_state_path = osd_path.replace('dh-vol-', 'dh-bt-state-').replace('.osd', '')

        def write_bt_state():
            now_bt = (st['bt_conn'], st['bt_call_conf'])
            if now_bt != bt_saved[0]:
                bt_saved[0] = now_bt
                _write_small(BT_CONN_PATH, '%s %d %d\n' % (_boot_id(), now_bt[0], now_bt[1]))
            tmp = bt_state_path + '.tmp'
            try:
                f = open(tmp, 'w')
                f.write('%.3f %d %d %.3f %.3f %d %d\n' % (
                    _mono_time(), st['bt_vr'], st['bt_call'], st['bt_vr_ts'], st['bt_vr_end'], st['bt_vr_conf'], st['bt_conn']))
                f.close()
                os.chmod(tmp, 0x1a4)
                os.rename(tmp, bt_state_path)
            except Exception:
                pass
        write_bt_state()

        def write_navivol_state():
            tmp = navivol_state + '.tmp'
            try:
                f = open(tmp, 'w')
                f.write('%.3f %d %d %d %d %d %d\n' % (
                    time.time(), st['v02'], st['v70'], st['main01'], st['nv_synced'],
                    st['ack_s02'], st['ack_s70']))
                f.close()
                os.chmod(tmp, 0x1a4)
                os.rename(tmp, navivol_state)
            except Exception:
                pass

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

        # Query initial LCD day/night setup + live illumination synchronously (matches BIN/AppNavi 0x080cf550)
        _nbus = None
        _dbus_ll = None
        _my_bus_name = ''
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
            try:
                _my_bus_name = str(_nbus.get_unique_name() or '')
            except Exception:
                _my_bus_name = ''
            for _attempt in range(0 if guard else 3):
                try:
                    rep = _nbus.call_blocking('com.lge.car.micom', '/Lcd', 'com.lge.car.micom.lcd',
                                              'LgeDBus_AskLcdSetInfoValue', '', (), timeout=2.0)
                    raw = [ord(b) if isinstance(b, str) else int(b) for b in rep] if rep is not None else []
                    vlog('AskLcdSetInfoValue reply=%s' % str(raw))
                    if len(raw) >= 1 and raw[0] in (0, 1, 2):
                        st['lcd_mode'] = raw[0]
                    if len(raw) >= 2:
                        st['ill_night'] = 1 if (raw[1] == 0) else 0
                    apply_night()
                    break
                except Exception:
                    vlog('AskLcdSetInfoValue try %d err=%s' % (_attempt + 1, sys.exc_info()[1]))
                    time.sleep(0.3)
            if not guard:
                ask_car_info_night()
        except Exception:
            pass

        # v7.9 READ-ONLY volume calibration: 0x0211 "Ask Volume Info" (never 0x0113, nothing is changed). A dump after
        # each stock volume change shows which of the 15 bytes is the main / navi voice / navi effect volume.
        def flat_ints(v):
            if isinstance(v, (str, bytes)):
                return [ord(v[i:i + 1]) for i in range(len(v))]
            if isinstance(v, (list, tuple)):
                res = []
                for x in v:
                    res.extend(flat_ints(x))
                return res
            return [int(v)] if v is not None else []

        def query_volumes(why, force=False):
            if _nbus is None or _dbus_ll is None:
                return
            if (not force) and st['q_n'] >= 60:
                return
            st['q_n'] += 1
            st['q_last'] = time.time()
            try:
                rep = _nbus.call_blocking('com.lge.car.micom', '/', 'com.lge.car.micom.audioif',
                                          'ProcessAudioControlMessage', 'i', (0x0211,), timeout=0.8)
                raw = flat_ints(rep)
                diff = ''
                old = st['q_raw']
                if old is not None and len(old) == len(raw):
                    diff = ' changed=%s' % str([(i, old[i], raw[i]) for i in range(len(raw)) if old[i] != raw[i]])
                st['q_raw'] = raw
                # Verified from BIN/AppNavi + librpmclient.so + real-car n=53 0x0211 replies:
                # raw[2]=main(0x01), raw[3]=navi voice(0x02) [changed=[(3,5,4)]], raw[52]=navi alert/mix(0x70) [changed=[(51,5,4),(52,10,4)]]
                # Keep v02 and v70 strictly independent (NEVER fabricate v70 from v02 on short reply!)
                if len(raw) >= 4:
                    got_any = False
                    if 0 <= raw[2] <= 100:
                        st['main01'] = raw[2]
                    if 0 <= raw[3] <= 45:
                        st['v02'] = raw[3]
                        got_any = True
                    if len(raw) > 52 and 0 <= raw[52] <= 45:
                        st['v70'] = raw[52]
                        got_any = True
                    if got_any:
                        st['nv_synced'] = 1
                    write_navivol_state()
                if st['q_n'] <= 120:
                    dlog('volinfo 0x0211 (%s) n=%d raw=%s%s main_seen=%d' % (why, len(raw), str(raw), diff, st['main_vol']))
            except Exception:
                if st['q_n'] <= 120:
                    dlog('volinfo 0x0211 (%s) err=%s' % (why, sys.exc_info()[1]))

        def want_query(why, delay, force=False):
            # One query once the changes have settled; passive queries NEVER downgrade a pending forced query!
            now_q = time.time()
            due = now_q + delay
            if (not force) and (0.0 <= now_q - st['q_last'] < 2.0):
                due = max(due, st['q_last'] + 2.0)
            if st['q_force'] and (not force) and st['q_due'] > 0.0:
                return
            st['q_due'] = due
            st['q_why'] = why
            st['q_force'] = st['q_force'] or bool(force)

        def set_stock_navi_vol(mode, val):
            if mode not in (0x02, 0x70):
                return False
            iv = max(0, min(45, int(val)))
            if _nbus is None:
                vlog('stock navi vol 0x0113 skipped: session bus unavailable')
                return False
            try:
                # Exact stock AppNavi / librpmclient.so path (0x7988..0x7a49):
                # com.lge.car.micom / com.lge.car.micom.audioif ProcessAudioControlMessage(0x0113, mode, vol)
                _nbus.call_blocking('com.lge.car.micom', '/', 'com.lge.car.micom.audioif',
                                    'ProcessAudioControlMessage', 'iii',
                                    (int(0x0113), int(mode), iv), timeout=0.8)
                if mode == 0x02:
                    st['v02'] = iv
                else:
                    st['v70'] = iv
                st['nv_synced'] = 1
                vlog('stock navi vol set 0x0113 mode=0x%02x val=%d' % (mode, iv))
                want_query('after menu 0x0113 mode=0x%02x val=%d' % (mode, iv), 0.4, force=True)
                return True
            except Exception:
                vlog('stock navi vol 0x0113 mode=0x%02x val=%d err=%s' % (mode, iv, sys.exc_info()[1]))
                want_query('after failed 0x0113 mode=0x%02x val=%d' % (mode, iv), 0.4, force=True)
                return False

        def cancel_stock_vr(why):
            # The stock UI itself stops AppVR with event 2008 (EVT_VR_CANCEL, param 51) ~50 ms after starting it when
            # the phone's own voice assistant takes over; AppVR then answers 2003 (end). Same message, same sender id.
            # AppVR would otherwise hold the car microphone and push the stock screen over the phone picture.
            # Only app 15 gets it: the SOS call (AppIBox) and phone calls never pass here.
            if _nbus is None or _dbus_ll is None or os.environ.get('DH_KEEP_STOCK_VR') == '1':
                return
            now_c = _mono_time()
            st['vrc'] = [t for t in st.get('vrc', []) if 0.0 <= now_c - t < 10.0]
            if len(st['vrc']) >= 4:
                return
            st['vrc'].append(now_c)
            try:
                _cm = _dbus_ll.MethodCallMessage('com.lge.car.afw.app15', '/event', 'com.lge.car.afw.iface', 'ReceiveEvent')
                _cm.append((2008, 1, 15, 51, dbus.ByteArray('')), 5, signature='(iiiiay)i')
                _cm.set_no_reply(True)
                _nbus.send_message(_cm)
                _nbus.flush()
                vlog('stock voice recognition cancelled (%s)' % why)
            except Exception:
                vlog('stock voice recognition cancel failed: %s' % str(sys.exc_info()[1]))

        # One voice path for every mode: the stock Bluetooth voice recognition (hands-free profile). The stock system
        # then switches the car microphone on by itself, which the direct capture never managed.
        # Stock order (UIStateManager 0x8101938, AppBtPhone 0x805be80, car log 2027-01-01): AppBtPhone (app 8) sends
        # event 2000 to the UI (app 1); the UI checks calls/SOS/Bluetooth, stops AppVR (2008/51), waits for its end
        # and opens AppBtPhone, which starts the phone's assistant.
        def ask_bt_voice(why, again=False):
            # again: the stock UI ignores event 2000 while its voice session is open (also when only its screen has gone).
            # It sends AppBtPhone this very event itself then ('listen again'), for its own voice key.
            if _nbus is None or _dbus_ll is None:
                return False
            if again:
                dst, ev = 8, (2000, 1, 8, -1, dbus.ByteArray(''))
            else:
                dst, ev = 1, (2000, 8, 1, 1, dbus.ByteArray(''))
            try:
                _cm = _dbus_ll.MethodCallMessage('com.lge.car.afw.app%d' % dst, '/event', 'com.lge.car.afw.iface', 'ReceiveEvent')
                _cm.append(ev, 5, signature='(iiiiay)i')
                _cm.set_no_reply(True)
                _nbus.send_message(_cm)
                _nbus.flush()
                vlog('Bluetooth voice requested from the stock UI (%s bt_conn=%d)' % (why, st['bt_conn']))
                return True
            except Exception:
                vlog('Bluetooth voice request failed: %s' % str(sys.exc_info()[1]))
                return False

        def voice_arm(why, delay):
            # a request already under way covers every further AppVR event of the same press
            if st['vq_wait'] > 0.0 or st['bt_call'] == 1:
                return
            due = _mono_time() + delay
            if st['vq_due'] <= 0.0 or due < st['vq_due']:       # never put off by a further event
                st['vq_why'] = why
                st['vq_due'] = due

        def voice_done(why, reaction=True):
            # reaction: the stock UI answered a press; the request file of that press may be read only after this.
            # A pending AppVR cancel stays: only AppVR's own stop or end event clears it.
            if st['vq_due'] > 0.0 or st['vq_wait'] > 0.0:
                vlog('voice: %s' % why)
            st['vq_due'] = 0.0
            st['vq_wait'] = 0.0
            if reaction:
                st['vq_hit'] = _mono_time()

        def poll_voice():
            if not voice_bt:
                return
            try:
                sv = os.stat(voice_req_path)
                vsig = (sv.st_ino, sv.st_mtime, sv.st_size)
            except Exception:
                vsig = None
            if vsig is not None and vsig != st['vq_sig']:
                try:
                    f = open(voice_req_path, 'r')
                    kind = (f.read().strip().split() + ['', ''])[1]
                    f.close()
                    st['vq_sig'] = vsig
                except Exception:
                    kind = ''
                if kind == 'key' and st['vq_due'] <= 0.0 and _mono_time() - st['vq_hit'] > 1.5:
                    # normally the stock UI reacts to the same key (AppVR start, listen again or stop) well before this
                    voice_arm('voice key, no stock reaction', 1.5)
                elif kind == 'back':
                    voice_arm('BACK long-press', voice_delay)
                elif kind == 'note':
                    write_osd('BT', 0, 1, 0)        # only this process writes that file (it is not root)
                elif kind == 'drop':
                    voice_done('dropped (SOS screen)', False)
            now_v = _mono_time()
            if st['vq_cancel'] > 0.0 and now_v >= st['vq_cancel']:
                st['vq_cancel'] = 0.0
                if voice_mine():
                    cancel_stock_vr('the stock UI did not stop it')
            if st['vq_due'] > 0.0 and now_v >= st['vq_due']:
                try:
                    if now_v < st['vq_due'] + 0.3 and select.select([fd], [], [], 0)[0]:
                        return                      # events are waiting: one of them may be the stock reaction
                except Exception:
                    pass
                st['vq_due'] = 0.0
                if st['bt_call'] == 1:
                    return
                if guard and not voice_mine():
                    return
                if st['bt_vr_conf'] == 1:
                    ask_bt_voice(st['vq_why'] + ', listen again', True)
                    return
                if own_notice() or not ask_bt_voice(st['vq_why']):
                    vlog('voice: no Bluetooth phone connected (%s)' % st['vq_why'])
                    write_osd('BT', 0, 1, 0)
                    return
                st['vq_wait'] = now_v + 7.0
                st['bt_vr'] = 1
                st['bt_vr_conf'] = 0
                st['bt_vr_ts'] = now_v
                write_bt_state()
            elif st['vq_wait'] > 0.0 and now_v >= st['vq_wait']:
                voice_done('the stock Bluetooth voice recognition did not start')
                if st['bt_vr_conf'] == 0 and st['bt_vr'] != 0:
                    st['bt_vr'] = 0
                    st['bt_vr_end'] = now_v
                    write_bt_state()
                if st['bt_conn'] != 1:
                    write_osd('BT', 0, 1, 0)

        def poll_navivol_cmd():
            try:
                sc = os.stat(navivol_cmd)
                sig = (sc.st_ino, sc.st_mtime, sc.st_size)
                if sig == st['cmd_sig']:
                    return
                st['cmd_sig'] = sig
                f = open(navivol_cmd, 'r')
                parts = f.read().strip().split()
                f.close()
                if len(parts) < 5:
                    return
                s02, v02, s70, v70, sq = int(parts[0]), int(parts[1]), int(parts[2]), int(parts[3]), int(parts[4])
            except Exception:
                return
            now_m = _mono_time()
            if sq > st['cmd_sq']:
                st['cmd_sq'] = sq
                st['fast_until'] = now_m + 10.0
                query_volumes('menu', force=True)
            if s02 > st['cmd_s02']:
                st['cmd_s02'] = s02
                st['fast_until'] = now_m + 10.0
                if set_stock_navi_vol(0x02, v02):
                    st['ack_s02'] = s02
                write_navivol_state()
            if s70 > st['cmd_s70']:
                st['cmd_s70'] = s70
                st['fast_until'] = now_m + 10.0
                if set_stock_navi_vol(0x70, v70):
                    st['ack_s70'] = s70
                write_navivol_state()

        # Stock apps ask 0x0211 themselves while booting, and micommanager keeps one pending reply per command: stay away
        if not guard:
            want_query('start', 45.0)

        fd = proc.stdout.fileno()
        fl = fcntl.fcntl(fd, fcntl.F_GETFL)
        fcntl.fcntl(fd, fcntl.F_SETFL, fl | os.O_NONBLOCK)

        buf = ''
        cur_hdr = ''
        cur_member = ''
        cur_ints = []
        cur_hex = []
        in_bytes = False

        def is_key_msg(mem, hdr):
            ml = mem.lower()
            return ('interface=com.lge.car.micom.system;' in hdr) or ('path=/AppVR' in hdr) or ('vr' in ml) or ('mic' in ml) or (
                mem in ('LgeDBus_EventSWRCKey', 'LgeDBus_EventSteeringKey', 'EVT_NOTIFY_VR_STATUS'))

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
            elif cur_member == 'ReceiveEvent':
                if len(cur_ints) >= 3:
                    ev_id, ev_src, ev_dst = cur_ints[0], cur_ints[1], cur_ints[2]
                    ev_p0 = cur_ints[3] if len(cur_ints) >= 4 else -1
                    if _my_bus_name and ('sender=%s ' % _my_bus_name) in cur_hdr:
                        return              # dbus-monitor also shows what this process sent
                    # app 8 reports it; the UI's copies for other apps (src 1) arrive some 10 ms later and count only alone
                    if ev_id == 1103 and len(cur_hex) >= 3 and (ev_src == 8 or (ev_src == 1 and _mono_time() - st['bt_conn8'] > 1.0)):
                        # Bluetooth status: bytes 1 and 2 are the connected profiles (all logs: 1,1 with a phone, 0,0 without)
                        if ev_src == 8:
                            st['bt_conn8'] = _mono_time()
                        # 0,0 with byte 6 set is seen for a moment while a phone comes or goes: unknown, the stock UI decides
                        conn = 1 if (cur_hex[1] or cur_hex[2]) else (-1 if len(cur_hex) > 6 and cur_hex[6] else 0)
                        if conn != st['bt_conn']:
                            st['bt_conn'] = conn
                            if conn == 0:
                                voice_done('Bluetooth phone gone', False)
                            write_bt_state()
                            vlog('Bluetooth phone %s (afw id=1103 %s)' % (('not connected', 'connected', 'changing')[conn], str(cur_hex[:12])))
                    if voice_bt:
                        if (ev_id == 2000 and (ev_src == 8 or ev_dst == 8)) or (ev_id == 2008 and ev_dst == 8) or (ev_id == 2003 and ev_src == 8):
                            if ev_id == 2000 and ev_src == 8:
                                st['vq_conf'] = _mono_time()
                            voice_done('handled by the stock UI (afw id=%d src=%d dst=%d)' % (ev_id, ev_src, ev_dst))
                        elif (ev_id == 2008 and ev_dst == 15) or (ev_id == 2003 and ev_src == 15):
                            st['vq_cancel'] = 0.0
                        elif ev_id == 2 and ev_src == 1 and ev_dst == 8 and st['vq_wait'] > 0.0 and st['bt_vr'] == 1:
                            st['bt_vr_ts'] = _mono_time()   # AppBtPhone opens now: its window belongs to this request
                            write_bt_state()
                    if ev_id == 2 and ev_src == 1:
                        try:
                            fp = osd_path.replace('dh-vol-', 'dh-front-req-').replace('.osd', '')
                            ff = open(fp + '.tmp', 'w')
                            ff.write('%d %.3f\n' % (ev_dst, time.time()))
                            ff.close()
                            os.rename(fp + '.tmp', fp)
                        except Exception:
                            pass
                    # Real BT call vs BT Siri VR classifier (ALWAYS runs unconditionally, never capped by afw_n!):
                    # Proven from real-car bus-diag.log + Opus/Codex audit:
                    # - Real phone call active: id=9137 src=8 p0=1 OR id in (130, 139, 1016, 6020) involving src/dst=8
                    # - Real phone call ended:  id=140 src=8 (unconditional); id=9137 p0=0 ONLY if live call (139/9137=1) NOT confirmed!
                    # - BT Siri VR confirmed:   id=2000 src=8 (60s cap); id=2000 dst=8 is request-only (5s cap unless src=8 confirms)
                    if (ev_id == 9137 and ev_src == 8 and ev_p0 == 1) or (ev_id in (130, 139, 1016, 6020) and (ev_src == 8 or ev_dst == 8)):
                        if ev_id in (139, 9137):
                            st['bt_call_conf'] = 1
                        voice_done('phone call', False)
                        if st['bt_call'] != 1 or st['bt_vr'] != 0 or st['bt_call_conf'] != bt_saved[0][1]:
                            st['bt_call'] = 1
                            st['bt_vr'] = 0
                            st['bt_vr_conf'] = 0
                            write_bt_state()
                            vlog('BT state -> CALL active (afw id=%d src=%d dst=%d p0=%d conf=%d)' % (ev_id, ev_src, ev_dst, ev_p0, st['bt_call_conf']))
                    elif ev_id == 140 and ev_src == 8:
                        if st['bt_call'] != 0 or st['bt_call_conf'] != 0:
                            st['bt_call'] = 0
                            st['bt_call_conf'] = 0
                            write_bt_state()
                            vlog('BT state -> CALL ended (afw id=140 src=8)')
                    elif ev_id == 9137 and ev_src == 8 and ev_p0 == 0:
                        # 9137 p0=0 only indicates phone screen hidden: never end a confirmed live call (139/9137=1)!
                        if st['bt_call'] != 0 and st['bt_call_conf'] == 0:
                            st['bt_call'] = 0
                            write_bt_state()
                            vlog('BT state -> unconfirmed CALL screen closed (afw id=9137 p0=0)')
                    elif ev_id == 2000 and ev_src == 8:
                        if st['bt_call'] == 0:
                            st['bt_vr'] = 1
                            st['bt_vr_conf'] = 1
                            st['bt_vr_ts'] = _mono_time()
                            write_bt_state()
                            vlog('BT state -> SIRI/VR confirmed (afw id=2000 src=8 p0=%d)' % ev_p0)
                    elif ev_id == 2000 and ev_dst == 8:
                        if st['bt_call'] == 0 and st['bt_vr_conf'] == 0:
                            st['bt_vr'] = 1
                            st['bt_vr_ts'] = _mono_time()
                            write_bt_state()
                            vlog('BT state -> SIRI/VR requested (afw id=2000 dst=8 p0=%d)' % ev_p0)
                    elif (ev_id == 2003 and ev_src == 8) or (ev_id == 2008 and ev_dst == 8):
                        if st['bt_vr'] != 0:
                            st['bt_vr'] = 0
                            st['bt_vr_conf'] = 0
                            st['bt_vr_end'] = _mono_time()
                            write_bt_state()
                            vlog('BT state -> SIRI/VR ended (afw id=%d src=%d dst=%d)' % (ev_id, ev_src, ev_dst))
                if len(cur_ints) >= 3 and cur_ints[1] == 1 and cur_ints[2] == 15 and cur_ints[0] in (2011, 2009):
                    if guard and not voice_mine():
                        pass
                    elif not voice_bt:
                        cancel_stock_vr('afw id=%d' % cur_ints[0])
                    elif os.environ.get('DH_KEEP_STOCK_VR') == '1':
                        pass
                    elif st['bt_vr_conf'] == 1 and _mono_time() - st['vq_conf'] < 3.0:
                        st['vq_cancel'] = _mono_time() + 0.9        # late event of the press that is already answered
                    else:
                        st['bt_vr_conf'] = 0        # the stock UI starts AppVR only when its own voice session is over
                        voice_arm('stock voice recognition started, afw id=%d' % cur_ints[0], voice_delay)
                        if voice_delay > 1.0 or own_notice() or st['bt_call'] == 1:
                            cancel_stock_vr('afw id=%d' % cur_ints[0])
                        elif st['vq_wait'] <= 0.0:
                            st['vq_cancel'] = _mono_time() + 0.9    # only if the stock UI does not stop it itself
                # struct {id, src, dst, param, data} + display: first 3 of each (id, dst), 250 lines per run
                if len(cur_ints) >= 3 and st['afw_n'] < 250:
                    key = (cur_ints[0], cur_ints[2])
                    seen = afw_seen.get(key, 0)
                    if seen < 3:
                        afw_seen[key] = seen + 1
                        st['afw_n'] += 1
                        dlog('afw event id=%d src=%d dst=%d ints=%s hex=%s' % (
                            cur_ints[0], cur_ints[1], cur_ints[2], str(cur_ints[3:6]), str(cur_hex[:12])))
            elif cur_member == 'ProcessAudioControlMessage':
                # Ignore self-originated 0x0113 echoes (prevents fast-jog rollback & forced-query downgrade!)
                is_self_sender = bool(_my_bus_name) and (('sender=%s ' % _my_bus_name) in cur_hdr or ('sender=%s;' % _my_bus_name) in cur_hdr)
                if len(cur_ints) >= 3 and cur_ints[0] == 0x0113:
                    if is_self_sender:
                        return
                    md = cur_ints[1] & 0xff
                    vl = cur_ints[2]
                    if md in (0x02, 0x70) and 0 <= vl <= 45:
                        if md == 0x02:
                            st['v02'] = vl
                        else:
                            st['v70'] = vl
                        st['nv_synced'] = 1
                        write_navivol_state()
                    if st['vcmd'] < 60:
                        st['vcmd'] += 1
                        dlog('stock 0x0113 volume cmd mode=0x%02x val=%d' % (md, vl))
                    want_query('after 0x0113 mode=0x%02x val=%d' % (md, vl), 0.5)
                elif cur_ints and cur_ints[0] not in (0x0112, 0x0211):
                    # any other audio command (source, mute, call, microphone): what the stock system does around a call
                    key = 'acmd ' + str((cur_ints[:6], cur_hex[:12]))
                    afw_seen[key] = afw_seen.get(key, 0) + 1
                    aline = 'stock audio cmd 0x%04x ints=%s hex=%s' % (cur_ints[0] & 0xffff, str(cur_ints[1:6]), str(cur_hex[:12]))
                    if afw_seen[key] <= 3 and len(afw_seen) < 600:
                        dlog(aline)
                    else:
                        trace_audio(aline)
            elif is_key_msg(cur_member, cur_hdr):
                is_mic = ('mic' in cur_member.lower())
                if is_mic:
                    if st.get('mic_n', 0) < 30:
                        st['mic_n'] = st.get('mic_n', 0) + 1
                        mi_p = re.search(r'path=([^;\s]+)', cur_hdr)
                        dlog('MIC member=%s path=%s ints=%s hex=%s' % (
                            cur_member, mi_p.group(1) if mi_p else '?', str(cur_ints[:6]), str(cur_hex[:8])))
                else:
                    vkey = ('vk', cur_member, tuple(cur_ints[:2]), tuple(cur_hex[:2]))
                    vseen = afw_seen.get(vkey, 0)
                    if vseen < 4 and st['kdbg'] < 200:
                        afw_seen[vkey] = vseen + 1
                        mi_p = re.search(r'path=([^;\s]+)', cur_hdr)
                        dlog('VR/Key member=%s path=%s ints=%s hex=%s' % (
                            cur_member, mi_p.group(1) if mi_p else '?', str(cur_ints[:6]), str(cur_hex[:8])))
                        st['kdbg'] += 1
            elif cur_member == 'LgeDBus_AudioMixCHCtrl':
                if len(cur_hex) >= 2:
                    if cur_hex[0] == 0x70:
                        st['mix'] = (cur_hex[1] != 0)
                    elif cur_hex[0] == 0x00 and cur_hex[1] == 0x00:
                        st['mix'] = False
            elif cur_member == 'LgeDBus_AudioMuteCtrl':
                muted = (len(cur_hex) >= 2 and cur_hex[1] != 0) or (len(cur_hex) == 1 and cur_hex[0] != 0)
                if st['dbg'] < 12:
                    vlog('mute event bytes=%s' % str(cur_hex))
                    st['dbg'] += 1
                lbl = 'MUTED' if muted else 'VOL'
                mv = st['main_vol'] if st['main_vol'] >= 0 else max(0, st['vol'])
                write_osd(lbl, mv, st['main_max'], muted)
            elif cur_member == 'SetVolumeStatus':
                # SetVolumeStatus(uint32 sourceType, uint32 defaultVolume, uint32 currentVolume)
                # src=2 is ALWAYS Main Amp/Radio/Media/AUX/BT volume (NEVER mislabel as NAVI when mix=1!)
                if len(cur_ints) >= 3:
                    src, defv, curv = cur_ints[0], cur_ints[1], cur_ints[2]
                    is_navi_src = (src in (3, 4, 5))
                    mx = 30 if (is_navi_src and curv <= 30) else (45 if curv <= 45 else 100)
                    st['vol'] = curv
                    st['max'] = mx
                    if not is_navi_src:
                        st['main_vol'] = curv
                        st['main_max'] = mx
                    st['svs_ts'] = now
                    if st['dbg'] < 16:
                        vlog('SetVolumeStatus src=%d def=%d cur=%d mix=%d' % (src, defv, curv, 1 if st['mix'] else 0))
                        st['dbg'] += 1
                    lbl = 'NAVI' if is_navi_src else 'VOL'
                    write_osd(lbl, curv, mx, curv == 0)
            elif cur_member == 'EventMessage':
                # Strictly match Micom Audio Volume Step (0x8310) / Volume Control (0x0113) ONLY
                # Require len(cur_ints) >= 3 so sub-channel arg cur_ints[1] is NEVER mistaken for volume!
                is_vol = (len(cur_ints) >= 3 and cur_ints[0] in (0x8310, 0x0113)) or (
                    (not cur_ints) and len(cur_hex) >= 3 and ((cur_hex[0] << 8) | cur_hex[1]) in (0x8310, 0x0113))
                if is_vol:
                    if len(cur_ints) >= 3:
                        if cur_ints[1] != 1 and st['vcmd'] < 60:
                            st['vcmd'] += 1
                            dlog('volume step mode=0x%02x val=%d (not main)' % (cur_ints[1] & 0xff, cur_ints[2]))
                        if cur_ints[1] != 1 or st['q_n'] < 12:      # a few main steps are enough to find that byte
                            want_query('after step mode=0x%02x val=%d' % (cur_ints[1] & 0xff, cur_ints[2]), 0.8)
                    if st['dbg'] < 16:
                        vlog('audioif EventMessage ints=%s hex=%s' % (str(cur_ints[:6]), str(cur_hex[:8])))
                        st['dbg'] += 1
                    if now - st['svs_ts'] > 0.25:
                        v = -1
                        is_navi_ch = False
                        if len(cur_ints) >= 3 and 0 <= cur_ints[2] <= 45:
                            is_navi_ch = (cur_ints[1] in (2, 3, 0x70, 0x7a))
                            v = cur_ints[2]
                        elif (not cur_ints) and len(cur_hex) >= 3 and 0 <= cur_hex[2] <= 45:
                            v = cur_hex[2]
                        if v >= 0:
                            mx = 30 if (is_navi_ch and v <= 30) else 45
                            st['vol'] = v
                            st['max'] = mx
                            if not is_navi_ch:
                                st['main_vol'] = v
                                st['main_max'] = mx
                            lbl = 'NAVI' if is_navi_ch else 'VOL'
                            write_osd(lbl, v, mx, v == 0)

        re_hdr = re.compile(r'^(method call|signal|method return|error)\b.*member=([^\s;]+)')
        re_int = re.compile(r'\b(?:u?int32|u?int16|byte)\s+(-?\d+)\b')
        re_hex = re.compile(r'^[0-9a-fA-F]{2}(?:\s+[0-9a-fA-F]{2})*$')

        # Until here the guard answers the voice key. Events from before are still in the pipe; its request is among them.
        if voice_lock is not None and not guard:
            try:
                fcntl.flock(voice_lock, fcntl.LOCK_SH)
            except Exception:
                vlog('voice lock: %s' % str(sys.exc_info()[1]))
        while running[0] and p_alive():
            if proc.poll() is not None:
                break
            # Service menu commands & due queries on EVERY tick (never starved by busy dbus-monitor traffic!)
            poll_navivol_cmd()
            poll_voice()
            if st['q_due'] > 0.0:
                wait_q = st['q_due'] - time.time()
                if wait_q <= 0.0 or wait_q > 60.0:      # > 60: the clock jumped
                    st['q_due'] = 0.0
                    qf = st['q_force']
                    st['q_force'] = False
                    query_volumes(st['q_why'], force=qf)
            sel_w = 0.02 if (cur_member or st['vq_due'] > 0.0) else (0.04 if _mono_time() < st['fast_until'] else (0.2 if st['q_due'] > 0.0 else (guard and st['vq_wait'] <= 0.0 and st['vq_cancel'] <= 0.0 and 1.0 or 0.25)))
            r, _, _ = select.select([fd], [], [], sel_w)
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
                               'LgeDBus_EventDayNightStatus', 'LgeDBus_EventLCDSetupInfo', 'ReceiveEvent',
                               'ProcessAudioControlMessage') or is_key_msg(mem, s):
                        cur_member = mem
                        cur_hdr = s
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
                    p1 = s.find('[')
                    p2 = s.rfind(']')
                    if p2 > p1:
                        inner = s[p1 + 1:p2].strip()
                        if inner and re_hex.match(inner):
                            for hx in inner.split():
                                try:
                                    cur_hex.append(int(hx, 16))
                                except Exception:
                                    pass
                        in_bytes = False
                    else:
                        in_bytes = True
                    continue
                if in_bytes:
                    if s.startswith(']'):
                        in_bytes = False
                    else:
                        ends_b = s.endswith(']')
                        hpart = s[:-1].strip() if ends_b else s
                        if hpart and re_hex.match(hpart):
                            for hx in hpart.split():
                                try:
                                    cur_hex.append(int(hx, 16))
                                except Exception:
                                    pass
                        if ends_b:
                            in_bytes = False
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
        running[0] = False
        if guard:
            th.join(2.0)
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

# ---- stock speed limit / camera icon on the HUD (CAN 0x01E5) ----
# AppNavi sends 0x01E5 whenever the enforcement ahead changes; eight zero bytes = "nothing ahead" (BIN/APPNAVI 0x080e8790
# and 0x082ddfc0 send exactly that). While projection is in front this child answers every stock icon with the zero frame
# and puts the latest stock icon back afterwards. AppNavi keeps running, so its smart cruise data (never touched here)
# is not interrupted. stdin: "on" / "off"; EOF (the parent died) = restore and exit.
HUD_ICON_ID = 0x01E5
HUD_ICON_OFF = '\0' * 8
def _load_aa_hud(path):             # own function: Python 2.6 refuses exec next to a nested function
    g = {'__name__': 'hud_quiet'}
    exec(compile(open(path).read(), 'aa-hud.py', 'exec'), g)
    return g

def _hud_quiet_main(hud_py, log_path, off_files):
    g = _load_aa_hud(hud_py)        # its proven SocketCAN code and kill-switches
    def say(msg):
        try:
            f = open(log_path, 'a')
            f.write('[dh-ui/hud %.2f] %s\n' % (time.time(), msg))
            f.close()
        except Exception:
            pass
    c = g['CanRawSocket']('can0')
    if c.fd < 0:
        say('HUD icon filter: no can0')
        return
    # 0x0115 / 0x0506: route of the stock navi. aa-hud.py keeps it off the HUD, this child does it while none is running
    flt = ctypes.create_string_buffer(struct.pack(
        '=IIIIII', HUD_ICON_ID, 0xC00007FF, 0x0115, 0xC00007FF, 0x0506, 0xC00007FF), 24)
    c.libc.setsockopt(c.fd, g['SOL_CAN_RAW'], g['CAN_RAW_FILTER'], flt, 24)
    stock_ok = g['stock_navi_hud_allowed']()
    idle115, compass, beaten = None, 0xFF, 0
    # the parent stops this child by closing stdin; a signal to the whole process group must still restore the icon
    signal.signal(signal.SIGTERM, lambda s, f: sys.exit(0))
    on, last, hidden, buf = False, HUD_ICON_OFF, 0, ''
    def disabled():
        if g['hud_disabled']():
            return True
        for p in off_files:
            if os.path.exists(p):
                return True
        return False
    try:
        while True:
            try:
                rl = select.select([0, c.fd], [], [])[0]
            except select.error:
                continue
            # CAN first: "off" must put back the newest stock state, never one that a waiting frame has already replaced
            while True:
                fr = c.recv_frame()
                if fr is None:
                    break
                if fr[0] in (0x0115, 0x0506) and len(fr[2]) == 8:
                    if fr[0] == 0x0115:
                        route = fr[2][0] not in '\0\x08'
                        if fr[2][0] == '\x08':
                            idle115 = fr[2]
                    else:
                        route = g['stock_route_0506'](fr[2])
                        compass = ord(fr[2][3])
                    if route and on and not stock_ok and not g['hud_disabled']() and not g['hud_helper_alive']():
                        for cid, data in g['no_route_frames'](idle115, compass):
                            c.send_frame(cid, data)
                        beaten += 1
                        if beaten == 1:
                            say('stock navi route kept off the HUD (no phone route)')
                    continue
                if fr[0] != HUD_ICON_ID or len(fr[2]) != 8:
                    continue
                last = fr[2]
                if on and last != HUD_ICON_OFF:
                    if disabled():
                        c.send_frame(HUD_ICON_ID, last)
                        on = False      # switched off while running: restore & let stock icons pass
                        say('stock speed limit icon restored (disabled mid-session)')
                        hidden = 0
                        continue
                    c.send_frame(HUD_ICON_ID, HUD_ICON_OFF)
                    hidden += 1
            if 0 in rl:
                chunk = os.read(0, 64)
                if not chunk:
                    break
                buf += chunk
                while '\n' in buf:
                    cmd, buf = buf.split('\n', 1)
                    if cmd == 'on' and not on and not disabled():
                        on = True
                        c.send_frame(HUD_ICON_ID, HUD_ICON_OFF)     # also clears an icon shown before this child started
                        say('stock speed limit icon hidden')
                    elif cmd == 'off' and on:
                        on = False
                        if last != HUD_ICON_OFF:
                            c.send_frame(HUD_ICON_ID, last)
                        say('stock speed limit icon restored (%d hidden)' % hidden)
                        hidden = 0
    finally:
        if on and last != HUD_ICON_OFF:
            c.send_frame(HUD_ICON_ID, last)
        c.close()

if len(sys.argv) >= 4 and sys.argv[1] == '--hud-quiet':
    _hud_quiet_main(sys.argv[2], sys.argv[3], sys.argv[4:])
    sys.exit(0)

if len(sys.argv) >= 5 and sys.argv[1] == '--vol-watch':
    _vol_watch_main(int(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5] if len(sys.argv) > 5 else '')
    sys.exit(0)

# Raise touch bridge priority so touch events preempt background AppNavi & H.264 decode
try:
    os.nice(-5)
except Exception:
    pass

# Usage: dh-ui.py <aa|cp> <parent_pid> <fifo_path> <touch_dev> <width> <height> <log_path> [daemon_log] [bt_audio]
MODE       = sys.argv[1] if len(sys.argv) > 1 else 'aa'
os.environ['AAHU_HUD_MODE'] = MODE
PARENT_PID = int(sys.argv[2]) if len(sys.argv) > 2 else 0
FIFO_PATH  = sys.argv[3] if len(sys.argv) > 3 else '/tmp/aa.fifo'
TOUCH_DEV  = sys.argv[4] if len(sys.argv) > 4 else '/dev/input/event0'
SCR_W      = int(sys.argv[5]) if len(sys.argv) > 5 else 1280
SCR_H      = int(sys.argv[6]) if len(sys.argv) > 6 else 720
LOG_PATH   = sys.argv[7] if len(sys.argv) > 7 else '/tmp/dh-ui.log'
DAEMON_LOG = sys.argv[8] if len(sys.argv) > 8 else ''
BT_AUDIO   = (sys.argv[9] == '1') if len(sys.argv) > 9 else False

# Empty black dead-space in dhavn_wm status bar between [Home] (8..140) and center clock (555..735)
BTN_X, BTN_Y, BTN_W, BTN_H = 152, 8, 135, 76
# Floating Independent Volume Pill (top-right corner: AA NAVI / CarPlay USB overlay, hidden in BT mode)
NVOL_X, NVOL_Y, NVOL_W, NVOL_H = 1076, 12, 188, 46
if MODE in ('cp', 'wc'):
    NVOL_X, NVOL_Y, NVOL_W, NVOL_H = 1084, 6, 184, 38
PILL_ENABLED = (MODE == 'aa') or (MODE in ('cp', 'wc') and not BT_AUDIO)
# v7.9: the [ - | NAV | + ] / [ - | CP | + ] bar is hidden: the two stock navigation volumes (voice guidance / alert
# sound) act on the same speaker mix. An (empty) file named show-volpill brings the bar back.
_MODE_DIRS = (
    ('/rw_data/aahu/', '/navi/AA_INSTALL/') if MODE == 'aa' else (
        ('/rw_data/dhwc/', '/navi/WC_INSTALL/') if MODE == 'wc' else ('/rw_data/dhcp/', '/navi/CP_INSTALL/')
    )
)
PILL_HIDDEN = True
for _hp in _MODE_DIRS:
    if os.path.exists(_hp + 'show-volpill') or os.path.exists(_hp + 'show-volpill.txt'):
        PILL_HIDDEN = False
PILL_LABEL = 'NAV' if MODE == 'aa' else ('WC' if MODE == 'wc' else 'CP')
NAVI_VOL_PATH = '/rw_data/aahu/navi-vol' if MODE == 'aa' else ('/rw_data/dhwc/wc-vol' if MODE == 'wc' else '/rw_data/dhcp/cp-vol')
# Stock Navigation Voice Guidance Volume Menu (uses exact stock MICOM 0x0113 mode=0x02 Voice + mode=0x70 Alert)
# R1.4.1: ZERO floating button on AA/CarPlay screen by default (NBTN_HIDDEN=True).
# Hold DIS Click (code=82) >=0.70s to open/close the centered menu; rotate DIS Jog to adjust +/-,
# short-click or tilt Up/Down to switch VOICE(0x02)/ALERT(0x70), Back to close.
# Optional: drop empty 'show-vol-btn' to restore the floating button, or 'disable-vol-menu' to disable menu.
VOL_MENU_ENABLED = True
NBTN_HIDDEN = True
for _vp in _MODE_DIRS:
    if os.path.exists(_vp + 'disable-vol-menu') or os.path.exists(_vp + 'disable-vol-menu.txt'):
        VOL_MENU_ENABLED = False
    if os.path.exists(_vp + 'show-vol-btn') or os.path.exists(_vp + 'show-vol-btn.txt'):
        NBTN_HIDDEN = False
NBTN_X, NBTN_Y, NBTN_W, NBTN_H = (1174, 8, 96, 38) if PILL_HIDDEN else (970, 10, 96, 38)
NMENU_W, NMENU_H = 440, 224
NMENU_X = max(0, (SCR_W - NMENU_W) // 2)
NMENU_Y = max(0, (SCR_H - NMENU_H) // 2)
# Shared 1:1 pixel geometry for both draw_nmenu() and nmenu_hit_ctrl() (border_width=0 -> exact 0px offset!)
NMENU_CLOSE_RECT = (396, 6, 36, 26)
NMENU_ROW_Y = (46, 120)
NMENU_ROW_H = 66
NMENU_MINUS_X = 104
NMENU_PLUS_X = 366
NMENU_BTN_Y_OFF = 9
NMENU_BTN_W = 62
NMENU_BTN_H = 48
NAVI_VOL_CMD_PATH = '/tmp/dh-navivol-cmd-%s' % MODE
NAVI_VOL_STATE_PATH = '/tmp/dh-navivol-state-%s' % MODE
BT_STATE_PATH = '/tmp/dh-bt-state-%s' % MODE
VOICE_REQ_PATH = '/tmp/dh-voice-req-%s' % MODE
VOICE_BT = os.environ.get('DH_VOICE_BT', '1') != '0'     # 0 = old way: car microphone captured directly
# Notice in the volume window (1-bit picture, the car's X server has no Korean core font):
# "voice recognition: please connect the phone's Bluetooth"
BT_NOTE_W, BT_NOTE_H = 640, 60
BT_NOTE_B64 = (
    'eNrt1r1u2zAQB/ATVIBLIa4ZBOsVOnoQrFfJIyjI4iBuzMBDxr5QUbDw0Ndg0CGrig7lYOh6d6TkylQ6edQNlq2PX/jxJxWApZZaaqmlrlh2Tx'
    '8tgMkBSv6d0UfZIZ2ujXLYACKfsnxGbnF0KMAhyvGyOrpbtbAzuc0Gr33Pc3np8BXqNnrb1POYs4fPZw/vg3fC0SuD5zV5bvTW5PUX3s4q8gwe'
    'gmfpafLkEnnUSNChm7ClM9XoQZexZ6g5kypBwcveHl8mnlH6wpP2rfqKBsji/eg51IlnyHsmL4+eaoM3jh/AJnjFqYI2el9z9rqDTvprvuxtFj'
    '2uwRvHTzzuV+Er2EbvmxYPVsl82Kplz4nnNXug1MTbh/bpdQkbyguNn9UNrPdFC2WSF9sET/GlvmFvnF+KCrXU/Dl7lYMn8jp1yuY8yrP73PL4'
    'dbq8AaDHBo8qeu5nHsZvXVqNgOzlPqtnPG6iv+P59U1Zg1Hd4BnEhj2aIf89jDrNh8/R4F0Bt2ChTsePH9p1kr9dP3hdJSuQvZDn3jQeKWmUly'
    '5Dc/wVePYynXi1lfXRbIf+Jt4GNuKdsLoFZ4+/R+8yf/zQDcj6XX0a5qOrTmHRAntUH+FGPFpvPOQH8vh3PbM+pGR/+QDnvIgn62NSHClEe6D8'
    'sfc04/FDXof9CsY8Dx4dX1G6NO5X5B2j15N3mPGoj6XJO6w4jqg4z/HSrGd+0PzyNvj2jke3/uvRfuDC4F56TvZTyQt9N28Pqcf7gfZ8X+Lxn2'
    'rPI9EGD0Oe6bs9Ps57lDnpIedlVUPqIe5j+zjest7Ye34setn23/Nq8Wi//78HwTPwMO+F/iZePb6p2OM88mnOUPD4/ZF4cT4ka7G/7HGOJ+MX'
    '2hdfJ2cviXLMS/DgOp5X1/OmYxm8f/a0drJyxooeFMs/REsttdRS166/fLk0kw=='
)
# What the person has to do on the iPhone before wired CarPlay can start (dhwc writes its state to PHONE_STATUS_PATH).
# English text only if the picture cannot be made.
PHONE_STATUS_PATH = '/tmp/dhwc-status.txt'
PHONE_NOTES = {
    'unlock': ('Unlock the iPhone', (
        'eNrt1T1OwzAUB/AXvcELIhewHI6RIYIrZcyAqBFDNnolnwCu4CMYGNohqnnPTtIWOtggJAb/l9ip+pPjj2eAkpKSkpI/i0aA1nhfUVtq78FsAGJf'
        'zU/5M++wCZ6j5pnncry9RiPOvL3H4Lgqej15U5XqHR7R1W1sbmggDjotQndCBWAR2PMi1fNPuG9aUB1/efAk0J+pfxCrZ3yTOnvbEYfuzAvjkxJU'
        'Td4g2LMi2RMjdm30DNI0uXX+6mvy7pvgVV3y6o4oh5bHA0aQ16/rK5QC3TxAf5AW2mRvy15YX1sHb9l/7Nl6j1mewWeUffScks4fV1JMDVjhcMj0'
        '7hZvuGVv9P4O+MmeAV0NOfM3e2Bow95O3zwOe7wVE73t6qmeD5aePSGkWrz0/WfieoR5u7o5HlTyeT34/ZBzPvSJN2eiJp9jcR29Kcsbw34OnvUN'
        'O4tXL94bnUCRed44X7xw3ui7X3K8uR5wEVw84HoANtYD8l4/crxYr6JXSY12HV+oV6bS4y7Hi/X0ksf1lD3cySleB+n1/pLH9Z6/t3r/nSfnl4tH'
        '90e+x+P5sr4nXvb99t+9yz/NXt59XlJSUlKSnU/Al2SU'
    )),
    'trust': ('Unlock the iPhone and tap Trust', (
        'eNrt1bGO1DAQANAxW6Tb8AFW9hcot8jt8in3CUEUbIEUI4or+YET30HpiP8Ar7agjXQFkYh2mBk7m83FPk6CBilTeb3y8yRjTwCWWGKJJZb4x6EB'
        'rDpjTkMHPWZwXgH43xJrgAoAUYFT9NNk0GJNg+xPXosn9gxTF8+lvDLu2UzDbuJZ3IjncO+9Dt9cPIsfvafJqyNem2tTWyVD8mh7p0qf2cRjbPCg'
        'A/YsqrnXbbRFq1p+Fu3Egy3ZTom38p6d5Be8FiOP/L7U9tRMPM7P0ZBd9sANHu1g2Pum2OuaiFdutWuCV7icvOH9BU95Lw9vQLzvGXsHyCPVJc9+'
        'VZLPjr3VWN/gjc8bPHe3gft9tuXSz7yDeLK+Fm88f+y1q9HjYK9bnZNeUWlnvGd+OoNS1BDsdVdej9jgL/JUD5+TXn8Mnn04skerlHfJgy/Z+sDn'
        'mWPwXsEtFIn3Fzzeqj3+mHiavXIjnkPacPBkHdXXROpbHEbPnEIWweNzXezkPItHrlXm4kXPXyH1+MDrb+E4zq9BPJOXc493LBL3Q49eCLkX3Gck'
        'v+xluG/+n4u3T3hlyefZe4jsTL0XlOl66C9XXk1eo5L3TcaPPZ6rIh5NmrcJL/QDPXr+nEDEo38s3olnHxJe6FeyNndkzPID8agSkh9+Es8db+Je'
        '6KcRr5eUKr5778bnHTx7kyHWyX7/XE/6PU2+NuWzvTA59TLp1TB4/P14ypM6PKqvf7/cDatZfsnv0X/iPf3Jr67Gg5f8ni+xxBJLLPEX8RsLCxDU'
    )),
    'denied': ('Plug the cable in again and tap Trust', (
        'eNrt1bGO00AQANBZUixVTEkRxb9AeYUT8yl8QqwrCALJe6K4kh9A9x2UY11BB38Ai/gBIxpLZzLszNprJ1mfxHGlp8o66+f1zO4YYI455phjjkeO'
        'HQCqzGg4LHio5crhT9L/v5QLRAqsckM3sabST4wFFp1nKIl4dsrL4l77tYAtqpY0UupuSzRo71nKvddQETyk995bOa+Me6YUz6ps8FAtjz3Geg8a'
        'YA9JRT0k78HF4NnOW3gPj9bXeTXFXvlLgT8rzp+sT0PwgH32wPaee4Jh75tir6li3ufCVlXIX/BWSecp73F5gvdds7eHJO7hLXtS35g3vG/n2esU'
        'Pub6gkt/Gofgyf5jLxl79WLwONhrFodpjwprbkOheBOwByvwXjPyWqKK7pynWriZ8Frxrojylm9xnhl78Ekv97yf/VzvvYBXsJ7IH5576Q6MG8OK'
        'vSwVz5LLbu9xOK8xkfpideJpDF7G921lP4vnXFQmeNH9Zyupx5A/bTcjzyTZucdPXk+cjxr7+sp5cF79pkuXrE8/686b33/By+/x/H4Wj1Ld1DtO'
        'vfbeE1fEZd9fRl7pvCri7VHOW/By/c5edp7vjueeu2guJ7wtSj/gtib9INcZd8So52YgXYuHvye8NYZ+Jf0J9HPD+Uuh90A8VwlZH30Qz/7YxL2n'
        '2PfT3hPD5JIl36vp9fC+vYcbTVRO9vsz723ck37vLr402b1exp0YBs/enXgauhne4+/Hv6yv+dXt/Zq74u5sfZPfowmvxPRRva1JHuj57/kw9NOX'
        'R71tN/rde1Pf8znmmGOOOf4n/gIYRf3W'
    )),
    'replug': ('Unlock the iPhone and plug the cable in again', (
        'eNrt1c1q3DAQB/AxhiqHYl97WOLXWKgbv5KWXlxaWIUt7C3pE7Sv0UMPWnLorXmDIuhhrwq9GOpanRnJ8kc2KaU5eiB4vWv/IkujvwGWWmqppZZ6'
        'upL4JxpX4UGl1hXQ5AD+PPysk1IJ6FI6FfxN9xuvWePR4dE84Gl3zV5XjTy9CZ6iW0956jjhCgnN1HNb9pRzAO3tBi500jqh8RdwuQDhPZV7T+2O'
        'YPLI6UpClwj+iB7AuRKWf+k9tWXPJOXg6SQzxZpGA+Q1VfTMVoJLhd7Rgyj2UpwQPO897bxHz9d7JslsNXidi569k3AtJh6NT+1SP9HfNvrHgeaP'
        'xycgek2Nnn7JXtUMnpFKBK9WOO7zfv6893VjDoc4f9Fb5bVEz/xiLzdJXF300lzweBrysmF9g6dvyOP1HXlr8lqbqp9HEHrkbcjj+9tL9mL/oddF'
        'j/uPvDx4Fr2tLmZerdHLvPd9l3ZumFr23Maom3i1gC17sILSoFepQs+9u33v3e7Js44GQy56LXuXzlWtcwl5KnpNCs/guZ7OX/CoGfT+08ST1Df3'
        'PdwA2EoVe9S16BU2PlNtBi+9oisGD6/Sh5kndO/ZwRv1X+3Xg+5Xyfs0fo8+eebA6zHMnzCvem/NRz3dH3LwQvG+oH1MntX9+hqaYfTsG+n/YfDM'
        'fuJZy/3MXusoD+55vp/Zc4VorKQrRV0H7/oI6/V8v/HnuefbifZb9Crxzrxmj/cbdqu8mnghD+TghYBcsXehOQ8A85TzoBIlJSJ6Pg8yqD9OvJBX'
        '7JUqlbCajO9cx7zyCSteKMm54vMqg/LLxAt5esLjvjnTfZ72HuczbnTOU/RWn4/GuXyW9w95Ie/veW99S6F39uFvXuq/HHtlfOt4D3Oq9/D9ccLj'
        'dZit7+h9NB9fcydG3on32z96mFNP6l2o/HHv0df9kG69lxEUvPn7fKmlllpqqf+tPyU1cN8='
    )),
    'allow': ('Allow CarPlay on the iPhone', (
        'eNrt1jFvnDAUAOCHPLhDFK8ZrONvMDjHX8rIkDaOIpWtrB2i5o90YMvW/gWiDB3rtEM8INz3bHN3BHON1CyVeMMJmcd3xn48AFhjjTXW+N9CM4Ci'
        'dS4DkABmfroAKwDaKzzmNLKBXfZxr1vyhhJPYMLEM2nPatZy712ix5Oew7lZx7znRPAu0OuzuTdcMyMKfzT1qp2naVQhNnrQMSDP8bnnbpjNC9go'
        'cA/B6yirF8E7ca7QrAOG5156rcvnq9fUrFLeu38MXk9ZfXng4Sjz83MO4BS9ipPX8YTHa6YK8nQdvcF7V3uP1o/59Ru9y9x7mUrsbs1kVYCU+iZ6'
        '5RmOKxs93HzaX+b3N3o6/wAXg+ygSHgNebhj1+TVDrSgcWWi1/GCVoBR/flArxOWLXgt+8TkRfCc1I2jRbfXP9Drar6BE5PT5IFRsnGOu5857phh'
        '1aJXTr2Ww1A/o2fv0ANbeg9vtdx5LeisSq9f9KDNNHnC4Ah6jrxc4K2rryUxE8+XJ3psk/Canfco29x7HxuhqupsS560ew+zsAo3o5eqvzbsB15S'
        'k3fuPWgE1Ys63XsxO3g0UKWfDz3xuvfR41TP6gvmUzFR9C7U8+j1C17t65k8rGdjvdejJypTjh71q5n3hNXKF583jPsHWZkn2l/XcAVVX97iVJUK'
        '/erQo/v+lvZiP6AmiP1g2z1h/Wnhva3qWagX52uZLu7A5cH7/jvthX5FHvYr2Rp8PjT33kZZHMV61sLu5+dK7+n6Oe2Ffkoe9tN31J/Lz3Xwtjaj'
        '7uX71cxjz7L3bT/Z7+ln7PfDXVi/obQ+fepBXL/s12u9Pr8K+3EemnW4XxlTRw/fH8c8+ufoGb71nlXR8/vxcn5L76O5t4/RO6yXf/Gq6B3W8+u8'
        'cLjkTSN6S+/zI18O5Rt/ieRv7In1626NNdZY42/xB4SB9M8='
    )),
    'setup': ('First setup of wired CarPlay, please wait', (
        'eNrt1r1u2zAQAOATNLBDEXbsYIiv4DGDW71KH0FBFhkRIgYZOuYN2hfpQCMP0DdoVfQBSqMLCwi+3p1+LFlKEQNZCugAm5Zsf9Ydj5QBllhiiSX+'
        'ryjpUZ2e1B68AfBI79pYxoJGSAAy+YCSFy6acA4juJjz6nLs4V3vWTRPeh7VvHdA8dzdR/Es3scJJB47T2UOHyNJb+TtRp6X5xr3YDz9eADxeHyc'
        '9Ti9UeSgxXOaDoI5eoqTqaPGa8bOo3p3Hqc3isvWCyl75Yn3LW6873QkXgYDb/cYhd2Mp6lUtXjo+/pxvu7BiMfj0PNUtsbj9Cb5GvJu13zg96P5'
        'CAodksfjyIs67xIuTubDKfGM4NV+1C8hqhuPxruBF+ISNHtm6mFsU6qfBh9/3VZ7p/UG4AGln9eQiZfBh3Z+M/BUsC9KPeXRhLubCqyGWv8iz6et'
        '170v88E9MvA+aWUbb1I/qmz1hzxFHoqXJGA/Y4Woe69GjGh9dJ7VqbJG+iVYNV0i+5/svTYm935dsGe8eOTsOo/Wb1c/q1bKmfn+4+q6H+xBYrhf'
        '8lUCLp16wKu3nY/4lareza8PxDK3rae5n/ONhmrb9XXjMbI6Xp8ktZX9YM5bg9QvGE3rrSrJ89SHckkZyPzCIWbvgLTerqTvVfCNt5t6oGR+D0bn'
        '4EN5qaCofo88S7l33nXjFdU1JDMen1DSfyZhr8iDgo1rrq+6ajyHhnIfeRt39bQHvD60eJucGuKN9bIfVJwc7adV/J69fn/OQb212T+927WWfDeF'
        'j2XFjzzaNnrPicdw0pRr1qtTFK8uh1509Fbd/YNOPsML6UHyDTeCnHiU7xmelF4X4vlt68lJTMVr56PPN6B4B4yn97fWO8aMZ2WtHOfjLM/DxON+'
        'PsM72R6O9zkJO/hSfz+HwYtn/GF4yUhf2DPLf7olllhiiXPiL6TNH9g='
    )),
}
PHONE_NOTE_OF = {'UNLOCK_PHONE': 'unlock', 'PAIRING_WAIT': 'trust', 'USER_DENIED': 'denied', 'UNLOCK_PHONE_TIMEOUT': 'replug',
                 'FIRST_SETUP': 'setup', 'SWITCH_W4': 'allow', 'PROBE_DONE': 'replug'}

def phone_note_wanted():
    try:
        f = open(PHONE_STATUS_PATH, 'r')
        try:
            word = (f.read(200).split() or [''])[0]
            age = time.time() - os.fstat(f.fileno()).st_mtime
        finally:
            f.close()
    except Exception:
        return ''
    if word == 'SWITCH_W4' and 0.0 <= age < 7.0:
        return ''           # the iPhone needs 1.5 - 5 s for the change when it asks nothing
    return PHONE_NOTE_OF.get(word, '')

# Live Right-Side Vertical Volume OSD (76x420 on right edge: completely clear of AA left dock & top bar!)
VOL_X, VOL_Y, VOL_W, VOL_H = 1192, 150, 76, 420
VOL_OSD_PATH = '/tmp/dh-vol-%s.osd' % MODE

def _bt_phone_connected():
    # -1 unknown, 0 no, 1 yes (last Bluetooth status event seen by the D-Bus watcher)
    try:
        f = open(BT_STATE_PATH, 'r')
        parts = f.read().split()
        f.close()
        return int(parts[6]) if len(parts) >= 7 else -1
    except Exception:
        return -1

_voice_lock = threading.Lock()
def voice_request(kind):
    # read by the D-Bus watcher. Always True: a failed write must not send 'c 5' again
    _voice_lock.acquire()
    try:
        now_r = _mono_time()
        if kind == 'drop':
            _mtrace['sos'] = _mono_time()
            state['voice_drop_ts'] = now_r
        elif 0.0 <= now_r - state['voice_drop_ts'] < 2.0:
            return True                 # the SOS screen came while this request was on its way
        state['voice_sq'] += 1
        if not _write_small(VOICE_REQ_PATH, '%d %s\n' % (state['voice_sq'], kind)):
            log('voice request (%s) could not be written' % kind)
    finally:
        _voice_lock.release()
    return True

def start_voice(writer, kind):
    # kind: 'key' = steering wheel voice key (the stock UI sees it too), 'back' = BACK held on the DIS (it does not)
    if not VOICE_BT:
        if MODE == 'aa':
            ok = writer.send('k 84 1\nk 84 0\n')
            what = 'AA KEYCODE_SEARCH(84)'
        else:
            ok = writer.send('c 5\n')
            what = 'c 5 (C_SIRI)'
        if ok:
            log('sent %s for voice (%s)' % (what, kind))
        return ok
    if _bt_phone_connected() == 0:
        log('voice (%s): no Bluetooth phone connected -> notice' % kind)
        return voice_request('note')
    if kind == 'back':
        with _vr_lock:
            state['vr_key_ts'] = time.time()        # the AppBtPhone window that comes now belongs to this press
            wake_main()
    if MODE == 'cp':
        if not writer.send('c 5\n'):
            return False
        log('sent c 5 (C_SIRI) for voice (%s)' % kind)
    log('voice (%s) -> stock Bluetooth voice recognition' % kind)
    return voice_request(kind)

def _load_navi_vol():
    try:
        f = open(NAVI_VOL_PATH, 'r')
        v = int(f.read().strip())
        f.close()
        if 0 <= v <= 30:
            return v
    except Exception:
        pass
    return 15

_init_nvol = _load_navi_vol()
if PILL_HIDDEN and _init_nvol < 15:
    _init_nvol = 15         # no bar to raise it with: never stay below 100% (a saved boost is kept)
state = {
    'ui_shown': False,
    'user_active': False,
    'btn_visible': False,
    'nvol_visible': False,
    'nbtn_visible': False,
    'nmenu_open': False,
    'nmenu_row': 0,         # 0=VOICE(0x02), 1=ALERT(0x70)
    'nmenu_v02': -1,
    'nmenu_v70': -1,
    'nmenu_synced': False,
    'nmenu_dirty': False,
    'nmenu_close_at': 0.0,
    'nmenu_s02': 0,
    'nmenu_s70': 0,
    'nmenu_sq': 0,
    'nmenu_rq': 0.0,
    'nmenu_state_reset': False,
    'trigger_activate': False,
    'trigger_deactivate': False,
    'deactivate_reason': '',
    'last_tap_ts': 0.0,
    'last_dis_input_ts': 0.0,
    'last_unhandled_key_ts': 0.0,
    'last_hw_key_ts': 0.0,      # uptime of the last hard key that is not a jog dial, BACK or voice key
    'last_stock_key_ts': 0.0,   # uptime of the last HOME or MAP key, also while the stock UI is on screen
    'dis_obs_ready': False,
    'running': True,
    'send_bt_audio': False,
    'send_vr_key': False,
    'send_vr_kind': 'key',
    'voice_drop_ts': -9.0,
    'voice_sq': 0,
    'send_wc_req_ui': False,
    'vr_key_ts': 0.0,
    'vr_pending_absorb': False,
    'vr_key_seen': False,       # steering VR key 59 was read from event1 at least once: AppVR windows never fire on their own
    'aa_navi_vol': _init_nvol,
    'aa_navi_prev': _init_nvol if _init_nvol > 0 else 15,
    'aa_navi_dirty': False,
    'aa_navi_sync_send': True,
}

_navi_lock = threading.Lock()
_vr_lock = threading.Lock()
_nmenu_lock = threading.Lock()

def _write_navivol_cmd_locked():
    tmp = NAVI_VOL_CMD_PATH + '.tmp'
    try:
        f = open(tmp, 'w')
        f.write('%d %d %d %d %d\n' % (
            state['nmenu_s02'], state['nmenu_v02'],
            state['nmenu_s70'], state['nmenu_v70'],
            state['nmenu_sq']))
        f.close()
        os.chmod(tmp, 0x1a4)
        os.rename(tmp, NAVI_VOL_CMD_PATH)
    except Exception:
        pass
NAVI_PAUSE_FILE = '/tmp/dh-navi-paused'
NAVI_THROTTLE_FILE = '/tmp/dh-navi-throttled'
# Proven from BIN/APPNAVI (0x807cc70..0x807ccbe): AppNavi installs a crash handler on SIGCONT (sig 18)
# that sends afw id=3225 (0xc99) to UIStateManagerDaemon and spawns a duplicate AppNavi!
# NEVER send SIGSTOP/SIGCONT to AppNavi. Instead, lower AppNavi threads to nice +10 (gives nice-0
# dh-h264dec >90% CFS share while keeping SCC 1Hz road data unstarved) and restore saved per-TID nice.
NAVI_NICE_BG = 10
NAVI_NICE_FG = 0
navi_state = {
    'paused_pid': 0, 'throttled_pids': [], 'orig_nice': {}, 'orig_aff': {}, 'pinned_dec': [], 'disabled': False, 'last': 0.0, 'hold': 0.0,
}

_libc_prio = None
_num_cpus = None
def _get_num_cpus():
    global _num_cpus
    if _num_cpus is None:
        n = 1
        try:
            n = int(os.sysconf('SC_NPROCESSORS_CONF'))
        except Exception:
            try:
                n = sum(1 for ln in open('/proc/cpuinfo', 'r') if ln.startswith('processor'))
            except Exception:
                n = 1
        _num_cpus = max(1, n)
    return _num_cpus

def _cpu_pin_enabled():
    if _get_num_cpus() < 2:
        return False
    for d in ('/rw_data/aahu/', '/rw_data/dhcp/', '/rw_data/dhwc/', '/navi/AA_INSTALL/', '/navi/CP_INSTALL/', '/navi/WC_INSTALL/'):
        if os.path.exists(d + 'disable-cpu-pin') or os.path.exists(d + 'disable-cpu-pin.txt'):
            return False
    return True

def _get_libc_prio():
    global _libc_prio
    if _libc_prio is None:
        try:
            _libc_prio = ctypes.CDLL('libc.so.6')
            _libc_prio.setpriority.argtypes = [ctypes.c_int, ctypes.c_uint, ctypes.c_int]
            _libc_prio.setpriority.restype = ctypes.c_int
            try:
                _libc_prio.sched_getaffinity.argtypes = [ctypes.c_int, ctypes.c_size_t, ctypes.c_void_p]
                _libc_prio.sched_getaffinity.restype = ctypes.c_int
                _libc_prio.sched_setaffinity.argtypes = [ctypes.c_int, ctypes.c_size_t, ctypes.c_void_p]
                _libc_prio.sched_setaffinity.restype = ctypes.c_int
            except Exception:
                pass
        except Exception:
            _libc_prio = False
    return _libc_prio

def _read_tid_nice(pid, tid):
    try:
        st = open('/proc/%d/task/%d/stat' % (pid, tid), 'r').read()
        parts = st.rsplit(') ', 1)[1].split()
        # field 19 (nice) is index 16 after ') '
        return int(parts[16])
    except Exception:
        return NAVI_NICE_FG

def _set_proc_affinity(pid, cpu_mask, save_orig=None, restore_map=None):
    libc = _get_libc_prio()
    if not libc or not hasattr(libc, 'sched_setaffinity'):
        return 0
    ok = 0
    tids = []
    try:
        for t in os.listdir('/proc/%d/task' % pid):
            if t.isdigit():
                tids.append(int(t))
    except Exception:
        tids = [pid]
    if not tids:
        tids = [pid]
    for tid in tids:
        try:
            if save_orig is not None and tid not in save_orig:
                obuf = ctypes.create_string_buffer(128)
                if libc.sched_getaffinity(tid, 128, obuf) == 0:
                    save_orig[tid] = obuf.raw
            if restore_map is not None and tid in restore_map:
                sbuf = ctypes.create_string_buffer(restore_map[tid], 128)
            else:
                sbuf = ctypes.create_string_buffer(128)
                # Write little-endian unsigned long mask into first 4/8 bytes of cpu_set_t
                ctypes.cast(sbuf, ctypes.POINTER(ctypes.c_ulong))[0] = ctypes.c_ulong(cpu_mask)
            if libc.sched_setaffinity(tid, 128, sbuf) == 0:
                ok += 1
        except Exception:
            pass
    return ok

def _set_proc_nice(pid, prio, save_orig=None, restore_map=None):
    libc = _get_libc_prio()
    if not libc:
        return 0
    ok = 0
    tids = []
    try:
        for t in os.listdir('/proc/%d/task' % pid):
            if t.isdigit():
                tids.append(int(t))
    except Exception:
        tids = [pid]
    if not tids:
        tids = [pid]
    for tid in tids:
        try:
            if save_orig is not None and tid not in save_orig:
                save_orig[tid] = _read_tid_nice(pid, tid)
            target = restore_map.get(tid, prio) if restore_map is not None else prio
            if libc.setpriority(0, tid, target) == 0:
                ok += 1
        except Exception:
            pass
    return ok

def _write_navi_throttled_file(pids):
    tmp = NAVI_THROTTLE_FILE + '.tmp'
    try:
        try: os.unlink(tmp)
        except Exception: pass
        f = open(tmp, 'w')
        f.write('%s %d\n' % (','.join(str(p) for p in pids), os.getpid()))
        f.close()
        os.rename(tmp, NAVI_THROTTLE_FILE)
    except Exception:
        pass

def _unlink_navi_throttled_file():
    for path in (NAVI_THROTTLE_FILE, NAVI_PAUSE_FILE):
        try:
            if os.path.exists(path):
                os.unlink(path)
        except Exception:
            pass

def _navi_managed():
    return navi_state['paused_pid'] > 0 or bool(navi_state['throttled_pids'])

# ---------- Read-Only In-Process CAN 0x0115 OEM Route Observer ----------
# Runs directly inside dh-ui.py in all 3 modes (aa/cp/wc), even when disable-hud is set or
# before phone nav starts. ZERO CAN TX, monotonic /proc/uptime timing, 600s red-light/jam cap,
# and aa-hud.py own-TX echo rejection via /tmp/dh-hud-tx-0115 (in-place 0666 file).
HUD_TX_0115_PATH = '/tmp/dh-hud-tx-0115'
OEM_NAVI_QUIET_CAP_S = 600.0
_oem_navi_lock = threading.Lock()
_oem_navi_state = {'active': False, 'last_active_mono': 0.0, 'idle08_cnt': 0}

def _oem_navi_priority_enabled():
    # User decision: the stock navi is not used during AA / CarPlay, so its route never takes CPU or HUD back.
    # An (empty) file enable-stock-navi-hud brings the old behaviour back (the same file is read by aa-hud.py).
    for d in ('/rw_data/aahu/', '/rw_data/dhcp/', '/rw_data/dhwc/', '/navi/AA_INSTALL/', '/navi/CP_INSTALL/', '/navi/WC_INSTALL/'):
        if os.path.exists(d + 'enable-stock-navi-hud') or os.path.exists(d + 'enable-stock-navi-hud.txt'):
            break
    else:
        return False
    for d in ('/rw_data/aahu/', '/rw_data/dhcp/', '/rw_data/dhwc/', '/navi/AA_INSTALL/', '/navi/CP_INSTALL/', '/navi/WC_INSTALL/'):
        if os.path.exists(d + 'disable-oem-navi-priority') or os.path.exists(d + 'disable-oem-navi-priority.txt'):
            return False
    return True

def _prepare_hud_tx_0115_file():
    # Ensure uid 500 (aa-hud.py) can always write in-place even if an earlier root-owned file existed.
    try:
        if os.getuid() == 0 and os.path.exists(HUD_TX_0115_PATH):
            st = os.stat(HUD_TX_0115_PATH)
            if st.st_uid != 500:
                try:
                    os.unlink(HUD_TX_0115_PATH)
                except Exception:
                    pass
        if not os.path.exists(HUD_TX_0115_PATH):
            open(HUD_TX_0115_PATH, 'a').close()
        if os.getuid() == 0:
            try:
                os.chown(HUD_TX_0115_PATH, 500, 500)
            except Exception:
                pass
        os.chmod(HUD_TX_0115_PATH, 0x1b6)
    except Exception:
        pass

def _is_own_hud_0115(data8, now_m):
    if len(data8) != 8:
        return False
    try:
        raw = open(HUD_TX_0115_PATH, 'r').read(512)
    except Exception:
        return False
    if not raw:
        return False
    hx = ''.join(['%02x' % ord(b) for b in data8])
    for ln in raw.splitlines():
        parts = ln.strip().split()
        if len(parts) < 2:
            continue
        if parts[1].lower() == hx:
            try:
                ts = float(parts[0])
            except Exception:
                continue
            if -0.5 <= (now_m - ts) <= 1.5:
                return True
    return False

def _process_oem_0115_frame(data8, now_m=None):
    if not data8:
        return False
    if now_m is None:
        now_m = _mono_time()
    if len(data8) == 8 and _is_own_hud_0115(data8, now_m):
        return False
    b0 = ord(data8[0])
    ev_msg = ''
    with _oem_navi_lock:
        if b0 not in (0x00, 0x08):
            was = _oem_navi_state['active']
            _oem_navi_state['active'] = True
            _oem_navi_state['last_active_mono'] = now_m
            _oem_navi_state['idle08_cnt'] = 0
            if not was:
                ev_msg = 'OEM route/search active on CAN 0x0115 (b0=0x%02x): %s' % (b0, _oem_navi_priority_enabled() and
                          'protecting AppNavi scheduling' or 'ignored, the phone has priority')
        elif b0 == 0x08:
            if _oem_navi_state['active'] and (now_m - _oem_navi_state['last_active_mono'] >= 5.0):
                _oem_navi_state['idle08_cnt'] += 1
                if _oem_navi_state['idle08_cnt'] >= 3:
                    _oem_navi_state['active'] = False
                    _oem_navi_state['idle08_cnt'] = 0
                    ev_msg = 'OEM route ended on CAN 0x0115 (0x08 x3)'
    if ev_msg:
        log(ev_msg)
    return bool(ev_msg)

def _is_oem_navi_active(now_m=None):
    if not _oem_navi_priority_enabled():
        return False
    if now_m is None:
        now_m = _mono_time()
    expired = False
    with _oem_navi_lock:
        if not _oem_navi_state['active']:
            return False
        if (now_m - _oem_navi_state['last_active_mono']) > OEM_NAVI_QUIET_CAP_S:
            _oem_navi_state['active'] = False
            _oem_navi_state['idle08_cnt'] = 0
            expired = True
        else:
            return True
    if expired:
        log('OEM route 600s quiet cap reached')
    return False

def _oem_navi_watch_loop():
    _prepare_hud_tx_0115_file()
    libc = None
    sfd = -1
    try:
        libc = ctypes.CDLL('libc.so.6')
        c_ss = ctypes.c_ssize_t if hasattr(ctypes, 'c_ssize_t') else ctypes.c_long
        libc.socket.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
        libc.socket.restype  = ctypes.c_int
        libc.ioctl.argtypes  = [ctypes.c_int, ctypes.c_ulong, ctypes.c_void_p]
        libc.ioctl.restype   = ctypes.c_int
        libc.setsockopt.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint]
        libc.setsockopt.restype  = ctypes.c_int
        libc.bind.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_uint]
        libc.bind.restype    = ctypes.c_int
        libc.recv.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.recv.restype    = c_ss
        libc.close.argtypes  = [ctypes.c_int]
        libc.close.restype   = ctypes.c_int

        sfd = libc.socket(29, 3, 1)  # PF_CAN, SOCK_RAW, CAN_RAW
        if sfd < 0:
            return
        ifreq = ctypes.create_string_buffer(struct.pack('16sI12x', b'can0', 0), 32)
        if libc.ioctl(sfd, 0x8933, ifreq) < 0:  # SIOCGIFINDEX
            return                      # closed once, below: a second close could hit the touch device
        ifindex = struct.unpack_from('I', ifreq.raw, 16)[0]
        # Kernel-filtered strictly to CAN ID 0x0115 (11-bit data frames only); ZERO TX ever!
        flt = ctypes.create_string_buffer(struct.pack('=II', 0x0115, 0xC00007FF), 8)
        libc.setsockopt(sfd, 101, 1, flt, 8)  # SOL_CAN_RAW, CAN_RAW_FILTER
        addr = ctypes.create_string_buffer(struct.pack('=HHiII', 29, 0, ifindex, 0, 0), 16)
        if libc.bind(sfd, addr, 16) < 0:
            return                      # closed once, below: a second close could hit the touch device
        fl = fcntl.fcntl(sfd, fcntl.F_GETFL)
        fcntl.fcntl(sfd, fcntl.F_SETFL, fl | os.O_NONBLOCK)
        rxbuf = ctypes.create_string_buffer(16)
        log('OEM route CAN 0x0115 read-only observer started (fd=%d)' % sfd)
        while state['running']:
            try:
                rl, _, _ = select.select([sfd], [], [], 0.5)
            except Exception:
                continue
            if not rl:
                continue
            while state['running']:
                n = libc.recv(sfd, rxbuf, 16, 0x40)  # MSG_DONTWAIT
                if n < 16:
                    break
                raw = rxbuf.raw
                cid, dlc = struct.unpack_from('=IB', raw, 0)
                if (cid & 0xE0000000) != 0 or (cid & 0x7FF) != 0x0115 or dlc < 1:
                    continue
                _process_oem_0115_frame(raw[8:8 + min(dlc, 8)])
    except Exception:
        pass
    finally:
        if sfd >= 0 and libc is not None:
            try:
                libc.close(sfd)
            except Exception:
                pass

def find_verified_pids(proc_name):
    pids = []
    try:
        for p in os.listdir('/proc'):
            if not p.isdigit():
                continue
            try:
                f = open('/proc/%s/cmdline' % p, 'r')
                argv0 = f.read().split('\0')[0]
                f.close()
                if argv0 == proc_name or argv0.endswith('/' + proc_name):
                    pids.append(int(p))
            except Exception:
                continue
    except Exception:
        pass
    pids.sort()
    return pids

def find_verified_pid(proc_name):
    pids = find_verified_pids(proc_name)
    return pids[0] if pids else 0

def _navi_pause_enabled():
    # Default ON (user-approved): throttling background AppNavi (nice +10 / CPU 0; zero SIGSTOP/SIGCONT)
    # frees Atom CPU & stops OEM map/voice contention while AA/CarPlay is on screen; restored on stock screen/camera.
    # Opt-out kill-switch: drop an empty 'disable-navi-pause' file in AA_INSTALL / CP_INSTALL (or /rw_data/*).
    for d in ('/rw_data/aahu/', '/rw_data/dhcp/', '/rw_data/dhwc/', '/navi/AA_INSTALL/', '/navi/CP_INSTALL/', '/navi/WC_INSTALL/'):
        if os.path.exists(d + 'disable-navi-pause') or os.path.exists(d + 'disable-navi-pause.txt'):
            return False
    return True

# The bus watcher touches this file whenever UIStateManagerDaemon asks any stock app to come to the front
# (afw event 2). AppNavi is woken right then, so a screen change (reverse camera too) never waits for a frozen app.
FRONT_REQ_PATH = '/tmp/dh-front-req-%s' % MODE
front_req = {'sig': None}
def check_front_request():
    try:
        st_f = os.stat(FRONT_REQ_PATH)
        sig = (st_f.st_ino, st_f.st_mtime, st_f.st_size)
    except Exception:
        sig = None
    if sig != front_req['sig']:
        front_req['sig'] = sig
        if sig is not None and (_navi_managed() or _quiet['on']):
            resume_appnavi('stock screen request')

def _write_navi_paused_file(navi_pid):
    tmp = NAVI_PAUSE_FILE + '.tmp'
    try:
        f = open(tmp, 'w')
        f.write('%d %d\n' % (navi_pid, os.getpid()))
        f.close()
        os.rename(tmp, NAVI_PAUSE_FILE)
    except Exception:
        pass

def _unlink_navi_paused_file():
    try:
        if os.path.exists(NAVI_PAUSE_FILE):
            os.unlink(NAVI_PAUSE_FILE)
    except Exception:
        pass

# A frozen AppNavi can no longer take its own turn arrow off the HUD: send the stock OFF frames once, with the CAN code
# of aa-hud.py (own process, because that module is written to run alone). A running aa-hud.py re-asserts its arrow at once.
HUD_OFF_CODE = '''import sys
g = {'__name__': 'hud_off'}
exec(compile(open(sys.argv[1]).read(), 'aa-hud.py', 'exec'), g)
if not g['hud_disabled']():
    c = g['CanRawSocket']('can0')
    c.send_frame(0x0115, g['OFF_0115'])
    c.send_frame(0x0123, g['OFF_0123'])
    c.close()
'''
def clear_stock_hud():
    try:
        for d in ('/rw_data/aahu', '/rw_data/dhcp', '/rw_data/dhwc'):
            hp = d + '/aa-hud.py'
            if not os.path.exists(hp):
                continue
            if MODE == 'cp' and (os.path.exists('/rw_data/dhcp/disable-hud') or os.path.exists('/navi/CP_INSTALL/disable-hud')):
                return
            if MODE == 'wc' and (os.path.exists('/rw_data/dhwc/disable-hud') or os.path.exists('/navi/WC_INSTALL/disable-hud')):
                return
            dn = open(os.devnull, 'r+')
            pr = subprocess.Popen([sys.executable or '/usr/bin/python', '-c', HUD_OFF_CODE, hp],
                                  stdin=dn, stdout=dn, stderr=dn, close_fds=True,
                                  env=dict(os.environ, AAHU_HUD_LOG=os.devnull, AAHU_HUD_MODE=MODE))
            dn.close()
            t = threading.Thread(target=pr.wait)
            t.setDaemon(True)
            t.start()
            return
    except Exception:
        log('stock HUD clear failed: %s' % sys.exc_info()[1])

_quiet = {'proc': None, 'on': False, 'retry': 0.0, 'hidden': 0.0}
if MODE == 'cp':
    HUD_OFF_FILES = [
        '/rw_data/dhcp/disable-hud', '/navi/CP_INSTALL/disable-hud',
        '/rw_data/dhcp/disable-hud-speed-hide', '/navi/CP_INSTALL/disable-hud-speed-hide',
    ]
elif MODE == 'wc':
    HUD_OFF_FILES = [
        '/rw_data/dhwc/disable-hud', '/navi/WC_INSTALL/disable-hud',
        '/rw_data/dhwc/disable-hud-speed-hide', '/navi/WC_INSTALL/disable-hud-speed-hide',
    ]
else:
    HUD_OFF_FILES = [
        '/rw_data/aahu/disable-hud', '/navi/AA_INSTALL/disable-hud',
        '/rw_data/aahu/disable-hud-speed-hide', '/navi/AA_INSTALL/disable-hud-speed-hide',
    ]

def _own_hud_py():
    if MODE == 'cp':
        dirs = ('dhcp', 'aahu', 'dhwc')
    elif MODE == 'wc':
        dirs = ('dhwc', 'dhcp', 'aahu')
    else:
        dirs = ('aahu', 'dhcp', 'dhwc')
    for p in HUD_OFF_FILES:
        if os.path.exists(p):
            return None
    for d in dirs:
        if os.path.exists('/rw_data/%s/aa-hud.py' % d):
            return '/rw_data/%s/aa-hud.py' % d
    return None

def start_hud_quiet():
    # started with dh-ui (not at the first show) so that it already knows the icon that is on the HUD
    _quiet['retry'] = time.time() + 30.0
    hp = _own_hud_py()
    if not hp:
        return
    try:
        dn = open(os.devnull, 'w')
        env = dict(os.environ)
        env['AAHU_HUD_LOG'] = os.devnull
        env['AAHU_HUD_MODE'] = MODE
        _quiet['proc'] = subprocess.Popen([sys.executable or '/usr/bin/python', os.path.abspath(sys.argv[0]), '--hud-quiet', hp, LOG_PATH] + HUD_OFF_FILES,
                                          stdin=subprocess.PIPE, stdout=dn, stderr=dn, close_fds=True, env=env)
        dn.close()
    except Exception:
        log('HUD icon filter start failed: %s' % sys.exc_info()[1])

_quiet_lock = threading.Lock()
def hud_quiet(on):
    # touch thread (keys) and main loop both come here; 'hold' is checked under the lock, so a late 'on' cannot win
    _quiet_lock.acquire()
    try:
        _hud_quiet_locked(on)
    finally:
        _quiet_lock.release()

def _hud_quiet_locked(on):
    if on and time.time() < navi_state['hold']:
        return                  # the user has just gone to a stock screen
    pr = _quiet['proc']
    if pr is not None and pr.poll() is not None:
        pr = _quiet['proc'] = None
        _quiet['on'] = False
    if on and pr is None and time.time() >= _quiet['retry']:
        start_hud_quiet()
        pr = _quiet['proc']
    if pr is None or _quiet['on'] == on:
        return
    try:
        pr.stdin.write(on and 'on\n' or 'off\n')
        pr.stdin.flush()
        _quiet['on'] = on
    except Exception:
        pass

def check_not_shown():
    # Backstop for every path that takes the picture away without resume_appnavi() (e.g. the stock media screen path)
    if state['ui_shown'] or not (_quiet['on'] or _navi_managed()):
        _quiet['hidden'] = 0.0
        return
    now = time.time()
    if _quiet['hidden'] <= 0.0 or now < _quiet['hidden']:
        _quiet['hidden'] = now
    elif now - _quiet['hidden'] >= 4.0:         # longer than the 3 s decoder-recovery grace
        _quiet['hidden'] = 0.0
        resume_appnavi('projection not shown')

def stop_hud_quiet():
    pr = _quiet['proc']
    _quiet['proc'] = None
    if pr is None:
        return
    try:
        pr.stdin.close()        # EOF: puts the stock icon back and exits
        for _ in range(20):
            if pr.poll() is not None:
                return
            time.sleep(0.05)
        pr.kill()
        pr.wait()
    except Exception:
        pass

def resume_appnavi(reason):
    with _navi_lock:
        tpids = list(navi_state['throttled_pids'])
        ppid = navi_state['paused_pid']
        if ppid > 0 and ppid not in tpids:
            tpids.append(ppid)
        orig_map = dict(navi_state['orig_nice'])
        orig_aff = dict(navi_state['orig_aff'])
        pdec = list(navi_state['pinned_dec'])
        navi_state['paused_pid'] = 0
        navi_state['throttled_pids'] = []
        navi_state['orig_nice'] = {}
        navi_state['orig_aff'] = {}
        navi_state['pinned_dec'] = []
        navi_state['hold'] = time.time() + 5.0
    hud_quiet(False)
    all_mask = (1 << min(_get_num_cpus(), 31)) - 1
    for dp in pdec:
        _set_proc_affinity(dp, all_mask)
    if tpids:
        total_ok = 0
        aff_ok = 0
        for p in tpids:
            total_ok += _set_proc_nice(p, NAVI_NICE_FG, restore_map=orig_map)
            if orig_aff or _cpu_pin_enabled():
                aff_ok += _set_proc_affinity(p, all_mask, restore_map=orig_aff)
        _unlink_navi_throttled_file()
        log('AppNavi priority restored (nice=%d pids=%s threads=%d aff=%d reason=%s)' % (
            NAVI_NICE_FG, tpids, total_ok, aff_ok, reason))

def recover_stale_appnavi_nice():
    # Crash recovery: if a previous dh-ui died while throttling AppNavi, restore nice 0 + all-CPU affinity
    if not os.path.exists(NAVI_THROTTLE_FILE):
        return
    all_mask = (1 << min(_get_num_cpus(), 31)) - 1
    pids = find_verified_pids('AppNavi')
    for p in pids:
        _set_proc_nice(p, NAVI_NICE_FG)
        _set_proc_affinity(p, all_mask)
    _unlink_navi_throttled_file()

def _pin_decoder_cpu0():
    if not _cpu_pin_enabled():
        return 0
    dpids = find_verified_pids('dh-h264dec')
    with _navi_lock:
        if navi_state['disabled'] or time.time() < navi_state['hold']:
            return 0
        if dpids and dpids == navi_state['pinned_dec']:
            return 0
    ok = 0
    for dp in dpids:
        ok += _set_proc_affinity(dp, 0x1)
    if dpids and ok > 0:
        unpin = False
        with _navi_lock:
            if navi_state['disabled'] or time.time() < navi_state['hold']:
                unpin = True
            else:
                navi_state['pinned_dec'] = list(dpids)
        if unpin:
            all_mask = (1 << min(_get_num_cpus(), 31)) - 1
            for dp in dpids:
                _set_proc_affinity(dp, all_mask)
            return 0
    return ok

def pause_appnavi():
    if _is_oem_navi_active():
        if _navi_managed() or _quiet['on']:
            resume_appnavi('OEM route active')
        return
    hud_quiet(True)
    if not _navi_pause_enabled():
        return
    now = time.time()
    with _navi_lock:
        if navi_state['disabled'] or now < navi_state['hold']:
            return
        if 0.0 <= now - navi_state['last'] < 5.0:
            return
        navi_state['last'] = now
    # Always keep any newly-spawned dh-h264dec pinned to CPU 0 alongside throttled AppNavi
    dec_aff = _pin_decoder_cpu0()
    pids = find_verified_pids('AppNavi')
    if not pids:
        return
    with _navi_lock:
        if navi_state['disabled'] or time.time() < navi_state['hold']:
            return
        already = (navi_state['throttled_pids'] == pids)
        orig_map = dict(navi_state['orig_nice'])
        orig_aff = dict(navi_state['orig_aff'])
    if already:
        return
    pin_on = _cpu_pin_enabled()
    total_ok = 0
    aff_ok = 0
    for p in pids:
        total_ok += _set_proc_nice(p, NAVI_NICE_BG, save_orig=orig_map)
        if pin_on:
            aff_ok += _set_proc_affinity(p, 0x1, save_orig=orig_aff)
    if total_ok <= 0:
        return
    with _navi_lock:
        if navi_state['disabled'] or time.time() < navi_state['hold']:
            all_mask = (1 << min(_get_num_cpus(), 31)) - 1
            for p in pids:
                _set_proc_nice(p, NAVI_NICE_FG, restore_map=orig_map)
                if pin_on:
                    _set_proc_affinity(p, all_mask, restore_map=orig_aff)
            return
        first_time = not navi_state['throttled_pids']
        navi_state['paused_pid'] = pids[0]
        navi_state['throttled_pids'] = list(pids)
        navi_state['orig_nice'] = orig_map
        navi_state['orig_aff'] = orig_aff
    _write_navi_throttled_file(pids)
    if first_time:
        log('AppNavi throttled (nice=%d pids=%s threads=%d cpu0=%d dec_cpu0=%d, zero SIGSTOP)' % (
            NAVI_NICE_BG, pids, total_ok, aff_ok, dec_aff))
        clear_stock_hud()

recover_stale_appnavi_nice()

# Nonblocking self-pipe wakes touch_loop in <1ms on AppCamera/visibility changes (eliminates 100ms grab lag!)
_wake_r, _wake_w = -1, -1
try:
    _wake_r, _wake_w = os.pipe()
    for _wfd in (_wake_r, _wake_w):
        _fl = fcntl.fcntl(_wfd, fcntl.F_GETFL)
        fcntl.fcntl(_wfd, fcntl.F_SETFL, _fl | os.O_NONBLOCK)
except Exception:
    _wake_r, _wake_w = -1, -1

try:
    _mwake_r, _mwake_w = os.pipe()
    for _fd in (_mwake_r, _mwake_w):
        fcntl.fcntl(_fd, fcntl.F_SETFL, fcntl.fcntl(_fd, fcntl.F_GETFL) | os.O_NONBLOCK)
        fcntl.fcntl(_fd, fcntl.F_SETFD, fcntl.fcntl(_fd, fcntl.F_GETFD) | 1)
except Exception:
    _mwake_r, _mwake_w = -1, -1

def wake_main():
    # a voice key must reach the window loop before the stock UI draws its first screen
    if _mwake_w >= 0:
        try:
            os.write(_mwake_w, b'w')
        except Exception:
            pass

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
        _write_small('/tmp/dh-ui-shown-' + MODE, '%d\n' % (1 if val else 0))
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

# How does the stock system open the car microphone during a Bluetooth call or voice recognition?
# MeeGo 1.2's 2.6.37 kernel omits owner_pid/verbose status in /proc/asound, so scan /proc/[0-9]*/fd/* symlinks
# for /dev/snd/pcmC*D*c (proven by _alsa_snap & pcm_owner_scan), then enrich with hw_params + amixer snapshot!
# Reads /proc only (plus read-only amixer cget): nothing is opened, nothing is recorded.
def mic_watch_scan(root='/proc/asound', proc='/proc'):
    res = {}
    try:
        pids = [p for p in os.listdir(proc) if p.isdigit()]
    except Exception:
        return res
    for pid in pids:
        fddir = '%s/%s/fd' % (proc, pid)
        try:
            fns = os.listdir(fddir)
        except Exception:
            continue
        for fn in fns:
            try:
                tgt = os.readlink('%s/%s' % (fddir, fn))
            except Exception:
                continue
            if not (tgt.startswith('/dev/snd/pcmC') and tgt.endswith('c')):
                continue
            who = '?'
            try:
                f = open('%s/%s/cmdline' % (proc, pid)); who = f.read().split('\0')[0] or '?'; f.close()
            except Exception:
                pass
            if who == '?':
                who = _read_short('%s/%s/comm' % (proc, pid)).strip() or '?'
            hw_list = []
            m = re.match(r'^/dev/snd/pcmC(\d+)D(\d+)c$', tgt)
            if m:
                cnum, dnum = m.group(1), m.group(2)
                base = '%s/card%s/pcm%sc' % (root, cnum, dnum)
                try:
                    for sub in sorted(os.listdir(base)):
                        if not sub.startswith('sub'):
                            continue
                        ht = _read_short('%s/%s/hw_params' % (base, sub))
                        if ht and (not ht.startswith('closed')):
                            hw_list.append('%s:%s' % (sub, ' '.join(ht.split())[:100]))
                except Exception:
                    pass
            hw = ','.join(hw_list)
            key = '%s@%s' % (tgt, pid)
            res[key] = '%s pid=%s %s' % (who, pid, hw or '(hw_params n/a)')
    return res

def _format_amixer_contents(out):
    items, cur_id, cur_name = [], '', ''
    for raw in out.splitlines():
        ln = raw.strip()
        if ln.startswith('numid='):
            cur_id = ln.split(',', 1)[0].split('=', 1)[1]
            m = re.search(r"name='([^']*)'", ln)
            cur_name = m.group(1) if m else ''
        elif ln.startswith(': values='):
            val = ln[len(': values='):].strip()
            items.append('%s(%s)=%s' % (cur_id, cur_name, val))
    return items

# --- microphone trace (enable-mic-trace): which car input carries the voice?
# Passive part: what changes in the sound system when the Android Auto mic icon or Bluetooth voice recognition starts.
# Level part: only during Bluetooth voice recognition, never in a call or SOS, never while another program records or
# plays on card 1. Only loudness numbers are logged, no sound is kept. Nothing is switched: no mixer, GPIO or MICOM write.
MIC_MARK_PATH = '/tmp/dh-mic-open'               # touched by aa-mic.sh each time the phone opens the mic
MIC_TRACE_LOG = os.path.join(os.path.dirname(LOG_PATH) or '/tmp', 'mic-diag.log')
_mtrace = {'bytes': 0, 'sos': -99.0}

def mic_trace_enabled():
    for d in (os.environ.get('DH_TEST_NAVI', '/navi'), '/rw_data'):
        for n in ('enable-mic-trace', 'enable-mic-trace.txt'):
            if os.path.exists(os.path.join(d, n)):
                return True
    return False

def mtrace(msg):
    if _mtrace['bytes'] > 40000:
        return
    ln = '[%.2f] [mic-trace %s] %s\n' % (time.time(), MODE, msg)
    _mtrace['bytes'] += len(ln)
    try:
        f = open(MIC_TRACE_LOG, 'a')
        f.write(ln)
        f.close()
    except Exception:
        pass

def _snd_users(prefix, skip_pid=0):
    res = {}
    for p in os.listdir('/proc'):
        if not p.isdigit() or int(p) == skip_pid:
            continue
        try:
            fns = os.listdir('/proc/%s/fd' % p)
        except Exception:
            continue
        for fn in fns:
            try:
                tgt = os.readlink('/proc/%s/fd/%s' % (p, fn))
            except Exception:
                continue
            if tgt.startswith(prefix):
                res['%s %s' % (tgt[9:], _read_short('/proc/%s/comm' % p).strip() or '?')] = 'open'
    return res

def _mic_snapshot():
    snap = {}
    for card in ('0', '1', '2'):
        if card == '0' or os.path.isdir('/proc/asound/card' + card):
            for it in _format_amixer_contents(_run_bounded(['amixer', '-c', card, 'contents'], 0.8)):
                k, v = it.split('=', 1)
                snap['mixer%s %s' % (card, k)] = v
    for sub in glob.glob('/proc/asound/card*/pcm*/sub*'):
        hw = ' '.join(_read_short(sub + '/hw_params').split())
        if hw and hw != 'closed':
            m = re.search(r'state: *(\S+)', _read_short(sub + '/status'))
            snap['pcm ' + sub[13:]] = '%s %s' % (m and m.group(1) or '?', hw[:120])
    snap.update(_snd_users('/dev/snd/pcm'))
    try:
        f = open('/sys/kernel/debug/gpio', 'r')
        try:
            for ln in f.read(16384).splitlines():
                m = re.match(r'\s*(gpio-\d+)\s*(.*)', ln)
                if m:
                    snap[m.group(1)] = ' '.join(m.group(2).split())
        finally:
            f.close()
    except Exception:
        pass
    return snap

def _mic_diff(tag, base, cur):
    out = []
    for k in sorted(set(base) | set(cur)):
        if base.get(k) != cur.get(k):
            out.append('%s: %s -> %s' % (k, base.get(k, '-'), cur.get(k, '-')))
    mtrace('%s: %s' % (tag, ' ; '.join(out[:40]) or 'nothing changed'))

def _mic_level(dev, secs, stop):
    """Loudness of one capture device, or why there is none."""
    dn = open('/dev/null', 'r+')
    try:
        p = subprocess.Popen(['arecord', '-q', '-D', dev, '-f', 'S16_LE', '-r', '16000', '-c', '2', '-t', 'raw'],
                             stdin=dn, stdout=subprocess.PIPE, stderr=dn, close_fds=True)
    except Exception:
        return 'no arecord'
    finally:
        dn.close()
    buf, t0, t_chk, why = [], _mono_time(), _mono_time(), ''
    try:
        while _mono_time() - t0 < secs:
            if stop():
                why = ' stopped'
                break
            if dev.startswith('plughw:1') and _mono_time() - t_chk >= 0.4:
                t_chk = _mono_time()
                if [1 for k in _snd_users('/dev/snd/pcmC1', p.pid) if not k.endswith(' arecord')]:
                    why = ' stopped: card 1 wanted by another program'
                    break
            if select.select([p.stdout], [], [], 0.05)[0]:
                b = os.read(p.stdout.fileno(), 8192)
                if not b:
                    break
                buf.append(b)
    except Exception:
        why = ' error'
    for act in (p.terminate, p.kill):
        try:
            if p.poll() is None:
                act()
                end = _mono_time() + 0.15
                while p.poll() is None and _mono_time() < end:
                    time.sleep(0.01)
        except Exception:
            pass
    try:
        p.stdout.close()
    except Exception:
        pass
    d = ''.join(buf)
    d = d[:len(d) // 4 * 4]
    if not d:
        return 'no data%s rc=%s' % (why, p.returncode)
    a = struct.unpack('<%dh' % (len(d) // 2), d)
    res = []
    for ch in (a[0::2], a[1::2]):
        mid = sum(ch) / len(ch)
        res.append('peak=%d mean=%d' % (max(max(ch) - mid, mid - min(ch)), sum([abs(x - mid) for x in ch]) / len(ch)))
    return 'L(%s) R(%s) %dms%s' % (res[0], res[1], len(d) / 64, why)

def _mic_mark():
    try:
        return os.stat(MIC_MARK_PATH).st_mtime
    except Exception:
        return 0.0

def mic_trace_loop():
    if not mic_trace_enabled():
        return
    time.sleep(float(os.environ.get('DH_MIC_TRACE_WAIT', '20')))
    base = _mic_snapshot()
    mtrace('start, base: ' + ' ; '.join(['%s=%s' % (k, base[k]) for k in sorted(base)])[:6000])
    others = ['plughw:1,0,0', 'plughw:1,0,1', 'plughw:1,0,2', 'plughw:1,0,4', 'plughw:1,0,5', 'plughw:0,0', 'plughw:0,1']
    mark, was_vr, n = _mic_mark(), False, 0
    while state['running'] and n < 12 and _mtrace['bytes'] < 40000:
        time.sleep(0.25)
        b = _read_short(BT_STATE_PATH).split()
        vr = len(b) >= 6 and b[1] == '1' and b[2] == '0' and b[5] == '1'
        mk = _mic_mark()
        icon = mk != mark
        if not icon and not (vr and not was_vr):
            was_vr = vr
            continue
        mark, was_vr, n = mk, vr, n + 1
        t0 = _mono_time()
        what = icon and 'ICON' or 'BTVOICE'
        mtrace('%s #%d begins (bluetooth voice=%d, phone mic request=%d)' % (what, n, vr, icon))
        _mic_diff('%s +%.1fs' % (what, _mono_time() - t0), base, _mic_snapshot())
        def over():
            s = _read_short(BT_STATE_PATH).split()
            return not (len(s) >= 6 and s[1] == '1' and s[2] == '0') or _mic_mark() != mark or _mtrace['sos'] >= t0
        if vr and not icon:
            time.sleep(1.0)                     # the assistant's start tone is over, the user speaks
            r = (n - 1) * 3 % len(others)       # the first sessions together reach every input, 1,0,3 is in each of them
            for dev in ['plughw:1,0,3'] + (others[r:] + others[:r]) + ['plughw:1,0,3']:
                if over():
                    break
                busy = _snd_users(dev.startswith('plughw:1') and '/dev/snd/pcmC1' or '/dev/snd/pcmC0D%sc' % dev[-1])
                if busy:
                    mtrace('%s level %s: in use by %s' % (what, dev, ', '.join(sorted(busy))))
                    continue
                at = _mono_time() - t0
                mtrace('%s level %s at +%.1fs: %s' % (what, dev, at, _mic_level(dev, 0.8, over)))
        else:
            time.sleep(1.5)
        _mic_diff('%s +%.1fs' % (what, _mono_time() - t0), base, _mic_snapshot())
        while state['running'] and not over() and _mono_time() - t0 < 20.0:
            time.sleep(0.25)
# --- end of microphone trace

def _is_own_capture(info):
    who = (info or '').split(' ', 1)[0]
    return os.path.basename(who) in ('arecord', 'aa-mic.sh', 'cp-mic.sh')

def mic_watch_loop():
    last, lines, own_lines, mix_dumps = {}, 0, 0, 0
    while state['running'] and lines < 200:
        cur = mic_watch_scan()
        stock_opened = False
        for k in cur:
            if last.get(k) != cur[k]:
                if _is_own_capture(cur[k]):
                    if own_lines < 24:
                        diag('capture OPEN(own) %s by %s' % (k, cur[k]))
                        own_lines += 1
                else:
                    diag('capture OPEN %s by %s' % (k, cur[k]))
                    lines += 1
                    stock_opened = True
        for k in last:
            if k not in cur:
                if _is_own_capture(last[k]):
                    if own_lines < 24:
                        diag('capture closed(own) %s' % k)
                        own_lines += 1
                else:
                    diag('capture closed %s' % k)
                    lines += 1
        if stock_opened and mix_dumps < 6:
            mix_dumps += 1
            for card in ('0', '1'):
                out = _run_bounded(['amixer', '-c', card, 'contents'], 0.8)
                if out:
                    items = _format_amixer_contents(out)
                    for i in range(0, len(items), 6):
                        diag('capture-open amixer -c %s [%d]: %s' % (card, i, ' ; '.join(items[i:i + 6])))
                        lines += 1
        last = cur
        time.sleep(5.0)

BUS_DIAG_PATH = os.path.join(os.path.dirname(LOG_PATH) or '/tmp', 'bus-diag.log')
def open_bus_diag():
    # Created (and rotated at 256 KB) by root here, appended to by the uid 500 watcher
    try:
        if os.path.exists(BUS_DIAG_PATH) and os.path.getsize(BUS_DIAG_PATH) > 262144:
            os.rename(BUS_DIAG_PATH, BUS_DIAG_PATH + '.old')
        f = open(BUS_DIAG_PATH, 'a')
        f.write('=== v7.10 %s start %s ===\n' % (MODE, time.strftime('%Y-%m-%d %H:%M:%S')))
        f.close()
        os.chmod(BUS_DIAG_PATH, 0x1b6)
    except Exception:
        pass

def diag(msg):
    try:
        f = open(BUS_DIAG_PATH, 'a')
        f.write('[ui %.2f] %s\n' % (time.time(), msg))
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
_DMESG_STAMP = re.compile(r'^(?:<\d+>)?\[\s*\d+\.\d+\]\s*')
_DMESG_USB_KEYS = ('usb ', 'ehci', 'ohci', 'hub ', 'over-current', '18d1', '04e8', '05ac', 'idvendor=1314', '1314:')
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
        ovl_n = 0
        clean = []
        for ln in lines:
            if 'Overlay2 Check failed' in ln:
                ovl_n += 1
            else:
                clean.append(ln)
        # Match the message only: a time stamp like [ 1008.513148] must never pass for the 1314 dongle
        hit = [ln for ln in clean if any(k in _DMESG_STAMP.sub('', ln).lower() for k in _DMESG_USB_KEYS)]
        tail = hit[-12:] if hit else clean[-8:]
        if ovl_n:
            log('dmesg(%s): (Overlay2 Check failed suppressed=%d)' % (tag, ovl_n))
        for ln in tail:
            log('dmesg(%s): %s' % (tag, ln))
    except Exception:
        pass

# ---------- ALSA snapshot: who holds plughw:0,0, and is Line-Out on? ----------
# One compact line per show / hide / USB drop, so that a silent drive can be explained afterwards. Read-only (NEVER
# changes the mixer), and on its own daemon thread: the main loop (AppCamera!) never waits for /proc or amixer.
_snap_lock = threading.Lock()
_snap = {'tag': '', 'run': False, 'last': 0.0}

def _read_short(path):
    try:
        f = open(path, 'r')
        try:
            return f.read(1024)
        finally:
            f.close()
    except Exception:
        return ''

def _run_bounded(argv, limit_s):
    # stdout of a short helper ('' on failure), killed after limit_s even if the clock jumps
    try:
        dn = open('/dev/null', 'r+')
        try:
            p = subprocess.Popen(argv, stdin=dn, stdout=subprocess.PIPE, stderr=dn, close_fds=True)
        finally:
            dn.close()
        end = time.time() + limit_s
        while p.poll() is None and 0.0 <= end - time.time() <= limit_s:
            time.sleep(0.02)
        if p.poll() is None:
            p.kill()
        out = p.stdout.read()
        p.stdout.close()
        p.wait()
        return out if isinstance(out, str) else out.decode('ascii', 'ignore')
    except Exception:
        return ''

def _alsa_snap(tag):
    st = _read_short('/proc/asound/card0/pcm0p/sub0/status')
    m = re.search(r'state:\s*(\S+)', st)
    pcm = m.group(1) if m else (st.strip()[:16] or '?')     # plain 'closed' when nobody has it open
    owner = '-'
    m = re.search(r'owner_pid\s*:\s*(\d+)', st)
    if m:
        owner = '%s(%s)' % (_read_short('/proc/%s/comm' % m.group(1)).strip() or '?', m.group(1))
    else:
        # MeeGo 1.2 kernel may omit verbose ALSA procfs; scan /proc/*/fd for /dev/snd/pcmC0D0p
        holders = []
        try:
            for p in os.listdir('/proc'):
                if not p.isdigit():
                    continue
                fddir = '/proc/%s/fd' % p
                try:
                    fns = os.listdir(fddir)
                except Exception:
                    continue
                for fn in fns:
                    try:
                        tgt = os.readlink('%s/%s' % (fddir, fn))
                    except Exception:
                        continue
                    if tgt == '/dev/snd/pcmC0D0p':
                        nm = _read_short('/proc/%s/comm' % p).strip() or '?'
                        holders.append('%s(%s)' % (nm, p))
                        break
        except Exception:
            pass
        if holders:
            owner = ','.join(holders[:4])
            if pcm == '?':
                pcm = 'OPEN'
        elif pcm == '?':
            pcm = 'closed'
    m = re.search(r':\s*values=(\S+)', _run_bounded(['amixer', '-c', '0', 'cget', 'numid=3'], 0.6))
    log('alsa(%s): pcm0p=%s owner=%s Line-Out=%s' % (tag, pcm, owner, m.group(1) if m else '?'))

def _snap_worker():
    while True:
        # 0.3s: let the main loop finish the switch first. Snapshots stay >= 2s apart, the newest event wins.
        time.sleep(min(2.0, max(0.3, 2.0 - (time.time() - _snap['last']))))
        with _snap_lock:
            tag = _snap['tag']
            _snap['tag'] = ''
        _snap['last'] = time.time()
        try:
            _alsa_snap(tag)
        except Exception:
            pass
        with _snap_lock:
            if not _snap['tag']:
                _snap['run'] = False
                return

def log_alsa_snap(tag):
    with _snap_lock:
        _snap['tag'] = tag
        if _snap['run']:
            return
        _snap['run'] = True
    try:
        t = threading.Thread(target=_snap_worker)
        t.daemon = True
        t.start()
    except Exception:
        _snap['run'] = False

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
            elif MODE == 'wc':
                if vid == '05ac':
                    pf = os.path.join(d, 'idProduct')
                    f2 = open(pf, 'r')
                    pid = f2.read().strip().lower()
                    f2.close()
                    try:
                        pnum = int(pid, 16)
                    except Exception:
                        pnum = 0
                    if 0x1290 <= pnum <= 0x12af:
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
    # Never fatal (windows come and go), but set_dis_xgrab() needs to know if its request failed
    try:
        if e:
            xerr_state['code'] = int(XErrorEvent.from_address(e).error_code)
    except Exception:
        pass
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
libx.XSetBackground.argtypes = [c_void_p, c_void_p, c_ulong]
libx.XCreateBitmapFromData.restype = c_ulong
libx.XCreateBitmapFromData.argtypes = [c_void_p, c_ulong, c_char_p, c_uint, c_uint]
libx.XCopyPlane.argtypes = [c_void_p, c_ulong, c_ulong, c_void_p, c_int, c_int, c_uint, c_uint, c_int, c_int, c_ulong]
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
    'cp': (
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000025677764200000000000000000000000000'
        '0000000000000000005aefffffffffea510000000000000000000000'
        '00000000000000018efffffffffffffffe8100000000000000000000'
        '000000000000007efffffffffffffffffffe70000000000000000000'
        '0000000000002cfffffffffffffffffffffffd300000000000000000'
        '000000000005efffffffffffffffffffffffffe50000000000000000'
        '00000000007fffffffffffca989adfffffffffff5000000000000000'
        '0000000006fffffffffb61000000015bffffffffc000000000000000'
        '000000004ffffffffc300000000000003bffffffe000000000000000'
        '00000001dfffffff7000000000000000006fffffa000000000000000'
        '0000000bffffffe300000000000000000003effc1000000000000000'
        '0000005ffffffe300000000363000000000014400000000000000000'
        '000000cffffff5000000007fffc50000000000000000000000000000'
        '000004ffffff8000000001ffffffe820000000000000000000000000'
        '00000afffffd1000000001fffffffffb500000000000000000000000'
        '00001ffffff70000000001fffffffffffd7100000000000000000000'
        '00005fffffe10000000001ffffffffffffffa4000000000000000000'
        '00008fffffa00000000001ffffffffffffffffd61000000000000000'
        '0000bfffff700000000001ffffffffffffffffffe930000000000000'
        '0000efffff300000000001fffffffffffffffffffffc600000000000'
        '0000ffffff100000000001fffffffffffffffffffffff90000000000'
        '0000ffffff100000000001ffffffffffffffffffffffff1000000000'
        '0000ffffff100000000001ffffffffffffffffffffffff1000000000'
        '0000ffffff100000000001fffffffffffffffffffffff90000000000'
        '0000efffff300000000001fffffffffffffffffffffc600000000000'
        '0000bfffff700000000001fffffffffffffffffff930000000000000'
        '00008fffffa00000000001ffffffffffffffffd71000000000000000'
        '00005fffffe10000000001ffffffffffffffa4000000000000000000'
        '00001ffffff70000000001fffffffffffd7100000000000000000000'
        '00000afffffd1000000001fffffffffb500000000000000000000000'
        '000004ffffff8000000001ffffffe820000000000000000000000000'
        '000000cffffff5000000007fffb50000000000000000000000000000'
        '0000005ffffffe300000000363000000000014400000000000000000'
        '0000000bffffffe300000000000000000003effc1000000000000000'
        '00000001dfffffff7000000000000000006fffffa000000000000000'
        '000000004ffffffffc300000000000003bffffffe000000000000000'
        '0000000006fffffffffb61000000015bffffffffc000000000000000'
        '00000000007fffffffffffca989adfffffffffff5000000000000000'
        '000000000005efffffffffffffffffffffffffe50000000000000000'
        '0000000000002cfffffffffffffffffffffffd300000000000000000'
        '000000000000007efffffffffffffffffffe70000000000000000000'
        '00000000000000018efffffffffffffffe8100000000000000000000'
        '0000000000000000005aefffffffffea510000000000000000000000'
        '00000000000000000000025677764200000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
    ),
    'aa': (
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '00000000000000000000000000000000000000000000000000000000'
        '000000000000000000000000017bb710000000000000000000000000'
        '0000000000000000000000002dffffd2000000000000000000000000'
        '000000000000000000000000bffffffb000000000000000000000000'
        '000000000000000000000003ffffffff300000000000000000000000'
        '00000000000000000000000affffffffb00000000000000000000000'
        '00000000000000000000003ffffffffff40000000000000000000000'
        '0000000000000000000000bffffffffffc0000000000000000000000'
        '0000000000000000000004ffffffffffff5000000000000000000000'
        '000000000000000000000cffffffffffffd000000000000000000000'
        '000000000000000000005ffffffffffffff500000000000000000000'
        '00000000000000000000cffffffffffffffd00000000000000000000'
        '00000000000000000005ffffffffffffffff60000000000000000000'
        '0000000000000000000dffffffffffffffffe1000000000000000000'
        '0000000000000000006ffffffffeeffffffff7000000000000000000'
        '000000000000000000dffffffff76ffffffffe100000000000000000'
        '000000000000000007ffffffffe10dffffffff800000000000000000'
        '00000000000000001effffffff7006ffffffffe10000000000000000'
        '00000000000000007ffffffffd1000dffffffff80000000000000000'
        '0000000000000001effffffff600005ffffffffe2000000000000000'
        '0000000000000008ffffffffd000000cffffffff9000000000000000'
        '000000000000001effffffff50000004fffffffff200000000000000'
        '000000000000009ffffffffc00000000bffffffffa00000000000000'
        '00000000000002fffffffff5000000004fffffffff30000000000000'
        '00000000000009ffffffffc0000000000bffffffffa0000000000000'
        '0000000000002fffffffff400028820003fffffffff3000000000000'
        '000000000000affffffffb0002effe2000affffffffb000000000000'
        '000000000003fffffffff30009ffffa0002fffffffff400000000000'
        '00000000000bffffffffa0002ffffff20009ffffffffc00000000000'
        '00000000004fffffffff30009ffffffa0002fffffffff50000000000'
        '0000000000bffffffffa0002ffffffff20009ffffffffc0000000000'
        '0000000004fffffffff20009ffffffff90001effffffff5000000000'
        '000000000cffffffff90002ffffffffff20008ffffffffd000000000'
        '000000005ffffffffe20009ffffffffff90001effffffff600000000'
        '00000000dffffffff80002ffffffffffff20007ffffffffd00000000'
        '00000006ffffffffe10009ffffffffffff90001effffffff70000000'
        '0000000effffffff80002ffffffffffffff20007ffffffffe0000000'
        '0000003ffffffffe10008ffffffffffffff80000dffffffff3000000'
        '0000003ffffffff70000cffffffffffffffc00006ffffffff3000000'
        '0000000effffffe10000affffffffffffffa00000effffffe0000000'
        '00000006ffffff6000002dffffffffffffd2000006ffffff60000000'
        '000000006effe600000000333333333333000000006effe600000000'
        '00000000003300000000000000000000000000000000330000000000'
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
    if os.path.basename(TOUCH_DEV) in ('event1', 'event2'):
        log('SAFETY: refusing to open/grab hard-key/DIS device %s as touch' % TOUCH_DEV)
    elif not TOUCH_DEV or not os.path.exists(TOUCH_DEV):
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
                if PILL_ENABLED and state['aa_navi_sync_send']:
                    if writer.send('v %d\n' % state['aa_navi_vol']):
                        state['aa_navi_sync_send'] = False
                if MODE == 'wc' and state['send_wc_req_ui']:
                    if writer.send('c 99\n'):
                        log('sent c 99 (requestUI) for wired CarPlay activation')
                        state['send_wc_req_ui'] = False
                with _vr_lock:
                    do_vr = state['send_vr_key']
                if do_vr and start_voice(writer, state['send_vr_kind']):
                    with _vr_lock:
                        state['send_vr_key'] = False
                        state['send_vr_kind'] = 'key'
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
    pill_owner = None      # None, 'nvol', 'nbtn', 'nmenu', 'nmenu_out', or 'cancelled'
    pill_slot = None
    pill_pt = None
    pill_ctrl = None       # Exact pressed control inside nmenu (slide-off cancels cleanly!)
    dis_held_keys = set()
    cp_sel_down = False    # CarPlay: DIS Click is held (C_SELDOWN sent, C_SELUP still owed)
    sel_down_ts = 0.0      # DIS Click (code=82) press timestamp for 0.70s long-press Volume Menu trigger
    sel_long_fired = False
    back_down_ts = 0.0     # DIS Back (code=36) press timestamp for 0.65s long-press Siri/Gemini trigger
    back_long_fired = False
    last_drag_ts = 0.0
    pend_move = None       # list of (slot_id, px, py) waiting for 8ms coalesced deadline
    sample_logs = 0

    # Read-only DIS Jog Dial (event2) & Hard Keys (event1) bridge + passive keycode observer (NO grab!)
    # Confirmed on DH: event2 type=2 code=1 val=-1/+1 (Jog CCW/CW), event1 code=82 (Click), 36 (Back), 37 (Home)
    obs_fds = {}
    for evn in ('event1', 'event2'):
        p = '/dev/input/' + evn
        if p != TOUCH_DEV and os.path.exists(p):
            try:
                obs_fds[os.open(p, os.O_RDONLY | os.O_NONBLOCK)] = evn
            except Exception:
                pass
    state['dis_obs_ready'] = ('event1' in obs_fds.values())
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

    def in_nvol(px, py):
        return PILL_ENABLED and (not PILL_HIDDEN) and state['nvol_visible'] and (NVOL_X <= px < (NVOL_X + NVOL_W)) and (NVOL_Y <= py < (NVOL_Y + NVOL_H))

    def in_nbtn(px, py):
        return VOL_MENU_ENABLED and (not NBTN_HIDDEN) and state['nbtn_visible'] and (NBTN_X <= px < (NBTN_X + NBTN_W)) and (NBTN_Y <= py < (NBTN_Y + NBTN_H))

    def in_nmenu(px, py):
        return VOL_MENU_ENABLED and state['nmenu_open'] and (NMENU_X <= px < (NMENU_X + NMENU_W)) and (NMENU_Y <= py < (NMENU_Y + NMENU_H))

    def nmenu_is_open():
        if not VOL_MENU_ENABLED:
            return False
        with _nmenu_lock:
            return bool(state['nmenu_open'])

    def toggle_nmenu(reason):
        if not VOL_MENU_ENABLED:
            return
        with _nmenu_lock:
            opening = not state['nmenu_open']
            state['nmenu_open'] = opening
            if opening:
                state['nmenu_row'] = 0
                state['nmenu_close_at'] = _mono_time() + 10.0
                state['nmenu_sq'] += 1
                _write_navivol_cmd_locked()
            state['nmenu_dirty'] = True
        log('stock navi vol menu %s (%s)' % ('opened' if opening else 'closed', reason))

    def close_nmenu(reason):
        changed = False
        with _nmenu_lock:
            if state['nmenu_open']:
                state['nmenu_open'] = False
                state['nmenu_dirty'] = True
                changed = True
        if changed:
            log('stock navi vol menu closed (%s)' % reason)

    def switch_nmenu_row(target_row=None):
        with _nmenu_lock:
            if not state['nmenu_open']:
                return
            state['nmenu_row'] = (1 - state['nmenu_row']) if (target_row is None) else (1 if target_row else 0)
            state['nmenu_close_at'] = _mono_time() + 10.0
            state['nmenu_dirty'] = True
            r = state['nmenu_row']
        log('stock navi vol menu focus -> %s' % ('ALERT(0x70)' if r else 'VOICE(0x02)'))

    def step_nmenu_vol(delta, row_override=None):
        if not delta:
            return
        msg = ''
        with _nmenu_lock:
            if not state['nmenu_open']:
                return
            if row_override is not None:
                state['nmenu_row'] = 1 if row_override else 0
            row = state['nmenu_row']
            state['nmenu_close_at'] = _mono_time() + 10.0
            key = 'nmenu_v70' if row else 'nmenu_v02'
            cur = state[key]
            if cur < 0:
                # CRITICAL (Opus C1 + Codex #1): NEVER fabricate cur=10 and overwrite unknown real OEM volume!
                now_m = _mono_time()
                if now_m - state['nmenu_rq'] >= 1.0:
                    state['nmenu_rq'] = now_m
                    state['nmenu_sq'] += 1
                    _write_navivol_cmd_locked()
                state['nmenu_dirty'] = True
                return
            nv = max(0, min(45, cur + delta))
            state[key] = nv
            if row == 0:
                state['nmenu_s02'] += 1
                msg = 'VOICE(0x02) -> %d/45' % nv
            else:
                state['nmenu_s70'] += 1
                msg = 'ALERT(0x70) -> %d/45' % nv
            _write_navivol_cmd_locked()
            state['nmenu_dirty'] = True
        if msg:
            log('stock navi vol menu step (%+d): %s' % (delta, msg))

    def handle_nbtn_tap():
        toggle_nmenu('button tap')

    def nmenu_hit_ctrl(px, py):
        if not in_nmenu(px, py):
            return None
        rx = px - NMENU_X
        ry = py - NMENU_Y
        cx, cy, cw, ch = NMENU_CLOSE_RECT
        if (cx - 4) <= rx < (cx + cw + 4) and (cy - 4) <= ry < (cy + ch + 4):
            return 'close'
        for ridx, rtop in enumerate(NMENU_ROW_Y):
            if rtop <= ry < (rtop + NMENU_ROW_H):
                bt = rtop + NMENU_BTN_Y_OFF
                if bt <= ry < (bt + NMENU_BTN_H):
                    if NMENU_MINUS_X <= rx < (NMENU_MINUS_X + NMENU_BTN_W):
                        return 'v70-' if ridx else 'v02-'
                    if NMENU_PLUS_X <= rx < (NMENU_PLUS_X + NMENU_BTN_W):
                        return 'v70+' if ridx else 'v02+'
                return 'row1' if ridx else 'row0'
        return None

    def handle_nmenu_ctrl(ctrl):
        if ctrl == 'close':
            close_nmenu('tap X')
        elif ctrl == 'v02-':
            step_nmenu_vol(-1, row_override=0)
        elif ctrl == 'v02+':
            step_nmenu_vol(1, row_override=0)
        elif ctrl == 'v70-':
            step_nmenu_vol(-1, row_override=1)
        elif ctrl == 'v70+':
            step_nmenu_vol(1, row_override=1)
        elif ctrl == 'row0':
            switch_nmenu_row(0)
        elif ctrl == 'row1':
            switch_nmenu_row(1)

    def handle_nvol_tap(px, py):
        cur = state['aa_navi_vol']
        if px < NVOL_X + 54:
            nv = max(0, cur - 2)
        elif px >= NVOL_X + NVOL_W - 54:
            nv = min(30, cur + 2)
        else:
            if cur > 0:
                state['aa_navi_prev'] = cur
                nv = 0
            else:
                nv = state['aa_navi_prev'] if state['aa_navi_prev'] > 0 else 15
        if nv > 0:
            state['aa_navi_prev'] = nv
        state['aa_navi_vol'] = nv
        state['aa_navi_dirty'] = True
        if not writer.send('v %d\n' % nv):
            state['aa_navi_sync_send'] = True
        log('%s volume pill tap (%d,%d) -> %d/30' % (PILL_LABEL, px, py, nv))

    def emit_mt(act, idx, pts):
        if not pts:
            return True
        pts = pts[:5]
        if idx >= len(pts):
            idx = len(pts) - 1
        if MODE in ('cp', 'wc'):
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

    last_night_chk = 0.0
    try:
        while state['running'] and parent_alive():
            if writer.fd < 0:
                night_sig = (0, 0)
                last_night_chk = 0.0
                if PILL_ENABLED:
                    state['aa_navi_sync_send'] = True
            if writer.ensure():
                now_nt = time.time()
                if (now_nt - last_night_chk >= 1.0) or (now_nt < last_night_chk):
                    last_night_chk = now_nt
                    night_sig, last_night_sent = sync_night(night_sig, last_night_sent)
                if PILL_ENABLED and state['aa_navi_sync_send']:
                    if writer.send('v %d\n' % state['aa_navi_vol']):
                        state['aa_navi_sync_send'] = False
                if MODE == 'wc' and state['send_wc_req_ui']:
                    if writer.send('c 99\n'):
                        log('sent c 99 (requestUI) for wired CarPlay activation')
                        state['send_wc_req_ui'] = False
                with _vr_lock:
                    do_vr = state['send_vr_key']
                if do_vr and start_voice(writer, state['send_vr_kind']):
                    with _vr_lock:
                        state['send_vr_key'] = False
                        state['send_vr_kind'] = 'key'

            want_grab = bool(state['ui_shown'])
            if not want_grab:
                sel_down_ts = 0.0
                sel_long_fired = False
                back_down_ts = 0.0
                back_long_fired = False
            if (not want_grab) and cp_sel_down:
                # CarPlay picture left the screen with the DIS Click held: retry release if FIFO briefly full
                if writer.send('c 105\n') or (writer.fd < 0):
                    cp_sel_down = False
            any_raw_down = st_down or any(s.get('tid', -1) >= 0 for s in slots.values())
            if want_grab and not grabbed:
                if (not any_raw_down) and (not prev_active):
                    grabbed = set_grab(True)
            elif (not want_grab) and grabbed:
                pend_move = None
                pill_owner = None
                pill_slot = None
                pill_pt = None
                pill_ctrl = None
                if dis_held_keys:
                    for hk in list(dis_held_keys):
                        writer.send('k %d 0\n' % hk)
                    dis_held_keys.clear()
                if prev_active:
                    unwind_active(prev_active)
                    prev_active = []
                cp_primary_slot = None
                grabbed = set_grab(False)

            # Flush coalesced drag move on exact 8ms deadline (backward-clock safe!)
            sel_to = 0.1
            obs_pending = False
            if obs_fds and ((sel_down_ts > 0.0 and not sel_long_fired) or (back_down_ts > 0.0 and not back_long_fired)):
                try:
                    _or, _, _ = select.select(obs_fds.keys(), [], [], 0.0)
                    obs_pending = bool(_or)
                except Exception:
                    obs_pending = False
            if sel_down_ts > 0.0 and (not sel_long_fired) and (not obs_pending):
                now_sl = _mono_time()
                if now_sl < sel_down_ts:
                    sel_down_ts = now_sl
                elif (now_sl - sel_down_ts) >= 0.70:
                    if state['ui_shown'] and (not state['trigger_deactivate']):
                        sel_long_fired = True
                        state['last_dis_input_ts'] = time.time()
                        toggle_nmenu('DIS click hold 0.70s')
                        if nmenu_is_open() and prev_active:
                            unwind_active(prev_active)
                            prev_active = []
                            pend_move = None
                            pill_owner = 'cancelled'
                    else:
                        sel_down_ts = 0.0
                else:
                    rem_sl = 0.70 - (now_sl - sel_down_ts)
                    if rem_sl < sel_to:
                        sel_to = max(0.01, rem_sl)
            if back_down_ts > 0.0 and (not back_long_fired) and (not obs_pending):
                now_bk = _mono_time()
                if now_bk < back_down_ts:
                    back_down_ts = now_bk
                elif (now_bk - back_down_ts) >= 0.65:
                    if state['ui_shown']:
                        back_long_fired = True
                        state['last_dis_input_ts'] = time.time()
                        log('DIS BACK long-press (0.65s) -> voice')
                        if not start_voice(writer, 'back'):
                            with _vr_lock:
                                state['send_vr_key'] = True
                                state['send_vr_kind'] = 'back'
                            log('DIS BACK long-press (0.65s) -> queued retry via send_vr_key')
                    else:
                        back_down_ts = 0.0
                else:
                    rem_bk = 0.65 - (now_bk - back_down_ts)
                    if rem_bk < sel_to:
                        sel_to = max(0.01, rem_bk)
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

            # Read-only DIS Jog Dial (event2) & Hard Keys (event1) bridge + passive keycode observer
            for ofd in list(obs_fds.keys()):
                if ofd in r:
                    try:
                        odata = os.read(ofd, 16 * 16)
                    except Exception:
                        odata = b''
                    ev_name = obs_fds[ofd]
                    ooff = 0
                    while ooff + 16 <= len(odata):
                        _, _, otype, ocode, oval = EVENT_STRUCT.unpack_from(odata, ooff)
                        ooff += 16
                        if otype == EV_SYN:
                            if ocode == SYN_DROPPED and ev_name == 'event1':
                                # Dropped key release on event1: cancel hold timers so we never misfire menu/Siri!
                                sel_down_ts = 0.0
                                sel_long_fired = False
                                back_down_ts = 0.0
                                back_long_fired = False
                            continue
                        if obs_logs < 200:
                            log('keyobs %s type=%d code=%d val=%d' % (ev_name, otype, ocode, oval))
                            obs_logs += 1
                        if ev_name == 'event1' and otype == 1 and oval == 1 and ocode in (33, 37):
                            state['last_stock_key_ts'] = _mono_time()
                        if ev_name == 'event1' and otype == 1 and oval == 1 and ocode not in (36, 59, 72, 75, 77, 80, 82):
                            state['last_hw_key_ts'] = _mono_time()
                        if state['trigger_deactivate']:
                            continue
                        if MODE == 'aa':
                            if ev_name == 'event2' and otype == 2 and ocode == 1 and oval != 0 and -16 <= oval <= 16:
                                if state['ui_shown']:
                                    state['last_dis_input_ts'] = time.time()
                                    if nmenu_is_open():
                                        step_nmenu_vol(oval)
                                    else:
                                        writer.send('r %d\n' % oval)
                            elif ev_name == 'event1' and otype == 1:
                                _DIS_KEY_MAP = {82: 23, 72: 19, 80: 20, 75: 21, 77: 22}
                                if ocode == 82 and VOL_MENU_ENABLED:
                                    # DIS CLICK: short tap = Select (or switch menu item); hold >=0.70s = toggle Volume Menu
                                    if oval == 1 and state['ui_shown']:
                                        sel_down_ts = _mono_time()
                                        sel_long_fired = False
                                        state['last_dis_input_ts'] = time.time()
                                    elif oval == 0:
                                        if state['ui_shown']:
                                            state['last_dis_input_ts'] = time.time()
                                        if sel_down_ts > 0.0 and (not sel_long_fired) and state['ui_shown']:
                                            held_sl = _mono_time() - sel_down_ts
                                            if held_sl >= 0.70:
                                                toggle_nmenu('DIS click hold release %.2fs' % held_sl)
                                                if nmenu_is_open() and prev_active:
                                                    unwind_active(prev_active)
                                                    prev_active = []
                                                    pend_move = None
                                                    pill_owner = 'cancelled'
                                            elif nmenu_is_open():
                                                switch_nmenu_row()
                                            else:
                                                writer.send('k 23 1\nk 23 0\n')
                                        sel_down_ts = 0.0
                                        sel_long_fired = False
                                elif ocode == 36:
                                    # DIS BACK: closes Volume Menu if open; else short tap = AA Back (4); hold >=0.65s = Gemini (84)
                                    if oval == 1 and state['ui_shown'] and nmenu_is_open():
                                        state['last_dis_input_ts'] = time.time()
                                        back_down_ts = 0.0
                                        back_long_fired = False
                                        close_nmenu('DIS BACK')
                                    elif oval == 1 and state['ui_shown']:
                                        back_down_ts = _mono_time()
                                        back_long_fired = False
                                        state['last_dis_input_ts'] = time.time()
                                    elif oval == 0:
                                        if state['ui_shown']:
                                            state['last_dis_input_ts'] = time.time()
                                        if back_down_ts > 0.0 and (not back_long_fired) and state['ui_shown']:
                                            held_bk = _mono_time() - back_down_ts
                                            if held_bk >= 0.65:
                                                log('DIS BACK long-press (release %.2fs) -> voice' % held_bk)
                                                if not start_voice(writer, 'back'):
                                                    with _vr_lock:
                                                        state['send_vr_key'] = True
                                                        state['send_vr_kind'] = 'back'
                                            else:
                                                writer.send('k 4 1\nk 4 0\n')
                                        back_down_ts = 0.0
                                        back_long_fired = False
                                elif ocode in _DIS_KEY_MAP:
                                    aa_kc = _DIS_KEY_MAP[ocode]
                                    if oval == 0 and (aa_kc in dis_held_keys):
                                        # Always release an already-held AA key even if menu opened mid-hold!
                                        dis_held_keys.discard(aa_kc)
                                        writer.send('k %d 0\n' % aa_kc)
                                    elif nmenu_is_open():
                                        if oval == 1 and state['ui_shown']:
                                            state['last_dis_input_ts'] = time.time()
                                            if ocode == 72: switch_nmenu_row(0)
                                            elif ocode == 80: switch_nmenu_row(1)
                                            elif ocode == 75: step_nmenu_vol(-1)
                                            elif ocode == 77: step_nmenu_vol(1)
                                    elif oval == 1 and state['ui_shown']:
                                        state['last_dis_input_ts'] = time.time()
                                        dis_held_keys.add(aa_kc)
                                        writer.send('k %d 1\n' % aa_kc)
                                elif ocode == 59 and oval == 1 and (not state['ui_shown']):
                                    state['vr_key_seen'] = True
                                elif ocode == 59 and oval == 1 and state['ui_shown']:
                                    # Confirmed on DH: event1 code=59 is the steering-wheel Voice Recognition button!
                                    state['vr_key_seen'] = True
                                    close_nmenu('steering VR key')
                                    now_vrk = time.time()
                                    fire_vr = False
                                    with _vr_lock:
                                        if not (0.0 <= now_vrk - state['vr_key_ts'] < 2.0):
                                            state['vr_key_ts'] = now_vrk
                                            wake_main()
                                            state['send_vr_key'] = True
                                            state['send_vr_kind'] = 'key'
                                            state['vr_pending_absorb'] = True
                                            fire_vr = True
                                    if fire_vr:
                                        log('steering VR key 59')
                                elif ocode == 37 and oval == 1 and (state['ui_shown'] or state['user_active']):
                                    sel_down_ts = 0.0
                                    sel_long_fired = False
                                    back_down_ts = 0.0
                                    back_long_fired = False
                                    close_nmenu('DIS HOME key')
                                    state['last_dis_input_ts'] = 0.0
                                    with _vr_lock:
                                        state['vr_key_ts'] = 0.0
                                        state['vr_pending_absorb'] = False
                                    state['deactivate_reason'] = 'DIS HOME key'
                                    state['trigger_deactivate'] = True
                                    resume_appnavi('DIS HOME key')
                                elif ocode == 33 and oval == 1 and (state['ui_shown'] or state['user_active']):
                                    sel_down_ts = 0.0
                                    sel_long_fired = False
                                    back_down_ts = 0.0
                                    back_long_fired = False
                                    close_nmenu('DIS MAP/NAVI key')
                                    state['last_dis_input_ts'] = 0.0
                                    with _vr_lock:
                                        state['vr_key_ts'] = 0.0
                                        state['vr_pending_absorb'] = False
                                    state['deactivate_reason'] = 'DIS MAP/NAVI key'
                                    state['trigger_deactivate'] = True
                                    resume_appnavi('DIS MAP/NAVI key')
                                elif oval == 1 and state['ui_shown']:
                                    # Non-navigation hard key (e.g. steering key 65, HOME key 27): clear DIS absorb window
                                    # and mark unhandled key timestamp so Siri post-return never swallows manual OEM switches!
                                    state['last_dis_input_ts'] = 0.0
                                    state['last_unhandled_key_ts'] = time.time()
                        elif MODE in ('cp', 'wc'):
                            # CarPlay: jog dial -> focus left/right (or Volume Menu +/-), Click -> Select / 0.70s hold Menu
                            if ev_name == 'event2' and otype == 2 and ocode == 1 and oval != 0 and -16 <= oval <= 16:
                                if state['ui_shown']:
                                    state['last_dis_input_ts'] = time.time()
                                    if nmenu_is_open():
                                        step_nmenu_vol(oval)
                                    else:
                                        cp_cmd = 100 if oval < 0 else 101
                                        for _cp_i in range(min(abs(oval), 4)):
                                            writer.send('c %d\n' % cp_cmd)
                            elif ev_name == 'event1' and otype == 1:
                                _CP_DIS_KEY_MAP = {72: 113, 80: 114, 75: 100, 77: 101}
                                if MODE == 'wc':
                                    _CP_DIS_KEY_MAP = {72: 113, 80: 114, 75: 110, 77: 111}
                                if ocode == 82:
                                    if VOL_MENU_ENABLED:
                                        if oval == 1 and state['ui_shown']:
                                            sel_down_ts = _mono_time()
                                            sel_long_fired = False
                                            state['last_dis_input_ts'] = time.time()
                                        elif oval == 0:
                                            if state['ui_shown']:
                                                state['last_dis_input_ts'] = time.time()
                                            if sel_down_ts > 0.0 and (not sel_long_fired) and state['ui_shown']:
                                                held_sl = _mono_time() - sel_down_ts
                                                if held_sl >= 0.70:
                                                    toggle_nmenu('DIS click hold release %.2fs' % held_sl)
                                                    if nmenu_is_open() and prev_active:
                                                        unwind_active(prev_active)
                                                        prev_active = []
                                                        pend_move = None
                                                        pill_owner = 'cancelled'
                                                elif nmenu_is_open():
                                                    switch_nmenu_row()
                                                else:
                                                    writer.send('c 104\nc 105\n')
                                            sel_down_ts = 0.0
                                            sel_long_fired = False
                                    else:
                                        if oval == 1 and state['ui_shown']:
                                            state['last_dis_input_ts'] = time.time()
                                            cp_sel_down = True
                                            writer.send('c 104\n')
                                        elif oval == 0 and cp_sel_down:
                                            if state['ui_shown']:
                                                state['last_dis_input_ts'] = time.time()
                                            if writer.send('c 105\n') or (writer.fd < 0):
                                                cp_sel_down = False
                                elif ocode == 36:
                                    # DIS BACK: closes Volume Menu if open; else short tap = CarPlay Back (106); hold >=0.65s = Siri (5)
                                    if oval == 1 and state['ui_shown'] and nmenu_is_open():
                                        state['last_dis_input_ts'] = time.time()
                                        back_down_ts = 0.0
                                        back_long_fired = False
                                        close_nmenu('DIS BACK')
                                    elif oval == 1 and state['ui_shown']:
                                        back_down_ts = _mono_time()
                                        back_long_fired = False
                                        state['last_dis_input_ts'] = time.time()
                                    elif oval == 0:
                                        if state['ui_shown']:
                                            state['last_dis_input_ts'] = time.time()
                                        if back_down_ts > 0.0 and (not back_long_fired) and state['ui_shown']:
                                            held_bk = _mono_time() - back_down_ts
                                            if held_bk >= 0.65:
                                                log('DIS BACK long-press (release %.2fs) -> voice' % held_bk)
                                                if not start_voice(writer, 'back'):
                                                    with _vr_lock:
                                                        state['send_vr_key'] = True
                                                        state['send_vr_kind'] = 'back'
                                            else:
                                                writer.send('c 106\n')
                                        back_down_ts = 0.0
                                        back_long_fired = False
                                elif ocode in _CP_DIS_KEY_MAP:
                                    if oval == 1 and state['ui_shown']:
                                        state['last_dis_input_ts'] = time.time()
                                        if nmenu_is_open():
                                            if ocode == 72: switch_nmenu_row(0)
                                            elif ocode == 80: switch_nmenu_row(1)
                                            elif ocode == 75: step_nmenu_vol(-1)
                                            elif ocode == 77: step_nmenu_vol(1)
                                        else:
                                            writer.send('c %d\n' % _CP_DIS_KEY_MAP[ocode])
                                elif ocode == 59 and oval == 1 and (not state['ui_shown']):
                                    state['vr_key_seen'] = True
                                elif ocode == 59 and oval == 1 and state['ui_shown']:
                                    # Confirmed on DH: event1 code=59 is the steering-wheel Voice Recognition button!
                                    state['vr_key_seen'] = True
                                    close_nmenu('steering VR key')
                                    now_vrk = time.time()
                                    fire_vr = False
                                    with _vr_lock:
                                        if not (0.0 <= now_vrk - state['vr_key_ts'] < 2.0):
                                            state['vr_key_ts'] = now_vrk
                                            wake_main()
                                            state['send_vr_key'] = True
                                            state['send_vr_kind'] = 'key'
                                            state['vr_pending_absorb'] = True
                                            fire_vr = True
                                    if fire_vr:
                                        log('steering VR key 59')
                                elif ocode == 37 and oval == 1 and (state['ui_shown'] or state['user_active']):
                                    sel_down_ts = 0.0
                                    sel_long_fired = False
                                    back_down_ts = 0.0
                                    back_long_fired = False
                                    close_nmenu('DIS HOME key')
                                    state['last_dis_input_ts'] = 0.0
                                    with _vr_lock:
                                        state['vr_key_ts'] = 0.0
                                        state['vr_pending_absorb'] = False
                                    state['deactivate_reason'] = 'DIS HOME key'
                                    state['trigger_deactivate'] = True
                                    resume_appnavi('DIS HOME key')
                                elif ocode == 33 and oval == 1 and (state['ui_shown'] or state['user_active']):
                                    sel_down_ts = 0.0
                                    sel_long_fired = False
                                    back_down_ts = 0.0
                                    back_long_fired = False
                                    close_nmenu('DIS MAP/NAVI key')
                                    state['last_dis_input_ts'] = 0.0
                                    with _vr_lock:
                                        state['vr_key_ts'] = 0.0
                                        state['vr_pending_absorb'] = False
                                    state['deactivate_reason'] = 'DIS MAP/NAVI key'
                                    state['trigger_deactivate'] = True
                                    resume_appnavi('DIS MAP/NAVI key')
                                elif oval == 1 and state['ui_shown']:
                                    # Non-navigation hard key (e.g. steering key 65, HOME key 27): clear DIS absorb window
                                    # and mark unhandled key timestamp so Siri post-return never swallows manual OEM switches!
                                    state['last_dis_input_ts'] = 0.0
                                    state['last_unhandled_key_ts'] = time.time()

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
                        pill_owner = None
                        pill_slot = None
                        pill_pt = None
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
                        if MODE in ('cp', 'wc') and pill_owner is None:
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
                        elif MODE in ('cp', 'wc'):
                            # While volume pill owns the gesture, keep full cand list so a 2nd finger cancels cleanly
                            cur_active = cand
                            if not cand:
                                cp_primary_slot = None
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
                        # Single modal gesture owner for Stock Navi Vol Menu / floating button / legacy pill
                        if pill_owner is not None:
                            if len(cur_active) == 1 and cur_active[0][0] == pill_slot:
                                pt = (cur_active[0][1], cur_active[0][2])
                                if pill_owner == 'nvol' and (not in_nvol(pt[0], pt[1])):
                                    pill_owner = 'cancelled'
                                    pill_pt = None
                                elif pill_owner == 'nbtn' and (not in_nbtn(pt[0], pt[1])):
                                    pill_owner = 'cancelled'
                                    pill_pt = None
                                elif pill_owner == 'nmenu' and (nmenu_hit_ctrl(pt[0], pt[1]) != pill_ctrl):
                                    pill_owner = 'cancelled'
                                    pill_pt = None
                                    pill_ctrl = None
                                elif pill_owner in ('nvol', 'nbtn', 'nmenu', 'nmenu_out'):
                                    pill_pt = pt
                            elif len(cur_active) == 0:
                                if pill_owner == 'nvol' and pill_pt and in_nvol(pill_pt[0], pill_pt[1]):
                                    handle_nvol_tap(pill_pt[0], pill_pt[1])
                                elif pill_owner == 'nbtn' and pill_pt and in_nbtn(pill_pt[0], pill_pt[1]):
                                    handle_nbtn_tap()
                                elif pill_owner == 'nmenu' and pill_pt and pill_ctrl and (nmenu_hit_ctrl(pill_pt[0], pill_pt[1]) == pill_ctrl):
                                    handle_nmenu_ctrl(pill_ctrl)
                                elif pill_owner == 'nmenu_out':
                                    close_nmenu('tap outside')
                                pill_owner = None
                                pill_slot = None
                                pill_pt = None
                                pill_ctrl = None
                            else:
                                pill_owner = 'cancelled'
                                pill_pt = None
                                pill_ctrl = None
                            continue
                        # Strictly modal while Volume Menu is open: unwind any active drag & capture ALL contact counts!
                        if nmenu_is_open():
                            if prev_active:
                                unwind_active(prev_active)
                                prev_active = []
                                pend_move = None
                            if len(cur_active) == 1:
                                p0x, p0y = cur_active[0][1], cur_active[0][2]
                                if in_nmenu(p0x, p0y):
                                    pill_owner = 'nmenu'
                                    pill_ctrl = nmenu_hit_ctrl(p0x, p0y)
                                else:
                                    pill_owner = 'nmenu_out'
                                    pill_ctrl = None
                                pill_slot = cur_active[0][0]
                                pill_pt = (p0x, p0y)
                                pend_move = None
                            elif len(cur_active) > 1:
                                pill_owner = 'cancelled'
                                pill_slot = None
                                pill_pt = None
                                pill_ctrl = None
                                pend_move = None
                            continue
                        if (not prev_active) and len(cur_active) == 1:
                            p0x, p0y = cur_active[0][1], cur_active[0][2]
                            if in_nbtn(p0x, p0y):
                                pill_owner = 'nbtn'
                                pill_slot = cur_active[0][0]
                                pill_pt = (p0x, p0y)
                                pend_move = None
                                continue
                            if in_nvol(p0x, p0y):
                                pill_owner = 'nvol'
                                pill_slot = cur_active[0][0]
                                pill_pt = (p0x, p0y)
                                pend_move = None
                                continue
                        if prev_active and cur_active:
                            prev_ids_n = set(p[0] for p in prev_active)
                            cur_active = [p for p in cur_active if (p[0] in prev_ids_n) or (not (in_nvol(p[1], p[2]) or in_nbtn(p[1], p[2]) or in_nmenu(p[1], p[2])))]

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
                                now_tap = _mono_time()
                                if now_tap - state['last_tap_ts'] >= 0.8:
                                    state['last_tap_ts'] = now_tap
                                    log('floating button tapped at (%d,%d)' % (px0, py0))
                                    state['trigger_activate'] = True
                            press_in_btn = False
                    prev_active = cur_active
    finally:
        state['dis_obs_ready'] = False
        if cp_sel_down:
            try: writer.send('c 105\n')
            except Exception: pass
            cp_sel_down = False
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
            f = open(self.path, 'rb')
            f.seek(self.pos)
            data = f.read(65536)
            f.close()
            # Keep any unfinished trailing line in place until its '\n' arrives (never split log tokens!)
            nl = data.rfind(b'\n')
            if nl < 0:
                return []
            self.pos += nl + 1
            text = data[:nl + 1]
            if not isinstance(text, str):
                text = text.decode('ascii', 'ignore')
            return text.splitlines()
        except Exception:
            return []

def _cp_log_has_live_phone(path):
    # Backscan current dhcp session in dhcp.log so dh-ui never misses a 'phone plugged' / 'phase 8'
    # logged during the ~1s startup race before LogTailer opened the file at EOF.
    if not path or not os.path.exists(path):
        return False
    try:
        sz = os.path.getsize(path)
        f = open(path, 'rb')
        try:
            if sz > 16384:
                f.seek(sz - 16384)
            raw = f.read(16384)
        finally:
            f.close()
        if not isinstance(raw, str):
            raw = raw.decode('ascii', 'ignore')
        lines = raw.splitlines()
        start_idx = 0
        for i, ln in enumerate(lines):
            if ('start from ' in ln) or ('waiting for CarLinkit dongle' in ln) or ('dhwc starting' in ln):
                start_idx = i
        plugged = False
        for ln in lines[start_idx:]:
            if re.search(r'\bdongle command 3\b', ln) or ('phone unplugged' in ln) or ('phone disconnected' in ln) or (MODE == 'wc' and 'session ended' in ln):
                plugged = False
            elif ('phone plugged' in ln) or ('carplay connected' in ln) or ('phase 8 (streaming)' in ln):
                plugged = True
        return plugged
    except Exception:
        return False

BT_VR_CAP_S = 300.0     # longest voice session that keeps the stock phone window in the background

def veil_disabled():
    for d in _MODE_DIRS:
        if os.path.exists(d + 'disable-voice-veil') or os.path.exists(d + 'disable-voice-veil.txt'):
            return True
    return False

def main():
    log('starting R1.4.24 mode=%s parent=%d fifo=%s touch=%s bt=%d pill=%s nbtn=%s nmenu=%d' % (
        MODE, PARENT_PID, FIFO_PATH, TOUCH_DEV, 1 if BT_AUDIO else 0, 'hidden' if PILL_HIDDEN else ('on' if PILL_ENABLED else 'off'),
        'hidden' if NBTN_HIDDEN else 'on', 1 if VOL_MENU_ENABLED else 0))

    # Launch clean uid=500 D-Bus volume watcher BEFORE XOpenDisplay / touch_loop (zero inherited FDs!)
    # Ensure LOG_PATH is writable by uid=500 so --vol-watch diagnostics are never lost to EACCES
    try:
        os.chmod(LOG_PATH, 0x1b6)
    except Exception:
        pass
    open_bus_diag()
    vol_proc = None
    for _tp in (VOL_OSD_PATH, FRONT_REQ_PATH, NAVI_VOL_CMD_PATH, NAVI_VOL_STATE_PATH, BT_STATE_PATH, VOICE_REQ_PATH, '/tmp/dh-ui-shown-' + MODE, '/tmp/dh-night.state'):
        try:
            if os.path.exists(_tp):
                os.unlink(_tp)
        except Exception:
            pass
    def start_vol_watcher():
        try:
            with _nmenu_lock:
                state['nmenu_v02'] = -1
                state['nmenu_v70'] = -1
                state['nmenu_synced'] = False
                state['nmenu_s02'] = 0
                state['nmenu_s70'] = 0
                state['nmenu_sq'] = 0
                state['nmenu_state_reset'] = True
                for _np in (NAVI_VOL_CMD_PATH, NAVI_VOL_STATE_PATH, BT_STATE_PATH, VOICE_REQ_PATH):
                    try:
                        if os.path.exists(_np):
                            os.unlink(_np)
                    except Exception:
                        pass
                if state['nmenu_open']:
                    state['nmenu_sq'] = 1
                    _write_navivol_cmd_locked()
                    state['nmenu_dirty'] = True
            dn_r = open('/dev/null', 'r')
            dn_w = open('/dev/null', 'w')
            try:
                return subprocess.Popen(
                    [sys.executable, os.path.abspath(sys.argv[0]), '--vol-watch', str(os.getpid()), VOL_OSD_PATH, LOG_PATH, BUS_DIAG_PATH],
                    stdin=dn_r, stdout=dn_w, stderr=dn_w, close_fds=True)
            finally:
                dn_r.close()
                dn_w.close()
        except Exception:
            return None

    vol_proc = start_vol_watcher()
    start_hud_quiet()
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

    # 1. Floating toggle button in top status bar dead-space, next to (and looking like) the stock Home button
    bg_color = pack_rgb(depth, 0x15, 0x65, 0xc0) if MODE == 'aa' else pack_rgb(depth, 0x00, 0x79, 0x6b)
    btn_win = libx.XCreateSimpleWindow(dpy, root, BTN_X, BTN_Y, BTN_W, BTN_H, 0, white, bg_color)
    swa = XSetWinAttr()
    swa.override_redirect = 1
    libx.XChangeWindowAttributes(dpy, btn_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, btn_win, (1 << 15) | (1 << 3))  # ExposureMask | ButtonReleaseMask
    libx.XStoreName(dpy, btn_win, b'DHSwitchBtn')
    label = b'Android Auto' if MODE == 'aa' else (b'Wired CarPlay' if MODE == 'wc' else b'CarPlay')
    gc = libx.XCreateGC(dpy, btn_win, 0, None)
    btn_look = set_button_look(dpy, scr, depth, btn_win, 'cp' if MODE == 'wc' else MODE, BTN_W, BTN_H)
    log('button look: %s depth=%d' % (btn_look and 'stock' or 'plain', depth))

    def draw_btn():
        if btn_look:
            libx.XClearWindow(dpy, btn_win)
            libx.XFlush(dpy)
            return
        libx.XSetForeground(dpy, gc, bg_color)
        libx.XFillRectangle(dpy, btn_win, gc, 0, 0, BTN_W, BTN_H)
        libx.XSetForeground(dpy, gc, white)
        libx.XDrawRectangle(dpy, btn_win, gc, 1, 1, BTN_W - 3, BTN_H - 3)
        tx = 24 if MODE == 'aa' else 38
        libx.XDrawString(dpy, btn_win, gc, tx, 43, label, len(label))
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

    note_bmp = [0]
    def place_vol():
        # before the window is shown: it has the size of its last use
        if vol_state['label'] == 'BT':
            vol_state['note'] = True
            libx.XMoveResizeWindow(dpy, vol_win, (SCR_W - BT_NOTE_W) // 2, 40, BT_NOTE_W, BT_NOTE_H)
        elif vol_state.get('note'):
            vol_state['note'] = False
            libx.XMoveResizeWindow(dpy, vol_win, VOL_X, VOL_Y, VOL_W, VOL_H)

    def draw_bt_note():
        if not note_bmp[0]:
            try:
                import base64, zlib
                note_bmp[0] = libx.XCreateBitmapFromData(dpy, vol_win, zlib.decompress(base64.b64decode(BT_NOTE_B64)), BT_NOTE_W, BT_NOTE_H)
            except ImportError:
                pass
        if not note_bmp[0]:
            txt = b'Voice: connect the phone by Bluetooth'
            libx.XSetForeground(dpy, vol_gc, vol_bg)
            libx.XFillRectangle(dpy, vol_win, vol_gc, 0, 0, BT_NOTE_W, BT_NOTE_H)
            libx.XSetForeground(dpy, vol_gc, white)
            libx.XDrawString(dpy, vol_win, vol_gc, 200, 34, txt, len(txt))
            return
        libx.XSetForeground(dpy, vol_gc, white)
        libx.XSetBackground(dpy, vol_gc, vol_bg)
        libx.XCopyPlane(dpy, note_bmp[0], vol_win, vol_gc, 0, 0, BT_NOTE_W, BT_NOTE_H, 0, 0, 1)

    def draw_vol():
        place_vol()
        if vol_state['label'] == 'BT':
            draw_bt_note()
            return
        libx.XSetForeground(dpy, vol_gc, vol_bg)
        libx.XFillRectangle(dpy, vol_win, vol_gc, 0, 0, VOL_W, VOL_H)
        lbl = vol_state['label']
        cur = max(0, min(99, vol_state['cur']))
        mx = max(1, vol_state['max'])
        mute = vol_state['mute']
        accent = vol_red if mute else (vol_navi if lbl in ('NAVI', 'CP') else vol_blue)
        # Outer border + colored top header band
        libx.XSetForeground(dpy, vol_gc, accent)
        libx.XFillRectangle(dpy, vol_win, vol_gc, 2, 2, VOL_W - 4, 24)
        libx.XSetForeground(dpy, vol_gc, white)
        libx.XDrawRectangle(dpy, vol_win, vol_gc, 1, 1, VOL_W - 3, VOL_H - 3)
        htxt = ('MUTE' if mute else ('NAVI' if lbl == 'NAVI' else ('CP' if lbl == 'CP' else 'VOL'))).encode('ascii')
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

    # 2a. Notice for the person: what to do on the iPhone (wired CarPlay only, never together with the picture)
    pnote = {'win': 0, 'gc': None, 'kind': '', 'bmp': {}, 'raise_ts': 0.0, 'poll_ts': 0.0, 'want': ''}
    if MODE == 'wc':
        pnote['win'] = libx.XCreateSimpleWindow(dpy, root, (SCR_W - BT_NOTE_W) // 2, 40, BT_NOTE_W, BT_NOTE_H, 2, white, vol_bg)
        libx.XChangeWindowAttributes(dpy, pnote['win'], 1 << 9, ctypes.byref(swa))
        libx.XSelectInput(dpy, pnote['win'], 1 << 15)  # ExposureMask
        libx.XStoreName(dpy, pnote['win'], b'DHPhoneNote')
        pnote['gc'] = libx.XCreateGC(dpy, pnote['win'], 0, None)

    def draw_pnote():
        k = pnote['kind']
        if not k:
            return
        if k not in pnote['bmp']:
            try:
                import base64, zlib
                pnote['bmp'][k] = libx.XCreateBitmapFromData(dpy, pnote['win'], zlib.decompress(base64.b64decode(PHONE_NOTES[k][1])), BT_NOTE_W, BT_NOTE_H)
            except ImportError:
                pnote['bmp'][k] = 0
        w, gc_n = pnote['win'], pnote['gc']
        if pnote['bmp'][k]:
            libx.XSetForeground(dpy, gc_n, white)
            libx.XSetBackground(dpy, gc_n, vol_bg)
            libx.XCopyPlane(dpy, pnote['bmp'][k], w, gc_n, 0, 0, BT_NOTE_W, BT_NOTE_H, 0, 0, 1)
        else:
            txt = PHONE_NOTES[k][0].encode('ascii')
            libx.XSetForeground(dpy, gc_n, vol_bg)
            libx.XFillRectangle(dpy, w, gc_n, 0, 0, BT_NOTE_W, BT_NOTE_H)
            libx.XSetForeground(dpy, gc_n, white)
            libx.XDrawString(dpy, w, gc_n, (BT_NOTE_W - len(txt) * 6) // 2, 34, txt, len(txt))

    def set_pnote(allowed, over_full=False):
        if not pnote['win']:
            return
        now_p = time.time()
        if not (0.0 <= now_p - pnote['poll_ts'] < 0.5):
            pnote['poll_ts'] = now_p
            pnote['want'] = phone_note_wanted()
        k = allowed and pnote['want'] or ''
        if not k:
            if pnote['kind']:
                pnote['kind'] = ''
                libx.XUnmapWindow(dpy, pnote['win'])
                log('iPhone notice off')
            return
        if k != pnote['kind'] or (over_full and not (0.0 <= now_p - pnote['raise_ts'] < 1.0)):
            if k != pnote['kind']:
                log('iPhone notice: %s' % k)
            pnote['kind'] = k
            pnote['raise_ts'] = now_p
            libx.XMapRaised(dpy, pnote['win'])
            draw_pnote()

    def hide_vol():
        if vol_state['mapped']:
            libx.XUnmapWindow(dpy, vol_win)
            vol_state['mapped'] = False
        vol_state['until'] = 0.0

    # 2b. Floating Independent AA Navi Volume Pill (top-right corner: [- | NAV 18 | +], AA mode only)
    nvol_bg  = pack_rgb(depth, 0x16, 0x1e, 0x2b)
    nvol_btn = pack_rgb(depth, 0x26, 0x32, 0x45)
    nvol_org = pack_rgb(depth, 0xff, 0x91, 0x00)
    nvol_mut = pack_rgb(depth, 0xe5, 0x39, 0x35)
    nvol_win = libx.XCreateSimpleWindow(dpy, root, NVOL_X, NVOL_Y, NVOL_W, NVOL_H, 2, nvol_org, nvol_bg)
    libx.XChangeWindowAttributes(dpy, nvol_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, nvol_win, 1 << 15)  # ExposureMask
    libx.XStoreName(dpy, nvol_win, b'DHNaviVolPill')
    nvol_gc = libx.XCreateGC(dpy, nvol_win, 0, None)
    nvol_mapped = False
    last_nvol_raise_ts = 0.0

    def draw_nvol():
        cur = state['aa_navi_vol']
        acc = nvol_mut if cur == 0 else nvol_org
        cy = NVOL_H // 2
        libx.XSetForeground(dpy, nvol_gc, nvol_bg)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, 0, 0, NVOL_W, NVOL_H)
        # Left [-] and Right [+] buttons
        libx.XSetForeground(dpy, nvol_gc, nvol_btn)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, 3, 3, 48, NVOL_H - 6)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, NVOL_W - 51, 3, 48, NVOL_H - 6)
        # Outer orange/red accent border
        libx.XSetForeground(dpy, nvol_gc, acc)
        libx.XDrawRectangle(dpy, nvol_win, nvol_gc, 1, 1, NVOL_W - 3, NVOL_H - 3)
        # Crisp vector '-' and '+' glyphs centered vertically for both 46px (AA) and 38px (CP) heights
        libx.XSetForeground(dpy, nvol_gc, white)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, 19, cy - 2, 16, 4)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, NVOL_W - 35, cy - 2, 16, 4)
        libx.XFillRectangle(dpy, nvol_win, nvol_gc, NVOL_W - 29, cy - 8, 4, 16)
        # Center label ("NAV 15" / "CP 15" or "MUTE")
        txt = (b'MUTE' if cur == 0 else ('%s %2d' % (PILL_LABEL, cur)).encode('ascii'))
        libx.XSetForeground(dpy, nvol_gc, acc if cur == 0 else white)
        tx = 54 + (NVOL_W - 108 - len(txt) * 6) // 2
        libx.XDrawString(dpy, nvol_win, nvol_gc, tx, cy + 5, txt, len(txt))
        libx.XFlush(dpy)

    # 2c. Stock Navigation Voice Volume Menu Trigger Pill + Popup (exact MICOM 0x0113 mode=0x02 & mode=0x70)
    nmenu_bg   = pack_rgb(depth, 0x12, 0x18, 0x24)
    nmenu_hdr  = pack_rgb(depth, 0x1c, 0x26, 0x38)
    nmenu_btn  = pack_rgb(depth, 0x27, 0x35, 0x4b)
    nmenu_brd  = pack_rgb(depth, 0x4a, 0x64, 0x84)
    nmenu_trk  = pack_rgb(depth, 0x2b, 0x35, 0x45)
    nmenu_org  = pack_rgb(depth, 0xff, 0x91, 0x00)
    nmenu_cyn  = pack_rgb(depth, 0x29, 0xb6, 0xf6)
    nmenu_dim  = pack_rgb(depth, 0x90, 0xa4, 0xae)
    nbtn_win = libx.XCreateSimpleWindow(dpy, root, NBTN_X, NBTN_Y, NBTN_W, NBTN_H, 1, nmenu_brd, nmenu_bg)
    libx.XChangeWindowAttributes(dpy, nbtn_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, nbtn_win, 1 << 15)  # ExposureMask
    libx.XStoreName(dpy, nbtn_win, b'DHNaviVolBtn')
    nbtn_gc = libx.XCreateGC(dpy, nbtn_win, 0, None)
    nbtn_mapped = False
    last_nbtn_raise_ts = 0.0

    # border_width=0 so (NMENU_X, NMENU_Y, NMENU_W, NMENU_H) is dead-center & 1:1 with touch hitboxes!
    nmenu_win = libx.XCreateSimpleWindow(dpy, root, NMENU_X, NMENU_Y, NMENU_W, NMENU_H, 0, nmenu_org, nmenu_bg)
    libx.XChangeWindowAttributes(dpy, nmenu_win, 1 << 9, ctypes.byref(swa))
    libx.XSelectInput(dpy, nmenu_win, 1 << 15)  # ExposureMask
    libx.XStoreName(dpy, nmenu_win, b'DHNaviVolMenu')
    nmenu_gc = libx.XCreateGC(dpy, nmenu_win, 0, None)
    nmenu_mapped = False
    last_nmenu_raise_ts = 0.0
    navivol_state_sig = None

    def draw_nbtn():
        with _nmenu_lock:
            is_open = state['nmenu_open']
            v02 = state['nmenu_v02']
        libx.XSetForeground(dpy, nbtn_gc, nmenu_hdr if is_open else nmenu_bg)
        libx.XFillRectangle(dpy, nbtn_win, nbtn_gc, 0, 0, NBTN_W, NBTN_H)
        libx.XSetForeground(dpy, nbtn_gc, nmenu_org if is_open else nmenu_brd)
        libx.XDrawRectangle(dpy, nbtn_win, nbtn_gc, 0, 0, NBTN_W - 1, NBTN_H - 1)
        # Compact vector speaker icon on left (x=10..25, y=11..27)
        libx.XSetForeground(dpy, nbtn_gc, nmenu_org if is_open else white)
        libx.XFillRectangle(dpy, nbtn_win, nbtn_gc, 10, 15, 5, 8)
        libx.XFillRectangle(dpy, nbtn_win, nbtn_gc, 15, 13, 3, 12)
        libx.XFillRectangle(dpy, nbtn_win, nbtn_gc, 18, 11, 3, 16)
        libx.XFillRectangle(dpy, nbtn_win, nbtn_gc, 23, 14, 2, 10)
        lbl = ('NAV %2d' % v02).encode('ascii') if v02 >= 0 else b'NAV VOL'
        libx.XSetForeground(dpy, nbtn_gc, white)
        libx.XDrawString(dpy, nbtn_win, nbtn_gc, 32, 24, lbl, len(lbl))
        libx.XFlush(dpy)

    def draw_nmenu():
        with _nmenu_lock:
            v02 = state['nmenu_v02']
            v70 = state['nmenu_v70']
            sel_row = state['nmenu_row']
        libx.XSetForeground(dpy, nmenu_gc, nmenu_bg)
        libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, 0, 0, NMENU_W, NMENU_H)
        # Crisp 2px outer border inside [0..440) x [0..224) (border_width=0 -> exact 1:1 hitboxes!)
        libx.XSetForeground(dpy, nmenu_gc, nmenu_hdr)
        libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, 2, 2, NMENU_W - 4, 36)
        libx.XSetForeground(dpy, nmenu_gc, nmenu_org)
        libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, 0, 0, NMENU_W - 1, NMENU_H - 1)
        libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, 1, 1, NMENU_W - 3, NMENU_H - 3)
        htxt = b'STOCK NAVI VOLUME MENU'
        libx.XSetForeground(dpy, nmenu_gc, white)
        libx.XDrawString(dpy, nmenu_win, nmenu_gc, 16, 25, htxt, len(htxt))
        cx, cy, cw, ch = NMENU_CLOSE_RECT
        libx.XSetForeground(dpy, nmenu_gc, nmenu_btn)
        libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, cx, cy, cw, ch)
        libx.XSetForeground(dpy, nmenu_gc, white)
        libx.XDrawString(dpy, nmenu_win, nmenu_gc, cx + 15, cy + 18, b'X', 1)

        rows = (
            (0, NMENU_ROW_Y[0], b'VOICE', b'0x02', v02, nmenu_org),
            (1, NMENU_ROW_Y[1], b'ALERT', b'0x70', v70, nmenu_cyn),
        )
        for ridx, ry, name_b, tag_b, val, acc in rows:
            active = (ridx == sel_row)
            if active:
                libx.XSetForeground(dpy, nmenu_gc, nmenu_hdr)
                libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, 8, ry, NMENU_W - 16, NMENU_ROW_H)
                libx.XSetForeground(dpy, nmenu_gc, acc)
                libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, 8, ry, NMENU_W - 17, NMENU_ROW_H - 1)
                libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, 9, ry + 1, NMENU_W - 19, NMENU_ROW_H - 3)
                libx.XDrawString(dpy, nmenu_win, nmenu_gc, 14, ry + 29, b'>', 1)
            else:
                libx.XSetForeground(dpy, nmenu_gc, nmenu_brd)
                libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, 8, ry, NMENU_W - 17, NMENU_ROW_H - 1)
            # Label & stock mode tag
            libx.XSetForeground(dpy, nmenu_gc, acc if active else white)
            libx.XDrawString(dpy, nmenu_win, nmenu_gc, 26, ry + 29, name_b, len(name_b))
            libx.XSetForeground(dpy, nmenu_gc, nmenu_dim)
            libx.XDrawString(dpy, nmenu_win, nmenu_gc, 26, ry + 49, tag_b, len(tag_b))
            bt = ry + NMENU_BTN_Y_OFF
            # [-] button (exact shared NMENU_MINUS_X..+NMENU_BTN_W)
            libx.XSetForeground(dpy, nmenu_gc, nmenu_btn)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, NMENU_MINUS_X, bt, NMENU_BTN_W, NMENU_BTN_H)
            libx.XSetForeground(dpy, nmenu_gc, acc if active else nmenu_brd)
            libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, NMENU_MINUS_X, bt, NMENU_BTN_W - 1, NMENU_BTN_H - 1)
            libx.XSetForeground(dpy, nmenu_gc, white)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, NMENU_MINUS_X + 22, bt + 22, 18, 4)
            # [+] button (exact shared NMENU_PLUS_X..+NMENU_BTN_W)
            libx.XSetForeground(dpy, nmenu_gc, nmenu_btn)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, NMENU_PLUS_X, bt, NMENU_BTN_W, NMENU_BTN_H)
            libx.XSetForeground(dpy, nmenu_gc, acc if active else nmenu_brd)
            libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, NMENU_PLUS_X, bt, NMENU_BTN_W - 1, NMENU_BTN_H - 1)
            libx.XSetForeground(dpy, nmenu_gc, white)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, NMENU_PLUS_X + 22, bt + 22, 18, 4)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, NMENU_PLUS_X + 29, bt + 15, 4, 18)
            # Value text (centered at 178 + (176 - 42)//2 = 245) & horizontal fill bar [178..354)
            vtxt = ('%2d / 45' % val).encode('ascii') if val >= 0 else b'SYNC...'
            libx.XSetForeground(dpy, nmenu_gc, white if val >= 0 else nmenu_dim)
            libx.XDrawString(dpy, nmenu_win, nmenu_gc, 245, ry + 26, vtxt, len(vtxt))
            bx, by, bw, bh = 178, ry + 38, 176, 16
            libx.XSetForeground(dpy, nmenu_gc, nmenu_trk)
            libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, bx, by, bw, bh)
            if val > 0:
                fw = int(bw * min(val, 45) // 45)
                if fw > 0:
                    libx.XSetForeground(dpy, nmenu_gc, acc)
                    libx.XFillRectangle(dpy, nmenu_win, nmenu_gc, bx, by, fw, bh)
            libx.XSetForeground(dpy, nmenu_gc, acc if active else nmenu_brd)
            libx.XDrawRectangle(dpy, nmenu_win, nmenu_gc, bx, by, bw - 1, bh - 1)
        # Centered footer DIS guide hint (43 chars * 6px = 258px -> x = (440-258)//2 = 91)
        ftxt = b'JOG: +/-   CLICK: VOICE/ALERT   BACK: CLOSE'
        libx.XSetForeground(dpy, nmenu_gc, nmenu_dim)
        libx.XDrawString(dpy, nmenu_win, nmenu_gc, 91, 211, ftxt, len(ftxt))
        libx.XFlush(dpy)

    def poll_navivol_state():
        with _nmenu_lock:
            if state['nmenu_state_reset']:
                state['nmenu_state_reset'] = False
                poll_navivol_state.sig = None
        try:
            st_ns = os.stat(NAVI_VOL_STATE_PATH)
            sig = (st_ns.st_ino, st_ns.st_mtime, st_ns.st_size)
            if sig == poll_navivol_state.sig:
                return False
            poll_navivol_state.sig = sig
            f = open(NAVI_VOL_STATE_PATH, 'r')
            parts = f.read().strip().split()
            f.close()
            if len(parts) < 7:
                return False
            rv02, rv70, rsyn = int(parts[1]), int(parts[2]), int(parts[4])
            ack02, ack70 = int(parts[5]), int(parts[6])
        except Exception:
            return False
        changed = False
        with _nmenu_lock:
            if ack02 >= state['nmenu_s02'] and 0 <= rv02 <= 45 and state['nmenu_v02'] != rv02:
                state['nmenu_v02'] = rv02
                changed = True
            if ack70 >= state['nmenu_s70'] and 0 <= rv70 <= 45 and state['nmenu_v70'] != rv70:
                state['nmenu_v70'] = rv70
                changed = True
            if rsyn and (not state['nmenu_synced']):
                state['nmenu_synced'] = True
                changed = True
        return changed
    poll_navivol_state.sig = None

    # 3. 1x1 override_redirect proxy host window (unique class per mode so stock AppMediaPlayer never fights AppCamera!)
    host_win = libx.XCreateSimpleWindow(dpy, root, 0, 0, 1, 1, 0, black, black)
    libx.XChangeWindowAttributes(dpy, host_win, 1 << 9, ctypes.byref(swa))
    hcls = b'DHSwitchHost' if MODE == 'aa' else (b'DHSwitchHostWC' if MODE == 'wc' else b'DHSwitchHostCP')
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

    our_wins = set([btn_win, vol_win, nvol_win, nbtn_win, nmenu_win, host_win, init_win, marker_win, pnote['win'] or marker_win])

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

    veil = {'wins': {}, 'cls': {}, 'ts': 0.0, 'xe': None, 'voice': False}
    VEIL_CLASSES = ('AppHomeMenu', 'AppNavi', 'AppRadio', 'AppMediaPlayer', 'AppBtPhone')   # never camera, SOS, stand-by
    veil_path = '/tmp/dh-veil-%s' % MODE
    if not veil_disabled():
        try:
            xe = ctypes.CDLL('libXext.so.6')
            xe.XShapeQueryExtension.argtypes = [c_void_p, c_void_p, c_void_p]
            xe.XShapeCombineMask.argtypes = [c_void_p, c_ulong, c_int, c_int, c_int, c_ulong, c_int]
            xe.XShapeCombineRectangles.argtypes = [c_void_p, c_ulong, c_int, c_int, c_int, c_void_p, c_int, c_int, c_int]
            e_a, e_b = c_int(0), c_int(0)
            if xe.XShapeQueryExtension(dpy, ctypes.byref(e_a), ctypes.byref(e_b)):
                veil['xe'] = xe
                _veil_rescue(libx, xe, dpy, log)
        except Exception:
            log('voice veil not available: %s' % sys.exc_info()[1])

    def veil_write():
        veil['ts'] = _mono_time()
        return _write_small(veil_path, '%d %.2f %s\n' % (
            os.getpid(), veil['ts'] + VEIL_VALID_S, ' '.join(['%d' % w for w in veil['wins']])))

    def veil_set(wins, classes, why):
        # classes = the stock screens that must not be drawn now; everything else of the veil becomes visible again
        if veil['xe'] is None:
            return
        back = [w for w in veil['wins'] if veil['wins'][w] not in classes]
        for w in back:
            _veil_shape(libx, veil['xe'], dpy, w, False)
            del veil['wins'][w]
        new = []
        if classes:
            for w in wins:
                if w in veil['wins']:
                    continue
                v_cls = veil['cls'].get(w)
                if v_cls is None:
                    v_pair = x_get_classes(dpy, w)
                    if not (v_pair[0] or v_pair[1]):
                        continue                        # no class yet: asked again in the next round
                    v_cls = [c for c in v_pair if c in VEIL_CLASSES]
                    v_cls = v_cls and v_cls[0] or ''
                    veil['cls'][w] = v_cls
                if v_cls in classes:
                    new.append(w)
                    veil['wins'][w] = v_cls
            for w in list(veil['cls'].keys()):
                if w not in wins:
                    del veil['cls'][w]
                    veil['wins'].pop(w, None)
        if (new or back or not (0.0 <= _mono_time() - veil['ts'] < 2.0)) and veil['wins']:
            if not os.path.exists(veil_path):           # a helper took this process for stuck and made them visible
                new = list(veil['wins'].keys())
            if not veil_write() and new:                # no way back after a crash: do not hide anything
                for w in new:
                    del veil['wins'][w]
                new = []
        for w in new:
            _veil_shape(libx, veil['xe'], dpy, w, True)
        if new or back:
            libx.XFlush(dpy)
        if not veil['wins'] and back:
            try:
                os.unlink(veil_path)
            except Exception:
                pass
        voice = len(classes) > 1
        if voice != veil['voice']:
            veil['voice'] = voice
            log('voice: stock screens %s' % (voice and 'veiled' or 'back (%s)' % why))

    def veil_off(why):
        veil_set((), (), why)
        libx.XFlush(dpy)

    initial_wins = set(query_tree())
    tagged_vaapi = set()
    win_cls_cache = {}
    tailer = LogTailer(DAEMON_LOG) if MODE in ('cp', 'wc') else None

    if MODE in ('aa', 'cp', 'wc'):
        mw = threading.Thread(target=mic_watch_loop)
        mw.setDaemon(True)
        mw.start()
        mt = threading.Thread(target=mic_trace_loop)
        mt.setDaemon(True)
        mt.start()
        ow = threading.Thread(target=_oem_navi_watch_loop)
        ow.setDaemon(True)
        ow.start()
    th = threading.Thread(target=touch_loop)
    th.daemon = True
    th.start()

    btn_mapped = False
    host_mapped = False
    init_mapped = False
    marker_mapped = False
    user_active = False
    bg_stock_wins = set()
    bg_vr_wins = set()
    activate_ts = 0.0
    activate_grace_until = 0.0
    bt_wait_kts = -1.0
    last_vr_intercept_ts = 0.0
    vr_intercept_active = False
    vr_intercept_ts = 0.0
    pre_vr_stock_wins = set()
    last_vr_win_ts = 0.0
    last_standby_ts = 0.0
    bt_vr_intercept_active = False
    bt_vr_intercept_deadline = 0.0
    pre_bt_vr_stock_wins = set()
    bt_st = {'sig': None, 'valid': False, 'vr': 0, 'vr_conf': 0, 'call': 0, 'vr_ts': 0.0, 'vr_end': 0.0}

    def poll_bt_state():
        try:
            stb = os.stat(BT_STATE_PATH)
        except Exception:
            bt_st['sig'] = None
            bt_st['valid'] = False
            bt_st['vr'] = 0
            bt_st['vr_conf'] = 0
            bt_st['call'] = 0
            return
        sig = (stb.st_ino, stb.st_mtime, stb.st_size)
        if sig == bt_st['sig']:
            return
        try:
            f = open(BT_STATE_PATH, 'r')
            parts = f.read().strip().split()
            f.close()
            if len(parts) >= 6:
                bt_st['vr'] = int(parts[1])
                bt_st['call'] = int(parts[2])
                bt_st['vr_ts'] = float(parts[3])
                bt_st['vr_end'] = float(parts[4])
                bt_st['vr_conf'] = int(parts[5])
                bt_st['valid'] = True
                bt_st['sig'] = sig
        except Exception:
            pass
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
    auto_activate_pending = (MODE in ('cp', 'wc') and _cp_log_has_live_phone(DAEMON_LOG))
    camera_resume_pending = False
    camera_resume_at = 0.0
    camera_exit_cls = ''
    was_camera_up = False
    # Phone call: the stock phone screen always comes first. 'block' while the driver needs it, 'back' = return to our
    # picture when it is gone. In the car (3 calls) it opens up to 3.4 s after the first call event, and the stock UI
    # closes it by itself some seconds after the answer, long before the call ends.
    call = {'live': False, 'since': 0.0, 'ended': 0.0, 'seen': False, 'away': 0.0, 'free': True, 'left': 0.0,
            'back': False, 'armed': 0.0, 'hold': 0.0, 'until': 0.0, 'base': '',
            'act': 0.0, 'absorb': 0, 'home': False, 'gap': False, 'pend': False}

    def call_arm(why):
        call['left'] = 0.0
        if 0.0 < call['act'] <= state['last_stock_key_ts']:
            return                      # HOME or MAP since our picture was last wanted: the driver had left it
        if not call['back']:
            log('phone call: %s will come back afterwards (%s)' % (MODE, why))
        call['back'] = True
        call['armed'] = _mono_time()

    def call_update(phone_up, taken):
        """Follow the call. True while the stock phone screen has the right of way. taken: our picture was (about to be) up."""
        now_c = _mono_time()
        live = bool(bt_st['valid'] and bt_st['call'] == 1)
        if call['live'] and (not bt_st['valid']) and now_c - call['since'] < 20.0:
            live = True                 # no information is not the end of a call
            call['gap'] = True
        elif live and call['gap']:
            call['live'] = call['gap'] = False      # after a gap it can be the next call: the phone screen first
        elif not live:
            call['gap'] = False
        if live and not call['live']:
            call['since'] = now_c
            call['seen'] = call['free'] = False
            call['away'] = 0.0
            if call['left'] > 0.0 and 0.0 <= now_c - call['left'] <= 8.0:
                call_arm('phone screen came before the call event')
        elif call['live'] and not live:
            call['ended'] = now_c
            if user_active:
                call['until'] = now_c + 6.0
                call['absorb'] = 2
            log('phone call over')
        call['live'] = live
        if phone_up:
            call['away'] = 0.0
            if live:
                call['seen'] = True
                call['free'] = False
        elif call['away'] <= 0.0:
            call['away'] = now_c
        if live and (not call['free']) and (not phone_up):
            # the phone window came at most 3.7 s after the first event in the car
            tapped = state['trigger_activate'] and now_c - call['since'] >= 5.0 and (0.0 <= now_c - state['last_tap_ts'] <= 1.5)
            # not before 4 s: a phone window of Siri can close while the call screen is still on its way
            if (call['seen'] and now_c - call['away'] >= 1.0 and now_c - call['since'] >= 4.0) or now_c - call['since'] >= 20.0 or tapped:
                call['free'] = True
                log('phone call goes on, its screen is %s' % (call['seen'] and 'closed' or 'not open'))
        block = live and not call['free']
        if block and taken:
            call_arm('call')
        return block

    def call_return_due(ready, other_cls, cls):
        """True once, when our picture may come back. other_cls: screens that must never be covered."""
        if not call['back']:
            return False
        now_c = _mono_time()
        if state['last_stock_key_ts'] >= call['armed']:     # the uptime has steps of 10 ms
            log('phone call: HOME/MAP was pressed, the stock screen stays')
            call['back'] = False
            call['home'] = True
            return False
        if (not call['live']) and now_c - max(call['armed'], call['ended']) > 120.0:
            log('phone call: phone screen still open after 120 s, no return')
            call['back'] = False
            return False
        if call['live'] and not call['free']:
            return False            # it rings, the phone screen is about to open
        if (not ready) or other_cls or now_c < call['hold'] or call['away'] <= 0.0 or now_c - call['away'] < 1.0:
            return False
        if (not call['live']) and 0.0 <= now_c - call['ended'] < 1.2:
            return False
        call['back'] = False
        if call['base'] and cls not in (call['base'], 'AppHomeMenu', 'AppNavi'):
            log('phone call: the driver opened %s, it stays' % cls)     # the stock UI itself goes back to where it was
            return False
        call['until'] = now_c + 6.0
        call['absorb'] = 2
        return True
    aa_manual_exit = False
    cp_unplug_ts = 0.0
    session_lost = False
    wait_limit = 25.0
    last_stock_switch_ts = 0.0
    last_scan_ts = 0.0
    last_btn_raise_ts = 0.0
    last_vol_raise_ts = 0.0
    last_vid_resize_ts = 0.0
    last_gst_scan_ts = 0.0
    gst_scan_cached = False
    vid_lost_since = 0.0
    prev_real_video = 0
    scan_had_xev = True
    last_cls_audit_ts = 0.0
    last_cfg_wake_ts = 0.0
    # X11 passive grab ONLY for the 6 DIS nav keys (Click 82, Back 36, Tilt 72/80/75/77 -> evdev + 8)
    # while AA or CarPlay is visible so clicking DIS never also plays/launches hidden OEM Radio/MediaPlayer!
    # NEVER touches HOME(37), MAP(33), POWER, CAMERA, or evdev EVIOCGRAB; uses GrabModeAsync(1).
    # EVERY way out of AA must end in set_dis_xgrab(False): deactivate(), AppCamera, USB loss, lost video, exit.
    DIS_X11_KEYCODES = (90, 44, 80, 88, 83, 85)
    dis_xgrab_on = [False]
    grabbed_dis_kcs = set()     # keys the X server really gave us (BadAccess: another client already has the key)
    dis_grab_logged = ['']
    dis_key_seen = [False]
    def set_dis_xgrab(want):
        # AA, CarPlay, and Wired CarPlay all own the DIS jog/click/tilt keys while their picture is on screen
        if MODE not in ('aa', 'cp', 'wc'):
            return
        w = bool(want)
        if w and (not state['dis_obs_ready']):
            return
        if w == dis_xgrab_on[0] and (w or (not grabbed_dis_kcs)):
            return
        try:
            if w:
                failed = []
                libx.XSync(dpy, 0)      # flush out errors of earlier requests: they are not ours
                for kc in DIS_X11_KEYCODES:
                    xerr_state['code'] = 0
                    libx.XGrabKey(dpy, kc, 1 << 15, root, 0, 1, 1)  # AnyModifier, GrabModeAsync
                    libx.XSync(dpy, 0)
                    err = xerr_state['code']
                    if err == 0:
                        grabbed_dis_kcs.add(kc)
                    else:
                        failed.append('%d:%s' % (kc, 'BadAccess' if err == 10 else 'error %d' % err))
                dis_xgrab_on[0] = True
                res = 'ok=%s failed=%s' % (sorted(grabbed_dis_kcs), failed)
                if res != dis_grab_logged[0]:       # once per boot, and again only if the outcome changes
                    dis_grab_logged[0] = res
                    log('DIS key grab (X keycode = evdev + 8): %s' % res)
            else:
                if grabbed_dis_kcs:
                    for kc in list(grabbed_dis_kcs):
                        libx.XUngrabKey(dpy, kc, 1 << 15, root)
                        grabbed_dis_kcs.discard(kc)
                    # A key held down right now has an ACTIVE keyboard grab, which XUngrabKey alone does not end
                    libx.XUngrabKeyboard(dpy, 0)
                    libx.XSync(dpy, 0)
                dis_xgrab_on[0] = False
        except Exception:
            log('DIS key grab(%d) error: %s' % (1 if w else 0, sys.exc_info()[1]))

    def note_dis_keypress(ev):
        # First grabbed key press of this boot: proves in the car log that the X11 grab really receives DIS clicks
        if ev.type == 2 and not dis_key_seen[0]:
            dis_key_seen[0] = True
            kc = int(XKeyEvent.from_address(ctypes.addressof(ev)).keycode)
            log('first grabbed DIS KeyPress on root: keycode=%d (evdev %d)' % (kc, kc - 8))

    def dis_absorbs(cls, have_stock_win):
        # Absorb unintended background OEM Home/Navi/Settings pops triggered within 1.8s of DIS input.
        # NEVER absorb AppRadio/AppMediaPlayer/AppCamera/AppPhone/AppBluetooth/AppStandBy/AppDmb/AppMobileTv!
        return cls in ('AppHomeMenu', 'AppNavi', 'AppSettings')

    seen_wins = set()       # (class, name, w, h) of every sizable stock window seen so far: finds the steering VR overlay
    def note_window(c_cls, c_name, attr):
        k = (c_cls, c_name, attr.width, attr.height)
        if k not in seen_wins and len(seen_wins) < 60:
            seen_wins.add(k)
            diag('window first seen: cls=%s name=%s %dx%d+%d+%d' % (c_cls or '-', c_name or '-', attr.width, attr.height, attr.x, attr.y))

    KNOWN_STOCK_CLASSES = set([
        'AppHomeMenu', 'AppNavi', 'AppCamera', 'AppMediaPlayer', 'AppRadio', 'AppSettings',
        'AppStandBy', 'AppPhone', 'AppBtPhone', 'AppBluetooth', 'AppDmb', 'AppMobileTv', 'UIStateManagerDaemon',
        'StatusBar', 'AppStatusBar', 'AppClimate', 'AppVehicle', 'AppBlueLink', 'AppIBox', 'AppVoice', 'AppVR', 'AppSXM',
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

    def set_nvol(on, top_view_win):
        if on and PILL_ENABLED and (not PILL_HIDDEN):
            now_n = time.time()
            state['nvol_visible'] = True
            if (not nvol_mapped) or (top_view_win not in (nvol_win, vol_win, nbtn_win, nmenu_win) and (now_n - last_nvol_raise_ts >= 0.5)):
                libx.XMapRaised(dpy, nvol_win)
                draw_nvol()
                return True, now_n
            return True, last_nvol_raise_ts
        else:
            if nvol_mapped:
                libx.XUnmapWindow(dpy, nvol_win)
            state['nvol_visible'] = False
            return False, last_nvol_raise_ts

    def set_nbtn(on, top_view_win):
        if on and VOL_MENU_ENABLED and (not NBTN_HIDDEN):
            now_nb = time.time()
            state['nbtn_visible'] = True
            if (not nbtn_mapped) or (top_view_win not in (nbtn_win, nmenu_win, vol_win) and (now_nb - last_nbtn_raise_ts >= 0.5)):
                libx.XMapRaised(dpy, nbtn_win)
                draw_nbtn()
                return True, now_nb
            return True, last_nbtn_raise_ts
        else:
            if nbtn_mapped:
                libx.XUnmapWindow(dpy, nbtn_win)
            state['nbtn_visible'] = False
            return False, last_nbtn_raise_ts

    def set_nmenu(on, top_view_win, force_raise=False):
        # Window visibility ONLY (NEVER overwrites state['nmenu_open'] from a stale render snapshot!)
        if on and VOL_MENU_ENABLED:
            now_nm = time.time()
            if (not nmenu_mapped) or force_raise or (top_view_win not in (nmenu_win, vol_win) and (now_nm - last_nmenu_raise_ts >= 0.5)):
                libx.XMapRaised(dpy, nmenu_win)
                draw_nmenu()
                return True, now_nm
            return True, last_nmenu_raise_ts
        else:
            if nmenu_mapped:
                libx.XUnmapWindow(dpy, nmenu_win)
            return False, last_nmenu_raise_ts

    def place_marker(top_stock_win):
        if top_stock_win:
            libx.XMapWindow(dpy, marker_win)
            wc = XWinChanges()
            wc.sibling = top_stock_win
            wc.stack_mode = 0  # Above
            libx.XConfigureWindow(dpy, marker_win, (1 << 5) | (1 << 6), ctypes.byref(wc))
            return True
        return False

    def deactivate(reason, resume_now=True):
        if user_active or host_mapped or init_mapped or marker_mapped:
            log('deactivate: %s' % reason)
            log_alsa_snap('hide')
        set_ui_shown(False)
        veil_off(reason)
        set_dis_xgrab(False)
        bg_vr_wins.clear()
        state['user_active'] = False
        state['send_vr_key'] = False
        state['send_vr_kind'] = 'key'
        if 'AppIBox' in reason:
            voice_request('drop')
        state['send_wc_req_ui'] = False
        state['aa_navi_dirty'] = False
        with _nmenu_lock:
            state['nmenu_open'] = False
            state['nmenu_dirty'] = False
        hide_vol()
        state['nvol_visible'] = False
        state['nbtn_visible'] = False
        if nbtn_mapped: libx.XUnmapWindow(dpy, nbtn_win)
        if nmenu_mapped: libx.XUnmapWindow(dpy, nmenu_win)
        if host_mapped: libx.XUnmapWindow(dpy, host_win)
        if marker_mapped: libx.XUnmapWindow(dpy, marker_win)
        init_res = set_init(False)
        if resume_now:
            resume_appnavi(reason)
        return False, False, init_res, False, False, time.time()

    try:
        while state['running'] and parent_alive():
            check_front_request()
            check_not_shown()
            if veil['wins'] and not state['ui_shown']:
                veil_off('picture not shown')
            # 40ms minimum inter-scan floor caps CPU <2% even under X11 event storms while catching AppCamera <=40ms
            dt_scan = time.time() - last_scan_ts
            scan_gap = 0.005 if veil['voice'] else 0.04     # a stock screen created during the veil is hidden before it is drawn
            if 0.0 <= dt_scan < scan_gap:
                time.sleep(scan_gap - dt_scan)
            last_scan_ts = time.time()

            # Drain X11 events (Expose + ButtonRelease fallback + SubstructureNotify)
            while libx.XPending(dpy) > 0:
                ev = XAnyEvent()
                libx.XNextEvent(dpy, ctypes.byref(ev))
                if ev.window == btn_win:
                    if ev.type == 12:
                        draw_btn()
                    elif ev.type == 5:
                        now_tap = _mono_time()
                        if state['btn_visible'] and (now_tap - state['last_tap_ts'] >= 0.8):
                            state['last_tap_ts'] = now_tap
                            log('floating button X11 ButtonRelease')
                            state['trigger_activate'] = True
                elif ev.window == vol_win and ev.type == 12 and vol_state['mapped']:
                    draw_vol()
                elif pnote['win'] and ev.window == pnote['win'] and ev.type == 12:
                    draw_pnote()
                elif ev.window == nvol_win and ev.type == 12 and nvol_mapped:
                    draw_nvol()
                elif ev.window == nbtn_win and ev.type == 12 and nbtn_mapped:
                    draw_nbtn()
                elif ev.window == nmenu_win and ev.type == 12 and nmenu_mapped:
                    draw_nmenu()
                elif ev.window == root and ev.type == 2:
                    note_dis_keypress(ev)

            # Tail dhcp.log / dhwc.log chronologically for CarPlay Exit, iPhone disconnect, & fresh iPhone connect/streaming
            cp_ev = ''
            if tailer is not None:
                for line in tailer.poll_lines():
                    if re.search(r'\bdongle command 3\b', line):
                        cp_ev = 'exit_manual'
                    elif ('phone unplugged' in line) or ('phone disconnected' in line) or (MODE == 'wc' and 'session ended' in line):
                        cp_ev = 'unplugged'
                    elif ('phone plugged' in line) or ('carplay connected' in line) or ('phase 8 (streaming)' in line):
                        cp_ev = 'plugged'
            cp_exit_requested = (cp_ev in ('exit_manual', 'unplugged'))
            cp_exit_manual = (cp_ev == 'exit_manual')
            cp_phone_plugged = (cp_ev == 'plugged')
            if cp_exit_requested and MODE in ('cp', 'wc'):
                # Clear pending auto-activate / camera-resume immediately before any early continue!
                auto_activate_pending = False
                camera_resume_pending = False
                camera_resume_at = 0.0
                call['back'] = False
                if cp_exit_manual:
                    aa_manual_exit = True
                else:
                    cp_unplug_ts = time.time()
            elif cp_phone_plugged and MODE in ('cp', 'wc'):
                # Clear aa_manual_exit ONLY after genuine >=5s disconnect/unplug (never override deliberate DIS HOME exit!)
                if cp_unplug_ts > 0.0 and (time.time() - cp_unplug_ts >= 5.0):
                    aa_manual_exit = False
                cp_unplug_ts = 0.0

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
                            log_alsa_snap('usb gone')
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
            usb_just_dropped = False
            if prev_connected and (not connected):
                auto_activate_pending = False
                camera_resume_pending = False
                camera_resume_at = 0.0
                call['back'] = False
                aa_manual_exit = False
                session_lost = False
                usb_just_dropped = True
            prev_connected = connected

            if not connected:
                set_pnote(False)
                set_dis_xgrab(False)
                _usb_tuned.clear()
                if user_active or state['ui_shown'] or btn_mapped or nvol_mapped or nbtn_mapped or nmenu_mapped or host_mapped or init_mapped or vol_state['mapped']:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('USB disconnected')
                    vid_lost_since = 0.0
                    vr_intercept_active = False
                    bt_vr_intercept_active = False
                    btn_mapped, last_btn_raise_ts = set_btn(False, 0)
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, 0)
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, 0)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, 0)
                    state['trigger_activate'] = False
                    state['trigger_deactivate'] = False
                    stock_dismissed = False
                    libx.XSync(dpy, 0)
                if usb_just_dropped:
                    dump_dmesg_usb('usb_drop')
                    log_alsa_snap('usb drop')
                poll_bt_state()
                call_update(False, False)
                call['back'] = False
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
            # Scan /proc for gst-launch at 5Hz (0.2s) ONLY while user_active awaits first video window; keep 1Hz otherwise!
            need_gst_scan = (user_active or (not stock_dismissed)) and (prev_real_video == 0)
            if need_gst_scan:
                gst_iv = 0.2 if user_active else 1.0
                if (now_usb - last_gst_scan_ts >= gst_iv) or (now_usb < last_gst_scan_ts):
                    last_gst_scan_ts = now_usb
                    gst_scan_cached = has_gst_process()
                gst_running = gst_scan_cached
            else:
                gst_running = False

            real_video = 0
            real_video_viewable = False
            real_video_top = False
            stock_media_up = False
            home_up = False
            top_stock_cls = ''
            camera_up = False
            cur_vr_wins = []
            vr_above_marker = False
            cur_stock_full = []
            stock_above_marker = False
            seen_marker = False
            do_cls_audit = (now_usb - last_cls_audit_ts >= 1.0) or (now_usb < last_cls_audit_ts)
            if do_cls_audit:
                last_cls_audit_ts = now_usb

            for w in wins:
                if w == marker_win:
                    if marker_mapped:
                        seen_marker = True
                    continue
                if w in our_wins:
                    if (w == btn_win and btn_mapped) or (w == vol_win and vol_state['mapped']) or (w == nvol_win and nvol_mapped) or (w == nbtn_win and nbtn_mapped) or (w == nmenu_win and nmenu_mapped) or (pnote['kind'] and w == pnote['win']):
                        top_view_win = w
                    continue
                attr = XWinAttr()
                if not libx.XGetWindowAttributes(dpy, w, ctypes.byref(attr)):
                    continue
                viewable = (attr.map_state == 2)
                if viewable:
                    top_view_win = w

                # SAFETY-CRITICAL: Re-query WM_CLASS uncached on any X11 hierarchy event (scan_had_xev, which
                # wakes immediately on AppCamera Map/Create/Configure), on unknown/non-stock/AppCamera windows,
                # and on every 1 Hz audit; reuse cache on quiet idle ticks to save ~15% Atom CPU + Xorg load.
                is_full = (attr.width >= SCR_W - 80 and attr.height >= SCR_H - 40)
                cached_pair = win_cls_cache.get(w)
                need_fresh_cls = (
                    (not cached_pair) or scan_had_xev or do_cls_audit
                    or ('AppCamera' in cached_pair)
                    or (cached_pair[0] not in KNOWN_STOCK_CLASSES and cached_pair[1] not in KNOWN_STOCK_CLASSES)
                )
                wpair = None if (viewable and is_full and need_fresh_cls) else cached_pair
                if not wpair:
                    c_cls, c_name = x_get_classes(dpy, w)
                    if c_cls or c_name:
                        wpair = (c_cls, c_name)
                        win_cls_cache[w] = wpair
                    else:
                        wpair = ('', '')
                c_cls, c_name = wpair
                wcls = c_cls or c_name
                if viewable and attr.width >= 200 and attr.height >= 60:
                    note_window(c_cls, c_name, attr)

                # Skip XFetchName ONLY for known OEM stock window classes (never blinds gst-launch windows that set WM_CLASS!)
                if wcls and ((c_cls in KNOWN_STOCK_CLASSES) or (c_name in KNOWN_STOCK_CLASSES)):
                    if viewable:
                        if c_cls == 'AppCamera' or c_name == 'AppCamera':
                            camera_up = True
                        elif (c_cls in ('AppVR', 'AppVoice') or c_name in ('AppVR', 'AppVoice')) and attr.width >= 200 and attr.height >= 100:
                            cur_vr_wins.append(w)
                            if seen_marker:
                                vr_above_marker = True
                        elif (c_cls == 'AppMediaPlayer' or c_name == 'AppMediaPlayer') and MODE == 'cp':
                            stock_media_up = True
                        if attr.width >= SCR_W and attr.height >= SCR_H:
                            cur_stock_full.append(w)
                            top_stock_cls = wcls
                            real_video_top = False
                            if seen_marker:
                                stock_above_marker = True
                    continue

                # Classless or non-OEM window (could be gst-launch / alternate video sink / unnamed stock surface)
                # SAFETY-CRITICAL: Never rename unnamed ('') windows as gst-launch (prevents mistaking early AppCamera!)
                wname = x_fetch_name(dpy, w)

                if viewable and gst_running and wname and (w not in initial_wins) and (w not in tagged_vaapi):
                    wnl = wname.lower()
                    is_gst_like = ('vaapi' in wnl) or ('gstreamer' in wnl) or ('mixvideo' in wnl) or (wnl.startswith('gst'))
                    if is_gst_like and (not wname.startswith('gst-launch')) and attr.width >= 320 and attr.height >= 240:
                        libx.XStoreName(dpy, w, b'gst-launch-0.10')
                        libx.XMoveResizeWindow(dpy, w, 0, 0, SCR_W, SCR_H)
                        tagged_vaapi.add(w)
                        wname = 'gst-launch-0.10'
                        log('tagged gstreamer window 0x%x as gst-launch-0.10' % w)

                if wname.startswith('gst-launch') and attr.width >= 320 and attr.height >= 240:
                    real_video = w
                    real_video_viewable = viewable
                    real_video_top = viewable
                    if viewable and (attr.x != 0 or attr.y != 0 or attr.width != SCR_W or attr.height != SCR_H):
                        now_r = time.time()
                        if now_r - last_vid_resize_ts >= 1.0:
                            libx.XMoveResizeWindow(dpy, w, 0, 0, SCR_W, SCR_H)
                            last_vid_resize_ts = now_r
                elif viewable and attr.width >= SCR_W and attr.height >= SCR_H:
                    cur_stock_full.append(w)
                    top_stock_cls = wcls
                    real_video_top = False
                    if seen_marker:
                        stock_above_marker = True

            home_up = (top_stock_cls == 'AppHomeMenu')
            if top_stock_cls == 'AppStandBy':
                last_standby_ts = time.time()
            prev_real_video = real_video
            if cp_phone_plugged and MODE in ('cp', 'wc') and (not aa_manual_exit) and (not user_active) and (not stock_media_up) and (not camera_resume_pending):
                auto_activate_pending = True

            # Voice veil: from the key (or the phone's own start) until 4 s after the end, only while our picture is shown.
            # The phone window is veiled the whole time the picture is shown, because the phone can start Siri by itself.
            # A real call, the camera, SOS, a hard key or any other exit ends it (deactivate() -> veil_off()).
            poll_bt_state()
            now_w = time.time()
            mono_w = _mono_time()
            if (state['ui_shown'] and user_active and (not camera_up) and (top_stock_cls != 'AppIBox')
                    and (not state['trigger_deactivate']) and bt_st['call'] == 0
                    and (not (0.0 <= now_w - state['last_unhandled_key_ts'] <= 2.0))):
                if (0.0 <= now_w - state['vr_key_ts'] <= 6.0 or vr_intercept_active or bt_vr_intercept_active or
                        bt_st['vr'] == 1 or (bt_st['vr_end'] > 0.0 and 0.0 <= mono_w - bt_st['vr_end'] <= 4.0)):
                    veil_set(wins, VEIL_CLASSES, '')
                else:
                    if veil['voice'] and real_video and real_video_viewable and (not real_video_top) and top_stock_cls in VEIL_CLASSES:
                        libx.XMapRaised(dpy, real_video)    # our picture first, then the stock screens below it
                        real_video_top = True
                    veil_set(wins, ('AppBtPhone',), 'voice over')
            elif veil['wins']:
                veil_off('camera' if camera_up else 'stock screen needed')

            # SAFETY-CRITICAL: Always yield immediately to Rearview Backup Camera (AppCamera):
            # drop touch grab + unmap ALL overlays + XSync FIRST, THEN resume opt-in AppNavi!
            if camera_up:
                set_ui_shown(False)
                if real_video and real_video_viewable:
                    # Uncover the camera picture first: the DIS grab release waits for an X round trip
                    libx.XUnmapWindow(dpy, real_video)
                    libx.XFlush(dpy)
                if pnote['kind']:
                    set_pnote(False)
                    libx.XFlush(dpy)
                set_dis_xgrab(False)
                camera_resume_at = 0.0
                if not was_camera_up:
                    recent_sw = (0.0 <= time.time() - last_stock_switch_ts <= 1.5) and (not aa_manual_exit)
                    if user_active or recent_sw or (MODE in ('aa', 'cp', 'wc') and auto_activate_pending):
                        camera_resume_pending = True
                        auto_activate_pending = False
                        log('AppCamera entered: armed auto-resume to %s after reverse' % MODE)
                    was_camera_up = True
                elif MODE in ('aa', 'cp', 'wc') and auto_activate_pending:
                    # Phone connected mid-reverse: convert to camera-resume so 0.6s V4L2 settle is honored!
                    camera_resume_pending = True
                    auto_activate_pending = False
                    log('AppCamera active on %s connect: armed 0.6s post-reverse auto-resume' % MODE)
                if user_active or state['ui_shown'] or host_mapped or init_mapped or btn_mapped or nvol_mapped or nbtn_mapped or nmenu_mapped or vol_state['mapped'] or (real_video and real_video_viewable):
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('AppCamera active', resume_now=False)
                    vid_lost_since = 0.0
                    vr_intercept_active = False
                    bt_vr_intercept_active = False
                    btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                    state['trigger_activate'] = False
                    state['trigger_deactivate'] = False
                    libx.XSync(dpy, 0)
                resume_appnavi('AppCamera active')
                # Keep following a call: it can end, or the next one can start, or its screen can close below the camera
                below_cam = [win_cls_cache.get(w, ('', '')) for w in cur_stock_full if 'AppCamera' not in win_cls_cache.get(w, ('', ''))]
                call_update(bool(below_cam) and below_cam[-1][0] in ('AppBtPhone', 'AppPhone'), False)
                time.sleep(0.04)
                continue

            if was_camera_up:
                was_camera_up = False
                call['hold'] = _mono_time() + 1.8
                if camera_resume_pending:
                    camera_resume_at = time.time() + 1.8
                    camera_exit_cls = top_stock_cls

            # The notice never covers a call, SOS or the standby screen, and never the phone picture
            set_pnote((not state['ui_shown']) and (not (real_video and real_video_viewable)) and bt_st['call'] == 0 and
                      top_stock_cls not in ('AppBtPhone', 'AppPhone', 'AppStandBy', 'AppIBox'),
                      bool(cur_stock_full) and top_view_win == cur_stock_full[-1])

            if (not stock_media_up) and (call['free'] or not call['live']):
                stock_dismissed = False

            # SAFETY-CRITICAL (Codex P0-4): Unconditional real-call priority BEFORE camera-resume,
            # auto-activate, trigger_activate, or activation grace! Real phone calls ALWAYS win.
            poll_bt_state()
            phone_up = top_stock_cls in ('AppBtPhone', 'AppPhone')
            if (user_active or state['ui_shown']) and top_stock_cls and (not call['live']) and top_stock_cls not in (
                    'AppBtPhone', 'AppPhone', 'AppVR', 'AppCamera', 'AppIBox', 'AppStandBy'):
                call['base'] = top_stock_cls
            if state['ui_shown'] and (not state['trigger_deactivate']) and _mono_time() - state['last_stock_key_ts'] > 1.0:
                call['act'] = _mono_time()
            if auto_activate_pending and not call['pend']:
                call['act'] = _mono_time()      # a new connection wants the picture, whatever key came before it
            call['pend'] = auto_activate_pending
            call_block = call_update(phone_up, (not cp_exit_requested) and (user_active or auto_activate_pending or camera_resume_pending or
                           (stock_media_up and not stock_dismissed)))
            if call_block:
                auto_activate_pending = False
                camera_resume_pending = False
                camera_resume_at = 0.0
                state['trigger_activate'] = False
                bt_vr_intercept_active = False
                bt_vr_intercept_deadline = 0.0
                if user_active or state['ui_shown']:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('real BT call active')
                    vid_lost_since = 0.0
                    vr_intercept_active = False
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                    last_stock_switch_ts = last_deactivate_ts
                if stock_media_up:
                    stock_dismissed = True
                    video_was_live = False
                    vid_lost_since = 0.0
                    set_ui_shown(False)
                    set_dis_xgrab(False)

            if call['back'] and user_active:
                call['back'] = False
            elif call_return_due((not phone_up) and bool(cur_stock_full) and usb_miss_since == 0.0 and not camera_resume_pending,
                                 top_stock_cls in ('AppIBox', 'AppStandBy', 'AppCamera'), top_stock_cls):
                log('phone screen gone -> back to %s (call %s)' % (MODE, call['live'] and 'goes on' or 'over'))
                aa_manual_exit = False
                stock_dismissed = False
                if not stock_media_up:
                    state['trigger_activate'] = True
            if call['home']:
                call['home'] = False
                aa_manual_exit = True       # like HOME on our picture: a later phone message does not bring it back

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

            # Handle clean exit requested by DIS HOME / MAP hard key (both button-activated and OEM Media-hosted CP!)
            if state['trigger_deactivate']:
                state['trigger_deactivate'] = False
                if user_active:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                        state['deactivate_reason'] or 'DIS HOME key')
                    vid_lost_since = 0.0
                    vr_intercept_active = False
                    bt_vr_intercept_active = False
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                    aa_manual_exit = True
                if stock_media_up:
                    stock_dismissed = True
                    video_was_live = False
                    vid_lost_since = 0.0
                    set_ui_shown(False)
                    set_dis_xgrab(False)

            # Auto-activate AA/CarPlay once on fresh LIVE connect (usb_miss_since == 0.0 prevents dead-bus thrashing!)
            if auto_activate_pending and cur_stock_full and top_stock_cls != 'AppIBox' and (not phone_up) and (not camera_resume_pending) and (usb_miss_since == 0.0):
                if (not user_active) and (not stock_media_up):
                    log('auto-activating %s on connect' % MODE)
                    state['trigger_activate'] = True
                auto_activate_pending = False

            # Handle floating button / auto-resume activation (keep 0.5s cooldown on AA so aahu clears dismissed=0; 0.25s on CP/WC)
            just_activated = False
            act_cd = 0.25 if MODE in ('cp', 'wc') else 0.5
            if top_stock_cls == 'AppIBox' or call_block:     # also a tap that comes in during this pass
                state['trigger_activate'] = False
            elif state['trigger_activate']:
                if user_active:
                    state['trigger_activate'] = False
                elif not (0.0 <= time.time() - last_deactivate_ts < act_cd):     # also when the clock was set back
                    state['trigger_activate'] = False
                    log('activating %s via switch/auto' % MODE)
                    log_alsa_snap('activate')
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    user_active = True
                    state['user_active'] = True
                    just_activated = True
                    call['act'] = _mono_time()
                    last_gst_scan_ts = 0.0
                    vr_intercept_active = False
                    bt_vr_intercept_active = False
                    aa_manual_exit = False
                    video_was_live = False
                    vid_lost_since = 0.0
                    activate_ts = time.time()
                    activate_grace_until = activate_ts + 0.35
                    wait_limit = 45.0 if session_lost else 25.0
                    session_lost = False
                    init_start_ts = 0.0
                    init_pulsed = False
                    init_pulse_resume_at = 0.0
                    bg_stock_wins = set(cur_stock_full)
                    bg_vr_wins = set(cur_vr_wins)
                    if MODE == 'wc':
                        state['send_wc_req_ui'] = True
                    btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    marker_mapped = place_marker(cur_stock_full[-1] if cur_stock_full else 0)
                    libx.XMapRaised(dpy, host_win)
                    host_mapped = True

            # Detect stock UI switch while user_active
            if user_active and (not just_activated):
                mono_bt = _mono_time()
                if bt_vr_intercept_active:
                    if bt_st['vr_conf'] == 1:
                        # the confirmation often comes a moment after the window (0.16 s in the car): full time from there
                        bt_vr_intercept_deadline = max(bt_vr_intercept_deadline, bt_st['vr_ts'] + BT_VR_CAP_S)
                    expired_bt_vr = (not bt_st['valid']) or (mono_bt >= bt_vr_intercept_deadline) or (
                        bt_st['vr'] == 0 and (bt_st['vr_end'] <= 0.0 or (mono_bt - bt_st['vr_end']) > 4.0))
                    if expired_bt_vr:
                        bt_vr_intercept_active = False
                        bt_vr_intercept_deadline = 0.0
                        if top_stock_cls == 'AppBtPhone' and bt_st['valid'] and bt_st['call'] == 0:
                            # No call: the stock window is only a left-over of the voice session. Our picture stays.
                            log('BT Siri over, AppBtPhone left in the background')
                            if (not camera_up) and state['ui_shown'] and real_video and real_video_viewable and (not real_video_top):
                                libx.XMapRaised(dpy, real_video)
                                real_video_top = True
                        elif top_stock_cls == 'AppBtPhone':
                            user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                                'BT Siri intercept expired (AppBtPhone visible)')
                            call_arm('voice screen')
                            vid_lost_since = 0.0
                            vr_intercept_active = False
                            nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                            nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                            nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                            last_stock_switch_ts = last_deactivate_ts
                            continue
                    elif top_stock_cls == 'AppBtPhone' and bt_st['call'] == 0:
                        if (not camera_up) and state['ui_shown'] and real_video and real_video_viewable and (not real_video_top):
                            libx.XMapRaised(dpy, real_video)
                            real_video_top = True
                cur_set = set(cur_stock_full)
                stock_changed = (cur_set != bg_stock_wins) or stock_above_marker
                if stock_changed and (time.time() < activate_grace_until) and (top_stock_cls not in ('AppHomeMenu', 'AppBtPhone', 'AppPhone', 'AppCamera', 'AppIBox')):
                    # Stock window finishing settle during first 350ms after activation (never absorb HOME or Phone!)
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                cur_vr_set = set(cur_vr_wins)
                vr_edge = (bool(cur_vr_set - bg_vr_wins) or vr_above_marker)
                now_vr = time.time()
                def _eval_bt_siri(mb):
                    if (not bt_st['valid']) or bt_st['call'] != 0:
                        return False, False
                    vr_cap = BT_VR_CAP_S if bt_st['vr_conf'] else 5.0
                    win = (
                        (bt_st['vr'] == 1 and bt_st['vr_ts'] > 0.0 and 0.0 <= (mb - bt_st['vr_ts']) <= vr_cap) or
                        (bt_st['vr_conf'] == 1 and bt_st['vr_ts'] > 0.0 and 0.0 <= (mb - bt_st['vr_ts']) <= 4.0))
                    post = win or (bt_st['vr_end'] > 0.0 and 0.0 <= (mb - bt_st['vr_end']) <= 4.0)
                    return win, post
                bt_siri_window, bt_siri_post = _eval_bt_siri(mono_bt)
                with _vr_lock:
                    vr_kts = state['vr_key_ts']
                    vr_pend = state['vr_pending_absorb']
                # Window before state: AppBtPhone opens up to 0.2 s before the watcher hears whether it is Siri (key or
                # started on the phone) or a call. It is veiled, so wait up to 0.4 s (not after a hard key: PHONE button).
                recent_key_w = (0.0 <= now_vr - state['last_unhandled_key_ts'] <= 2.0)
                if stock_changed and top_stock_cls == 'AppBtPhone' and (not bt_siri_window) and (not (bt_st['valid'] and bt_st['call'] == 1)) and bt_st['valid'] and (not recent_key_w) and (
                        not (0.0 <= now_vr - bt_wait_kts < 3.0)):
                    bt_wait_kts = now_vr
                    for _bw in range(8):
                        time.sleep(0.05)
                        poll_bt_state()
                        mono_bt = _mono_time()
                        bt_siri_window, bt_siri_post = _eval_bt_siri(mono_bt)
                        if bt_siri_window or (bt_st['valid'] and bt_st['call'] == 1):
                            break
                    continue
                if vr_intercept_active:
                    if cur_vr_wins:
                        vr_intercept_ts = now_vr
                        # Keep CarPlay/AA video raised above stock AppVR if AppVR re-raises itself!
                        if (not camera_up) and state['ui_shown'] and real_video and real_video_viewable and (not real_video_top):
                            libx.XMapRaised(dpy, real_video)
                            real_video_top = True
                    elif not (0.0 <= now_vr - vr_intercept_ts <= 12.0):
                        vr_intercept_active = False
                vr_recent = vr_pend and (0.0 <= now_vr - vr_kts <= 10.0)
                recent_unhandled_key = (0.0 <= now_vr - state['last_unhandled_key_ts'] <= 2.0)
                if cur_vr_wins:
                    last_vr_win_ts = now_vr
                # The stock UI goes to its home (or last) screen when AppVR starts, is cancelled or ends. Nobody asked for
                # that screen: the real HOME/MAP keys set trigger_deactivate and clear vr_pending_absorb.
                vr_back = (vr_recent or (0.0 <= now_vr - last_vr_win_ts <= 4.0)) and (not recent_unhandled_key) and (
                    top_stock_cls in ('AppHomeMenu', 'AppNavi', 'AppRadio', 'AppMediaPlayer', 'AppVR', 'AppVoice'))
                # Boot: AppStandBy gives way to the home screen after the phone was already activated, before any picture.
                boot_switch = (not state['ui_shown']) and (not video_was_live) and (not recent_unhandled_key) and (
                    top_stock_cls == 'AppHomeMenu' or (top_stock_cls in ('AppNavi', 'AppRadio', 'AppMediaPlayer') and
                                                       0.0 <= now_vr - last_standby_ts <= 8.0))
                non_vr_switch = (stock_changed and top_stock_cls not in ('', 'AppVR', 'AppVoice'))
                if (not non_vr_switch) and MODE in ('aa', 'cp', 'wc') and state['ui_shown'] and (vr_edge or (stock_changed and top_stock_cls in ('AppVR', 'AppVoice'))):
                    # Steering-wheel Voice button opened stock AppVR/AppVoice while AA/CarPlay active:
                    # 6.0s cooldown vs event1 key 59 so one press NEVER fires Siri/Gemini twice!
                    if not vr_intercept_active:
                        pre_vr_stock_wins = set(bg_stock_wins)
                        vr_intercept_active = True
                    vr_intercept_ts = now_vr
                    fire_x_vr = False
                    with _vr_lock:
                        if (not state['vr_key_seen']) and (not (0.0 <= now_vr - max(last_vr_intercept_ts, state['vr_key_ts']) < 6.0)):
                            last_vr_intercept_ts = now_vr
                            state['vr_key_ts'] = now_vr
                            state['send_vr_key'] = True
                            state['send_vr_kind'] = 'key'
                            state['vr_pending_absorb'] = True
                            fire_x_vr = True
                    if fire_x_vr:
                        log('steering VR intercepted (cls=%s vr_edge=%d)' % (top_stock_cls or 'AppVR', 1 if vr_edge else 0))
                        wake_touch()
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    bg_vr_wins = cur_vr_set
                    top_m = cur_vr_wins[-1] if (vr_above_marker and cur_vr_wins) else (cur_stock_full[-1] if cur_stock_full else 0)
                    if top_m:
                        marker_mapped = place_marker(top_m)
                    stock_changed = False
                elif stock_changed and MODE in ('aa', 'cp', 'wc') and state['ui_shown'] and (not camera_up) and (not state['trigger_deactivate']) and (
                        top_stock_cls == 'AppBtPhone') and (bt_siri_window or (bt_siri_post and not recent_unhandled_key)):
                    # iPhone BT HFP Siri opened stock AppBtPhone listening window (afw id=2000 src=8, bt_call=0):
                    # keep CarPlay/AA on top; a real call (bt_call=1) always wins. The window may also come once more
                    # just after the end (0.5 s in the car), e.g. when the voice key is pressed a second time.
                    if not bt_vr_intercept_active:
                        pre_bt_vr_stock_wins = set(bg_stock_wins)
                        bt_vr_intercept_active = True
                        bt_vr_intercept_deadline = mono_bt + (BT_VR_CAP_S if bt_st['vr_conf'] else 5.0)
                    log('absorbed BT Siri AppBtPhone popup (bt_vr=%d conf=%d bt_call=%d); keeping %s on top' % (
                        bt_st['vr'], bt_st['vr_conf'], bt_st['call'], MODE))
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                elif stock_changed and (not camera_up) and (not state['trigger_deactivate']) and (not recent_unhandled_key) and (
                        bt_vr_intercept_active or bt_siri_post) and bt_st['valid'] and (bt_st['call'] == 0) and (
                        top_stock_cls not in ('AppCamera', 'AppBtPhone', 'AppPhone', 'AppStandBy')) and (
                        (bt_vr_intercept_active and bool(pre_bt_vr_stock_wins) and (cur_set == pre_bt_vr_stock_wins)) or
                        (top_stock_cls in ('AppNavi', 'AppMediaPlayer', 'AppRadio', 'AppHomeMenu') and bt_siri_window) or
                        ((not home_up) and top_stock_cls in ('AppNavi', 'AppMediaPlayer', 'AppRadio') and bt_siri_post)):
                    # UISM closed BT Siri AppBtPhone (or transitioned between AppVR/AppHomeMenu/AppNavi/AppBtPhone during Siri)
                    # and restored the background stock app: keep CarPlay/AA on top! (Blocked if any unhandled hard key pressed!)
                    log('absorbed post-BT-Siri stock return (cls=%s bt_vr=%d)' % (top_stock_cls or 'pre-siri', bt_st['vr']))
                    if bt_st['vr'] == 0 and (cur_set == pre_bt_vr_stock_wins):
                        bt_vr_intercept_active = False
                        bt_vr_intercept_deadline = 0.0
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                elif stock_changed and (not camera_up) and (not state['trigger_deactivate']) and (
                        top_stock_cls not in ('AppCamera', 'AppBtPhone', 'AppPhone', 'AppStandBy')) and (
                        ((not home_up) and (top_stock_cls in ('AppNavi', 'AppVR', 'AppVoice')) and (
                            vr_recent or (vr_intercept_active and (cur_set - cur_vr_set) == pre_vr_stock_wins))) or
                        vr_back or
                        (vr_intercept_active and bool(pre_vr_stock_wins) and ((cur_set - cur_vr_set) == pre_vr_stock_wins))):
                    # Stock AppVR opened/closed in background and UISM returned to pre-VR stock screen
                    # (covers AppHomeMenu, AppNavi, AppRadio, AppMediaPlayer, etc., including 30ms overlap
                    # where stock app rises before AppVR unmaps; explicit DIS HOME key 37 sets trigger_deactivate).
                    # NEVER absorb AppCamera/AppBtPhone/AppPhone/AppStandBy!
                    log('absorbed post-VR background stock return (cls=%s)' % (top_stock_cls or 'pre-vr'))
                    if not cur_vr_wins and (not bt_siri_window):
                        vr_intercept_active = False
                        with _vr_lock:
                            if not (0.0 <= now_vr - state['vr_key_ts'] <= 2.5):
                                state['vr_pending_absorb'] = False
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                elif stock_changed and call['absorb'] > 0 and _mono_time() < call['until'] and (not camera_up) and (not state['trigger_deactivate']) and (
                        not recent_unhandled_key) and state['last_hw_key_ts'] < call['until'] - 6.0 and top_stock_cls in (
                        'AppHomeMenu', 'AppNavi', 'AppRadio', 'AppMediaPlayer'):
                    call['absorb'] -= 1
                    log('absorbed stock return after the phone call (cls=%s)' % top_stock_cls)
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                elif stock_changed and MODE == 'wc' and boot_switch and (not camera_up) and (not state['trigger_deactivate']):
                    log('stock UI reached %s before the first picture: wc stays activated' % top_stock_cls)
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                elif stock_changed and MODE in ('aa', 'cp', 'wc') and state['ui_shown'] and dis_absorbs(top_stock_cls, bool(cur_stock_full)) and (0.0 <= time.time() - state['last_dis_input_ts'] <= 3.0):
                    # DIS jog click/back/tilt also reached a hidden background OEM app (car log showed 1.81s launch!): keep AA/CP on top.
                    # Only while AA/CP is on screen: during the 3s grace the driver sees, and controls, the stock UI.
                    log('absorbed background stock switch (cls=%s) within 3.0s of DIS input' % (top_stock_cls or 'unknown'))
                    if real_video and real_video_viewable:
                        libx.XMapRaised(dpy, real_video)
                        real_video_top = True
                    with _navi_lock:
                        navi_state['hold'] = 0.0
                    bg_stock_wins = cur_set
                    if cur_stock_full:
                        marker_mapped = place_marker(cur_stock_full[-1])
                    stock_changed = False
                bg_vr_wins = cur_vr_set
                if stock_changed:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                        'stock UI switched (cls=%s)' % (top_stock_cls or 'unknown'))
                    vid_lost_since = 0.0
                    vr_intercept_active = False
                    bt_vr_intercept_active = False
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                    last_stock_switch_ts = last_deactivate_ts
                    if phone_up:
                        call['left'] = _mono_time()
                        if call['live'] or not recent_unhandled_key:
                            call_arm('phone screen')        # not when the driver opened it with a key and no call is on
                    if home_up:
                        aa_manual_exit = True
                elif cp_exit_requested:
                    user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                        'CarPlay Exit icon (C_HOSTUI=3)' if cp_exit_manual else 'CarPlay phone disconnected')
                    vid_lost_since = 0.0
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                    aa_manual_exit = cp_exit_manual
                elif video_was_live and (not real_video_viewable):
                    # Real AA Exit unmaps video (real_video != 0); decoder restart/fallback destroys window (real_video == 0).
                    # Hold host_win + init_win for up to 3.0s on real_video == 0 so fallback recovers seamlessly!
                    if real_video != 0:
                        vid_lost_since = 0.0
                        user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                            'video unmapped (%s)' % ('AA Exit pressed' if MODE == 'aa' else 'decoder hidden'))
                        vr_intercept_active = False
                        bt_vr_intercept_active = False
                        nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                        nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                        nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                        if MODE == 'aa':
                            aa_manual_exit = True
                    else:
                        now_vl = time.time()
                        if vid_lost_since <= 0.0 or now_vl < vid_lost_since:
                            vid_lost_since = now_vl
                            # No picture, no input: the driver sees the stock UI now, so touch, DIS keys, and opt-in
                            # AppNavi must be restored at once. Only host_win + init_win stay up for aahu recovery.
                            set_ui_shown(False)
                            set_dis_xgrab(False)
                            resume_appnavi('video lost grace')
                            hide_vol()
                            nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                            nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                            nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                            libx.XFlush(dpy)
                            log('video window disappeared -> holding host for 3.0s decoder-recovery grace')
                        elif now_vl - vid_lost_since >= 3.0:
                            vid_lost_since = 0.0
                            user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                                '%s session dropped' % MODE.upper())
                            vr_intercept_active = False
                            bt_vr_intercept_active = False
                            nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                            nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                            nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                            if MODE in ('aa', 'cp', 'wc'):
                                session_lost = True
                                if MODE == 'aa' or (not aa_manual_exit):
                                    auto_activate_pending = True
                elif real_video_viewable:
                    vid_lost_since = 0.0

            if stock_media_up and (not user_active):
                if cp_exit_requested:
                    stock_dismissed = True
                    video_was_live = False
                    vid_lost_since = 0.0
                    resume_appnavi('CarPlay media exit')
                elif video_was_live and (not real_video_viewable):
                    if real_video != 0:
                        stock_dismissed = True
                        video_was_live = False
                        vid_lost_since = 0.0
                        resume_appnavi('CarPlay media unmapped')
                    else:
                        now_vl = time.time()
                        if vid_lost_since <= 0.0 or now_vl < vid_lost_since:
                            vid_lost_since = now_vl
                            set_ui_shown(False)
                            set_dis_xgrab(False)
                            resume_appnavi('CP media video lost grace')
                            hide_vol()
                            nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                            nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                            libx.XFlush(dpy)
                            log('CP media video disappeared -> holding host for 3.0s decoder-recovery grace')
                        elif now_vl - vid_lost_since >= 3.0:
                            vid_lost_since = 0.0
                            stock_dismissed = True
                            video_was_live = False
                elif real_video_viewable:
                    vid_lost_since = 0.0

            want_video = (not camera_resume_pending) and top_stock_cls != 'AppIBox' and (user_active or (
                stock_media_up and (not stock_dismissed) and (not call_block)))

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
                    if real_video_viewable and real_video_top:
                        video_was_live = True
                        if not state['ui_shown']:
                            log_alsa_snap('show')
                        set_ui_shown(True)
                        if btn_mapped: btn_mapped, last_btn_raise_ts = set_btn(False, top_view_win)
                    else:
                        set_ui_shown(False)
                        if (not real_video_viewable or not real_video_top) and user_active and (vid_lost_since <= 0.0) and (now - activate_ts > wait_limit):
                            user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate(
                                'timeout waiting for unmapped video' if (not real_video_viewable) else 'timeout waiting for video on top')
                else:
                    set_ui_shown(False)         # never hold touch or DIS keys without a picture on screen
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
                    elif (not init_pulsed) and (MODE != 'aa' or vid_lost_since <= 0.0) and (now - init_start_ts >= 5.5):
                        # Non-blocking 0.5s VideoFocus pulse (never bypasses aahu.c's cooldown during decoder recovery!)
                        log('pulsing VideoFocus to request fresh H.264 IDR keyframe')
                        init_mapped = set_init(False)
                        init_pulse_resume_at = now + 0.5
                        libx.XSync(dpy, 0)

                    if user_active and (vid_lost_since <= 0.0) and (now - activate_ts > wait_limit):
                        init_pulse_resume_at = 0.0
                        vid_lost_since = 0.0
                        user_active, host_mapped, init_mapped, marker_mapped, video_was_live, last_deactivate_ts = deactivate('timeout waiting for video')
                        nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                        nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                        nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
            else:
                set_ui_shown(False)
                video_was_live = False
                vid_lost_since = 0.0
                hide_vol()
                nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                if host_mapped: libx.XUnmapWindow(dpy, host_win); host_mapped = False
                if marker_mapped: libx.XUnmapWindow(dpy, marker_win); marker_mapped = False
                init_mapped = set_init(False)
                init_pulse_resume_at = 0.0
                # The way back to the phone is on the stock home screen only, never over the stock map, radio or settings
                btn_mapped, last_btn_raise_ts = set_btn(home_up, top_view_win)

            # Floating AA Navi Volume Pill + Stock Navi Volume Menu + opt-in AppNavi pause + Live Volume OSD
            if state['ui_shown']:
                set_dis_xgrab(True)
                now_v = time.time()
                if not camera_up:
                    pause_appnavi()
                nvol_mapped, last_nvol_raise_ts = set_nvol(True, top_view_win)
                nv_state_chg = poll_navivol_state() if VOL_MENU_ENABLED else False
                with _nmenu_lock:
                    if state['nmenu_open'] and _mono_time() >= state['nmenu_close_at']:
                        state['nmenu_open'] = False
                        state['nmenu_dirty'] = True
                    want_nmenu = state['nmenu_open']
                    nm_dirty = state['nmenu_dirty']
                    state['nmenu_dirty'] = False
                nbtn_mapped, last_nbtn_raise_ts = set_nbtn(True, top_view_win)
                # True XQueryTree stacking check (prevents vol_win topmost from concealing nmenu behind video!)
                nmenu_below_vid = False
                if want_nmenu and real_video and (nmenu_win in wins) and (real_video in wins):
                    nmenu_below_vid = (wins.index(nmenu_win) < wins.index(real_video))
                nmenu_mapped, last_nmenu_raise_ts = set_nmenu(want_nmenu, top_view_win, force_raise=nmenu_below_vid)
                if nm_dirty or nv_state_chg:
                    if nbtn_mapped:
                        draw_nbtn()
                    if nmenu_mapped:
                        draw_nmenu()
                if state['aa_navi_dirty']:
                    state['aa_navi_dirty'] = False
                    if nvol_mapped:
                        draw_nvol()
                    nv = state['aa_navi_vol']
                    vol_state['label'] = 'NAVI' if MODE == 'aa' else 'CP'
                    vol_state['cur'] = nv
                    vol_state['max'] = 30
                    vol_state['mute'] = 1 if nv == 0 else 0
                    vol_state['until'] = now_v + 2.5
                    place_vol()
                    libx.XMapRaised(dpy, vol_win)
                    vol_state['mapped'] = True
                    draw_vol()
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
                                vol_state['until'] = now_v + (4.5 if parts[1] == 'BT' else 2.5)
                                place_vol()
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
            else:
                set_dis_xgrab(False)
                state['aa_navi_dirty'] = False
                if nvol_mapped:
                    nvol_mapped, last_nvol_raise_ts = set_nvol(False, top_view_win)
                if nbtn_mapped:
                    nbtn_mapped, last_nbtn_raise_ts = set_nbtn(False, top_view_win)
                if nmenu_mapped or state['nmenu_open']:
                    with _nmenu_lock:
                        state['nmenu_open'] = False
                        state['nmenu_dirty'] = False
                    nmenu_mapped, last_nmenu_raise_ts = set_nmenu(False, top_view_win)
                if vol_state['mapped']:
                    hide_vol()

            # Event-driven wait on X11 fd (SubstructureNotifyMask wakes in <5ms on AppCamera / app switches;
            # 0.35s quiet idle interval while video is steady cuts dh-ui + Xorg CPU from ~20% down to <3%!).
            libx.XFlush(dpy)
            scan_had_xev = False
            if vol_state['mapped'] or nmenu_mapped or init_pulse_resume_at > 0.0 or vid_lost_since > 0.0 or auto_activate_pending or camera_resume_pending or call['back'] or (user_active and not state['ui_shown']):
                wait_s = 0.08
            elif state['ui_shown']:
                wait_s = 0.35
            else:
                wait_s = 0.25
            if x_fd >= 0:
                end_w = time.time() + wait_s
                while state['running']:
                    check_front_request()
                    if state['aa_navi_dirty'] or state['nmenu_dirty'] or state['trigger_deactivate'] or state['trigger_activate']:
                        scan_had_xev = True
                        break
                    rem = end_w - time.time()
                    if rem <= 0.0:
                        break
                    if libx.XPending(dpy) == 0:
                        try:
                            rw, _, _ = select.select(_mwake_r >= 0 and [x_fd, _mwake_r] or [x_fd], [], [], min(rem, 0.12))
                            if _mwake_r in rw:
                                try:
                                    os.read(_mwake_r, 64)
                                except Exception:
                                    pass
                                scan_had_xev = True
                                break
                        except Exception:
                            time.sleep(min(rem, 0.05))
                            break
                        if not rw:
                            continue
                    # Check if pending X11 events include any external window or Expose/ButtonRelease
                    ext_ev = False
                    while libx.XPending(dpy) > 0:
                        ev = XAnyEvent()
                        libx.XNextEvent(dpy, ctypes.byref(ev))
                        if ev.window == btn_win:
                            if ev.type == 12:
                                draw_btn()
                            elif ev.type == 5:
                                now_tap = _mono_time()
                                if state['btn_visible'] and (now_tap - state['last_tap_ts'] >= 0.8):
                                    state['last_tap_ts'] = now_tap
                                    log('floating button X11 ButtonRelease')
                                    state['trigger_activate'] = True
                                    ext_ev = True
                        elif ev.window == vol_win and ev.type == 12 and vol_state['mapped']:
                            draw_vol()
                        elif pnote['win'] and ev.window == pnote['win'] and ev.type == 12:
                            draw_pnote()
                        elif ev.window == nvol_win and ev.type == 12 and nvol_mapped:
                            draw_nvol()
                        elif ev.window == nbtn_win and ev.type == 12 and nbtn_mapped:
                            draw_nbtn()
                        elif ev.window == nmenu_win and ev.type == 12 and nmenu_mapped:
                            draw_nmenu()
                        elif ev.window == root and ev.type == 2:
                            note_dis_keypress(ev)
                        elif ev.window == root and 16 <= ev.type <= 26:
                            child_xid = ctypes.c_ulong(ev.pad[0]).value
                            if child_xid not in our_wins:
                                if ev.type in (16, 17, 18, 19, 21):
                                    ext_ev = True
                                elif child_xid != prev_real_video:
                                    cached = win_cls_cache.get(child_xid)
                                    if (not cached) or ('AppCamera' in cached):
                                        ext_ev = True
                                    else:
                                        now_cfg = time.time()
                                        if (now_cfg - last_cfg_wake_ts >= 0.25) or (now_cfg < last_cfg_wake_ts):
                                            last_cfg_wake_ts = now_cfg
                                            ext_ev = True
                    if ext_ev:
                        scan_had_xev = True
                        break
            else:
                time.sleep(wait_s)
    finally:
        state['running'] = False
        set_dis_xgrab(False)
        resume_appnavi('finally exit')
        stop_hud_quiet()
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
            libx.XUnmapWindow(dpy, nvol_win)
            libx.XUnmapWindow(dpy, nbtn_win)
            libx.XUnmapWindow(dpy, nmenu_win)
            libx.XUnmapWindow(dpy, host_win)
            libx.XUnmapWindow(dpy, init_win)
            libx.XUnmapWindow(dpy, marker_win)
            libx.XSync(dpy, 0)
        except Exception:
            pass
        log('exited cleanly')

if __name__ == '__main__':
    main()
