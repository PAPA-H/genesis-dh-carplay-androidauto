#!/bin/sh
# Android Auto vehicle microphone capture wrapper (v7.5-beta):
# 1. aahu.c closes inherited FDs 3..63 before execl; never close shell-owned FDs >= 10!
# 2. Supports explicit override via AAHU_MIC_DEV env var or /rw_data/aahu/mic-dev.
# 3. Once per boot, runs a fast bounded read-only ALSA capture probe across Genesis DH
#    capture paths (Cirrus Digital plughw:0,1 + IEC958 Capture Switch, ml7213i2s subdevices
#    plughw:1,0,0..5, and Cirrus Analog plughw:0,0), caches the first live (peak > 0) device
#    in /tmp/aa-mic-best-dev, and logs full probe table to /rw_data/aahu/mic-diag.log!
# 4. Filters LGE libasound pcm.c:24/pcm.c:67 debug spam from /tmp/aa-mic-err.log.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:$PATH
RCF="/tmp/aa-mic-rc.$$"
trap 'rm -f "$RCF"' EXIT
trap 'rm -f "$RCF"; exit 0' INT TERM

MLOG=/rw_data/aahu/mic-diag.log
if [ -f "$MLOG" ] && [ "$(wc -c < "$MLOG" 2>/dev/null)" -gt 32768 ]; then
  tail -n 60 "$MLOG" > "$MLOG.tmp" 2>/dev/null && mv -f "$MLOG.tmp" "$MLOG" 2>/dev/null
fi

DEV="${AAHU_MIC_DEV:-}"
if [ -z "$DEV" ] && [ -r /rw_data/aahu/mic-dev ]; then
  DEV=$(head -n 1 /rw_data/aahu/mic-dev 2>/dev/null | tr -d ' \t\r\n')
fi

# One-time per-boot ALSA capture probe across real DH devices (Cirrus Digital 0,1 + ml7213i2s 1,0,0..5 + 0,0)
if [ -z "$DEV" ]; then
  if [ -r /tmp/aa-mic-best-dev ]; then
    DEV=$(head -n 1 /tmp/aa-mic-best-dev 2>/dev/null | tr -d ' \t\r\n')
  else
    BEST=$(python - "$MLOG" 2>/dev/null <<'PYEOF'
import os, sys, time, select, struct, subprocess

mlog = sys.argv[1]
def lg(msg):
    try:
        f = open(mlog, 'a')
        f.write('%s [aa-mic-probe] %s\n' % (time.strftime('%Y-%m-%d %H:%M:%S'), msg))
        f.close()
    except Exception:
        pass

def set_iec958_cap(on):
    try:
        subprocess.call(['amixer', '-c', '0', '-q', 'cset', 'numid=10', 'on' if on else 'off'],
                        stdout=open('/dev/null', 'w'), stderr=open('/dev/null', 'w'))
    except Exception:
        pass

def probe_one(dev, rate, ch):
    cmd = ['arecord', '-q', '-D', dev, '-t', 'raw', '-f', 'S16_LE', '-r', str(rate), '-c', str(ch), '-']
    try:
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
    except Exception:
        return -1, 0, 0
    fd = p.stdout.fileno()
    buf = []
    tot = 0
    want = int(rate * ch * 2 * 0.25)
    deadline = time.time() + 0.65
    try:
        while tot < want and time.time() < deadline:
            rem = max(0.02, deadline - time.time())
            r, _, _ = select.select([fd], [], [], rem)
            if not r:
                if p.poll() is not None:
                    break
                continue
            chunk = os.read(fd, 4096)
            if not chunk:
                break
            buf.append(chunk)
            tot += len(chunk)
    finally:
        if p.poll() is None:
            try: p.terminate()
            except Exception: pass
            t_k = time.time() + 0.2
            while p.poll() is None and time.time() < t_k:
                time.sleep(0.02)
            if p.poll() is None:
                try: p.kill()
                except Exception: pass
        rc = p.wait()
        try: p.stdout.close()
        except Exception: pass
        try: p.stderr.close()
        except Exception: pass
    raw = b''.join(buf)
    nsamp = len(raw) // 2
    peak = 0
    if nsamp > 0:
        for s in struct.unpack('<%dh' % nsamp, raw[:nsamp * 2]):
            a = -s if s < 0 else s
            if a > peak:
                peak = a
    return rc, tot, peak

cands = [
    ('plughw:0,1', 16000, 1, True),
    ('plughw:1,0,0', 16000, 1, False),
    ('plughw:1,0,1', 16000, 1, False),
    ('plughw:1,0,2', 16000, 1, False),
    ('plughw:1,0,3', 16000, 1, False),
    ('plughw:1,0,4', 16000, 1, False),
    ('plughw:1,0,5', 16000, 1, False),
    ('plughw:0,0', 16000, 1, False),
]
best_dev = ''
first_ok = ''
summary = []
for dev, rate, ch, toggle_iec in cands:
    if toggle_iec:
        set_iec958_cap(True)
    rc, nbytes, peak = probe_one(dev, rate, ch)
    summary.append('%s(rc=%d,b=%d,pk=%d)' % (dev, rc, nbytes, peak))
    if nbytes > 0 and not first_ok:
        first_ok = dev
    if peak > 0:
        best_dev = dev
        break
    if toggle_iec:
        set_iec958_cap(False)

chosen = best_dev or first_ok or 'plughw:1,0'
lg('chosen=%s results=%s' % (chosen, ' '.join(summary)))
sys.stdout.write(chosen)
PYEOF
    )
    DEV="${BEST:-plughw:1,0}"
    printf '%s\n' "$DEV" > /tmp/aa-mic-best-dev.tmp 2>/dev/null && mv -f /tmp/aa-mic-best-dev.tmp /tmp/aa-mic-best-dev 2>/dev/null || true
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
