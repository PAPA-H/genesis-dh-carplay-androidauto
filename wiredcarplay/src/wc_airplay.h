#ifndef WC_AIRPLAY_H
#define WC_AIRPLAY_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"
#include "wc_mfi.h"
#include "wc_hap.h"
#include "mbedtls/aes.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

/* CarPlay HAP/CoreUtils 64-bit features mask:
 * bit7 Screen + bit9 Audio + bit26 MFi + bit30 UnifiedMediaControl +
 * bit32 IsCarPlay + bit33 VideoPlayQueue/CarPlay + bit37 CarPlayControl +
 * bit38 SupportsCoreUtilsPairingAndEncryption (bit14 FairPlay intentionally OFF!) */

/* What the audio sink holds back before a sample is heard (subtracted in /feedback) */
#define WC_AUD_PLAYOUT_MS 100ULL

typedef enum {
    WC_CIPHER_NONE = 0,
    WC_CIPHER_AES_CTR = 1,
    WC_CIPHER_CHACHA20 = 2
} wc_cipher_t;

typedef struct {
    int active;
    uint64_t type;
    uint64_t conn_id;
    int ct;
    int sr;
    int ch;
    int started;           /* first packet seen: first_ts / origin_ms are valid (for /feedback) */
    uint32_t first_ts;
    uint64_t origin_ms;
    wc_cipher_t cipher;
    uint8_t dl_key[32];
    uint8_t alt_dl_key[32];
    int has_alt_dl;
} wc_aud_slot_t;

typedef int  (*wc_ap_tx_fn)(void *ctx, const uint8_t *data, size_t len);
typedef void (*wc_ap_video_fn)(void *ctx, const uint8_t *annexb, size_t len, int is_idr);
typedef void (*wc_ap_audio_fn)(void *ctx, const uint8_t *pcm, size_t len);
typedef int  (*wc_ap_udp_tx_fn)(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len);
typedef void (*wc_ap_mic_ctl_fn)(void *ctx, int enable, int sample_rate);

typedef struct {
    int width, height, fps, dpi;
    int night_mode;
    int bt_audio_only;  /* 1 = R1.4.14 audio part of /info: the iPhone kept its Bluetooth sound with it
                         * 2 = the same plus typed entries for the second stream (101), which carries navigation prompts */
    int split_main_seen; /* mode 2: the iPhone opened the main stream (100) over the cable -> back to mode 1 next time */
    int encrypted;
    int event_open;     /* 1 = dedicated :7001 TCP socket is connected (NEVER fallback to :7000!) */

    /* HAP / CoreUtils Pairing + ChaCha20-Poly1305 Control (:7000) & Event (:7001) state */
    wc_hap_t hap;

    /* Legacy Curve25519 + MFi-SAP (/auth-setup) shared secret (kept isolated from HAP!) */
    uint8_t sap_shared_secret[32];
    int mfi_sap_ready;
    mbedtls_aes_context sap_aes;
    uint8_t sap_iv[16];
    uint8_t sap_stream_blk[16];
    size_t  sap_nc_off;

    /* Session base AES key/IV + persistent negotiated et from Phase-1 SETUP (0 = unset, never default plaintext!) */
    int has_base_aes;
    uint64_t session_et;
    uint8_t base_aes_key[16];
    uint8_t base_aes_iv[16];

    /* Active Video (:7010) decryption state */
    wc_cipher_t vid_cipher;
    mbedtls_aes_context vid_aes;
    uint8_t vid_iv[16];
    uint8_t vid_stream_blk[16];
    size_t  vid_nc_off;
    uint8_t vid_chacha_key[32];
    uint8_t vid_alt_chacha_key[32];
    int has_vid_alt_key;
    int vid_key_locked;
    uint64_t vid_chacha_cnt;
    uint32_t vid_bad_nal_logs;
    uint32_t vid_frame_cnt;
    uint32_t vid_stat_frames;
    uint32_t vid_stat_idr;
    uint32_t vid_stat_max_frame;
    uint64_t vid_stat_bytes;
    uint64_t vid_stat_last_ms;

    /* Active Audio (:7012) downlink slots (type=100 main/speech + type=101 alt/navi) */
    wc_aud_slot_t aud_slots[4];
    wc_cipher_t aud_cipher;
    int aud_ct;       /* 1 = LPCM */
    int aud_sr;
    int aud_ch;       /* channels of the PCM handed to audio_fn */
    uint8_t aud_chacha_key[32];
    uint32_t aud_pkt_cnt;
    uint64_t alt_audio_until_ms; /* Priority window while type=101 nav/alert audio is active */

    /* Wired Mic Uplink (cp-mic.sh -> RTP UDP -> phone, dedicated DataStream-Input-Encryption-Key!) */
    int mic_active;
    wc_cipher_t mic_cipher;
    uint8_t mic_chacha_key[32];
    uint16_t mic_peer_port;
    uint16_t mic_rtp_seq;
    uint32_t mic_rtp_ts;
    uint64_t mic_nonce_cnt;
    uint32_t mic_pkt_cnt;
    uint64_t mic_conn_id;
    int mic_sr, mic_ch;
    int mic_frame;          /* samples per channel in one packet */
    uint8_t mic_pt;
    uint32_t mic_rs_pos;    /* 16 kHz -> mic_sr resampler */
    int mic_rs_last;
    uint8_t mic_pend[1440];
    size_t mic_pend_n;

    /* Peer timing port negotiated in Phase-1 SETUP */
    uint16_t peer_timing_port;
    uint16_t timing_seq;
    uint64_t timing_t1;     /* transmit time of our open timing request */
    int64_t ntp_offset;     /* phone clock - our clock, 32.32 */
    int ntp_synced;

    uint16_t video_port;
    uint16_t audio_port;
    uint16_t audio_ctrl_port;
    uint16_t event_port;
    uint16_t timing_port;
    int streaming;
    int ctrl_recording;
    int video_configured;
    uint64_t record_ms;
    int req_ui_sent;
    int screen_owner_entity;
    uint32_t ctrl_cseq;

    wc_buf_t rx_buf;
    wc_buf_t event_rx_buf;
    wc_buf_t vid_rx_buf;
    wc_buf_t sps_pps;

    wc_mfi_t *mfi;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    int rng_inited;

    wc_ap_tx_fn tx_fn;        /* RTSP control (:7000) raw TCP TX */
    void *tx_ctx;
    wc_ap_tx_fn event_tx_fn;  /* Event channel (:7001) raw TCP TX */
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
int  wc_airplay_set_store_dir(wc_airplay_t *ap, const char *store_dir);
void wc_airplay_free(wc_airplay_t *ap);

/* Per-socket lifecycle callbacks (resets HAP AEAD counters & buffers cleanly on reconnect!). */
void wc_airplay_on_rtsp_open(wc_airplay_t *ap);
void wc_airplay_on_rtsp_close(wc_airplay_t *ap);
void wc_airplay_on_event_open(wc_airplay_t *ap);
void wc_airplay_on_event_close(wc_airplay_t *ap);

/* Feed incoming TCP bytes from port 7000 (control) or 7001 (event); transparently handles HAP AEAD! */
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

/* Send real binary-plist CarPlay commands over dedicated event channel (:7001). */
int wc_airplay_send_touch(wc_airplay_t *ap, int act, float xn, float yn);
int wc_airplay_send_knob(wc_airplay_t *ap, int cmd);
int wc_airplay_send_siri(wc_airplay_t *ap);
int wc_airplay_send_night_mode(wc_airplay_t *ap, int is_night);
int wc_airplay_send_force_keyframe(wc_airplay_t *ap);
int wc_airplay_send_request_ui(wc_airplay_t *ap);

/* Built-in offline HAP + MFi-SAP + bplist00 + DataStream ChaCha20 + AES-CTR + Mic RTP self-test. */
int wc_airplay_selftest(void);

#endif
