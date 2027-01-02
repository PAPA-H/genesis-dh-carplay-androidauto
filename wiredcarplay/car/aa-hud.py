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
# - STOCK NAVI NEVER OWNS THE HUD while this helper runs (R1.4.18): every stock turn frame is answered at once with the
#   phone's arrow, or with the stock "no route" frames when the phone is not guiding. AppNavi keeps running (smart cruise
#   map data is not touched). An (empty) file enable-stock-navi-hud brings the old behaviour back: yield 180s.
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
# Cluster iPod media (CAN 0x0114 HU_OpState=0x61 + 0x048F) is OPT-IN ONLY:
# On stock 2014 DH UI, stock Bluetooth/FM/AUX already owns CAN 0x0114; injecting 0x61 causes the HUD
# to repeatedly alternate between the Bluetooth and iPod source icons. Enable only via enable-cluster-media.
ENABLE_CLUSTER_MEDIA = (os.environ.get('AAHU_CLUSTER_MEDIA', '0') == '1')

# PERMANENT SAFETY DENYLIST (ADASIS v2 / NSCC Smart Cruise Control) - NEVER SEND!
FORBIDDEN_CAN_IDS = set([0x00CA, 0x00CB, 0x00CC, 0x00CD, 0x00CE, 0x0197, 0x01CA])
ALLOWED_CAN_IDS = set([0x0114, 0x0115, 0x0123, 0x0506])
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

# Genesis DH 7" cluster iPod media display constants (measured 440px = 220 units)
MAX_MEDIA_UTF16 = 31
MARQUEE_FIT_WIDTH = 214
MARQUEE_END_WIDTH = 186
MARQUEE_HOLD_START = 2.5
MARQUEE_STEP_S = 0.6
MARQUEE_HOLD_END = 2.0
CANTP_PACE_S = 0.26
F4_RECONFIRM_S = 1.5
F4_KEEPALIVE_S = 15.0
MEDIA_PAUSE_CLEAR_S = 60.0
OEM_SEARCH_PAUSE_S = 20.0
INACTIVE_DEBOUNCE_S = 0.40
HUD_TX_0115_PATH = '/tmp/dh-hud-tx-0115'
HUD_PID_PATH = '/tmp/dh-hud-pid'
STOCK_NAMES_PACE_S = 2.0

def stock_navi_hud_allowed():
    for d in ('/rw_data/aahu/', '/rw_data/dhcp/', '/rw_data/dhwc/',
              '/navi/AA_INSTALL/', '/navi/CP_INSTALL/', '/navi/WC_INSTALL/'):
        if os.path.exists(d + 'enable-stock-navi-hud') or os.path.exists(d + 'enable-stock-navi-hud.txt'):
            return True
    return False

def stock_route_0506(data):
    # the idle frame has no distance and no time: FF FF FF <compass> FF FF xx xx
    return len(data) == 8 and not (data[0] == '\xff' and data[1] == '\xff' and data[4] == '\xff' and data[5] == '\xff')

def no_route_frames(idle_0115, compass):
    # exactly what AppNavi sends without a route, with its last compass direction
    f115 = idle_0115 or OFF_0115
    cb = compass if (1 <= compass <= 0x31) else 0xFF
    return ((0x0115, f115), (0x0123, OFF_0123), (0x0506, '\xff\xff\xff' + chr(cb) + '\xff\xff\x0f\x00'))

def hud_helper_alive():
    # asked by the icon filter of dh-ui.py: a running aa-hud.py answers the stock frames itself
    try:
        pid = int(open(HUD_PID_PATH).read().split()[0])
        return 'aa-hud' in open('/proc/%d/cmdline' % pid).read()
    except Exception:
        return False

def _hud_mono_time():
    try:
        f = open('/proc/uptime', 'r')
        try:
            return float(f.read().split()[0])
        finally:
            f.close()
    except Exception:
        return time.time()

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

def encode_dh_dist_0115(meters, bar_pct, bar_off=False):
    # Exact match to LIBIENGINE1.so + aa_hud_bridge.c:
    # - When bar_off=True (>300m turn arrow): bar nibble = 0xF (OFF), b6 = 0x1F (km) or 0x0F (m), b7 = 0xF0 | dec.
    # - When bar_off=False (<=300m close-range or special icon): ceiling bar_10 = (bar_pct + 9) // 10 in 1..10.
    if meters < 0:
        meters = 0
    if meters >= 100000:
        d_val = min(65534, int((meters + 500) // 1000))
        is_km = True
        dec = 0
    elif meters >= 1000:
        m2 = meters + 50
        if m2 >= 100000:
            d_val = min(65534, int((m2 + 500) // 1000))
            dec = 0
        else:
            d_val = int(m2 // 1000)
            dec = int((m2 // 100) % 10)
        is_km = True
    else:
        is_km = False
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
                is_km = True
            else:
                d_val = int(m2 // 100) * 100
    if bar_off:
        b6 = 0x1F if is_km else 0x0F
        b7 = 0xF0 | ((dec & 0x0F) if is_km else 0x00)
    else:
        bar_10 = int((int(bar_pct) + 9) // 10)
        if bar_10 < 1: bar_10 = 1
        if bar_10 > 10: bar_10 = 10
        b6 = 0x10 if is_km else 0x00
        b7 = ((bar_10 & 0x0F) << 4) | ((dec & 0x0F) if is_km else 0x00)
    return d_val, b6, b7

def sanitize_bmp_u16(u_str, max_units):
    # Ensure strictly BMP code units (no surrogates / supplementary >0xFFFF) so UTF-16LE never exceeds max_units*2 bytes
    if not u_str:
        return ''
    out = []
    for ch in u_str:
        cp = ord(ch)
        if cp <= 0xFFFF and not (0xD800 <= cp <= 0xDFFF):
            out.append(ch)
            if len(out) >= max_units:
                break
    return u''.join(out).encode('utf-16-le')

def encode_dh_506(dest_m, have_time, dest_sec, compass_byte):
    # Exact Genesis DH CAN 0x0506 (Destination Remaining Distance + Time + Compass)
    if dest_m < 0:
        dest_m = 0
    if dest_m >= 100000:
        val = min(65534, int((dest_m + 500) // 1000))
        b0 = 0x1F
    elif dest_m >= 1000:
        t = dest_m + 50
        if t >= 100000:
            val = min(65534, int(t // 1000))
            b0 = 0x1F
        else:
            val = int(t // 1000)
            dec = int((t // 100) % 10)
            b0 = 0x10 | (dec & 0x0F)
    else:
        b0 = 0x0F
        if dest_m >= 300:
            m = int((dest_m + 50) // 100) * 100
            if m >= 1000:
                val = 1
                b0 = 0x10
            else:
                val = m
        elif dest_m >= 10:
            val = int(dest_m // 10) * 10
        elif dest_m >= 1:
            val = 5 if dest_m <= 7 else 10
        else:
            val = 0
    if have_time and dest_sec >= 0:
        if dest_sec == 0:
            hrs, rem_m = 0, 0
        else:
            mins = int((dest_sec + 30) // 60)
            if mins == 0:
                mins = 1
            hrs = min(254, int(mins // 60))
            rem_m = int(mins % 60)
        b1, b2, b6 = hrs, rem_m, 0x06
    else:
        b1, b2, b6 = 0xFF, 0xFF, 0x0F
    cb = compass_byte if (1 <= compass_byte <= 0x31) else 0xFF
    return struct.pack('>BBBBHBB', b0, b1, b2, cb, val, b6, 0x00)

def encode_ipod_0114(valid_pos, pos_sec, track_num):
    # Exact Genesis DH CAN 0x0114 iPod (HU_OpState=0x61) + live play time
    if valid_pos:
        tn = track_num if (1 <= track_num <= 9999) else 1
        ps = max(0, int(pos_sec))
        sec = ps % 60
        mtot = ps // 60
        mins = mtot % 60
        hrs = min(62, mtot // 60)
        lo32 = ((sec & 0x3F) << 26) | ((mins & 0x3F) << 19) | ((hrs & 0x3F) << 13) | 0x1FFF
        return struct.pack('>BBHI', 0x61, 0xFF, tn, lo32)
    return struct.pack('>BBHI', 0x61, 0xFF, 0xFFFF, 0xFFFFE00F)

try:
    _HAS_EUC_KR = (len(u'\uac00'.encode('euc_kr')) == 2)
except Exception:
    _HAS_EUC_KR = False

def is_cluster_printable_cp(cp):
    if 0x21 <= cp <= 0x7E: return True
    if 0x00A1 <= cp <= 0x02FF: return True
    if 0x2010 <= cp <= 0x26FF: return True
    if 0x3001 <= cp <= 0x303F and cp not in (0x3005, 0x3006, 0x3007): return True
    if 0x3131 <= cp <= 0x318E: return True
    if 0xAC00 <= cp <= 0xD7A3:
        if not _HAS_EUC_KR:
            return True
        try:
            # Python's euc_kr encodes non-KS X 1001 Hangul as 8-byte A4D4 Jamo filler;
            # ONLY the exact 2,350 precomposed KS X 1001 syllables encode to 2 bytes!
            return len(unichr(cp).encode('euc_kr')) == 2
        except UnicodeEncodeError:
            return False
    return False

def normalize_cluster_field(u_str):
    # Normalize smart punctuation/fullwidth; reject field if any unsupported glyph (emoji/CJK/JP) is present
    if not u_str:
        return None
    out = []
    has_vis = False
    for ch in u_str:
        cp = ord(ch)
        if cp > 0xFFFF:
            return None
        if cp in (0x2018, 0x2019): cp = 0x27
        elif cp in (0x201C, 0x201D): cp = 0x22
        elif cp in (0x2013, 0x2014): cp = 0x2D
        elif cp == 0x3000: cp = 0x20
        elif 0xFF01 <= cp <= 0xFF5E: cp = cp - 0xFEE0
        if cp == 0x20:
            out.append(u' ')
        elif is_cluster_printable_cp(cp):
            has_vis = True
            out.append(unichr(cp))
        else:
            return None
    if not has_vis:
        return None
    return u''.join(out).strip()

def cp_vis_width(ch):
    cp = ord(ch)
    if cp >= 0x3000: return 14
    if cp >= 0x0080: return 11
    if ch in u"ilI!|.,:;'`": return 5
    if ch in u' ()[]-': return 6
    if ch in u'fjrt/\\"': return 8
    if ch in u'mw': return 13
    if ch in u'MW&%@': return 15
    if (0x41 <= cp <= 0x5A) or (0x30 <= cp <= 0x39): return 12
    return 9

def slice_vis_width(u_str, start):
    w = 0
    for ch in u_str[start:]:
        w += cp_vis_width(ch)
    return w

def format_media_display(song_u, artist_u):
    ns = normalize_cluster_field(song_u)
    na = normalize_cluster_field(artist_u)
    if ns and na:
        return (ns + u' - ' + na)[:128]
    if ns:
        return ns[:128]
    if na:
        return na[:128]
    if (song_u and song_u.strip()) or (artist_u and artist_u.strip()):
        if os.environ.get('AAHU_HUD_MODE') in ('cp', 'wc'):
            return u'CarPlay \ubbf8\ub514\uc5b4'
        return u'Android Auto \ubbf8\ub514\uc5b4'
    return u''

def hud_disabled():
    if not ENABLE_HUD_TX:
        return True
    hm = os.environ.get('AAHU_HUD_MODE')
    if hm == 'cp':
        return os.path.exists('/rw_data/dhcp/disable-hud') or os.path.exists('/navi/CP_INSTALL/disable-hud')
    if hm == 'wc':
        return os.path.exists('/rw_data/dhwc/disable-hud') or os.path.exists('/navi/WC_INSTALL/disable-hud')
    return os.path.exists('/rw_data/aahu/disable-hud') or os.path.exists('/navi/AA_INSTALL/disable-hud')

def cluster_media_disabled():
    if hud_disabled():
        return True
    hm = os.environ.get('AAHU_HUD_MODE')
    if hm == 'cp':
        if (os.path.exists('/rw_data/dhcp/disable-cluster-media') or
                os.path.exists('/navi/CP_INSTALL/disable-cluster-media')):
            return True
        if ENABLE_CLUSTER_MEDIA:
            return False
        return not (os.path.exists('/rw_data/dhcp/enable-cluster-media') or
                    os.path.exists('/navi/CP_INSTALL/enable-cluster-media'))
    if hm == 'wc':
        if (os.path.exists('/rw_data/dhwc/disable-cluster-media') or
                os.path.exists('/navi/WC_INSTALL/disable-cluster-media')):
            return True
        if ENABLE_CLUSTER_MEDIA:
            return False
        return not (os.path.exists('/rw_data/dhwc/enable-cluster-media') or
                    os.path.exists('/navi/WC_INSTALL/enable-cluster-media'))
    if (os.path.exists('/rw_data/aahu/disable-cluster-media') or
            os.path.exists('/navi/AA_INSTALL/disable-cluster-media')):
        return True
    if ENABLE_CLUSTER_MEDIA:
        return False
    return not (os.path.exists('/rw_data/aahu/enable-cluster-media') or
                os.path.exists('/navi/AA_INSTALL/enable-cluster-media'))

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
            # Filter RX strictly to standard data frames 0x0115 (TBT), 0x0123 (turn bar), 0x0506 (compass), 0x0114 (media source)
            flt = ctypes.create_string_buffer(struct.pack(
                '=IIIIIIII',
                0x0115, 0xC00007FF,
                0x0123, 0xC00007FF,
                0x0506, 0xC00007FF,
                0x0114, 0xC00007FF), 32)
            libc.setsockopt(sfd, SOL_CAN_RAW, CAN_RAW_FILTER, flt, 32)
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
        self.active_0506_params = None
        self.oem_compass = 0xFF
        self.last_road_sent = u''
        self.last_road_ts = 0.0
        self.last_dest_sent = u''
        self.last_dest_ts = 0.0
        self.f4_reconfirm_pending = False
        self.search_restore_cantp = False
        self.last_mtype_sent = -1
        self.active_0115_ts = 0.0
        self.stock_navi_until = 0.0
        self.last_stock_active_ts = 0.0
        self.oem_search_until = 0.0
        self.oem_search_done = False
        self.search_restore_cantp = False
        self.idle_08_count = 0
        self.tx_active = False
        self.last_tx_log_ts = 0.0
        # Cluster iPod media (0x0114 + 0x048F) state & zero-flicker stock 0x0114 arbitration
        self.media_tx_active = False
        self.last_media_0114_ts = 0.0
        self.stock_0114_frame = None
        self.stock_0114_b0 = -1
        self.stock_0114_ts = 0.0
        self.media_yield_until = 0.0
        self.last_48f_frame = ''
        self._own_0115_ring = []
        self.stock_allowed = stock_navi_hud_allowed()
        self.idle_0115 = None
        self.stock_beaten = 0
        self.stock_beaten_ts = 0.0
        self.stock_names_dirty = False
        self.stock_names_ts = 0.0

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

    def _navi_yielded(self, now=None):
        if now is None:
            now = time.time()
        return (now < self.stock_navi_until) or (now < self.oem_search_until)

    def _record_own_0115(self, data8):
        # Record our own 0x0115 TX (monotonic uptime + hex) in-place BEFORE send_frame so
        # dh-ui.py's read-only CAN 0x0115 OEM-route observer never mistakes our loopback TX for AppNavi.
        # Uses O_WRONLY|O_CREAT|O_TRUNC in-place (zero rename/unlink -> zero /tmp sticky-bit conflict).
        now_m = _hud_mono_time()
        hx = binascii.hexlify(data8)
        self._own_0115_ring.append((now_m, hx))
        if len(self._own_0115_ring) > 4:
            self._own_0115_ring = self._own_0115_ring[-4:]
        payload = ''.join(['%.3f %s\n' % (t, h) for (t, h) in self._own_0115_ring])
        fd = -1
        try:
            fd = os.open(HUD_TX_0115_PATH, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0x1b6)
            os.write(fd, payload)
        except Exception:
            pass
        finally:
            if fd >= 0:
                try:
                    os.close(fd)
                except Exception:
                    pass

    def poll_stock_navi(self):
        if self.can is None:
            return
        saw_idle_compass = False
        saw_idle_0506 = False
        restore_after_search = False
        stock_route = False
        for _ in range(32):
            fr = self.can.recv_frame()
            if fr is None:
                break
            cid, dlc, data = fr
            now = time.time()
            if cid == 0x0506 and dlc >= 4:
                cb = ord(data[3])
                if 1 <= cb <= 0x31:
                    self.oem_compass = cb
                if dlc == 8 and ord(data[0]) == 0xFF and ord(data[1]) == 0xFF and ord(data[4]) == 0xFF and ord(data[5]) == 0xFF:
                    saw_idle_0506 = True
                    self.last_can_bytes.pop(0x0506, None)
                elif dlc == 8 and not self.stock_allowed:
                    stock_route = True
                continue
            if cid == 0x0123:
                if dlc == 8 and data != OFF_0123 and not self.stock_allowed:
                    stock_route = True
                continue
            if cid == 0x0114 and dlc == 8:
                b0 = ord(data[0])
                if b0 != 0x61:
                    prev_b0 = self.stock_0114_b0
                    self.stock_0114_frame = data
                    self.stock_0114_b0 = b0
                    self.stock_0114_ts = now
                    if prev_b0 != b0:
                        log('stock 0x0114 observed b0=0x%02x raw=%s' % (b0, binascii.hexlify(data)))
                    # Zero-flicker guard: any non-idle stock 0x0114 source (BT/FM/AM/USB/AUX) owns the HUD
                    # media banner for the session until stock returns to idle (0x00), preventing 30s BT<->iPod loops!
                    if b0 != 0x00:
                        if self.media_tx_active or (self.media_yield_until <= 0.0):
                            log('stock 0x0114 active (b0=0x%02x): yielding cluster media until stock idle' % b0)
                        self.media_yield_until = 1e18
                        self.media_tx_active = False
                        self.last_can_bytes.pop(0x0114, None)
                        self.last_cantp_bytes.pop(('048f', 1), None)
                        self.last_48f_frame = ''
                    else:
                        self.media_yield_until = 0.0
                continue
            if cid == 0x0115 and dlc >= 1:
                b0 = ord(data[0])
                if b0 not in (0x00, 0x08) and not self.stock_allowed:
                    stock_route = True
                    continue
                if b0 == 0x08:
                    saw_idle_compass = True
                    if dlc == 8:
                        self.idle_0115 = data
                    self.oem_search_done = False
                    if self.oem_search_until > 0.0:
                        log('stock AppNavi search ended (0x0115 b0=0x08): restoring AA HUD')
                        self.oem_search_until = 0.0
                        restore_after_search = True
                    # Always invalidate cached 0x0115/0x0123/0x0506 when stock sends idle 0x08 so next identical mdist re-asserts
                    self.last_can_bytes.pop(0x0115, None)
                    self.last_can_bytes.pop(0x0123, None)
                    self.last_can_bytes.pop(0x0506, None)
                    # Require >=3 consecutive idle 0x08 frames AND >=5s quiet before ending stock AppNavi holdoff
                    if self.stock_navi_until > 0.0 and (now - self.last_stock_active_ts >= 5.0):
                        self.idle_08_count += 1
                        if self.idle_08_count >= 3:
                            log('stock AppNavi ended (0x0115 b0=0x08 x3): resuming AA HUD')
                            self.stock_navi_until = 0.0
                            self.idle_08_count = 0
                elif b0 == 0x09:
                    self.idle_08_count = 0
                    if now < self.stock_navi_until:
                        # Already in full stock AppNavi route takeover: keep 180s yield alive
                        self.last_stock_active_ts = now
                        self.stock_navi_until = now + 180.0
                    elif not self.oem_search_done:
                        # Temporary OEM route search ("searching"): pause AA HUD for at most 20s, keep cached TBT
                        if self.oem_search_until <= 0.0:
                            log('stock AppNavi searching (0x0115 b0=0x09): pausing AA HUD up to 20s')
                            self.oem_search_until = now + OEM_SEARCH_PAUSE_S
                        self.last_can_bytes.pop(0x0115, None)
                        self.last_can_bytes.pop(0x0123, None)
                        self.last_can_bytes.pop(0x0506, None)
                        self.last_cantp_bytes.pop(('049b', 0xF0), None)
                        self.last_cantp_bytes.pop(('049b', 0xF4), None)
                    else:
                        # Past 20s search timeout: keep invalidating CAN cache so next identical mdist overwrites 0x09
                        self.last_can_bytes.pop(0x0115, None)
                        self.last_can_bytes.pop(0x0123, None)
                        self.last_can_bytes.pop(0x0506, None)
                else:
                    self.idle_08_count = 0
                    if b0 != 0x00:
                        self.oem_search_until = 0.0
                        self.oem_search_done = False
                        self.search_restore_cantp = False
                        if now >= self.stock_navi_until:
                            log('stock AppNavi active (0x0115 b0=0x%02x): yielding HUD for 180s' % b0)
                        self.last_stock_active_ts = now
                        self.stock_navi_until = now + 180.0
                        self.active_0115 = None
                        self.active_0123 = None
                        self.active_0506_params = None
                        self.last_can_bytes.pop(0x0115, None)
                        self.last_can_bytes.pop(0x0123, None)
                        self.last_can_bytes.pop(0x0506, None)
                        self.last_cantp_bytes.pop(('049b', 0xF0), None)
                        self.last_cantp_bytes.pop(('049b', 0xF4), None)
        if stock_route:
            self.beat_stock_navi()
        # Also release stock AppNavi holdoff if stock has been completely silent for >=15s (e.g. parked/cancelled)
        now_p = time.time()
        if self.stock_navi_until > 0.0 and self.last_stock_active_ts > 0.0 and (now_p - self.last_stock_active_ts >= 15.0):
            log('stock AppNavi quiet for 15s: resuming AA HUD')
            self.stock_navi_until = 0.0
            self.idle_08_count = 0
        if self.oem_search_until > 0.0 and now_p >= self.oem_search_until:
            log('stock AppNavi search 20s timeout: restoring AA HUD')
            self.oem_search_until = 0.0
            self.oem_search_done = True
            restore_after_search = True
        # Prevent AppNavi idle compass heading updates (0x0115 b0=0x08 or idle 0x0506) or search end from flickering AA HUD
        if (saw_idle_compass or saw_idle_0506 or restore_after_search) and self.tx_active and self.active_0115 and (now_p - self.active_0115_ts < 180.0) and (not self._navi_yielded(now_p)) and (not hud_disabled()):
            if saw_idle_compass or restore_after_search:
                self.last_can_bytes.pop(0x0115, None)
                self.send_can(0x0115, self.active_0115)
                if self.active_0123:
                    self.last_can_bytes.pop(0x0123, None)
                    self.send_can(0x0123, self.active_0123)
            if self.active_0506_params is not None:
                dm, ht, ds = self.active_0506_params
                f506_live = encode_dh_506(dm, ht, ds, self.oem_compass)
                self.last_can_bytes.pop(0x0506, None)
                self.send_can(0x0506, f506_live)
            if restore_after_search:
                self.search_restore_cantp = True

    def beat_stock_navi(self):
        # AppNavi has just drawn its own route. It sends a frame only when something changes, so the last writer wins.
        if hud_disabled():
            return
        now = time.time()
        for cid in (0x0115, 0x0123, 0x0506):
            self.last_can_bytes.pop(cid, None)
        phone = self.tx_active and self.active_0115 is not None
        if phone:
            self.send_can(0x0115, self.active_0115)
            if self.active_0123:
                self.send_can(0x0123, self.active_0123)
            if self.active_0506_params is not None:
                dm, ht, ds = self.active_0506_params
                self.send_can(0x0506, encode_dh_506(dm, ht, ds, self.oem_compass))
            else:
                self.send_can(*no_route_frames(None, self.oem_compass)[2])
        else:
            for cid, data in no_route_frames(self.idle_0115, self.oem_compass):
                self.send_can(cid, data)
        self.stock_names_dirty = True
        self.stock_beaten += 1
        if now - self.stock_beaten_ts >= 30.0 or now < self.stock_beaten_ts:
            log('stock navi route kept off the HUD (%s shown, %d times so far)' % (
                phone and 'phone route' or 'no route', self.stock_beaten))
            self.stock_beaten_ts = now

    def can_tx_allowed(self):
        if hud_disabled():
            return False
        self.poll_stock_navi()
        return not self._navi_yielded()

    def send_can(self, can_id, data8, ignore_navi_yield=False, allow_clear_disabled=False):
        if (self.can is None) or ((not allow_clear_disabled) and hud_disabled()):
            return False
        if (not ignore_navi_yield) and self._navi_yielded():
            return False
        if (can_id not in ALLOWED_CAN_IDS) or (can_id in FORBIDDEN_CAN_IDS):
            log('BLOCKED disallowed CAN ID 0x%03x' % can_id)
            return False
        if len(data8) != 8:
            return False
        if self.last_can_bytes.get(can_id) == data8:
            return True
        if can_id == 0x0115:
            self._record_own_0115(data8)
        ok = self.can.send_frame(can_id, data8)
        if ok:
            self.last_can_bytes[can_id] = data8
        else:
            log('can0 TX 0x%03x failed' % can_id)
        return ok

    def _send_cantp_raw(self, frame, cache_key, force=False, check_navi_yield=True, check_media_yield=False, allow_clear_disabled=False):
        if (self.bus is None) or (self.can is None):
            return False
        if (not allow_clear_disabled) and hud_disabled():
            return False
        if check_navi_yield and self._navi_yielded():
            return False
        if check_media_yield and (time.time() < self.media_yield_until):
            return False
        if (not force) and self.last_cantp_bytes.get(cache_key) == frame:
            return True
        now = time.time()
        wait = CANTP_PACE_S - (now - self.last_cantp_ts)
        if 0.0 < wait <= CANTP_PACE_S:
            time.sleep(wait)
        # Re-check kill-switch & stock arbitration right before TX (after pace sleep!)
        self.poll_stock_navi()
        if (not allow_clear_disabled) and hud_disabled():
            return False
        if check_navi_yield and self._navi_yielded():
            return False
        if check_media_yield and (time.time() < self.media_yield_until):
            return False
        try:
            m = self.dbus.lowlevel.MethodCallMessage(
                'com.lge.car.micom', '/Dtc', 'com.lge.car.micom.dtc', 'LgeDBus_CANTPSendMsg')
            m.append(self.dbus.ByteArray(frame))
            m.set_no_reply(True)
            self.bus.send_message(m)
            self.bus.flush()
            self.last_cantp_ts = time.time()
            self.last_cantp_bytes[cache_key] = frame
            return True
        except Exception:
            log('CANTP key=%s failed: %s' % (str(cache_key), sys.exc_info()[1]))
            return False

    def send_cantp_049b(self, opcode, body_bytes, force=False):
        if opcode not in ALLOWED_CANTP_OPCODES:
            log('BLOCKED disallowed CANTP opcode 0x%02x' % opcode)
            return False
        payload = chr(opcode) + body_bytes
        if len(payload) > 250:
            payload = payload[:250]
        frame = '\x04\x9b' + chr(len(payload)) + payload
        return self._send_cantp_raw(frame, ('049b', opcode), force=force, check_navi_yield=True)

    def send_cantp_048f(self, u16_bytes, force=False, is_clear=False):
        if (not is_clear) and (cluster_media_disabled() or (time.time() < self.media_yield_until)):
            return False
        if not u16_bytes:
            frame = '\x04\x8f\x03\x01\x00\x00'
        else:
            if len(u16_bytes) > MAX_MEDIA_UTF16 * 2:
                u16_bytes = u16_bytes[:MAX_MEDIA_UTF16 * 2]
            frame = '\x04\x8f' + chr(1 + len(u16_bytes)) + '\x01' + u16_bytes
        if (not force) and frame == self.last_48f_frame:
            return True
        ok = self._send_cantp_raw(
            frame, ('048f', 1), force=force, check_navi_yield=False,
            check_media_yield=(not is_clear), allow_clear_disabled=is_clear)
        if ok:
            self.last_48f_frame = frame
        return ok

    def send_tbt_update(self, mtype, meters, bar_pct, road_u, dest_u=u'', dest_m=-1, dest_sec=-1):
        mapped = MANEUVER_TO_DH.get(mtype)
        if mapped is None:
            log('ignoring unmapped maneuver type %s' % str(mtype))
            return
        tbt_type, tbt_dir = mapped
        # Stock-exact 300m close-range countdown bar for 0x0D turn arrows (no bar beyond 300m -> zero jump at 310->300m!)
        if tbt_type == 0x0D:
            if 0 <= meters <= 300:
                eff_pct = max(1, min(100, int((meters * 100) // 300)))
                d_val, b6, b7 = encode_dh_dist_0115(meters, eff_pct, bar_off=False)
                b123 = eff_pct
            else:
                d_val, b6, b7 = encode_dh_dist_0115(meters, 100, bar_off=True)
                b123 = 0xFF
        else:
            eff_pct = max(1, min(100, int(bar_pct)))
            d_val, b6, b7 = encode_dh_dist_0115(meters, eff_pct, bar_off=False)
            b123 = eff_pct
        f_0115 = struct.pack('>BHBHBB', tbt_type, 0, tbt_dir, d_val, b6, b7)

        # Verified from BIN/APPNAVI 0x082dec8b..0x082dee14:
        # 0x0123 Byte 3 = 0x40 forces Tollgate Fee mode (Bytes 4..5 = fee/10, Byte 6 = 0x01 KRW).
        # Normal TBT guidance MUST keep Byte 3=0x00, Bytes 4..5=0xFFFF, Byte 6=0x0F, Byte 7=b123 (1..100 or 0xFF).
        f_0123 = struct.pack('>BBBBHBB', 0x00, 0x00, 0x00, 0x00, 0xFFFF, 0x0F, b123)

        if hud_disabled():
            return
        self.poll_stock_navi()
        now = time.time()
        if now < self.stock_navi_until:
            return
        self.active_0115 = f_0115
        self.active_0123 = f_0123
        self.active_0115_ts = now
        if dest_m >= 0 or dest_sec >= 0:
            eff_dm = dest_m if dest_m >= 0 else 0
            have_t = (dest_sec >= 0)
            eff_ds = dest_sec if have_t else 0
            self.active_0506_params = (eff_dm, have_t, eff_ds)
        if now < self.oem_search_until:
            # Paused for OEM 0x09 route search: cache latest guidance so search end/timeout restores fresh state
            self.last_mtype_sent = mtype
            self.last_road_sent = road_u
            if dest_u:
                self.last_dest_sent = dest_u
            self.tx_active = True
            return

        ok1 = self.send_can(0x0115, f_0115)
        ok2 = self.send_can(0x0123, f_0123)

        if dest_m >= 0 or dest_sec >= 0:
            eff_dm, have_t, eff_ds = self.active_0506_params
            f_0506 = encode_dh_506(eff_dm, have_t, eff_ds, self.oem_compass)
            self.send_can(0x0506, f_0506)
        new_maneuver = (mtype != self.last_mtype_sent)
        self.last_mtype_sent = mtype
        road_changed = False
        if road_u != self.last_road_sent and (new_maneuver or (not road_u) or (now - self.last_road_ts >= 3.0)):
            if road_u:
                try:
                    u16 = sanitize_bmp_u16(road_u, 28) + '\x00\x00'
                    if self.send_cantp_049b(0xF0, u16):
                        self.last_road_sent = road_u
                        self.last_road_ts = now
                        road_changed = True
                except Exception:
                    pass
            else:
                if self.send_cantp_049b(0xF0, '\x00\x00'):
                    self.last_road_sent = u''
                    self.last_road_ts = now

        # 0x49B F4 Destination Name (0xF4 0x00 + UTF-16LE max 31 BMP units; re-send after F0 change)
        if dest_u and (dest_u != self.last_dest_sent or road_changed):
            try:
                du16 = '\x00' + sanitize_bmp_u16(dest_u, 31)
                if len(du16) > 1 and self.send_cantp_049b(0xF4, du16, force=road_changed):
                    if dest_u != self.last_dest_sent:
                        self.f4_reconfirm_pending = True
                    self.last_dest_sent = dest_u
                    self.last_dest_ts = time.time()
            except Exception:
                pass

        self.tx_active = True
        if now - self.last_tx_log_ts >= 3.0:
            self.last_tx_log_ts = now
            log('HUD TX mtype=%d m=%d dm=%d ds=%d 0115=%s(%d) 0123=%s(%d)' % (
                mtype, meters, dest_m, dest_sec, binascii.hexlify(f_0115), 1 if ok1 else 0,
                binascii.hexlify(f_0123), 1 if ok2 else 0))

    def tick_stock_names(self, now):
        # road and destination names of the stock route (0x049B): replaced at most every 2 s
        if (not self.stock_names_dirty) or hud_disabled() or 0.0 <= now - self.stock_names_ts < STOCK_NAMES_PACE_S:
            return
        self.stock_names_dirty = False
        self.stock_names_ts = now
        if self.tx_active and self.active_0115 is not None:
            self.search_restore_cantp = True        # tick_f4_keepalive() sends both names of the phone again
            if not self.last_dest_sent:
                self.send_cantp_049b(0xF4, '\x00\x00', force=True)
        else:
            self.send_cantp_049b(0xF0, '\x00\x00', force=True)
            self.send_cantp_049b(0xF4, '\x00\x00', force=True)

    def tick_f4_keepalive(self, now):
        if (not self.tx_active) or hud_disabled() or self._navi_yielded(now):
            return
        if self.search_restore_cantp:
            self.search_restore_cantp = False
            if self.last_road_sent:
                try:
                    u16 = sanitize_bmp_u16(self.last_road_sent, 28) + '\x00\x00'
                    self.send_cantp_049b(0xF0, u16, force=True)
                except Exception:
                    pass
            else:
                self.send_cantp_049b(0xF0, '\x00\x00', force=True)
            if self.last_dest_sent:
                try:
                    du16 = '\x00' + sanitize_bmp_u16(self.last_dest_sent, 31)
                    if len(du16) > 1 and self.send_cantp_049b(0xF4, du16, force=True):
                        self.last_dest_ts = time.time()
                except Exception:
                    pass
            return
        if (not self.last_dest_sent) or self.last_dest_ts <= 0.0:
            return
        dt = now - self.last_dest_ts
        if self.f4_reconfirm_pending and dt >= F4_RECONFIRM_S:
            self.f4_reconfirm_pending = False
            try:
                du16 = '\x00' + sanitize_bmp_u16(self.last_dest_sent, 31)
                if len(du16) > 1 and self.send_cantp_049b(0xF4, du16, force=True):
                    self.last_dest_ts = time.time()
            except Exception:
                pass
        elif dt >= F4_KEEPALIVE_S:
            try:
                du16 = '\x00' + sanitize_bmp_u16(self.last_dest_sent, 31)
                if len(du16) > 1 and self.send_cantp_049b(0xF4, du16, force=True):
                    self.last_dest_ts = time.time()
            except Exception:
                pass

    def _stock_media_blocks_takeover(self, now):
        # Never overwrite an active non-iPod stock 0x0114 source (BT/Radio/DMB/USB/CD/AUX)
        if now < self.media_yield_until:
            return True
        if self.stock_0114_b0 > 0:
            return True
        return False

    def send_media_update(self, valid_pos, pos_sec, track_num, disp_slice_u, force_title=False):
        if cluster_media_disabled():
            if self.media_tx_active:
                self.send_media_clear('kill-switch')
            return
        self.poll_stock_navi()
        now = time.time()
        if self._stock_media_blocks_takeover(now):
            return
        f114 = encode_ipod_0114(valid_pos, pos_sec, track_num)
        if self.send_can(0x0114, f114, ignore_navi_yield=True):
            self.media_tx_active = True
            self.last_media_0114_ts = now
        if disp_slice_u:
            try:
                u16 = sanitize_bmp_u16(disp_slice_u, MAX_MEDIA_UTF16)
                if u16:
                    self.send_cantp_048f(u16, force=force_title)
            except Exception:
                pass

    def send_media_clear(self, reason):
        if not self.media_tx_active:
            return
        log('CLUSTER MEDIA CLEAR (%s)' % reason)
        self.media_tx_active = False
        self.last_can_bytes.pop(0x0114, None)
        self.last_cantp_bytes.pop(('048f', 1), None)
        self.last_48f_frame = ''
        # Always allow clearing our own 0x048F & restoring stock 0x0114 even if kill-switch was just toggled
        self.send_cantp_048f('', force=True, is_clear=True)
        if self.stock_0114_frame is not None and len(self.stock_0114_frame) == 8:
            self.send_can(0x0114, self.stock_0114_frame, ignore_navi_yield=True, allow_clear_disabled=True)

    def send_clear(self, reason):
        if not self.tx_active:
            return
        log('HUD CLEAR (%s)' % reason)
        self.tx_active = False
        self.active_0115 = None
        self.active_0123 = None
        self.active_0506_params = None
        self.last_road_sent = u''
        self.last_road_ts = 0.0
        self.last_dest_sent = u''
        self.last_dest_ts = 0.0
        self.f4_reconfirm_pending = False
        self.search_restore_cantp = False
        self.last_mtype_sent = -1
        self.last_can_bytes.pop(0x0115, None)
        self.last_can_bytes.pop(0x0123, None)
        self.last_can_bytes.pop(0x0506, None)
        self.last_cantp_bytes.pop(('049b', 0xF0), None)
        self.last_cantp_bytes.pop(('049b', 0xF4), None)
        if self.can_tx_allowed():
            for cid, data in no_route_frames(self.idle_0115, self.oem_compass):
                self.send_can(cid, data)
            self.send_cantp_049b(0xF0, '\x00\x00', force=True)
            self.send_cantp_049b(0xF4, '\x00\x00', force=True)

def reset_dist_state(st):
    st['init_m'] = 0
    st['last_m'] = -1
    st['prev_m'] = -1
    st['pending_base'] = -1
    st['pending_m'] = -1
    st['pending_cnt'] = 0

def update_dist_baseline(st, meters):
    # Preserve pre-jump reference through confirmation so BOTH 1-sample dips
    # (4600->4500->1100->4400->4350) AND real new-turn resets (200->20->1000->990->500) work!
    if st['init_m'] <= 0:
        st['init_m'] = meters
        st['pending_cnt'] = 0
    elif st['pending_cnt'] >= 1:
        thr = st['pending_base'] + max(120, int(st['pending_base'] * 0.5))
        if meters > thr and meters <= st['pending_m'] + max(250, int(st['pending_m'] * 0.35)):
            st['init_m'] = max(st['pending_m'], meters)
        st['pending_cnt'] = 0
    elif st['last_m'] >= 0:
        ref = max(st['last_m'], st['prev_m']) if st['prev_m'] >= 0 else st['last_m']
        if meters > ref + max(120, int(ref * 0.5)):
            st['pending_base'] = ref
            st['pending_m'] = meters
            st['pending_cnt'] = 1
    pct = 0 if meters <= 0 else (int(100 * meters / st['init_m']) if st['init_m'] > 0 else 100)
    if pct > 100: pct = 100
    if pct < 0: pct = 0
    st['prev_m'] = st['last_m']
    st['last_m'] = meters
    return pct

def main():
    try:
        os.nice(5)
    except Exception:
        pass
    log('starting aa-hud.py R1.1.0 (tx=%d media=%d)' % (
        0 if hud_disabled() else 1, 0 if cluster_media_disabled() else 1))
    try:
        if not os.path.exists(HUD_PID_PATH):
            open(HUD_PID_PATH, 'a').close()
            os.chmod(HUD_PID_PATH, 0x1b6)
        fp = open(HUD_PID_PATH, 'w')
        fp.write('%d\n' % os.getpid())
        fp.close()
    except Exception:
        pass
    tx = HudTransmitter()
    nav_stopped = False
    have_turn = False
    stopped_ts = 0.0
    pending_clear_ts = 0.0
    pending_clear_reason = ''
    pending_turn = None
    cur_mtype = 36
    cur_road = u''
    cur_dest = u''
    cur_dest_m = -1
    cur_dest_sec = -1
    dist_st = {}
    reset_dist_state(dist_st)
    last_event_ts = 0.0

    # Cluster iPod media (0x0114 + 0x048F) state
    m_state = 1  # 1=STOPPED, 2=PLAYING, 3=PAUSED
    m_explicit_stop = False
    m_pos_sec = 0
    m_dur_sec = -1
    m_have_pos = False
    m_pos_ts = 0.0
    m_pause_ts = 0.0
    m_disp = u''
    m_hist = []
    m_track_num = 1
    m_src = u''
    m_pl = u''
    mq_need = False
    mq_off = 0
    mq_phase = 0  # 0=HOLD_START, 1=SCROLLING, 2=HOLD_END
    mq_ts = 0.0
    m_last_114_sec = -1

    stdin_fd = sys.stdin.fileno()
    buf = ''
    try:
        while True:
            rlist = [stdin_fd]
            if tx.can is not None and tx.can.fd >= 0:
                rlist.append(tx.can.fd)
            tout = 0.10 if pending_clear_ts > 0.0 else (0.25 if (m_state == 2 and m_disp) else 1.0)
            try:
                r, _, _ = select.select(rlist, [], [], tout)
            except select.error:
                continue
            now = time.time()
            tx.poll_stock_navi()
            tx.tick_stock_names(now)
            tx.tick_f4_keepalive(now)
            if tx.tx_active and last_event_ts > 0.0 and (now - last_event_ts >= 300.0):
                tx.send_clear('300s idle timeout')
                pending_clear_ts = 0.0
                pending_clear_reason = ''
                pending_turn = None
                have_turn = False
                cur_mtype = 36
                cur_road = u''
                cur_dest = u''
                cur_dest_m = -1
                cur_dest_sec = -1
                reset_dist_state(dist_st)
                last_event_ts = 0.0

            # Clear cluster media if PAUSED for >= 60s so cluster never stays stuck on iPod
            if tx.media_tx_active and m_state == 3 and m_pause_ts > 0.0 and (now - m_pause_ts >= MEDIA_PAUSE_CLEAR_S):
                tx.send_media_clear('60s pause timeout')
                m_last_114_sec = -1

            # Periodic 1s play-time tick + marquee scroll + post-arbitration title retry while PLAYING
            if m_state == 2 and m_disp and (not cluster_media_disabled()):
                eff_pos = m_pos_sec
                if m_have_pos and m_pos_ts > 0.0:
                    dt_p = int(now - m_pos_ts)
                    if dt_p > 0:
                        eff_pos = m_pos_sec + dt_p
                if m_dur_sec > 0 and eff_pos > m_dur_sec:
                    eff_pos = m_dur_sec
                need_114 = (m_have_pos and eff_pos != m_last_114_sec)
                need_title = (not tx.last_48f_frame)
                if mq_need:
                    wait_s = MARQUEE_HOLD_START if mq_phase == 0 else (MARQUEE_HOLD_END if mq_phase == 2 else MARQUEE_STEP_S)
                    if now - mq_ts >= wait_s:
                        if mq_phase == 2:
                            mq_off = 0
                            mq_phase = 0
                        else:
                            step = 1 if (mq_off < len(m_disp) and ord(m_disp[mq_off]) >= 0x80) else 2
                            mq_off = min(len(m_disp) - 1, mq_off + step)
                            if (slice_vis_width(m_disp, mq_off) <= MARQUEE_END_WIDTH and
                                (len(m_disp) - mq_off) <= MAX_MEDIA_UTF16) or (mq_off + 1 >= len(m_disp)):
                                mq_phase = 2
                            else:
                                mq_phase = 1
                        mq_ts = now
                        tx.send_media_update(m_have_pos, eff_pos, m_track_num, m_disp[mq_off:])
                        m_last_114_sec = eff_pos
                        need_114 = False
                        need_title = False
                if need_114 or need_title:
                    tx.send_media_update(m_have_pos, eff_pos, m_track_num, m_disp[mq_off:])
                    if m_have_pos:
                        m_last_114_sec = eff_pos

            # Process readable stdin BEFORE evaluating pending_clear_ts so a queued status=1 never loses a race
            if stdin_fd in r:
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
                            pending_clear_ts = 0.0
                            pending_clear_reason = ''
                            pending_turn = None
                            tx.send_clear('session reset')
                            tx.send_media_clear('session reset')
                            nav_stopped = False
                            have_turn = False
                            stopped_ts = 0.0
                            cur_mtype = 36
                            cur_road = u''
                            cur_dest = u''
                            cur_dest_m = -1
                            cur_dest_sec = -1
                            reset_dist_state(dist_st)
                            last_event_ts = 0.0
                            m_state = 1
                            m_explicit_stop = False
                            m_have_pos = False
                            m_pos_sec = 0
                            m_dur_sec = -1
                            m_pos_ts = 0.0
                            m_pause_ts = 0.0
                            m_disp = u''
                            m_hist = []
                            m_track_num = 1
                            m_src = u''
                            m_pl = u''
                            m_last_114_sec = -1
                            continue

                        if cmd == 'status' and len(parts) >= 2:
                            st = int(parts[1])
                            active = (st == 1 or st == 3)
                            nav_stopped = (not active)
                            log('status=%d active=%d' % (st, 1 if active else 0))
                            if not active:
                                pending_tx = None
                                stopped_ts = now
                                if st == 0 and tx.tx_active:
                                    # 400ms INACTIVE debounce: prevents HUD flicker on brief reroute dips
                                    if pending_clear_ts <= 0.0:
                                        pending_clear_ts = now + INACTIVE_DEBOUNCE_S
                                        pending_clear_reason = 'status=0'
                                        pending_turn = None
                                else:
                                    pending_clear_ts = 0.0
                                    pending_clear_reason = ''
                                    pending_turn = None
                                    tx.send_clear('status=%d' % st)
                                    have_turn = False
                                    cur_mtype = 36
                                    cur_road = u''
                                    cur_dest = u''
                                    cur_dest_m = -1
                                    cur_dest_sec = -1
                                    reset_dist_state(dist_st)
                            else:
                                pending_clear_ts = 0.0
                                pending_clear_reason = ''
                                if st == 3:
                                    # Rerouting: clear stale maneuver & distance until fresh turn arrives
                                    pending_tx = None
                                    pending_turn = None
                                    tx.send_clear('rerouting')
                                    have_turn = False
                                    cur_mtype = 36
                                    cur_road = u''
                                    cur_dest = u''
                                    cur_dest_m = -1
                                    cur_dest_sec = -1
                                    reset_dist_state(dist_st)
                                elif pending_turn is not None:
                                    pt_mtype, pt_road, pt_dest = pending_turn
                                    pending_turn = None
                                    if (not have_turn) or (pt_mtype != cur_mtype):
                                        cur_mtype = pt_mtype
                                        reset_dist_state(dist_st)
                                        log('applied buffered turn type=%d after debounce cancel' % pt_mtype)
                                    cur_road = pt_road
                                    if pt_dest:
                                        cur_dest = pt_dest
                                    have_turn = True
                                last_event_ts = now

                        elif cmd == 'mturn' and len(parts) >= 7:
                            mtype = int(parts[1])
                            road = unhex_utf8(parts[4])
                            cue = unhex_utf8(parts[5])
                            dest = unhex_utf8(parts[6])
                            if not road:
                                road = cue
                            if nav_stopped:
                                if pending_clear_ts > 0.0:
                                    # Buffer turn arriving during 400ms debounce so status=1 never pairs old arrow + new dist
                                    pending_turn = (mtype, road, dest)
                                    continue
                                # Allow recovery on a brand-new route turn >=2s after stop (apps that omit status=1)
                                if now - stopped_ts < 2.0:
                                    continue
                                nav_stopped = False
                            # CRITICAL (real-car TMAP fix): only reset distance baseline when maneuver type changes!
                            # TMAP alternates road/landmark names every 1-3s for the same turn; resetting on road change
                            # made the HUD countdown bar jump back to 100% continuously.
                            if (not have_turn) or (mtype != cur_mtype):
                                cur_mtype = mtype
                                reset_dist_state(dist_st)
                                log('mturn type=%d road_len=%d dest_len=%d' % (mtype, len(road), len(dest)))
                            cur_road = road
                            if dest:
                                cur_dest = dest
                            have_turn = True
                            last_event_ts = now

                        elif cmd == 'mdist' and len(parts) >= 8:
                            if nav_stopped or (not have_turn):
                                continue
                            meters = int(parts[1])
                            if meters < 0 or meters >= 0x80000000:
                                meters = 0
                            dm = int(parts[3])
                            ds = int(parts[4])
                            if 0 <= dm < 0x80000000:
                                cur_dest_m = dm
                            if 0 <= ds < 0x80000000:
                                cur_dest_sec = ds
                            eta_u = unhex_utf8(parts[7])
                            eff_dest = cur_dest if cur_dest else eta_u
                            pct = update_dist_baseline(dist_st, meters)
                            last_event_ts = now
                            pending_tx = (cur_mtype, meters, pct, cur_road, eff_dest, cur_dest_m, cur_dest_sec)

                        elif cmd == 'lturn' and len(parts) >= 6:
                            ev = int(parts[1])
                            side = int(parts[2])
                            road = unhex_utf8(parts[5])
                            mtype = legacy_to_mtype(ev, side)
                            if nav_stopped:
                                if pending_clear_ts > 0.0:
                                    pending_turn = (mtype, road, u'')
                                    continue
                                if now - stopped_ts < 2.0:
                                    continue
                                nav_stopped = False
                            if (not have_turn) or (mtype != cur_mtype):
                                cur_mtype = mtype
                                reset_dist_state(dist_st)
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
                            pct = update_dist_baseline(dist_st, meters)
                            last_event_ts = now
                            pending_tx = (cur_mtype, meters, pct, cur_road, cur_dest, cur_dest_m, cur_dest_sec)

                        elif cmd == 'mmeta' and len(parts) >= 5:
                            song_u = unhex_utf8(parts[1])
                            art_u = unhex_utf8(parts[2])
                            pl_u = unhex_utf8(parts[3])
                            dur_v = int(parts[4])
                            if dur_v >= 0:
                                m_dur_sec = dur_v
                            if pl_u and m_pl and pl_u != m_pl:
                                m_hist = []
                                m_track_num = 1
                            if pl_u:
                                m_pl = pl_u
                            # Ignore duration-only partial updates with empty song+artist so cached title is never wiped
                            if (not song_u) and (not art_u):
                                continue
                            m_explicit_stop = False
                            new_disp = format_media_display(song_u, art_u)
                            key = (song_u, art_u)
                            if key in m_hist:
                                m_track_num = m_hist.index(key) + 1
                            else:
                                if len(m_hist) >= 128:
                                    m_hist.pop(0)
                                m_hist.append(key)
                                m_track_num = len(m_hist)
                            if new_disp != m_disp:
                                m_disp = new_disp
                                mq_off = 0
                                mq_phase = 0
                                mq_ts = now
                                mq_need = bool(m_disp and (slice_vis_width(m_disp, 0) > MARQUEE_FIT_WIDTH or len(m_disp) > MAX_MEDIA_UTF16))
                                log('cluster media meta trk=%d len=%d scroll=%d' % (
                                    m_track_num, len(m_disp), 1 if mq_need else 0))
                                if m_state == 2 and m_disp:
                                    tx.send_media_update(m_have_pos, m_pos_sec, m_track_num, m_disp, force_title=True)
                                    m_last_114_sec = m_pos_sec

                        elif cmd == 'mstat' and len(parts) >= 4:
                            st_v = int(parts[1])
                            ps_v = int(parts[2])
                            src_u = unhex_utf8(parts[3])
                            if src_u and m_src and src_u != m_src:
                                m_hist = []
                                m_track_num = 1
                            if src_u:
                                m_src = src_u
                            prev_state = m_state
                            if st_v in (1, 2, 3):
                                m_state = st_v
                                if st_v == 1:
                                    m_explicit_stop = True
                                elif st_v == 2:
                                    m_explicit_stop = False
                            elif st_v < 0 and ps_v >= 0 and m_state == 1 and (not m_explicit_stop) and m_disp:
                                # Only infer PLAYING when status field was omitted (-1), NEVER on explicit state=0 or STOPPED
                                m_state = 2
                            # Freeze elapsed time across PAUSED so resuming without a fresh pos never counts paused duration
                            if prev_state == 2 and m_state == 3 and m_have_pos and m_pos_ts > 0.0:
                                dt_p = int(now - m_pos_ts)
                                if dt_p > 0:
                                    m_pos_sec += dt_p
                                    if m_dur_sec > 0 and m_pos_sec > m_dur_sec:
                                        m_pos_sec = m_dur_sec
                                m_pos_ts = now
                                m_pause_ts = now
                            elif m_state == 3 and m_pause_ts <= 0.0:
                                m_pause_ts = now
                            elif prev_state == 3 and m_state == 2:
                                m_pos_ts = now
                                m_pause_ts = 0.0
                            if ps_v >= 0:
                                # AA reports floor(t)+1 while PLAYING(2)
                                adj_p = (ps_v - 1) if (os.environ.get('AAHU_HUD_MODE') not in ('cp', 'wc') and m_state == 2 and ps_v > 0) else ps_v
                                m_pos_sec = adj_p
                                m_have_pos = True
                                m_pos_ts = now
                            elif m_state == 1:
                                m_have_pos = False
                                m_pos_sec = 0
                                m_pos_ts = 0.0
                                m_pause_ts = 0.0
                            if m_state == 1:
                                tx.send_media_clear('mstat=STOPPED')
                                m_last_114_sec = -1
                            elif m_state == 2 and m_disp:
                                tx.send_media_update(m_have_pos, m_pos_sec, m_track_num, m_disp[mq_off:])
                                m_last_114_sec = m_pos_sec
                            elif m_state == 3 and m_disp and tx.media_tx_active:
                                tx.send_media_update(m_have_pos, m_pos_sec, m_track_num, u'')
                                m_last_114_sec = m_pos_sec
                    except Exception:
                        continue
                # Coalesce queued burst distances (e.g. after a stall) and emit only the newest state
                if pending_tx is not None:
                    tx.send_tbt_update(
                        pending_tx[0], pending_tx[1], pending_tx[2], pending_tx[3],
                        pending_tx[4], pending_tx[5], pending_tx[6])

            if pending_clear_ts > 0.0 and time.time() >= pending_clear_ts:
                pending_clear_ts = 0.0
                pending_turn = None
                tx.send_clear(pending_clear_reason or 'status=0')
                pending_clear_reason = ''
                have_turn = False
                cur_mtype = 36
                cur_road = u''
                cur_dest = u''
                cur_dest_m = -1
                cur_dest_sec = -1
                reset_dist_state(dist_st)
    finally:
        tx.send_clear('exit')
        tx.send_media_clear('exit')
        if tx.can is not None:
            tx.can.close()
        log('exit')

if __name__ == '__main__':
    main()
