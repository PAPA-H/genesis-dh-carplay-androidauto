#define _GNU_SOURCE
#include "wc_iap2.h"
#include "wc_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

#define IAP2_CTRL_SYN 0x80
#define IAP2_CTRL_ACK 0x40
#define IAP2_CTRL_EAK 0x20
#define IAP2_CTRL_RST 0x10

/* Exact cp_to_aa_man[54] mapping from dhcp.c:2504 (Korea right-hand traffic) */
#define MAN_NONE 255
static const uint8_t cp_to_aa_man[54] = {
    MAN_NONE, 7, 8, 36, 11, 36, 45, 46, 24, 29,
    39, 36, 39,  3,  4, 37, 37, 37, 11, 34,
     7,  8, 23, 24, 41, 42, 11, 39,
    34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34,
     9, 10,  5,  6, MAN_NONE, 25, 26
};

uint8_t wc_iap2_cksum(const uint8_t *buf, size_t len)
{
    unsigned sum = 0;
    for (size_t i = 0; i < len; i++) sum += buf[i];
    return (uint8_t)((0 - sum) & 0xFF);
}

static void hex_encode_utf8(const uint8_t *in, size_t n, char *out, size_t out_sz)
{
    static const char hx[] = "0123456789abcdef";
    while (n > 0 && in[n - 1] == 0) n--;
    if (n == 0 || out_sz < 4) { snprintf(out, out_sz, "-"); return; }
    size_t max_in = (out_sz - 1) / 2;
    if (n > max_in) n = max_in;
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hx[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hx[in[i] & 0xF];
    }
    out[n * 2] = 0;
}

static void copy_utf8_str(const uint8_t *in, size_t n, char *out, size_t out_sz)
{
    while (n > 0 && in[n - 1] == 0) n--;
    if (n >= out_sz) n = out_sz - 1;
    if (n > 0) memcpy(out, in, n);
    out[n] = 0;
}

static void hud_state_reset(wc_iap2_t *st)
{
    st->rg_state = -1;
    st->cur_man_idx = -1;
    st->dist_m = -1;
    st->dest_m = -1;
    st->dest_sec = -1;
    strcpy(st->dest_hex, "-");
    strcpy(st->eta_hex, "-");
    for (int i = 0; i < IAP2_MAX_MANEUVERS; i++) {
        st->mans[i].valid = 0;
        st->mans[i].cp_type = -1;
        strcpy(st->mans[i].road_hex, "-");
        strcpy(st->mans[i].cue_hex, "-");
    }
}

static void media_state_reset(wc_iap2_t *st)
{
    strcpy(st->np_title_hex, "-");
    strcpy(st->np_artist_hex, "-");
    strcpy(st->np_album_hex, "-");
    strcpy(st->np_playlist_hex, "-");
    strcpy(st->np_app_hex, "-");
    st->np_dur_sec = -1;
    st->np_elapsed_sec = -1;
    st->np_status = 1;
    st->ml_uid[0] = 0;
    st->ml_name[0] = 0;
    st->ml_track_count = 0;
}

void wc_iap2_init(wc_iap2_t *st, wc_mfi_t *mfi, wc_iap2_tx_fn tx_fn, void *tx_ctx,
                  wc_hud_emit_fn hud_fn, void *hud_ctx)
{
    memset(st, 0, sizeof *st);
    st->tx_seq = 1;
    st->ctrl_sess_id = 1;
    st->airplay_port = 7000;
    st->usb_mux_if = 1;
    st->mfi = mfi;
    st->tx_fn = tx_fn;
    st->tx_ctx = tx_ctx;
    st->hud_fn = hud_fn;
    st->hud_ctx = hud_ctx;
    snprintf(st->playlist_path, sizeof st->playlist_path, "/tmp/dhwc-playlist.txt");
    st->rg_src_ok = -1;
    hud_state_reset(st);
    media_state_reset(st);
}

void wc_iap2_set_wired_endpoint(wc_iap2_t *st, const uint8_t local_ip6[16], uint16_t airplay_port, uint8_t mux_if)
{
    if (!st) return;
    if (local_ip6) {
        if (!inet_ntop(AF_INET6, local_ip6, st->wired_ip6, sizeof st->wired_ip6)) {
            st->wired_ip6[0] = 0;
        }
    }
    if (airplay_port > 0) st->airplay_port = airplay_port;
    st->usb_mux_if = mux_if;
}

void wc_iap2_set_wired_identity(wc_iap2_t *st, const char *dev_id, const uint8_t pk[32], const char *srcvers)
{
    if (!st || !dev_id || !pk || !srcvers) return;
    snprintf(st->acc_id, sizeof st->acc_id, "%s", dev_id);
    for (int i = 0; i < 32; i++) snprintf(st->acc_pk_hex + 2 * i, 3, "%02x", pk[i]);
    snprintf(st->acc_srcvers, sizeof st->acc_srcvers, "%s", srcvers);
}

int wc_iap2_cp_resend_due(uint64_t now_ms, uint64_t sent_ms, uint64_t link_open_ms, int resent, int syn_seen)
{
    if (resent || syn_seen || sent_ms == 0 || link_open_ms == 0) return 0;
    if (link_open_ms > sent_ms) return now_ms >= link_open_ms + 2000ULL;
    return now_ms >= sent_ms + 10000ULL;
}

static size_t put_tlv(uint8_t *dst, size_t cap, uint16_t pid, const void *val, size_t vlen)
{
    if (4 + vlen > cap) return 0;
    wr_be16(dst, (uint16_t)(4 + vlen));
    wr_be16(dst + 2, pid);
    if (vlen) memcpy(dst + 4, val, vlen);
    return 4 + vlen;
}

static int send_link_pkt(wc_iap2_t *st, uint8_t ctrl, uint8_t sess_id, const uint8_t *payload, size_t plen)
{
    if (!st->tx_fn) return 0;
    size_t total = 9 + (plen ? (plen + 1) : 0);
    if (total > MAX_USB_BULK) return -1;
    uint8_t *pkt = malloc(total);
    if (!pkt) return -1;
    pkt[0] = 0xFF;
    pkt[1] = 0x5A;
    wr_be16(pkt + 2, (uint16_t)total);
    pkt[4] = ctrl;
    pkt[5] = (ctrl & IAP2_CTRL_SYN) ? st->tx_seq : ((plen > 0) ? ++st->tx_seq : st->tx_seq);
    pkt[6] = st->rx_ack;
    pkt[7] = sess_id;
    pkt[8] = wc_iap2_cksum(pkt, 8);
    if (plen > 0) {
        memcpy(pkt + 9, payload, plen);
        pkt[9 + plen] = wc_iap2_cksum(payload, plen);
    }
    int rc = st->tx_fn(st->tx_ctx, pkt, total);
    free(pkt);
    return rc;
}

static int send_ctrl_msg(wc_iap2_t *st, uint16_t mid, const uint8_t *tlvs, size_t tlv_len)
{
    size_t mlen = 6 + tlv_len;
    if (mlen > 4096) return -1;
    uint8_t *msg = malloc(mlen);
    if (!msg) return -1;
    msg[0] = 0x40;
    msg[1] = 0x40;
    wr_be16(msg + 2, (uint16_t)mlen);
    wr_be16(msg + 4, mid);
    if (tlv_len) memcpy(msg + 6, tlvs, tlv_len);
    int rc = send_link_pkt(st, IAP2_CTRL_ACK, st->ctrl_sess_id, msg, mlen);
    free(msg);
    return rc;
}

int wc_iap2_send_syn(wc_iap2_t *st)
{
    uint8_t syn[14] = {
        0x01,       /* Link version */
        0x05,       /* Max num outstanding packets */
        0x04, 0x00, /* Max received packet length = 1024 */
        0x03, 0xE8, /* Retransmission timeout = 1000ms */
        0x01, 0xF4, /* Cumulative ack timeout = 500ms */
        0x03,       /* Max retransmissions */
        0x03,       /* Max cumulative ack */
        0x01, 0x00, 0x01, /* Control Session: id=1, type=0 (Control), ver=1 */
        0x00
    };
    return send_link_pkt(st, IAP2_CTRL_SYN, 0, syn, 13);
}

static int send_ident_info(wc_iap2_t *st, int level)
{
    uint8_t tlvs[1536];
    size_t o = 0;
    const char *name  = "Genesis DH";
    const char *model = "DIS 2.0";
    const char *mfr   = "Hyundai";
    char ser[24];
    snprintf(ser, sizeof ser, "DH2015CARPLAY%02u", 1U + st->acc_gen);
    const char *fw    = "1.4.0";
    const char *hw    = "DH92";
    const char *lang  = "ko";
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0000, name,  strlen(name) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0001, model, strlen(model) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0002, mfr,   strlen(mfr) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0003, ser,   strlen(ser) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0004, fw,    strlen(fw) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0005, hw,    strlen(hw) + 1);

    if (level == 0) {
        /* Full: RouteGuidance (0x5200,0x5203) + NowPlaying (0x5000,0x5002) + CarPlayStart (0x4301/0x4300) */
        uint8_t sent_ids[10] = { 0x52, 0x00, 0x52, 0x03, 0x50, 0x00, 0x50, 0x02, 0x43, 0x01 };
        uint8_t recv_ids[8]  = { 0x52, 0x01, 0x52, 0x02, 0x50, 0x01, 0x43, 0x00 };
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0006, sent_ids, sizeof sent_ids);
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0007, recv_ids, sizeof recv_ids);
    } else if (level == 1) {
        /* Proven Trip-2 fallback: RouteGuidance + NowPlaying (without 0x4300/0x4301) */
        uint8_t sent_ids[8] = { 0x52, 0x00, 0x52, 0x03, 0x50, 0x00, 0x50, 0x02 };
        uint8_t recv_ids[6] = { 0x52, 0x01, 0x52, 0x02, 0x50, 0x01 };
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0006, sent_ids, sizeof sent_ids);
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0007, recv_ids, sizeof recv_ids);
    } else {
        /* Minimal fallback: empty message lists */
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0006, NULL, 0);
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0007, NULL, 0);
    }

    uint8_t pwr = 0;
    uint8_t cur0[2] = { 0x00, 0x00 };
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0008, &pwr, 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0009, cur0, 2);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x000C, lang, strlen(lang) + 1);
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x000D, lang, strlen(lang) + 1);

    /* USBHostTransportComponent (0x0010): ID=1, Name, SupportsiAP2(0x0002), InterfaceNum(0x0003=mux_if), SupportsCarPlay(0x0004) */
    uint8_t comp[64];
    size_t co = 0;
    uint8_t cid[2] = { 0x00, 0x01 };
    uint8_t ifn = st->usb_mux_if;
    const char *cname = "USB CarPlay";
    co += put_tlv(comp + co, sizeof(comp) - co, 0x0000, cid, 2);
    co += put_tlv(comp + co, sizeof(comp) - co, 0x0001, cname, strlen(cname) + 1);
    co += put_tlv(comp + co, sizeof(comp) - co, 0x0002, NULL, 0);
    if (level < 2) {
        co += put_tlv(comp + co, sizeof(comp) - co, 0x0003, &ifn, 1);
        co += put_tlv(comp + co, sizeof(comp) - co, 0x0004, NULL, 0);
    }
    o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x0010, comp, co);

    if (level < 2) {
        uint8_t rgc[128];
        size_t ro = 0;
        uint8_t rgid[2] = { 0x00, 0x01 };
        const char *rgname = "Genesis DH HUD";
        uint8_t max64[2] = { 0x00, 0x40 };
        uint8_t cap32[2] = { 0x00, 0x20 };
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0000, rgid, 2);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0001, rgname, strlen(rgname) + 1);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0002, max64, 2);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0003, max64, 2);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0004, max64, 2);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0005, max64, 2);
        ro += put_tlv(rgc + ro, sizeof(rgc) - ro, 0x0006, cap32, 2);
        o += put_tlv(tlvs + o, sizeof(tlvs) - o, 0x001E, rgc, ro);
    }

    wc_log("iAP2 -> sending IdentificationInformation (0x1D01 level=%d, %u bytes)", level, (unsigned)o);
    return send_ctrl_msg(st, 0x1D01, tlvs, o);
}

/* Same request as production head units: our display component, plus "send me the name of the navigation app" (1),
 * "whether it gives route guidance" (2) and "exit information" (3). Until R1.4.17 only the component was sent, and the
 * only answer ever seen in the car was an update without any content. */
static int send_rg_start(wc_iap2_t *st)
{
    uint8_t rg_tlv[32];
    uint8_t cid[2] = { 0x00, 0x01 };
    size_t ro = put_tlv(rg_tlv, sizeof rg_tlv, 0x0000, cid, 2);
    ro += put_tlv(rg_tlv + ro, sizeof(rg_tlv) - ro, 0x0001, NULL, 0);
    ro += put_tlv(rg_tlv + ro, sizeof(rg_tlv) - ro, 0x0002, NULL, 0);
    ro += put_tlv(rg_tlv + ro, sizeof(rg_tlv) - ro, 0x0003, NULL, 0);
    st->rgi_started = 1;
    st->rg_sub_cnt++;
    st->rg_sub_ms = wc_mono_ms();
    return send_ctrl_msg(st, 0x5200, rg_tlv, ro);
}

int wc_iap2_rg_tick(wc_iap2_t *st, uint64_t now_ms)
{
    /* seconds to wait after the n-th 0x5200: quick at the start, then slow for a route that begins later */
    static const uint16_t wait_s[] = { 3, 3, 5, 10, 20, 30, 60, 60 };
    if (!st->ident_ok || !st->link_up || !st->rgi_started || st->rg_data) return 0;
    if (st->rg_sub_cnt < 1 || st->rg_sub_cnt > (int)(sizeof wait_s / sizeof wait_s[0])) return 0;
    if (now_ms < st->rg_sub_ms + 1000ULL * wait_s[st->rg_sub_cnt - 1]) return 0;
    wc_log("iAP2: no route guidance data yet -> 0x5200 again (%d)", st->rg_sub_cnt + 1);
    return send_rg_start(st) == 0 ? 1 : -1;
}

/* Full content of the first updates (names of places are left out: type and length only) */
static void log_rg_msg(wc_iap2_t *st, uint16_t mid, const uint8_t *msg, size_t mlen)
{
    char line[600];
    size_t n = 0, o = 6;
    if (st->rg_msgs++ >= 40) return;
    line[0] = 0;
    while (o + 4 <= mlen && n < sizeof(line) - 64) {
        uint16_t plen = rd_be16(msg + o), pid = rd_be16(msg + o + 2);
        if (plen < 4 || o + plen > mlen) break;
        const uint8_t *pv = msg + o + 4;
        size_t pn = plen - 4;
        int text = (mid == 0x5201) ? (pid == 3 || pid == 4 || pid == 8 || pid == 11)
                                   : (pid == 2 || pid == 4 || pid == 6 || pid == 13);
        if (text || pn > 16) n += (size_t)snprintf(line + n, sizeof(line) - n, " %u=(%u bytes)", pid, (unsigned)pn);
        else {
            n += (size_t)snprintf(line + n, sizeof(line) - n, " %u=", pid);
            for (size_t i = 0; i < pn; i++) n += (size_t)snprintf(line + n, sizeof(line) - n, "%02x", pv[i]);
        }
        o += plen;
    }
    wc_log("iAP2 route guidance 0x%04x:%s", mid, line);
}

static int send_start_subscriptions(wc_iap2_t *st)
{
    if (st->ident_level < 2 && send_rg_start(st) != 0) return -1;
    if (st->ident_level < 2) {
        uint8_t np_tlv[128];
        size_t no = 0;
        uint8_t mi[48];
        size_t mio = 0;
        mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x0001, NULL, 0);
        mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x0004, NULL, 0);
        mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x0006, NULL, 0);
        mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x000C, NULL, 0);
        no += put_tlv(np_tlv + no, sizeof(np_tlv) - no, 0x0000, mi, mio);

        uint8_t pb[48];
        size_t pbo = 0;
        pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0000, NULL, 0);
        pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0001, NULL, 0);
        pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0002, NULL, 0);
        pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0003, NULL, 0);
        pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0009, NULL, 0);
        no += put_tlv(np_tlv + no, sizeof(np_tlv) - no, 0x0001, pb, pbo);
        st->np_started = 1;
        if (send_ctrl_msg(st, 0x5000, np_tlv, no) != 0) return -1;
    }
    return 0;
}

static void emit_tbt_if_ready(wc_iap2_t *st, const char *cur_road)
{
    if (st->cur_man_idx < 0) return;
    wc_iap2_man_t *me = &st->mans[st->cur_man_idx % IAP2_MAX_MANEUVERS];
    if (!me->valid || me->index != st->cur_man_idx) return;
    int aa_type = (me->cp_type >= 0 && me->cp_type < 54) ? (int)cp_to_aa_man[me->cp_type] : MAN_NONE;
    if (aa_type == MAN_NONE) {
        if (st->rg_state != 3 && st->hud_fn) {
            st->hud_fn(st->hud_ctx, "status 3\n");
            st->rg_state = 3;
        }
        return;
    }
    if (st->rg_state != 1 && st->hud_fn) {
        st->hud_fn(st->hud_ctx, "status 1\n");
        st->rg_state = 1;
    }
    const char *road = (strcmp(me->road_hex, "-") != 0) ? me->road_hex : (cur_road ? cur_road : "-");
    char line[1024];
    if (st->hud_fn) {
        snprintf(line, sizeof line, "mturn %d 0 0 %s %s %s\n", aa_type, road, me->cue_hex, st->dest_hex);
        st->hud_fn(st->hud_ctx, line);
        if (st->dist_m >= 0) {
            snprintf(line, sizeof line, "mdist %ld 0 %ld %ld 0 - %s\n",
                     st->dist_m, st->dest_m, st->dest_sec, st->eta_hex);
            st->hud_fn(st->hud_ctx, line);
        }
    }
}

static void handle_now_playing_update(wc_iap2_t *st, const uint8_t *msg, size_t mlen)
{
    int meta_changed = 0;
    int stat_changed = 0;
    size_t o = 6;
    while (o + 4 <= mlen) {
        uint16_t plen = rd_be16(msg + o);
        uint16_t pid  = rd_be16(msg + o + 2);
        if (plen < 4 || o + plen > mlen) break;
        const uint8_t *sub = msg + o + 4;
        size_t slen = plen - 4;

        if (pid == 0x0000) { /* MediaItemAttributes */
            size_t so = 0;
            while (so + 4 <= slen) {
                uint16_t alen = rd_be16(sub + so);
                uint16_t aid  = rd_be16(sub + so + 2);
                if (alen < 4 || so + alen > slen) break;
                const uint8_t *av = sub + so + 4;
                size_t avlen = alen - 4;
                if (aid == 0x0001 && avlen > 0) { hex_encode_utf8(av, avlen, st->np_title_hex, sizeof st->np_title_hex); meta_changed = 1; }
                else if (aid == 0x0004 && avlen == 4) { st->np_dur_sec = (long)(rd_be32(av) / 1000U); meta_changed = 1; }
                else if (aid == 0x0006 && avlen > 0) { hex_encode_utf8(av, avlen, st->np_album_hex, sizeof st->np_album_hex); meta_changed = 1; }
                else if (aid == 0x000C && avlen > 0) { hex_encode_utf8(av, avlen, st->np_artist_hex, sizeof st->np_artist_hex); meta_changed = 1; }
                so += alen;
            }
        } else if (pid == 0x0001) { /* PlaybackAttributes */
            size_t so = 0;
            while (so + 4 <= slen) {
                uint16_t alen = rd_be16(sub + so);
                uint16_t aid  = rd_be16(sub + so + 2);
                if (alen < 4 || so + alen > slen) break;
                const uint8_t *av = sub + so + 4;
                size_t avlen = alen - 4;
                if (aid == 0x0000 && avlen >= 1) {
                    /* iAP2 PlaybackStatus: 0=Stopped, 1=Playing, 2=Paused -> aa-hud.py: 1=STOPPED, 2=PLAYING, 3=PAUSED */
                    uint8_t ps = av[0];
                    st->np_status = (ps == 1) ? 2 : ((ps == 2) ? 3 : 1);
                    stat_changed = 1;
                } else if (aid == 0x0001 && avlen == 4) {
                    st->np_elapsed_sec = (long)(rd_be32(av) / 1000U);
                    stat_changed = 1;
                } else if (aid == 0x0009 && avlen > 0) {
                    hex_encode_utf8(av, avlen, st->np_app_hex, sizeof st->np_app_hex);
                    stat_changed = 1;
                }
                so += alen;
            }
        }
        o += plen;
    }

    if (!st->hud_fn) return;
    char line[1024];
    if (meta_changed) {
        const char *pl = (strcmp(st->np_playlist_hex, "-") != 0) ? st->np_playlist_hex : st->np_album_hex;
        snprintf(line, sizeof line, "mmeta %s %s %s %ld\n",
                 st->np_title_hex, st->np_artist_hex, pl, st->np_dur_sec);
        st->hud_fn(st->hud_ctx, line);
    }
    if (stat_changed) {
        snprintf(line, sizeof line, "mstat %d %ld %s\n",
                 st->np_status, st->np_elapsed_sec, st->np_app_hex);
        st->hud_fn(st->hud_ctx, line);
    }
}

static void handle_media_library_info(wc_iap2_t *st, const uint8_t *msg, size_t mlen)
{
    size_t o = 6;
    while (o + 4 <= mlen) {
        uint16_t plen = rd_be16(msg + o);
        uint16_t pid  = rd_be16(msg + o + 2);
        if (plen < 4 || o + plen > mlen) break;
        if (pid == 0x0000) { /* MediaLibraryInformation group */
            const uint8_t *sub = msg + o + 4;
            size_t slen = plen - 4, so = 0;
            while (so + 4 <= slen) {
                uint16_t alen = rd_be16(sub + so);
                uint16_t aid  = rd_be16(sub + so + 2);
                if (alen < 4 || so + alen > slen) break;
                const uint8_t *av = sub + so + 4;
                size_t avlen = alen - 4;
                if (aid == 0x0000 && avlen > 0) copy_utf8_str(av, avlen, st->ml_name, sizeof st->ml_name);
                else if (aid == 0x0001 && avlen > 0) copy_utf8_str(av, avlen, st->ml_uid, sizeof st->ml_uid);
                so += alen;
            }
        }
        o += plen;
    }
    if (st->ml_uid[0]) {
        wc_log("iAP2 MediaLibrary discovered: name='%s' uid='%s' -> subscribing 0x4C03", st->ml_name, st->ml_uid);
        uint8_t tlvs[256];
        size_t to = 0;
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0000, st->ml_uid, strlen(st->ml_uid) + 1);
        uint8_t mip[32];
        size_t mo = 0;
        mo += put_tlv(mip + mo, sizeof(mip) - mo, 0x0001, NULL, 0);
        mo += put_tlv(mip + mo, sizeof(mip) - mo, 0x0006, NULL, 0);
        mo += put_tlv(mip + mo, sizeof(mip) - mo, 0x000C, NULL, 0);
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0002, mip, mo);
        uint8_t mpp[24];
        size_t po = 0;
        po += put_tlv(mpp + po, sizeof(mpp) - po, 0x0001, NULL, 0);
        po += put_tlv(mpp + po, sizeof(mpp) - po, 0x0006, NULL, 0);
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0003, mpp, po);
        send_ctrl_msg(st, 0x4C03, tlvs, to);
    }
}

static void handle_media_library_update(wc_iap2_t *st, const uint8_t *msg, size_t mlen)
{
    char tmp_path[160];
    snprintf(tmp_path, sizeof tmp_path, "%s.tmp.%ld", st->playlist_path, (long)getpid());
    FILE *fp = fopen(tmp_path, "w");
    int count = 0;
    size_t o = 6;
    while (o + 4 <= mlen) {
        uint16_t plen = rd_be16(msg + o);
        uint16_t pid  = rd_be16(msg + o + 2);
        if (plen < 4 || o + plen > mlen) break;
        const uint8_t *sub = msg + o + 4;
        size_t slen = plen - 4;
        if (pid == 0x0003) { /* MediaPlaylist group */
            size_t so = 0;
            while (so + 4 <= slen) {
                uint16_t alen = rd_be16(sub + so);
                uint16_t aid  = rd_be16(sub + so + 2);
                if (alen < 4 || so + alen > slen) break;
                if (aid == 0x0001 && alen > 4) {
                    char pl_name[128];
                    copy_utf8_str(sub + so + 4, alen - 4, pl_name, sizeof pl_name);
                    hex_encode_utf8(sub + so + 4, alen - 4, st->np_playlist_hex, sizeof st->np_playlist_hex);
                    if (fp) fprintf(fp, "PLAYLIST\t%s\n", pl_name);
                }
                so += alen;
            }
        } else if (pid == 0x0002 && count < IAP2_MAX_PLAYLIST) { /* MediaItem group */
            char title[128] = "", artist[128] = "";
            size_t so = 0;
            while (so + 4 <= slen) {
                uint16_t alen = rd_be16(sub + so);
                uint16_t aid  = rd_be16(sub + so + 2);
                if (alen < 4 || so + alen > slen) break;
                if (aid == 0x0001 && alen > 4) copy_utf8_str(sub + so + 4, alen - 4, title, sizeof title);
                else if (aid == 0x000C && alen > 4) copy_utf8_str(sub + so + 4, alen - 4, artist, sizeof artist);
                so += alen;
            }
            if (title[0] && fp) {
                fprintf(fp, "TRACK\t%d\t%s\t%s\n", ++count, title, artist);
            }
        }
        o += plen;
    }
    if (fp) {
        fclose(fp);
        if (count > 0 || strcmp(st->np_playlist_hex, "-") != 0) {
            rename(tmp_path, st->playlist_path);
            st->ml_track_count = count;
        } else {
            unlink(tmp_path);
        }
    }
}

int wc_iap2_send_cp_start(wc_iap2_t *st)
{
    if (!st || !st->wired_ip6[0] || st->airplay_port == 0) {
        wc_log("iAP2 CarPlayStartSession (0x4301) skipped: wired_ip6/port not configured");
        return -1;
    }
    /* Serialize CarPlayStartSession (0x4301):
     *   Group 0x0000 (WiredIPAddresses): child 0x0000 = NUL-terminated local IPv6 link-local (no %scope)
     *   Param 0x0002 (AirPlayPort):      big-endian uint32 (e.g. 7000)
     *   Param 0x0003/4/5 (device identifier, HAP public key hex, source version): NUL-terminated strings,
     *   so an iPhone that already paired can match this accessory to its stored pairing
     */
    uint8_t addr_grp[96];
    size_t ago = put_tlv(addr_grp, sizeof addr_grp, 0x0000, st->wired_ip6, strlen(st->wired_ip6) + 1);
    uint8_t tlvs[320];
    size_t to = 0;
    to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0000, addr_grp, ago);
    uint8_t port4[4];
    wr_be32(port4, (uint32_t)st->airplay_port);
    to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0002, port4, 4);
    if (st->acc_id[0])
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0003, st->acc_id, strlen(st->acc_id) + 1);
    if (st->acc_pk_hex[0])
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0004, st->acc_pk_hex, strlen(st->acc_pk_hex) + 1);
    if (st->acc_srcvers[0])
        to += put_tlv(tlvs + to, sizeof(tlvs) - to, 0x0005, st->acc_srcvers, strlen(st->acc_srcvers) + 1);
    wc_log("iAP2 -> sending CarPlayStartSession (0x4301, ip=%s port=%u dev=%s pk=%.8s.. srcvers=%s tlvs=%uB)",
           st->wired_ip6, (unsigned)st->airplay_port, st->acc_id[0] ? st->acc_id : "-",
           st->acc_pk_hex[0] ? st->acc_pk_hex : "-", st->acc_srcvers[0] ? st->acc_srcvers : "-", (unsigned)to);
    int rc = send_ctrl_msg(st, 0x4301, tlvs, to);
    if (rc == 0) {
        st->cp_start_sent_ms = wc_mono_ms();
        st->cp_start_seq = st->tx_seq;
        st->cp_start_acked = 0;
    }
    return rc;
}

int wc_iap2_on_ctrl_msg(wc_iap2_t *st, const uint8_t *msg, size_t len)
{
    if (len < 6 || msg[0] != 0x40 || msg[1] != 0x40) return -1;
    uint16_t mlen = rd_be16(msg + 2);
    uint16_t mid  = rd_be16(msg + 4);
    if (mlen < 6 || mlen > len) return -1;

    /* Log every incoming iAP2 control message with a short hex preview. The play position (0x5001) comes twice a second and
     * pushed the whole drive out of the log: only the first 6 of a session, then 1 in 240 (about every 2 minutes). */
    if (mid != 0x5001 || st->np_msgs++ < 6 || st->np_msgs % 240 == 0) {
        char hx[120] = "";
        for (size_t i = 6; i < mlen && i < 30; i++) {
            char b[4]; snprintf(b, sizeof b, "%02x ", msg[i]);
            strncat(hx, b, sizeof(hx) - strlen(hx) - 1);
        }
        wc_log("iAP2 RX mid=0x%04x len=%u payload=[%s]", mid, (unsigned)(mlen - 6), hx);
    }

    /* --- 1. Authentication (0xAA00..0xAA05) --- */
    if (mid == 0xAA00) {
        uint8_t cert[2048];
        size_t clen = 0;
        if (!st->mfi || wc_mfi_get_cert(st->mfi, cert, sizeof cert, &clen) != 0) {
            wc_log("iAP2 0xAA00 RequestAuthCert: MFi cert unavailable");
            return -1;
        }
        uint8_t tlv[2060];
        size_t to = put_tlv(tlv, sizeof tlv, 0x0000, cert, clen);
        wc_log("iAP2 -> sending AuthenticationCertificate (0xAA01, %u bytes)", (unsigned)clen);
        return send_ctrl_msg(st, 0xAA01, tlv, to);
    }
    if (mid == 0xAA02) {
        const uint8_t *chal = NULL;
        size_t clen = 0;
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            if (pid == 0x0000) { chal = msg + o + 4; clen = plen - 4; break; }
            o += plen;
        }
        if (!chal || !st->mfi) return -1;
        uint8_t sig[512];
        size_t slen = 0;
        if (wc_mfi_sign_challenge(st->mfi, chal, clen, sig, sizeof sig, &slen) != 0) {
            wc_log("iAP2 0xAA02 ChallengeResponse: MFi sign failed");
            return -1;
        }
        uint8_t tlv[528];
        size_t to = put_tlv(tlv, sizeof tlv, 0x0000, sig, slen);
        wc_log("iAP2 -> sending AuthenticationResponse (0xAA03, sig=%u bytes)", (unsigned)slen);
        return send_ctrl_msg(st, 0xAA03, tlv, to);
    }
    if (mid == 0xAA05) {
        st->auth_ok = 1;
        wc_log("iAP2 AuthenticationSucceeded (0xAA05)!");
        return 0;
    }
    if (mid == 0xAA04) {
        st->auth_ok = 0;
        wc_log("iAP2 AuthenticationFailed (0xAA04)");
        return -1;
    }

    /* --- 2. Identification (0x1D00..0x1D03 with automatic fallback retry) --- */
    if (mid == 0x1D00) {
        st->ident_level = 0;
        return send_ident_info(st, st->ident_level);
    }
    if (mid == 0x1D02) {
        st->ident_ok = 1;
        wc_log("iAP2 IdentificationAccepted (0x1D02 level=%d)! Subscribing HUD TBT + NowPlaying", st->ident_level);
        return send_start_subscriptions(st);
    }
    if (mid == 0x1D03) {
        char hx[160] = "";
        size_t o = 6;
        while (o + 4 <= mlen && strlen(hx) < 120) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            char tmp[24];
            snprintf(tmp, sizeof tmp, " 0x%04x(%u)", pid, (unsigned)(plen - 4));
            strncat(hx, tmp, sizeof(hx) - strlen(hx) - 1);
            o += plen;
        }
        wc_log("iAP2 IdentificationRejected (0x1D03 level=%d) rejected_tlvs=[%s]", st->ident_level, hx[0] ? hx + 1 : "none");
        if (st->ident_level < 2) {
            st->ident_level++;
            return send_ident_info(st, st->ident_level);
        }
        return -1;
    }

    /* --- 2b. CarPlay Availability (0x4300 -> respond 0x4301 CarPlayStartSession with wired IPv6 + AirPlay port!) --- */
    if (mid == 0x4300) {
        int wired_avail = -1;
        char xport_id[96] = "";
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            if (pid == 0x0000) {
                const uint8_t *sub = msg + o + 4;
                size_t slen = plen - 4, so = 0;
                while (so + 4 <= slen) {
                    uint16_t alen = rd_be16(sub + so);
                    uint16_t aid  = rd_be16(sub + so + 2);
                    if (alen < 4 || so + alen > slen) break;
                    if (aid == 0x0000 && alen >= 5) wired_avail = sub[so + 4];
                    else if (aid == 0x0001 && alen > 4) copy_utf8_str(sub + so + 4, alen - 4, xport_id, sizeof xport_id);
                    so += alen;
                }
            }
            o += plen;
        }
        wc_log("iAP2 CarPlayAvailability (0x4300): wired_avail=%d xport_len=%u", wired_avail, (unsigned)strlen(xport_id));
        if (wired_avail == 0) {
            st->cp_start_avail = 0;
            wc_log("iAP2 CarPlayAvailability: wired_avail=0 -> skipping 0x4301");
            return 0;
        }
        st->cp_start_avail = 1;
        st->cp_start_resent = 0;
        if (!st->wired_ip6[0] || st->airplay_port == 0) {
            wc_log("iAP2 CarPlayStartSession (0x4301) skipped: wired_ip6/port not configured");
            return 0;
        }
        return wc_iap2_send_cp_start(st);
    }

    /* --- 3. RouteGuidance HUD/TBT (0x5201 & 0x5202 -> aa-hud.py contract) --- */
    if (mid == 0x5201 || mid == 0x5202) log_rg_msg(st, mid, msg, mlen);
    if (mid == 0x5202) {
        int idx = -1, mtype = -1;
        char road[256] = "-";
        char cue[256] = "-";
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            const uint8_t *pv = msg + o + 4;
            size_t pvlen = plen - 4;
            if (pid == 0x0001 && pvlen == 2) idx = (int)rd_be16(pv);
            else if (pid == 0x0001 && pvlen == 1) idx = (int)pv[0];
            else if (pid == 0x0002 && pvlen > 0) hex_encode_utf8(pv, pvlen, cue, sizeof cue);
            else if (pid == 0x0003 && pvlen == 1) mtype = (int)pv[0];
            else if (pid == 0x0004 && pvlen > 0) hex_encode_utf8(pv, pvlen, road, sizeof road);
            o += plen;
        }
        if (idx >= 0) {
            wc_iap2_man_t *m = &st->mans[idx % IAP2_MAX_MANEUVERS];
            st->rg_data = 1;
            m->valid = 1;
            m->index = idx;
            m->cp_type = mtype;
            snprintf(m->road_hex, sizeof m->road_hex, "%s", road);
            snprintf(m->cue_hex, sizeof m->cue_hex, "%s", cue);
            /* Fix ordering: emit even if 0x5201 arrived before 0x5202 (rg_state still 0/3)! */
            if (idx == st->cur_man_idx) {
                emit_tbt_if_ready(st, NULL);
            }
        }
        return 0;
    }

    if (mid == 0x5201) {
        int rg_state = -1;
        int cur_idx = -1;
        long next_m = -1;
        int src_ok = -1;
        char src[64] = "";
        char cur_road[256] = "-";
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            const uint8_t *pv = msg + o + 4;
            size_t pvlen = plen - 4;
            if (pid == 0x0001 && pvlen >= 1) rg_state = (int)pv[0];
            else if (pid == 0x0003 && pvlen > 0) hex_encode_utf8(pv, pvlen, cur_road, sizeof cur_road);
            else if (pid == 0x0004 && pvlen > 0) hex_encode_utf8(pv, pvlen, st->dest_hex, sizeof st->dest_hex);
            /* arrival time: text, or 8 bytes of seconds since 1970 (the car shows its own from the time left) */
            else if (pid == 0x0005 && pvlen > 0 && pv[0] != 0) hex_encode_utf8(pv, pvlen, st->eta_hex, sizeof st->eta_hex);
            else if (pid == 0x0006 && pvlen == 4) st->dest_sec = (long)rd_be32(pv);
            else if (pid == 0x0006 && pvlen == 8) st->dest_sec = (long)rd_be32(pv + 4);
            else if (pid == 0x0007 && pvlen == 4) st->dest_m = (long)rd_be32(pv);
            else if (pid == 0x000A && pvlen == 4) next_m = (long)rd_be32(pv);
            else if ((pid == 0x000D || pid == 0x000F) && pvlen >= 2) cur_idx = (int)rd_be16(pv);
            else if (pid == 0x0013 && pvlen > 0) {
                copy_utf8_str(pv, pvlen, src, sizeof src);
                st->rg_data = 1;
            } else if (pid == 0x0014 && pvlen >= 1) {
                src_ok = pv[pvlen - 1] != 0;
                st->rg_data = 1;
            }
            o += plen;
        }
        if (rg_state >= 0) st->rg_data = 1;
        if ((src[0] && strcmp(src, st->rg_src) != 0) || (src_ok >= 0 && src_ok != st->rg_src_ok)) {
            if (src[0]) snprintf(st->rg_src, sizeof st->rg_src, "%s", src);
            if (src_ok >= 0) st->rg_src_ok = src_ok;
            wc_log("iAP2 navigation app on the iPhone: %s, route guidance for the HUD: %s",
                   st->rg_src[0] ? st->rg_src : "?",
                   st->rg_src_ok == 1 ? "yes" : st->rg_src_ok == 0 ? "NO (the app does not give it)" : "unknown");
        }

        if (rg_state == 0 || rg_state == 2) {
            if (st->rg_state != 0 && st->hud_fn) {
                st->hud_fn(st->hud_ctx, "status 0\n");
                st->hud_fn(st->hud_ctx, "reset\n");
            }
            hud_state_reset(st);
            st->rg_state = 0;
            return 0;
        }
        if (rg_state == 3 || rg_state == 4 || rg_state == 5) {
            if (st->rg_state != 3 && st->hud_fn) {
                st->hud_fn(st->hud_ctx, "status 3\n");
                st->rg_state = 3;
            }
            return 0;
        }

        if (cur_idx >= 0) st->cur_man_idx = cur_idx;
        if (next_m >= 0) st->dist_m = next_m;
        emit_tbt_if_ready(st, cur_road);
        return 0;
    }

    /* --- 4. Stock Cluster/HUD NowPlaying (0x5001) & MediaLibrary/Playlist (0x4C01, 0x4C03) --- */
    if (mid == 0x5001) {
        handle_now_playing_update(st, msg, mlen);
        return 0;
    }
    if (mid == 0x4C01) {
        handle_media_library_info(st, msg, mlen);
        return 0;
    }
    if (mid == 0x4C04) {
        handle_media_library_update(st, msg, mlen);
        return 0;
    }

    return 0;
}

int wc_iap2_on_link_packet(wc_iap2_t *st, const uint8_t *pkt, size_t len)
{
    if (len < 9 || pkt[0] != 0xFF || pkt[1] != 0x5A) return -1;
    uint16_t plen = rd_be16(pkt + 2);
    if (plen < 9 || plen > len) return -1;
    if (wc_iap2_cksum(pkt, 8) != pkt[8]) return -1;

    uint8_t ctrl = pkt[4];
    uint8_t seq  = pkt[5];
    uint8_t ack  = pkt[6];
    uint8_t sid  = pkt[7];

    if (ctrl & IAP2_CTRL_RST) {
        st->link_up = 0;
        return -1;
    }
    if ((ctrl & IAP2_CTRL_ACK) && st->cp_start_sent_ms != 0 && !st->cp_start_acked) {
        if ((int8_t)(ack - st->cp_start_seq) >= 0) {
            st->cp_start_acked = 1;
            wc_log("iAP2 CarPlayStartSession (0x4301) LINK-ACKED by iPhone (seq=%u ack=%u)",
                   (unsigned)st->cp_start_seq, (unsigned)ack);
        }
    }
    if ((ctrl & (IAP2_CTRL_SYN | IAP2_CTRL_ACK)) == (IAP2_CTRL_SYN | IAP2_CTRL_ACK)) {
        st->rx_ack = seq;
        st->link_up = 1;
        return send_link_pkt(st, IAP2_CTRL_ACK, 0, NULL, 0);
    }
    if (plen > 9) {
        size_t dlen = plen - 10;
        const uint8_t *data = pkt + 9;
        if (wc_iap2_cksum(data, dlen) != pkt[9 + dlen]) return -1;
        if (st->link_up && seq == st->rx_ack) {
            send_link_pkt(st, IAP2_CTRL_ACK, 0, NULL, 0);
            return 0;
        }
        st->rx_ack = seq;
        send_link_pkt(st, IAP2_CTRL_ACK, 0, NULL, 0);
        if (sid == st->ctrl_sess_id) {
            return wc_iap2_on_ctrl_msg(st, data, dlen);
        }
    }
    return 0;
}

int wc_iap2_feed_stream(wc_iap2_t *st, wc_buf_t *rxbuf, const uint8_t *data, size_t len)
{
    if (!st || !rxbuf) return -1;
    if (data && len && wc_buf_put(rxbuf, data, len) != 0) return -1;
    while (rxbuf->n >= 9) {
        if (rxbuf->p[0] != 0xFF || rxbuf->p[1] != 0x5A) {
            size_t skip = 1;
            while (skip + 1 < rxbuf->n && !(rxbuf->p[skip] == 0xFF && rxbuf->p[skip + 1] == 0x5A))
                skip++;
            wc_buf_drop(rxbuf, skip);
            continue;
        }
        uint16_t plen = rd_be16(rxbuf->p + 2);
        if (plen < 9 || plen > MAX_USB_BULK) {
            wc_buf_drop(rxbuf, 2);
            continue;
        }
        if (rxbuf->n < plen) break;
        int rc = wc_iap2_on_link_packet(st, rxbuf->p, plen);
        wc_buf_drop(rxbuf, plen);
        if (rc != 0) return rc;
    }
    return 0;
}

/* ---------- Offline Self-Tests (TBT HUD + NowPlaying + MediaLibrary Playlist) ---------- */
int wc_iap2_selftest_hud(wc_hud_emit_fn emit, void *ctx)
{
    wc_iap2_t st;
    wc_iap2_init(&st, NULL, NULL, NULL, emit, ctx);
    uint8_t pkt[512];
    size_t o;

    /* 1. 0x5202 Maneuver #0: Left turn (CP=1 -> AA=7) onto Korean UTF-8 road */
    o = 6;
    uint8_t idx0[2] = { 0x00, 0x00 };
    uint8_t mt_left = 1;
    const char *road1 = "\xea\xb0\x95\xeb\x82\xa8\xeb\x8c\x80\xeb\xa1\x9c";
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, idx0, 2);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0003, &mt_left, 1);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0004, road1, strlen(road1) + 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5202);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    /* 2. 0x5201 RouteGuidanceUpdate: state=1, idx=0, 250m, dest=3200m, sec=420 */
    o = 6;
    uint8_t st1 = 1;
    uint8_t dnext[4] = { 0, 0, 0x00, 0xFA };
    uint8_t ddest[4] = { 0, 0, 0x0C, 0x80 };
    uint8_t tdest[4] = { 0, 0, 0x01, 0xA4 };
    const char *dest1 = "\xec\x84\x9c\xec\x9a\xb8\xec\x97\xad";
    const char *eta1  = "16:45";
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, &st1, 1);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0004, dest1, strlen(dest1) + 1);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0005, eta1, strlen(eta1) + 1);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0006, tdest, 4);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0007, ddest, 4);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x000A, dnext, 4);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x000F, idx0, 2);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    /* 3. Unknown maneuver (CP=51 -> MAN_NONE) -> status 3 */
    o = 6;
    uint8_t idx1[2] = { 0x00, 0x01 };
    uint8_t mt_unk = 51;
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, idx1, 2);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0003, &mt_unk, 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5202);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    o = 6;
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, &st1, 1);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x000F, idx1, 2);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    /* 4. Route ended -> status 0 + reset */
    o = 6;
    uint8_t st0 = 0;
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, &st0, 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    /* 5. MediaLibraryUpdate (0x4C04) playlist + NowPlayingUpdate (0x5001) -> mmeta + mstat */
    uint8_t ml_pl[64], ml_item[128];
    size_t plo = put_tlv(ml_pl, sizeof ml_pl, 0x0001, "DriveMix", 9);
    size_t ito = 0;
    ito += put_tlv(ml_item + ito, sizeof(ml_item) - ito, 0x0001, "SeoulNight", 11);
    ito += put_tlv(ml_item + ito, sizeof(ml_item) - ito, 0x000C, "GenesisBand", 12);
    o = 6;
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0003, ml_pl, plo);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0002, ml_item, ito);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x4C04);
    wc_iap2_on_ctrl_msg(&st, pkt, o);

    uint8_t mi[128], pb[64];
    size_t mio = 0, pbo = 0;
    uint8_t dur[4] = { 0, 0x03, 0xA9, 0x80 }; /* 240000 ms = 240s */
    uint8_t elp[4] = { 0, 0x00, 0x75, 0x30 }; /* 30000 ms = 30s */
    uint8_t playing = 1;
    mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x0001, "SeoulNight", 11);
    mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x0004, dur, 4);
    mio += put_tlv(mi + mio, sizeof(mi) - mio, 0x000C, "GenesisBand", 12);
    pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0000, &playing, 1);
    pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0001, elp, 4);
    pbo += put_tlv(pb + pbo, sizeof(pb) - pbo, 0x0009, "AppleMusic", 11);
    o = 6;
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0000, mi, mio);
    o += put_tlv(pkt + o, sizeof(pkt) - o, 0x0001, pb, pbo);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5001);
    wc_iap2_on_ctrl_msg(&st, pkt, o);
    return 0;
}

typedef struct {
    int syn_seen, cert_seen, sig_seen, ident_seen, rgi_seen, np_seen, ml_seen, ml_sub_seen, cp_start_seen;
    uint8_t cp_start_msg[512];
    size_t cp_start_len;
    uint8_t rg_msg[64];
    size_t rg_len;
} mock_tx_t;

static int mock_iap2_tx(void *ctx, const uint8_t *pkt, size_t len)
{
    mock_tx_t *t = (mock_tx_t *)ctx;
    if (len < 9 || pkt[0] != 0xFF || pkt[1] != 0x5A) return -1;
    if (pkt[4] & IAP2_CTRL_SYN) { t->syn_seen++; return 0; }
    if (len > 15 && pkt[9] == 0x40 && pkt[10] == 0x40) {
        uint16_t mid = rd_be16(pkt + 13);
        if (mid == 0xAA01) t->cert_seen++;
        else if (mid == 0xAA03) t->sig_seen++;
        else if (mid == 0x1D01) t->ident_seen++;
        else if (mid == 0x5200) {
            t->rgi_seen++;
            t->rg_len = len - 16;       /* 9 link header + 6 message header + 1 checksum */
            if (t->rg_len <= sizeof t->rg_msg) memcpy(t->rg_msg, pkt + 15, t->rg_len);
        }
        else if (mid == 0x5000) t->np_seen++;
        else if (mid == 0x4C00) t->ml_seen++;
        else if (mid == 0x4C03) t->ml_sub_seen++;
        else if (mid == 0x4301) {
            t->cp_start_seen++;
            size_t mlen = len - 10;
            if (mlen <= sizeof t->cp_start_msg) {
                memcpy(t->cp_start_msg, pkt + 9, mlen);
                t->cp_start_len = mlen;
            }
        }
    }
    return 0;
}

int wc_iap2_selftest_full_session(void)
{
    wc_mfi_t m;
    wc_mfi_init(&m);
    mbedtls_pk_init(&m.pk);
    m.pk_inited = 1;
    if (mbedtls_pk_setup(&m.pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(m.pk), mbedtls_ctr_drbg_random, &m.drbg, 1024, 65537) != 0) {
        wc_mfi_free(&m); return -1;
    }
    m.cert_der = malloc(16);
    memset(m.cert_der, 0x30, 16);
    m.cert_len = 16;
    m.sw_ready = 1;

    mock_tx_t mt;
    memset(&mt, 0, sizeof mt);
    wc_iap2_t st;
    wc_iap2_init(&st, &m, mock_iap2_tx, &mt, NULL, NULL);
    static const uint8_t hu_ip6[16] = { 0xFE, 0x80, 0,0,0,0,0,0, 0x00, 0x44, 0x48, 0xFF, 0xFE, 0x20, 0x15, 0x01 };
    wc_iap2_set_wired_endpoint(&st, hu_ip6, 7000, 1);
    uint8_t id_pk[32];
    for (int i = 0; i < 32; i++) id_pk[i] = (uint8_t)(0xE0 + i);
    wc_iap2_set_wired_identity(&st, "02:44:48:20:15:01", id_pk, "366.0");

    /* Step 1: SYN -> mock SYN+ACK */
    wc_iap2_send_syn(&st);
    uint8_t synack[9] = { 0xFF, 0x5A, 0x00, 0x09, IAP2_CTRL_SYN | IAP2_CTRL_ACK, 0x10, 0x01, 0x00, 0x00 };
    synack[8] = wc_iap2_cksum(synack, 8);
    if (wc_iap2_on_link_packet(&st, synack, sizeof synack) != 0 || !st.link_up) { wc_mfi_free(&m); return -2; }

    /* Step 2: 0xAA00 -> 0xAA01, 0xAA02 -> 0xAA03, 0xAA05 -> auth_ok */
    uint8_t m0[6] = { 0x40, 0x40, 0x00, 0x06, 0xAA, 0x00 };
    if (wc_iap2_on_ctrl_msg(&st, m0, sizeof m0) != 0) { wc_mfi_free(&m); return -3; }
    uint8_t m2[30];
    uint8_t chal[20];
    memset(chal, 0x55, sizeof chal);
    size_t o = 6 + put_tlv(m2 + 6, sizeof(m2) - 6, 0x0000, chal, sizeof chal);
    m2[0] = 0x40; m2[1] = 0x40; wr_be16(m2 + 2, (uint16_t)o); wr_be16(m2 + 4, 0xAA02);
    if (wc_iap2_on_ctrl_msg(&st, m2, o) != 0) { wc_mfi_free(&m); return -4; }
    uint8_t m5[6] = { 0x40, 0x40, 0x00, 0x06, 0xAA, 0x05 };
    if (wc_iap2_on_ctrl_msg(&st, m5, sizeof m5) != 0 || !st.auth_ok) { wc_mfi_free(&m); return -5; }

    /* Step 3: 0x1D00 -> 0x1D01, 0x1D02 -> 0x5200 + 0x5000 */
    uint8_t d0[6] = { 0x40, 0x40, 0x00, 0x06, 0x1D, 0x00 };
    uint8_t d2[6] = { 0x40, 0x40, 0x00, 0x06, 0x1D, 0x02 };
    if (wc_iap2_on_ctrl_msg(&st, d0, sizeof d0) != 0) { wc_mfi_free(&m); return -6; }
    if (wc_iap2_on_ctrl_msg(&st, d2, sizeof d2) != 0 || !st.ident_ok || !st.rgi_started || !st.np_started) {
        wc_mfi_free(&m); return -7;
    }

    /* Step 3b: 0x5200 asks for the component + three optional fields and is repeated only until guidance data arrives */
    static const uint8_t want_rg[] = { 0,6,0,0,0,1, 0,4,0,1, 0,4,0,2, 0,4,0,3 };
    uint8_t rg_empty[12] = { 0x40, 0x40, 0x00, 0x0C, 0x52, 0x01, 0, 6, 0, 0, 0, 1 };
    uint8_t rg_src[20]   = { 0x40, 0x40, 0x00, 0x14, 0x52, 0x01, 0, 9, 0, 0x13, 'N', 'a', 'v', 'i', 0, 0, 5, 0, 0x14, 0 };
    uint64_t t0 = st.rg_sub_ms;
    if (mt.rg_len != sizeof want_rg || memcmp(mt.rg_msg, want_rg, sizeof want_rg) != 0) { wc_mfi_free(&m); return -16; }
    if (wc_iap2_rg_tick(&st, t0 + 2999) != 0 || wc_iap2_rg_tick(&st, t0 + 3000) != 1 || mt.rgi_seen != 2 ||
        wc_iap2_on_ctrl_msg(&st, rg_empty, sizeof rg_empty) != 0 || st.rg_data ||
        wc_iap2_rg_tick(&st, st.rg_sub_ms + 3000) != 1 || mt.rgi_seen != 3) { wc_mfi_free(&m); return -17; }
    if (wc_iap2_on_ctrl_msg(&st, rg_src, sizeof rg_src) != 0 || !st.rg_data || st.rg_src_ok != 0 ||
        strcmp(st.rg_src, "Navi") != 0 || wc_iap2_rg_tick(&st, st.rg_sub_ms + 999999) != 0) { wc_mfi_free(&m); return -18; }
    st.rg_data = 0;
    for (int i = 0; i < 50; i++) (void)wc_iap2_rg_tick(&st, st.rg_sub_ms + 999999);
    if (mt.rgi_seen != 9) { wc_mfi_free(&m); return -19; }

    /* Step 4: 0x4C01 MediaLibraryInformation -> auto-subscribes 0x4C03 */
    uint8_t ml_info[64], sub[48];
    size_t so = 0;
    so += put_tlv(sub + so, sizeof(sub) - so, 0x0000, "iPhoneMusic", 12);
    so += put_tlv(sub + so, sizeof(sub) - so, 0x0001, "LIB-UID-01", 11);
    o = 6 + put_tlv(ml_info + 6, sizeof(ml_info) - 6, 0x0000, sub, so);
    ml_info[0] = 0x40; ml_info[1] = 0x40; wr_be16(ml_info + 2, (uint16_t)o); wr_be16(ml_info + 4, 0x4C01);
    if (wc_iap2_on_ctrl_msg(&st, ml_info, o) != 0) { wc_mfi_free(&m); return -8; }

    /* Step 5: 0x4300 CarPlayAvailability -> verify serialized 0x4301 TLVs independently! */
    uint8_t cp_av[96], av_sub[64];
    uint8_t av1 = 1;
    size_t aso = 0;
    aso += put_tlv(av_sub + aso, sizeof(av_sub) - aso, 0x0000, &av1, 1);
    aso += put_tlv(av_sub + aso, sizeof(av_sub) - aso, 0x0001, "00008140001A713C", 17);
    o = 6 + put_tlv(cp_av + 6, sizeof(cp_av) - 6, 0x0000, av_sub, aso);
    cp_av[0] = 0x40; cp_av[1] = 0x40; wr_be16(cp_av + 2, (uint16_t)o); wr_be16(cp_av + 4, 0x4300);
    if (wc_iap2_on_ctrl_msg(&st, cp_av, o) != 0 || mt.cp_start_seen != 1 ||
        !st.cp_start_avail || st.cp_start_sent_ms == 0) { wc_mfi_free(&m); return -10; }
    if (wc_iap2_send_cp_start(&st) != 0 || mt.cp_start_seen != 2) { wc_mfi_free(&m); return -12; }
    /* Independently parse captured 0x4301 message: must have group 0x0000->child 0x0000 IPv6 + pid 0x0002 u32 port=7000 */
    char got_ip[64] = "";
    uint32_t got_port = 0;
    static const char want_id[] = "02:44:48:20:15:01";
    static const char want_pk[] = "e0e1e2e3e4e5e6e7e8e9eaebecedeeeff0f1f2f3f4f5f6f7f8f9fafbfcfdfeff";
    static const char want_sv[] = "366.0";
    int id_hits = 0, last_pid = -1;
    size_t po = 6;
    while (po + 4 <= mt.cp_start_len) {
        uint16_t plen = rd_be16(mt.cp_start_msg + po);
        uint16_t pid  = rd_be16(mt.cp_start_msg + po + 2);
        if (plen < 4 || po + plen > mt.cp_start_len) break;
        if (pid == 0x0000 && plen >= 8) {
            uint16_t clen = rd_be16(mt.cp_start_msg + po + 4);
            uint16_t cid2 = rd_be16(mt.cp_start_msg + po + 6);
            if (cid2 == 0x0000 && clen > 4 && clen <= plen - 4) {
                copy_utf8_str(mt.cp_start_msg + po + 8, clen - 4, got_ip, sizeof got_ip);
            }
        } else if (pid == 0x0002 && plen == 8) {
            got_port = rd_be32(mt.cp_start_msg + po + 4);
        } else {
            /* Identity strings: exact bytes including the trailing NUL */
            const uint8_t *v = mt.cp_start_msg + po + 4;
            if (pid == 0x0003 && plen == 4 + sizeof want_id && memcmp(v, want_id, sizeof want_id) == 0) id_hits |= 1;
            if (pid == 0x0004 && plen == 4 + sizeof want_pk && memcmp(v, want_pk, sizeof want_pk) == 0) id_hits |= 2;
            if (pid == 0x0005 && plen == 4 + sizeof want_sv && memcmp(v, want_sv, sizeof want_sv) == 0) id_hits |= 4;
        }
        if ((int)pid <= last_pid) { wc_mfi_free(&m); return -13; }
        last_pid = pid;
        po += plen;
    }
    if (strcmp(got_ip, "fe80::44:48ff:fe20:1501") != 0 || got_port != 7000U) {
        wc_mfi_free(&m); return -11;
    }
    /* Whole message parsed, all three identity fields exact */
    if (po != mt.cp_start_len || id_hits != 7) { wc_mfi_free(&m); return -14; }
    /* Resend rule: late link 2s, early link 10s, never twice, never after a SYN, never without link/start */
    if (wc_iap2_cp_resend_due(6999, 1000, 5000, 0, 0) || !wc_iap2_cp_resend_due(7000, 1000, 5000, 0, 0) ||
        wc_iap2_cp_resend_due(10999, 1000, 500, 0, 0) || !wc_iap2_cp_resend_due(11000, 1000, 500, 0, 0) ||
        wc_iap2_cp_resend_due(99999, 1000, 5000, 1, 0) || wc_iap2_cp_resend_due(99999, 1000, 5000, 0, 1) ||
        wc_iap2_cp_resend_due(99999, 1000, 0, 0, 0) || wc_iap2_cp_resend_due(99999, 0, 5000, 0, 0)) {
        wc_mfi_free(&m); return -15;
    }

    wc_mfi_free(&m);
    if (!(mt.syn_seen == 1 && mt.cert_seen == 1 && mt.sig_seen == 1 && mt.ident_seen == 1 &&
          mt.rgi_seen == 9 && mt.np_seen == 1 && mt.ml_sub_seen == 1 && mt.cp_start_seen == 2))
        return -9;
    return 0;
}
