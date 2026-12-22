#!/usr/bin/env python3
"""
End-to-end loopback simulator for imirror (tests BOTH usbmux v2 + lockdownd pairing
AND CoreMedia CMIO Valeria handshake, HPD1 HEVC-absence, AVCC->Annex-B, portrait->landscape
rotation, EAT! audio discard, and clean STOP teardown).
"""
import os, sys, socket, struct, threading, base64, subprocess, tempfile, time

def le32(v): return struct.pack('<I', v)
def le64(v): return struct.pack('<Q', v)
def be16(v): return struct.pack('>H', v)
def be32(v): return struct.pack('>I', v)

def recv_exact(sock, n):
    buf = b''
    while len(buf) < n:
        c = sock.recv(n - len(buf))
        if not c: raise EOFError('short read')
        buf += c
    return buf

# ---------- 1. Mock usbmux v2 + lockdownd server ----------
def run_mux_server(srv_sock, dev_pubkey_pem, results):
    conn, _ = srv_sock.accept()
    try:
        # Expect MUX_PROTO_VERSION (v0 8B hdr + 12B version_header)
        hdr = recv_exact(conn, 8)
        proto, length = struct.unpack('>II', hdr)
        assert proto == 0 and length == 20, (proto, length)
        vh = recv_exact(conn, 12)
        maj, mn, _ = struct.unpack('>III', vh)
        assert maj == 2
        # Reply v2.0
        conn.sendall(struct.pack('>IIIII', 0, 20, 2, 0, 0))
        # Expect MUX_PROTO_SETUP (v2 16B hdr + 1B 0x07)
        h2 = recv_exact(conn, 16)
        p2, l2, mag, tx, rx = struct.unpack('>IIIHH', h2)
        assert p2 == 2 and mag == 0xfeedface and l2 == 17
        assert recv_exact(conn, 1) == b'\x07'

        dev_seq = 100
        tx_seq = 0
        def send_tcp(sport, dport, seq, ack, flags, payload=b''):
            nonlocal tx_seq
            th = struct.pack('>HHIIBBHHH', sport, dport, seq, ack, (5 << 4), flags, 512, 0, 0)
            tot = 16 + 20 + len(payload)
            mh = struct.pack('>IIIHH', 6, tot, 0xfeedface, tx_seq, 0)
            tx_seq += 1
            conn.sendall(mh + th + payload)

        # Wait TCP SYN to 62078
        client_sport = 0
        client_ack = 0
        tcp_buf = b''
        pair_tries = 0
        while True:
            mh = recv_exact(conn, 16)
            pr, tot, mg, _, _ = struct.unpack('>IIIHH', mh)
            assert mg == 0xfeedface and pr == 6
            body = recv_exact(conn, tot - 16)
            sp, dp, cseq, cack, doff, fl = struct.unpack('>HHIIBB', body[:14])
            assert dp == 62078
            client_sport = sp
            if fl & 0x04: # RST
                break
            if fl & 0x02: # SYN
                client_ack = cseq + 1
                send_tcp(62078, sp, dev_seq, client_ack, 0x12) # SYN|ACK
                dev_seq += 1
                continue
            off = (doff >> 4) * 4
            pl = body[off:]
            if pl:
                client_ack += len(pl)
                tcp_buf += pl
                while len(tcp_buf) >= 4:
                    plen = struct.unpack('>I', tcp_buf[:4])[0]
                    if len(tcp_buf) < 4 + plen: break
                    xml = tcp_buf[4:4+plen].decode('utf-8')
                    tcp_buf = tcp_buf[4+plen:]
                    if '<string>QueryType</string>' in xml:
                        rep = '<plist version="1.0"><dict><key>Type</key><string>com.apple.mobile.lockdown</string></dict></plist>'
                    elif '<string>GetValue</string>' in xml:
                        b64 = base64.b64encode(dev_pubkey_pem).decode('ascii')
                        rep = f'<plist version="1.0"><dict><key>Value</key><data>{b64}</data></dict></plist>'
                    elif '<string>Pair</string>' in xml:
                        pair_tries += 1
                        assert '<key>DeviceCertificate</key>' in xml and '<key>RootCertificate</key>' in xml
                        if pair_tries == 1:
                            # Test PairingDialogResponsePending retry!
                            rep = '<plist version="1.0"><dict><key>Error</key><string>PairingDialogResponsePending</string></dict></plist>'
                        else:
                            results['paired'] = True
                            rep = '<plist version="1.0"><dict><key>EscrowBag</key><data>QVJD</data></dict></plist>'
                    elif '<string>StartSession</string>' in xml or '<string>ValidatePair</string>' in xml:
                        assert '<key>HostID</key>' in xml and '<key>SystemBUID</key>' in xml
                        results['validated'] = True
                        rep = '<plist version="1.0"><dict><key>SessionID</key><string>TEST-SESS-1</string></dict></plist>'
                    else:
                        rep = '<plist version="1.0"><dict></dict></plist>'
                    rb = rep.encode('utf-8')
                    send_tcp(62078, client_sport, dev_seq, client_ack, 0x10, be32(len(rb)) + rb)
                    dev_seq += 4 + len(rb)
    finally:
        conn.close()

# ---------- 2. Mock CoreMedia CMIO Valeria server ----------
def cm_atom(magic, body):
    return le32(8 + len(body)) + le32(magic) + body

def cm_idx_kv(k, val_bytes):
    kb = cm_atom(0x6964786b, struct.pack('<H', k))
    return cm_atom(0x6b657976, kb + val_bytes)

def make_avcc(sps, pps):
    return bytes([1, 0x64, 0x00, 0x28, 0xff, 0xe1]) + be16(len(sps)) + sps + bytes([1]) + be16(len(pps)) + pps

def make_feed_pkt(clk, w, h, sps, pps, nalus):
    avcc = make_avcc(sps, pps)
    d105 = cm_idx_kv(105, cm_atom(0x64617476, avcc))
    d49  = cm_idx_kv(49, cm_atom(0x64696374, d105))
    extn = cm_atom(0x6578746e, d49)
    fdsc = cm_atom(0x66647363,
        cm_atom(0x6d646961, le32(0x76696465)) +
        cm_atom(0x7664696d, le32(w) + le32(h)) +
        cm_atom(0x636f6463, le32(0x61766331)) + extn)
    sdat_body = b''.join(be32(len(n)) + n for n in nalus)
    sdat = cm_atom(0x73646174, sdat_body)
    sbuf = cm_atom(0x73627566, fdsc + sdat)
    body = le32(0x6173796e) + le64(clk) + le32(0x66656564) + sbuf
    return le32(4 + len(body)) + body

def run_qt_server(srv_sock, results):
    conn, _ = srv_sock.accept()
    try:
        def recv_cmio():
            l = struct.unpack('<I', recv_exact(conn, 4))[0]
            return recv_exact(conn, l - 4)

        # 1. PING
        conn.sendall(le32(16) + le32(0x70696e67) + le64(0x0000000100000000))
        p = recv_cmio()
        assert struct.unpack('<I', p[:4])[0] == 0x70696e67

        # 2. SYNC CWPA -> expect HPD1 x2 (NO HEVCDecoderSupports444, NO HPA1!) + RPLY
        cwpa = le32(0x73796e63) + le64(1) + le32(0x63777061) + le64(0x1111) + le64(0xaaaa)
        conn.sendall(le32(4 + len(cwpa)) + cwpa)
        hpd1_cnt = 0
        got_cwpa_rply = False
        while not got_cwpa_rply:
            m = recv_cmio()
            mg = struct.unpack('<I', m[:4])[0]
            if mg == 0x6173796e:
                sub = struct.unpack('<I', m[12:16])[0]
                assert sub != 0x68706131, 'HPA1 MUST NOT BE SENT (keep BT A2DP!)'
                if sub == 0x68706431:
                    assert b'Valeria' in m and b'DisplaySize' in m
                    assert b'HEVCDecoderSupports444' not in m, 'HEVC must NOT be advertised!'
                    hpd1_cnt += 1
            elif mg == 0x72706c79:
                corr = struct.unpack('<Q', m[4:12])[0]
                assert corr == 0x1111
                got_cwpa_rply = True
        assert hpd1_cnt == 2, f'expected 2 HPD1, got {hpd1_cnt}'
        results['hpd1_ok'] = True

        # 3. SYNC CLOK + TIME + OG
        conn.sendall(le32(28) + le32(0x73796e63) + le64(0x2222) + le32(0x636c6f6b) + le64(0x3333))
        r = recv_cmio(); assert struct.unpack('<I', r[:4])[0] == 0x72706c79
        conn.sendall(le32(28) + le32(0x73796e63) + le64(0x2222) + le32(0x74696d65) + le64(0x4444))
        r = recv_cmio(); assert struct.unpack('<I', r[:4])[0] == 0x72706c79 and len(r) == 40

        # 4. SYNC CVRP -> expect NEED + RPLY
        cvrp = le32(0x73796e63) + le64(1) + le32(0x63767270) + le64(0x5555) + le64(0xbbbb)
        conn.sendall(le32(4 + len(cvrp)) + cvrp)
        got_need = False; got_cvrp_rply = False
        while not (got_need and got_cvrp_rply):
            m = recv_cmio()
            mg = struct.unpack('<I', m[:4])[0]
            if mg == 0x6173796e and struct.unpack('<I', m[12:16])[0] == 0x6e656564: got_need = True
            elif mg == 0x72706c79 and struct.unpack('<Q', m[4:12])[0] == 0x5555: got_cvrp_rply = True
        results['cvrp_ok'] = True

        # 5. Send Portrait FEED (IDR + P-frame) -> EAT! (dropped) -> Landscape FEED (IDR + P-frame) -> STOP
        sps_p, pps_p, idr_p, pf_p = b'\x67\x42\x00\x1f\xaa', b'\x68\xce\x3c\x80', b'\x65\x88\x84\x01\x02\x03', b'\x41\x9a\x01\x02\x03'
        conn.sendall(make_feed_pkt(0xbbbb, 332, 720, sps_p, pps_p, [idr_p]))
        m = recv_cmio(); assert struct.unpack('<I', m[12:16])[0] == 0x6e656564
        conn.sendall(make_feed_pkt(0xbbbb, 332, 720, sps_p, pps_p, [pf_p]))
        m = recv_cmio(); assert struct.unpack('<I', m[12:16])[0] == 0x6e656564

        # Dummy EAT! audio packet (should be silently discarded)
        eat = le32(0x6173796e) + le64(0xaaaa) + le32(0x65617421) + b'\x00' * 32
        conn.sendall(le32(4 + len(eat)) + eat)

        sps_l, pps_l, idr_l, pf_l = b'\x67\x42\x00\x28\xbb', b'\x68\xce\x3c\x81', b'\x65\x88\x84\x09\x08\x07', b'\x41\x9a\x09\x08\x07'
        conn.sendall(make_feed_pkt(0xbbbb, 1280, 590, sps_l, pps_l, [idr_l]))
        m = recv_cmio(); assert struct.unpack('<I', m[12:16])[0] == 0x6e656564
        conn.sendall(make_feed_pkt(0xbbbb, 1280, 590, sps_l, pps_l, [pf_l]))
        m = recv_cmio(); assert struct.unpack('<I', m[12:16])[0] == 0x6e656564
        results['feeds_ok'] = True

        # 6. SYNC STOP -> expect RPLY + HPD0
        conn.sendall(le32(28) + le32(0x73796e63) + le64(0xbbbb) + le32(0x73746f70) + le64(0x7777))
        m = recv_cmio(); assert struct.unpack('<I', m[:4])[0] == 0x72706c79
        results['stop_ok'] = True
    finally:
        conn.close()

def make_test_rsa_pub_pem():
    # Build a valid RFC 5280 SubjectPublicKeyInfo PEM for a throwaway 2048-bit RSA test key (no openssl needed)
    def der_len(n):
        if n < 0x80: return bytes([n])
        b = n.to_bytes((n.bit_length() + 7) // 8, 'big')
        return bytes([0x80 | len(b)]) + b
    def der_tlv(tag, val): return bytes([tag]) + der_len(len(val)) + val
    def der_int(v):
        b = v.to_bytes((v.bit_length() + 7) // 8, 'big')
        if b[0] & 0x80: b = b'\x00' + b
        return der_tlv(0x02, b)
    n_mod = (1 << 2047) | 0xdeadbeefcafebabe1234567890abcdef | 1
    rsa_pub = der_tlv(0x30, der_int(n_mod) + der_int(65537))
    alg_id = b'\x30\x0d\x06\x09\x2a\x86\x48\x86\xf7\x0d\x01\x01\x01\x05\x00'
    spki = der_tlv(0x30, alg_id + der_tlv(0x03, b'\x00' + rsa_pub))
    b64 = base64.b64encode(spki).decode('ascii')
    lines = [b64[i:i+64] for i in range(0, len(b64), 64)]
    return ('-----BEGIN PUBLIC KEY-----\n' + '\n'.join(lines) + '\n-----END PUBLIC KEY-----\n').encode('ascii')

def main():
    imirror_bin = sys.argv[1]
    with tempfile.TemporaryDirectory() as td:
        dev_pub = make_test_rsa_pub_pem()

        out_h264 = os.path.join(td, 'out.h264')
        ldir = os.path.join(td, 'lockdown')
        stfile = os.path.join(td, 'status.txt')

        s_mux = socket.socket(); s_mux.bind(('127.0.0.1', 0)); s_mux.listen(1); p_mux = s_mux.getsockname()[1]
        s_qt  = socket.socket(); s_qt.bind(('127.0.0.1', 0));  s_qt.listen(1);  p_qt  = s_qt.getsockname()[1]
        res = {}
        t1 = threading.Thread(target=run_mux_server, args=(s_mux, dev_pub, res), daemon=True)
        t2 = threading.Thread(target=run_qt_server,  args=(s_qt, res), daemon=True)
        t1.start(); t2.start()

        cmd = [imirror_bin, '-1', '-T', f'127.0.0.1:{p_mux}', '-t', f'127.0.0.1:{p_qt}',
               '-L', ldir, '-S', stfile, '-V', f'cat >> {out_h264}']
        rc = subprocess.call(cmd)
        t1.join(5); t2.join(5)
        s_mux.close(); s_qt.close()
        assert rc == 0, f'imirror exited {rc}'
        assert res.get('paired') and res.get('hpd1_ok') and res.get('cvrp_ok') and res.get('feeds_ok') and res.get('stop_ok'), res
        raw = open(out_h264, 'rb').read()
        # Verify BOTH Portrait & Landscape Annex-B SPS/PPS + IDR + P-frame + AUD landed cleanly!
        assert b'\x00\x00\x00\x01\x67\x42\x00\x1f\xaa' in raw, 'missing portrait SPS'
        assert b'\x00\x00\x00\x01\x65\x88\x84\x01\x02\x03' in raw, 'missing portrait IDR'
        assert b'\x00\x00\x00\x01\x41\x9a\x01\x02\x03' in raw, 'missing portrait P-frame'
        assert b'\x00\x00\x00\x01\x67\x42\x00\x28\xbb' in raw, 'missing landscape SPS'
        assert b'\x00\x00\x00\x01\x65\x88\x84\x09\x08\x07' in raw, 'missing landscape IDR'
        assert b'\x00\x00\x00\x01\x41\x9a\x09\x08\x07' in raw, 'missing landscape P-frame'
        assert b'\x00\x00\x00\x01\x09\xf0' in raw, 'missing AUD'
        # Verify pairing record was saved with 0600 permissions!
        pfile = os.path.join(ldir, '00008120-TESTUDID0001.plist')
        assert os.path.isfile(pfile) and (os.stat(pfile).st_mode & 0o777) == 0o600

        # Second run: verify cached trust uses ValidatePair (ZERO Pair prompt!)
        s_mux2 = socket.socket(); s_mux2.bind(('127.0.0.1', 0)); s_mux2.listen(1); p_mux2 = s_mux2.getsockname()[1]
        res2 = {}
        t3 = threading.Thread(target=run_mux_server, args=(s_mux2, dev_pub, res2), daemon=True)
        t3.start()
        rc2 = subprocess.call([imirror_bin, '-1', '-T', f'127.0.0.1:{p_mux2}', '-L', ldir, '-S', stfile])
        t3.join(5); s_mux2.close()
        assert rc2 == 0 and res2.get('validated') and (not res2.get('paired')), res2
        print('PASS: imirror full usbmux+lockdownd pairing + cached StartSession + CMIO Valeria + Portrait->Landscape H.264 IDR/P-frame Annex-B (%dB)!' % len(raw))

if __name__ == '__main__':
    main()
