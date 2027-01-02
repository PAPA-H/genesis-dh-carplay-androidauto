#ifndef WC_HAP_H
#define WC_HAP_H

#include <stddef.h>
#include <stdint.h>
#include "wc_common.h"
#include "mbedtls/bignum.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

#define WC_HAP_ACC_ID   "02:44:48:20:15:01"
/* v2: pairings made up to R1.4.10 were signed with the MAC as identifier. A phone that kept one would reject the
 * same key under a new identifier, so start with a new key; the old files stay for a rollback. */
#define WC_HAP_IDENTITY_BASE "hap_identity2"
#define WC_HAP_PEERS_BASE    "hap_peers2"
#define WC_HAP_ACC_PI   "e5f7a68d-7b0f-4305-984b-974f677a1500"
/* AirPlay source version: must read the same in mDNS, RTSP Server, /info and iAP2 0x4301 */
#define WC_AIRPLAY_SRCVERS "366.0"
#define WC_CARPLAY_FEATURES_U64 0x0000006344000280ULL
/* Second set of values, the one current receivers use (AllPlay, DiPlay, cars, EntryNav2) */
#define WC_AIRPLAY_SRCVERS_V2   "950.7.1"
#define WC_CARPLAY_FEATURES_V2  0x000000615653AEE2ULL
#define WC_HAP_PIN      "3939"
#define WC_HAP_MAX_PEERS 16
#define WC_HAP_MAX_FRAME 1024

/* TLV8 tags (Apple HomeKit / AirPlay 2 Pairing Specification) */
#define HAP_TLV_METHOD        0x00
#define HAP_TLV_IDENTIFIER    0x01
#define HAP_TLV_SALT          0x02
#define HAP_TLV_PUBLIC_KEY    0x03
#define HAP_TLV_PROOF         0x04
#define HAP_TLV_ENCRYPTED     0x05
#define HAP_TLV_STATE         0x06
#define HAP_TLV_ERROR         0x07
#define HAP_TLV_CERTIFICATE   0x09
#define HAP_TLV_SIGNATURE     0x0A
#define HAP_TLV_FLAGS         0x13

#define HAP_ERR_UNKNOWN        0x01
#define HAP_ERR_AUTHENTICATION 0x02
#define HAP_ERR_UNAVAILABLE    0x06

typedef struct {
    uint8_t used;
    uint8_t id_len;
    uint8_t id[64];
    uint8_t ltpk[32];
} wc_hap_peer_t;

typedef struct {
    int active;
    int check_alt_rx_first;
    uint8_t rx_key[32];
    uint8_t alt_rx_key[32];
    uint8_t tx_key[32];
    uint64_t rx_cnt;
    uint64_t tx_cnt;
    wc_buf_t frame_rx;
} wc_hap_chan_t;

typedef struct {
    char store_dir[256];
    /* How we present ourselves (wc_hap_set_profile): generation 0 is the built-in identity, every other one
     * has its own key, pi and device id, so that the iPhone meets a car it has never paired with */
    unsigned gen;
    int values_v2;
    char acc_pi[40];
    char acc_dev[18];
    const char *srcvers;
    uint64_t features;
    uint8_t acc_seed[32];
    uint8_t acc_sk[64];   /* seed[32] || ltpk[32] */
    uint8_t acc_ltpk[32];
    wc_hap_peer_t peers[WC_HAP_MAX_PEERS];
    int num_peers;

    /* Precomputed & active SRP-6a (3072-bit RFC 5054, SHA-512) */
    int srp_pre_ready;
    int srp_pre_used;
    uint8_t srp_salt[16];
    uint8_t srp_B[384];
    mbedtls_mpi srp_b;
    mbedtls_mpi srp_v;
    int srp_state;
    int srp_transient_req;
    int await_m5_or_transient;
    uint8_t srp_K[64];

    /* Active Pair-Verify (X25519 + Ed25519) */
    int pv_state;
    uint8_t pv_acc_pk[32];
    uint8_t pv_cli_pk[32];
    uint8_t pv_shared[32];
    uint8_t pv_enc_key[32];

    /* Active session master secret for Control / Events / DataStream HKDF */
    int verified;
    uint8_t session_secret[64];
    size_t session_secret_len;

    wc_hap_chan_t ctrl_ch;   /* :7000 Control-Salt */
    wc_hap_chan_t event_ch;  /* :7001 Events-Salt */
} wc_hap_t;

/* Pure-C99 RFC 8032 Ed25519 primitives */
void wc_ed25519_publickey(const uint8_t seed[32], uint8_t pk[32]);
void wc_ed25519_sign(const uint8_t *msg, size_t mlen, const uint8_t seed[32], const uint8_t pk[32], uint8_t sig[64]);
int  wc_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32]);

/* TLV8 helpers (fragmenting >255B on write, joining adjacent same-tag chunks on read) */
int  wc_tlv8_get(const uint8_t *buf, size_t len, uint8_t tag, uint8_t *out, size_t cap, size_t *out_len);
int  wc_tlv8_put(wc_buf_t *b, uint8_t tag, const uint8_t *val, size_t vlen);

/* Lifecycle & connection reset */
int  wc_hap_init(wc_hap_t *h, const char *store_dir, mbedtls_ctr_drbg_context *drbg);
int  wc_hap_bind_store(wc_hap_t *h, const char *store_dir);
/* Call after init and before wc_hap_bind_store. link_id: our MAC on the NCM link, used as device id with v2. */
void wc_hap_set_profile(wc_hap_t *h, unsigned gen, int values_v2, const char *link_id);
void wc_hap_free(wc_hap_t *h);
/* Compute the next one-time SRP-6a salt/v/b/B in a thread (0.6-3 s on the Atom), so that the session start does not wait
 * for it. Does nothing when one is ready or on its way. wc_hap_init and /pair-setup M1 take it. */
void wc_hap_srp_prepare(void);
void wc_hap_reset_ctrl_conn(wc_hap_t *h);
void wc_hap_reset_event_conn(wc_hap_t *h);

/* Pair-Setup (/pair-setup) & Pair-Verify (/pair-verify) TLV8 handlers.
 * arm_ctrl_out is set to 1 when caller must transmit plaintext reply FIRST and then call wc_hap_arm_session(). */
int  wc_hap_handle_pair_setup(wc_hap_t *h, mbedtls_ctr_drbg_context *drbg, int hkp_hdr,
                              const uint8_t *req, size_t rlen, wc_buf_t *resp_out, int *arm_ctrl_out);
int  wc_hap_handle_pair_verify(wc_hap_t *h, mbedtls_ctr_drbg_context *drbg,
                               const uint8_t *req, size_t rlen, wc_buf_t *resp_out, int *arm_ctrl_out);
int  wc_hap_arm_session(wc_hap_t *h, const uint8_t *secret, size_t secret_len, const char *tag);

/* Auto-detect implicit transient encrypted frame right after M4 when no X-Apple-HKP:4 / Flags:0x10 was sent */
int  wc_hap_try_promote_transient_after_m4(wc_hap_t *h, const uint8_t *peek, size_t plen);

/* HAP ChaCha20-Poly1305 Block Framing (LE16 len <= 1024 + ciphertext + 16B tag) */
int  wc_hap_chan_decrypt_feed(wc_hap_chan_t *ch, const char *label,
                              const uint8_t *in, size_t in_len, wc_buf_t *plain_out);
int  wc_hap_chan_encrypt_pack(wc_hap_chan_t *ch, const uint8_t *plain, size_t plain_len, wc_buf_t *enc_out);

/* Derive AirPlay 2 / CarPlay DataStream keys from active HAP session_secret */
int  wc_hap_derive_datastream_keys(const wc_hap_t *h, uint64_t stream_conn_id,
                                   uint8_t out_downlink_key[32], uint8_t out_uplink_key[32]);

/* Offline RFC 8032 + SRP-6a (including forced leading-zero A & S!) + M1..M6 + Pair-Verify + Framing selftest */
int  wc_hap_selftest(void);

#endif
