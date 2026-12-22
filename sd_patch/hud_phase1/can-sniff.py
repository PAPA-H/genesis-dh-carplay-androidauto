#!/usr/bin/python
# -*- coding: utf-8 -*-
# Phase 1 READ-ONLY passive SocketCAN sniffer for Genesis DH HUD/Cluster TBT discovery.
# SAFETY: Strictly read-only (recv only). Contains ZERO send/write calls to CAN sockets.
# Uses libc via ctypes so PF_CAN (AF_CAN=29) works natively on Python 2.6 (MeeGo 1.2).

import os, sys, time, glob, select, struct, ctypes

try:
    os.closerange(3, 64)
except Exception:
    pass

OUT_PATH  = sys.argv[1] if len(sys.argv) > 1 else '/navi/HUD_DIAG/can-capture.log'
DUR_SEC   = int(sys.argv[2]) if len(sys.argv) > 2 else 75
MAX_BYTES = 2 * 1024 * 1024

# HUD / Cluster TBT IDs identified from stock AppNavi (strictly read-only filter for verbose hex)
WATCH_IDS = set([0x0115, 0x0123, 0x01E5, 0x0506, 0x049A, 0x049B, 0x049C])

PF_CAN       = 29
SOCK_RAW     = 3
CAN_RAW      = 1
SIOCGIFINDEX = 0x8933

def find_can_ifaces():
    out = []
    for p in sorted(glob.glob('/sys/class/net/*')):
        name = os.path.basename(p)
        if name.startswith('can') or name.startswith('vcan'):
            out.append(name)
    return out

def main():
    f = open(OUT_PATH, 'w')
    def wlog(s):
        f.write(s + '\n')
        f.flush()

    wlog('# HUD Phase 1 READ-ONLY SocketCAN capture start=%.3f dur=%ds' % (time.time(), DUR_SEC))
    ifaces = find_can_ifaces()
    wlog('# net can interfaces: %s' % (','.join(ifaces) if ifaces else 'NONE'))
    if not ifaces:
        wlog('# No SocketCAN interface in /sys/class/net; check libDHAVN_QCANController.so.1')
        f.close()
        return

    try:
        libc = ctypes.CDLL('libc.so.6')
        libc.socket.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
        libc.socket.restype  = ctypes.c_int
        libc.ioctl.argtypes  = [ctypes.c_int, ctypes.c_ulong, ctypes.c_void_p]
        libc.ioctl.restype   = ctypes.c_int
        libc.bind.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_uint]
        libc.bind.restype    = ctypes.c_int
        libc.recv.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
        libc.recv.restype    = ctypes.c_ssize_t if hasattr(ctypes, 'c_ssize_t') else ctypes.c_long
        libc.close.argtypes  = [ctypes.c_int]
        libc.close.restype   = ctypes.c_int
    except Exception:
        wlog('# libc load failed: %s' % sys.exc_info()[1])
        f.close()
        return

    fd = -1
    bound_if = None
    # Prefer ifindex=0 (binds ALL SocketCAN interfaces simultaneously: can0, can1, ...)
    sfd = libc.socket(PF_CAN, SOCK_RAW, CAN_RAW)
    if sfd >= 0:
        addr_all = ctypes.create_string_buffer(struct.pack('=HHiII', PF_CAN, 0, 0, 0, 0), 16)
        if libc.bind(sfd, addr_all, 16) == 0:
            fd = sfd
            bound_if = 'ALL(%s)' % ','.join(ifaces)
        else:
            libc.close(sfd)
    if fd < 0:
        for iface in ifaces:
            sfd = libc.socket(PF_CAN, SOCK_RAW, CAN_RAW)
            if sfd < 0:
                wlog('# socket(PF_CAN) failed for %s' % iface)
                continue
            ifreq = ctypes.create_string_buffer(struct.pack('16sI12x', iface.encode('ascii'), 0), 32)
            if libc.ioctl(sfd, SIOCGIFINDEX, ifreq) < 0:
                wlog('# SIOCGIFINDEX failed for %s' % iface)
                libc.close(sfd)
                continue
            ifindex = struct.unpack_from('I', ifreq.raw, 16)[0]
            # struct sockaddr_can (16 bytes on i386): sa_family(H), pad(H), can_ifindex(i), rx_id(I), tx_id(I)
            addr = ctypes.create_string_buffer(struct.pack('=HHiII', PF_CAN, 0, ifindex, 0, 0), 16)
            if libc.bind(sfd, addr, 16) < 0:
                wlog('# bind(%s, idx=%d) failed' % (iface, ifindex))
                libc.close(sfd)
                continue
            fd = sfd
            bound_if = iface
            break

    if fd < 0:
        wlog('# Could not bind any SocketCAN interface')
        f.close()
        return

    wlog('# Bound READ-ONLY to %s (fd=%d)' % (bound_if, fd))
    t0 = time.time()
    written = 0
    id_counts = {}
    last_payload = {}
    rbuf = ctypes.create_string_buffer(16)

    try:
        while time.time() - t0 < DUR_SEC and written < MAX_BYTES:
            r, _, _ = select.select([fd], [], [], 0.5)
            if not r:
                continue
            n = libc.recv(fd, rbuf, 16, 0)
            if n < 16:
                continue
            raw_id, dlc, data = struct.unpack('=IB3x8s', rbuf.raw[:16])
            can_id = raw_id & 0x1FFFFFFF
            if dlc > 8:
                dlc = 8
            id_counts[can_id] = id_counts.get(can_id, 0) + 1
            if can_id in WATCH_IDS:
                payload = data[:dlc]
                hex_str = ' '.join('%02X' % (ord(c) if isinstance(c, str) else c) for c in payload)
                prev = last_payload.get(can_id)
                chg = 'CHG' if prev != hex_str else 'REP'
                last_payload[can_id] = hex_str
                if chg == 'CHG' or (id_counts[can_id] % 20 == 1):
                    line = '%.3f %s 0x%04X [%d] %s (n=%d)' % (
                        time.time() - t0, chg, can_id, dlc, hex_str, id_counts[can_id])
                    f.write(line + '\n')
                    written += len(line) + 1
    finally:
        try:
            libc.close(fd)
        except Exception:
            pass

    wlog('# === SUMMARY OF ALL CAN IDS SEEN (dur=%.1fs) ===' % (time.time() - t0))
    for cid in sorted(id_counts.keys()):
        wlog('# ID 0x%04X count=%d' % (cid, id_counts[cid]))
    f.close()

if __name__ == '__main__':
    main()
