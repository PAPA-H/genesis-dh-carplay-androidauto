#!/bin/sh
# Android Auto vehicle microphone capture wrapper (v7.10d - OEM AppVR GPIO I2S clock + stereo probe):
# Hardened per Carbon + Claude + Codex triple audit:
# 1. Sets LD_LIBRARY_PATH=/app/lib and closes inherited FDs 3..63.
# 2. OEM protection (P0-1): checks /dev/snd/pcmC1D0c AND pcmC1D0p (ignoring ONLY our own arecord child PID,
#    never all arecord by name). If any OEM app (AppVR/AppBtPhone/AppNavi) holds card 1, ABORTS immediately
#    without touching set_gpio or opening arecord (and never falls back to card 1).
# 3. GPIO restore guarantee (P0-2): ALL setup (set_gpio 0x741b, IEC958, arecord) runs inside try/finally;
#    clk_owned is armed BEFORE set_gpio(HIGH); write_all checks stop_req on EINTR; finally terminates arecord
#    within 30ms (backward-clock safe) and restores set_gpio(0x741c) with 3x 5ms retries BEFORE slow logging
#    (well inside aahu/dhcp's 200ms SIGKILL budget); signal handler stays installed across fallback.
# 4. Probe/runtime mutual exclusion (P0-2/P1-2): runtime waits up to 1.5s for /tmp/aa-mic-probe.lock to clear;
#    probe re-checks OEM busy before each card-1 device and checks ALL pcmC1D0c owners (including runtime arecord)
#    before restoring 0x741c; probe skips caching if card-1 was blocked by OEM.
# 5. Live bounded stderr filtering (P1-8): drains arecord stderr via select into <=80 lines in memory (no
#    unbounded /tmp file). Anti-phase guard (P1-5) prevents STEREO_M cancellation when R == -L.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
export LD_LIBRARY_PATH="/app/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
MLOG=/rw_data/aahu/mic-diag.log
ERRLOG=/tmp/aa-mic-err.log
[ "${1:-}" = "--probe-boot" ] || : > /tmp/dh-mic-open     # the phone asks for the mic: dh-ui.py traces what changes

if [ -f "$MLOG" ] && [ "$(wc -c < "$MLOG" 2>/dev/null || echo 0)" -gt 32768 ]; then
  tail -n 80 "$MLOG" > "$MLOG.tmp" 2>/dev/null && mv -f "$MLOG.tmp" "$MLOG" 2>/dev/null
fi

if [ "${1:-}" = "--probe-boot" ]; then
  [ -e /tmp/aa-mic-probed ] && exit 0
  mkdir /tmp/aa-mic-probe.lock 2>/dev/null || exit 0
  exec python - "$MLOG" 2>/dev/null <<'PYEOF'
import array, ctypes, math, os, re, select, signal, subprocess, sys, time

try:
    os.closerange(3, 64)
except Exception:
    pass

MLOG = sys.argv[1]
LOCK = '/tmp/aa-mic-probe.lock'
PIDF = '/tmp/aa-mic-probe.pid'
BEST = '/tmp/aa-mic-best-dev'
PROBED = '/tmp/aa-mic-probed'
IEC_DEV = 'plughw:0,1'
CARD1_DEVS = ['plughw:1,0'] + ['plughw:1,0,%d' % i for i in range(6)] + ['hw:1,0,0']
CARD0_DEVS = [IEC_DEV, 'plughw:0,0']
MIN_AC_PEAK = 24
MAX_AC_RMS = 6000
OPEN_S = 0.80
LISTEN_S = 0.35
GPIO_I2S_HIGH = 0x741b
GPIO_I2S_LOW  = 0x741c

def is_card1(dev):
    return (dev.startswith('plughw:1') or dev.startswith('hw:1') or
            dev.startswith('default:1') or dev == 'plug:vr_chan')

def peek_appvr_dev():
    try:
        if not os.path.isfile('/app/bin/AppVR'):
            return
        f = open('/app/bin/AppVR', 'rb')
        try:
            f.seek(0x826748)
            raw = f.read(64)
        finally:
            f.close()
        s = raw.split(b'\x00', 1)[0]
        if isinstance(raw, str):
            hx = ' '.join(['%02x' % ord(c) for c in raw[:24]])
            asc = ''.join([c if 32 <= ord(c) <= 126 else '.' for c in s[:48]])
        else:
            hx = ' '.join(['%02x' % c for c in raw[:24]])
            asc = ''.join([chr(c) if 32 <= c <= 126 else '.' for c in s[:48]])
        lg('AppVR@0x826748: str=%r hex=[%s]' % (asc, hx))
    except Exception:
        pass

devnull = open('/dev/null', 'r+')

def lg(msg):
    try:
        f = open(MLOG, 'a')
        try:
            f.write('%s [aa-mic-probe] %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), msg))
        finally:
            f.close()
    except Exception:
        pass

def put(path, text):
    tmp = path + '.tmp'
    try:
        try: os.unlink(tmp)
        except Exception: pass
        f = open(tmp, 'w')
        try:
            f.write(text + '\n')
        finally:
            f.close()
        os.rename(tmp, path)
    except Exception:
        lg('cannot write %s: %s' % (path, sys.exc_info()[1]))

def start(argv, keep_err=False):
    return subprocess.Popen(argv, stdin=devnull, stdout=subprocess.PIPE,
                            stderr=(subprocess.PIPE if keep_err else devnull), close_fds=True)

def wait_end(p, limit):
    end = time.time() + limit
    while p.poll() is None and 0.0 <= end - time.time() <= limit:
        time.sleep(0.01)
    return p.poll()

def stop(p):
    if p.poll() is None:
        try: p.terminate()
        except Exception: pass
        if wait_end(p, 0.05) is None:
            try: p.kill()
            except Exception: pass
            wait_end(p, 0.10)
    try: p.stdout.close()
    except Exception: pass

def card1_owners(own_child_pid=0, include_all_arecord=True):
    # Check both capture (pcmC1D0c) and playback (pcmC1D0p) on card 1 (AppVR, AppBtPhone, AppNavi)
    owners = []
    skip = set([str(os.getpid()), str(os.getppid())])
    if own_child_pid > 0:
        skip.add(str(own_child_pid))
    try:
        for pid in os.listdir('/proc'):
            if not pid.isdigit() or pid in skip:
                continue
            fddir = '/proc/%s/fd' % pid
            try: fns = os.listdir(fddir)
            except Exception: continue
            for fn in fns:
                try: tgt = os.readlink('%s/%s' % (fddir, fn))
                except Exception: continue
                if tgt in ('/dev/snd/pcmC1D0c', '/dev/snd/pcmC1D0p'):
                    try: nm = open('/proc/%s/comm' % pid).read().strip()
                    except Exception: nm = '?'
                    if include_all_arecord or nm != 'arecord':
                        owners.append('%s(%s)->%s' % (nm, pid, tgt))
                        break
    except Exception:
        pass
    return owners

_gpio_lib = None
_gpio_err_logged = False
def set_i2s_clk(high, retries=1):
    global _gpio_lib, _gpio_err_logged
    if _gpio_lib is None:
        cands = []
        env_lib = os.environ.get('DH_GPIO_LIB', '')
        if env_lib:
            cands.append(env_lib)
        cands.extend(['/app/lib/libDHAVN_gpioCtl.so.1', '/app/lib/libDHAVN_gpioCtl.so.1.0.0'])
        for p in cands:
            if not os.path.exists(p):
                continue
            try:
                lib = ctypes.CDLL(p)
                lib.set_gpio.argtypes = [ctypes.c_int]
                lib.set_gpio.restype = ctypes.c_int
                _gpio_lib = lib
                break
            except Exception:
                if not _gpio_err_logged:
                    _gpio_err_logged = True
                    lg('gpio load failed %s: %s' % (p, sys.exc_info()[1]))
    if _gpio_lib is None:
        return False, -999
    cmd = GPIO_I2S_HIGH if high else GPIO_I2S_LOW
    rc = -998
    for attempt in range(max(1, retries)):
        try:
            rc = int(_gpio_lib.set_gpio(cmd))
            if rc >= 0:
                return True, rc
        except Exception:
            rc = -998
        if attempt + 1 < retries:
            time.sleep(0.005)
    return False, rc

def iec958(new=None):
    out = ''
    try:
        p = start(['amixer', '-c', '0'] + (['cset', 'numid=10', new] if new else ['cget', 'numid=10']))
        try:
            if wait_end(p, 0.8) is not None:
                out = p.stdout.read()
        finally:
            stop(p)
    except Exception:
        return ''
    if not isinstance(out, str):
        out = out.decode('ascii', 'ignore')
    m = re.search(r':\s*values=(on|off)', out)
    return m.group(1) if (m and 'IEC958 Capture Switch' in out) else ''

def ch_stats(samples):
    n = len(samples)
    if n == 0:
        return 0, 0, 0, 0
    s_sum = 0; raw_pk = 0
    for x in samples:
        s_sum += x
        ax = -x if x < 0 else x
        if ax > raw_pk: raw_pk = ax
    dc = int(s_sum / float(n))
    ac_pk = 0; sq = 0.0
    for x in samples:
        d = x - dc
        ad = -d if d < 0 else d
        if ad > ac_pk: ac_pk = ad
        sq += d * d
    return raw_pk, ac_pk, int(math.sqrt(sq / float(n))), dc

def is_valid_ch(raw_pk, ac_pk, ac_rms):
    if ac_pk < MIN_AC_PEAK:
        return False, 'silent'
    if raw_pk >= 32000 and ac_rms >= 10000:
        return False, 'rail_noise'
    if ac_rms > MAX_AC_RMS:
        return False, 'digital_noise'
    return True, 'ok'

def listen(dev, rate, chans, extra_args=None):
    try:
        cmd = ['arecord', '-q', '-D', dev, '-t', 'raw', '-f', 'S16_LE', '-r', str(rate), '-c', str(chans)]
        if extra_args:
            cmd.extend(extra_args)
        cmd.append('-')
        p = start(cmd, keep_err=True)
    except Exception:
        return 'arecord_err:%s' % sys.exc_info()[1], b''
    buf = b''; rc = None; err_raw = b''
    try:
        fd = p.stdout.fileno()
        efd = p.stderr.fileno() if p.stderr is not None else -1
        limit = OPEN_S
        end = time.time() + limit
        while True:
            left = end - time.time()
            if not (0.0 < left <= limit):
                break
            rlist = [fd] + ([efd] if efd >= 0 else [])
            r, _, _ = select.select(rlist, [], [], left)
            if not r:
                break
            if efd >= 0 and efd in r:
                ec = os.read(efd, 4096)
                if not ec:
                    efd = -1
                elif len(err_raw) < 512:
                    err_raw += ec[:512 - len(err_raw)]
            if fd in r:
                chunk = os.read(fd, 8192)
                if not chunk:
                    break
                if not buf:
                    limit = LISTEN_S
                    end = time.time() + limit
                buf += chunk
        if not buf:
            rc = wait_end(p, 0.10)
            if efd >= 0 and len(err_raw) < 512:
                try:
                    er, _, _ = select.select([efd], [], [], 0.02)
                    if er:
                        err_raw += os.read(efd, 512 - len(err_raw))
                except Exception:
                    pass
    finally:
        try:
            if p.stderr is not None: p.stderr.close()
        except Exception:
            pass
        stop(p)
    emsg = err_raw.decode('ascii', 'ignore').replace('\n', ' ').strip()[:120]
    if buf:
        return 'ok', buf
    st = 'no_data' if rc is None else 'rc=%s' % rc
    return (st + (' err=%s' % emsg if emsg else '')), b''

def eval_buf(dev, rate, chans, buf):
    exp = int(rate * 2 * chans * LISTEN_S)
    min_b = max(640 * chans, int(exp * 0.30))
    max_b = int(exp * 1.65)
    nbytes = len(buf)
    frame_b = 2 * chans
    n = (nbytes // frame_b) * frame_b
    arr = array.array('h')
    if n > 0:
        arr.fromstring(buf[:n])
        if sys.byteorder != 'little':
            arr.byteswap()
    if chans == 2:
        la = arr[0::2]; ra = arr[1::2]
        l_raw, l_ac, l_rms, l_dc = ch_stats(la)
        r_raw, r_ac, r_rms, r_dc = ch_stats(ra)
        lok, lwhy = is_valid_ch(l_raw, l_ac, l_rms)
        rok, rwhy = is_valid_ch(r_raw, r_ac, r_rms)
        info = 'L(pk=%d ac=%d rms=%d dc=%d:%s) R(pk=%d ac=%d rms=%d dc=%d:%s)' % (
            l_raw, l_ac, l_rms, l_dc, lwhy, r_raw, r_ac, r_rms, r_dc, rwhy)
        if nbytes < min_b:
            return '', 'truncated(%d<%d) %s' % (nbytes, min_b, info)
        if nbytes > max_b:
            return '', 'bad_rate(%d>%d) %s' % (nbytes, max_b, info)
        if lok and rok:
            if l_rms >= max(1, r_rms) * 6:
                spec = 'STEREO_L:%d:%s' % (rate, dev)
            elif r_rms >= max(1, l_rms) * 6:
                spec = 'STEREO_R:%d:%s' % (rate, dev)
            else:
                # Anti-phase guard: verify (L+R)>>1 does not cancel out (differential stereo I2S)
                mix_a = [(la[i] + ra[i]) >> 1 for i in xrange(len(la))]
                _, _, m_rms, _ = ch_stats(mix_a)
                if m_rms * 2 < max(l_rms, r_rms):
                    spec = ('STEREO_L:%d:%s' if l_rms >= r_rms else 'STEREO_R:%d:%s') % (rate, dev)
                else:
                    spec = 'STEREO_M:%d:%s' % (rate, dev)
            return spec, 'VALID:%s %s' % (spec.split(':')[0], info)
        if lok:
            return 'STEREO_L:%d:%s' % (rate, dev), 'VALID:STEREO_L %s' % info
        if rok:
            return 'STEREO_R:%d:%s' % (rate, dev), 'VALID:STEREO_R %s' % info
        return '', 'reject %s' % info
    else:
        m_raw, m_ac, m_rms, m_dc = ch_stats(arr)
        mok, mwhy = is_valid_ch(m_raw, m_ac, m_rms)
        info = 'M(pk=%d ac=%d rms=%d dc=%d:%s)' % (m_raw, m_ac, m_rms, m_dc, mwhy)
        if nbytes < min_b:
            return '', 'truncated(%d<%d) %s' % (nbytes, min_b, info)
        if nbytes > max_b:
            return '', 'bad_rate(%d>%d) %s' % (nbytes, max_b, info)
        if mok:
            spec = dev if rate == 16000 else ('%d:%s' % (rate, dev))
            return spec, 'VALID:MONO %s' % info
        return '', 'reject %s' % info

def on_signal(num, frame):
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    raise SystemExit(0)

best = ''
clk_owned = False
toggled_iec = False
completed = False
c1_skipped = False
signal.signal(signal.SIGTERM, on_signal)
signal.signal(signal.SIGINT, on_signal)
put(PIDF, str(os.getpid()))
try:
    c1_busy = card1_owners(0, include_all_arecord=True)
    iec = iec958()
    lg('start R1.0.0+ (AppVR GPIO 0x741b + stereo c=2 + p4096 diag), c1_owners=%s IEC958=%s' % (
        ','.join(c1_busy[:4]) if c1_busy else 'none', iec or 'unknown'))
    peek_appvr_dev()

    if c1_busy:
        c1_skipped = True
        lg('card1 busy (%s); skipping card1 GPIO & probe' % ','.join(c1_busy[:4]))
    else:
        # Arm clk_owned BEFORE set_gpio(HIGH) so SIGTERM mid-call still restores LOW in finally!
        clk_owned = True
        ok_clk, rc_clk = set_i2s_clk(True, retries=3)
        if not ok_clk:
            clk_owned = False
        lg('set_gpio(0x741b 122880Hz) -> ok=%s rc=%d' % (ok_clk, rc_clk))
        if ok_clk:
            time.sleep(0.05)
        for rate in (16000, 48000):
            if best or c1_skipped:
                break
            devs = CARD1_DEVS if rate == 16000 else ['plughw:1,0', 'plughw:1,0,0']
            for dev in devs:
                busy_now = card1_owners(0, include_all_arecord=True)
                if busy_now:
                    c1_skipped = True
                    lg('card1 became busy (%s) mid-probe; aborting card1' % ','.join(busy_now[:4]))
                    break
                res, buf = listen(dev, rate, 2)
                spec, detail = eval_buf(dev, rate, 2, buf) if res == 'ok' else ('', res)
                lg('%-12s r=%-5d c=2 bytes=%-5d %s' % (dev, rate, len(buf), detail))
                if spec and not best:
                    best = spec
                # Diagnostic comparison: AppVR 0x082e3270 calls snd_pcm_hw_params_set_period_size_near(4096) on ch=3
                if dev == 'plughw:1,0,3' and rate == 16000 and not card1_owners(0, include_all_arecord=True):
                    res4, buf4 = listen(dev, 16000, 2, ['--period-size', '4096'])
                    _, det4 = eval_buf(dev, 16000, 2, buf4) if res4 == 'ok' else ('', res4)
                    lg('%-12s r=16000 c=2 p=4096 bytes=%-5d %s' % (dev, len(buf4), det4))
        if clk_owned:
            if not card1_owners(0, include_all_arecord=True):
                ok_lo, rc_lo = set_i2s_clk(False, retries=3)
                lg('set_gpio(0x741c 112896Hz restore) -> ok=%s rc=%d' % (ok_lo, rc_lo))
            clk_owned = False

    if not best and not c1_skipped:
        for dev in CARD0_DEVS:
            if dev == IEC_DEV and iec == 'off':
                toggled_iec = True
                lg('IEC958 Capture Switch set: %s' % (iec958('on') or 'no answer'))
            res, buf = listen(dev, 16000, 1)
            spec, detail = eval_buf(dev, 16000, 1, buf) if res == 'ok' else ('', res)
            lg('%-12s r=16000 c=1 bytes=%-5d %s' % (dev, len(buf), detail))
            if spec and not best:
                best = spec
            if toggled_iec:
                lg('IEC958 Capture Switch put back: %s' % (iec958('off') or 'no answer'))
                toggled_iec = False
    if not c1_skipped:
        completed = True
except Exception:
    lg('probe error: %s' % sys.exc_info()[1])
finally:
    if clk_owned and not card1_owners(0, include_all_arecord=True):
        ok_lo, rc_lo = set_i2s_clk(False, retries=3)
        lg('set_gpio(0x741c finally restore) -> ok=%s rc=%d' % (ok_lo, rc_lo))
    if toggled_iec:
        lg('IEC958 Capture Switch put back: %s' % (iec958('off') or 'no answer'))
    if best:
        put(BEST, best)
    elif completed and os.path.exists(BEST):
        try: os.unlink(BEST)
        except Exception: pass
    if completed:
        lg('chosen=%s' % (best or 'none (fallback STEREO_L:16000:plughw:1,0,3)'))
        put(PROBED, best or 'none')
    else:
        lg('probe incomplete/busy (not cached)')
    try: os.unlink(PIDF)
    except Exception: pass
    try: os.rmdir(LOCK)
    except Exception: pass
PYEOF
fi

# Runtime recording takes strict priority over any in-flight boot probe: wait up to 1.5s for probe lock to clear!
if [ -r /tmp/aa-mic-probe.pid ] || [ -d /tmp/aa-mic-probe.lock ]; then
  if [ -r /tmp/aa-mic-probe.pid ]; then
    PPID_PR=$(head -n 1 /tmp/aa-mic-probe.pid 2>/dev/null | tr -d ' \t\r\n')
    case "$PPID_PR" in
      ''|*[!0-9]*) ;;
      *)
        if [ -r "/proc/$PPID_PR/cmdline" ] && tr '\0' ' ' < "/proc/$PPID_PR/cmdline" 2>/dev/null | grep -qE 'python|aa-mic|cp-mic'; then
          kill -TERM "$PPID_PR" 2>/dev/null || true
        fi
        ;;
    esac
  fi
  i=0
  while [ "$i" -lt 30 ] && [ -d /tmp/aa-mic-probe.lock ]; do
    sleep 0.05 2>/dev/null || usleep 50000 2>/dev/null || sleep 1
    i=$((i + 1))
  done
fi

DEV="${AAHU_MIC_DEV:-}"
if [ -z "$DEV" ] && [ -r /rw_data/aahu/mic-dev ]; then
  DEV=$(head -n 1 /rw_data/aahu/mic-dev 2>/dev/null | tr -d ' \t\r\n')
fi
if [ -z "$DEV" ] && [ -r /tmp/aa-mic-best-dev ]; then
  read -r DEV < /tmp/aa-mic-best-dev || true
fi
[ -n "$DEV" ] || DEV="STEREO_L:16000:plughw:1,0,3"

exec python - "aa-mic" "$DEV" "$MLOG" "$ERRLOG" 2>/dev/null <<'PYEOF'
import array, ctypes, errno, fcntl, math, os, select, signal, subprocess, sys, time

try:
    os.closerange(3, 64)
except Exception:
    pass

TAG = sys.argv[1]
SPEC = sys.argv[2]
MLOG = sys.argv[3]
ERRLOG = sys.argv[4]
FALLBACK_SPEC = 'STEREO_L:16000:plughw:1,0,3'
GPIO_I2S_HIGH = 0x741b
GPIO_I2S_LOW  = 0x741c

try:
    import audioop
except Exception:
    audioop = None

def lg(msg):
    try:
        f = open(MLOG, 'a')
        try:
            f.write('%s [%s] %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), TAG, msg))
        finally:
            f.close()
    except Exception:
        pass

def parse_spec(s):
    mode = 'MONO'; rate = 16000; endi = 'le'; dev = s.strip()
    if dev.startswith('STEREO_L:'): mode = 'L'; dev = dev[9:]
    elif dev.startswith('STEREO_R:'): mode = 'R'; dev = dev[9:]
    elif dev.startswith('STEREO_M:'): mode = 'M'; dev = dev[9:]
    elif dev.startswith('S16_BE:'): endi = 'be'; dev = dev[7:]
    if dev.startswith('48000:'): rate = 48000; dev = dev[6:]
    elif dev.startswith('16000:'): rate = 16000; dev = dev[6:]
    chans = 2 if mode in ('L', 'R', 'M') else 1
    return mode, rate, chans, endi, dev

def is_card1(dev):
    return (dev.startswith('plughw:1') or dev.startswith('hw:1') or
            dev.startswith('default:1') or dev == 'plug:vr_chan')

def card1_other_owners(own_child_pid=0):
    skip = set([str(os.getpid()), str(os.getppid())])
    if own_child_pid > 0:
        skip.add(str(own_child_pid))
    found = []
    try:
        for pid in os.listdir('/proc'):
            if not pid.isdigit() or pid in skip:
                continue
            fddir = '/proc/%s/fd' % pid
            try: fns = os.listdir(fddir)
            except Exception: continue
            for fn in fns:
                try: tgt = os.readlink('%s/%s' % (fddir, fn))
                except Exception: continue
                if tgt in ('/dev/snd/pcmC1D0c', '/dev/snd/pcmC1D0p'):
                    try: nm = open('/proc/%s/comm' % pid).read().strip()
                    except Exception: nm = '?'
                    found.append('%s(%s)->%s' % (nm, pid, tgt))
                    break
    except Exception:
        pass
    return found

_gpio_lib = None
_gpio_err_logged = False
def set_i2s_clk(high, retries=1):
    global _gpio_lib, _gpio_err_logged
    if _gpio_lib is None:
        cands = []
        env_lib = os.environ.get('DH_GPIO_LIB', '')
        if env_lib:
            cands.append(env_lib)
        cands.extend(['/app/lib/libDHAVN_gpioCtl.so.1', '/app/lib/libDHAVN_gpioCtl.so.1.0.0'])
        for p in cands:
            if not os.path.exists(p):
                continue
            try:
                lib = ctypes.CDLL(p)
                lib.set_gpio.argtypes = [ctypes.c_int]
                lib.set_gpio.restype = ctypes.c_int
                _gpio_lib = lib
                break
            except Exception:
                if not _gpio_err_logged:
                    _gpio_err_logged = True
                    lg('gpio load failed %s: %s' % (p, sys.exc_info()[1]))
    if _gpio_lib is None:
        return False, -999
    cmd = GPIO_I2S_HIGH if high else GPIO_I2S_LOW
    rc = -998
    for attempt in range(max(1, retries)):
        try:
            rc = int(_gpio_lib.set_gpio(cmd))
            if rc >= 0:
                return True, rc
        except Exception:
            rc = -998
        if attempt + 1 < retries:
            time.sleep(0.005)
    return False, rc

def iec958_set(val):
    try:
        dn = open('/dev/null', 'r+')
        try:
            p = subprocess.Popen(['amixer', '-c', '0', '-q', 'cset', 'numid=10', val],
                                 stdin=dn, stdout=dn, stderr=dn, close_fds=True)
            end = time.time() + 0.25
            while p.poll() is None and 0.0 <= end - time.time() <= 0.25:
                time.sleep(0.01)
            if p.poll() is None:
                try: p.kill()
                except Exception: pass
                return False
            return p.returncode == 0
        finally:
            dn.close()
    except Exception:
        return False

def iec958_is_off():
    try:
        dn = open('/dev/null', 'r+')
        try:
            p = subprocess.Popen(['amixer', '-c', '0', 'cget', 'numid=10'],
                                 stdin=dn, stdout=subprocess.PIPE, stderr=dn, close_fds=True)
            end = time.time() + 0.30
            while p.poll() is None and 0.0 <= end - time.time() <= 0.30:
                time.sleep(0.01)
            if p.poll() is None:
                try: p.kill()
                except Exception: pass
                return False
            out = p.stdout.read()
            if not isinstance(out, str):
                out = out.decode('ascii', 'ignore')
            return ('IEC958' in out) and ('values=off' in out)
        finally:
            dn.close()
    except Exception:
        return False

stop_req = [False]
def on_sig(num, frame):
    stop_req[0] = True

signal.signal(signal.SIGTERM, on_sig)
signal.signal(signal.SIGINT, on_sig)
signal.signal(signal.SIGPIPE, signal.SIG_IGN)

def write_all(fd, data):
    off = 0; n = len(data)
    while off < n:
        if stop_req[0]:
            return False
        try:
            w = os.write(fd, data[off:])
            if w <= 0: return False
            off += w
        except OSError:
            e = sys.exc_info()[1]
            if e.errno == errno.EINTR:
                if stop_req[0]: return False
                continue
            return False
    return True

def run_once(spec):
    mode, rate, chans, endi, dev = parse_spec(spec)
    decim = 3 if rate == 48000 else 1
    clk_owned = False; iec_owned = False
    p = None; dn = None
    sent_bytes = 0
    l_pk = 0; r_pk = 0; o_pk = 0
    l_sq = 0.0; r_sq = 0.0; o_sq = 0.0
    stat_n = 0; o_stat_n = 0
    err_lines = []; err_buf = b''
    t0 = time.time(); rc = 1
    lv_pk = 0; lv_all = 0; lv_t = t0; lv = []     # loudest sample per second over the whole capture (voice or only noise?)

    try:
        if is_card1(dev):
            busy = card1_other_owners(0)
            # Stock voice recognition and the trace let go of the mic a moment later: wait for it, max 4 s
            w_end = time.time() + 4.0
            while busy and not stop_req[0] and 0.0 < w_end - time.time() <= 4.0:
                time.sleep(0.1)
                busy = card1_other_owners(0)
            if busy:
                lg('ABORT %s: card1 held by OEM (%s)' % (spec, ','.join(busy[:4])))
                return 2, 0, 0.0
            # Arm clk_owned BEFORE set_gpio(HIGH) so any exception/signal inside restores LOW!
            clk_owned = True
            ok_clk, rc_clk = set_i2s_clk(True, retries=3)
            if not ok_clk:
                clk_owned = False
            lg('opening %s mode=%s r=%d c=%d gpio(0x741b)=%s(%d)' % (dev, mode, rate, chans, ok_clk, rc_clk))
            if ok_clk:
                time.sleep(0.03)
        else:
            if dev == 'plughw:0,1' and iec958_is_off():
                iec_owned = True
                if not iec958_set('on'):
                    iec_owned = False
            lg('opening %s mode=%s r=%d c=%d endi=%s iec=%d' % (dev, mode, rate, chans, endi, 1 if iec_owned else 0))

        if stop_req[0]:
            return 0, 0, time.time() - t0

        dn = open('/dev/null', 'r')
        p = subprocess.Popen(
            ['arecord', '-q', '-D', dev, '-t', 'raw', '-f', 'S16_LE', '-r', str(rate), '-c', str(chans), '-'],
            stdin=dn, stdout=subprocess.PIPE, stderr=subprocess.PIPE, close_fds=True)
        rfd = p.stdout.fileno()
        efd = p.stderr.fileno()
        try:
            fcntl.fcntl(efd, fcntl.F_SETFL, fcntl.fcntl(efd, fcntl.F_GETFL) | os.O_NONBLOCK)
        except Exception:
            pass
        step = 2 * chans * decim
        buf = b''
        efd_open = True
        last_oem_chk = time.time()
        while not stop_req[0]:
            rfds = [rfd, efd] if efd_open else [rfd]
            try:
                rr, _, _ = select.select(rfds, [], [], 0.20)
            except select.error:
                e = sys.exc_info()[1]
                if e[0] == errno.EINTR:
                    continue
                break
            if efd_open and (efd in rr):
                try:
                    ec = os.read(efd, 2048)
                except OSError:
                    ec = b''
                if not ec:
                    efd_open = False
                elif len(err_lines) < 80:
                    err_buf += ec
                    while b'\n' in err_buf and len(err_lines) < 80:
                        ln, err_buf = err_buf.split(b'\n', 1)
                        s = ln.decode('ascii', 'ignore')
                        if 'pcm.c:24' not in s and 'pcm.c:67' not in s and s.strip():
                            err_lines.append(s[:200])
                    if len(err_buf) > 4096:
                        err_buf = err_buf[-1024:]
            if is_card1(dev) and (time.time() - last_oem_chk >= 1.5 or time.time() < last_oem_chk):
                last_oem_chk = time.time()
                other = card1_other_owners(p.pid)
                if other:
                    lg('yielding card1 mid-capture to OEM (%s)' % ','.join(other[:4]))
                    break
            if rfd not in rr:
                continue
            try:
                chunk = os.read(rfd, 4096)
            except OSError:
                e = sys.exc_info()[1]
                if e.errno == errno.EINTR: continue
                break
            if not chunk:
                break
            buf += chunk
            n = (len(buf) // step) * step
            if not n:
                continue
            raw = buf[:n]; buf = buf[n:]
            collect = (stat_n < 16000)
            need_arr = (chans == 2 or endi == 'be' or decim > 1 or collect)
            if need_arr:
                arr = array.array('h')
                arr.fromstring(raw)
                if (sys.byteorder != 'little') ^ (endi == 'be'):
                    arr.byteswap()
                if chans == 2:
                    la = arr[0::2]; ra = arr[1::2]
                    if collect:
                        for x in la:
                            ax = -x if x < 0 else x
                            if ax > l_pk: l_pk = ax
                            l_sq += x * x
                        for x in ra:
                            ax = -x if x < 0 else x
                            if ax > r_pk: r_pk = ax
                            r_sq += x * x
                        stat_n += len(la)
                    # Anti-phase / rail-noise guard when starting in STEREO_M fallback
                    if mode == 'M' and stat_n >= 3200 and o_stat_n >= 3200:
                        lr = int(math.sqrt(l_sq / float(stat_n)))
                        rr_rms = int(math.sqrt(r_sq / float(stat_n)))
                        orr = int(math.sqrt(o_sq / float(o_stat_n)))
                        if rr_rms > 6000 and lr <= 6000:
                            mode = 'L'
                        elif lr > 6000 and rr_rms <= 6000:
                            mode = 'R'
                        elif orr * 2 < max(lr, rr_rms):
                            mode = 'L' if lr >= rr_rms else 'R'
                    if mode == 'L':
                        out_a = la
                    elif mode == 'R':
                        out_a = ra
                    elif audioop is not None and endi == 'le' and decim == 1 and sys.byteorder == 'little':
                        out_b = audioop.tomono(raw, 2, 0.5, 0.5)
                        out_a = None
                    else:
                        out_a = array.array('h', ((la[i] + ra[i]) >> 1 for i in xrange(len(la))))
                else:
                    if collect:
                        for x in arr:
                            ax = -x if x < 0 else x
                            if ax > o_pk: o_pk = ax
                            o_sq += x * x
                        stat_n += len(arr); o_stat_n += len(arr)
                    out_a = arr
                if out_a is not None:
                    if decim == 3:
                        out_a = array.array('h', ((out_a[i] + out_a[i+1] + out_a[i+2]) // 3 for i in xrange(0, len(out_a), 3)))
                    if sys.byteorder != 'little':
                        out_a.byteswap()
                    out_b = out_a.tostring()
                if chans == 2 and collect:
                    oa = array.array('h')
                    oa.fromstring(out_b)
                    if sys.byteorder != 'little': oa.byteswap()
                    for x in oa:
                        ax = -x if x < 0 else x
                        if ax > o_pk: o_pk = ax
                        o_sq += x * x
                    o_stat_n += len(oa)
            else:
                out_b = raw
            if audioop is not None and sys.byteorder == 'little':
                lv_pk = max(lv_pk, audioop.max(out_b, 2))
                now_lv = time.time()
                if now_lv - lv_t >= 1.0 or now_lv < lv_t:
                    lv_all = max(lv_all, lv_pk)
                    if len(lv) < 60: lv.append(lv_pk)
                    lv_pk = 0; lv_t = now_lv
            if not write_all(1, out_b):
                break
            sent_bytes += len(out_b)
        rc = p.poll()
        if rc is None:
            rc = 0
    finally:
        # FAST PATH (<30ms) BEFORE aahu/dhcp 200ms SIGKILL: kill arecord + restore GPIO 0x741c FIRST!
        child_pid = p.pid if p is not None else 0
        if p is not None and p.poll() is None:
            try: p.terminate()
            except Exception: pass
            end_w = time.time() + 0.03
            while p.poll() is None and 0.0 <= end_w - time.time() <= 0.05:
                time.sleep(0.005)
            if p.poll() is None:
                try: p.kill()
                except Exception: pass
        if clk_owned:
            if not card1_other_owners(child_pid):
                ok_lo, rc_lo = set_i2s_clk(False, retries=3)
                clk_msg = ' gpio(0x741c)=%s(%d)' % (ok_lo, rc_lo)
            else:
                clk_msg = ' gpio(kept-for-OEM)'
        else:
            clk_msg = ''
        if iec_owned:
            iec958_set('off')
        if p is not None:
            try: p.stdout.close()
            except Exception: pass
            try: p.stderr.close()
            except Exception: pass
            if p.poll() is None:
                end_w2 = time.time() + 0.05
                while p.poll() is None and 0.0 <= end_w2 - time.time() <= 0.05:
                    time.sleep(0.005)
            if p.returncode is not None:
                rc = p.returncode
        if dn is not None:
            try: dn.close()
            except Exception: pass
        lg('closed %s: sent=%dB rc=%d%s' % (dev, sent_bytes, rc, clk_msg))
        if sent_bytes: lg('level whole capture: max=%d per second=%s' % (max(lv_all, lv_pk), ' '.join([str(x) for x in lv + [lv_pk]])))
        if stat_n > 0:
            if chans == 2:
                l_rms = int(math.sqrt(l_sq / float(stat_n)))
                r_rms = int(math.sqrt(r_sq / float(stat_n)))
                o_rms = int(math.sqrt(o_sq / float(max(1, o_stat_n))))
                lg('capture stats (first %d fr): L(pk=%d rms=%d) R(pk=%d rms=%d) out(pk=%d rms=%d)' % (
                    stat_n, l_pk, l_rms, r_pk, r_rms, o_pk, o_rms))
            else:
                o_rms = int(math.sqrt(o_sq / float(stat_n)))
                lg('capture stats (first %d fr): M(pk=%d rms=%d)' % (stat_n, o_pk, o_rms))
        if err_lines:
            try:
                try: os.unlink(ERRLOG)
                except Exception: pass
                f = open(ERRLOG, 'w')
                try: f.write('\n'.join(err_lines[:80]) + '\n')
                finally: f.close()
            except Exception:
                pass
    return rc, sent_bytes, time.time() - t0

try: os.unlink(ERRLOG)
except Exception: pass

rc, sent, dt = run_once(SPEC)
# Never retry card-1 fallback if OEM held card 1 (rc == 2) or SIGTERM arrived!
if (not stop_req[0]) and rc not in (0, 2) and sent == 0 and dt <= 2.5 and SPEC != FALLBACK_SPEC:
    lg('%s failed rc=%d dt=%.1fs -> fallback %s' % (SPEC, rc, dt, FALLBACK_SPEC))
    rc, sent, dt = run_once(FALLBACK_SPEC)
sys.exit(0 if stop_req[0] else rc)
PYEOF
