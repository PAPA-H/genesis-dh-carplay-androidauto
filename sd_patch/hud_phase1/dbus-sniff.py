#!/usr/bin/python
# -*- coding: utf-8 -*-
# Phase 1 READ-ONLY passive session D-Bus sniffer for Genesis DH HUD/Cluster TBT discovery.
# Joins UIStateManagerDaemon's session bus (uid 500) like aa-mix.py, sends ZERO D-Bus commands,
# and runs `dbus-monitor --session` with NO CLI filter args so all unicast method_calls & signals
# are captured cleanly regardless of D-Bus daemon version (1.2 / 1.4 / 1.6+).
# Python 2.6 compatible, pure ASCII.

import os, sys, time, select, subprocess

try:
    os.closerange(3, 64)
except Exception:
    pass

OUT_PATH  = sys.argv[1] if len(sys.argv) > 1 else '/navi/HUD_DIAG/dbus-capture.log'
DUR_SEC   = int(sys.argv[2]) if len(sys.argv) > 2 else 75
MAX_BYTES = 4 * 1024 * 1024

def join_ui_session(logf):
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
        logf.write('# joined UIStateManagerDaemon bus uid=%d addr=%s\n' % (
            os.getuid(), os.environ.get('DBUS_SESSION_BUS_ADDRESS', '')))
        logf.flush()
        return True
    logf.write('# UIStateManagerDaemon not found\n')
    logf.flush()
    return False

def find_dbus_monitor():
    for d in ('/usr/bin', '/bin', '/usr/local/bin'):
        p = os.path.join(d, 'dbus-monitor')
        if os.path.exists(p) and os.access(p, os.X_OK):
            return p
    return None

def main():
    f = open(OUT_PATH, 'w')
    f.write('# HUD Phase 1 READ-ONLY D-Bus capture start=%.3f dur=%ds\n' % (time.time(), DUR_SEC))
    f.flush()
    join_ui_session(f)

    try:
        import dbus
        bus = dbus.SessionBus()
        names = sorted([str(n) for n in bus.list_names() if not str(n).startswith(':')])
        f.write('# === SESSION BUS NAMES ===\n')
        for n in names:
            f.write('#   %s\n' % n)
        f.flush()
    except Exception:
        f.write('# list_names failed: %s\n' % sys.exc_info()[1])
        f.flush()

    dm = find_dbus_monitor()
    if not dm:
        f.write('# dbus-monitor not installed on head unit\n')
        f.close()
        return

    # Run without custom CLI match rules so dbus-monitor uses its compiled-in version-aware defaults
    # (captures all unicast method_calls like LgeDBus_CANTPSendMsg + signals on every D-Bus version).
    cmd = [dm, '--session']
    f.write('# launching: %s\n' % ' '.join(cmd))
    f.flush()

    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, close_fds=True)
    fd = p.stdout.fileno()
    t0 = time.time()
    written = 0
    buf = ''
    try:
        while time.time() - t0 < DUR_SEC and written < MAX_BYTES:
            r, _, _ = select.select([fd], [], [], 0.5)
            if not r:
                continue
            try:
                chunk = os.read(fd, 4096)
            except Exception:
                break
            if not chunk:
                break
            buf += chunk
            while '\n' in buf:
                line, buf = buf.split('\n', 1)
                out = '%.3f %s\n' % (time.time() - t0, line)
                f.write(out)
                written += len(out)
                if written >= MAX_BYTES:
                    break
        if buf and written < MAX_BYTES:
            out = '%.3f %s\n' % (time.time() - t0, buf)
            f.write(out)
            written += len(out)
    finally:
        try:
            p.terminate()
        except Exception:
            pass
        time.sleep(0.2)
        try:
            if p.poll() is None:
                p.kill()
        except Exception:
            pass
        f.write('# capture finished elapsed=%.1fs bytes=%d rc=%s\n' % (time.time() - t0, written, str(p.poll())))
        f.close()

if __name__ == '__main__':
    main()
