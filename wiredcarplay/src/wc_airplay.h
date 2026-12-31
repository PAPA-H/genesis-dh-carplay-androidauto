#ifndef WC_AIRPLAY_H
#define WC_AIRPLAY_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"
#include "wc_mfi.h"
#include "mbedtls/aes.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

/* Consistent CarPlay MFi-SAP 64-bit features mask (bit7 Screen + bit9 Audio + bit14 Meta +
 * bit26 MFi + bit30 Unified + bit32 IsCarPlay + bit33 SupportsCarPlay + bit37 CarPlayControl) */
#define WC_CARPLAY_FEATURES_U64 0x0000002344004280ULL

typedef enum {
    WC_CIPHER_NONE = 0,
    WC_CIPHER_AES_CTR = 1,
    WC_CIPHER_CHACHA20 = 2
} wc_cipher_t;

typedef int  (*wc_ap_tx_fn)(void *ctx, const uint8_t *data, size_t len);
typedef void (*wc_ap_video_fn)(void *ctx, const uint8_t *annexb, size_t len, int is_idr);
typedef void (*wc_ap_audio_fn)(void *ctx, const uint8_t *pcm, size_t len);
typedef int  (*wc_ap_udp_tx_fn)(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len);
typedef void (*wc_ap_mic_ctl_fn)(void *ctx, int enable, int sample_rate);

typedef struct {
    int width, height, fps, dpi;
    int night_mode;
    int bt_audio_only;  /* 1 = omit CarPlay mainAudio so iPhone keeps Bluetooth A2DP/HFP */
    int encrypted;

    /* Curve25519 + MFi-SAP shared secret & session keys */
    uint8_t shared_secret[32];
    uint8_t tx_key[32], rx_key[32];
    uint64_t tx_nonce, rx_nonce;

    /* MFi-SAP (/auth-setup) continuing AES-128-CTR state */
    int mfi_sap_ready;
    mbedtls_aes_context sap_aes;
    uint8_t sap_iv[16];
    uint8_t sap_stream_blk[16];
    size_t  sap_nc_off;

    /* Session base AES key/IV + persistent negotiated et from Phase-1 SETUP */
    int has_base_aes;
    uint64_t session_et; /* R22: 1=unencrypted, 16=MFi-SAP AES-128, 4/32=ChaCha20 */
    uint8_t base_aes_key[16];
    uint8_t base_aes_iv[16];

    /* Active Video (:7010) decryption state */
    wc_cipher_t vid_cipher;
    mbedtls_aes_context vid_aes;
    uint8_t vid_iv[16];
    uint8_t vid_stream_blk[16];
    size_t  vid_nc_off;
    uint8_t vid_chacha_key[32];
    uint64_t vid_chacha_cnt;
    uint32_t vid_bad_nal_logs;
    uint32_t vid_frame_cnt;

    /* Active Audio (:7012) downlink + Mic uplink state */
    wc_cipher_t aud_cipher;
    int aud_ct;       /* 1 = LPCM */
    int aud_sr;
    uint8_t aud_chacha_key[32];
    uint32_t aud_pkt_cnt;

    /* Wired Mic Uplink (cp-mic.sh -> RTP UDP -> phone) */
    int mic_active;
    uint16_t mic_peer_port;
    uint16_t mic_rtp_seq;
    uint32_t mic_rtp_ts;
    uint64_t mic_nonce_cnt;
    uint32_t mic_pkt_cnt;

    /* Peer timing port negotiated in Phase-1 SETUP */
    uint16_t peer_timing_port;
    uint16_t timing_seq;

    uint16_t video_port;
    uint16_t audio_port;
    uint16_t audio_ctrl_port;
    uint16_t event_port;
    uint16_t timing_port;
    int streaming;
    uint32_t ctrl_cseq;

    wc_buf_t rx_buf;
    wc_buf_t event_rx_buf;
    wc_buf_t vid_rx_buf;
    wc_buf_t sps_pps;

    wc_mfi_t *mfi;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    int rng_inited;

    wc_ap_tx_fn tx_fn;        /* RTSP control (:7000) TX */
    void *tx_ctx;
    wc_ap_tx_fn event_tx_fn;  /* Event channel (:7001) TX for accessory->phone /command! */
    void *event_tx_ctx;
    wc_ap_video_fn video_fn;
    void *video_ctx;
    wc_ap_audio_fn audio_fn;
    void *audio_ctx;
    wc_ap_udp_tx_fn udp_tx_fn;
    void *udp_tx_ctx;
    wc_ap_mic_ctl_fn mic_ctl_fn;
    void *mic_ctl_ctx;
} wc_airplay_t;

void wc_airplay_init(wc_airplay_t *ap, int w, int h, int fps, int dpi, wc_mfi_t *mfi,
                     wc_ap_tx_fn tx_fn, void *tx_ctx,
                     wc_ap_video_fn video_fn, void *video_ctx,
                     wc_ap_audio_fn audio_fn, void *audio_ctx);
void wc_airplay_free(wc_airplay_t *ap);

/* Feed incoming RTSP/HTTP bytes from port 7000 (control) or 7001 (event). */
int wc_airplay_on_rtsp_data(wc_airplay_t *ap, const uint8_t *data, size_t len);
int wc_airplay_on_event_data(wc_airplay_t *ap, const uint8_t *data, size_t len);

/* Feed arbitrary TCP stream bytes from video port (128B header + decrypt + AVCC->Annex-B). */
int wc_airplay_on_video_data(wc_airplay_t *ap, const uint8_t *data, size_t len);
int wc_airplay_on_video_packet(wc_airplay_t *ap, const uint8_t *pkt, size_t len);

/* Feed incoming UDP audio RTP (:7012) and timing/NTP (:7013) packets. */
void wc_airplay_on_audio_udp(wc_airplay_t *ap, uint16_t sport, const uint8_t *data, size_t len);
void wc_airplay_on_timing_udp(wc_airplay_t *ap, uint16_t sport, const uint8_t *data, size_t len);

/* Accessory-driven periodic NTP timing request (keeps CarPlay clock synced) & Mic PCM RTP uplink. */
void wc_airplay_send_timing_req(wc_airplay_t *ap);
int  wc_airplay_send_mic_pcm(wc_airplay_t *ap, const uint8_t *pcm, size_t pcm_len);

/* Send real binary-plist CarPlay commands over event channel (:7001). */
int wc_airplay_send_touch(wc_airplay_t *ap, int act, float xn, float yn);
int wc_airplay_send_knob(wc_airplay_t *ap, int cmd);
int wc_airplay_send_siri(wc_airplay_t *ap);
int wc_airplay_send_night_mode(wc_airplay_t *ap, int is_night);
int wc_airplay_send_force_keyframe(wc_airplay_t *ap);

/* Built-in offline MFi-SAP + bplist00 writer/parser + AES-CTR IDR(00 10) + HID + Mic RTP self-test. */
int wc_airplay_selftest(void);

#endif
