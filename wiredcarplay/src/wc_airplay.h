#ifndef WC_AIRPLAY_H
#define WC_AIRPLAY_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"
#include "wc_mfi.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

typedef int  (*wc_ap_tx_fn)(void *ctx, const uint8_t *data, size_t len);
typedef void (*wc_ap_video_fn)(void *ctx, const uint8_t *annexb, size_t len, int is_idr);
typedef void (*wc_ap_audio_fn)(void *ctx, const uint8_t *pcm, size_t len);

typedef struct {
    int width, height, fps, dpi;
    int night_mode;
    int encrypted;

    uint8_t shared_secret[32];
    uint8_t tx_key[32], rx_key[32];
    uint64_t tx_nonce, rx_nonce;

    uint16_t video_port;
    uint16_t audio_port;
    uint16_t event_port;
    int streaming;
    uint32_t ctrl_cseq;

    wc_buf_t rx_buf;
    wc_buf_t vid_rx_buf;
    wc_buf_t sps_pps;

    wc_mfi_t *mfi;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    int rng_inited;

    wc_ap_tx_fn tx_fn;
    void *tx_ctx;
    wc_ap_video_fn video_fn;
    void *video_ctx;
    wc_ap_audio_fn audio_fn;
    void *audio_ctx;
} wc_airplay_t;

void wc_airplay_init(wc_airplay_t *ap, int w, int h, int fps, int dpi, wc_mfi_t *mfi,
                     wc_ap_tx_fn tx_fn, void *tx_ctx,
                     wc_ap_video_fn video_fn, void *video_ctx,
                     wc_ap_audio_fn audio_fn, void *audio_ctx);
void wc_airplay_free(wc_airplay_t *ap);

/* Feed incoming RTSP/HTTP bytes from port 7000 TCP connection. */
int wc_airplay_on_rtsp_data(wc_airplay_t *ap, const uint8_t *data, size_t len);

/* Feed arbitrary TCP stream bytes from video port (reassembles 128B header + AVCC -> Annex-B + AUD). */
int wc_airplay_on_video_data(wc_airplay_t *ap, const uint8_t *data, size_t len);

/* Feed one complete CarPlay 128-byte header + AVCC H.264 packet directly. */
int wc_airplay_on_video_packet(wc_airplay_t *ap, const uint8_t *pkt, size_t len);

/* Send touch/DIS/Siri/nightMode commands from dh-ui.py FIFO to connected iPhone. */
int wc_airplay_send_touch(wc_airplay_t *ap, int act, float xn, float yn);
int wc_airplay_send_knob(wc_airplay_t *ap, int cmd);
int wc_airplay_send_siri(wc_airplay_t *ap);
int wc_airplay_send_night_mode(wc_airplay_t *ap, int is_night);

/* Built-in offline X25519 + HKDF-SHA512 + ChaCha20-Poly1305 + RTSP + segmented AVCC->Annex-B self-test. */
int wc_airplay_selftest(void);

#endif
