#!/usr/bin/env python
# VM-only fake CarLinkit dongle: feeds dhcp a colour-bar H.264 stream so the picture can be
# checked on the stock screen WITHOUT a real dongle. Pairs with dhcp -t (pipe transport).
# It encodes nothing itself; it reads a raw H.264 Annex-B file (made at build time by gstreamer)
# and wraps it in CarPlay VideoData messages. Runs under the stock python 2.x on the head unit.
#
# usage: cp-vmfeed.py <h264-file> <dhcp-binary> [extra dhcp args...]
import os, sys, struct, subprocess, time, threading

MAGIC = 0x55AA55AA
T_OPEN=0x01; T_PLUGGED=0x02; T_PHASE=0x03; T_VIDEO=0x06; T_COMMAND=0x08
T_SENDFILE=0x99; T_HEARTBEAT=0xaa; T_BOXSETTINGS=0x19; T_SWVER=0xcc

def hdr(t, n):
    return struct.pack('<IIII', MAGIC, n, t, (~t) & 0xffffffff)

def readn(fd, n):
    b = b''
    while len(b) < n:
        c = os.read(fd, n - len(b))
        if not c:
            raise EOFError()
        b += c
    return b

def main():
    h264 = open(sys.argv[1], 'rb').read()
    dhcp = sys.argv[2]
    extra = sys.argv[3:]

    c_r, c_w = os.pipe()   # dongle -> client
    s_r, s_w = os.pipe()   # client -> dongle
    try:
        for fd in (c_r, c_w, s_r, s_w):
            os.set_inheritable(fd, True)
    except AttributeError:
        pass               # python 2: fds inheritable by default

    # the child (dhcp) reads c_r and writes s_w, so those two fds must survive the fork.
    # python3 closes inherited fds by default; pass them explicitly (close_fds=False for py2.6).
    try:
        proc = subprocess.Popen([dhcp, '-t', '%d,%d' % (c_r, s_w)] + extra,
                                pass_fds=(c_r, s_w))
    except TypeError:               # python 2.6 has no pass_fds
        proc = subprocess.Popen([dhcp, '-t', '%d,%d' % (c_r, s_w)] + extra,
                                close_fds=False)
    os.close(c_r); os.close(s_w)

    # drain the client's init until wifiConnect(1002), then start streaming
    def drain():
        try:
            while True:
                h = readn(s_r, 16)
                _, length, t, _ = struct.unpack('<IIII', h)
                if length:
                    readn(s_r, length)
        except EOFError:
            pass
    threading.Thread(target=drain).start()

    time.sleep(1.0)
    os.write(c_w, hdr(T_SWVER, 5) + b'1.0.0')
    os.write(c_w, hdr(T_PLUGGED, 4) + struct.pack('<I', 3))   # CarPlay
    os.write(c_w, hdr(T_PHASE, 4) + struct.pack('<I', 8))     # streaming

    # split the H.264 into Annex-B access units (on 00 00 00 01 start codes) and send each as
    # one VideoData message with the 20-byte sub-header, looping forever at ~20 fps
    sc = b'\x00\x00\x00\x01'
    parts = h264.split(sc)
    aus = [sc + p for p in parts if p]
    try:
        while True:
            for au in aus:
                sub = struct.pack('<5I', 1280, 720, 0, len(au), 0) + au
                os.write(c_w, hdr(T_VIDEO, len(sub)) + sub)
                time.sleep(0.05)
    except OSError:
        pass
    proc.wait()

if __name__ == '__main__':
    main()
