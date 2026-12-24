#!/bin/sh
# Android Auto vehicle microphone capture wrapper (v7.8):
# 1. aahu.c closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Without arguments (aahu, when the phone opens the mic) it records at once and NEVER probes: a Gemini
#    press may last only 1s. Device: AAHU_MIC_DEV env var -> /rw_data/aahu/mic-dev -> /tmp/aa-mic-best-dev
#    (found by the boot probe) -> plughw:1,0. Supports "48000:<dev>" 3:1 downsampling if ml26124 requires 48kHz.
# 3. --probe-boot (run-aahu.sh, in the background, once per boot, only when no device is set by hand) listens
#    to all 8 Genesis DH capture paths at 16kHz (and 48kHz fallback if no valid 16kHz mic is found).
#    Rejects bad-clock/full-scale digital noise (nbytes > 1.65x expected or rms > 6000, e.g. plughw:1,0,3
#    returning 31104B@16kHz with rms=20852). Logs hw-params & /dev/snd/pcm*c owners to mic-diag.log.
# 4. Filters LGE libasound pcm.c:24/pcm.c:67 debug spam from /tmp/aa-mic-err.log.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
MLOG=/rw_data/aahu/mic-diag.log

if [ "${1:-}" = "--probe-boot" ]; then
  [ -e /tmp/aa-mic-probed ] && exit 0
  mkdir /tmp/aa-mic-probe.lock 2>/dev/null || exit 0      # another probe is already running
  if [ -f "$MLOG" ] && [ "$(wc -c < "$MLOG" 2>/dev/null)" -gt 32768 ]; then
    tail -n 60 "$MLOG" > "$MLOG.tmp" 2>/dev/null && mv -f "$MLOG.tmp" "$MLOG" 2>/dev/null
  fi
  # exec: a SIGTERM must reach python itself, which then puts the mixer switch back
  exec python - "$MLOG" 2>/dev/null <<'PYEOF'
import math, os, re, select, signal, struct, subprocess, sys, time

MLOG = sys.argv[1]
LOCK = '/tmp/aa-mic-probe.lock'
PIDF = '/tmp/aa-mic-probe.pid'
BEST = '/tmp/aa-mic-best-dev'
PROBED = '/tmp/aa-mic-probed'
IEC_DEV = 'plughw:0,1'      # needs the IEC958 Capture Switch (numid=10) while it records
# Stock AppVR opens 'plug:vr_chan' (/dev/snd/pcmC1D0c); probe it FIRST before raw subdevices!
DEVS = ['plug:vr_chan', IEC_DEV] + ['plughw:1,0,%d' % i for i in range(6)] + ['plughw:0,0']
MIN_PEAK = 32               # less than this is silence: an input that is not routed, or converter noise
MAX_RMS = 6000              # rail-to-rail non-mic digital noise (e.g. plughw:1,0,3 rms=20852) is rejected
OPEN_S = 0.80               # limit for arecord to open the device and deliver its first bytes (car: 0.16-0.37s)
LISTEN_S = 0.35             # listening time from the first byte on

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
    try:
        f = open(path + '.tmp', 'w')
        try:
            f.write(text + '\n')
        finally:
            f.close()
        os.rename(path + '.tmp', path)
    except Exception:
        lg('cannot write %s: %s' % (path, sys.exc_info()[1]))

def start(argv, err_to_out=False):
    return subprocess.Popen(argv, stdin=devnull, stdout=subprocess.PIPE,
                            stderr=(subprocess.STDOUT if err_to_out else devnull), close_fds=True)

def wait_end(p, limit):
    # Exit code, or None if p is still running after limit seconds (a clock jump only ends the wait early)
    end = time.time() + limit
    while p.poll() is None and 0.0 <= end - time.time() <= limit:
        time.sleep(0.01)
    return p.poll()

def stop(p):
    # Never waits forever for a process that hangs in the sound driver
    if p.poll() is None:
        p.terminate()
        if wait_end(p, 0.10) is None:
            p.kill()
            wait_end(p, 0.50)
    p.stdout.close()

def iec958(new=None):
    # State of the IEC958 Capture Switch, after setting it to new if given ('' = unknown control or no answer)
    out = ''
    try:
        p = start(['amixer', '-c', '0'] + (['cset', 'numid=10', new] if new else ['cget', 'numid=10']))
        try:
            if wait_end(p, 1.0) is not None:
                out = p.stdout.read()
        finally:
            stop(p)
    except Exception:
        return ''
    if not isinstance(out, str):
        out = out.decode('ascii', 'ignore')
    m = re.search(r':\s*values=(on|off)', out)
    return m.group(1) if (m and 'IEC958 Capture Switch' in out) else ''

def dump_hw_diag():
    # Log hardware rate/format capabilities of ml26124 & Cirrus + any process holding capture PCM
    caps = []
    try:
        for pid in os.listdir('/proc'):
            if not pid.isdigit():
                continue
            fddir = '/proc/%s/fd' % pid
            try:
                fns = os.listdir(fddir)
            except Exception:
                continue
            for fn in fns:
                try:
                    tgt = os.readlink('%s/%s' % (fddir, fn))
                except Exception:
                    continue
                if tgt.startswith('/dev/snd/pcm') and tgt.endswith('c'):
                    try:
                        nm = open('/proc/%s/comm' % pid).read().strip()
                    except Exception:
                        nm = '?'
                    caps.append('%s(%s)->%s' % (nm, pid, tgt))
    except Exception:
        pass
    lg('cap_owners=%s' % (','.join(caps[:8]) if caps else 'none'))
    for hdev in ('plug:vr_chan', 'hw:1,0,0', 'hw:1,0,3', 'hw:0,0', 'hw:0,1'):
        out = ''
        try:
            p = start(['arecord', '--dump-hw-params', '-D', hdev, '-f', 'S16_LE', '-r', '48000', '-c', '1', '-d', '1', '/dev/null'], err_to_out=True)
            try:
                if wait_end(p, 0.30) is None:
                    p.terminate()
                    wait_end(p, 0.15)
                if p.poll() is not None:
                    out = p.stdout.read()
            finally:
                stop(p)
        except Exception:
            continue
        if not isinstance(out, str):
            out = out.decode('ascii', 'ignore')
        keep = []
        for ln in out.splitlines():
            s = ln.strip()
            if s.startswith('FORMAT:') or s.startswith('CHANNELS:') or s.startswith('RATE:'):
                keep.append(s)
        if keep:
            lg('hwparams %s: %s' % (hdev, ' | '.join(keep)))

def listen(dev, rate):
    # (result text, bytes, peak, rms)
    try:
        p = start(['arecord', '-q', '-D', dev, '-t', 'raw', '-f', 'S16_LE', '-r', str(rate), '-c', '1', '-'])
    except Exception:
        return 'arecord not started: %s' % sys.exc_info()[1], 0, 0, 0, 0, 0
    buf = b''
    rc = None
    try:
        fd = p.stdout.fileno()
        limit = OPEN_S
        end = time.time() + limit
        while True:
            left = end - time.time()
            if not (0.0 < left <= limit):
                break
            r, _, _ = select.select([fd], [], [], left)
            chunk = os.read(fd, 8192) if r else b''
            if not chunk:
                break               # time is up, or arecord gave up (device busy or missing)
            if not buf:
                limit = LISTEN_S
                end = time.time() + limit
            buf += chunk
        if not buf:
            rc = wait_end(p, 0.10)
    finally:
        stop(p)
    n = len(buf) // 2
    if not n:
        return ('no data' if rc is None else 'failed rc=%s' % rc), 0, 0, 0, 0, 0
    v = struct.unpack('<%dh' % n, buf[:n * 2])
    peak = max(max(v), -min(v))
    sq = 0.0
    for x in v:
        sq += x * x
    rms = int(math.sqrt(sq / float(n)))
    # Also test big-endian S16_BE hypothesis (ml7213i2s byte-swapped I2S turns quiet cabin floor into rms~20852!)
    be_peak = 0
    be_rms = 0
    if rms > MAX_RMS:
        vb = struct.unpack('>%dh' % n, buf[:n * 2])
        be_peak = max(max(vb), -min(vb))
        sqb = 0.0
        for x in vb:
            sqb += x * x
        be_rms = int(math.sqrt(sqb / float(n)))
    return 'ok', len(buf), peak, rms, be_peak, be_rms

def is_valid_mic(dev, rate, nbytes, peak, rms, be_peak, be_rms):
    exp = int(rate * 2 * LISTEN_S)
    min_b = max(640, int(exp * 0.25))
    max_b = int(exp * 1.65)
    # Known broken-clock TDM noise subdevice (plughw:1,0,3 returns LE peak=32767 rms~20k even under CPU load)
    if dev == 'plughw:1,0,3':
        return False, 'le', 'known_noise_subdev(peak=%d rms=%d be_rms=%d)' % (peak, rms, be_rms)
    if nbytes < min_b:
        return False, 'le', 'truncated(bytes=%d<%d)' % (nbytes, min_b)
    if peak < MIN_PEAK:
        return False, 'le', 'silent'
    if nbytes > max_b:
        extra = (' be_peak=%d be_rms=%d' % (be_peak, be_rms)) if be_peak else ''
        return False, 'le', 'bad_rate(bytes=%d>%d)%s' % (nbytes, max_b, extra)
    if peak >= 32000 and rms >= 10000:
        return False, 'le', 'rail_noise(peak=%d rms=%d be_peak=%d be_rms=%d)' % (peak, rms, be_peak, be_rms)
    if rms > MAX_RMS:
        if be_peak >= MIN_PEAK and be_rms <= MAX_RMS:
            return True, 'be', 'valid_S16_BE(be_peak=%d be_rms=%d)' % (be_peak, be_rms)
        return False, 'le', 'digital_noise(rms=%d>%d be_peak=%d be_rms=%d)' % (rms, MAX_RMS, be_peak, be_rms)
    return True, 'le', 'valid'

def on_signal(num, frame):
    # One is enough: the clean-up below must not be interrupted
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    signal.signal(signal.SIGINT, signal.SIG_IGN)
    raise SystemExit(0)

best = ''
toggled = False             # True while the IEC958 switch is on only because of us
completed = False
signal.signal(signal.SIGTERM, on_signal)
signal.signal(signal.SIGINT, on_signal)
put(PIDF, str(os.getpid()))
try:
    iec = iec958()
    lg('start v7.10b (plug:vr_chan first), IEC958 Capture Switch=%s' % (iec or 'unknown (left alone)'))
    dump_hw_diag()
    for rate in (16000, 48000):
        if best:
            break
        for dev in DEVS:
            if dev == IEC_DEV and iec == 'off':
                toggled = True
                lg('IEC958 Capture Switch set: %s' % (iec958('on') or 'no answer'))
            res, nbytes, peak, rms, be_peak, be_rms = listen(dev, rate)
            ok, endi, why = is_valid_mic(dev, rate, nbytes, peak, rms, be_peak, be_rms) if res == 'ok' else (False, 'le', res)
            lg('%-12s r=%-5d bytes=%-5d peak=%-5d rms=%-5d %s' % (dev, rate, nbytes, peak, rms, why))
            if ok and not best:
                if endi == 'be':
                    best = 'S16_BE:%d:%s' % (rate, dev)
                else:
                    best = dev if rate == 16000 else ('%d:%s' % (rate, dev))
            if toggled:
                # Always restore IEC958 immediately after probing plughw:0,1 (runtime recording owns it per-session!)
                lg('IEC958 Capture Switch put back: %s' % (iec958('off') or 'no answer'))
                toggled = False
    completed = True
except Exception:
    lg('probe error: %s' % sys.exc_info()[1])
finally:
    if toggled:
        lg('IEC958 Capture Switch put back: %s' % (iec958('off') or 'no answer'))
    if best:
        put(BEST, best)
    elif os.path.exists(BEST):
        try: os.unlink(BEST)
        except Exception: pass
    if completed:
        lg('chosen=%s' % (best or 'none (no valid mic), AA will use plughw:1,0'))
        put(PROBED, best or 'none')
    else:
        lg('probe cancelled before completion (not cached)')
    for pf in (PIDF,):
        try: os.unlink(pf)
        except Exception: pass
    try:
        os.rmdir(LOCK)
    except Exception:
        pass
PYEOF
fi

# Give runtime recording strict priority over any in-flight boot probe (validate cmdline before SIGTERM!)
if [ -r /tmp/aa-mic-probe.pid ]; then
  PPID_PR=$(head -n 1 /tmp/aa-mic-probe.pid 2>/dev/null | tr -d ' \t\r\n')
  case "$PPID_PR" in
    ''|*[!0-9]*) ;;
    *)
      if [ -r "/proc/$PPID_PR/cmdline" ] && tr '\0' ' ' < "/proc/$PPID_PR/cmdline" 2>/dev/null | grep -qE 'python|aa-mic'; then
        kill -TERM "$PPID_PR" 2>/dev/null || true
        i=0
        while [ "$i" -lt 10 ] && kill -0 "$PPID_PR" 2>/dev/null; do
          sleep 0.05 2>/dev/null || usleep 50000 2>/dev/null || sleep 1
          i=$((i + 1))
        done
      fi
      ;;
  esac
fi

RCF="/tmp/aa-mic-rc.$$"
IEC_RESTORE=0
cleanup_mic() {
  # Ignore INT/TERM while restoring IEC958 so a process-group SIGTERM cannot kill amixer mid-cset!
  trap '' INT TERM
  rm -f "$RCF" "${RCF}.ar"
  if [ "$IEC_RESTORE" -eq 1 ]; then
    amixer -c 0 -q cset numid=10 off >/dev/null 2>&1 || true
    IEC_RESTORE=0
  fi
}
trap 'cleanup_mic' EXIT
trap 'cleanup_mic; exit 0' INT TERM

DEV="${AAHU_MIC_DEV:-}"
if [ -z "$DEV" ] && [ -r /rw_data/aahu/mic-dev ]; then
  DEV=$(head -n 1 /rw_data/aahu/mic-dev 2>/dev/null | tr -d ' \t\r\n')
fi
if [ -z "$DEV" ] && [ -r /tmp/aa-mic-best-dev ]; then
  read -r DEV < /tmp/aa-mic-best-dev || true
fi
[ -n "$DEV" ] || DEV="plughw:1,0"

REC_RATE=16000
REC_FMT=S16_LE
case "$DEV" in
  S16_BE:48000:*)
    REC_FMT=S16_BE; REC_RATE=48000; DEV="${DEV#S16_BE:48000:}"
    ;;
  S16_BE:16000:*)
    REC_FMT=S16_BE; REC_RATE=16000; DEV="${DEV#S16_BE:16000:}"
    ;;
  48000:*)
    REC_RATE=48000; DEV="${DEV#48000:}"
    ;;
esac
# Never auto-use known bad-clock digital-noise subdevice plughw:1,0,3 (LE or BE false-positive)
if [ "$DEV" = "plughw:1,0,3" ] && [ -z "${AAHU_MIC_DEV:-}" ] && [ ! -r /rw_data/aahu/mic-dev ]; then
  DEV="plug:vr_chan"; REC_RATE=16000; REC_FMT=S16_LE
fi

if [ "$DEV" = "plughw:0,1" ] && command -v amixer >/dev/null 2>&1; then
  CGET=$(amixer -c 0 cget numid=10 2>/dev/null || true)
  if printf '%s\n' "$CGET" | grep -q 'IEC958' && printf '%s\n' "$CGET" | grep -q 'values=off'; then
    IEC_RESTORE=1
    amixer -c 0 -q cset numid=10 on >/dev/null 2>&1 || IEC_RESTORE=0
  fi
fi

run_rec() {
  RDEV="$1"
  RRATE="${2:-16000}"
  RFMT="${3:-S16_LE}"
  rm -f "$RCF" "${RCF}.ar"
  echo "$(date 2>/dev/null) [aa-mic] opening $RDEV rate=$RRATE fmt=$RFMT" >> "$MLOG" 2>/dev/null
  if [ "$RRATE" = "48000" ] || [ "$RFMT" = "S16_BE" ]; then
    DECIM=1
    [ "$RRATE" = "48000" ] && DECIM=3
    IN_END="<"
    [ "$RFMT" = "S16_BE" ] && IN_END=">"
    { ( ( arecord -q -D "$RDEV" -t raw -f S16_LE -r "$RRATE" -c 1 - 2>&4 3>&- 4>&-; echo $? > "${RCF}.ar" ) \
        | python -c 'import os,signal,struct,sys; signal.signal(signal.SIGPIPE,signal.SIG_DFL); dec=int(sys.argv[1]); endi=sys.argv[2]; b=""; rf=sys.stdin.fileno(); wf=sys.stdout.fileno(); step=2*dec
while True:
 c=os.read(rf,3072)
 if not c: break
 b+=c; n=(len(b)//step)*step
 if n:
  v=struct.unpack("%s%dh"%(endi,n//2),b[:n]); b=b[n:]
  out=v if dec==1 else [(v[i]+v[i+1]+v[i+2])//3 for i in range(0,len(v),3)]
  os.write(wf,struct.pack("<%dh"%len(out),*out))' "$DECIM" "$IN_END" 1>&3 2>/dev/null 3>&- 4>&-; echo $? > "$RCF" ) 4>&1 \
      | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-mic-err.log"; close("/tmp/aa-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
    ARVAL=$(cat "${RCF}.ar" 2>/dev/null || echo 1)
    PYVAL=$(cat "$RCF" 2>/dev/null || echo 1)
    rm -f "$RCF" "${RCF}.ar"
    [ "$ARVAL" = "0" ] && return "$PYVAL"
    return "$ARVAL"
  else
    { ( arecord -q -D "$RDEV" -t raw -f S16_LE -r 16000 -c 1 - 1>&3 3>&-; echo $? > "$RCF" ) 2>&1 \
      | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-mic-err.log"; close("/tmp/aa-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
    RVAL=$(cat "$RCF" 2>/dev/null || echo 1)
    rm -f "$RCF"
    return "$RVAL"
  fi
}

rm -f /tmp/aa-mic-err.log
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
run_rec "$DEV" "$REC_RATE" "$REC_FMT"
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))

if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && { [ "$DEV" != "plughw:1,0" ] || [ "$REC_RATE" != "16000" ] || [ "$REC_FMT" != "S16_LE" ]; }; then
  echo "[aa-mic] $DEV (r=$REC_RATE f=$REC_FMT) failed (rc=$RC dt=${DT}s), trying fallback plughw:1,0" >> /tmp/aa-mic-err.log 2>/dev/null
  echo "$(date 2>/dev/null) [aa-mic] $DEV r=$REC_RATE f=$REC_FMT failed rc=$RC dt=${DT}s -> fallback plughw:1,0" >> "$MLOG" 2>/dev/null
  cleanup_mic
  trap 'cleanup_mic; exit 0' INT TERM
  run_rec "plughw:1,0" 16000 S16_LE
  RC=$?
fi
exit "$RC"
