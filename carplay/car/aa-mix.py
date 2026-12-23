#!/usr/bin/python
# -*- coding: utf-8 -*-
# Speaker mix helper for aahu -M (head unit side, MeeGo python 2).
# Reads "on <ch>" / "off <ch>" lines and opens/closes the navigation mix channel the way the stock
# UIStateManagerDaemon does for navigation guidance:
#   librpmclient QRPMClient::RPMClientMix(ch, on) -> D-Bus call on the session bus
#   com.lge.car.micom  /  com.lge.car.micom.audioif.ProcessAudioControlMessage(int 0x112, int ch, int on)
#   UISM OpenNaviVoice uses ch 0x70 (navigation); 0 is used to close all mixing.
# v7.3: Tracks competing OEM stock AppNavi 0x70 mix calls via dbus-monitor so AA never sends an
# early OFF while stock AppNavi is speaking, and re-asserts ON if stock closes 0x70 during AA TTS.
# v7.5-beta3: what aahu asked for (aa_requested) and whether 0x70 is open (route_live) are tracked separately.
# An OEM speed camera chime closes 0x70 every 1.1s: AA opens it again each time, at most once per 0.35s.
import os, sys, time, signal, select, fcntl, subprocess, re

def _on_term(s, f):
    raise SystemExit(0)
signal.signal(signal.SIGTERM, _on_term)
signal.signal(signal.SIGINT, _on_term)

# CRITICAL: sever any inherited FDs >= 3 (especially aahu's /dev/input/eventN EVIOCGRAB fd)
try:
    os.closerange(3, 64)
except Exception:
    pass

NAVI_MIX = 0x70
MIX_CMD = 0x112
VOL_CMD = 0x113
MAIN_CH_CMD = 0x110
SRC_STATE_PATH = '/tmp/dh-audio-src.state'

def log(s):
    sys.stderr.write('[aa-mix %.3f] %s\n' % (time.time(), s)); sys.stderr.flush()

def join_ui_session():
    for p in os.listdir('/proc'):
        if not p.isdigit(): continue
        try:
            argv0 = open('/proc/%s/cmdline' % p).read().split('\0')[0]
            if not (argv0 == 'UIStateManagerDaemon' or argv0.endswith('/UIStateManagerDaemon')): continue
            env = dict(kv.split('=', 1) for kv in open('/proc/%s/environ' % p).read().split('\0') if '=' in kv)
            st = os.stat('/proc/%s' % p)
        except Exception:
            continue
        if env.get('DBUS_SESSION_BUS_ADDRESS'):
            os.environ['DBUS_SESSION_BUS_ADDRESS'] = env['DBUS_SESSION_BUS_ADDRESS']
        if os.getuid() == 0 and st.st_uid != 0:
            try: os.setgroups([])
            except Exception: pass
            os.setgid(st.st_gid); os.setuid(st.st_uid)
        log('session bus of UIStateManagerDaemon (uid %d)' % os.getuid())
        return
    log('UIStateManagerDaemon not found; using the inherited session bus')

my_unique = ''
try:
    join_ui_session()
    import dbus, dbus.lowlevel
    bus = dbus.SessionBus()
    my_unique = str(bus.get_unique_name() or '')
    if not bus.name_has_owner('com.lge.car.micom'): raise Exception('com.lge.car.micom not on the bus')
    def call(*args):
        m = dbus.lowlevel.MethodCallMessage('com.lge.car.micom', '/', 'com.lge.car.micom.audioif',
                                            'ProcessAudioControlMessage')
        m.append(*args)
        m.set_no_reply(True)
        bus.send_message(m)
        bus.flush()
    log('connected to com.lge.car.micom (self=%s)' % my_unique)
except Exception:
    call = None
    log('no micom on the session bus (%s): mix requests will be logged only' % sys.exc_info()[1])

# Lightweight targeted dbus-monitor to detect competing stock AppNavi 0x70 mix ownership
mon_proc = None
mon_fd = -1
dn_err = None
if call is not None:
    try:
        dn_err = open('/dev/null', 'w')
        mon_proc = subprocess.Popen(
            ['dbus-monitor', '--session',
             "type='method_call',interface='com.lge.car.micom.audioif',member='ProcessAudioControlMessage'"],
            stdout=subprocess.PIPE, stderr=dn_err, close_fds=True)
        mon_fd = mon_proc.stdout.fileno()
        fl = fcntl.fcntl(mon_fd, fcntl.F_GETFL)
        fcntl.fcntl(mon_fd, fcntl.F_SETFL, fl | os.O_NONBLOCK)
    except Exception:
        mon_proc = None
        mon_fd = -1

stdin_fd = sys.stdin.fileno()
try:
    fl_in = fcntl.fcntl(stdin_fd, fcntl.F_GETFL)
    fcntl.fcntl(stdin_fd, fcntl.F_SETFL, fl_in | os.O_NONBLOCK)
except Exception:
    pass

REASSERT_GAP = 0.35         # seconds between two re-asserts: covers every OEM chime, never becomes a D-Bus storm

aa_requested = False        # the last thing aahu asked for
route_live = False          # is 0x70 open? The last word on the bus counts, whoever said it
reassert_due = False        # a peer closed 0x70 in the middle of AA speech: open it again as soon as allowed
last_reassert_ts = 0.0
deferred_off = False
off_pending = False
off_retry_ts = 0.0
stock_mix_on = False
stock_mix_ts = 0.0
in_buf = ''
mon_buf = ''
cur_sender = ''
cur_ints = []

def stock_active():
    return stock_mix_on and ((time.time() - stock_mix_ts) < 30.0)

def reassert_wait():
    # Seconds until the next re-assert is allowed, 0.0 = now (a clock jump never blocks it)
    dt = time.time() - last_reassert_ts
    if 0.0 <= dt < REASSERT_GAP:
        return REASSERT_GAP - dt
    return 0.0

def send_mix(on, what):
    global route_live, off_pending, off_retry_ts
    try:
        call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(on))
        route_live = bool(on)
        if not on:
            off_pending = False
        log(what)
        return True
    except Exception:
        if not on:
            off_pending = True
            off_retry_ts = time.time() + 1.0
        log('mix %s failed: %s' % ('on' if on else 'off', sys.exc_info()[1]))
        return False

def record_main_src(ch_val, arg2):
    tmp = SRC_STATE_PATH + '.tmp'
    try:
        f = open(tmp, 'w')
        f.write('ch=0x%02x arg2=%s ts=%.3f\n' % (ch_val & 0xff, str(arg2), time.time()))
        f.close()
        os.rename(tmp, SRC_STATE_PATH)
    except Exception:
        pass

def flush_mon_msg():
    global stock_mix_on, stock_mix_ts, deferred_off, route_live, reassert_due
    if len(cur_ints) >= 2 and cur_ints[0] == MAIN_CH_CMD and cur_sender:
        arg2 = cur_ints[2] if len(cur_ints) >= 3 else -1
        log('peer %s main-ch 0x110 -> ch=0x%02x (arg2=%s)' % (cur_sender, cur_ints[1] & 0xff, str(arg2)))
        record_main_src(cur_ints[1], arg2)
        return
    if len(cur_ints) >= 3 and cur_ints[0] == VOL_CMD and cur_sender:
        log('peer %s vol-cmd 0x113 -> ch=0x%02x val=%d' % (cur_sender, cur_ints[1] & 0xff, cur_ints[2]))
        return
    if len(cur_ints) >= 3 and cur_ints[0] == MIX_CMD and cur_ints[1] in (NAVI_MIX, 0) and cur_sender:
        if cur_sender == my_unique:
            return                  # NEVER let delayed self-echoes overwrite a newer local request!
        ch_val = cur_ints[1]
        on_val = (ch_val == NAVI_MIX) and (cur_ints[2] != 0)
        was_live = route_live
        route_live = on_val
        stock_mix_on = on_val
        stock_mix_ts = time.time() if on_val else 0.0
        log('peer %s 0x%02x mix -> %s (aa_mix=%d)' % (cur_sender, ch_val, 'on' if on_val else 'off', 1 if aa_requested else 0))
        if on_val:
            return
        deferred_off = False        # already closed: nothing left for us to close
        off_pending = False
        if ch_val != NAVI_MIX:
            reassert_due = False    # NEVER fight a global close-all (0x00) of UIStateManagerDaemon!
        elif aa_requested and was_live:
            reassert_due = True     # decided in the main loop, after everything the monitor has to say

try:
    while True:
        rlist = [stdin_fd]
        if mon_fd >= 0:
            rlist.append(mon_fd)
        tout = 2.0
        if reassert_due:
            tout = min(tout, reassert_wait())
        if cur_sender:
            tout = min(tout, 0.05)
        if off_pending:
            tout = min(tout, max(0.05, off_retry_ts - time.time()))
        try:
            r, _, _ = select.select(rlist, [], [], tout)
        except select.error:
            continue

        if mon_fd >= 0 and (mon_fd in r):
            try:
                mchunk = os.read(mon_fd, 4096)
            except Exception:
                mchunk = ''
            if not mchunk:
                mon_fd = -1
            else:
                mon_buf += mchunk
                while '\n' in mon_buf:
                    ml, mon_buf = mon_buf.split('\n', 1)
                    s = ml.strip()
                    if s.startswith('method call '):
                        flush_mon_msg()
                        cur_ints = []
                        m = re.search(r'sender=([^\s]+)', s)
                        cur_sender = m.group(1) if m else ''
                    elif s.startswith('int32 ') or s.startswith('uint32 '):
                        try:
                            cur_ints.append(int(s.split()[1]))
                        except Exception:
                            pass
                        if len(cur_ints) >= 3:
                            flush_mon_msg()
                            cur_ints = []
                            cur_sender = ''
        elif cur_sender:
            # Flush 2-argument calls (e.g. 0x0110 main-channel switch) promptly once monitor is idle
            flush_mon_msg()
            cur_ints = []
            cur_sender = ''

        if stdin_fd in r:
            try:
                ichunk = os.read(stdin_fd, 4096)
            except Exception:
                ichunk = ''
            if not ichunk:
                break
            in_buf += ichunk
            while '\n' in in_buf:
                line, in_buf = in_buf.split('\n', 1)
                p = line.split()
                if not p or p[0] not in ('on', 'off'): continue
                aa_requested = (p[0] == 'on')
                reassert_due = False
                deferred_off = False
                if aa_requested:
                    off_pending = False
                if call is None:
                    log('mix %s (not sent)' % p[0])
                elif aa_requested:
                    send_mix(1, 'navigation mix on sent')
                elif stock_active():
                    deferred_off = True
                    log('deferred AA mix off (stock 0x70 still active)')
                elif not route_live:
                    off_pending = False
                    log('navigation mix already closed by a peer, off not sent')
                else:
                    send_mix(0, 'navigation mix off sent')

        if deferred_off and (not stock_active()) and call is not None:
            deferred_off = False
            if route_live:
                send_mix(0, 'navigation mix deferred off sent after stock holdoff expired')

        if off_pending and (not aa_requested) and (not stock_active()) and call is not None and time.time() >= off_retry_ts:
            if route_live:
                send_mix(0, 'navigation mix off retry succeeded')
            else:
                off_pending = False

        if reassert_due and reassert_wait() <= 0.0:
            reassert_due = False
            if not route_live:      # else a peer has opened it again meanwhile
                last_reassert_ts = time.time()
                send_mix(1, 're-asserted AA 0x70 mix on after peer closed')
finally:
    if call is not None and (aa_requested or deferred_off) and route_live and (not stock_active()):
        try: call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(0))
        except Exception: pass
    if mon_proc is not None:
        try: mon_proc.terminate()
        except Exception: pass
        try: mon_proc.wait()
        except Exception: pass
    if dn_err is not None:
        try: dn_err.close()
        except Exception: pass
    log('exit')
