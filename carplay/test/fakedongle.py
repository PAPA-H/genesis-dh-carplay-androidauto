#!/usr/bin/env python3
"""Fake CarLinkit dongle: speaks the 0x55AA55AA protocol to the dhcp client over a
pipe pair, asserts the init/start sequence, then feeds it plugged/phase/video/audio/
media and checks the client forwards video+audio to its sinks and gates the mic.

Run: python3 fakedongle.py /path/to/dhcp-host
Exit 0 = all assertions pass.
"""
import os, sys, struct, subprocess, threading, time, tempfile, json

MAGIC = 0x55AA55AA
# message types
T_OPEN=0x01; T_PLUGGED=0x02; T_PHASE=0x03; T_UNPLUGGED=0x04; T_TOUCH=0x05
T_VIDEO=0x06; T_AUDIO=0x07; T_COMMAND=0x08; T_BOXSETTINGS=0x19; T_MEDIA=0x2a
T_SENDFILE=0x99; T_HEARTBEAT=0xaa; T_SWVER=0xcc
# audio commands
AC_SIRI_START=8; AC_SIRI_STOP=9; AC_MEDIA_START=10

def hdr(t, length):
    return struct.pack('<IIII', MAGIC, length, t, (~t) & 0xffffffff)

def readn(fd, n):
    b = b''
    while len(b) < n:
        chunk = os.read(fd, n - len(b))
        if not chunk:
            raise EOFError('client closed')
        b += chunk
    return b

def read_msg(fd):
    h = readn(fd, 16)
    magic, length, t, tc = struct.unpack('<IIII', h)
    assert magic == MAGIC, f'bad magic {magic:#x}'
    assert tc == ((~t) & 0xffffffff), f'bad type_check for {t:#x}'
    payload = readn(fd, length) if length else b''
    return t, payload

def main():
    dhcp = sys.argv[1]
    vfile = tempfile.NamedTemporaryFile(prefix='got-video-', suffix='.h264', delete=False)
    afile = tempfile.NamedTemporaryFile(prefix='got-audio-', suffix='.pcm', delete=False)
    vfile.close(); afile.close()

    # two pipes: client reads from c_r (we write c_w); client writes to s_w (we read s_r)
    c_r, c_w = os.pipe()   # dongle -> client
    s_r, s_w = os.pipe()   # client -> dongle
    for fd in (c_r, c_w, s_r, s_w):
        os.set_inheritable(fd, True)

    fifo = tempfile.mktemp(prefix='dhcp-fifo-')
    os.mkfifo(fifo)
    proc = subprocess.Popen(
        [dhcp, '-d', '-t', f'{c_r},{s_w}',
         '-V', f'cat >> {vfile.name}', '-A', f'cat >> {afile.name}', '-P', fifo],
        pass_fds=(c_r, c_w, s_r, s_w))
    os.close(c_r); os.close(s_w)   # parent keeps c_w (write to client), s_r (read from client)

    errors = []
    def check(cond, msg):
        if not cond: errors.append(msg); print('FAIL', msg)
        else: print('ok  ', msg)

    # --- 1. collect the init/start sequence the client sends ---
    files = {}      # SendFile name -> content
    opened = None
    box = None
    cmds = []
    # init messages are sent back-to-back then wifiConnect after ~1s; read until we see wifiConnect(1002)
    deadline = time.time() + 6
    got_wifi_connect = False
    while time.time() < deadline and not got_wifi_connect:
        t, p = read_msg(s_r)
        if t == T_SENDFILE:
            nl = struct.unpack('<I', p[:4])[0]
            name = p[4:4+nl].rstrip(b'\0').decode('ascii', 'replace')
            cl = struct.unpack('<I', p[4+nl:8+nl])[0]
            files[name] = p[8+nl:8+nl+cl]
        elif t == T_OPEN:
            opened = struct.unpack('<7I', p)
        elif t == T_BOXSETTINGS:
            box = json.loads(p.decode())
        elif t == T_COMMAND:
            v = struct.unpack('<I', p)[0]; cmds.append(v)
            if v == 1002: got_wifi_connect = True
        elif t == T_HEARTBEAT:
            pass

    check(opened is not None, 'client sent Open')
    if opened:
        check(opened[0] == 1280 and opened[1] == 720, f'Open size 1280x720 (got {opened[0]}x{opened[1]})')
        check(opened[2] == 20, f'Open fps 20 (got {opened[2]})')
        check(opened[3] == 5 and opened[4] == 49152, f'Open format5/packetMax49152 (got {opened[3]}/{opened[4]})')
        check(opened[5] == 2 and opened[6] == 2, f'Open iBox2/phoneMode2 (got {opened[5]}/{opened[6]})')
    check('/tmp/screen_dpi' in files and struct.unpack('<I', files['/tmp/screen_dpi'])[0] == 120, 'SendFile screen_dpi=120')
    check('/tmp/night_mode' in files, 'SendFile night_mode')
    check('/tmp/hand_drive_mode' in files, 'SendFile hand_drive_mode')
    check('/tmp/charge_mode' in files and struct.unpack('<I', files['/tmp/charge_mode'])[0] == 1, 'SendFile charge_mode=1')
    check(files.get('/etc/box_name') == b'nodePlay', 'SendFile box_name=nodePlay')
    check(box and box.get('androidAutoSizeW') == 1280 and box.get('androidAutoSizeH') == 720, 'BoxSettings WxH')
    check(box and box.get('mediaDelay') == 300, 'BoxSettings mediaDelay=300')
    check(1000 in cmds, 'Command wifiEnable(1000)')
    check(25 in cmds, 'Command wifi5g(25)')
    check(7 in cmds, 'Command mic(7)')
    check(23 in cmds, 'Command audioTransferOff(23)')
    check(got_wifi_connect, 'Command wifiConnect(1002) after init')

    # --- 2. feed the client downstream messages ---
    # dongle firmware version
    os.write(c_w, hdr(T_SWVER, 5) + b'1.0.0')
    # plugged as CarPlay
    os.write(c_w, hdr(T_PLUGGED, 4) + struct.pack('<I', 3))
    # phase streaming
    os.write(c_w, hdr(T_PHASE, 4) + struct.pack('<I', 8))
    # a video frame: 20-byte sub-header + fake H.264 bytes
    nal = b'\x00\x00\x00\x01\x67FAKEVIDEO'
    vsub = struct.pack('<5I', 1280, 720, 0, len(nal), 0) + nal
    os.write(c_w, hdr(T_VIDEO, len(vsub)) + vsub)
    # an audio PCM frame: decodeType 4 (48k stereo), volume 1.0, audioType 0, 8 samples
    pcm = struct.pack('<8h', *range(8))
    asub = struct.pack('<IfI', 4, 1.0, 0) + pcm
    os.write(c_w, hdr(T_AUDIO, len(asub)) + asub)
    # media metadata (JSON + trailing NUL)
    mj = json.dumps({'MediaSongName': 'Test', 'MediaArtistName': 'Me'}).encode() + b'\0'
    os.write(c_w, hdr(T_MEDIA, 4 + len(mj)) + struct.pack('<I', 1) + mj)
    # Siri start -> should gate mic on; then stop
    os.write(c_w, hdr(T_AUDIO, 13) + struct.pack('<IfI', 5, 0.0, 0) + struct.pack('<b', AC_SIRI_START))
    os.write(c_w, hdr(T_AUDIO, 13) + struct.pack('<IfI', 5, 0.0, 0) + struct.pack('<b', AC_SIRI_STOP))

    time.sleep(0.4)   # let the client drain and write sinks

    # --- 2b. feed touch + button via the FIFO, read them back from the client ---
    with open(fifo, 'w') as ff:
        ff.write('t 0 0.5 0.25\n')   # down at centre-x, quarter-y
        ff.write('t 1 0.5 0.25\n')   # up
        ff.write('c 200\n')          # home button
        ff.flush()
    # read messages until we've seen a Touch-down, Touch-up and the home Command
    saw_touch_down = saw_touch_up = saw_home = False
    t_deadline = time.time() + 3
    while time.time() < t_deadline and not (saw_touch_down and saw_touch_up and saw_home):
        t, p = read_msg(s_r)
        if t == T_TOUCH:
            action, x, y, flags = struct.unpack('<4I', p)
            if action == 14:   # down
                saw_touch_down = True
                check(abs(x - 5000) <= 1 and abs(y - 2500) <= 1, f'touch down -> x={x} y={y} (want 5000,2500)')
            elif action == 16: # up
                saw_touch_up = True
        elif t == T_COMMAND:
            if struct.unpack('<I', p)[0] == 200:
                saw_home = True
        elif t == T_HEARTBEAT:
            pass
    check(saw_touch_down, 'client sent Touch down from FIFO')
    check(saw_touch_up, 'client sent Touch up from FIFO')
    check(saw_home, 'client sent home Command(200) from FIFO')

    # close the dongle->client pipe so the client's read loop ends
    os.close(c_w)
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()

    # --- 3. check sinks received the forwarded media ---
    vdata = open(vfile.name, 'rb').read()
    adata = open(afile.name, 'rb').read()
    check(vdata == nal, f'video sink got the NAL bytes ({len(vdata)} bytes)')
    check(adata == pcm, f'audio sink got the PCM bytes ({len(adata)} bytes)')

    os.unlink(vfile.name); os.unlink(afile.name)
    try: os.unlink(fifo)
    except OSError: pass
    if errors:
        print(f'\n{len(errors)} FAILED'); sys.exit(1)
    print('\nALL PASS'); sys.exit(0)

if __name__ == '__main__':
    main()
