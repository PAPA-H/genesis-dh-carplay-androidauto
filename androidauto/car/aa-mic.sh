#!/bin/sh
# Android Auto vehicle microphone capture wrapper (v7.5-beta3):
# 1. aahu.c closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Without arguments (aahu, when the phone opens the mic) it records at once and NEVER probes: a Gemini
#    press may last only 1s. Device: AAHU_MIC_DEV env var -> /rw_data/aahu/mic-dev -> /tmp/aa-mic-best-dev
#    (found by the boot probe) -> plughw:1,0.
# 3. --probe-boot (run-aahu.sh, in the background, once per boot, only when no device is set by hand) listens
#    to all 8 Genesis DH capture paths: Cirrus Digital plughw:0,1 + IEC958 Capture Switch, ml7213i2s
#    plughw:1,0,0..5 and Cirrus Analog plughw:0,0. The first one with a real signal (peak >= 32) goes to
#    /tmp/aa-mic-best-dev, the full table to /rw_data/aahu/mic-diag.log.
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
import os, re, select, signal, struct, subprocess, sys, time

MLOG = sys.argv[1]
LOCK = '/tmp/aa-mic-probe.lock'
PIDF = '/tmp/aa-mic-probe.pid'
BEST = '/tmp/aa-mic-best-dev'
PROBED = '/tmp/aa-mic-probed'
IEC_DEV = 'plughw:0,1'      # needs the IEC958 Capture Switch (numid=10) while it records
DEVS = [IEC_DEV] + ['plughw:1,0,%d' % i for i in range(6)] + ['plughw:0,0']
RATE = 16000
MIN_PEAK = 32               # less than this is silence: an input that is not routed, or converter noise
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

def start(argv):
    return subprocess.Popen(argv, stdin=devnull, stdout=subprocess.PIPE, stderr=devnull, close_fds=True)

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

def listen(dev):
    # (result text, bytes, peak)
    try:
        p = start(['arecord', '-q', '-D', dev, '-t', 'raw', '-f', 'S16_LE', '-r', str(RATE), '-c', '1', '-'])
    except Exception:
        return 'arecord not started: %s' % sys.exc_info()[1], 0, 0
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
        return ('no data' if rc is None else 'failed rc=%s' % rc), 0, 0
    v = struct.unpack('<%dh' % n, buf[:n * 2])
    return 'ok', len(buf), max(max(v), -min(v))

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
    lg('start, IEC958 Capture Switch=%s' % (iec or 'unknown (left alone)'))
    for dev in DEVS:
        if dev == IEC_DEV and iec == 'off':
            toggled = True
            lg('IEC958 Capture Switch set: %s' % (iec958('on') or 'no answer'))
        res, nbytes, peak = listen(dev)
        lg('%-12s bytes=%-5d peak=%-5d %s' % (dev, nbytes, peak, res))
        if peak >= MIN_PEAK and not best:
            best = dev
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
    if completed:
        lg('chosen=%s' % (best or 'none (no peak >= %d), AA will use plughw:1,0' % MIN_PEAK))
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
  rm -f "$RCF"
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

if [ "$DEV" = "plughw:0,1" ] && command -v amixer >/dev/null 2>&1; then
  CGET=$(amixer -c 0 cget numid=10 2>/dev/null || true)
  if printf '%s\n' "$CGET" | grep -q 'IEC958' && printf '%s\n' "$CGET" | grep -q 'values=off'; then
    IEC_RESTORE=1
    amixer -c 0 -q cset numid=10 on >/dev/null 2>&1 || IEC_RESTORE=0
  fi
fi

run_rec() {
  RDEV="$1"
  rm -f "$RCF"
  echo "$(date 2>/dev/null) [aa-mic] opening $RDEV" >> "$MLOG" 2>/dev/null
  { ( arecord -q -D "$RDEV" -t raw -f S16_LE -r 16000 -c 1 - 1>&3 3>&-; echo $? > "$RCF" ) 2>&1 \
    | awk '!/pcm\.c:24/ && !/pcm\.c:67/ && ++n <= 80 { print substr($0, 1, 200) >> "/tmp/aa-mic-err.log"; close("/tmp/aa-mic-err.log") }' 3>&- >/dev/null 2>&1; } 3>&1
  RVAL=$(cat "$RCF" 2>/dev/null || echo 1)
  rm -f "$RCF"
  return "$RVAL"
}

rm -f /tmp/aa-mic-err.log
T0=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
run_rec "$DEV"
RC=$?
T1=$(cut -d. -f1 /proc/uptime 2>/dev/null || echo 0)
DT=$((T1 - T0))

if [ "$RC" -ne 0 ] && [ "$DT" -le 2 ] && [ "$DEV" != "plughw:1,0" ]; then
  echo "[aa-mic] $DEV failed (rc=$RC dt=${DT}s), trying fallback plughw:1,0" >> /tmp/aa-mic-err.log 2>/dev/null
  echo "$(date 2>/dev/null) [aa-mic] $DEV failed rc=$RC dt=${DT}s -> fallback plughw:1,0" >> "$MLOG" 2>/dev/null
  run_rec "plughw:1,0"
  RC=$?
fi
exit "$RC"
