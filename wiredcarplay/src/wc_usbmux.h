#ifndef WC_USBMUX_H
#define WC_USBMUX_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"

#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

typedef int (*wc_mux_io_write_fn)(void *ctx, const uint8_t *buf, size_t len, unsigned tmo_ms);
typedef int (*wc_mux_io_read_fn)(void *ctx, uint8_t *buf, size_t cap, unsigned tmo_ms);

typedef struct {
    int version;
    uint16_t tx_seq, rx_seq;
    uint16_t sport, dport;
    uint32_t tcp_tx_seq, tcp_tx_ack;
    int tcp_open;
    volatile int *abort_flag;
    wc_buf_t mux_rx;
    wc_buf_t tcp_rx;
    wc_mux_io_write_fn wr_fn;
    wc_mux_io_read_fn  rd_fn;
    void *io_ctx;

    /* Optional mbedTLS client session over usbmux TCP (EnableSessionSSL / EnableServiceSSL) */
    int tls_active;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_x509_crt host_crt;
    mbedtls_x509_crt ca_crt;
    mbedtls_pk_context host_pk;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
} wc_mux_t;

void wc_mux_init(wc_mux_t *m, wc_mux_io_write_fn wr_fn, wc_mux_io_read_fn rd_fn, void *io_ctx, volatile int *abort_flag);
void wc_mux_close(wc_mux_t *m);
int  wc_mux_handshake(wc_mux_t *m);
int  wc_mux_tcp_connect(wc_mux_t *m, uint16_t dport);
int  wc_mux_tcp_send_all(wc_mux_t *m, const uint8_t *data, size_t len);
int  wc_mux_tcp_recv_some(wc_mux_t *m, uint8_t *out, size_t cap, unsigned tmo_ms);
int  wc_mux_tcp_recv_exact(wc_mux_t *m, uint8_t *out, size_t want, unsigned tmo_ms);

/* TLS upgrade & transparent stream I/O (uses TLS if tls_active, else raw usbmux TCP) */
int  wc_mux_tls_upgrade(wc_mux_t *m, const char *lockdown_dir);
int  wc_mux_stream_write(wc_mux_t *m, const uint8_t *data, size_t len);
int  wc_mux_stream_read(wc_mux_t *m, uint8_t *out, size_t cap, unsigned tmo_ms);

/* Make (first time in this car: 12-26 s on the Atom) or load the key pair the iPhone trusts. Call it before the iPhone is
 * switched to CarPlay: when the phone had to wait for it, it left the bus. 0 = ready */
int  wc_lockdown_prepare(const char *lockdown_dir);

/* Full lockdownd(62078) flow: QueryType -> Pair/StartSession (+TLS) -> StartService("com.apple.carkit.service") */
int  wc_lockdown_start_carkit(wc_mux_t *m, const char *lockdown_dir, const char *udid, int *out_port, int *out_ssl);

/* Built-in offline usbmux v2 handshake + pseudo-TCP + framing self-test */
int  wc_mux_selftest(void);

#endif
