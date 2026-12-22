#!/usr/bin/env python3
"""Fake phone for testing aahu: TCP server that plays the phone side of Android Auto.

Runs version exchange, TLS (phone = TLS server), service discovery, opens the
sensor/video/media channels, streams an H.264 file on the video channel and checks
every frame is acked, then ping, audio focus and shutdown.

usage: fakephone.py PORT|unix:PATH CERT.pem KEY.pem VIDEO.h264 [LIVE_SECONDS]
  PORT       listen on 127.0.0.1:PORT (aahu -t connects)
  unix:PATH  connect to a unix socket, e.g. a QEMU serial port (aahu -s /dev/ttyS0 in the VM)
  LIVE_SECONDS  after the checks, keep streaming VIDEO in a loop at 30 fps and log touch events
exit 0 = every step passed.
"""
import socket, ssl, struct, sys, time

DEST, CERT, KEY, VIDEO = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
LIVE = float(sys.argv[5]) if len(sys.argv) > 5 else 0
F_FIRST, F_LAST, F_CTL, F_ENC = 1, 2, 4, 8
touches = []


def varint(v):
    out = b''
    while v >= 0x80:
        out += bytes([(v & 0x7f) | 0x80]); v >>= 7
    return out + bytes([v])


def pb_int(f, v): return varint(f << 3) + varint(v)
def pb_bytes(f, b): return varint(f << 3 | 2) + varint(len(b)) + b


def pb_parse(b):
    """-> list of (field, value) ; value int or bytes"""
    out, i = [], 0
    def rv():
        nonlocal i
        v = s = 0
        while True:
            c = b[i]; i += 1; v |= (c & 0x7f) << s; s += 7
            if not c & 0x80: return v
    while i < len(b):
        k = rv(); f, wt = k >> 3, k & 7
        if wt == 0: out.append((f, rv()))
        elif wt == 2:
            n = rv(); out.append((f, b[i:i + n])); i += n
        elif wt == 1: i += 8
        elif wt == 5: i += 4
        else: raise ValueError('wire type %d' % wt)
    return out


if DEST.startswith('unix:'):
    conn = socket.socket(socket.AF_UNIX)
    conn.connect(DEST[5:])
    conn.settimeout(600)      # the VM may take minutes before aahu starts
else:
    srv = socket.socket(); srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(('127.0.0.1', int(DEST))); srv.listen(1); srv.settimeout(20)
    conn, _ = srv.accept(); conn.settimeout(10)
print('connected', DEST, flush=True)

ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
ctx.minimum_version = ctx.maximum_version = ssl.TLSVersion.TLSv1_2
ctx.load_cert_chain(CERT, KEY)
inc, outg = ssl.MemoryBIO(), ssl.MemoryBIO()
tls = ctx.wrap_bio(inc, outg, server_side=True)

rx = b''
def read_exact(n):
    global rx
    while len(rx) < n:
        d = conn.recv(65536)
        if not d: raise SystemExit('FAIL: head unit closed connection')
        rx += d
    out, rx = rx[:n], rx[n:]
    return out

partial = {}
def recv_msg():
    """-> (ch, flags, msg_id, body) of the next complete message"""
    while True:
        ch, fl, ln = struct.unpack('>BBH', read_exact(4))
        if fl & 3 == F_FIRST: read_exact(4)
        data = read_exact(ln)
        if fl & F_ENC:
            inc.write(data); data = b''
            while True:
                try: data += tls.read(65536)
                except ssl.SSLWantReadError: break
        if fl & 3 == F_FIRST | F_LAST: msg = data
        else:
            partial[ch] = (partial.get(ch, b'') if not fl & F_FIRST else b'') + data
            if not fl & F_LAST: continue
            msg = partial.pop(ch)
        return ch, fl, struct.unpack('>H', msg[:2])[0], msg[2:]

def send_msg(ch, mid, body=b'', enc=True, ctl=False):
    m = struct.pack('>H', mid) + body
    chunks = [m[i:i + 0x4000] for i in range(0, len(m), 0x4000)] or [b'']
    for i, c in enumerate(chunks):
        fl = (F_FIRST if i == 0 else 0) | (F_LAST if i == len(chunks) - 1 else 0) | (F_CTL if ctl else 0)
        if enc:
            fl |= F_ENC; tls.write(c); c = outg.read()
        hdr = struct.pack('>BBH', ch, fl, len(c))
        if fl & 3 == F_FIRST: hdr += struct.pack('>I', len(m))
        conn.sendall(hdr + c)

EXIT_BOX = 100      # a tap released in the top-left 100x100 acts like AA's "exit" (return to car screen)
focused = True     # last video focus indication from the head unit
focus_log = []

def note_touch(body):
    ev = dict(pb_parse(body)); te = pb_parse(ev[3])
    loc = dict(pb_parse([v for f, v in te if f == 1][0])); act = dict(te).get(3, 0)
    x, y = loc.get(1, 0), loc.get(2, 0)
    touches.append((act, x, y))
    print('     touch %s %d,%d' % (('press', 'release', 'drag')[act], x, y), flush=True)
    if act == 1 and x < EXIT_BOX and y < EXIT_BOX:
        print('     exit button: asking for the native screen (video focus request UNFOCUSED)', flush=True)
        send_msg(3, 0x8007, pb_int(1, 0) + pb_int(2, 2) + pb_int(3, 1))

def note_focus(body):
    global focused
    d = dict(pb_parse(body)); focused = d.get(1) == 1
    focus_log.append((d.get(1), d.get(2, 0)))
    print('     video focus %s%s' % ('FOCUSED' if focused else 'UNFOCUSED', ' (unrequested)' if d.get(2) else ''), flush=True)

def dispatch(c, i, body):
    """handle head unit messages that can arrive at any time; False if not one of them"""
    if (c, i) == (1, 0x8001): note_touch(body); return True
    if (c, i) == (0, 0x0b):          # head unit keep-alive ping
        send_msg(0, 0x0c, body, enc=False); return True
    if (c, i) == (3, 0x8008): note_focus(body); return True
    return False

def expect(ch, mid, what):
    while True:
        c, fl, i, body = recv_msg()
        if (c, i) == (ch, mid):
            if what: print('ok  ', what, flush=True)
            if (c, i) == (3, 0x8008): note_focus(body)
            return body
        if dispatch(c, i, body): continue
        print('    (skip ch%d id %04x)' % (c, i))

# 1. version
c, fl, i, body = recv_msg()
assert (c, i, body) == (0, 1, b'\0\1\0\1'), (c, i, body)
print('ok   version request 1.1')
send_msg(0, 2, struct.pack('>HHH', 1, 1, 0), enc=False)
# 2. TLS
while True:
    c, fl, i, body = recv_msg()
    if i == 4: break
    assert i == 3, i
    inc.write(body)
    try: tls.do_handshake()
    except ssl.SSLWantReadError: pass
    out = outg.read()
    if out: send_msg(0, 3, out, enc=False)
assert pb_parse(body) == [(1, 0)], body
print('ok   TLS', tls.version(), tls.cipher()[0], '+ auth complete')
# 3. service discovery
send_msg(0, 5, pb_bytes(4, b'Pixel test') + pb_bytes(5, b'Google'))
body = expect(0, 6, 'service discovery response')
fields = pb_parse(body)
chans = {}
for f, v in fields:
    if f == 1:
        d = dict((k, w) for k, w in pb_parse(v))
        chans[d[1]] = [k for k in d if k != 1][0]
print('     channels', chans, 'name', dict(fields).get(2))
AA_AUDIO = 4 in chans
# default: speech + system + mic over AA, media left to Bluetooth (real phones need speech/system/mic)
assert chans == ({1: 4, 2: 2, 3: 3, 4: 3, 5: 3, 6: 3, 7: 5} if AA_AUDIO else {1: 4, 2: 2, 3: 3, 5: 3, 6: 3, 7: 5}), chans
print('     audio', 'media over AA' if AA_AUDIO else 'media over Bluetooth (no AA media channel)')
vcfg = pb_parse(dict(pb_parse(dict((k, w) for k, w in pb_parse([v for f, v in fields if f == 1][2])).get(3))).get(4))
print('     video config', vcfg)
# 4. channel opens
for ch in ((1, 2, 3, 4, 5, 6) if AA_AUDIO else (1, 2, 3, 5, 6)):
    send_msg(ch, 7, pb_int(1, 0) + pb_int(2, ch), ctl=True)
    assert pb_parse(expect(ch, 8, 'channel %d open' % ch)) == [(1, 0)]
send_msg(2, 0x8001, pb_int(1, 13) + pb_int(2, 0))
expect(2, 0x8002, 'sensor start driving status')
expect(2, 0x8003, 'sensor event driving status')
# 5. video
send_msg(3, 0x8000, pb_int(1, 0))
r = pb_parse(expect(3, 0x8003, 'video setup response'))
assert r[:2] == [(1, 2), (2, 1)], r
expect(3, 0x8008, 'video focus indication')
send_msg(3, 0x8001, pb_int(1, 7) + pb_int(2, 0))
data = open(VIDEO, 'rb').read()
# split on Annex B start codes, send one access unit-ish chunk per message, first with timestamp
nals = [p for p in data.split(b'\0\0\0\1') if p]
sent = 0
t0 = time.time()
for n, nal in enumerate(nals):
    pay = b'\0\0\0\1' + nal
    if n == 0: send_msg(3, 0x0000, struct.pack('>Q', 0) + pay)
    else: send_msg(3, 0x0001, pay)
    a = pb_parse(expect(3, 0x8004, None))
    assert a == [(1, 7), (2, 1)], a
    sent += len(pay)
print('ok   video: %d NAL units, %d bytes, all acked (%.2fs)' % (len(nals), sent, time.time() - t0), flush=True)
# the phone asks for projection; without -D the head unit always answers FOCUSED
send_msg(3, 0x8007, pb_int(1, 0) + pb_int(2, 1) + pb_int(3, 1))
if LIVE:
    expect(3, 0x8008, 'video focus answer')
else:
    assert dict(pb_parse(expect(3, 0x8008, 'video focus answer'))).get(1) == 1
if LIVE:
    # keep the picture moving: resend the clip at ~30 NAL/s (parameter sets + IDR come first in each pass).
    # Like a real phone, stop streaming while the head unit has the AA screen hidden (UNFOCUSED).
    end, n, paused = time.time() + LIVE, 0, 0
    while time.time() < end:
        for nal in nals:
            while not focused and time.time() < end:      # wait for FOCUSED (pings arrive every 5 s)
                c, fl, i, body = recv_msg()
                if not dispatch(c, i, body): print('    (skip ch%d id %04x)' % (c, i))
                paused += 1
            send_msg(3, 0x0001, b'\0\0\0\1' + nal)
            expect(3, 0x8004, None)
            n += 1
            time.sleep(1 / 30)
            if time.time() >= end: break
    print('ok   live: %d more NAL units, %d touch events, focus changes %s' % (n, len(touches), focus_log), flush=True)
# 6. media audio
if AA_AUDIO:
    send_msg(4, 0x8000, pb_int(1, 0)); expect(4, 0x8003, 'media audio setup')
    send_msg(4, 0x8001, pb_int(1, 3) + pb_int(2, 0))
    send_msg(4, 0x0000, struct.pack('>Q', 0) + b'\0' * 4096)
    assert pb_parse(expect(4, 0x8004, 'audio pcm acked')) == [(1, 3), (2, 1)]
# 6b. guidance voice (speech channel 5): two prompts, each start -> PCM -> stop, like a real phone
send_msg(5, 0x8000, pb_int(1, 0)); expect(5, 0x8003, 'speech audio setup')
for prompt in range(2):
    send_msg(5, 0x8001, pb_int(1, 10 + prompt) + pb_int(2, 0))
    for k in range(3):
        send_msg(5, 0x0000 if k == 0 else 0x0001, (struct.pack('>Q', 0) if k == 0 else b'') + bytes([prompt + 1]) * 3200)
        assert pb_parse(expect(5, 0x8004, 'speech pcm acked')) == [(1, 10 + prompt), (2, 1)]
    send_msg(5, 0x8002, b'')
print('ok   guidance voice: 2 prompts x 9600 bytes')
# 7. control odds and ends
send_msg(0, 0x12, pb_int(1, 1)); assert pb_parse(expect(0, 0x13, 'audio focus')) == [(1, 1)]
send_msg(0, 0x0d, pb_int(1, 1)); expect(0, 0x0e, 'navigation focus')
send_msg(0, 0x0b, pb_int(1, 123456789), enc=False)
assert pb_parse(expect(0, 0x0c, 'ping'))[0] == (1, 123456789)
# a message bigger than one frame (multi-frame path)
send_msg(3, 0x0001, b'\0\0\0\1' + b'\x65' + b'\x88' * 40000)
assert pb_parse(expect(3, 0x8004, None)) == [(1, 7), (2, 1)]
print('ok   40 KB multi-frame message acked')
send_msg(0, 0x0f, pb_int(1, 1)); expect(0, 0x10, 'shutdown')
print('PASS')
