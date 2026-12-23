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

mix_on = False
deferred_off = False
stock_mix_on = False
stock_mix_ts = 0.0
reassert_used = False
last_reassert_ts = 0.0
in_buf = ''
mon_buf = ''
cur_sender = ''
cur_ints = []

def stock_active():
    return stock_mix_on and ((time.time() - stock_mix_ts) < 30.0)

def flush_mon_msg():
    global stock_mix_on, stock_mix_ts, deferred_off, reassert_used, last_reassert_ts
    if len(cur_ints) >= 3 and cur_ints[0] == MIX_CMD and cur_ints[1] in (NAVI_MIX, 0):
        if cur_sender and cur_sender != my_unique:
            ch_val = cur_ints[1]
            on_val = (ch_val == NAVI_MIX) and (cur_ints[2] != 0)
            stock_mix_on = on_val
            stock_mix_ts = time.time() if on_val else 0.0
            log('peer %s 0x%02x mix -> %s (aa_mix=%d)' % (cur_sender, ch_val, 'on' if on_val else 'off', 1 if mix_on else 0))
            # NEVER fight global close-all (0x00) or ping-pong against UIStateManagerDaemon!
            # Allow at most ONE bounded re-assert per AA utterance (>=3.0s cooldown).
            if (not on_val) and ch_val == NAVI_MIX and mix_on and call is not None:
                now_r = time.time()
                if (not reassert_used) and ((now_r - last_reassert_ts >= 3.0) or (now_r < last_reassert_ts)):
                    reassert_used = True
                    last_reassert_ts = now_r
                    try:
                        call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(1))
                        log('re-asserted AA 0x70 mix on once after peer closed')
                    except Exception:
                        pass
                else:
                    log('yielding 0x70 mix off to peer (anti-pingpong guard)')
            elif (not on_val) and deferred_off and (not mix_on):
                deferred_off = False

try:
    while True:
        rlist = [stdin_fd]
        if mon_fd >= 0:
            rlist.append(mon_fd)
        try:
            r, _, _ = select.select(rlist, [], [], 2.0)
        except select.error:
            continue

        if deferred_off and (not mix_on) and (not stock_active()) and call is not None:
            deferred_off = False
            try:
                call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(0))
                log('navigation mix deferred off sent after stock holdoff expired')
            except Exception:
                pass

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
                on = 1 if p[0] == 'on' else 0
                if call is None:
                    log('mix %s (not sent)' % p[0]); continue
                if (not on) and stock_active():
                    mix_on = False
                    deferred_off = True
                    log('deferred AA mix off (stock 0x70 still active)')
                    continue
                try:
                    call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(on))
                    mix_on = bool(on)
                    if mix_on:
                        reassert_used = False
                    deferred_off = False
                    log('navigation mix %s sent' % p[0])
                except Exception:
                    log('mix %s failed: %s' % (p[0], sys.exc_info()[1]))
finally:
    if call is not None and mix_on and (not stock_active()):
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
