#!/usr/bin/python
# -*- coding: utf-8 -*-
# Unified 3-Mode USB Session Arbiter for 2015 Genesis DH (MeeGo 1.2, Linux 2.6.37, Python 2.6, pure ASCII LF).
#
# Coexists 3 modes with ZERO cross-mode collision:
#   1. Mode 'cp': CarLinkit CCPA Dongle CarPlay (/rw_data/dhcp, VID 1314) [Highest priority]
#   2. Mode 'aa': Wired Android Auto (/rw_data/aahu, Android USB devices / AOA)
#   3. Mode 'wc': Wired Native CarPlay (/rw_data/dhwc, direct Apple iPhone 05ac:1290..12af)
#
# Design guarantees (verified by Gemini + Claude Opus + Codex):
# - Single lifetime kernel flock on /rw_data/dh-session.lock (NEVER unlinked, FD_CLOEXEC so children never inherit).
# - Explicit state machine: IDLE -> STARTING -> ACTIVE -> STOPPING -> IDLE.
# - Unique DH_SESSION=<token> exported into child env; STOPPING scans process tree + ALL /proc/*/environ
#   (catches double-forked dh-ui.py and setsid'd helpers like dh-h264dec/aa-mix.py/aa-hud.py), verifies
#   (pid, starttime) before TERM/KILL, and refuses to grant next mode until zero token processes remain.
# - ZERO SIGSTOP / ZERO SIGCONT on AppNavi (restores nice/affinity via libc.setpriority + sched_setaffinity only).
# - Priority: CCPA preempts AA/WC after verified STOPPING teardown; AA and WC NEVER preempt each other mid-session.
# - One-time SD auto-sync before first grant (serialized via /rw_data/dh-update.lock, never downgrades).

import os, sys, time, signal, fcntl, subprocess, ctypes, glob, shutil, hashlib

try:
    os.closerange(3, 64)
except Exception:
    pass

# Testable path overrides (for offline 50-cycle simulation in Wheezy without touching host /)
ROOT_DIR      = os.environ.get('DH_TEST_ROOT', '')
SYSFS_USB     = os.environ.get('DH_TEST_SYSFS_USB', '/sys/bus/usb/devices')
NAVI_DIR      = os.environ.get('DH_TEST_NAVI', (ROOT_DIR + '/navi') if ROOT_DIR else '/navi')
RW_DIR        = (ROOT_DIR + '/rw_data') if ROOT_DIR else '/rw_data'
TMP_DIR       = (ROOT_DIR + '/tmp') if ROOT_DIR else '/tmp'
LOCK_PATH     = os.path.join(RW_DIR, 'dh-session.lock')
UPD_LOCK_PATH = os.path.join(RW_DIR, 'dh-update.lock')
STATE_PATH    = os.path.join(TMP_DIR, 'dh-arbiter.state')
PID_PATH      = os.path.join(TMP_DIR, 'dh-arbiter.pid')
LOG_PATH      = os.path.join(RW_DIR, 'dh-arbiter.log')
UPG_PASS_PATH = os.path.join(RW_DIR, 'home/meego/upgrade_pass')

# Known Android USB VIDs (matching aahu.c:239-250 + common OEMs). Pure mass-storage sticks are filtered out.
ANDROID_VIDS = set([
    '18d1', '04e8', '1004', '22b8', '0bb4', '2717', '2a70', '12d1',
    '0fce', '05c6', '2ae5', '1949', '0e8d', '1f3a', '2b4c', '04dd',
    '0489', '2916', '17ef', '0b05', '1bbb', '0502', '2a45', '2d95',
    '22d9', '19d2', '2e04', '10a9',
])

GRACE_SEC = {'cp': 12.0, 'aa': 11.0, 'wc': 16.0}

running = [True]
def _on_sig(sig, frm):
    running[0] = False

signal.signal(signal.SIGTERM, _on_sig)
signal.signal(signal.SIGINT, _on_sig)

def mono_time():
    try:
        f = open('/proc/uptime', 'r')
        try:
            return float(f.read().split()[0])
        finally:
            f.close()
    except Exception:
        return time.time()

def log(msg):
    line = '[arbiter %.2f] %s\n' % (time.time(), msg)
    try:
        if os.path.exists(LOG_PATH) and os.path.getsize(LOG_PATH) > 524288:
            try:
                shutil.copy2(LOG_PATH, LOG_PATH + '.old')
                f0 = open(LOG_PATH, 'w')
                f0.close()
            except Exception:
                pass
        f = open(LOG_PATH, 'a')
        f.write(line)
        f.close()
    except Exception:
        pass
    if ROOT_DIR:
        try:
            sys.stderr.write(line)
            sys.stderr.flush()
        except Exception:
            pass

def write_state(st_name, mode, token, devpath):
    tmp = STATE_PATH + '.tmp'
    try:
        f = open(tmp, 'w')
        f.write('%s %s %s %s %.2f\n' % (st_name, mode or '-', token or '-', devpath or '-', time.time()))
        f.close()
        os.rename(tmp, STATE_PATH)
    except Exception:
        pass

def set_cloexec(fd):
    fl = fcntl.fcntl(fd, fcntl.F_GETFD)
    fcntl.fcntl(fd, fcntl.F_SETFD, fl | fcntl.FD_CLOEXEC)

def acquire_lifetime_lock(path):
    d = os.path.dirname(path)
    if d and not os.path.isdir(d):
        os.makedirs(d)
    fd = os.open(path, os.O_CREAT | os.O_RDWR, 0x1a4)
    set_cloexec(fd)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except IOError:
        os.close(fd)
        return -1
    try:
        os.ftruncate(fd, 0)
        os.lseek(fd, 0, os.SEEK_SET)
        os.write(fd, ('%d\n' % os.getpid()).encode('ascii'))
    except Exception:
        pass
    return fd

def proc_stat_info(pid):
    """Return (ppid, starttime, state_char) from /proc/<pid>/stat, or None if vanished."""
    try:
        f = open('/proc/%d/stat' % pid, 'r')
        try:
            s = f.read()
        finally:
            f.close()
        rp = s.rfind(') ')
        if rp < 0:
            return None
        fields = s[rp + 2:].split()
        if len(fields) < 20:
            return None
        return (int(fields[1]), fields[19], fields[0])
    except Exception:
        return None

def proc_has_env_token(pid, token_prefix):
    try:
        f = open('/proc/%d/environ' % pid, 'rb')
        try:
            data = f.read(65536)
        finally:
            f.close()
        if not isinstance(data, str):
            data = data.decode('latin1', 'ignore')
        for kv in data.split('\0'):
            if kv.startswith(token_prefix):
                return True
    except Exception:
        pass
    return False

def find_session_procs(root_pid, root_stt, token):
    """Collect all (pid, starttime) in verified (root_pid, root_stt) subtree OR with DH_SESSION=<token>."""
    me = os.getpid()
    tree_pp = {}
    st_map = {}
    matched = set()
    tok_match = ('DH_SESSION=' + token) if token else 'DH_SESSION='
    try:
        entries = os.listdir('/proc')
    except OSError:
        entries = []
    for ent in entries:
        if not ent.isdigit():
            continue
        p = int(ent)
        if p == me:
            continue
        info = proc_stat_info(p)
        if info is None:
            continue
        ppid, stt, _ = info
        tree_pp[p] = ppid
        st_map[p] = stt
        if token is not None:
            if token == '':
                if proc_has_env_token(p, 'DH_SESSION='):
                    matched.add(p)
            else:
                if proc_has_env_token(p, tok_match) and (
                    proc_has_env_token(p, tok_match + '\0') or _exact_env(p, 'DH_SESSION', token)
                ):
                    matched.add(p)
    if root_pid and root_pid in st_map and ((not root_stt) or st_map[root_pid] == root_stt):
        matched.add(root_pid)
    # Expand full descendant tree of every matched process
    q = list(matched)
    while q:
        cur = q.pop(0)
        for p, pp in tree_pp.items():
            if pp == cur and p not in matched:
                matched.add(p)
                q.append(p)
    out = []
    for p in sorted(matched, reverse=True):
        if p in st_map:
            out.append((p, st_map[p]))
    return out

def _exact_env(pid, key, val):
    target = key + '=' + val
    try:
        f = open('/proc/%d/environ' % pid, 'rb')
        try:
            data = f.read(65536)
        finally:
            f.close()
        if not isinstance(data, str):
            data = data.decode('latin1', 'ignore')
        return target in data.split('\0')
    except Exception:
        return False

def sig_if_same(pid, stt, sig):
    info = proc_stat_info(pid)
    if info is None or info[1] != stt:
        return False
    try:
        os.kill(pid, sig)
        return True
    except OSError:
        return False

def proc_holds_shared_fds(pid):
    """Check if a surviving session process still holds evdev/ALSA/USB fds."""
    held = []
    try:
        fd_dir = '/proc/%d/fd' % pid
        for fn in os.listdir(fd_dir):
            try:
                tgt = os.readlink(os.path.join(fd_dir, fn))
                if tgt.startswith('/dev/input/event') or tgt.startswith('/dev/snd/pcm') or tgt.startswith('/dev/bus/usb/'):
                    held.append(tgt)
            except Exception:
                pass
    except Exception:
        pass
    return held

def restore_appnavi_priority():
    """Restore AppNavi thread nice=0 & CPU affinity 0-1 without EVER sending SIGCONT."""
    p_paused = os.path.join(TMP_DIR, 'dh-navi-paused')
    if os.path.exists(p_paused):
        try:
            f = open(p_paused, 'r')
            parts = f.read().strip().split()
            f.close()
            if parts and parts[0].isdigit():
                info = proc_stat_info(int(parts[0]))
                if info and info[2] == 'T':
                    log('WARN: AppNavi pid=%s is in stopped T state; refusing SIGCONT (reboot recommended)' % parts[0])
        except Exception:
            pass
        try:
            os.unlink(p_paused)
        except Exception:
            pass

    p_thr = os.path.join(TMP_DIR, 'dh-navi-throttled')
    if not os.path.exists(p_thr):
        return
    try:
        f = open(p_thr, 'r')
        parts = f.read().strip().split()
        f.close()
        nps = parts[0] if parts else ''
    except Exception:
        nps = ''
    if nps:
        try:
            libc = ctypes.CDLL('libc.so.6')
            mask = ctypes.create_string_buffer(128)
            ctypes.cast(mask, ctypes.POINTER(ctypes.c_ulong))[0] = ctypes.c_ulong(3)
            for p_str in nps.split(','):
                if not p_str.isdigit():
                    continue
                tdir = '/proc/%s/task' % p_str
                if not os.path.isdir(tdir):
                    continue
                for tid_s in os.listdir(tdir):
                    if not tid_s.isdigit():
                        continue
                    tid = int(tid_s)
                    try:
                        libc.setpriority(0, tid, 0)
                    except Exception:
                        pass
                    try:
                        libc.sched_setaffinity(tid, 128, mask)
                    except Exception:
                        pass
        except Exception:
            pass
    try:
        os.unlink(p_thr)
    except Exception:
        pass

def _call_quiet(argv, env=None):
    dn = open('/dev/null', 'w')
    try:
        return subprocess.call(argv, env=env, stdout=dn, stderr=dn, close_fds=True)
    finally:
        dn.close()

def cleanup_wc_udev():
    if ROOT_DIR:
        return
    removed_any = False
    for r in (
        '/run/udev/rules.d/99-dh-wc-noipod.rules',
        '/dev/.udev/rules.d/99-dh-wc-noipod.rules',
        '/dev/.udev/rules.d/10-dh-wc-noipod.rules',
        '/dev/.udev/rules.d/10-dh-imirror-noipod.rules',
    ):
        if os.path.exists(r):
            try:
                os.unlink(r)
                removed_any = True
            except Exception:
                pass
    if removed_any:
        try:
            _call_quiet(['udevadm', 'control', '--reload-rules'])
        except Exception:
            pass
    # Restore drivers_autoprobe from saved original ledger if present (never leave stuck at 0 after SIGKILL!)
    ap_saved = os.path.join(TMP_DIR, 'dhwc-orig-autoprobe')
    ap_sys = '/sys/bus/usb/drivers_autoprobe'
    if os.path.exists(ap_saved):
        try:
            val = open(ap_saved, 'r').read().strip()
            if os.path.exists(ap_sys):
                open(ap_sys, 'w').write('0\n' if val == '0' else '1\n')
        except Exception:
            pass
        try:
            os.unlink(ap_saved)
        except Exception:
            pass
    # Restore bus-dir, device-node, and /proc/dh_usb_port_reset permissions from supervisor-owned ledger
    perms_file = os.path.join(TMP_DIR, 'dhwc-usb-orig-perms.txt')
    if os.path.exists(perms_file):
        entries = []
        try:
            for line in open(perms_file, 'r'):
                parts = line.strip().split('|')
                if len(parts) >= 5:
                    entries.append((parts[0], int(parts[1]), int(parts[2]), int(parts[3], 8), int(parts[4])))
        except Exception:
            pass
        for want_dir in (0, 1):
            for p, uid, gid, mode, is_dir in entries:
                if is_dir != want_dir:
                    continue
                if not os.path.exists(p):
                    continue
                try:
                    os.chown(p, uid, gid)
                except Exception:
                    pass
                try:
                    os.chmod(p, mode)
                except Exception:
                    pass
        try:
            os.unlink(perms_file)
        except Exception:
            pass

def teardown_session(root_proc, root_stt, token, reason):
    """
    Verified STOPPING barrier:
    1. Snapshot verified (root_pid, root_stt) tree + all /proc/*/environ DH_SESSION=<token> processes.
    2. SIGTERM -> poll up to 3.5s -> SIGKILL (checking pid + starttime).
    3. Reap root_proc if ours, rescan until ZERO processes remain.
    4. Restore AppNavi priority & clean session temp files.
    Returns True ONLY when teardown is 100% verified empty; False blocks next grant!
    """
    root_pid = root_proc.pid if root_proc is not None else 0
    log('STOPPING token=%s pid=%d reason=%s' % (token or 'stale', root_pid, reason))
    write_state('STOPPING', '-', token or 'stale', '-')

    for attempt in range(3):
        procs = find_session_procs(root_pid, root_stt, token)
        if not procs:
            break
        sig = signal.SIGTERM if attempt == 0 else signal.SIGKILL
        for p, stt in procs:
            sig_if_same(p, stt, sig)
        deadline = mono_time() + (5.5 if attempt == 0 else 1.5)
        while mono_time() < deadline:
            if root_proc is not None:
                try:
                    root_proc.poll()
                except Exception:
                    pass
            rem = find_session_procs(root_pid, root_stt, token)
            if not rem:
                break
            time.sleep(0.1)

    if root_proc is not None:
        try:
            root_proc.poll()
        except Exception:
            pass

    survivors = find_session_procs(root_pid, root_stt, token)
    if survivors:
        for p, _ in survivors:
            fds = proc_holds_shared_fds(p)
            log('STOPPING BLOCKED: survivor pid=%d fds=%s' % (p, str(fds)))
        return False

    cleanup_wc_udev()
    restore_appnavi_priority()
    for tf in ('dhwc-active', 'im-active'):
        tp = os.path.join(TMP_DIR, tf)
        if os.path.exists(tp):
            try:
                os.unlink(tp)
            except Exception:
                pass
    log('STOPPING verified clean (0 survivors) token=%s' % (token or 'stale'))
    return True

# ---------- USB Device Scanner (topology + identity aware) ----------
def _read_txt(p):
    try:
        f = open(p, 'r')
        try:
            return f.read().strip()
        finally:
            f.close()
    except Exception:
        return ''

def _is_mass_storage_only(dev_dir):
    """Avoid treating USB flash drives (e.g. Samsung 04e8 USB stick) as Android Auto phones."""
    if_classes = []
    base = os.path.basename(dev_dir)
    try:
        entries = os.listdir(dev_dir)
    except OSError:
        return False
    for ent in entries:
        if ent.startswith(base + ':'):
            c = _read_txt(os.path.join(dev_dir, ent, 'bInterfaceClass')).lower()
            if c:
                if_classes.append(c)
    if if_classes and all(c == '08' for c in if_classes):
        return True
    return False

def scan_usb_candidates():
    """Return list of dicts: {mode, devpath, vid, pid, serial}. Unplug/re-enum safe."""
    out = []
    try:
        names = sorted(os.listdir(SYSFS_USB))
    except OSError:
        return out
    for name in names:
        d = os.path.join(SYSFS_USB, name)
        vf = os.path.join(d, 'idVendor')
        if not os.path.isfile(vf):
            continue
        vid = _read_txt(vf).lower()
        pid = _read_txt(os.path.join(d, 'idProduct')).lower()
        if not vid or vid in ('1d6b', '0424'):
            continue
        ser = _read_txt(os.path.join(d, 'serial'))
        if vid == '1314':
            out.append({'mode': 'cp', 'devpath': name, 'vid': vid, 'pid': pid, 'serial': ser})
        elif vid == '05ac':
            try:
                pnum = int(pid, 16)
            except Exception:
                pnum = 0
            if 0x1290 <= pnum <= 0x12af:
                out.append({'mode': 'wc', 'devpath': name, 'vid': vid, 'pid': pid, 'serial': ser})
        elif vid in ANDROID_VIDS:
            if not _is_mass_storage_only(d):
                out.append({'mode': 'aa', 'devpath': name, 'vid': vid, 'pid': pid, 'serial': ser})
    return out

def mode_enabled(mode):
    if mode == 'cp':
        d = os.path.join(RW_DIR, 'dhcp')
        if os.path.exists(os.path.join(d, 'disable')) or os.path.exists(os.path.join(NAVI_DIR, 'CP_INSTALL', 'disable')):
            return False
        return os.path.isfile(os.path.join(d, 'run-dhcp.sh'))
    if mode == 'aa':
        d = os.path.join(RW_DIR, 'aahu')
        if os.path.exists(os.path.join(d, 'disable')) or os.path.exists(os.path.join(NAVI_DIR, 'AA_INSTALL', 'disable')):
            return False
        return os.path.isfile(os.path.join(d, 'run-aahu.sh'))
    if mode == 'wc':
        d = os.path.join(RW_DIR, 'dhwc')
        if os.path.exists(os.path.join(d, 'disable')) or os.path.exists(os.path.join(NAVI_DIR, 'WC_INSTALL', 'disable')):
            return False
        if not os.path.isfile(os.path.join(d, 'run-dhwc.sh')):
            return False
        # Phase 1 safety: require explicit opt-in (enable / enable-wc) so default users' stock iPod is untouched
        if ROOT_DIR:
            return True
        # '.txt': Windows hides the ending, a file made with Notepad is called enable.txt
        for ed in (d, os.path.join(NAVI_DIR, 'WC_INSTALL')):
            for en in ('enable', 'enable-wc', 'enable.txt', 'enable-wc.txt'):
                if os.path.exists(os.path.join(ed, en)):
                    return True
        return False
    return False

def mode_cmd(mode):
    if mode == 'cp':
        return ['/bin/sh', os.path.join(RW_DIR, 'dhcp', 'run-dhcp.sh')]
    if mode == 'aa':
        return ['/bin/sh', os.path.join(RW_DIR, 'aahu', 'run-aahu.sh')]
    if mode == 'wc':
        return ['/bin/sh', os.path.join(RW_DIR, 'dhwc', 'run-dhwc.sh')]
    return None

# ---------- One-Time Boot Auto-Sync (serialized with AppUpgrade via dh-update.lock) ----------
def _ver_num(path):
    s = _read_txt(path)
    if not s:
        return 0
    # Parse R<maj>.<min>.<pat> or v<maj>.<min>
    import re
    m = re.search(r'\bR(\d+)\.(\d+)\.(\d+)\b', s)
    if m:
        return 1000000 + int(m.group(1)) * 10000 + int(m.group(2)) * 100 + int(m.group(3))
    m = re.search(r'v(\d+)\.(\d+)', s)
    if m:
        return int(m.group(1)) * 1000 + int(m.group(2)) * 10
    return 0

def _verify_md5sums(bundle_dir):
    sf = os.path.join(bundle_dir, 'MD5SUMS')
    if not os.path.isfile(sf):
        return False
    try:
        lines = open(sf, 'r').read().splitlines()
    except Exception:
        return False
    cnt = 0
    for ln in lines:
        ln = ln.strip()
        if not ln:
            continue
        parts = ln.split(None, 1)
        if len(parts) < 2:
            continue
        exp, rel = parts[0].lower(), parts[1].strip()
        fp = os.path.join(bundle_dir, rel)
        if not os.path.isfile(fp):
            return False
        h = hashlib.md5()
        f = open(fp, 'rb')
        try:
            while True:
                b = f.read(65536)
                if not b:
                    break
                h.update(b)
        finally:
            f.close()
        if h.hexdigest().lower() != exp:
            return False
        cnt += 1
    return cnt > 0

def boot_auto_sync():
    """Sync newer verified SD bundles before first grant; never downgrades, never touches mfi/lockdown."""
    if ROOT_DIR:
        return False
    ufd = -1
    try:
        ufd = os.open(UPD_LOCK_PATH, os.O_CREAT | os.O_RDWR, 0x1a4)
        set_cloexec(ufd)
        fcntl.flock(ufd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except Exception:
        if ufd >= 0:
            try: os.close(ufd)
            except Exception: pass
        return False

    updated_arbiter = False
    try:
        bundles = (
            ('AA_INSTALL', os.path.join(RW_DIR, 'aahu')),
            ('CP_INSTALL', os.path.join(RW_DIR, 'dhcp')),
            ('WC_INSTALL', os.path.join(RW_DIR, 'dhwc')),
        )
        for bname, dst in bundles:
            if not running[0]:
                break
            src = os.path.join(NAVI_DIR, bname)
            if not (os.path.isdir(src) and os.path.isfile(os.path.join(src, 'MD5SUMS')) and os.path.isdir(dst)):
                continue
            src_m = _read_txt(os.path.join(src, 'MD5SUMS'))
            dst_m = _read_txt(os.path.join(dst, 'MD5SUMS'))
            if src_m == dst_m:
                continue
            sv = _ver_num(os.path.join(src, 'VERSION'))
            dv = _ver_num(os.path.join(dst, 'VERSION'))
            if sv > 0 and dv > 0 and sv < dv:
                log('auto-sync skipped downgrade %s (sd=%d < inst=%d)' % (bname, sv, dv))
                continue
            if not _verify_md5sums(src):
                log('auto-sync skipped %s: MD5 verification failed' % bname)
                continue
            inst = os.path.join(src, 'install.sh')
            if os.path.isfile(inst) and running[0]:
                env = os.environ.copy()
                env['DH_SESSION'] = 'autosync'
                env['AA_SKIP_MD5'] = '1'
                env['CP_SKIP_MD5'] = '1'
                env['WC_SKIP_MD5'] = '1'
                env['DH_PRESERVE_DISABLE'] = '1'
                rc = _call_quiet(['/bin/sh', inst], env=env)
                log('auto-sync %s rc=%d' % (bname, rc))
                if rc == 0:
                    updated_arbiter = True
    finally:
        try:
            os.close(ufd)
        except Exception:
            pass
    return updated_arbiter

def _rotate_file(path, max_bytes, chown_meego=False):
    try:
        if os.path.isfile(path) and os.path.getsize(path) > max_bytes:
            shutil.copy2(path, path + '.old')
            f = open(path, 'w')
            f.close()
            if chown_meego:
                try:
                    os.chown(path, 500, 500)
                    os.chmod(path, 0x1b6)
                except Exception:
                    pass
    except Exception:
        pass

def rotate_session_logs():
    if ROOT_DIR:
        return
    _rotate_file(os.path.join(RW_DIR, 'aahu', 'aahu.log'), 1000000)
    _rotate_file(os.path.join(RW_DIR, 'dhcp', 'dhcp.log'), 1000000)
    _rotate_file(os.path.join(RW_DIR, 'dhwc', 'dhwc.log'), 524288)
    _rotate_file(os.path.join(RW_DIR, 'aahu', 'hud.log'), 262144, chown_meego=True)
    _rotate_file(os.path.join(RW_DIR, 'dhcp', 'hud.log'), 262144, chown_meego=True)
    for rel in ('aahu/video-mode.log', 'aahu/mic-diag.log', 'dhcp/video-mode.log', 'dhcp/mic-diag.log'):
        _rotate_file(os.path.join(RW_DIR, rel), 65536)

def export_boot_logs_once():
    """Disabled for FAT32 SD safety (R1.4.2): ONLY parked AppUpgrade writes to /navi (LOGS_EXPORT)."""
    return

def write_op_snapshot(first_boot=False):
    """Write lightweight operational snapshot to /rw_data/aahu/op-latest.log (NEVER writes /navi while driving)."""
    if ROOT_DIR:
        return
    ad = os.path.join(RW_DIR, 'aahu')
    if not os.path.isdir(ad):
        return
    opl = os.path.join(ad, 'op-latest.log')
    opp = os.path.join(ad, 'op-prev.log')
    try:
        if first_boot and os.path.isfile(opl) and os.path.getsize(opl) > 0:
            shutil.copy2(opl, opp)
        tmp = opl + '.tmp'
        f = open(tmp, 'w')
        f.write('=== DH op-snapshot %.2f ===\n' % time.time())
        f.write('arbiter_state: %s\n' % _read_txt(STATE_PATH))
        for tag, lp in (('arbiter', LOG_PATH), ('aahu', os.path.join(RW_DIR, 'aahu', 'aahu.log')),
                        ('aa-ui', os.path.join(RW_DIR, 'aahu', 'dh-ui.log')),
                        ('dhcp', os.path.join(RW_DIR, 'dhcp', 'dhcp.log')),
                        ('cp-ui', os.path.join(RW_DIR, 'dhcp', 'dh-ui.log')),
                        ('dhwc', os.path.join(RW_DIR, 'dhwc', 'dhwc.log'))):
            if os.path.isfile(lp):
                try:
                    lines = open(lp, 'r').read().splitlines()[-80:]
                    f.write('--- %s (tail %d) ---\n' % (tag, len(lines)))
                    for ln in lines:
                        f.write(ln + '\n')
                except Exception:
                    pass
        f.close()
        os.rename(tmp, opl)
    except Exception:
        pass

# ---------- Opt-in Read-Only Bluelink / TMU D-Bus Diagnostic Logger ----------
# Enabled ONLY when /navi/enable-bluelink-diag(.txt) or /rw_data/enable-bluelink-diag(.txt) exists.
# Read-only dbus-monitor (no vehicle-service or MOST calls; bus daemon Hello/AddMatch only).
TMU_DIAG_LOG = os.path.join(RW_DIR, 'tmu-diag.log')

TMU_DIAG_CODE = """import os, sys, time, signal, select, subprocess
run = [True]
def _s(a, b): run[0] = False
signal.signal(signal.SIGTERM, _s)
signal.signal(signal.SIGINT, _s)
logp = sys.argv[1]
maxb = 262144
def join_bus():
    for tgt in ('UIStateManagerDaemon', 'AppNavi', 'MOSTManager', 'AppHomeMenu'):
        for p in os.listdir('/proc'):
            if not p.isdigit(): continue
            try:
                c0 = open('/proc/%s/cmdline' % p, 'rb').read().split('\\0')[0]
                if not (c0 == tgt or c0.endswith('/' + tgt)): continue
                raw = open('/proc/%s/environ' % p, 'rb').read()
                st = os.stat('/proc/%s' % p)
            except Exception:
                continue
            for kv in raw.split('\\0'):
                if kv.startswith('DBUS_SESSION_BUS_ADDRESS='):
                    os.environ['DBUS_SESSION_BUS_ADDRESS'] = kv.split('=', 1)[1]
                    if os.getuid() == 0 and st.st_uid != 0:
                        try: os.setgroups([])
                        except Exception: pass
                        os.setgid(st.st_gid)
                        os.setuid(st.st_uid)
                    return True
    return False
def wlog(line):
    try:
        if os.path.exists(logp) and os.path.getsize(logp) > maxb:
            rotated = False
            try:
                src = open(logp, 'rb')
                data = src.read()
                src.close()
                dst = open(logp + '.old', 'wb')
                dst.write(data)
                dst.close()
                open(logp, 'wb').close()
                rotated = True
            except Exception:
                pass
            if not rotated:
                # Hard size bound even if .old is unwritable (never grow unbounded on /rw_data)
                try:
                    open(logp, 'wb').close()
                except Exception:
                    pass
        f = open(logp, 'a')
        f.write(line)
        f.close()
    except Exception:
        pass
if not join_bus():
    wlog('%.2f # tmu-diag: session bus not found\\n' % time.time())
    sys.exit(1)
dm = None
for d in ('/usr/bin', '/bin', '/usr/local/bin'):
    p = os.path.join(d, 'dbus-monitor')
    if os.path.exists(p) and os.access(p, os.X_OK):
        dm = p
        break
if not dm:
    wlog('%.2f # tmu-diag: dbus-monitor missing\\n' % time.time())
    sys.exit(2)
rules = [
    "type='signal',path='/telephone',member='ModemLevel'",
    "type='signal',path='/telephone',member='ModemDataStatus'",
    "type='signal',path='/telephone',member='TMServiceStatus'",
    "type='signal',path='/ibox',member='RegistrationFlag'",
    "type='signal',path='/ibox',member='GISRequestResult'",
    "type='signal',path='/ibox',member='GISDataRequestResult'",
    "type='signal',path='/ibox',member='GISDataAvailable'",
    "type='signal',path='/ibox',member='GISDataAvailableError'",
    "type='signal',path='/ibox',member='IBOXFunctionBlockInvisible'",
    "type='method_call',path='/ibox',member='StartGISRequest'",
    "type='method_call',path='/ibox',member='StartGISDataRequest'",
]
wlog('%.2f # tmu-diag started (read-only) uid=%d\\n' % (time.time(), os.getuid()))
pr = subprocess.Popen([dm, '--session'] + rules, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, close_fds=True)
fd = pr.stdout.fileno()
buf = ''
keep_next = 0
in_modem_level = False
last_ml_val = ''
last_ml_ts = 0.0
ml_hdr = ''
try:
    while run[0]:
        try:
            r, _, _ = select.select([fd], [], [], 1.0)
        except Exception:
            continue
        if not r:
            if pr.poll() is not None:
                break
            continue
        ch = os.read(fd, 4096)
        if not ch:
            break
        buf += ch
        while '\\n' in buf:
            ln, buf = buf.split('\\n', 1)
            s = ln.strip()
            now_t = time.time()
            if 'member=' in s:
                keep_next = 6
                if 'member=ModemLevel' in s:
                    in_modem_level = True
                    ml_hdr = s
                else:
                    in_modem_level = False
                    wlog('%.2f %s\\n' % (now_t, s))
            elif keep_next > 0:
                keep_next -= 1
                if in_modem_level and (s.startswith('uint') or s.startswith('int') or s.startswith('byte ')):
                    in_modem_level = False
                    if s != last_ml_val or (now_t - last_ml_ts >= 60.0):
                        last_ml_val = s
                        last_ml_ts = now_t
                        wlog('%.2f %s | %s\\n' % (now_t, ml_hdr, s[:160]))
                elif (not in_modem_level) and (s.startswith('uint') or s.startswith('int') or
                      s.startswith('boolean') or s.startswith('byte ') or s.startswith('string "/')):
                    wlog('%.2f   %s\\n' % (now_t, s[:160]))
            elif ('Error' in s or 'Failed' in s or 'dbus-monitor:' in s):
                wlog('%.2f # err: %s\\n' % (now_t, s[:180]))
finally:
    try:
        if pr.poll() is None:
            pr.terminate()
    except Exception:
        pass
    for _ in range(10):
        if pr.poll() is not None:
            break
        time.sleep(0.05)
    try:
        if pr.poll() is None:
            pr.kill()
        rc = pr.wait()
    except Exception:
        rc = -1
    wlog('%.2f # tmu-diag stopped rc=%s\\n' % (time.time(), str(rc)))
"""

def _tmu_diag_enabled():
    if ROOT_DIR:
        return False
    for p in (os.path.join(NAVI_DIR, 'enable-bluelink-diag'),
              os.path.join(NAVI_DIR, 'enable-bluelink-diag.txt'),
              os.path.join(RW_DIR, 'enable-bluelink-diag'),
              os.path.join(RW_DIR, 'enable-bluelink-diag.txt')):
        if os.path.exists(p):
            return True
    return False

def find_tmu_diag_procs():
    """Find all (pid, starttime) with DH_TMU_DIAG= and all their descendants (including dbus-monitor)."""
    me = os.getpid()
    tree_pp = {}
    st_map = {}
    matched = set()
    try:
        entries = os.listdir('/proc')
    except OSError:
        entries = []
    for ent in entries:
        if not ent.isdigit():
            continue
        p = int(ent)
        if p == me:
            continue
        info = proc_stat_info(p)
        if info is None:
            continue
        tree_pp[p] = info[0]
        st_map[p] = info[1]
        if proc_has_env_token(p, 'DH_TMU_DIAG='):
            matched.add(p)
    q = list(matched)
    while q:
        cur = q.pop(0)
        for p, pp in tree_pp.items():
            if pp == cur and p not in matched:
                matched.add(p)
                q.append(p)
    return [(p, st_map[p]) for p in sorted(matched, reverse=True) if p in st_map]

_upg_seen = [0.0]

def sweep_upgrade_popup_flag(now, at_start=False):
    # The stock UIStateManagerDaemon shows "update completed" on EVERY boot while upgrade_pass exists and
    # does not remove it after showing. Our AppUpgrade makes it empty; the stock updater writes a date in
    # it, so only an empty one is ours to remove. It stays 15 s so that the stock UI can still read it.
    try:
        if os.path.getsize(UPG_PASS_PATH) != 0:
            _upg_seen[0] = 0.0
            return False
    except OSError:
        _upg_seen[0] = 0.0
        return False
    if not at_start:
        if _upg_seen[0] <= 0.0:
            _upg_seen[0] = now
            return False
        if now - _upg_seen[0] < 15.0:
            return False
    _upg_seen[0] = 0.0
    try:
        os.remove(UPG_PASS_PATH)
        log('removed upgrade_pass (stock "update completed" popup would repeat every boot)')
        return True
    except OSError:
        return False

def sweep_stale_tmu_diag():
    for attempt in range(2):
        procs = find_tmu_diag_procs()
        if not procs:
            return
        sig = signal.SIGTERM if attempt == 0 else signal.SIGKILL
        for p, stt in procs:
            sig_if_same(p, stt, sig)
        deadline = mono_time() + (1.5 if attempt == 0 else 0.5)
        while mono_time() < deadline:
            if not find_tmu_diag_procs():
                return
            time.sleep(0.1)

def start_tmu_diag():
    if not _tmu_diag_enabled():
        return None
    sweep_stale_tmu_diag()
    try:
        for lp in (TMU_DIAG_LOG, TMU_DIAG_LOG + '.old'):
            if not os.path.exists(lp):
                open(lp, 'a').close()
            try:
                os.chown(lp, 500, 500)
                os.chmod(lp, 0x1b6)
            except Exception:
                log('WARN: tmu-diag chmod/chown failed on %s: %s' % (lp, sys.exc_info()[1]))
        env = os.environ.copy()
        env['DH_TMU_DIAG'] = '1'
        env.pop('DH_SESSION', None)
        dn_r = open('/dev/null', 'r')
        dn_w = open('/dev/null', 'w')
        try:
            pr = subprocess.Popen([sys.executable or '/usr/bin/python', '-c', TMU_DIAG_CODE, TMU_DIAG_LOG],
                                  env=env, stdin=dn_r, stdout=dn_w, stderr=dn_w, close_fds=True)
        finally:
            dn_r.close()
            dn_w.close()
        log('started opt-in read-only Bluelink/TMU diag logger pid=%d' % pr.pid)
        return pr
    except Exception:
        log('start_tmu_diag failed: %s' % sys.exc_info()[1])
        return None

def stop_tmu_diag(pr):
    if pr is not None:
        try:
            if pr.poll() is None:
                pr.terminate()
            for _ in range(15):
                if pr.poll() is not None:
                    break
                time.sleep(0.1)
            if pr.poll() is None:
                pr.kill()
            pr.wait()
        except Exception:
            pass
    sweep_stale_tmu_diag()

# ---------- Voice guard: the stock voice recognition (AppVR) is never used ----------
# dh-ui.py makes the AppVR screen invisible and turns each voice key press into Bluetooth voice recognition, also with no
# phone plugged in. Off: an empty file named enable-stock-vr (or .txt) on the SD card or in /rw_data.
def voice_guard_wanted():
    if ROOT_DIR:
        return False
    for d in (NAVI_DIR, RW_DIR):
        for n in ('enable-stock-vr', 'enable-stock-vr.txt'):
            if os.path.exists(os.path.join(d, n)):
                return False
    return True

def start_voice_guard():
    ui = None
    for m in ('aahu', 'dhcp', 'dhwc'):
        p = os.path.join(RW_DIR, m, 'dh-ui.py')
        try:
            if 'dh-vol-idle.osd' in open(p, 'r').read():       # an older dh-ui.py does not know the guard
                ui = p
                break
        except Exception:
            pass
    if ui is None:
        return None
    lp = os.path.join(os.path.dirname(ui), 'bus-diag.log')
    try:
        open(lp, 'a').close()
        os.chmod(lp, 0x1b6)
    except Exception:
        pass
    env = os.environ.copy()
    env.pop('DH_SESSION', None)
    try:
        dn_r = open('/dev/null', 'r')
        dn_w = open('/dev/null', 'w')
        try:
            pr = subprocess.Popen([sys.executable or '/usr/bin/python', ui, '--vol-watch', str(os.getpid()),
                                   '/tmp/dh-vol-idle.osd', lp], env=env, stdin=dn_r, stdout=dn_w, stderr=dn_w, close_fds=True)
        finally:
            dn_r.close()
            dn_w.close()
        log('voice guard started pid=%d (%s)' % (pr.pid, ui))
        return pr
    except Exception:
        log('voice guard failed: %s' % sys.exc_info()[1])
        return None

def stop_voice_guard(pr):
    if pr is None:
        return
    try:
        if pr.poll() is None:
            pr.terminate()
        for _ in range(15):
            if pr.poll() is not None:
                return
            time.sleep(0.1)
        pr.kill()
        pr.wait()
    except Exception:
        pass

# ---------- Read-ahead: the first picture after a boot waited for these files to come from the disk ----------
# One background child, once per boot, lowest CPU and disk priority. It only reads files into the page cache, runs no
# decoder and opens no window. Off: an empty file named disable-preload (or .txt) on the SD card or in /rw_data.
PRELOAD_MAX = 48 * 1024 * 1024

def preload_wanted():
    for d in (NAVI_DIR, RW_DIR):
        for n in ('disable-preload', 'disable-preload.txt'):
            if os.path.exists(os.path.join(d, n)):
                return False
    return True

def preload_roots():
    """Programs and plugins of the video path; the libraries they need are looked up with the system loader."""
    usr = ROOT_DIR + '/usr'
    gst = usr + '/lib/gstreamer-0.10/libgst%s.so'
    elf = [usr + '/bin/gst-launch-0.10', usr + '/lib/libusb-1.0.so.0', usr + '/lib/dri/emgd_drv_video.so']
    for p in ('coreelements', 'h264parse', 'videoparsersbad', 'mixvideoplugin'):
        elf.append(gst % p)
    data = []
    for m, names in (('dhcp', ('libdh-mixwin.so', 'dh-h264dec')), ('aahu', ('libdh-mixwin.so', 'dh-h264dec')), ('dhwc', ())):
        for n in names:
            elf.append(os.path.join(RW_DIR, m, n))
        for n in (m, 'dh-ui.py', 'aa-hud.py', 'cp-video.sh', 'aa-video.sh', '.gst/dhcp-registry.bin', '.gst/aa-registry.bin'):
            data.append(os.path.join(RW_DIR, m, n))
    return elf, data

def preload_files():
    """Full list, each real file once."""
    elf, data = preload_roots()
    out = []
    def add(p):
        try:
            rp = os.path.realpath(p)
            if rp not in out and os.path.isfile(rp):
                out.append(rp)
        except Exception:
            pass
    ld = ROOT_DIR + '/lib/ld-linux.so.2'
    for p in elf:
        if not os.path.isfile(p):
            continue
        add(p)
        try:
            dn = open('/dev/null', 'w')
            try:
                pr = subprocess.Popen([ld, '--list', p], stdout=subprocess.PIPE, stderr=dn, close_fds=True)
                txt = pr.communicate()[0].decode('ascii', 'ignore')
            finally:
                dn.close()
            for ln in txt.splitlines():
                for w in ln.split():
                    if w.startswith('/'):
                        add(w)
        except Exception:
            pass
    for p in data:
        add(p)
    return out

def preload_run():
    t0 = mono_time()
    total = n = 0
    for p in preload_files():
        try:
            fd = os.open(p, os.O_RDONLY)
            try:
                while total < PRELOAD_MAX:
                    b = os.read(fd, 131072)
                    if not b:
                        break
                    total += len(b)
            finally:
                os.close(fd)
            n += 1
        except Exception:
            pass
        if total >= PRELOAD_MAX:
            break
    log('read-ahead done: %d files %d KB in %.1fs' % (n, total // 1024, mono_time() - t0))

def start_preload(lock_fd):
    """Double fork: no zombie, also when this arbiter re-executes itself after an update."""
    if not preload_wanted():
        return
    try:
        pid = os.fork()
    except Exception:
        return
    if pid == 0:
        try:
            try:
                signal.signal(signal.SIGTERM, signal.SIG_DFL)
                signal.signal(signal.SIGINT, signal.SIG_DFL)
                if lock_fd >= 0:
                    os.close(lock_fd)           # only the arbiter itself may hold the lifetime lock
                if os.fork() == 0:
                    signal.alarm(60)
                    os.nice(19)
                    try:
                        # ioprio_set(IOPRIO_WHO_PROCESS, self, best-effort class, lowest level), i386 number
                        if os.uname()[4] in ('i386', 'i486', 'i586', 'i686'):
                            ctypes.CDLL(None).syscall(289, 1, 0, (2 << 13) | 7)
                    except Exception:
                        pass
                    preload_run()
            except Exception:
                pass
        finally:
            os._exit(0)
    try:
        os.waitpid(pid, 0)
    except Exception:
        pass

def launch_session(mode, token, dev):
    cmd = mode_cmd(mode)
    if not cmd:
        return None, ''
    rotate_session_logs()
    env = os.environ.copy()
    env['DH_SESSION'] = token
    env['DH_MODE'] = mode
    env['DH_USB_DEVPATH'] = dev.get('devpath', '')
    env['DH_USB_VID'] = dev.get('vid', '')
    env['DH_USB_PID'] = dev.get('pid', '')
    # Export canonical persistent log paths expected by run-aahu.sh / run-dhcp.sh / run-dhwc.sh
    if mode == 'aa':
        env['AAHU_LOG'] = os.path.join(RW_DIR, 'aahu', 'aahu.log')
    elif mode == 'cp':
        env['DHCP_LOG'] = os.path.join(RW_DIR, 'dhcp', 'dhcp.log')
    elif mode == 'wc':
        env['DHWC_LOG'] = os.path.join(RW_DIR, 'dhwc', 'dhwc.log')
    try:
        dn_r = open('/dev/null', 'r')
        dn_w = open('/dev/null', 'w')
        try:
            proc = subprocess.Popen(cmd, env=env, stdin=dn_r, stdout=dn_w, stderr=dn_w, close_fds=True)
        finally:
            dn_r.close()
            dn_w.close()
        info = proc_stat_info(proc.pid)
        stt = info[1] if info else ''
        return proc, stt
    except Exception:
        log('launch_session %s failed: %s' % (mode, sys.exc_info()[1]))
        return None, ''

def select_candidate(cands, cur_mode, bad_devs):
    """
    Priority rule (Opus + Codex consensus):
    - CCPA ('cp') preempts everything.
    - AA ('aa') and WC ('wc') NEVER preempt each other mid-session.
    - When IDLE: priority order is cp > aa > wc.
    """
    avail = []
    for c in cands:
        key = (c['devpath'], c['vid'])
        if key in bad_devs:
            continue
        if mode_enabled(c['mode']):
            avail.append(c)
    # 1. CCPA always wins
    for c in avail:
        if c['mode'] == 'cp':
            return c
    # 2. If AA or WC is already active, keep it if still eligible
    if cur_mode in ('aa', 'wc'):
        for c in avail:
            if c['mode'] == cur_mode:
                return c
    # 3. Otherwise pick aa, then wc
    for m in ('aa', 'wc'):
        for c in avail:
            if c['mode'] == m:
                return c
    return None

def main():
    lock_fd = acquire_lifetime_lock(LOCK_PATH)
    if lock_fd < 0:
        # Another arbiter instance holds the lifetime flock: exit cleanly
        sys.exit(0)

    try:
        f = open(PID_PATH, 'w')
        f.write('%d\n' % os.getpid())
        f.close()
    except Exception:
        pass

    log('started pid=%d root=%s' % (os.getpid(), ROOT_DIR or '/'))
    write_state('STARTING', '-', '-', '-')
    sweep_upgrade_popup_flag(mono_time(), True)

    # Wait for stock UI (AppHomeMenu + UIStateManagerDaemon) on real car boot before granting first session
    if (not ROOT_DIR) and (not os.environ.get('DH_ARBITER_SELF_UPDATED')):
        log('waiting for stock UI (AppHomeMenu + UIStateManagerDaemon)')
        for _ in range(480):
            if not running[0]:
                break
            has_hm = False
            has_uism = False
            for ent in os.listdir('/proc'):
                if not ent.isdigit():
                    continue
                try:
                    c0 = open('/proc/%s/cmdline' % ent, 'rb').read().split('\0')[0]
                    bn = os.path.basename(c0)
                    if bn == 'AppHomeMenu':
                        has_hm = True
                    elif bn == 'UIStateManagerDaemon':
                        has_uism = True
                except Exception:
                    pass
            if has_hm and has_uism:
                break
            time.sleep(0.5)
        if running[0]:
            start_preload(lock_fd)
            time.sleep(3.0)

    # Sweep any stale DH_SESSION= processes left over from a prior crashed arbiter
    st = 'IDLE'
    active_mode = None
    active_token = None
    active_proc = None
    active_stt = ''
    active_dev = None
    active_start_ts = 0.0
    missing_since = 0.0
    gen = 0
    bad_devs = set()        # (devpath, vid) that failed repeatedly until unplugged
    fail_counts = {}

    stale = find_session_procs(0, '', '')
    if stale:
        log('sweeping %d stale session process(es) at startup' % len(stale))
        if not teardown_session(None, '', '', 'startup stale sweep'):
            log('WARN: stale session process survived startup sweep; holding in STOPPING retry')
            st = 'STOPPING'
            active_token = ''

    if st == 'IDLE' and (not ROOT_DIR) and (not os.environ.get('DH_ARBITER_SELF_UPDATED')) and boot_auto_sync():
        arb_new = os.path.join(RW_DIR, 'dh-arbiter.py')
        if os.path.isfile(arb_new):
            log('re-execing updated dh-arbiter.py')
            os.environ['DH_ARBITER_SELF_UPDATED'] = '1'
            os.close(lock_fd)
            os.execv(sys.executable, [sys.executable, arb_new])

    if not ROOT_DIR:
        if st == 'IDLE':
            cleanup_wc_udev()
        export_boot_logs_once()
        write_op_snapshot(first_boot=True)
        sweep_stale_tmu_diag()

    tmu_diag_proc = start_tmu_diag()
    last_tmu_chk = mono_time()
    last_tmu_start = last_tmu_chk if tmu_diag_proc is not None else 0.0
    guard_proc = start_voice_guard() if voice_guard_wanted() else None
    last_guard_start = last_guard_chk = mono_time()

    if st == 'IDLE':
        write_state('IDLE', '-', '-', '-')

    poll_interval = float(os.environ.get('DH_ARBITER_POLL', '0.5'))
    max_ticks = int(os.environ.get('DH_ARBITER_MAX_TICKS', '0'))
    ticks = 0
    last_op_ts = mono_time()
    last_upg_chk = 0.0

    try:
        while running[0]:
            ticks += 1
            if max_ticks > 0 and ticks > max_ticks:
                break

            cands = scan_usb_candidates()
            present_keys = set((c['devpath'], c['vid']) for c in cands)
            # Clear bad_devs entries once the physical device is unplugged (keyed by devpath+vid, immune to AOA PID change)
            for bk in list(bad_devs):
                if bk not in present_keys:
                    bad_devs.discard(bk)
                    fail_counts.pop(bk, None)

            now = mono_time()
            if now - last_upg_chk >= 5.0:
                last_upg_chk = now
                sweep_upgrade_popup_flag(now)
            if (not ROOT_DIR) and (now - last_tmu_chk >= 10.0):
                last_tmu_chk = now
                want_diag = _tmu_diag_enabled()
                if want_diag:
                    if tmu_diag_proc is not None and tmu_diag_proc.poll() is not None:
                        log('tmu-diag exited rc=%s; will retry after 30s cooldown' % str(tmu_diag_proc.returncode))
                        tmu_diag_proc = None
                    if tmu_diag_proc is None and (now - last_tmu_start >= 30.0):
                        last_tmu_start = now
                        tmu_diag_proc = start_tmu_diag()
                elif tmu_diag_proc is not None:
                    log('enable-bluelink-diag removed: stopping tmu-diag')
                    stop_tmu_diag(tmu_diag_proc)
                    tmu_diag_proc = None
            if (not ROOT_DIR) and (now - last_guard_chk >= 10.0):
                last_guard_chk = now
                if guard_proc is not None and guard_proc.poll() is not None:
                    log('voice guard ended rc=%s' % str(guard_proc.returncode))
                    guard_proc = None
                if not voice_guard_wanted():
                    stop_voice_guard(guard_proc)
                    guard_proc = None
                elif guard_proc is None and now - last_guard_start >= 30.0:
                    last_guard_start = now
                    guard_proc = start_voice_guard()
            if (not ROOT_DIR) and (now - last_op_ts >= 60.0):
                last_op_ts = now
                rotate_session_logs()
                write_op_snapshot(first_boot=False)

            if st == 'ACTIVE':
                # Check if active process died on its own
                if active_proc is not None and active_proc.poll() is not None:
                    rc = active_proc.returncode
                    ran_s = now - active_start_ts
                    log('active mode=%s token=%s exited rc=%s after %.1fs' % (active_mode, active_token, str(rc), ran_s))
                    if active_dev:
                        dk = (active_dev['devpath'], active_dev['vid'])
                        if ran_s >= 20.0:
                            fail_counts.pop(dk, None)
                        else:
                            fail_counts[dk] = fail_counts.get(dk, 0) + 1
                            if fail_counts[dk] >= 5:
                                log('blacklisting crashing device %s until unplug' % str(dk))
                                bad_devs.add(dk)
                    st = 'STOPPING'
                    if teardown_session(active_proc, active_stt, active_token, 'process exited'):
                        st = 'IDLE'
                        active_mode = active_token = active_proc = active_dev = None
                        active_stt = ''
                        missing_since = 0.0
                        write_state('IDLE', '-', '-', '-')
                    continue

                # Check if disabled mid-session
                if not mode_enabled(active_mode):
                    st = 'STOPPING'
                    if teardown_session(active_proc, active_stt, active_token, 'mode disabled'):
                        st = 'IDLE'
                        active_mode = active_token = active_proc = active_dev = None
                        active_stt = ''
                        missing_since = 0.0
                        write_state('IDLE', '-', '-', '-')
                    continue

                # Check CCPA preemption
                want = select_candidate(cands, active_mode, bad_devs)
                if want is not None and want['mode'] == 'cp' and active_mode != 'cp':
                    log('preempting mode=%s for higher-priority CCPA (%s)' % (active_mode, want['devpath']))
                    st = 'STOPPING'
                    if teardown_session(active_proc, active_stt, active_token, 'preempted by CCPA'):
                        st = 'IDLE'
                        active_mode = active_token = active_proc = active_dev = None
                        active_stt = ''
                        missing_since = 0.0
                        write_state('IDLE', '-', '-', '-')
                    continue

                # Check if active mode device is still present (grace period covers USB re-enumeration!)
                still_here = any(c['mode'] == active_mode for c in cands)
                if still_here:
                    missing_since = 0.0
                else:
                    if missing_since <= 0.0:
                        missing_since = now
                    elif (now - missing_since) >= GRACE_SEC.get(active_mode, 12.0):
                        if active_dev:
                            fail_counts.pop((active_dev['devpath'], active_dev['vid']), None)
                        st = 'STOPPING'
                        if teardown_session(active_proc, active_stt, active_token, 'USB removed (grace expired)'):
                            st = 'IDLE'
                            active_mode = active_token = active_proc = active_dev = None
                            active_stt = ''
                            missing_since = 0.0
                            write_state('IDLE', '-', '-', '-')
                        continue

            elif st == 'STOPPING':
                # Retry teardown until 100% verified empty before ever granting next mode
                if teardown_session(active_proc, active_stt, active_token, 'retry stopping'):
                    st = 'IDLE'
                    active_mode = active_token = active_proc = active_dev = None
                    active_stt = ''
                    missing_since = 0.0
                    write_state('IDLE', '-', '-', '-')

            elif st == 'IDLE':
                want = select_candidate(cands, None, bad_devs)
                if want is not None:
                    gen += 1
                    tok = '%s-%d-%d' % (want['mode'], gen, int(time.time()))
                    st = 'STARTING'
                    write_state('STARTING', want['mode'], tok, want['devpath'])
                    log('STARTING mode=%s token=%s dev=%s (%s:%s)' % (
                        want['mode'], tok, want['devpath'], want['vid'], want['pid']))
                    proc, stt = launch_session(want['mode'], tok, want)
                    if proc is not None:
                        active_mode = want['mode']
                        active_token = tok
                        active_proc = proc
                        active_stt = stt
                        active_dev = want
                        active_start_ts = mono_time()
                        missing_since = 0.0
                        st = 'ACTIVE'
                        write_state('ACTIVE', active_mode, active_token, want['devpath'])
                    else:
                        st = 'IDLE'
                        write_state('IDLE', '-', '-', '-')

            time.sleep(poll_interval)
    finally:
        stop_tmu_diag(tmu_diag_proc)
        stop_voice_guard(guard_proc)
        if active_proc is not None or active_token is not None:
            teardown_session(active_proc, active_stt, active_token, 'arbiter exit')
        write_state('IDLE', '-', '-', '-')
        try:
            os.close(lock_fd)
        except Exception:
            pass
        log('exited cleanly')

if __name__ == '__main__':
    main()
