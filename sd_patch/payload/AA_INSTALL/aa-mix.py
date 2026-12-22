#!/usr/bin/python
# -*- coding: utf-8 -*-
# Speaker mix helper for aahu -M (head unit side, MeeGo python 2).
# Reads "on <ch>" / "off <ch>" lines and opens/closes the navigation mix channel the way the stock
# UIStateManagerDaemon does for navigation guidance:
#   librpmclient QRPMClient::RPMClientMix(ch, on) -> D-Bus call on the session bus
#   com.lge.car.micom  /  com.lge.car.micom.audioif.ProcessAudioControlMessage(int 0x112, int ch, int on)
#   UISM OpenNaviVoice uses ch 0x70 (navigation); 0 is used to close all mixing.
import os, sys, time, signal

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
    # The session bus only accepts the UI user (uid 500 on this head unit). aahu may run as root:
    # take the bus address and uid/gid from UIStateManagerDaemon and drop to that user.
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

try:
    join_ui_session()
    import dbus, dbus.lowlevel
    bus = dbus.SessionBus()
    if not bus.name_has_owner('com.lge.car.micom'): raise Exception('com.lge.car.micom not on the bus')
    def call(*args):
        # fire and forget, no introspection: micommanager does not answer Introspect on "/"
        m = dbus.lowlevel.MethodCallMessage('com.lge.car.micom', '/', 'com.lge.car.micom.audioif',
                                            'ProcessAudioControlMessage')
        m.append(*args)
        m.set_no_reply(True)
        bus.send_message(m)
        bus.flush()
    log('connected to com.lge.car.micom')
except Exception:
    call = None
    log('no micom on the session bus (%s): mix requests will be logged only' % sys.exc_info()[1])

mix_on = False
try:
    while True:
        line = sys.stdin.readline()
        if not line: break
        p = line.split()
        if not p or p[0] not in ('on', 'off'): continue
        on = p[0] == 'on' and 1 or 0
        if call is None:
            log('mix %s (not sent)' % p[0]); continue
        try:
            call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(on))
            mix_on = bool(on)
            log('navigation mix %s sent' % p[0])
        except Exception:
            log('mix %s failed: %s' % (p[0], sys.exc_info()[1]))
finally:
    if call is not None and mix_on:
        try: call(dbus.Int32(MIX_CMD), dbus.Int32(NAVI_MIX), dbus.Int32(0))
        except Exception: pass
    log('exit')
