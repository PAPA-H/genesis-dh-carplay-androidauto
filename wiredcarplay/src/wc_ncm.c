#define _GNU_SOURCE
#include "wc_ncm.h"
#include "wc_common.h"
#include "wc_hap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NTH16_SIG 0x484D434EU /* "NCMH" LE */
#define NDP16_SIG 0x304D434EU /* "NCM0" LE */
#define ETH_P_IPV6 0x86DD
#define IP6_NH_TCP 6
#define IP6_NH_UDP 17
#define IP6_NH_ICMPV6 58

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_PSH 0x08
#define TCP_ACK 0x10

static void mac_to_eui64_ll(const uint8_t mac[6], uint8_t ip6[16])
{
    memset(ip6, 0, 16);
    ip6[0] = 0xFE; ip6[1] = 0x80;
    ip6[8]  = mac[0] ^ 0x02;
    ip6[9]  = mac[1];
    ip6[10] = mac[2];
    ip6[11] = 0xFF;
    ip6[12] = 0xFE;
    ip6[13] = mac[3];
    ip6[14] = mac[4];
    ip6[15] = mac[5];
}

static uint16_t ip6_checksum(const uint8_t src[16], const uint8_t dst[16], uint8_t nh,
                             const uint8_t *payload, size_t plen)
{
    uint32_t sum = 0;
    for (int i = 0; i < 16; i += 2) sum += ((uint32_t)src[i] << 8) | src[i + 1];
    for (int i = 0; i < 16; i += 2) sum += ((uint32_t)dst[i] << 8) | dst[i + 1];
    sum += (uint32_t)(plen >> 16) + (uint32_t)(plen & 0xFFFF);
    sum += (uint32_t)nh;
    size_t i = 0;
    for (; i + 1 < plen; i += 2) sum += ((uint32_t)payload[i] << 8) | payload[i + 1];
    if (i < plen) sum += (uint32_t)payload[i] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)(~sum & 0xFFFF);
}

void wc_ncm_init(wc_ncm_t *n, const uint8_t mac[6], uint32_t max_ntb_out,
                 wc_ncm_usb_tx_fn usb_tx, void *usb_ctx,
                 wc_ncm_tcp_rx_fn tcp_rx, void *tcp_ctx,
                 wc_ncm_udp_rx_fn udp_rx, void *udp_ctx)
{
    memset(n, 0, sizeof *n);
    memcpy(n->local_mac, mac, 6);
    mac_to_eui64_ll(mac, n->local_ip6);
    n->next_ephem_port = 49152;
    n->max_ntb_out = (max_ntb_out >= 2048 && max_ntb_out <= MAX_USB_BULK) ? max_ntb_out : MAX_USB_BULK;
    n->ndp_out_div = 4;
    n->ndp_out_rem = 0;
    n->ndp_out_align = 4;
    n->usb_tx = usb_tx; n->usb_ctx = usb_ctx;
    n->tcp_rx = tcp_rx; n->tcp_ctx = tcp_ctx;
    n->udp_rx = udp_rx; n->udp_ctx = udp_ctx;
}

void wc_ncm_set_tx_params(wc_ncm_t *n, uint32_t max_ntb_out, uint16_t div, uint16_t rem, uint16_t align)
{
    if (!n) return;
    if (max_ntb_out >= 2048 && max_ntb_out <= MAX_USB_BULK) n->max_ntb_out = max_ntb_out;
    n->ndp_out_div   = (div >= 1 && div <= 64) ? div : 4;
    n->ndp_out_rem   = (rem < n->ndp_out_div) ? rem : 0;
    n->ndp_out_align = (align >= 4 && align <= 64) ? align : 4;
}

uint8_t wc_ncm_ether_mac_index(const uint8_t *extra, int len)
{
    int o = 0;
    while (extra && o + 2 <= len) {
        int dl = extra[o];
        if (dl < 2 || o + dl > len) return 0;
        if (extra[o + 1] == 0x24 && dl >= 4 && extra[o + 2] == 0x0F) return extra[o + 3];
        o += dl;
    }
    return 0;
}

int wc_ncm_parse_mac12(const char *s, uint8_t mac[6])
{
    uint8_t m[6] = { 0 };
    int n = 0;
    for (; s && *s; s++, n++) {
        int v;
        if (*s >= '0' && *s <= '9') v = *s - '0';
        else if (*s >= 'a' && *s <= 'f') v = *s - 'a' + 10;
        else if (*s >= 'A' && *s <= 'F') v = *s - 'A' + 10;
        else return -1;
        if (n >= 12) return -1;
        m[n / 2] = (uint8_t)((m[n / 2] << 4) | v);
    }
    static const uint8_t zero[6] = { 0 };
    if (n != 12 || (m[0] & 1) || memcmp(m, zero, 6) == 0) return -1;
    memcpy(mac, m, 6);
    return 0;
}

void wc_ncm_set_hap_identity(wc_ncm_t *n, const uint8_t pk[32], const char *pi)
{
    if (!n) return;
    if (pk) {
        memcpy(n->hap_pk, pk, 32);
        n->has_hap_pk = 1;
    }
    if (pi && pi[0]) {
        snprintf(n->hap_pi, sizeof n->hap_pi, "%s", pi);
    }
}

int wc_ncm_send_eth(wc_ncm_t *n, const uint8_t *eth, size_t eth_len)
{
    if (!n || !n->usb_tx || eth_len < 14 || eth_len > WC_NCM_MTU + 18) return -1;
    /* NTH16 (12B) + aligned NDP16 (16B: header 8B + entry 4B + zero terminator 4B) + div/rem-aligned eth frame */
    uint16_t align = (n->ndp_out_align >= 4 && n->ndp_out_align <= 64) ? n->ndp_out_align : 4;
    uint16_t div   = (n->ndp_out_div >= 1 && n->ndp_out_div <= 64) ? n->ndp_out_div : 4;
    uint16_t rem   = (n->ndp_out_rem < div) ? n->ndp_out_rem : 0;
    uint16_t ndp_off = (uint16_t)(((12U + align - 1U) / align) * align);
    uint16_t dat_off = (uint16_t)(ndp_off + 16U);
    /* USB CDC-NCM 1.0/1.1 sec 3.3.4: wNdpOutDivisor/Remainder align the payload AFTER the 14B Ethernet header! */
    while (((dat_off + 14U) % div) != rem) dat_off++;
    size_t total = (size_t)dat_off + eth_len;
    if (total > n->max_ntb_out || total > MAX_USB_BULK) return -1;

    uint8_t ntb[2048];
    if (total > sizeof ntb) return -1;
    memset(ntb, 0, dat_off);
    /* NTH16 */
    wr_le32(ntb + 0, NTH16_SIG);
    wr_le16(ntb + 4, 12);
    wr_le16(ntb + 6, n->ntb_seq++);
    wr_le16(ntb + 8, (uint16_t)total);
    wr_le16(ntb + 10, ndp_off);
    /* NDP16 */
    wr_le32(ntb + ndp_off + 0, NDP16_SIG);
    wr_le16(ntb + ndp_off + 4, 16);
    wr_le16(ntb + ndp_off + 6, 0);
    wr_le16(ntb + ndp_off + 8, dat_off);
    wr_le16(ntb + ndp_off + 10, (uint16_t)eth_len);
    memcpy(ntb + dat_off, eth, eth_len);
    int rc = n->usb_tx(n->usb_ctx, ntb, total);
    if (rc == 0) {
        if (++n->tx_ok_cnt == 1) {
            n->tx_open_ms = wc_mono_ms();
            wc_log("NCM TX first NTB16 OK (total=%u ndp_off=%u dat_off=%u ip_off=%u)",
                   (unsigned)total, ndp_off, dat_off, (unsigned)(dat_off + 14U));
        }
    } else if (++n->tx_err_cnt <= 5) {
        wc_log("NCM TX usb_tx failed rc=%d total=%u dat_off=%u (err #%u)", rc, (unsigned)total, dat_off, n->tx_err_cnt);
    }
    return rc;
}

static int send_ip6_pkt(wc_ncm_t *n, const uint8_t dst_mac[6], const uint8_t dst_ip6[16],
                        uint8_t nh, const uint8_t *payload, size_t plen)
{
    if (14 + 40 + plen > WC_NCM_MTU + 14) return -1;
    uint8_t eth[WC_NCM_MTU + 18];
    memcpy(eth + 0, dst_mac, 6);
    memcpy(eth + 6, n->local_mac, 6);
    wr_be16(eth + 12, ETH_P_IPV6);
    uint8_t *ip = eth + 14;
    ip[0] = 0x60; ip[1] = 0; ip[2] = 0; ip[3] = 0;
    wr_be16(ip + 4, (uint16_t)plen);
    ip[6] = nh;
    ip[7] = 255; /* hop limit 255 required by NDP/mDNS */
    memcpy(ip + 8, n->local_ip6, 16);
    memcpy(ip + 24, dst_ip6, 16);
    memcpy(ip + 40, payload, plen);
    return wc_ncm_send_eth(n, eth, 14 + 40 + plen);
}

static int send_tcp_raw(wc_ncm_t *n, const uint8_t dst_mac[6], const uint8_t dst_ip6[16],
                        uint16_t local_port, uint16_t peer_port,
                        uint32_t seq, uint32_t ack, uint8_t flags)
{
    uint8_t seg[20];
    memset(seg, 0, sizeof seg);
    wr_be16(seg + 0, local_port);
    wr_be16(seg + 2, peer_port);
    wr_be32(seg + 4, seq);
    wr_be32(seg + 8, ack);
    seg[12] = (20 / 4) << 4;
    seg[13] = flags;
    wr_be16(seg + 14, 0);
    uint16_t ck = ip6_checksum(n->local_ip6, dst_ip6, IP6_NH_TCP, seg, sizeof seg);
    wr_be16(seg + 16, ck);
    return send_ip6_pkt(n, dst_mac, dst_ip6, IP6_NH_TCP, seg, sizeof seg);
}

static int send_tcp_seg_at(wc_ncm_t *n, wc_tcp_conn_t *c, uint32_t seq, uint8_t flags,
                           const uint8_t *data, size_t dlen)
{
    if (20 + dlen > 1440) return -1;
    uint8_t seg[1460];
    memset(seg, 0, 20);
    wr_be16(seg + 0, c->local_port);
    wr_be16(seg + 2, c->peer_port);
    wr_be32(seg + 4, seq);
    wr_be32(seg + 8, c->rx_ack);
    seg[12] = (20 / 4) << 4;
    seg[13] = flags;
    wr_be16(seg + 14, 32768);
    if (dlen) memcpy(seg + 20, data, dlen);
    uint16_t ck = ip6_checksum(n->local_ip6, c->peer_ip6, IP6_NH_TCP, seg, 20 + dlen);
    wr_be16(seg + 16, ck);
    return send_ip6_pkt(n, c->peer_mac, c->peer_ip6, IP6_NH_TCP, seg, 20 + dlen);
}

static int tcp_flush_unsent(wc_ncm_t *n, wc_tcp_conn_t *c)
{
    while (c->tx_sent < c->tx_unacked) {
        if (c->tx_sent >= (size_t)c->peer_win) break; /* Respect peer TCP receive window */
        size_t win_avail = (size_t)c->peer_win - c->tx_sent;
        size_t unsent = c->tx_unacked - c->tx_sent;
        size_t chunk = (unsent < win_avail) ? unsent : win_avail;
        if (chunk > 1360) chunk = 1360;
        int rc = send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK | TCP_PSH, c->tx_buf + c->tx_sent, chunk);
        if (rc != 0) return rc;
        c->tx_sent += chunk;
        c->tx_seq += (uint32_t)chunk;
        c->tx_last_ms = wc_mono_ms();
    }
    return 0;
}

int wc_ncm_tcp_connect(wc_ncm_t *n, uint16_t peer_port)
{
    if (!n || !n->peer_known || peer_port == 0) return -1;
    int cid = -1;
    for (int i = 0; i < WC_NCM_MAX_TCP; i++) {
        if (!n->conns[i].used) { cid = i; break; }
    }
    if (cid < 0) return -1;
    wc_tcp_conn_t *c = &n->conns[cid];
    memset(c, 0, sizeof *c);
    c->used = 1;
    c->outbound = 1;
    memcpy(c->peer_ip6, n->peer_ip6, 16);
    memcpy(c->peer_mac, n->peer_mac, 6);
    c->peer_port = peer_port;
    c->local_port = n->next_ephem_port++;
    if (n->next_ephem_port < 49152 || n->next_ephem_port > 65000) n->next_ephem_port = 49152;
    c->tx_seq = 0x20000U + (uint32_t)(cid * 1000);
    c->tx_una_seq = c->tx_seq;
    c->peer_win = 16384;
    c->syn_pending = 1;
    c->rx_ack = 0;
    c->created_ms = wc_mono_ms();
    c->tx_last_ms = c->created_ms;
    c->established = 0;
    if (send_tcp_seg_at(n, c, c->tx_una_seq, TCP_SYN, NULL, 0) != 0) {
        c->used = 0;
        return -1;
    }
    c->tx_seq = c->tx_una_seq + 1;
    wc_log("NCM TCP outbound SYN sent: cid=%d local_port=%u -> peer_port=%u", cid, c->local_port, peer_port);
    return cid;
}

void wc_ncm_tcp_close(wc_ncm_t *n, int conn_id)
{
    if (!n || conn_id < 0 || conn_id >= WC_NCM_MAX_TCP || !n->conns[conn_id].used) return;
    wc_tcp_conn_t *c = &n->conns[conn_id];
    (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_RST, NULL, 0);
    c->used = 0;
    c->established = 0;
    c->closing = 0;
    c->tx_unacked = 0;
    c->tx_sent = 0;
    c->syn_pending = 0;
}

void wc_ncm_tcp_fin(wc_ncm_t *n, int conn_id)
{
    if (!n || conn_id < 0 || conn_id >= WC_NCM_MAX_TCP || !n->conns[conn_id].used) return;
    wc_tcp_conn_t *c = &n->conns[conn_id];
    if (c->established) {
        (void)tcp_flush_unsent(n, c);
        (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_FIN | TCP_ACK, NULL, 0);
        c->tx_seq++;
        c->established = 0;
        c->closing = 1;
        c->close_expire_ms = wc_mono_ms() + 2000ULL;
        c->tx_unacked = 0;
        c->tx_sent = 0;
        c->syn_pending = 0;
    } else {
        (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_RST, NULL, 0);
        c->used = 0;
        c->established = 0;
        c->closing = 0;
        c->tx_unacked = 0;
        c->tx_sent = 0;
        c->syn_pending = 0;
    }
}

int wc_ncm_tcp_send(wc_ncm_t *n, int conn_id, const uint8_t *data, size_t len)
{
    if (!n || conn_id < 0 || conn_id >= WC_NCM_MAX_TCP || !n->conns[conn_id].used || n->conns[conn_id].closing) return -1;
    if (len == 0) return 0;
    if (!data) return -1;
    wc_tcp_conn_t *c = &n->conns[conn_id];
    if (c->tx_unacked + len > WC_TCP_TX_WIN) return -1;
    size_t prev_unacked = c->tx_unacked;
    size_t prev_sent = c->tx_sent;
    uint32_t prev_seq = c->tx_seq;
    memcpy(c->tx_buf + c->tx_unacked, data, len);
    c->tx_unacked += len;
    if (c->tx_sent == 0) c->tx_last_ms = wc_mono_ms();
    int rc = tcp_flush_unsent(n, c);
    if (rc != 0 && c->tx_sent == prev_sent) {
        /* Nothing left the wire on fatal USB error -> roll back cleanly and signal caller */
        c->tx_unacked = prev_unacked;
        c->tx_seq = prev_seq;
        return -1;
    }
    return 0;
}

void wc_ncm_tcp_tick(wc_ncm_t *n, uint64_t now_ms)
{
    if (!n) return;
    for (int i = 0; i < WC_NCM_MAX_TCP; i++) {
        wc_tcp_conn_t *c = &n->conns[i];
        if (!c->used) continue;
        if (c->closing) {
            if (c->close_expire_ms == 0 || now_ms >= c->close_expire_ms) {
                c->used = 0;
                c->closing = 0;
            }
            continue;
        }
        uint64_t rto = 250ULL << (c->rto_cnt < 3 ? c->rto_cnt : 3);
        if (c->syn_pending) {
            if (!c->outbound && c->rto_cnt >= 5 && now_ms - c->tx_last_ms >= rto) {
                /* The iPhone never answered our SYN|ACK: free the slot so that it does not look connected */
                uint16_t lp = c->local_port;
                wc_log("NCM TCP handshake timed out: cid=%d peer_port=%u -> local_port=%u", i, c->peer_port, lp);
                wc_ncm_tcp_close(n, i);
                if (n->tcp_evt) n->tcp_evt(n->tcp_evt_ctx, i, lp, 0);
                continue;
            }
            if (c->tx_last_ms != 0 && (now_ms - c->tx_last_ms >= rto) && c->rto_cnt < 5) {
                uint8_t fl = c->outbound ? TCP_SYN : (TCP_SYN | TCP_ACK);
                if (send_tcp_seg_at(n, c, c->tx_una_seq, fl, NULL, 0) == 0) {
                    c->rto_cnt++;
                    c->tx_last_ms = now_ms;
                }
            }
            continue;
        }
        if (c->tx_unacked > 0 && c->tx_last_ms != 0 && (now_ms - c->tx_last_ms >= rto)) {
            if (c->rto_cnt >= 6) continue;
            if (c->tx_sent > 0) {
                size_t rlen = (c->tx_sent > 1360) ? 1360 : c->tx_sent;
                if (send_tcp_seg_at(n, c, c->tx_una_seq, TCP_ACK | TCP_PSH, c->tx_buf, rlen) == 0) {
                    c->rto_cnt++;
                    c->tx_last_ms = now_ms;
                }
            } else if (c->peer_win == 0) {
                /* RFC 9293 zero-window 1-byte persist probe */
                if (send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK | TCP_PSH, c->tx_buf, 1) == 0) {
                    c->tx_sent = 1;
                    c->tx_seq += 1;
                    c->rto_cnt++;
                    c->tx_last_ms = now_ms;
                }
            } else {
                (void)tcp_flush_unsent(n, c);
            }
        }
    }
}

static size_t dns_put_name(uint8_t *dst, size_t cap, const char *dot_name)
{
    size_t o = 0;
    const char *p = dot_name;
    while (*p) {
        const char *dot = strchr(p, '.');
        size_t l = dot ? (size_t)(dot - p) : strlen(p);
        if (l == 0 || l > 63 || o + 1 + l + 1 > cap) return 0;
        dst[o++] = (uint8_t)l;
        memcpy(dst + o, p, l);
        o += l;
        if (!dot) break;
        p = dot + 1;
    }
    if (o + 1 > cap) return 0;
    dst[o++] = 0;
    return o;
}

int wc_ncm_udp_send_peer(wc_ncm_t *n, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len)
{
    if (!n || !n->peer_known || len > 1400) return -1;
    uint8_t udp[1420];
    size_t ulen = 8 + len;
    wr_be16(udp + 0, sport);
    wr_be16(udp + 2, dport);
    wr_be16(udp + 4, (uint16_t)ulen);
    wr_be16(udp + 6, 0);
    if (len && data) memcpy(udp + 8, data, len);
    uint16_t ck = ip6_checksum(n->local_ip6, n->peer_ip6, IP6_NH_UDP, udp, ulen);
    wr_be16(udp + 6, ck ? ck : 0xFFFF);
    return send_ip6_pkt(n, n->peer_mac, n->peer_ip6, IP6_NH_UDP, udp, ulen);
}

static int send_mdns_svc(wc_ncm_t *n, const char *svc_type, const char *inst_name, uint16_t port)
{
    /* Multicast mDNS IPv6 ff02::fb -> MAC 33:33:00:00:00:fb, UDP 5353->5353 */
    static const uint8_t mdns_ip6[16] = { 0xFF, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0, 0xFB };
    static const uint8_t mdns_mac[6]  = { 0x33, 0x33, 0x00, 0x00, 0x00, 0xFB };
    uint8_t udp[1024];
    uint8_t *dns = udp + 8;
    memset(dns, 0, 12);
    dns[2] = 0x84; /* QR=1 AA=1 */
    wr_be16(dns + 6, 4); /* ANCOUNT=4: PTR, SRV, TXT, AAAA */
    size_t o = 12;

    /* 1. PTR svc_type -> inst_name */
    o += dns_put_name(dns + o, sizeof(udp) - 8 - o, svc_type);
    wr_be16(dns + o, 12); wr_be16(dns + o + 2, 1); wr_be32(dns + o + 4, 120); o += 8;
    uint8_t rdbuf[256];
    size_t rdl = dns_put_name(rdbuf, sizeof rdbuf, inst_name);
    wr_be16(dns + o, (uint16_t)rdl); o += 2;
    memcpy(dns + o, rdbuf, rdl); o += rdl;

    /* 2. SRV inst_name -> GenesisDH.local:port */
    o += dns_put_name(dns + o, sizeof(udp) - 8 - o, inst_name);
    wr_be16(dns + o, 33); wr_be16(dns + o + 2, 0x8001); wr_be32(dns + o + 4, 120); o += 8;
    size_t tgtl = dns_put_name(rdbuf + 6, sizeof(rdbuf) - 6, "GenesisDH.local");
    wr_be16(rdbuf + 0, 0); wr_be16(rdbuf + 2, 0); wr_be16(rdbuf + 4, port);
    wr_be16(dns + o, (uint16_t)(6 + tgtl)); o += 2;
    memcpy(dns + o, rdbuf, 6 + tgtl); o += 6 + tgtl;

    /* 3. TXT inst_name (RFC 6763 CarPlay HAP/CoreUtils capability keys: bit38 ON, bit14 FairPlay OFF) */
    o += dns_put_name(dns + o, sizeof(udp) - 8 - o, inst_name);
    wr_be16(dns + o, 16); wr_be16(dns + o + 2, 0x8001); wr_be32(dns + o + 4, 120); o += 8;
    char devid[32], pk_txt[80], pi_txt[64];
    /* Same accessory id as /info deviceID; the link MAC itself is assigned by the iPhone */
    snprintf(devid, sizeof devid, "deviceid=%s", n->hap_dev[0] ? n->hap_dev : WC_HAP_ACC_ID);
    char feat_txt[40], ver_txt[32];
    uint64_t feat = n->hap_features ? n->hap_features : WC_CARPLAY_FEATURES_U64;
    snprintf(feat_txt, sizeof feat_txt, "features=0x%08x,0x%x", (unsigned)(feat & 0xFFFFFFFFU), (unsigned)(feat >> 32));
    snprintf(ver_txt, sizeof ver_txt, "srcvers=%s", n->hap_srcvers[0] ? n->hap_srcvers : WC_AIRPLAY_SRCVERS);
    const char *txts[8];
    int ntxt = 0;
    txts[ntxt++] = devid;
    txts[ntxt++] = feat_txt;
    txts[ntxt++] = "flags=0x4";
    txts[ntxt++] = "model=DH92,1";
    txts[ntxt++] = ver_txt;
    txts[ntxt++] = "vv=2";
    if (n->has_hap_pk) {
        int po = snprintf(pk_txt, sizeof pk_txt, "pk=");
        for (int i = 0; i < 32 && po + 2 < (int)sizeof pk_txt; i++)
            po += snprintf(pk_txt + po, sizeof(pk_txt) - (size_t)po, "%02x", n->hap_pk[i]);
        txts[ntxt++] = pk_txt;
    }
    if (n->hap_pi[0]) {
        snprintf(pi_txt, sizeof pi_txt, "pi=%s", n->hap_pi);
        txts[ntxt++] = pi_txt;
    }
    size_t to = 0;
    for (int i = 0; i < ntxt; i++) {
        size_t l = strlen(txts[i]);
        rdbuf[to++] = (uint8_t)l;
        memcpy(rdbuf + to, txts[i], l);
        to += l;
    }
    wr_be16(dns + o, (uint16_t)to); o += 2;
    memcpy(dns + o, rdbuf, to); o += to;

    /* 4. AAAA GenesisDH.local -> local_ip6 */
    o += dns_put_name(dns + o, sizeof(udp) - 8 - o, "GenesisDH.local");
    wr_be16(dns + o, 28); wr_be16(dns + o + 2, 0x8001); wr_be32(dns + o + 4, 120); o += 8;
    wr_be16(dns + o, 16); o += 2;
    memcpy(dns + o, n->local_ip6, 16); o += 16;

    size_t ulen = 8 + o;
    wr_be16(udp + 0, 5353);
    wr_be16(udp + 2, 5353);
    wr_be16(udp + 4, (uint16_t)ulen);
    wr_be16(udp + 6, 0);
    uint16_t ck = ip6_checksum(n->local_ip6, mdns_ip6, IP6_NH_UDP, udp, ulen);
    wr_be16(udp + 6, ck ? ck : 0xFFFF);
    return send_ip6_pkt(n, mdns_mac, mdns_ip6, IP6_NH_UDP, udp, ulen);
}

static int send_mdns_query(wc_ncm_t *n, const char *qname, uint16_t qtype)
{
    static const uint8_t mdns_ip6[16] = { 0xFF, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0, 0xFB };
    static const uint8_t mdns_mac[6]  = { 0x33, 0x33, 0x00, 0x00, 0x00, 0xFB };
    uint8_t udp[256];
    uint8_t *dns = udp + 8;
    memset(dns, 0, 12);
    wr_be16(dns + 4, 1); /* QDCOUNT=1 */
    size_t o = 12;
    o += dns_put_name(dns + o, sizeof(udp) - 8 - o, qname);
    wr_be16(dns + o, qtype);
    wr_be16(dns + o + 2, 1); /* IN */
    o += 4;
    size_t ulen = 8 + o;
    wr_be16(udp + 0, 5353); wr_be16(udp + 2, 5353);
    wr_be16(udp + 4, (uint16_t)ulen); wr_be16(udp + 6, 0);
    uint16_t ck = ip6_checksum(n->local_ip6, mdns_ip6, IP6_NH_UDP, udp, ulen);
    wr_be16(udp + 6, ck ? ck : 0xFFFF);
    return send_ip6_pkt(n, mdns_mac, mdns_ip6, IP6_NH_UDP, udp, ulen);
}

int wc_ncm_send_mdns_announce(wc_ncm_t *n, uint16_t airplay_port)
{
    /* Advertise _airplay._tcp.local (receiver) + query phone's _carplay-ctrl._tcp.local! */
    int r1 = send_mdns_svc(n, "_airplay._tcp.local", "GenesisDH._airplay._tcp.local", airplay_port);
    int r2 = send_mdns_query(n, "_carplay-ctrl._tcp.local", 12); /* PTR */
    return (r1 == 0 && r2 == 0) ? 0 : -1;
}

static void handle_icmpv6(wc_ncm_t *n, const uint8_t src_mac[6], const uint8_t src_ip6[16],
                          const uint8_t *icmp, size_t ilen)
{
    if (ilen < 8) return;
    uint8_t type = icmp[0];
    if (type == 133 && ilen >= 8) { /* Router Solicitation -> minimal Router Advertisement (134) */
        n->rx_icmp_other_cnt++;
        static const uint8_t unspec[16] = { 0 };
        static const uint8_t all_nodes_ip6[16] = { 0xFF, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0, 0x01 };
        static const uint8_t all_nodes_mac[6]  = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
        int is_unspec = (memcmp(src_ip6, unspec, 16) == 0);
        const uint8_t *dst_ip6 = is_unspec ? all_nodes_ip6 : src_ip6;
        const uint8_t *dst_mac = is_unspec ? all_nodes_mac : src_mac;
        uint8_t ra[24];
        memset(ra, 0, sizeof ra);
        ra[0] = 134; ra[1] = 0;
        ra[4] = 64;  /* Cur Hop Limit */
        ra[16] = 1; ra[17] = 1; /* Source Link-Layer Address option */
        memcpy(ra + 18, n->local_mac, 6);
        uint16_t ck = ip6_checksum(n->local_ip6, dst_ip6, IP6_NH_ICMPV6, ra, sizeof ra);
        wr_be16(ra + 2, ck);
        send_ip6_pkt(n, dst_mac, dst_ip6, IP6_NH_ICMPV6, ra, sizeof ra);
    } else if (type == 135 && ilen >= 24) { /* Neighbor Solicitation -> Neighbor Advertisement (136) */
        n->rx_ns_cnt++;
        static const uint8_t unspec[16] = { 0 };
        static const uint8_t all_nodes_ip6[16] = { 0xFF, 0x02, 0,0,0,0,0,0,0,0,0,0,0,0,0, 0x01 };
        static const uint8_t all_nodes_mac[6]  = { 0x33, 0x33, 0x00, 0x00, 0x00, 0x01 };
        const uint8_t *target = icmp + 8;
        int match = (memcmp(target, n->local_ip6, 16) == 0);
        if (++n->diag_logs <= 40) {
            wc_log("NCM RX ICMPv6 NS target=%02x%02x::%02x%02x:%02x%02x:%02x%02x:%02x%02x match_local=%d",
                   target[0], target[1], target[8], target[9], target[10], target[11],
                   target[12], target[13], target[14], target[15], match);
        }
        if (!match) return;
        int is_unspec = (memcmp(src_ip6, unspec, 16) == 0);
        const uint8_t *dst_ip6 = is_unspec ? all_nodes_ip6 : src_ip6;
        const uint8_t *dst_mac = is_unspec ? all_nodes_mac : src_mac;
        uint8_t na[32];
        memset(na, 0, sizeof na);
        na[0] = 136; na[1] = 0;
        na[4] = is_unspec ? 0x20 : 0x60; /* RFC 4861: Solicited=0 for DAD/unspecified source */
        memcpy(na + 8, n->local_ip6, 16);
        na[24] = 2; na[25] = 1; /* Target Link-Layer Address option */
        memcpy(na + 26, n->local_mac, 6);
        uint16_t ck = ip6_checksum(n->local_ip6, dst_ip6, IP6_NH_ICMPV6, na, sizeof na);
        wr_be16(na + 2, ck);
        send_ip6_pkt(n, dst_mac, dst_ip6, IP6_NH_ICMPV6, na, sizeof na);
    } else if (type == 128) { /* Echo Request -> Echo Reply (129) */
        n->rx_icmp_other_cnt++;
        if (ilen > 1400) return;
        uint8_t rep[1400];
        memcpy(rep, icmp, ilen);
        rep[0] = 129; rep[2] = 0; rep[3] = 0;
        uint16_t ck = ip6_checksum(n->local_ip6, src_ip6, IP6_NH_ICMPV6, rep, ilen);
        wr_be16(rep + 2, ck);
        send_ip6_pkt(n, src_mac, src_ip6, IP6_NH_ICMPV6, rep, ilen);
    } else {
        n->rx_icmp_other_cnt++;
        if (++n->diag_logs <= 40) {
            wc_log("NCM RX ICMPv6 type=%u code=%u len=%u", type, icmp[1], (unsigned)ilen);
        }
    }
}

static void handle_tcp(wc_ncm_t *n, const uint8_t src_mac[6],
                       const uint8_t src_ip6[16], const uint8_t dst_ip6[16],
                       const uint8_t *tcp, size_t tlen)
{
    static const uint8_t unspec[16] = { 0 };
    if (tlen < 20) return;
    /* Only process unicast TCP segments addressed to our link-local IPv6 with valid checksum */
    if (memcmp(dst_ip6, n->local_ip6, 16) != 0) return;
    if (src_ip6[0] == 0xFF || memcmp(src_ip6, unspec, 16) == 0) return;
    if (ip6_checksum(src_ip6, dst_ip6, IP6_NH_TCP, tcp, tlen) != 0) {
        n->rx_drop_cnt++;
        return;
    }
    uint16_t sport = rd_be16(tcp + 0);
    uint16_t dport = rd_be16(tcp + 2);
    uint32_t seq   = rd_be32(tcp + 4);
    uint32_t seg_ack = rd_be32(tcp + 8);
    uint8_t doff   = (uint8_t)((tcp[12] >> 4) * 4);
    uint8_t flags  = tcp[13];
    if (doff < 20 || doff > tlen) return;
    const uint8_t *data = tcp + doff;
    size_t dlen = tlen - doff;

    int cid = -1, free_id = -1, closing_id = -1;
    for (int i = 0; i < WC_NCM_MAX_TCP; i++) {
        if (n->conns[i].used) {
            if (n->conns[i].peer_port == sport && n->conns[i].local_port == dport &&
                memcmp(n->conns[i].peer_ip6, src_ip6, 16) == 0) {
                cid = i; break;
            }
            if (n->conns[i].closing && closing_id < 0) closing_id = i;
        } else if (free_id < 0) {
            free_id = i;
        }
    }

    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        n->rx_syn_cnt++;
        if (dport == 7000) n->rtsp_syn_ms = wc_mono_ms();
        if (cid >= 0 && !n->conns[cid].closing) {
            wc_tcp_conn_t *ec = &n->conns[cid];
            /* Duplicate SYN retransmission: re-send SYN|ACK without resetting active session! */
            if (ec->syn_pending && (seq + 1 == ec->rx_ack)) {
                (void)send_tcp_seg_at(n, ec, ec->tx_una_seq, TCP_SYN | TCP_ACK, NULL, 0);
            }
            return;
        }
        if (cid < 0) cid = (free_id >= 0) ? free_id : closing_id;
        if (cid < 0) {
            (void)send_tcp_raw(n, src_mac, src_ip6, dport, sport, 0, seq + 1, TCP_RST | TCP_ACK);
            return;
        }
        wc_tcp_conn_t *c = &n->conns[cid];
        memset(c, 0, sizeof *c);
        c->used = 1;
        memcpy(c->peer_ip6, src_ip6, 16);
        memcpy(c->peer_mac, src_mac, 6);
        c->peer_port = sport;
        c->local_port = dport;
        c->tx_seq = 0x10000U + (uint32_t)(cid * 1000);
        c->tx_una_seq = c->tx_seq;
        c->rx_ack = seq + 1;
        c->peer_win = rd_be16(tcp + 14);
        if (c->peer_win == 0) c->peer_win = 16384;
        c->syn_pending = 1;
        c->tx_last_ms = wc_mono_ms();
        c->established = 1;
        wc_log("NCM TCP SYN accepted: cid=%d peer_port=%u -> local_port=%u", cid, sport, dport);
        if (n->tcp_evt) n->tcp_evt(n->tcp_evt_ctx, cid, dport, 1);
        (void)send_tcp_seg_at(n, c, c->tx_una_seq, TCP_SYN | TCP_ACK, NULL, 0);
        c->tx_seq = c->tx_una_seq + 1;
        return;
    }
    n->rx_tcp_non_syn_cnt++;
    if (cid < 0) {
        /* RFC 9293 sec 3.5.2 stateless RST for unknown/stale connections (NEVER reply RST to RST!) */
        if (flags & TCP_RST) return;
        uint8_t rfl;
        uint32_t rseq, rack;
        if (flags & TCP_ACK) {
            rfl = TCP_RST;
            rseq = seg_ack;
            rack = 0;
        } else {
            rfl = TCP_RST | TCP_ACK;
            rseq = 0;
            rack = seq + (uint32_t)dlen + ((flags & TCP_SYN) ? 1U : 0U) + ((flags & TCP_FIN) ? 1U : 0U);
        }
        int rrc = send_tcp_raw(n, src_mac, src_ip6, dport, sport, rseq, rack, rfl);
        if (++n->unknown_tcp_logs <= 20) {
            wc_log("NCM TCP unknown conn %u->%u flags=0x%02x seq=%u ack=%u dlen=%u -> RFC9293 RST (rfl=0x%02x rseq=%u rack=%u rc=%d)",
                   sport, dport, flags, seq, seg_ack, (unsigned)dlen, rfl, rseq, rack, rrc);
        }
        return;
    }
    wc_tcp_conn_t *c = &n->conns[cid];
    if (c->closing) {
        if (flags & TCP_RST) {
            c->used = 0;
            c->closing = 0;
            return;
        }
        if (flags & TCP_FIN) {
            uint32_t fin_end = seq + (uint32_t)dlen + 1U;
            if ((int32_t)(fin_end - c->rx_ack) > 0) c->rx_ack = fin_end;
            (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK, NULL, 0);
        }
        return;
    }
    if (flags & TCP_RST) {
        c->used = 0;
        c->closing = 0;
        c->tx_unacked = 0;
        c->tx_sent = 0;
        c->syn_pending = 0;
        if (n->tcp_evt) n->tcp_evt(n->tcp_evt_ctx, cid, c->outbound ? c->peer_port : dport, 0);
        return;
    }
    if (c->outbound && !c->established && (flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
        c->syn_pending = 0;
        c->tx_una_seq = c->tx_seq;
        c->rx_ack = seq + 1;
        c->peer_win = rd_be16(tcp + 14);
        if (c->peer_win == 0) c->peer_win = 16384;
        c->established = 1;
        (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK, NULL, 0);
        wc_log("NCM TCP outbound established: cid=%d peer_port=%u", cid, c->peer_port);
        if (n->tcp_evt) n->tcp_evt(n->tcp_evt_ctx, cid, c->peer_port, 1);
        return;
    }

    c->peer_win = rd_be16(tcp + 14);
    if (flags & TCP_ACK) {
        uint32_t ack = rd_be32(tcp + 8);
        int32_t delta = (int32_t)(ack - c->tx_una_seq);
        if (c->syn_pending && delta >= 1) {
            c->syn_pending = 0;
            if (!c->outbound && c->local_port == 7000) n->rtsp_hs_cnt++;
            c->tx_una_seq += 1;
            delta -= 1;
            c->rto_cnt = 0;
            c->dup_acks = 0;
        }
        if (delta > 0 && (size_t)delta <= c->tx_sent) {
            size_t rem = c->tx_unacked - (size_t)delta;
            if (rem > 0) memmove(c->tx_buf, c->tx_buf + delta, rem);
            c->tx_unacked = rem;
            c->tx_sent -= (size_t)delta;
            c->tx_una_seq += (uint32_t)delta;
            c->dup_acks = 0;
            c->rto_cnt = 0;
            c->tx_last_ms = wc_mono_ms();
            if (c->tx_sent < c->tx_unacked) (void)tcp_flush_unsent(n, c);
        } else if (delta == 0 && dlen == 0 && !(flags & (TCP_SYN | TCP_FIN)) && c->tx_sent > 0) {
            if (++c->dup_acks == 3) {
                size_t rlen = (c->tx_sent > 1360) ? 1360 : c->tx_sent;
                (void)send_tcp_seg_at(n, c, c->tx_una_seq, TCP_ACK | TCP_PSH, c->tx_buf, rlen);
                c->tx_last_ms = wc_mono_ms();
            }
        }
    }

    if (dlen > 0) {
        if (seq == c->rx_ack) {
            c->rx_ack += (uint32_t)dlen;
            (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK, NULL, 0);
            if (n->tcp_rx) n->tcp_rx(n->tcp_ctx, cid, c->outbound ? c->peer_port : dport, data, dlen);
        } else if ((int32_t)(c->rx_ack - seq) > 0 && (uint32_t)(c->rx_ack - seq) < (uint32_t)dlen) {
            /* Trim overlapping TCP retransmission prefix cleanly */
            uint32_t skip = c->rx_ack - seq;
            size_t rem = dlen - skip;
            c->rx_ack += (uint32_t)rem;
            (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK, NULL, 0);
            if (n->tcp_rx) n->tcp_rx(n->tcp_ctx, cid, c->outbound ? c->peer_port : dport, data + skip, rem);
        } else {
            if (++n->ooo_tcp_cnt <= 5) {
                wc_log("NCM TCP OOO dport=%u got_seq=%u want_ack=%u dlen=%u", dport, seq, c->rx_ack, (unsigned)dlen);
            }
            (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_ACK, NULL, 0);
        }
    }
    if ((flags & TCP_FIN) && (seq + (uint32_t)dlen == c->rx_ack)) {
        c->rx_ack++;
        (void)send_tcp_seg_at(n, c, c->tx_seq, TCP_FIN | TCP_ACK, NULL, 0);
        c->tx_seq++;
        c->established = 0;
        c->closing = 1;
        c->close_expire_ms = wc_mono_ms() + 2000ULL;
        c->tx_unacked = 0;
        c->tx_sent = 0;
        if (n->tcp_evt) n->tcp_evt(n->tcp_evt_ctx, cid, c->outbound ? c->peer_port : dport, 0);
    }
}

static size_t dns_read_name(const uint8_t *dns, size_t dlen, size_t off, char *out, size_t cap)
{
    size_t cur = off, end_off = 0, o = 0;
    int jumped = 0, hops = 0;
    if (cap) out[0] = 0;
    while (cur < dlen && hops < 8) {
        uint8_t l = dns[cur];
        if (l == 0) {
            if (!jumped) end_off = cur + 1;
            break;
        }
        if ((l & 0xC0) == 0xC0) {
            if (cur + 1 >= dlen) return dlen;
            if (!jumped) end_off = cur + 2;
            cur = ((size_t)(l & 0x3F) << 8) | dns[cur + 1];
            jumped = 1;
            hops++;
            continue;
        }
        cur++;
        if (cur + l > dlen) return dlen;
        if (o && o + 1 < cap) out[o++] = '.';
        for (uint8_t i = 0; i < l && o + 1 < cap; i++) out[o++] = (char)dns[cur + i];
        cur += l;
    }
    if (cap) out[o] = 0;
    return end_off ? end_off : dlen;
}

static void handle_eth_frame(wc_ncm_t *n, const uint8_t *eth, size_t len)
{
    if (len < 14) { n->rx_drop_cnt++; return; }
    uint16_t et = rd_be16(eth + 12);
    if (et != ETH_P_IPV6) {
        if (et == 0x0800) {
            n->rx_ipv4_cnt++;
            if (len >= 34 && ++n->diag_logs <= 40) {
                uint8_t ihl = (uint8_t)((eth[14] & 0x0F) * 4);
                uint8_t proto = eth[14 + 9];
                uint16_t sp = 0, dp = 0;
                if (ihl >= 20 && 14 + (size_t)ihl + 4 <= len && (proto == 6 || proto == 17)) {
                    sp = rd_be16(eth + 14 + ihl);
                    dp = rd_be16(eth + 14 + ihl + 2);
                }
                wc_log("NCM RX IPv4 proto=%u %u->%u len=%u", proto, sp, dp, (unsigned)len);
            }
        } else if (et == 0x0806) {
            n->rx_arp_cnt++;
        } else {
            n->rx_other_cnt++;
            if (!n->non_ip6_logged) {
                wc_log("NCM RX non-IPv6 ethertype=0x%04x len=%u", et, (unsigned)len);
                n->non_ip6_logged = 1;
            }
        }
        return;
    }
    if (len < 14 + 40) { n->rx_drop_cnt++; return; }
    const uint8_t *src_mac = eth + 6;
    const uint8_t *ip = eth + 14;
    if ((ip[0] >> 4) != 6) { n->rx_drop_cnt++; return; }
    uint16_t plen = rd_be16(ip + 4);
    uint8_t nh = ip[6];
    if (14 + 40 + (size_t)plen > len) { n->rx_drop_cnt++; return; }
    const uint8_t *src_ip6 = ip + 8;
    const uint8_t *dst_ip6 = ip + 24;
    const uint8_t *payload = ip + 40;

    if (!n->peer_known && src_ip6[0] == 0xFE && src_ip6[1] == 0x80) {
        memcpy(n->peer_mac, src_mac, 6);
        memcpy(n->peer_ip6, src_ip6, 16);
        n->peer_known = 1;
        wc_log("NCM peer IPv6 discovered: mac=%02x:%02x:%02x:%02x:%02x:%02x",
               src_mac[0], src_mac[1], src_mac[2], src_mac[3], src_mac[4], src_mac[5]);
    }
    if (nh == IP6_NH_ICMPV6) {
        handle_icmpv6(n, src_mac, src_ip6, payload, plen);
    } else if (nh == IP6_NH_TCP) {
        handle_tcp(n, src_mac, src_ip6, dst_ip6, payload, plen);
    } else if (nh == IP6_NH_UDP && plen >= 8) {
        uint16_t sp = rd_be16(payload + 0);
        uint16_t dp = rd_be16(payload + 2);
        uint16_t ul = rd_be16(payload + 4);
        if (ul < 8 || ul > plen) { n->rx_drop_cnt++; return; }
        if (dp == 5353 && ul >= 20) {
            n->rx_mdns_cnt++;
            const uint8_t *dns = payload + 8;
            size_t dlen = ul - 8;
            int is_resp = (dns[2] & 0x80) != 0;
            uint16_t qd = rd_be16(dns + 4), an = rd_be16(dns + 6), ns = rd_be16(dns + 8), ar = rd_be16(dns + 10);
            if (!is_resp) {
                char qname[192] = "-";
                uint16_t qtype = 0;
                if (qd > 0 && dlen > 12) {
                    size_t qo = dns_read_name(dns, dlen, 12, qname, sizeof qname);
                    if (qo + 2 <= dlen) qtype = rd_be16(dns + qo);
                }
                int arc = wc_ncm_send_mdns_announce(n, 7000);
                if (++n->mdns_rx_logs <= 20) {
                    const char *qdisp = strchr(qname, '_');
                    wc_log("NCM mDNS query RX (%uB qd=%u q0='%s' qt=%u) -> announce rc=%d",
                           (unsigned)dlen, qd, qdisp ? qdisp : qname, qtype, arc);
                }
            } else {
                char rr_name[192];
                char rr_sum[220] = "";
                size_t o = 12;
                for (uint16_t i = 0; i < qd && o < dlen; i++) {
                    o = dns_read_name(dns, dlen, o, rr_name, sizeof rr_name);
                    o += 4;
                }
                uint16_t total_rr = (uint16_t)(an + ns + ar);
                for (uint16_t i = 0; i < total_rr && o < dlen; i++) {
                    o = dns_read_name(dns, dlen, o, rr_name, sizeof rr_name);
                    if (o + 10 > dlen) break;
                    uint16_t rtype = rd_be16(dns + o);
                    uint16_t rdlen = rd_be16(dns + o + 8);
                    o += 10;
                    if (o + rdlen > dlen) break;
                    if (i < 6 && strlen(rr_sum) < 170) {
                        const char *svc = strchr(rr_name, '_');
                        char ent[64];
                        snprintf(ent, sizeof ent, "%s%s(%u)", rr_sum[0] ? "," : "",
                                 svc ? svc : "host", rtype);
                        strncat(rr_sum, ent, sizeof(rr_sum) - strlen(rr_sum) - 1);
                    }
                    if (rtype == 33 && rdlen >= 6 && strstr(rr_name, "_carplay-ctrl") != NULL) { /* SRV */
                        uint16_t srv_port = rd_be16(dns + o + 4);
                        wc_log("NCM mDNS discovered phone %s SRV port=%u", rr_name, srv_port);
                        if (srv_port > 0 && n->ctrl_srv_cb) {
                            n->ctrl_srv_cb(n->ctrl_srv_ctx, srv_port);
                        }
                    }
                    o += rdlen;
                }
                if (++n->mdns_rx_logs <= 20) {
                    wc_log("NCM mDNS response RX (%uB qd=%u an=%u ns=%u ar=%u rrs=[%s])",
                           (unsigned)dlen, qd, an, ns, ar, rr_sum);
                }
            }
        } else {
            n->rx_udp_other_cnt++;
            if (++n->diag_logs <= 40) {
                wc_log("NCM RX IPv6 UDP %u->%u len=%u", sp, dp, ul);
            }
        }
        if (n->udp_rx) {
            n->udp_rx(n->udp_ctx, sp, dp, payload + 8, ul - 8);
        }
    } else {
        n->rx_other_cnt++;
        if (++n->diag_logs <= 40) {
            wc_log("NCM RX IPv6 nh=%u plen=%u", nh, plen);
        }
    }
}

int wc_ncm_on_ntb(wc_ncm_t *n, const uint8_t *ntb, size_t len)
{
    if (!n || !ntb || len == 0) return -1;
    n->rx_usb_cnt++;
    if (len < 12 || rd_le32(ntb + 0) != NTH16_SIG) {
        if (++n->rx_bad_cnt <= 5) {
            char hx[64] = "";
            for (size_t i = 0; i < len && i < 16; i++) {
                char b[4]; snprintf(b, sizeof b, "%02x ", ntb[i]);
                strncat(hx, b, sizeof(hx) - strlen(hx) - 1);
            }
            wc_log("NCM RX rejected non-NTH16 len=%u head=[%s]", (unsigned)len, hx);
        }
        return -1;
    }
    size_t block_len = rd_le16(ntb + 8);
    if (block_len == 0) block_len = len; /* Per CDC-NCM spec: 0 means full USB transfer length */
    uint16_t ndp_off = rd_le16(ntb + 10);
    if (block_len > len || ndp_off < 12) {
        if (++n->rx_bad_cnt <= 5) {
            wc_log("NCM RX malformed NTH16 len=%u block_len=%u ndp_off=%u", (unsigned)len, (unsigned)block_len, ndp_off);
        }
        return -1;
    }

    n->rx_ntb_cnt++;
    if (n->rx_ntb_cnt == 1) {
        wc_log("NCM RX first NTB16 len=%u block_len=%u", (unsigned)len, (unsigned)block_len);
    }
    int frames = 0;
    for (int hops = 0; ndp_off != 0 && hops < 16; hops++) {
        if ((size_t)ndp_off + 12 > block_len) break;
        uint32_t sig = rd_le32(ntb + ndp_off);
        if (sig != NDP16_SIG && sig != 0x314D434EU) break; /* NCM0 or NCM1 */
        uint16_t ndp_len = rd_le16(ntb + ndp_off + 4);
        uint16_t next_ndp = rd_le16(ntb + ndp_off + 6);
        if (ndp_len < 12 || (size_t)ndp_off + ndp_len > block_len) break;
        for (size_t o = (size_t)ndp_off + 8; o + 4 <= (size_t)ndp_off + ndp_len; o += 4) {
            uint16_t d_idx = rd_le16(ntb + o);
            uint16_t d_len = rd_le16(ntb + o + 2);
            if (d_idx == 0 && d_len == 0) break;
            if ((size_t)d_idx + d_len <= block_len) {
                n->rx_eth_cnt++;
                handle_eth_frame(n, ntb + d_idx, d_len);
                frames++;
            }
        }
        ndp_off = next_ndp;
    }
    return frames;
}

/* ---------- Offline Self-Test: NTB16 + IPv6 NDP + mDNS + TCP Handshake + Data ---------- */
typedef struct {
    int tx_count;
    uint8_t last_ntb[2048];
    size_t last_len;
    char rx_tcp[128];
} ncm_mock_t;

static int mock_ncm_tx(void *ctx, const uint8_t *ntb, size_t len)
{
    ncm_mock_t *m = (ncm_mock_t *)ctx;
    m->tx_count++;
    if (len <= sizeof m->last_ntb) {
        memcpy(m->last_ntb, ntb, len);
        m->last_len = len;
    }
    return 0;
}

static void mock_tcp_rx(void *ctx, int cid, uint16_t dport, const uint8_t *data, size_t len)
{
    (void)cid; (void)dport;
    ncm_mock_t *m = (ncm_mock_t *)ctx;
    size_t cp = (len < sizeof(m->rx_tcp) - 1) ? len : (sizeof(m->rx_tcp) - 1);
    memcpy(m->rx_tcp, data, cp);
    m->rx_tcp[cp] = 0;
}

int wc_ncm_selftest(void)
{
    {
        /* Header + Union + Ethernet(iMACAddress=#18) + NCM functional descriptors */
        static const uint8_t fd[] = { 5,0x24,0,0x10,1, 5,0x24,6,2,3, 13,0x24,0x0F,18,0,0,0,0,0x8E,0x3E,0,0,0, 6,0x24,0x1A,0,1,0x3B };
        static const uint8_t want[6] = { 0x82, 0x9B, 0xDE, 0x3A, 0x04, 0xEB };
        uint8_t m[6] = { 0 };
        if (wc_ncm_ether_mac_index(fd, sizeof fd) != 18 || wc_ncm_ether_mac_index(fd, 12) != 0 ||
            wc_ncm_ether_mac_index(NULL, 0) != 0) return -40;
        if (wc_ncm_parse_mac12("829bDE3A04eb", m) != 0 || memcmp(m, want, 6) != 0) return -41;
        if (wc_ncm_parse_mac12("829bde3a04e", m) == 0 || wc_ncm_parse_mac12("829bde3a04ebf", m) == 0 ||
            wc_ncm_parse_mac12("839bde3a04eb", m) == 0 || wc_ncm_parse_mac12("000000000000", m) == 0 ||
            wc_ncm_parse_mac12("829bde3a04zz", m) == 0 || wc_ncm_parse_mac12("", m) == 0) return -42;
    }
    static const uint8_t hu_mac[6] = { 0x02, 0x44, 0x48, 0x00, 0x01, 0x02 };
    static const uint8_t ph_mac[6] = { 0x02, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE };
    uint8_t ph_ip6[16];
    mac_to_eui64_ll(ph_mac, ph_ip6);

    ncm_mock_t mk;
    memset(&mk, 0, sizeof mk);
    wc_ncm_t n;
    wc_ncm_init(&n, hu_mac, 16384, mock_ncm_tx, &mk, mock_tcp_rx, &mk, NULL, NULL);

    /* 1. mDNS announce packs valid NTB16 <= 16384B for both _airplay._tcp & _carplay-ctrl._tcp */
    if (wc_ncm_send_mdns_announce(&n, 7000) != 0 || mk.tx_count != 2 || rd_le32(mk.last_ntb) != NTH16_SIG)
        return -1;

    /* 2. Build a phone -> HU TCP SYN wrapped in NTB16 and feed wc_ncm_on_ntb */
    wc_ncm_t peer;
    ncm_mock_t pmk;
    memset(&pmk, 0, sizeof pmk);
    wc_ncm_init(&peer, ph_mac, 16384, mock_ncm_tx, &pmk, NULL, NULL, NULL, NULL);

    uint8_t syn_seg[20];
    memset(syn_seg, 0, sizeof syn_seg);
    wr_be16(syn_seg + 0, 50000);
    wr_be16(syn_seg + 2, 7000);
    wr_be32(syn_seg + 4, 100);
    syn_seg[12] = (20 / 4) << 4;
    syn_seg[13] = TCP_SYN;
    wr_be16(syn_seg + 14, 16384);
    wr_be16(syn_seg + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, syn_seg, 20));
    send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, syn_seg, 20);
    if (wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len) != 1 || !n.conns[0].established)
        return -2;

    /* 3. Phone sends "GET /info" over established TCP -> HU receives exact bytes */
    const char *req = "GET /info RTSP/1.0\r\n";
    uint8_t dseg[64];
    memset(dseg, 0, 20);
    wr_be16(dseg + 0, 50000);
    wr_be16(dseg + 2, 7000);
    wr_be32(dseg + 4, 101);
    wr_be32(dseg + 8, n.conns[0].tx_seq);
    dseg[12] = (20 / 4) << 4;
    dseg[13] = TCP_ACK | TCP_PSH;
    wr_be16(dseg + 14, 16384);
    memcpy(dseg + 20, req, strlen(req));
    wr_be16(dseg + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, dseg, 20 + strlen(req)));
    send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, dseg, 20 + strlen(req));
    if (wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len) != 1 || strcmp(mk.rx_tcp, req) != 0)
        return -3;

    /* 4. Independent CDC-NCM 1.0 sec 3.3.4 payload-offset alignment checks ((dat_off + 14) % div == rem):
     *    With ndp_off=12, ndp_len=16 (end=28):
     *    - div=4, rem=0 -> dat_off=30 (IP header at 44, 44 % 4 == 0)
     *    - div=4, rem=2 -> dat_off=28 (IP header at 42, 42 % 4 == 2) */
    wc_ncm_set_tx_params(&n, 16384, 4, 0, 4);
    if (wc_ncm_tcp_send(&n, 0, (const uint8_t *)"RTSP/1.0 200 OK\r\n", 17) != 0)
        return -4;
    if (rd_le16(mk.last_ntb + rd_le16(mk.last_ntb + 10) + 8) != 30U)
        return -5;
    wc_ncm_set_tx_params(&n, 16384, 4, 2, 4);
    if (wc_ncm_tcp_send(&n, 0, (const uint8_t *)"RTSP/1.0 200 OK\r\n", 17) != 0)
        return -6;
    if (rd_le16(mk.last_ntb + rd_le16(mk.last_ntb + 10) + 8) != 28U)
        return -7;

    /* 5. Verify TCP unacked queue + 3x Dup-ACK fast retransmit + full ACK drain */
    if (n.conns[0].tx_unacked != 34 || n.conns[0].tx_sent != 34)
        return -8;
    int prev_tx = mk.tx_count;
    for (int da = 0; da < 3; da++) {
        uint8_t ack_seg[20];
        memset(ack_seg, 0, 20);
        wr_be16(ack_seg + 0, 50000);
        wr_be16(ack_seg + 2, 7000);
        wr_be32(ack_seg + 4, 101 + (uint32_t)strlen(req));
        wr_be32(ack_seg + 8, n.conns[0].tx_una_seq);
        ack_seg[12] = (20 / 4) << 4;
        ack_seg[13] = TCP_ACK;
        wr_be16(ack_seg + 14, 16384);
        wr_be16(ack_seg + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, ack_seg, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, ack_seg, 20);
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
    }
    if (mk.tx_count != prev_tx + 1) /* 3rd dup-ACK triggered exact 1 fast retransmit */
        return -9;
    {
        uint8_t ack_all[20];
        memset(ack_all, 0, 20);
        wr_be16(ack_all + 0, 50000);
        wr_be16(ack_all + 2, 7000);
        wr_be32(ack_all + 4, 101 + (uint32_t)strlen(req));
        wr_be32(ack_all + 8, n.conns[0].tx_seq);
        ack_all[12] = (20 / 4) << 4;
        ack_all[13] = TCP_ACK;
        wr_be16(ack_all + 14, 16384);
        wr_be16(ack_all + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, ack_all, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, ack_all, 20);
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
    }
    if (n.conns[0].tx_unacked != 0 || n.conns[0].tx_sent != 0 || n.conns[0].tx_una_seq != n.conns[0].tx_seq)
        return -10;

    /* 6. Verify RFC 9293 stateless TCP_RST for all 3 unknown-conn cases + valid IPv6 TCP checksum */
    {
        /* 6a. Unknown segment WITH ACK -> RST with seq=SEG.ACK, ack=0 */
        uint8_t unk1[20];
        memset(unk1, 0, sizeof unk1);
        wr_be16(unk1 + 0, 51234);
        wr_be16(unk1 + 2, 7000);
        wr_be32(unk1 + 4, 9001);
        wr_be32(unk1 + 8, 777777);
        unk1[12] = (20 / 4) << 4;
        unk1[13] = TCP_ACK | TCP_PSH;
        wr_be16(unk1 + 14, 16384);
        wr_be16(unk1 + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, unk1, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, unk1, 20);
        int tx_before = mk.tx_count;
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        if (mk.tx_count != tx_before + 1) return -11;
        uint16_t ndp_o = rd_le16(mk.last_ntb + 10);
        uint16_t dat_o = rd_le16(mk.last_ntb + ndp_o + 8);
        const uint8_t *r_ip = mk.last_ntb + dat_o + 14;
        const uint8_t *r_tcp = r_ip + 40;
        if (rd_be16(r_tcp + 0) != 7000 || rd_be16(r_tcp + 2) != 51234 ||
            r_tcp[13] != TCP_RST || rd_be32(r_tcp + 4) != 777777U || rd_be32(r_tcp + 8) != 0U ||
            ip6_checksum(r_ip + 8, r_ip + 24, IP6_NH_TCP, r_tcp, 20) != 0)
            return -12;

        /* 6b. Unknown segment WITHOUT ACK (FIN+4B data) -> RST|ACK with seq=0, ack=seq+4+1 */
        uint8_t unk2[24];
        memset(unk2, 0, sizeof unk2);
        wr_be16(unk2 + 0, 51235);
        wr_be16(unk2 + 2, 7000);
        wr_be32(unk2 + 4, 42000);
        unk2[12] = (20 / 4) << 4;
        unk2[13] = TCP_FIN;
        memcpy(unk2 + 20, "test", 4);
        wr_be16(unk2 + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, unk2, 24));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, unk2, 24);
        tx_before = mk.tx_count;
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        if (mk.tx_count != tx_before + 1) return -13;
        ndp_o = rd_le16(mk.last_ntb + 10);
        dat_o = rd_le16(mk.last_ntb + ndp_o + 8);
        r_ip = mk.last_ntb + dat_o + 14;
        r_tcp = r_ip + 40;
        if (r_tcp[13] != (TCP_RST | TCP_ACK) || rd_be32(r_tcp + 4) != 0U || rd_be32(r_tcp + 8) != 42005U ||
            ip6_checksum(r_ip + 8, r_ip + 24, IP6_NH_TCP, r_tcp, 20) != 0)
            return -14;

        /* 6c. Unknown incoming RST -> MUST NOT reply with RST! */
        uint8_t unk3[20];
        memset(unk3, 0, sizeof unk3);
        wr_be16(unk3 + 0, 51236);
        wr_be16(unk3 + 2, 7000);
        wr_be32(unk3 + 4, 555);
        unk3[12] = (20 / 4) << 4;
        unk3[13] = TCP_RST;
        wr_be16(unk3 + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, unk3, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, unk3, 20);
        tx_before = mk.tx_count;
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        if (mk.tx_count != tx_before) return -15;
    }

    /* 7. Verify wc_ncm_tcp_fin() closing tombstone: peer FIN gets ACK & final ACK produces ZERO RST! */
    {
        uint32_t expected_rx = n.conns[0].rx_ack;
        wc_ncm_tcp_fin(&n, 0);
        if (!n.conns[0].used || !n.conns[0].closing) return -16;
        uint8_t pfin[20];
        memset(pfin, 0, sizeof pfin);
        wr_be16(pfin + 0, 50000);
        wr_be16(pfin + 2, 7000);
        wr_be32(pfin + 4, expected_rx);
        wr_be32(pfin + 8, n.conns[0].tx_seq);
        pfin[12] = (20 / 4) << 4;
        pfin[13] = TCP_FIN | TCP_ACK;
        wr_be16(pfin + 14, 16384);
        wr_be16(pfin + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, pfin, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, pfin, 20);
        int tx_before = mk.tx_count;
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        if (mk.tx_count != tx_before + 1) return -17;
        uint16_t ndp_o = rd_le16(mk.last_ntb + 10);
        uint16_t dat_o = rd_le16(mk.last_ntb + ndp_o + 8);
        const uint8_t *r_tcp = mk.last_ntb + dat_o + 14 + 40;
        if (r_tcp[13] != TCP_ACK) return -18; /* Must be pure ACK, NEVER RST! */

        /* Final pure ACK after FIN -> must produce ZERO reply (NO RST!) */
        uint8_t fack[20];
        memset(fack, 0, sizeof fack);
        wr_be16(fack + 0, 50000);
        wr_be16(fack + 2, 7000);
        wr_be32(fack + 4, expected_rx + 1);
        wr_be32(fack + 8, n.conns[0].tx_seq);
        fack[12] = (20 / 4) << 4;
        fack[13] = TCP_ACK;
        wr_be16(fack + 14, 16384);
        wr_be16(fack + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, fack, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, fack, 20);
        tx_before = mk.tx_count;
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        if (mk.tx_count != tx_before) return -19;

        /* Expire tombstone cleanly via tick */
        wc_ncm_tcp_tick(&n, n.conns[0].close_expire_ms + 1);
        if (n.conns[0].used) return -20;

        /* Half-open :7000 (our SYN|ACK never answered) must expire and never count as a handshake */
        uint32_t hs0 = n.rtsp_hs_cnt;
        uint8_t syn[20];
        memset(syn, 0, sizeof syn);
        wr_be16(syn + 0, 50010);
        wr_be16(syn + 2, 7000);
        wr_be32(syn + 4, 777);
        syn[12] = (20 / 4) << 4;
        syn[13] = TCP_SYN;
        wr_be16(syn + 14, 16384);
        wr_be16(syn + 16, ip6_checksum(ph_ip6, n.local_ip6, IP6_NH_TCP, syn, 20));
        send_ip6_pkt(&peer, hu_mac, n.local_ip6, IP6_NH_TCP, syn, 20);
        wc_ncm_on_ntb(&n, pmk.last_ntb, pmk.last_len);
        int hc = -1;
        for (int i = 0; i < WC_NCM_MAX_TCP; i++)
            if (n.conns[i].used && n.conns[i].peer_port == 50010) hc = i;
        if (hc < 0 || !n.conns[hc].syn_pending || n.rtsp_syn_ms == 0 || n.tx_open_ms == 0) return -21;
        uint64_t th = n.conns[hc].tx_last_ms;
        wc_ncm_tcp_tick(&n, th + 300);
        if (!n.conns[hc].used || n.conns[hc].rto_cnt != 1) return -22;
        for (int i = 0; i < 20 && n.conns[hc].used; i++) { th += 2001; wc_ncm_tcp_tick(&n, th); }
        if (n.conns[hc].used || n.rtsp_hs_cnt != hs0 || hs0 == 0) return -23;
    }
    return 0;
}
