#ifndef WC_MFI_H
#define WC_MFI_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>
#include "mbedtls/pk.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"

typedef struct {
    pthread_mutex_t lock;
    int lock_inited;

    int i2c_found;
    char i2c_dev[64];
    int i2c_addr;
    uint8_t dev_ver, fw_ver, proto_maj, proto_min;
    uint32_t dev_id;
    uint8_t i2c_cert_cache[2048];
    size_t i2c_cert_len;

    int sw_ready;
    uint8_t *cert_der;
    size_t cert_len;
    mbedtls_pk_context pk;
    int pk_inited;

    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    int rng_inited;
} wc_mfi_t;

void wc_mfi_init(wc_mfi_t *m);
void wc_mfi_free(wc_mfi_t *m);
void wc_mfi_probe_i2c(wc_mfi_t *m);
void wc_mfi_probe_sw(wc_mfi_t *m, const char *mfi_dir);
int  wc_mfi_is_ready(const wc_mfi_t *m);

/* Retrieve MFi accessory certificate bytes (I2C chip preferred, fallback SW cert). */
int wc_mfi_get_cert(wc_mfi_t *m, uint8_t *out, size_t cap, size_t *out_len);

/* Sign a 20-byte (SHA-1) or 32-byte (SHA-256) challenge from iPhone iAP2 Auth. */
int wc_mfi_sign_challenge(wc_mfi_t *m, const uint8_t *challenge, size_t clen,
                          uint8_t *sig_out, size_t sig_cap, size_t *sig_len);

/* Self-test helper: load an ephemeral in-memory test cert + RSA-2048 key and verify sign/verify. */
int wc_mfi_selftest(void);

#endif
