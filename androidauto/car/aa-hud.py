#!/usr/bin/python
# -*- coding: utf-8 -*-
# Android Auto TBT -> Genesis DH Stock HUD / Cluster Helper (aahu -N, Python 2.6, pure ASCII).
#
# Phase-2 v6 ACTIVE TX (100% bit-exact decode from car's own LIBIENGINE1.so + BIN/APPNAVI):
# - CRGEngine::MakeClusterInfoFromEvent (0x278bb0) & SetClusterRemainDist (0x24d460) confirmed:
#   * Byte 0 = 0x0D (Turn Arrow), 0x1F (U-Turn L), 0x10 (U-Turn R), 0x11 (Hwy Exit R),
#              0x12 (Hwy Exit L), 0x20 (Roundabout), 0x70/0x71/0x72 (Dest), 0x08 (OFF/Compass).
#   * Byte 3 = TBT_Direction (0..47 in 7.5deg CW steps): 0x00=Straight, 0x06=Slight R, 0x0C=Right,
#              0x12=Sharp R, 0x1E=Sharp L, 0x24=Left, 0x2A=Slight L.
#   * Byte 4..5 (BE) = rounded meters (<1000m) or whole km (>=1000m).
#   * Byte 6 = 0x00 (m) or 0x10 (km).
#   * Byte 7 = (bar_10 << 4) | km_tenths (bar_10 in 1..10; OFF = 0xF0).
# - PERMANENT SAFETY DENYLIST: NEVER touches ADAS/SCC CAN IDs (0x00CA..0x00CE, 0x0197, 0x01CA),
#   LgeDBus_NaviCANSendMsg, or LgeDBus_NaviSCCDateSend.
# - PASSIVE APPNAVI SUPPRESSION: Yields 180s if stock AppNavi sends active route (b0 != 0x08/0x00);
#   re-asserts AA arrow if stock AppNavi emits idle compass (b0 == 0x08) while AA is guiding.
# - KILL-SWITCH: /rw_data/aahu/disable-hud OR /navi/AA_INSTALL/disable-hud disables all TX.

import os, sys, time, select, signal, struct, fcntl, ctypes, binascii

try:
    os.closerange(3, 64)
except Exception:
    pass

def _on_term(signum, frame):
    sys.exit(0)

signal.signal(signal.SIGTERM, _on_term)
signal.signal(signal.SIGINT, _on_term)

LOG_PATH = os.environ.get('AAHU_HUD_LOG', '/rw_data/aahu/hud.log')
ENABLE_HUD_TX = (os.environ.get('AAHU_HUD_TX', '1') == '1')

# PERMANENT SAFETY DENYLIST (ADASIS v2 / NSCC Smart Cruise Control) - NEVER SEND!
FORBIDDEN_CAN_IDS = set([0x00CA, 0x00CB, 0x00CC, 0x00CD, 0x00CE, 0x0197, 0x01CA])
ALLOWED_CAN_IDS = set([0x0115, 0x0123])
ALLOWED_CANTP_OPCODES = set([0xF0, 0xF4])

# SocketCAN Linux i386 constants
PF_CAN = 29
SOCK_RAW = 3
CAN_RAW = 1
SOL_CAN_RAW = 101
CAN_RAW_FILTER = 1
SIOCGIFINDEX = 0x8933
MSG_DONTWAIT = 0x40

# Verified OFF frames from BIN/APPNAVI + real-car HUD_DIAG/can-capture.log
OFF_0115 = '\x08\x00\x00\x00\x00\x00\x00\xf0'
OFF_0123 = '\x00\x00\x00\x00\xff\xff\x0f\xff'

# EXACT Genesis DH HU_CLU_PE_02 (0x0115) table decoded from LIBIENGINE1.so MakeClusterInfoFromEvent:
# Tuple: (Byte0 TBT_Display_Type, Byte3 TBT_Direction)
MANEUVER_TO_DH = {
    0:  (0x0D, 0x00),  # UNKNOWN -> Straight
    1:  (0x0D, 0x00),  # DEPART -> Straight
    2:  (0x0D, 0x00),  # NAME_CHANGE -> Straight
    3:  (0x0D, 0x2A),  # KEEP_LEFT -> Slight Left (10:30)
    4:  (0x0D, 0x06),  # KEEP_RIGHT -> Slight Right (1:30)
    5:  (0x0D, 0x2A),  # TURN_SLIGHT_LEFT
    6:  (0x0D, 0x06),  # TURN_SLIGHT_RIGHT
    7:  (0x0D, 0x24),  # TURN_NORMAL_LEFT (9:00)
    8:  (0x0D, 0x0C),  # TURN_NORMAL_RIGHT (3:00)
    9:  (0x0D, 0x1E),  # TURN_SHARP_LEFT (7:30)
    10: (0x0D, 0x12),  # TURN_SHARP_RIGHT (4:30)
    11: (0x1F, 0x24),  # U_TURN_LEFT
    12: (0x10, 0x0C),  # U_TURN_RIGHT
    13: (0x12, 0x24),  # ON_RAMP_SLIGHT_LEFT
    14: (0x11, 0x0C),  # ON_RAMP_SLIGHT_RIGHT
    15: (0x12, 0x24),  # ON_RAMP_NORMAL_LEFT
    16: (0x11, 0x0C),  # ON_RAMP_NORMAL_RIGHT
    17: (0x12, 0x24),  # ON_RAMP_SHARP_LEFT
    18: (0x11, 0x0C),  # ON_RAMP_SHARP_RIGHT
    19: (0x1F, 0x24),  # ON_RAMP_U_TURN_LEFT
    20: (0x10, 0x0C),  # ON_RAMP_U_TURN_RIGHT
    21: (0x12, 0x24),  # OFF_RAMP_SLIGHT_LEFT
    22: (0x11, 0x0C),  # OFF_RAMP_SLIGHT_RIGHT
    23: (0x12, 0x24),  # OFF_RAMP_NORMAL_LEFT
    24: (0x11, 0x0C),  # OFF_RAMP_NORMAL_RIGHT
    25: (0x0D, 0x2A),  # FORK_LEFT
    26: (0x0D, 0x06),  # FORK_RIGHT
    27: (0x0D, 0x2A),  # MERGE_LEFT
    28: (0x0D, 0x06),  # MERGE_RIGHT
    29: (0x0D, 0x00),  # MERGE_UNSPECIFIED
    30: (0x20, 0x0C),  # ROUNDABOUT_ENTER (unspecified direction -> CW icon)
    31: (0x20, 0x0C),  # ROUNDABOUT_EXIT
    32: (0x20, 0x0C),  # ROUNDABOUT_ENTER_AND_EXIT_CW
    33: (0x20, 0x0C),  # ROUNDABOUT_ENTER_AND_EXIT_CW_WITH_ANGLE
    34: (0x20, 0x24),  # ROUNDABOUT_ENTER_AND_EXIT_CCW
    35: (0x20, 0x24),  # ROUNDABOUT_ENTER_AND_EXIT_CCW_WITH_ANGLE
    36: (0x0D, 0x00),  # STRAIGHT (12:00)
    37: (0x0D, 0x00),  # FERRY_BOAT -> Straight
    38: (0x0D, 0x00),  # FERRY_TRAIN -> Straight
    39: (0x70, 0x00),  # DESTINATION
    40: (0x70, 0x00),  # DESTINATION_STRAIGHT
    41: (0x72, 0x00),  # DESTINATION_LEFT
    42: (0x71, 0x00),  # DESTINATION_RIGHT
    43: (0x20, 0x0C),  # ROUNDABOUT_ENTER_CW
    44: (0x20, 0x0C),  # ROUNDABOUT_EXIT_CW
    45: (0x20, 0x24),  # ROUNDABOUT_ENTER_CCW
    46: (0x20, 0x24),  # ROUNDABOUT_EXIT_CCW
}

# Legacy NavigationNextTurnEvent (ev, side) -> Modern Maneuver type
# Confirmed in real-car hud.log (TMAP / Naver Map): side 1=LEFT, 2=RIGHT, 3=UNSPECIFIED
def legacy_to_mtype(ev, side):
    if ev == 1: return 1
    if ev == 2: return 2
    if ev == 3: return 5 if side == 1 else (6 if side == 2 else 36)
    if ev == 4: return 7 if side == 1 else (8 if side == 2 else 36)
    if ev == 5: return 9 if side == 1 else (10 if side == 2 else 36)
    if ev == 6: return 11 if side == 1 else 12
    if ev == 7: return 15 if side == 1 else 16
    if ev == 8: return 23 if side == 1 else 24
    if ev == 9: return 25 if side == 1 else 26
    if ev == 10: return 27 if side == 1 else (28 if side == 2 else 29)
    if ev in (11, 12, 13): return 34 if side == 1 else 32
    if ev == 14: return 36
    if ev == 19: return 41 if side == 1 else (42 if side == 2 else 39)
    return 36

def encode_dh_dist_0115(meters, bar_pct):
    # Exact match to LIBIENGINE1.so CRGEngine::SetClusterRemainDist (0x24d460) + MakeClusterInfoFromEvent (0x279437)
    # bar_pct is REMAINING % (100 when far -> 0 at turn), matching (100 - RGData[0x53dd]) in stock firmware!
    if meters < 0:
        meters = 0
    bar_10 = int(bar_pct // 10)
    if bar_10 < 1: bar_10 = 1
    if bar_10 > 10: bar_10 = 10
    if meters >= 100000:
        d_val = min(65534, int((meters + 500) // 1000))
        b6 = 0x10
        dec = 0
    elif meters >= 1000:
        m2 = meters + 50
        if m2 >= 100000:
            d_val = min(65534, int((m2 + 500) // 1000))
            dec = 0
        else:
            d_val = int(m2 // 1000)
            dec = int((m2 // 100) % 10)
        b6 = 0x10
    else:
        b6 = 0x00
        dec = 0
        if meters == 0:
            d_val = 0
        elif meters <= 7:
            d_val = 5
        elif meters <= 9:
            d_val = 10
        elif meters <= 299:
            d_val = int(meters // 10) * 10
        else:
            m2 = meters + 50
            if m2 >= 1000:
                d_val = 1
                b6 = 0x10
            else:
                d_val = int(m2 // 100) * 100
    b7 = ((bar_10 & 0x0F) << 4) | (dec & 0x0F)
    return d_val, b6, b7

def hud_disabled():
    return (not ENABLE_HUD_TX) or os.path.exists('/rw_data/aahu/disable-hud') or os.path.exists('/navi/AA_INSTALL/disable-hud')

def log(msg):
    try:
        if os.path.exists(LOG_PATH) and os.path.getsize(LOG_PATH) > 262144:
            rotated = False
            try:
                os.rename(LOG_PATH, LOG_PATH + '.old')
                rotated = True
            except Exception:
                rotated = False
            if not rotated:
                # Fallback when uid=500 cannot rename inside root-owned dir: keep last 32KB in-place
                try:
                    rf = open(LOG_PATH, 'rb')
                    rf.seek(-32768, os.SEEK_END)
                    tail = rf.read()
                    rf.close()
                    nl = tail.find('\n')
                    if nl >= 0:
                        tail = tail[nl + 1:]
                    wf = open(LOG_PATH, 'wb')
                    wf.write(tail)
                    wf.close()
                except Exception:
                    pass
        f = open(LOG_PATH, 'a')
        f.write('[aa-hud %.2f] %s\n' % (time.time(), msg))
        f.close()
    except Exception:
        pass

def unhex_utf8(hx):
    if (not hx) or hx == '-':
        return u''
    try:
        if len(hx) & 1:
            hx = hx[:-1]
        raw = binascii.unhexlify(hx)
        return raw.decode('utf-8', 'ignore')
    except Exception:
        return u''

class CanRawSocket(object):
    def __init__(self, iface='can0'):
        self.fd = -1
        self.libc = None
        self.rxbuf = ctypes.create_string_buffer(16)
        try:
            libc = ctypes.CDLL('libc.so.6')
            c_ss = ctypes.c_ssize_t if hasattr(ctypes, 'c_ssize_t') else ctypes.c_long
            libc.socket.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
            libc.socket.restype  = ctypes.c_int
            libc.ioctl.argtypes  = [ctypes.c_int, ctypes.c_ulong, ctypes.c_void_p]
            libc.ioctl.restype   = ctypes.c_int
            libc.setsockopt.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_void_p, ctypes.c_uint]
            libc.setsockopt.restype  = ctypes.c_int
            libc.bind.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_uint]
            libc.bind.restype    = ctypes.c_int
            libc.send.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
            libc.send.restype    = c_ss
            libc.recv.argtypes   = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
            libc.recv.restype    = c_ss
            libc.close.argtypes  = [ctypes.c_int]
            libc.close.restype   = ctypes.c_int
            self.libc = libc

            sfd = libc.socket(PF_CAN, SOCK_RAW, CAN_RAW)
            if sfd < 0:
                raise Exception('socket(PF_CAN) failed')
            ifreq = ctypes.create_string_buffer(struct.pack('16sI12x', iface.encode('ascii'), 0), 32)
            if libc.ioctl(sfd, SIOCGIFINDEX, ifreq) < 0:
                libc.close(sfd)
                raise Exception('SIOCGIFINDEX(%s) failed' % iface)
            ifindex = struct.unpack_from('I', ifreq.raw, 16)[0]
            # Filter RX strictly to standard data frame 0x0115 (reject EFF/RTR via 0xC00007FF mask)
            flt = ctypes.create_string_buffer(struct.pack('=II', 0x0115, 0xC00007FF), 8)
            libc.setsockopt(sfd, SOL_CAN_RAW, CAN_RAW_FILTER, flt, 8)
            # struct sockaddr_can (16 bytes on i386): sa_family(H), pad(H), can_ifindex(i), rx_id(I), tx_id(I)
            addr = ctypes.create_string_buffer(struct.pack('=HHiII', PF_CAN, 0, ifindex, 0, 0), 16)
            if libc.bind(sfd, addr, 16) < 0:
                libc.close(sfd)
                raise Exception('bind(%s) failed' % iface)
            fl = fcntl.fcntl(sfd, fcntl.F_GETFL)
            fcntl.fcntl(sfd, fcntl.F_SETFL, fl | os.O_NONBLOCK)
            self.fd = sfd
            log('can0 SocketCAN RAW bound via libc (fd=%d, ifindex=%d, uid=%d)' % (sfd, ifindex, os.getuid()))
        except Exception:
            self.fd = -1
            log('can0 unavailable (%s)' % sys.exc_info()[1])

    def recv_frame(self):
        if self.fd < 0:
            return None
        n = self.libc.recv(self.fd, self.rxbuf, 16, MSG_DONTWAIT)
        if n < 16:
            return None
        raw = self.rxbuf.raw
        cid, dlc = struct.unpack_from('=IB', raw, 0)
        if (cid & 0xE0000000) != 0:
            return None
        return (cid & 0x7FF, dlc, raw[8:8 + min(dlc, 8)])

    def send_frame(self, can_id, data8):
        if self.fd < 0 or len(data8) != 8:
            return False
        pkt = ctypes.create_string_buffer(struct.pack('=IB3x8s', can_id, 8, data8), 16)
        n = self.libc.send(self.fd, pkt, 16, MSG_DONTWAIT)
        return n == 16

    def close(self):
        if self.fd >= 0 and self.libc is not None:
            try:
                self.libc.close(self.fd)
            except Exception:
                pass
            self.fd = -1

def join_ui_session():
    for p in os.listdir('/proc'):
        if not p.isdigit():
            continue
        try:
            argv0 = open('/proc/%s/cmdline' % p).read().split('\0')[0]
            if not (argv0 == 'UIStateManagerDaemon' or argv0.endswith('/UIStateManagerDaemon')):
                continue
            env = dict(kv.split('=', 1) for kv in open('/proc/%s/environ' % p).read().split('\0') if '=' in kv)
            st = os.stat('/proc/%s' % p)
        except Exception:
            continue
        if env.get('DBUS_SESSION_BUS_ADDRESS'):
            os.environ['DBUS_SESSION_BUS_ADDRESS'] = env['DBUS_SESSION_BUS_ADDRESS']
        if os.getuid() == 0 and st.st_uid != 0:
            for lp in (LOG_PATH, LOG_PATH + '.old'):
                try:
                    if not os.path.exists(lp):
                        open(lp, 'a').close()
                    os.chown(lp, st.st_uid, st.st_gid)
                    os.chmod(lp, 0x1b6)
                except Exception:
                    pass
            try:
                os.setgroups([])
            except Exception:
                pass
            os.setgid(st.st_gid)
            os.setuid(st.st_uid)
        log('joined UIStateManagerDaemon session bus uid=%d' % os.getuid())
        return True
    return False

class HudTransmitter(object):
    def __init__(self):
        self.can = None
        self.bus = None
        self.dbus = None
        self.last_cantp_ts = 0.0
        self.last_cantp_bytes = {}
        self.last_can_bytes = {}
        self.active_0115 = None
        self.active_0123 = None
        self.last_road_sent = u''
        self.last_road_ts = 0.0
        self.last_mtype_sent = -1
        self.active_0115_ts = 0.0
        self.stock_navi_until = 0.0
        self.last_stock_active_ts = 0.0
        self.idle_08_count = 0
        self.tx_active = False
        self.last_tx_log_ts = 0.0

        if hud_disabled():
            log('HUD TX disabled (kill-switch or AAHU_HUD_TX=0); observe-only mode')
            return

        c = CanRawSocket('can0')
        if c.fd >= 0:
            self.can = c

        try:
            join_ui_session()
            import dbus, dbus.lowlevel
            self.dbus = dbus
            self.bus = dbus.SessionBus()
            if not self.bus.name_has_owner('com.lge.car.micom'):
                raise Exception('com.lge.car.micom not on bus')
            log('connected to com.lge.car.micom /Dtc (LgeDBus_CANTPSendMsg)')
        except Exception:
            self.bus = None
            log('micom D-Bus unavailable (%s)' % sys.exc_info()[1])

    def poll_stock_navi(self):
        if self.can is None:
            return
        saw_idle_compass = False
        for _ in range(32):
            fr = self.can.recv_frame()
            if fr is None:
                break
            cid, dlc, data = fr
            if cid == 0x0115 and dlc >= 1:
                b0 = ord(data[0])
                now = time.time()
                if b0 == 0x08:
                    saw_idle_compass = True
                    # Always invalidate cached 0x0115/0x0123 when stock sends idle 0x08 so next identical mdist re-asserts
                    self.last_can_bytes.pop(0x0115, None)
                    self.last_can_bytes.pop(0x0123, None)
                    # Require >=3 consecutive idle 0x08 frames AND >=5s quiet before ending stock AppNavi holdoff
                    if self.stock_navi_until > 0.0 and (now - self.last_stock_active_ts >= 5.0):
                        self.idle_08_count += 1
                        if self.idle_08_count >= 3:
                            log('stock AppNavi ended (0x0115 b0=0x08 x3): resuming AA HUD')
                            self.stock_navi_until = 0.0
                            self.idle_08_count = 0
                else:
                    self.idle_08_count = 0
                    if b0 != 0x00:
                        if now >= self.stock_navi_until:
                            log('stock AppNavi active (0x0115 b0=0x%02x): yielding HUD for 180s' % b0)
                        self.last_stock_active_ts = now
                        self.stock_navi_until = now + 180.0
                        self.active_0115 = None
                        self.active_0123 = None
                        self.last_can_bytes.clear()
                        self.last_cantp_bytes.clear()
        # Also release stock AppNavi holdoff if stock has been completely silent for >=15s (e.g. parked/cancelled)
        now_p = time.time()
        if self.stock_navi_until > 0.0 and self.last_stock_active_ts > 0.0 and (now_p - self.last_stock_active_ts >= 15.0):
            log('stock AppNavi quiet for 15s: resuming AA HUD')
            self.stock_navi_until = 0.0
            self.idle_08_count = 0
        # Prevent AppNavi idle compass heading updates (b0=0x08) from flickering AA active turn arrow
        # Keep active up to 180s (covers red lights / long straight highway segments; cleared on stop/reset/300s idle)
        if saw_idle_compass and self.tx_active and self.active_0115 and (time.time() - self.active_0115_ts < 180.0) and (time.time() >= self.stock_navi_until) and (not hud_disabled()):
            self.last_can_bytes.pop(0x0115, None)
            self.send_can(0x0115, self.active_0115)
            if self.active_0123:
                self.last_can_bytes.pop(0x0123, None)
                self.send_can(0x0123, self.active_0123)

    def can_tx_allowed(self):
        if hud_disabled():
            return False
        self.poll_stock_navi()
        return time.time() >= self.stock_navi_until

    def send_can(self, can_id, data8):
        if (self.can is None) or hud_disabled() or (time.time() < self.stock_navi_until):
            return False
        if (can_id not in ALLOWED_CAN_IDS) or (can_id in FORBIDDEN_CAN_IDS):
            log('BLOCKED disallowed CAN ID 0x%03x' % can_id)
            return False
        if len(data8) != 8:
            return False
        if self.last_can_bytes.get(can_id) == data8:
            return True
        ok = self.can.send_frame(can_id, data8)
        if ok:
            self.last_can_bytes[can_id] = data8
        else:
            log('can0 TX 0x%03x failed' % can_id)
        return ok

    def send_cantp_049b(self, opcode, body_bytes):
        # Require active can0 socket for stock AppNavi arbitration before transmitting CANTP text
        if (self.bus is None) or (self.can is None) or hud_disabled() or (time.time() < self.stock_navi_until):
            return False
        if opcode not in ALLOWED_CANTP_OPCODES:
            log('BLOCKED disallowed CANTP opcode 0x%02x' % opcode)
            return False
        payload = chr(opcode) + body_bytes
        if len(payload) > 250:
            payload = payload[:250]
        frame = '\x04\x9b' + chr(len(payload)) + payload
        if self.last_cantp_bytes.get(opcode) == frame:
            return True
        now = time.time()
        wait = 0.16 - (now - self.last_cantp_ts)
        if wait > 0:
            time.sleep(wait)
        # Re-check kill-switch & stock AppNavi ownership right before TX (after sleep!)
        self.poll_stock_navi()
        if hud_disabled() or (time.time() < self.stock_navi_until):
            return False
        try:
            m = self.dbus.lowlevel.MethodCallMessage(
                'com.lge.car.micom', '/Dtc', 'com.lge.car.micom.dtc', 'LgeDBus_CANTPSendMsg')
            m.append(self.dbus.ByteArray(frame))
            m.set_no_reply(True)
            self.bus.send_message(m)
            self.bus.flush()
            self.last_cantp_ts = time.time()
            self.last_cantp_bytes[opcode] = frame
            return True
        except Exception:
            log('CANTP 0x%02x failed: %s' % (opcode, sys.exc_info()[1]))
            return False

    def send_tbt_update(self, mtype, meters, bar_pct, road_u):
        mapped = MANEUVER_TO_DH.get(mtype)
        if mapped is None:
            log('ignoring unmapped maneuver type %s' % str(mtype))
            return
        tbt_type, tbt_dir = mapped
        d_val, b6, b7 = encode_dh_dist_0115(meters, bar_pct)
        f_0115 = struct.pack('>BHBHBB', tbt_type, 0, tbt_dir, d_val, b6, b7)

        # Verified from BIN/APPNAVI 0x082dec8b..0x082dee14:
        # 0x0123 Byte 3 = 0x40 forces Tollgate Fee mode (Bytes 4..5 = fee/10, Byte 6 = 0x01 KRW).
        # Normal TBT guidance MUST keep Byte 3=0x00, Bytes 4..5=0xFFFF, Byte 6=0x0F, Byte 7=bar_pct (1..100).
        b123 = max(1, min(100, int(bar_pct)))
        f_0123 = struct.pack('>BBBBHBB', 0x00, 0x00, 0x00, 0x00, 0xFFFF, 0x0F, b123)

        if not self.can_tx_allowed():
            return
        self.active_0115 = f_0115
        self.active_0123 = f_0123
        self.active_0115_ts = time.time()
        ok1 = self.send_can(0x0115, f_0115)
        ok2 = self.send_can(0x0123, f_0123)

        now = time.time()
        new_maneuver = (mtype != self.last_mtype_sent)
        self.last_mtype_sent = mtype
        if road_u != self.last_road_sent and (new_maneuver or (not road_u) or (now - self.last_road_ts >= 3.0)):
            if road_u:
                try:
                    u16 = road_u[:28].encode('utf-16-le') + '\x00\x00'
                    if self.send_cantp_049b(0xF0, u16):
                        self.last_road_sent = road_u
                        self.last_road_ts = now
                except Exception:
                    pass
            else:
                if self.send_cantp_049b(0xF0, '\x00\x00'):
                    self.last_road_sent = u''
                    self.last_road_ts = now

        self.tx_active = True
        if now - self.last_tx_log_ts >= 3.0:
            self.last_tx_log_ts = now
            log('HUD TX mtype=%d m=%d 0115=%s(%d) 0123=%s(%d)' % (
                mtype, meters, binascii.hexlify(f_0115), 1 if ok1 else 0,
                binascii.hexlify(f_0123), 1 if ok2 else 0))

    def send_clear(self, reason):
        if not self.tx_active:
            return
        log('HUD CLEAR (%s)' % reason)
        self.tx_active = False
        self.active_0115 = None
        self.active_0123 = None
        self.last_road_sent = u''
        self.last_road_ts = 0.0
        self.last_mtype_sent = -1
        self.last_can_bytes.clear()
        self.last_cantp_bytes.clear()
        if self.can_tx_allowed():
            self.send_can(0x0115, OFF_0115)
            self.send_can(0x0123, OFF_0123)
            self.send_cantp_049b(0xF0, '\x00\x00')
            self.send_cantp_049b(0xF4, '\x00\x00')

def main():
    try:
        os.nice(5)
    except Exception:
        pass
    log('starting aa-hud.py Phase-2 v7.5-beta (tx_enabled=%d)' % (0 if hud_disabled() else 1))
    tx = HudTransmitter()
    nav_stopped = False
    have_turn = False
    stopped_ts = 0.0
    cur_mtype = 36
    cur_road = u''
    init_meters = 0
    last_meters = -1
    pending_jump_m = -1
    pending_jump_cnt = 0
    last_event_ts = 0.0

    stdin_fd = sys.stdin.fileno()
    buf = ''
    try:
        while True:
            rlist = [stdin_fd]
            if tx.can is not None and tx.can.fd >= 0:
                rlist.append(tx.can.fd)
            try:
                r, _, _ = select.select(rlist, [], [], 1.0)
            except select.error:
                continue
            now = time.time()
            tx.poll_stock_navi()
            if tx.tx_active and last_event_ts > 0.0 and (now - last_event_ts >= 300.0):
                tx.send_clear('300s idle timeout')
                have_turn = False
                cur_mtype = 36
                cur_road = u''
                init_meters = 0
                last_meters = -1
                last_event_ts = 0.0
            if stdin_fd not in r:
                continue
            chunk = os.read(stdin_fd, 4096)
            if not chunk:
                break
            if not isinstance(chunk, str):
                chunk = chunk.decode('ascii', 'ignore')
            buf += chunk
            pending_tx = None
            while '\n' in buf:
                line, buf = buf.split('\n', 1)
                parts = line.strip().split()
                if not parts:
                    continue
                cmd = parts[0]
                try:
                    if cmd == 'reset':
                        pending_tx = None
                        tx.send_clear('session reset')
                        nav_stopped = False
                        have_turn = False
                        stopped_ts = 0.0
                        cur_mtype = 36
                        cur_road = u''
                        init_meters = 0
                        last_meters = -1
                        pending_jump_m = -1
                        pending_jump_cnt = 0
                        last_event_ts = 0.0
                        continue

                    if cmd == 'status' and len(parts) >= 2:
                        st = int(parts[1])
                        active = (st == 1 or st == 3)
                        nav_stopped = (not active)
                        log('status=%d active=%d' % (st, 1 if active else 0))
                        if not active:
                            pending_tx = None
                            tx.send_clear('status=%d' % st)
                            have_turn = False
                            stopped_ts = now
                            cur_mtype = 36
                            cur_road = u''
                            init_meters = 0
                            last_meters = -1
                            pending_jump_m = -1
                            pending_jump_cnt = 0
                        else:
                            if st == 3:
                                # Rerouting: clear stale maneuver & distance until fresh turn arrives
                                pending_tx = None
                                tx.send_clear('rerouting')
                                have_turn = False
                                cur_mtype = 36
                                cur_road = u''
                                init_meters = 0
                                last_meters = -1
                                pending_jump_m = -1
                                pending_jump_cnt = 0
                            last_event_ts = now

                    elif cmd == 'mturn' and len(parts) >= 7:
                        if nav_stopped:
                            # Allow recovery on a brand-new route turn >=2s after stop (apps that omit status=1)
                            if now - stopped_ts < 2.0:
                                continue
                            nav_stopped = False
                        mtype = int(parts[1])
                        road = unhex_utf8(parts[4])
                        cue = unhex_utf8(parts[5])
                        if not road:
                            road = cue
                        # CRITICAL (real-car TMAP fix): only reset distance baseline when maneuver type changes!
                        # TMAP alternates road/landmark names every 1-3s for the same turn; resetting on road change
                        # made the HUD countdown bar jump back to 100% continuously.
                        if (not have_turn) or (mtype != cur_mtype):
                            cur_mtype = mtype
                            init_meters = 0
                            last_meters = -1
                            pending_jump_m = -1
                            pending_jump_cnt = 0
                            log('mturn type=%d road_len=%d' % (mtype, len(road)))
                        cur_road = road
                        have_turn = True
                        last_event_ts = now

                    elif cmd == 'mdist' and len(parts) >= 8:
                        if nav_stopped or (not have_turn):
                            continue
                        meters = int(parts[1])
                        if meters < 0 or meters >= 0x80000000:
                            meters = 0
                        # Require 2 consecutive distance jumps (+120m/+50%) before resetting init_meters
                        # so 1-sample TMAP waypoint dips (e.g. 4600->1100->4400m) never snap bar to 100%!
                        if init_meters <= 0:
                            init_meters = meters
                            pending_jump_cnt = 0
                        elif last_meters >= 0 and meters > last_meters + max(120, int(last_meters * 0.5)):
                            if pending_jump_cnt >= 1 and abs(meters - pending_jump_m) <= max(250, int(meters * 0.35)):
                                init_meters = meters
                                pending_jump_cnt = 0
                            else:
                                pending_jump_m = meters
                                pending_jump_cnt = 1
                        else:
                            pending_jump_cnt = 0
                        pct = 0 if meters <= 0 else (int(100 * meters / init_meters) if init_meters > 0 else 100)
                        if pct > 100: pct = 100
                        if pct < 0: pct = 0
                        last_meters = meters
                        last_event_ts = now
                        pending_tx = (cur_mtype, meters, pct, cur_road)

                    elif cmd == 'lturn' and len(parts) >= 6:
                        if nav_stopped:
                            if now - stopped_ts < 2.0:
                                continue
                            nav_stopped = False
                        ev = int(parts[1])
                        side = int(parts[2])
                        road = unhex_utf8(parts[5])
                        mtype = legacy_to_mtype(ev, side)
                        if (not have_turn) or (mtype != cur_mtype):
                            cur_mtype = mtype
                            init_meters = 0
                            last_meters = -1
                            pending_jump_m = -1
                            pending_jump_cnt = 0
                            log('lturn ev=%d side=%d -> mtype=%d road_len=%d' % (ev, side, mtype, len(road)))
                        cur_road = road
                        have_turn = True
                        last_event_ts = now

                    elif cmd == 'ldist' and len(parts) >= 5:
                        if nav_stopped or (not have_turn):
                            continue
                        meters = int(parts[1])
                        if meters < 0 or meters >= 0x80000000:
                            meters = 0
                        if init_meters <= 0:
                            init_meters = meters
                            pending_jump_cnt = 0
                        elif last_meters >= 0 and meters > last_meters + max(120, int(last_meters * 0.5)):
                            if pending_jump_cnt >= 1 and abs(meters - pending_jump_m) <= max(250, int(meters * 0.35)):
                                init_meters = meters
                                pending_jump_cnt = 0
                            else:
                                pending_jump_m = meters
                                pending_jump_cnt = 1
                        else:
                            pending_jump_cnt = 0
                        pct = 0 if meters <= 0 else (int(100 * meters / init_meters) if init_meters > 0 else 100)
                        if pct > 100: pct = 100
                        if pct < 0: pct = 0
                        last_meters = meters
                        last_event_ts = now
                        pending_tx = (cur_mtype, meters, pct, cur_road)
                except Exception:
                    continue
            # Coalesce queued burst distances (e.g. after a stall) and emit only the newest state
            if pending_tx is not None:
                tx.send_tbt_update(pending_tx[0], pending_tx[1], pending_tx[2], pending_tx[3])
    finally:
        tx.send_clear('exit')
        if tx.can is not None:
            tx.can.close()
        log('exit')

if __name__ == '__main__':
    main()
