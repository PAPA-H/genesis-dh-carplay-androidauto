#ifndef WC_NCM_H
#define WC_NCM_H

#include <stddef.h>
#include <stdint.h>

#define WC_NCM_MAX_TCP 8
#define WC_NCM_MTU     1500

typedef int  (*wc_ncm_usb_tx_fn)(void *ctx, const uint8_t *ntb, size_t len);
typedef void (*wc_ncm_tcp_rx_fn)(void *ctx, int conn_id, uint16_t dport, const uint8_t *data, size_t len);
typedef void (*wc_ncm_tcp_evt_fn)(void *ctx, int conn_id, uint16_t dport, int is_open);
typedef void (*wc_ncm_udp_rx_fn)(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len);

typedef struct {
    int used;
    uint8_t peer_ip6[16];
    uint8_t peer_mac[6];
    uint16_t peer_port;
    uint16_t local_port;
    uint32_t tx_seq;
    uint32_t rx_ack;
    int established;
} wc_tcp_conn_t;

typedef struct {
    uint8_t local_mac[6];
    uint8_t local_ip6[16];  /* fe80:: EUI-64 derived from local_mac */
    uint8_t peer_mac[6];
    uint8_t peer_ip6[16];
    int peer_known;

    uint16_t ntb_seq;
    uint32_t max_ntb_out;   /* clamped <= 16384B for Linux 2.6.37 usbfs */

    wc_tcp_conn_t conns[WC_NCM_MAX_TCP];

    wc_ncm_usb_tx_fn usb_tx;
    void *usb_ctx;
    wc_ncm_tcp_rx_fn tcp_rx;
    void *tcp_ctx;
    wc_ncm_tcp_evt_fn tcp_evt;
    void *tcp_evt_ctx;
    wc_ncm_udp_rx_fn udp_rx;
    void *udp_ctx;
} wc_ncm_t;

void wc_ncm_init(wc_ncm_t *n, const uint8_t mac[6], uint32_t max_ntb_out,
                 wc_ncm_usb_tx_fn usb_tx, void *usb_ctx,
                 wc_ncm_tcp_rx_fn tcp_rx, void *tcp_ctx,
                 wc_ncm_udp_rx_fn udp_rx, void *udp_ctx);

/* Pack one Ethernet frame into CDC-NCM NTB16 and transmit via usb_tx. */
int wc_ncm_send_eth(wc_ncm_t *n, const uint8_t *eth, size_t eth_len);

/* Feed one raw USB Bulk IN NTB16 buffer; unpacks datagrams & drives IPv6/NDP/mDNS/TCP/UDP. */
int wc_ncm_on_ntb(wc_ncm_t *n, const uint8_t *ntb, size_t len);

/* Send payload on an established userspace TCP connection. */
int wc_ncm_tcp_send(wc_ncm_t *n, int conn_id, const uint8_t *data, size_t len);

/* Send unsolicited mDNS IPv6 announcement for _airplay._tcp.local (port 7000) on NCM link. */
int wc_ncm_send_mdns_announce(wc_ncm_t *n, uint16_t airplay_port);

/* Built-in offline NTB16 + IPv6 NDP + mDNS + TCP handshake/data self-test. */
int wc_ncm_selftest(void);

#endif
