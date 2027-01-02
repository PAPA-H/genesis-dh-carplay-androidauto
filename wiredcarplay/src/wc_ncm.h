#ifndef WC_NCM_H
#define WC_NCM_H

#include <stddef.h>
#include <stdint.h>

#define WC_NCM_MAX_TCP 8
#define WC_NCM_MTU     1500
#define WC_TCP_TX_WIN  8192

typedef int  (*wc_ncm_usb_tx_fn)(void *ctx, const uint8_t *ntb, size_t len);
typedef void (*wc_ncm_tcp_rx_fn)(void *ctx, int conn_id, uint16_t dport, const uint8_t *data, size_t len);
typedef void (*wc_ncm_tcp_evt_fn)(void *ctx, int conn_id, uint16_t dport, int is_open);
typedef void (*wc_ncm_udp_rx_fn)(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len);
typedef void (*wc_ncm_ctrl_srv_fn)(void *ctx, uint16_t peer_ctrl_port);

typedef struct {
    int used;
    int outbound;
    uint8_t peer_ip6[16];
    uint8_t peer_mac[6];
    uint16_t peer_port;
    uint16_t local_port;
    uint32_t tx_seq;
    uint32_t tx_una_seq;
    uint32_t rx_ack;
    uint16_t peer_win;
    uint8_t  syn_pending;
    uint8_t  dup_acks;
    uint8_t  rto_cnt;
    uint64_t created_ms;
    uint64_t tx_last_ms;
    uint64_t close_expire_ms;
    int established;
    int closing;
    size_t tx_unacked;
    size_t tx_sent;
    uint8_t tx_buf[WC_TCP_TX_WIN];
} wc_tcp_conn_t;

typedef struct {
    uint8_t local_mac[6];
    uint8_t local_ip6[16];  /* fe80:: EUI-64 derived from local_mac */
    uint8_t peer_mac[6];
    uint8_t peer_ip6[16];
    int peer_known;

    uint16_t ntb_seq;
    uint16_t next_ephem_port;
    uint32_t max_ntb_out;   /* clamped <= 16384B for Linux 2.6.37 usbfs */
    uint16_t ndp_out_div;   /* wNdpOutDivisor from GET_NTB_PARAMETERS */
    uint16_t ndp_out_rem;   /* wNdpOutPayloadRemainder */
    uint16_t ndp_out_align; /* wNdpOutAlignment */
    uint32_t rx_usb_cnt;    /* Raw USB transfers fed into wc_ncm_on_ntb */
    uint32_t rx_ntb_cnt;    /* Valid NTH16 blocks accepted */
    uint32_t rx_bad_cnt;    /* Rejected/malformed non-NTH16 transfers */
    uint32_t rx_eth_cnt;    /* Unpacked Ethernet frames */
    uint32_t rx_ipv4_cnt;   /* EtherType 0x0800 IPv4 frames */
    uint32_t rx_arp_cnt;    /* EtherType 0x0806 ARP frames */
    uint32_t rx_ns_cnt;     /* ICMPv6 Neighbor Solicitations */
    uint32_t rx_icmp_other_cnt; /* Other ICMPv6 types (RS/MLD/etc.) */
    uint32_t rx_mdns_cnt;   /* UDP :5353 mDNS packets */
    uint32_t rx_udp_other_cnt;  /* Non-mDNS IPv6 UDP packets */
    uint32_t rx_syn_cnt;    /* Incoming TCP SYN segments */
    uint32_t rx_tcp_non_syn_cnt; /* Non-SYN IPv6 TCP segments */
    uint32_t rx_other_cnt;  /* Other EtherType or IPv6 Next-Header packets */
    uint32_t rx_drop_cnt;   /* Truncated/invalid Ethernet or IPv6 frames */
    uint32_t diag_logs;
    uint32_t unknown_tcp_logs;
    uint32_t tx_ok_cnt;
    uint64_t tx_open_ms;    /* first bulk-OUT the iPhone accepted: the link is open both ways */
    uint64_t rtsp_syn_ms;   /* latest SYN to :7000 */
    uint32_t rtsp_hs_cnt;   /* completed TCP handshakes on :7000 */
    uint32_t tx_err_cnt;
    uint32_t ooo_tcp_cnt;
    uint32_t mdns_rx_logs;
    int non_ip6_logged;
    int has_hap_pk;
    uint8_t hap_pk[32];
    char hap_pi[48];
    char hap_dev[24];       /* mDNS deviceid / srcvers / features; empty or 0 = built-in values */
    char hap_srcvers[16];
    uint64_t hap_features;

    wc_tcp_conn_t conns[WC_NCM_MAX_TCP];

    wc_ncm_usb_tx_fn usb_tx;
    void *usb_ctx;
    wc_ncm_tcp_rx_fn tcp_rx;
    void *tcp_ctx;
    wc_ncm_tcp_evt_fn tcp_evt;
    void *tcp_evt_ctx;
    wc_ncm_udp_rx_fn udp_rx;
    void *udp_ctx;
    wc_ncm_ctrl_srv_fn ctrl_srv_cb;
    void *ctrl_srv_ctx;
} wc_ncm_t;

void wc_ncm_init(wc_ncm_t *n, const uint8_t mac[6], uint32_t max_ntb_out,
                 wc_ncm_usb_tx_fn usb_tx, void *usb_ctx,
                 wc_ncm_tcp_rx_fn tcp_rx, void *tcp_ctx,
                 wc_ncm_udp_rx_fn udp_rx, void *udp_ctx);

/* Apply negotiated CDC-NCM GET_NTB_PARAMETERS TX alignment/divisor/remainder. */
void wc_ncm_set_tx_params(wc_ncm_t *n, uint32_t max_ntb_out, uint16_t div, uint16_t rem, uint16_t align);

/* Attach real accessory Ed25519 LTPK + pi UUID for mDNS _airplay._tcp TXT records. */
/* CDC Ethernet functional descriptor (24 0F) -> iMACAddress string index, 0 if absent */
uint8_t wc_ncm_ether_mac_index(const uint8_t *extra, int len);
/* 12 hex digits -> MAC; -1 if malformed, all-zero or multicast */
int wc_ncm_parse_mac12(const char *s, uint8_t mac[6]);
void wc_ncm_set_hap_identity(wc_ncm_t *n, const uint8_t pk[32], const char *pi);

/* Pack one Ethernet frame into CDC-NCM NTB16 and transmit via usb_tx. */
int wc_ncm_send_eth(wc_ncm_t *n, const uint8_t *eth, size_t eth_len);

/* Feed one raw USB Bulk IN NTB16 buffer; unpacks datagrams & drives IPv6/NDP/mDNS/TCP/UDP. */
int wc_ncm_on_ntb(wc_ncm_t *n, const uint8_t *ntb, size_t len);

/* Initiate outbound userspace TCP connection to discovered peer IPv6:peer_port; returns conn_id or -1. */
int wc_ncm_tcp_connect(wc_ncm_t *n, uint16_t peer_port);

/* Close/abort a userspace TCP connection slot with RST (used for timeouts/errors). */
void wc_ncm_tcp_close(wc_ncm_t *n, int conn_id);

/* Orderly FIN close of a userspace TCP connection (keeps slot open briefly to ACK peer FIN). */
void wc_ncm_tcp_fin(wc_ncm_t *n, int conn_id);

/* Send payload on an established userspace TCP connection (with ACK/window/retransmit queue). */
int wc_ncm_tcp_send(wc_ncm_t *n, int conn_id, const uint8_t *data, size_t len);

/* Drive userspace TCP RTO retransmission & zero-window persist probes. */
void wc_ncm_tcp_tick(wc_ncm_t *n, uint64_t now_ms);

/* Send UDP datagram to discovered peer IPv6 (used for CarPlay timing/NTP :7013 & mic RTP). */
int wc_ncm_udp_send_peer(wc_ncm_t *n, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len);

/* Announce _airplay._tcp.local (CarPlay features) AND query _carplay-ctrl._tcp.local on NCM link. */
int wc_ncm_send_mdns_announce(wc_ncm_t *n, uint16_t airplay_port);

/* Built-in offline NTB16 + IPv6 NDP + mDNS + TCP handshake/data self-test. */
int wc_ncm_selftest(void);

#endif
