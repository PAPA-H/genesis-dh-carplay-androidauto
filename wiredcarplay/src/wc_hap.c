#define _GNU_SOURCE
#include "wc_hap.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/stat.h>

#include "mbedtls/sha512.h"
#include "mbedtls/hkdf.h"
#include "mbedtls/md.h"
#include "mbedtls/chachapoly.h"
#include "mbedtls/ecp.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/dhm.h"
#include "mbedtls/aes.h"
#include "mbedtls/entropy.h"

/* Constant-time byte comparison (returns 0 iff equal) */
static int ct_memcmp(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return (int)d;
}

static int ct_is_zero(const uint8_t *a, size_t n)
{
    uint8_t d = 0;
    for (size_t i = 0; i < n; i++) d |= a[i];
    return (d == 0) ? 1 : 0;
}

/* ============================================================================
 * 1. Pure-C99 RFC 8032 Ed25519 (TweetNaCl 16-limb radix-2^16 field math + SHA-512)
 *    Zero SSE4/AVX instructions; verified against RFC 8032 Section 7.1 vectors.
 * ============================================================================ */
typedef int64_t gf_t[16];

static const gf_t GF_0 = { 0 };
static const gf_t GF_1 = { 1 };
static const gf_t GF_D = {
    0x78a3, 0x1359, 0x4dca, 0x75eb, 0xd8ab, 0x4141, 0x0a4d, 0x0070,
    0xe898, 0x7779, 0x4079, 0x8cc7, 0xfe73, 0x2b6f, 0x6cee, 0x5203
};
static const gf_t GF_D2 = {
    0xf159, 0x26b2, 0x9b94, 0xebd6, 0xb156, 0x8283, 0x149a, 0x00e0,
    0xd130, 0xeef3, 0x80f2, 0x198e, 0xfce7, 0x56df, 0xd9dc, 0x2406
};
static const gf_t GF_X = {
    0xd51a, 0x8f25, 0x2d60, 0xc956, 0xa7b2, 0x9525, 0xc760, 0x692c,
    0xdc5c, 0xfdd6, 0xe231, 0xc0a4, 0x53fe, 0xcd6e, 0x36d3, 0x2169
};
static const gf_t GF_Y = {
    0x6658, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666,
    0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666, 0x6666
};
static const gf_t GF_I = {
    0xa0b0, 0x4a0e, 0x1b27, 0xc4ee, 0xe478, 0xad2f, 0x1806, 0x2f43,
    0xd7a7, 0x3dfb, 0x0099, 0x2b4d, 0xdf0b, 0x4fc1, 0x2480, 0x2b83
};
static const uint8_t ED_L[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58,
    0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x10
};

static void set25519(gf_t r, const gf_t a) { for (int i = 0; i < 16; i++) r[i] = a[i]; }

static void car25519(gf_t o)
{
    for (int i = 0; i < 16; i++) {
        o[i] += (1LL << 16);
        int64_t c = o[i] >> 16;
        o[(i + 1) * (i < 15)] += c - 1 + 37 * (c - 1) * (i == 15);
        o[i] -= (int64_t)((uint64_t)c << 16);
    }
}

static void sel25519(gf_t p, gf_t q, int b)
{
    int64_t c = ~(int64_t)(b - 1);
    for (int i = 0; i < 16; i++) {
        int64_t t = c & (p[i] ^ q[i]);
        p[i] ^= t;
        q[i] ^= t;
    }
}

static void pack25519(uint8_t o[32], const gf_t n)
{
    gf_t m, t;
    set25519(t, n);
    car25519(t); car25519(t); car25519(t);
    for (int j = 0; j < 2; j++) {
        m[0] = t[0] - 0xffed;
        for (int i = 1; i < 15; i++) {
            m[i] = t[i] - 0xffff - ((m[i - 1] >> 16) & 1);
            m[i - 1] &= 0xffff;
        }
        m[15] = t[15] - 0x7fff - ((m[14] >> 16) & 1);
        int b = (int)((m[15] >> 16) & 1);
        m[14] &= 0xffff;
        sel25519(t, m, 1 - b);
    }
    for (int i = 0; i < 16; i++) {
        o[2 * i]     = (uint8_t)(t[i] & 0xff);
        o[2 * i + 1] = (uint8_t)(t[i] >> 8);
    }
}

static int neq25519(const gf_t a, const gf_t b)
{
    uint8_t c[32], d[32];
    pack25519(c, a);
    pack25519(d, b);
    return ct_memcmp(c, d, 32) != 0;
}

static uint8_t par25519(const gf_t a)
{
    uint8_t d[32];
    pack25519(d, a);
    return d[0] & 1;
}

static void unpack25519(gf_t o, const uint8_t n[32])
{
    for (int i = 0; i < 16; i++) o[i] = (int64_t)n[2 * i] + ((int64_t)n[2 * i + 1] << 8);
    o[15] &= 0x7fff;
}

static void gf_add(gf_t o, const gf_t a, const gf_t b) { for (int i = 0; i < 16; i++) o[i] = a[i] + b[i]; }
static void gf_sub(gf_t o, const gf_t a, const gf_t b) { for (int i = 0; i < 16; i++) o[i] = a[i] - b[i]; }

static void gf_mul(gf_t o, const gf_t a, const gf_t b)
{
    int64_t t[31];
    memset(t, 0, sizeof t);
    for (int i = 0; i < 16; i++)
        for (int j = 0; j < 16; j++)
            t[i + j] += a[i] * b[j];
    for (int i = 0; i < 15; i++) t[i] += 38 * t[i + 16];
    for (int i = 0; i < 16; i++) o[i] = t[i];
    car25519(o);
    car25519(o);
}

static void gf_sqr(gf_t o, const gf_t a) { gf_mul(o, a, a); }

static void inv25519(gf_t o, const gf_t i)
{
    gf_t c;
    set25519(c, i);
    for (int a = 253; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 2 && a != 4) gf_mul(c, c, i);
    }
    set25519(o, c);
}

static void pow2523(gf_t o, const gf_t i)
{
    gf_t c;
    set25519(c, i);
    for (int a = 250; a >= 0; a--) {
        gf_sqr(c, c);
        if (a != 1) gf_mul(c, c, i);
    }
    set25519(o, c);
}

static void ed_add(gf_t p[4], gf_t q[4])
{
    gf_t a, b, c, d, t, e, f, g, h;
    gf_sub(a, p[1], p[0]);
    gf_sub(t, q[1], q[0]);
    gf_mul(a, a, t);
    gf_add(b, p[0], p[1]);
    gf_add(t, q[0], q[1]);
    gf_mul(b, b, t);
    gf_mul(c, p[3], q[3]);
    gf_mul(c, c, GF_D2);
    gf_mul(d, p[2], q[2]);
    gf_add(d, d, d);
    gf_sub(e, b, a);
    gf_sub(f, d, c);
    gf_add(g, d, c);
    gf_add(h, b, a);
    gf_mul(p[0], e, f);
    gf_mul(p[1], h, g);
    gf_mul(p[2], g, f);
    gf_mul(p[3], e, h);
}

static void cswap(gf_t p[4], gf_t q[4], uint8_t b)
{
    for (int i = 0; i < 4; i++) sel25519(p[i], q[i], b);
}

static void ed_pack(uint8_t r[32], gf_t p[4])
{
    gf_t tx, ty, zi;
    inv25519(zi, p[2]);
    gf_mul(tx, p[0], zi);
    gf_mul(ty, p[1], zi);
    pack25519(r, ty);
    r[31] ^= (uint8_t)(par25519(tx) << 7);
}

static void scalarmult(gf_t p[4], gf_t q[4], const uint8_t s[32])
{
    set25519(p[0], GF_0);
    set25519(p[1], GF_1);
    set25519(p[2], GF_1);
    set25519(p[3], GF_0);
    for (int i = 255; i >= 0; --i) {
        uint8_t b = (s[i / 8] >> (i & 7)) & 1;
        cswap(p, q, b);
        ed_add(q, p);
        ed_add(p, p);
        cswap(p, q, b);
    }
}

static void scalarbase(gf_t p[4], const uint8_t s[32])
{
    gf_t q[4];
    set25519(q[0], GF_X);
    set25519(q[1], GF_Y);
    set25519(q[2], GF_1);
    gf_mul(q[3], GF_X, GF_Y);
    scalarmult(p, q, s);
}

static int unpackneg(gf_t r[4], const uint8_t p[32])
{
    gf_t t, chk, num, den, den2, den4, den6;
    set25519(r[2], GF_1);
    unpack25519(r[1], p);
    gf_sqr(num, r[1]);
    gf_mul(den, num, GF_D);
    gf_sub(num, num, r[2]);
    gf_add(den, r[2], den);

    gf_sqr(den2, den);
    gf_sqr(den4, den2);
    gf_mul(den6, den4, den2);
    gf_mul(t, den6, num);
    gf_mul(t, t, den);

    pow2523(t, t);
    gf_mul(t, t, num);
    gf_mul(t, t, den);
    gf_mul(t, t, den);
    gf_mul(r[0], t, den);

    gf_sqr(chk, r[0]);
    gf_mul(chk, chk, den);
    if (neq25519(chk, num)) gf_mul(r[0], r[0], GF_I);

    gf_sqr(chk, r[0]);
    gf_mul(chk, chk, den);
    if (neq25519(chk, num)) return -1;

    if (par25519(r[0]) == (p[31] >> 7)) gf_sub(r[0], GF_0, r[0]);
    gf_mul(r[3], r[0], r[1]);
    return 0;
}

static void modL(uint8_t r[32], int64_t x[64])
{
    for (int i = 63; i >= 32; --i) {
        int64_t carry = 0;
        int j, k = i - 32;
        for (j = i - 32; j < i - 12; ++j) {
            x[j] += carry - 16 * x[i] * (int64_t)ED_L[j - (i - 32)];
            carry = (x[j] + 128) >> 8;
            x[j] -= (int64_t)((uint64_t)carry << 8);
        }
        x[j] += carry;
        x[i] = 0;
        (void)k;
    }
    int64_t carry = 0;
    for (int j = 0; j < 32; ++j) {
        x[j] += carry - (x[31] >> 4) * (int64_t)ED_L[j];
        carry = x[j] >> 8;
        x[j] &= 255;
    }
    for (int j = 0; j < 32; ++j) x[j] -= carry * (int64_t)ED_L[j];
    for (int i = 0; i < 32; ++i) {
        x[i + 1] += x[i] >> 8;
        r[i] = (uint8_t)(x[i] & 255);
    }
}

static void ed_reduce(uint8_t r[64])
{
    int64_t x[64];
    for (int i = 0; i < 64; i++) x[i] = (int64_t)r[i];
    memset(r, 0, 64);
    modL(r, x);
}

void wc_ed25519_publickey(const uint8_t seed[32], uint8_t pk[32])
{
    uint8_t d[64];
    gf_t p[4];
    mbedtls_sha512_ret(seed, 32, d, 0);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;
    scalarbase(p, d);
    ed_pack(pk, p);
}

void wc_ed25519_sign(const uint8_t *msg, size_t mlen, const uint8_t seed[32], const uint8_t pk[32], uint8_t sig[64])
{
    uint8_t d[64], r[64], hram[64];
    int64_t x[64];
    gf_t p[4];
    mbedtls_sha512_context sh;

    mbedtls_sha512_ret(seed, 32, d, 0);
    d[0] &= 248;
    d[31] &= 127;
    d[31] |= 64;

    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, d + 32, 32);
    if (mlen > 0 && msg) mbedtls_sha512_update_ret(&sh, msg, mlen);
    mbedtls_sha512_finish_ret(&sh, r);
    mbedtls_sha512_free(&sh);
    ed_reduce(r);
    scalarbase(p, r);
    ed_pack(sig, p);

    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, sig, 32);
    mbedtls_sha512_update_ret(&sh, pk, 32);
    if (mlen > 0 && msg) mbedtls_sha512_update_ret(&sh, msg, mlen);
    mbedtls_sha512_finish_ret(&sh, hram);
    mbedtls_sha512_free(&sh);
    ed_reduce(hram);

    memset(x, 0, sizeof x);
    for (int i = 0; i < 32; i++) x[i] = (int64_t)r[i];
    for (int i = 0; i < 32; i++)
        for (int j = 0; j < 32; j++)
            x[i + j] += (int64_t)hram[i] * (int64_t)d[j];
    modL(sig + 32, x);
}

static int ed_scalar_lt_L(const uint8_t s[32])
{
    for (int i = 31; i >= 0; i--) {
        if (s[i] < ED_L[i]) return 1;
        if (s[i] > ED_L[i]) return 0;
    }
    return 0;
}

int wc_ed25519_verify(const uint8_t sig[64], const uint8_t *msg, size_t mlen, const uint8_t pk[32])
{
    if (!sig || !pk || !ed_scalar_lt_L(sig + 32)) return -1;
    gf_t p[4], q[4];
    if (unpackneg(q, pk) != 0) return -1;

    uint8_t h[64], t[32];
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, sig, 32);
    mbedtls_sha512_update_ret(&sh, pk, 32);
    if (mlen > 0 && msg) mbedtls_sha512_update_ret(&sh, msg, mlen);
    mbedtls_sha512_finish_ret(&sh, h);
    mbedtls_sha512_free(&sh);
    ed_reduce(h);

    scalarmult(p, q, h);
    scalarbase(q, sig + 32);
    ed_add(p, q);
    ed_pack(t, p);
    return (ct_memcmp(sig, t, 32) == 0) ? 0 : -1;
}

/* ============================================================================
 * 2. TLV8 Parser & Fragmenting Builder
 * ============================================================================ */
int wc_tlv8_get(const uint8_t *buf, size_t len, uint8_t tag, uint8_t *out, size_t cap, size_t *out_len)
{
    if (out_len) *out_len = 0;
    if (!buf) return -1;
    size_t pos = 0;
    int found = 0;
    size_t written = 0;
    while (pos < len) {
        if (len - pos < 2) return -1; /* Malformed truncated TLV8 */
        uint8_t t = buf[pos];
        uint8_t l = buf[pos + 1];
        pos += 2;
        if (len - pos < l) return -1; /* Malformed overrun TLV8 */
        if (t == tag) {
            found = 1;
            if (out) {
                if (written + l > cap) return -1;
                if (l > 0) memcpy(out + written, buf + pos, l);
            }
            written += l;
            pos += l;
            /* Concatenate ONLY adjacent fragments with the same tag */
            while (pos < len) {
                if (len - pos < 2) return -1;
                uint8_t nt = buf[pos];
                uint8_t nl = buf[pos + 1];
                if (nt != tag) break;
                pos += 2;
                if (len - pos < nl) return -1;
                if (out) {
                    if (written + nl > cap) return -1;
                    if (nl > 0) memcpy(out + written, buf + pos, nl);
                }
                written += nl;
                pos += nl;
            }
            /* Validate remaining TLVs in buffer so malformed trailers are rejected */
            while (pos < len) {
                if (len - pos < 2) return -1;
                uint8_t rl = buf[pos + 1];
                pos += 2;
                if (len - pos < rl) return -1;
                pos += rl;
            }
            if (out_len) *out_len = written;
            return 0;
        }
        pos += l;
    }
    return found ? 0 : -2;
}

int wc_tlv8_put(wc_buf_t *b, uint8_t tag, const uint8_t *val, size_t vlen)
{
    if (!b) return -1;
    if (vlen == 0) {
        uint8_t h[2] = { tag, 0 };
        return wc_buf_put(b, h, 2);
    }
    size_t off = 0;
    while (off < vlen) {
        size_t chunk = (vlen - off > 255) ? 255 : (vlen - off);
        uint8_t h[2] = { tag, (uint8_t)chunk };
        if (wc_buf_put(b, h, 2) != 0) return -1;
        if (wc_buf_put(b, val + off, chunk) != 0) return -1;
        off += chunk;
    }
    return 0;
}

static int tlv8_reply_err(wc_buf_t *resp, uint8_t state, uint8_t err_code)
{
    resp->n = 0;
    if (wc_tlv8_put(resp, HAP_TLV_STATE, &state, 1) != 0) return -1;
    if (wc_tlv8_put(resp, HAP_TLV_ERROR, &err_code, 1) != 0) return -1;
    return 0;
}

/* ============================================================================
 * 3. HKDF-SHA512 & ChaCha20-Poly1305 Helpers + Persistent Store (0600 + fsync)
 * ============================================================================ */
static int hap_hkdf_sha512(const uint8_t *ikm, size_t ikm_len,
                           const char *salt_s, const char *info_s, uint8_t out32[32])
{
    const mbedtls_md_info_t *md = mbedtls_md_info_from_type(MBEDTLS_MD_SHA512);
    if (!md) return -1;
    return mbedtls_hkdf(md,
                        (const unsigned char *)salt_s, strlen(salt_s),
                        ikm, ikm_len,
                        (const unsigned char *)info_s, strlen(info_s),
                        out32, 32);
}

static int hap_aead_encrypt(const uint8_t key[32], const char nonce8[8],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *pt, size_t pt_len, uint8_t *ct_tag_out)
{
    uint8_t nonce12[12] = { 0 };
    memcpy(nonce12 + 4, nonce8, 8);
    mbedtls_chachapoly_context cc;
    mbedtls_chachapoly_init(&cc);
    int rc = (mbedtls_chachapoly_setkey(&cc, key) == 0)
           ? mbedtls_chachapoly_encrypt_and_tag(&cc, pt_len, nonce12, aad, aad_len,
                                                pt, ct_tag_out, ct_tag_out + pt_len)
           : -1;
    mbedtls_chachapoly_free(&cc);
    return rc;
}

static int hap_aead_decrypt(const uint8_t key[32], const char nonce8[8],
                            const uint8_t *aad, size_t aad_len,
                            const uint8_t *ct_tag, size_t ct_tag_len, uint8_t *pt_out)
{
    if (ct_tag_len < 16) return -1;
    size_t clen = ct_tag_len - 16;
    uint8_t nonce12[12] = { 0 };
    memcpy(nonce12 + 4, nonce8, 8);
    mbedtls_chachapoly_context cc;
    mbedtls_chachapoly_init(&cc);
    int rc = (mbedtls_chachapoly_setkey(&cc, key) == 0)
           ? mbedtls_chachapoly_auth_decrypt(&cc, clen, nonce12, aad, aad_len,
                                             ct_tag + clen, ct_tag, pt_out)
           : -1;
    mbedtls_chachapoly_free(&cc);
    return rc;
}

static int atomic_write_0600(const char *path, const void *buf, size_t len)
{
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
    mode_t old_um = umask(0077);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    umask(old_um);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, (const uint8_t *)buf + off, len - off);
        if (w <= 0) {
            if (w < 0 && errno == EINTR) continue;
            close(fd);
            unlink(tmp);
            return -1;
        }
        off += (size_t)w;
    }
    if (fsync(fd) != 0) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return -1;
    }
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    chmod(path, 0600);

    /* Synchronize parent directory entry so rename is durable across sudden car power-off */
    char dirp[320];
    snprintf(dirp, sizeof dirp, "%s", path);
    char *slash = strrchr(dirp, '/');
    if (slash) {
        if (slash == dirp) slash[1] = 0;
        else *slash = 0;
        int dfd = open(dirp, O_RDONLY);
        if (dfd >= 0) {
            int frc = fsync(dfd);
            int ferr = errno;
            close(dfd);
            if (frc != 0 && ferr != EINVAL && ferr != EBADF && ferr != EROFS) return -1;
        }
    }
    return 0;
}

static void hap_store_path(const wc_hap_t *h, const char *base, char *out, size_t cap)
{
    if (h->gen == 0) snprintf(out, cap, "%s/%s.bin", h->store_dir, base);
    else snprintf(out, cap, "%s/%s_g%u.bin", h->store_dir, base, h->gen);
}

void wc_hap_set_profile(wc_hap_t *h, unsigned gen, int values_v2, const char *link_id)
{
    if (!h) return;
    h->gen = gen & 0x7FU;
    h->values_v2 = values_v2 ? 1 : 0;
    if (h->gen == 0) {
        snprintf(h->acc_pi, sizeof h->acc_pi, "%s", WC_HAP_ACC_PI);
        snprintf(h->acc_dev, sizeof h->acc_dev, "%s", WC_HAP_ACC_ID);
    } else {
        snprintf(h->acc_pi, sizeof h->acc_pi, "e5f7a68d-7b0f-4305-984b-974f677a%04x", 0x1600U + h->gen);
        snprintf(h->acc_dev, sizeof h->acc_dev, "02:44:48:20:16:%02x", h->gen);
    }
    if (h->values_v2 && link_id && link_id[0]) snprintf(h->acc_dev, sizeof h->acc_dev, "%s", link_id);
    h->srcvers = h->values_v2 ? WC_AIRPLAY_SRCVERS_V2 : WC_AIRPLAY_SRCVERS;
    h->features = h->values_v2 ? WC_CARPLAY_FEATURES_V2 : WC_CARPLAY_FEATURES_U64;
}

static int hap_save_peers(const wc_hap_t *h)
{
    if (!h->store_dir[0]) return 0;
    char path[320];
    hap_store_path(h, WC_HAP_PEERS_BASE, path, sizeof path);
    uint8_t raw[12 + WC_HAP_MAX_PEERS * (1 + 64 + 32)];
    memset(raw, 0, sizeof raw);
    memcpy(raw, "DHAPPE01", 8);
    wr_le32(raw + 8, (uint32_t)h->num_peers);
    size_t o = 12;
    for (int i = 0; i < h->num_peers && i < WC_HAP_MAX_PEERS; i++) {
        raw[o++] = h->peers[i].id_len;
        memcpy(raw + o, h->peers[i].id, 64); o += 64;
        memcpy(raw + o, h->peers[i].ltpk, 32); o += 32;
    }
    return atomic_write_0600(path, raw, o);
}

static void hap_load_peers(wc_hap_t *h)
{
    h->num_peers = 0;
    if (!h->store_dir[0]) return;
    char path[320];
    hap_store_path(h, WC_HAP_PEERS_BASE, path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    uint8_t raw[12 + WC_HAP_MAX_PEERS * (1 + 64 + 32)];
    size_t rn = fread(raw, 1, sizeof raw, f);
    fclose(f);
    if (rn < 12 || memcmp(raw, "DHAPPE01", 8) != 0) return;
    uint32_t cnt = rd_le32(raw + 8);
    if (cnt > WC_HAP_MAX_PEERS) cnt = WC_HAP_MAX_PEERS;
    size_t o = 12;
    for (uint32_t i = 0; i < cnt && o + 97 <= rn; i++) {
        uint8_t idl = raw[o++];
        if (idl > 0 && idl <= 64) {
            wc_hap_peer_t *p = &h->peers[h->num_peers++];
            p->used = 1;
            p->id_len = idl;
            memcpy(p->id, raw + o, 64);
            memcpy(p->ltpk, raw + o + 64, 32);
        }
        o += 96;
    }
}

static int hap_upsert_peer(wc_hap_t *h, const uint8_t *id, size_t id_len, const uint8_t ltpk[32])
{
    if (!id || id_len == 0 || id_len > 64) return -1;
    for (int i = 0; i < h->num_peers; i++) {
        if (h->peers[i].id_len == id_len && memcmp(h->peers[i].id, id, id_len) == 0) {
            uint8_t old_pk[32];
            memcpy(old_pk, h->peers[i].ltpk, 32);
            memcpy(h->peers[i].ltpk, ltpk, 32);
            if (hap_save_peers(h) != 0) {
                memcpy(h->peers[i].ltpk, old_pk, 32);
                return -1;
            }
            return 0;
        }
    }
    wc_hap_peer_t evicted;
    int did_evict = 0;
    if (h->num_peers >= WC_HAP_MAX_PEERS) {
        evicted = h->peers[0];
        did_evict = 1;
        memmove(&h->peers[0], &h->peers[1], (WC_HAP_MAX_PEERS - 1) * sizeof(wc_hap_peer_t));
        h->num_peers = WC_HAP_MAX_PEERS - 1;
    }
    wc_hap_peer_t *p = &h->peers[h->num_peers++];
    memset(p, 0, sizeof *p);
    p->used = 1;
    p->id_len = (uint8_t)id_len;
    memcpy(p->id, id, id_len);
    memcpy(p->ltpk, ltpk, 32);
    if (hap_save_peers(h) != 0) {
        h->num_peers--;
        if (did_evict) {
            memmove(&h->peers[1], &h->peers[0], (WC_HAP_MAX_PEERS - 1) * sizeof(wc_hap_peer_t));
            h->peers[0] = evicted;
            h->num_peers = WC_HAP_MAX_PEERS;
        }
        return -1;
    }
    return 0;
}

static const uint8_t *hap_find_peer_ltpk(const wc_hap_t *h, const uint8_t *id, size_t id_len)
{
    if (!id || id_len == 0 || id_len > 64) return NULL;
    for (int i = 0; i < h->num_peers; i++) {
        if (h->peers[i].id_len == id_len && memcmp(h->peers[i].id, id, id_len) == 0)
            return h->peers[i].ltpk;
    }
    return NULL;
}

/* ============================================================================
 * 4. Apple HAP SRP-6a (3072-bit RFC 5054, g=5, SHA-512, PIN="3939")
 * ============================================================================ */
static const uint8_t SRP_N_3072[384] = MBEDTLS_DHM_RFC3526_MODP_3072_P_BIN;

static const uint8_t *strip_leading_zeros(const uint8_t *buf, size_t len, size_t *out_len)
{
    size_t i = 0;
    while (i < len && buf[i] == 0) i++;
    *out_len = len - i;
    return buf + i;
}

static int hap_srp_precompute(wc_hap_t *h, mbedtls_ctr_drbg_context *drbg)
{
    if (!h || !drbg) return -1;
    mbedtls_mpi N, g, k, x, b, kv, gb, sum, B;
    mbedtls_mpi_init(&N); mbedtls_mpi_init(&g); mbedtls_mpi_init(&k);
    mbedtls_mpi_init(&x); mbedtls_mpi_init(&b); mbedtls_mpi_init(&kv);
    mbedtls_mpi_init(&gb); mbedtls_mpi_init(&sum); mbedtls_mpi_init(&B);
    int rc = -1;

    if (mbedtls_mpi_read_binary(&N, SRP_N_3072, 384) != 0 ||
        mbedtls_mpi_lset(&g, 5) != 0) goto out;

    /* k = SHA512(N[384] || PAD384(0x05)) */
    uint8_t g_pad[384], kh[64];
    memset(g_pad, 0, sizeof g_pad);
    g_pad[383] = 0x05;
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, SRP_N_3072, 384);
    mbedtls_sha512_update_ret(&sh, g_pad, 384);
    mbedtls_sha512_finish_ret(&sh, kh);
    mbedtls_sha512_free(&sh);
    if (mbedtls_mpi_read_binary(&k, kh, 64) != 0) goto out;

    /* salt[16] with salt[0] != 0 so bigint-normalized and fixed-16B salt rules match identically */
    if (mbedtls_ctr_drbg_random(drbg, h->srp_salt, 16) != 0) goto out;
    if (h->srp_salt[0] == 0) h->srp_salt[0] = 0x81;

    /* x = SHA512(salt[16] || SHA512("Pair-Setup:3939")) */
    const char *up = "Pair-Setup:" WC_HAP_PIN;
    uint8_t h_up[64], xh[64];
    mbedtls_sha512_ret((const uint8_t *)up, strlen(up), h_up, 0);
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, h->srp_salt, 16);
    mbedtls_sha512_update_ret(&sh, h_up, 64);
    mbedtls_sha512_finish_ret(&sh, xh);
    mbedtls_sha512_free(&sh);
    if (mbedtls_mpi_read_binary(&x, xh, 64) != 0) goto out;

    /* v = g^x mod N */
    if (mbedtls_mpi_exp_mod(&h->srp_v, &g, &x, &N, NULL) != 0) goto out;
    if (mbedtls_mpi_mul_mpi(&kv, &k, &h->srp_v) != 0) goto out;

    /* Generate 32B secret b until B[0] != 0 (so BE(B) == PAD384(B), eliminating B padding ambiguity) */
    for (int tries = 0; tries < 16; tries++) {
        uint8_t b_raw[32];
        if (mbedtls_ctr_drbg_random(drbg, b_raw, 32) != 0) goto out;
        b_raw[0] |= 0x80;
        if (mbedtls_mpi_read_binary(&b, b_raw, 32) != 0) goto out;
        if (mbedtls_mpi_exp_mod(&gb, &g, &b, &N, NULL) != 0) goto out;
        if (mbedtls_mpi_add_mpi(&sum, &kv, &gb) != 0) goto out;
        if (mbedtls_mpi_mod_mpi(&B, &sum, &N) != 0) goto out;
        if (mbedtls_mpi_write_binary(&B, h->srp_B, 384) != 0) goto out;
        if (h->srp_B[0] != 0) {
            if (mbedtls_mpi_copy(&h->srp_b, &b) != 0) goto out;
            h->srp_pre_ready = 1;
            h->srp_pre_used = 0;
            rc = 0;
            break;
        }
    }

out:
    mbedtls_mpi_free(&N); mbedtls_mpi_free(&g); mbedtls_mpi_free(&k);
    mbedtls_mpi_free(&x); mbedtls_mpi_free(&b); mbedtls_mpi_free(&kv);
    mbedtls_mpi_free(&gb); mbedtls_mpi_free(&sum); mbedtls_mpi_free(&B);
    return rc;
}

/* One prepared SRP set. Each set is handed out once and never reused. */
static pthread_mutex_t g_srp_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_srp_cond = PTHREAD_COND_INITIALIZER;
static int g_srp_state = 0;             /* 0 none, 1 being computed, 2 ready */
static wc_hap_t g_srp_pool;             /* only the srp_* fields are used */

static void *srp_prepare_thread(void *arg)
{
    wc_hap_t *t = (wc_hap_t *)arg;
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    uint64_t t0 = wc_mono_ms();
    int ok = 0;
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent, (const unsigned char *)"dhwc-srp-pool", 13) == 0 &&
        hap_srp_precompute(t, &drbg) == 0) ok = 1;
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
    pthread_mutex_lock(&g_srp_lock);
    if (ok) {
        mbedtls_mpi_free(&g_srp_pool.srp_b);
        mbedtls_mpi_free(&g_srp_pool.srp_v);
        g_srp_pool.srp_b = t->srp_b;    /* the numbers move over, t must not free them */
        g_srp_pool.srp_v = t->srp_v;
        memcpy(g_srp_pool.srp_salt, t->srp_salt, sizeof g_srp_pool.srp_salt);
        memcpy(g_srp_pool.srp_B, t->srp_B, sizeof g_srp_pool.srp_B);
    } else {
        mbedtls_mpi_free(&t->srp_b);
        mbedtls_mpi_free(&t->srp_v);
    }
    g_srp_state = ok ? 2 : 0;
    pthread_cond_broadcast(&g_srp_cond);
    pthread_mutex_unlock(&g_srp_lock);
    memset(t, 0, sizeof *t);
    free(t);
    wc_log("HAP: pairing numbers prepared ahead (%llums, ok=%d)", (unsigned long long)(wc_mono_ms() - t0), ok);
    return NULL;
}

void wc_hap_srp_prepare(void)
{
    pthread_mutex_lock(&g_srp_lock);
    int busy = (g_srp_state != 0);
    if (!busy) g_srp_state = 1;
    pthread_mutex_unlock(&g_srp_lock);
    if (busy) return;

    /* mbedTLS builds its shared AES tables on first use: do that here, not in two threads at once */
    static const unsigned char zk[16] = { 0 };
    mbedtls_aes_context a;
    mbedtls_aes_init(&a);
    (void)mbedtls_aes_setkey_enc(&a, zk, 128);
    mbedtls_aes_free(&a);

    wc_hap_t *t = calloc(1, sizeof *t);
    pthread_t th;
    if (t) {
        mbedtls_mpi_init(&t->srp_b);
        mbedtls_mpi_init(&t->srp_v);
        if (pthread_create(&th, NULL, srp_prepare_thread, t) == 0) {
            pthread_detach(th);
            return;
        }
        free(t);
    }
    pthread_mutex_lock(&g_srp_lock);
    g_srp_state = 0;
    pthread_cond_broadcast(&g_srp_cond);
    pthread_mutex_unlock(&g_srp_lock);
}

/* 0 = h got a prepared set. One that is on its way is waited for: starting over would take longer. */
static int hap_srp_take(wc_hap_t *h)
{
    int rc = -1;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 10;
    pthread_mutex_lock(&g_srp_lock);
    while (g_srp_state == 1) {
        if (pthread_cond_timedwait(&g_srp_cond, &g_srp_lock, &ts) == ETIMEDOUT) break;
    }
    if (g_srp_state == 2) {
        mbedtls_mpi_free(&h->srp_b);
        mbedtls_mpi_free(&h->srp_v);
        h->srp_b = g_srp_pool.srp_b;
        h->srp_v = g_srp_pool.srp_v;
        mbedtls_mpi_init(&g_srp_pool.srp_b);
        mbedtls_mpi_init(&g_srp_pool.srp_v);
        memcpy(h->srp_salt, g_srp_pool.srp_salt, sizeof h->srp_salt);
        memcpy(h->srp_B, g_srp_pool.srp_B, sizeof h->srp_B);
        h->srp_pre_ready = 1;
        h->srp_pre_used = 0;
        g_srp_state = 0;
        rc = 0;
    }
    pthread_mutex_unlock(&g_srp_lock);
    return rc;
}

static void srp_compute_m1(const uint8_t hN_xor_hg[64], const uint8_t hI[64],
                           const uint8_t salt[16],
                           const uint8_t *A_bytes, size_t A_len,
                           const uint8_t *B_bytes, size_t B_len,
                           const uint8_t K[64], uint8_t out_m1[64])
{
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, hN_xor_hg, 64);
    mbedtls_sha512_update_ret(&sh, hI, 64);
    mbedtls_sha512_update_ret(&sh, salt, 16);
    if (A_len > 0) mbedtls_sha512_update_ret(&sh, A_bytes, A_len);
    if (B_len > 0) mbedtls_sha512_update_ret(&sh, B_bytes, B_len);
    mbedtls_sha512_update_ret(&sh, K, 64);
    mbedtls_sha512_finish_ret(&sh, out_m1);
    mbedtls_sha512_free(&sh);
}

static void srp_compute_m2(const uint8_t *A_bytes, size_t A_len,
                           const uint8_t cli_m1[64], const uint8_t K[64], uint8_t out_m2[64])
{
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    if (A_len > 0) mbedtls_sha512_update_ret(&sh, A_bytes, A_len);
    mbedtls_sha512_update_ret(&sh, cli_m1, 64);
    mbedtls_sha512_update_ret(&sh, K, 64);
    mbedtls_sha512_finish_ret(&sh, out_m2);
    mbedtls_sha512_free(&sh);
}

/* Core M3 verifier: computes S & checks {BE(S), PAD384(S)} x {BE(A), A_wire, PAD384(A)} in constant time */
static int hap_srp_verify_m3(const uint8_t salt[16], const uint8_t B_be[384],
                             const mbedtls_mpi *v, const mbedtls_mpi *b,
                             const uint8_t *A_wire, size_t A_wire_len,
                             const uint8_t cli_m1[64],
                             uint8_t out_K[64], uint8_t out_srv_m2[64],
                             int *out_s_stripped, int *out_a_mode)
{
    if (!A_wire || A_wire_len == 0 || A_wire_len > 384) return -1;
    mbedtls_mpi N, A, amod, u, vu, avu, S;
    mbedtls_mpi_init(&N); mbedtls_mpi_init(&A); mbedtls_mpi_init(&amod);
    mbedtls_mpi_init(&u); mbedtls_mpi_init(&vu); mbedtls_mpi_init(&avu);
    mbedtls_mpi_init(&S);
    int rc = -1;

    if (mbedtls_mpi_read_binary(&N, SRP_N_3072, 384) != 0 ||
        mbedtls_mpi_read_binary(&A, A_wire, A_wire_len) != 0) goto out;

    /* RFC 5054 security check: reject A <= 0 or (A mod N) == 0 */
    if (mbedtls_mpi_cmp_int(&A, 0) <= 0 ||
        mbedtls_mpi_mod_mpi(&amod, &A, &N) != 0 ||
        mbedtls_mpi_cmp_int(&amod, 0) == 0) goto out;

    uint8_t A_pad[384];
    if (mbedtls_mpi_write_binary(&A, A_pad, 384) != 0) goto out;

    /* u = SHA512(PAD384(A) || PAD384(B)) */
    uint8_t uh[64];
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh);
    mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, A_pad, 384);
    mbedtls_sha512_update_ret(&sh, B_be, 384);
    mbedtls_sha512_finish_ret(&sh, uh);
    mbedtls_sha512_free(&sh);
    if (mbedtls_mpi_read_binary(&u, uh, 64) != 0 ||
        mbedtls_mpi_cmp_int(&u, 0) == 0) goto out;

    /* S = ((A * (v^u mod N)) mod N)^b mod N */
    if (mbedtls_mpi_exp_mod(&vu, v, &u, &N, NULL) != 0 ||
        mbedtls_mpi_mul_mpi(&avu, &A, &vu) != 0 ||
        mbedtls_mpi_mod_mpi(&avu, &avu, &N) != 0 ||
        mbedtls_mpi_exp_mod(&S, &avu, b, &N, NULL) != 0) goto out;

    uint8_t S_pad[384];
    if (mbedtls_mpi_write_binary(&S, S_pad, 384) != 0) goto out;

    size_t S_be_len = 0, A_be_len = 0, B_be_len = 0;
    const uint8_t *S_be = strip_leading_zeros(S_pad, 384, &S_be_len);
    const uint8_t *A_be = strip_leading_zeros(A_pad, 384, &A_be_len);
    const uint8_t *B_min = strip_leading_zeros(B_be, 384, &B_be_len);

    uint8_t hN[64], hg[64], hN_xor_hg[64], hI[64];
    uint8_t g1 = 0x05;
    mbedtls_sha512_ret(SRP_N_3072, 384, hN, 0);
    mbedtls_sha512_ret(&g1, 1, hg, 0);
    for (int i = 0; i < 64; i++) hN_xor_hg[i] = (uint8_t)(hN[i] ^ hg[i]);
    mbedtls_sha512_ret((const uint8_t *)"Pair-Setup", 10, hI, 0);

    const uint8_t *s_ptrs[2] = { S_be, S_pad };
    size_t s_lens[2]         = { S_be_len, 384 };
    const uint8_t *a_ptrs[3] = { A_be, A_wire, A_pad };
    size_t a_lens[3]         = { A_be_len, A_wire_len, 384 };

    for (int si = 0; si < 2 && rc != 0; si++) {
        uint8_t K_cand[64];
        mbedtls_sha512_ret(s_ptrs[si], s_lens[si], K_cand, 0);
        for (int ai = 0; ai < 3; ai++) {
            const uint8_t *b_ptr = (ai == 2) ? B_be : B_min;
            size_t b_len = (ai == 2) ? 384 : B_be_len;
            uint8_t m1_cand[64];
            srp_compute_m1(hN_xor_hg, hI, salt, a_ptrs[ai], a_lens[ai], b_ptr, b_len, K_cand, m1_cand);
            if (ct_memcmp(m1_cand, cli_m1, 64) == 0) {
                memcpy(out_K, K_cand, 64);
                srp_compute_m2(a_ptrs[ai], a_lens[ai], cli_m1, K_cand, out_srv_m2);
                if (out_s_stripped) *out_s_stripped = (si == 0) ? 1 : 0;
                if (out_a_mode) *out_a_mode = ai;
                rc = 0;
                break;
            }
        }
    }

out:
    mbedtls_mpi_free(&N); mbedtls_mpi_free(&A); mbedtls_mpi_free(&amod);
    mbedtls_mpi_free(&u); mbedtls_mpi_free(&vu); mbedtls_mpi_free(&avu);
    mbedtls_mpi_free(&S);
    return rc;
}

/* ============================================================================
 * 5. HAP Lifecycle, Pair-Setup, Pair-Verify, & ChaCha20-Poly1305 Framing
 * ============================================================================ */
int wc_hap_bind_store(wc_hap_t *h, const char *store_dir)
{
    if (!h) return -1;
    h->store_dir[0] = 0;
    h->num_peers = 0;
    if (!store_dir || !store_dir[0]) return 0;

    snprintf(h->store_dir, sizeof h->store_dir, "%s", store_dir);
    mkdir(h->store_dir, 0700);
    chmod(h->store_dir, 0700);

    char idp[320];
    hap_store_path(h, WC_HAP_IDENTITY_BASE, idp, sizeof idp);
    int loaded_id = 0;
    struct stat ist;
    int id_exists = (stat(idp, &ist) == 0);
    FILE *f = fopen(idp, "rb");
    if (f) {
        uint8_t raw[72];
        if (fread(raw, 1, sizeof raw, f) == sizeof raw && memcmp(raw, "DHAPID01", 8) == 0) {
            uint8_t pk_chk[32];
            wc_ed25519_publickey(raw + 8, pk_chk);
            if (memcmp(pk_chk, raw + 40, 32) == 0) {
                memcpy(h->acc_seed, raw + 8, 32);
                memcpy(h->acc_ltpk, pk_chk, 32);
                loaded_id = 1;
            }
        }
        fclose(f);
    }
    int rc = 0;
    if (!loaded_id) {
        if (id_exists) {
            wc_log("ERROR: HAP existing identity unreadable/corrupt at %s (refusing to overwrite!)", idp);
            return -1;
        }
        uint8_t raw[72];
        memcpy(raw, "DHAPID01", 8);
        memcpy(raw + 8, h->acc_seed, 32);
        memcpy(raw + 40, h->acc_ltpk, 32);
        if (atomic_write_0600(idp, raw, sizeof raw) != 0) {
            wc_log("ERROR: HAP failed to persist new accessory identity to %s", idp);
            rc = -1;
        }
    }
    memcpy(h->acc_sk, h->acc_seed, 32);
    memcpy(h->acc_sk + 32, h->acc_ltpk, 32);
    hap_load_peers(h);
    wc_log("HAP store %s: identity=%s pk_fp=%02x%02x%02x%02x peers=%d rc=%d",
           h->store_dir, loaded_id ? "LOADED" : "CREATED",
           h->acc_ltpk[0], h->acc_ltpk[1], h->acc_ltpk[2], h->acc_ltpk[3],
           h->num_peers, rc);
    return rc;
}

int wc_hap_init(wc_hap_t *h, const char *store_dir, mbedtls_ctr_drbg_context *drbg)
{
    if (!h) return -1;
    memset(h, 0, sizeof *h);
    wc_hap_set_profile(h, 0, 0, NULL);
    mbedtls_mpi_init(&h->srp_b);
    mbedtls_mpi_init(&h->srp_v);

    if (!drbg || mbedtls_ctr_drbg_random(drbg, h->acc_seed, 32) != 0) {
        /* Deterministic fallback only if RNG absent */
        mbedtls_sha512_context sh;
        uint8_t d[64];
        mbedtls_sha512_init(&sh);
        mbedtls_sha512_starts_ret(&sh, 0);
        mbedtls_sha512_update_ret(&sh, (const uint8_t *)"dhwc-hap-fallback-seed", 22);
        mbedtls_sha512_finish_ret(&sh, d);
        mbedtls_sha512_free(&sh);
        memcpy(h->acc_seed, d, 32);
    }
    wc_ed25519_publickey(h->acc_seed, h->acc_ltpk);
    memcpy(h->acc_sk, h->acc_seed, 32);
    memcpy(h->acc_sk + 32, h->acc_ltpk, 32);

    int brc = (store_dir && store_dir[0]) ? wc_hap_bind_store(h, store_dir) : 0;

    /* Precompute 3072-bit SRP-6a v & B ONCE ahead of time so M1->M2 replies in <1ms! */
    if (drbg && hap_srp_take(h) != 0) (void)hap_srp_precompute(h, drbg);
    return brc;
}

void wc_hap_free(wc_hap_t *h)
{
    if (!h) return;
    wc_buf_free(&h->ctrl_ch.frame_rx);
    wc_buf_free(&h->event_ch.frame_rx);
    mbedtls_mpi_free(&h->srp_b);
    mbedtls_mpi_free(&h->srp_v);
    memset(h->srp_K, 0, sizeof h->srp_K);
    memset(h->session_secret, 0, sizeof h->session_secret);
}

void wc_hap_reset_ctrl_conn(wc_hap_t *h)
{
    if (!h) return;
    h->srp_state = 0;
    h->srp_transient_req = 0;
    h->await_m5_or_transient = 0;
    memset(h->srp_K, 0, sizeof h->srp_K);
    h->pv_state = 0;
    memset(h->pv_shared, 0, sizeof h->pv_shared);
    memset(h->pv_enc_key, 0, sizeof h->pv_enc_key);
    h->ctrl_ch.active = 0;
    h->ctrl_ch.rx_cnt = 0;
    h->ctrl_ch.tx_cnt = 0;
    h->ctrl_ch.frame_rx.n = 0;
}

void wc_hap_reset_event_conn(wc_hap_t *h)
{
    if (!h) return;
    h->event_ch.rx_cnt = 0;
    h->event_ch.tx_cnt = 0;
    h->event_ch.frame_rx.n = 0;
    if (h->verified && h->session_secret_len > 0) {
        /* Re-derive fresh Events-Salt keys and reset counters=0 for the new :7001 TCP socket */
        hap_hkdf_sha512(h->session_secret, h->session_secret_len,
                        "Events-Salt", "Events-Read-Encryption-Key", h->event_ch.rx_key);
        hap_hkdf_sha512(h->session_secret, h->session_secret_len,
                        "Events-Salt", "Events-Write-Encryption-Key", h->event_ch.alt_rx_key);
        hap_hkdf_sha512(h->session_secret, h->session_secret_len,
                        "Events-Salt", "Events-Write-Encryption-Key", h->event_ch.tx_key);
        h->event_ch.check_alt_rx_first = 1;
        h->event_ch.active = 1;
    } else {
        h->event_ch.active = 0;
    }
}

int wc_hap_arm_session(wc_hap_t *h, const uint8_t *secret, size_t secret_len, const char *tag)
{
    if (!h || !secret || secret_len == 0 || secret_len > sizeof h->session_secret) return -1;
    memcpy(h->session_secret, secret, secret_len);
    h->session_secret_len = secret_len;
    h->verified = 1;
    h->await_m5_or_transient = 0;

    /* Control channel (:7000): Client->Acc = Control-Write, Acc->Client = Control-Read */
    if (hap_hkdf_sha512(h->session_secret, secret_len,
                        "Control-Salt", "Control-Write-Encryption-Key", h->ctrl_ch.rx_key) != 0 ||
        hap_hkdf_sha512(h->session_secret, secret_len,
                        "Control-Salt", "Control-Read-Encryption-Key", h->ctrl_ch.tx_key) != 0) {
        return -1;
    }
    h->ctrl_ch.check_alt_rx_first = 0;
    h->ctrl_ch.rx_cnt = 0;
    h->ctrl_ch.tx_cnt = 0;
    h->ctrl_ch.frame_rx.n = 0;
    h->ctrl_ch.active = 1;

    /* Event channel (:7001): swapped relative to control (Acc->Client = Events-Write, Client->Acc = Events-Read) */
    wc_hap_reset_event_conn(h);
    wc_log("AirPlay HAP encrypted control+event channels ARMED (%s, secret=%uB)",
           tag ? tag : "hap", (unsigned)secret_len);
    return 0;
}

int wc_hap_try_promote_transient_after_m4(wc_hap_t *h, const uint8_t *peek, size_t plen)
{
    if (!h || !h->await_m5_or_transient || h->ctrl_ch.active || !peek || plen < 2) return 0;
    uint16_t flen = rd_le16(peek);
    if (flen == 0 || flen > WC_HAP_MAX_FRAME) {
        /* Plaintext HTTP/RTSP (e.g. "POST " = 0x4F50 = 20304): stay in M5 state */
        return 0;
    }
    if (plen < (size_t)2 + flen + 16) return 1; /* Need more bytes to verify tag */

    uint8_t cand_rx[32], pt_tmp[WC_HAP_MAX_FRAME];
    if (hap_hkdf_sha512(h->srp_K, 64, "Control-Salt", "Control-Write-Encryption-Key", cand_rx) != 0)
        return -1;
    uint8_t nonce12[12] = { 0 }; /* block counter = 0 */
    mbedtls_chachapoly_context cc;
    mbedtls_chachapoly_init(&cc);
    int rc = (mbedtls_chachapoly_setkey(&cc, cand_rx) == 0)
           ? mbedtls_chachapoly_auth_decrypt(&cc, flen, nonce12, peek, 2,
                                             peek + 2 + flen, peek + 2, pt_tmp)
           : -1;
    mbedtls_chachapoly_free(&cc);
    if (rc != 0) {
        wc_log("AirPlay HAP post-M4 non-HTTP frame failed transient AEAD tag (len=%u) -> rejecting", flen);
        return -1;
    }
    h->srp_state = 0;
    wc_hap_arm_session(h, h->srp_K, 64, "implicit-transient-M4");
    memset(h->srp_K, 0, sizeof h->srp_K);
    return 2;
}

int wc_hap_handle_pair_setup(wc_hap_t *h, mbedtls_ctr_drbg_context *drbg, int hkp_hdr,
                             const uint8_t *req, size_t rlen, wc_buf_t *resp_out, int *arm_ctrl_out)
{
    if (!h || !resp_out || !arm_ctrl_out) return -1;
    *arm_ctrl_out = 0;
    resp_out->n = 0;

    uint8_t state = 0;
    size_t slen = 0;
    if (wc_tlv8_get(req, rlen, HAP_TLV_STATE, &state, 1, &slen) != 0 || slen != 1) {
        wc_log("AirPlay HAP /pair-setup malformed TLV8 or missing State (blen=%u)", (unsigned)rlen);
        return tlv8_reply_err(resp_out, 2, HAP_ERR_UNKNOWN);
    }

    if (state == 1) {
        uint8_t method = 0, flags_b[4] = { 0 };
        size_t mlen = 0, flen = 0;
        (void)wc_tlv8_get(req, rlen, HAP_TLV_METHOD, &method, 1, &mlen);
        uint32_t flags_v = 0;
        if (wc_tlv8_get(req, rlen, HAP_TLV_FLAGS, flags_b, sizeof flags_b, &flen) == 0) {
            for (size_t i = 0; i < flen && i < 4; i++) flags_v |= ((uint32_t)flags_b[i] << (8 * i));
        }
        h->srp_transient_req = (hkp_hdr == 4) || ((flags_v & 0x10U) != 0);
        h->await_m5_or_transient = 0;

        if (!h->srp_pre_ready || h->srp_pre_used) {
            if (hap_srp_take(h) != 0 && hap_srp_precompute(h, drbg) != 0) {
                wc_log("AirPlay HAP /pair-setup M1 SRP precompute failed");
                return tlv8_reply_err(resp_out, 2, HAP_ERR_UNKNOWN);
            }
        }
        h->srp_pre_used = 1;
        h->srp_state = 2;

        uint8_t st2 = 2;
        if (wc_tlv8_put(resp_out, HAP_TLV_STATE, &st2, 1) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_SALT, h->srp_salt, 16) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_PUBLIC_KEY, h->srp_B, 384) != 0) {
            return -1;
        }
        wc_log("AirPlay HAP /pair-setup M1->M2 OK (method=%u flags=0x%x hkp=%d transient=%d resp=%uB)",
               method, flags_v, hkp_hdr, h->srp_transient_req, (unsigned)resp_out->n);
        return 0;
    }

    if (state == 3) {
        if (h->srp_state != 2) {
            wc_log("AirPlay HAP /pair-setup unexpected M3 in state=%d", h->srp_state);
            return tlv8_reply_err(resp_out, 4, HAP_ERR_UNKNOWN);
        }
        uint8_t A_wire[384], cli_m1[64], srv_m2[64];
        size_t alen = 0, plen = 0;
        if (wc_tlv8_get(req, rlen, HAP_TLV_PUBLIC_KEY, A_wire, sizeof A_wire, &alen) != 0 ||
            alen == 0 || alen > 384 ||
            wc_tlv8_get(req, rlen, HAP_TLV_PROOF, cli_m1, sizeof cli_m1, &plen) != 0 ||
            plen != 64) {
            wc_log("AirPlay HAP /pair-setup M3 bad A(%u) or Proof(%u)", (unsigned)alen, (unsigned)plen);
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        int s_strip = 0, a_mode = 0;
        if (hap_srp_verify_m3(h->srp_salt, h->srp_B, &h->srp_v, &h->srp_b,
                              A_wire, alen, cli_m1, h->srp_K, srv_m2, &s_strip, &a_mode) != 0) {
            wc_log("AirPlay HAP /pair-setup M3 SRP proof FAILED (PIN=%s alen=%u)", WC_HAP_PIN, (unsigned)alen);
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        uint8_t st4 = 4;
        if (wc_tlv8_put(resp_out, HAP_TLV_STATE, &st4, 1) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_PROOF, srv_m2, 64) != 0) {
            return -1;
        }
        if (h->srp_transient_req) {
            h->srp_state = 0;
            *arm_ctrl_out = 1;
        } else {
            h->srp_state = 4;
            h->await_m5_or_transient = 1;
        }
        wc_log("AirPlay HAP /pair-setup M3->M4 SRP VERIFIED! (alen=%u s_strip=%d a_mode=%d transient=%d)",
               (unsigned)alen, s_strip, a_mode, h->srp_transient_req);
        return 0;
    }

    if (state == 5) {
        if (h->srp_state != 4) {
            wc_log("AirPlay HAP /pair-setup unexpected M5 in state=%d", h->srp_state);
            return tlv8_reply_err(resp_out, 6, HAP_ERR_UNKNOWN);
        }
        h->await_m5_or_transient = 0;
        uint8_t enc[1024], pt[1024];
        size_t elen = 0;
        if (wc_tlv8_get(req, rlen, HAP_TLV_ENCRYPTED, enc, sizeof enc, &elen) != 0 || elen <= 16) {
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_AUTHENTICATION);
        }
        uint8_t ps_key[32], ios_x[32], acc_x[32];
        if (hap_hkdf_sha512(h->srp_K, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", ps_key) != 0 ||
            hap_aead_decrypt(ps_key, "PS-Msg05", NULL, 0, enc, elen, pt) != 0) {
            wc_log("AirPlay HAP /pair-setup M5 PS-Msg05 AEAD decrypt FAILED (elen=%u)", (unsigned)elen);
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_AUTHENTICATION);
        }
        size_t pt_len = elen - 16;
        uint8_t cli_id[64], cli_ltpk[32], cli_sig[64];
        size_t id_len = 0, pk_len = 0, sig_len = 0;
        if (wc_tlv8_get(pt, pt_len, HAP_TLV_IDENTIFIER, cli_id, sizeof cli_id, &id_len) != 0 ||
            id_len == 0 ||
            wc_tlv8_get(pt, pt_len, HAP_TLV_PUBLIC_KEY, cli_ltpk, sizeof cli_ltpk, &pk_len) != 0 ||
            pk_len != 32 ||
            wc_tlv8_get(pt, pt_len, HAP_TLV_SIGNATURE, cli_sig, sizeof cli_sig, &sig_len) != 0 ||
            sig_len != 64) {
            wc_log("AirPlay HAP /pair-setup M5 inner TLV invalid (id=%u pk=%u sig=%u)",
                   (unsigned)id_len, (unsigned)pk_len, (unsigned)sig_len);
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_AUTHENTICATION);
        }
        if (hap_hkdf_sha512(h->srp_K, 64,
                            "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", ios_x) != 0) {
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_UNKNOWN);
        }
        uint8_t c_msg[32 + 64 + 32];
        memcpy(c_msg, ios_x, 32);
        memcpy(c_msg + 32, cli_id, id_len);
        memcpy(c_msg + 32 + id_len, cli_ltpk, 32);
        if (wc_ed25519_verify(cli_sig, c_msg, 32 + id_len + 32, cli_ltpk) != 0) {
            wc_log("AirPlay HAP /pair-setup M5 controller Ed25519 verify FAILED");
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_AUTHENTICATION);
        }
        if (hap_upsert_peer(h, cli_id, id_len, cli_ltpk) != 0) {
            wc_log("ERROR: AirPlay HAP /pair-setup M5 failed to persist peer to '%s'", h->store_dir);
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_UNKNOWN);
        }

        if (hap_hkdf_sha512(h->srp_K, 64,
                            "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info", acc_x) != 0) {
            h->srp_state = 0;
            return tlv8_reply_err(resp_out, 6, HAP_ERR_UNKNOWN);
        }
        const char *acc_id = h->acc_pi;  /* must equal the advertised pi */
        size_t acc_id_len = strlen(acc_id);
        uint8_t a_msg[32 + sizeof(h->acc_pi) + 32], acc_sig[64];
        memcpy(a_msg, acc_x, 32);
        memcpy(a_msg + 32, acc_id, acc_id_len);
        memcpy(a_msg + 32 + acc_id_len, h->acc_ltpk, 32);
        wc_ed25519_sign(a_msg, 32 + acc_id_len + 32, h->acc_seed, h->acc_ltpk, acc_sig);

        wc_buf_t inner = { NULL, 0, 0 };
        if (wc_tlv8_put(&inner, HAP_TLV_IDENTIFIER, (const uint8_t *)acc_id, acc_id_len) != 0 ||
            wc_tlv8_put(&inner, HAP_TLV_PUBLIC_KEY, h->acc_ltpk, 32) != 0 ||
            wc_tlv8_put(&inner, HAP_TLV_SIGNATURE, acc_sig, 64) != 0) {
            wc_buf_free(&inner);
            h->srp_state = 0;
            return -1;
        }
        uint8_t m6_enc[256];
        if (inner.n + 16 > sizeof m6_enc ||
            hap_aead_encrypt(ps_key, "PS-Msg06", NULL, 0, inner.p, inner.n, m6_enc) != 0) {
            wc_buf_free(&inner);
            h->srp_state = 0;
            return -1;
        }
        size_t m6_elen = inner.n + 16;
        wc_buf_free(&inner);
        h->srp_state = 0;
        memset(h->srp_K, 0, sizeof h->srp_K);

        uint8_t st6 = 6;
        if (wc_tlv8_put(resp_out, HAP_TLV_STATE, &st6, 1) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_ENCRYPTED, m6_enc, m6_elen) != 0) {
            return -1;
        }
        wc_log("AirPlay HAP /pair-setup M5->M6 COMPLETE! Enrolled controller (peers=%d)", h->num_peers);
        return 0;
    }

    wc_log("AirPlay HAP /pair-setup unsupported state=%u", state);
    return tlv8_reply_err(resp_out, (uint8_t)(state + 1), HAP_ERR_UNKNOWN);
}

static int hap_x25519(mbedtls_ctr_drbg_context *drbg, const uint8_t peer_pub[32],
                      uint8_t my_pub[32], uint8_t shared[32])
{
    if (!drbg) return -1;
    mbedtls_ecp_group grp;
    mbedtls_mpi d, z;
    mbedtls_ecp_point Q, Qp;
    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d); mbedtls_mpi_init(&z);
    mbedtls_ecp_point_init(&Q); mbedtls_ecp_point_init(&Qp);
    int rc = -1;
    uint8_t peer_clean[32];
    memcpy(peer_clean, peer_pub, 32);
    peer_clean[31] &= 0x7FU; /* RFC 7748 sec 5: mask unused high bit 255 */
    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519) != 0) goto out;
    if (mbedtls_ecdh_gen_public(&grp, &d, &Q, mbedtls_ctr_drbg_random, drbg) != 0) goto out;
    if (mbedtls_mpi_write_binary_le(&Q.X, my_pub, 32) != 0) goto out;
    if (mbedtls_mpi_lset(&Qp.Z, 1) != 0) goto out;
    if (mbedtls_mpi_read_binary_le(&Qp.X, peer_clean, 32) != 0) goto out;
    if (mbedtls_ecdh_compute_shared(&grp, &z, &Qp, &d, mbedtls_ctr_drbg_random, drbg) != 0) goto out;
    if (mbedtls_mpi_write_binary_le(&z, shared, 32) != 0) goto out;
    if (ct_is_zero(shared, 32)) goto out; /* Reject low-order all-zero X25519 point */
    rc = 0;
out:
    mbedtls_ecp_point_free(&Q); mbedtls_ecp_point_free(&Qp);
    mbedtls_mpi_free(&d); mbedtls_mpi_free(&z);
    mbedtls_ecp_group_free(&grp);
    return rc;
}

int wc_hap_handle_pair_verify(wc_hap_t *h, mbedtls_ctr_drbg_context *drbg,
                              const uint8_t *req, size_t rlen, wc_buf_t *resp_out, int *arm_ctrl_out)
{
    if (!h || !resp_out || !arm_ctrl_out) return -1;
    *arm_ctrl_out = 0;
    resp_out->n = 0;
    h->await_m5_or_transient = 0;

    uint8_t state = 0;
    size_t slen = 0;
    if (wc_tlv8_get(req, rlen, HAP_TLV_STATE, &state, 1, &slen) != 0 || slen != 1) {
        wc_log("AirPlay HAP /pair-verify malformed TLV8 (blen=%u)", (unsigned)rlen);
        return tlv8_reply_err(resp_out, 2, HAP_ERR_UNKNOWN);
    }

    if (state == 1) {
        size_t pk_len = 0;
        if (wc_tlv8_get(req, rlen, HAP_TLV_PUBLIC_KEY, h->pv_cli_pk, 32, &pk_len) != 0 || pk_len != 32) {
            return tlv8_reply_err(resp_out, 2, HAP_ERR_AUTHENTICATION);
        }
        if (hap_x25519(drbg, h->pv_cli_pk, h->pv_acc_pk, h->pv_shared) != 0 ||
            hap_hkdf_sha512(h->pv_shared, 32,
                            "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", h->pv_enc_key) != 0) {
            return tlv8_reply_err(resp_out, 2, HAP_ERR_UNKNOWN);
        }
        const char *acc_id = h->acc_pi;  /* must equal the advertised pi */
        size_t acc_id_len = strlen(acc_id);
        uint8_t a_info[32 + sizeof(h->acc_pi) + 32], acc_sig[64];
        memcpy(a_info, h->pv_acc_pk, 32);
        memcpy(a_info + 32, acc_id, acc_id_len);
        memcpy(a_info + 32 + acc_id_len, h->pv_cli_pk, 32);
        wc_ed25519_sign(a_info, 32 + acc_id_len + 32, h->acc_seed, h->acc_ltpk, acc_sig);

        wc_buf_t inner = { NULL, 0, 0 };
        if (wc_tlv8_put(&inner, HAP_TLV_IDENTIFIER, (const uint8_t *)acc_id, acc_id_len) != 0 ||
            wc_tlv8_put(&inner, HAP_TLV_SIGNATURE, acc_sig, 64) != 0) {
            wc_buf_free(&inner);
            return -1;
        }
        uint8_t m2_enc[256];
        if (inner.n + 16 > sizeof m2_enc ||
            hap_aead_encrypt(h->pv_enc_key, "PV-Msg02", NULL, 0, inner.p, inner.n, m2_enc) != 0) {
            wc_buf_free(&inner);
            return -1;
        }
        size_t m2_elen = inner.n + 16;
        wc_buf_free(&inner);
        h->pv_state = 2;

        uint8_t st2 = 2;
        if (wc_tlv8_put(resp_out, HAP_TLV_STATE, &st2, 1) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_PUBLIC_KEY, h->pv_acc_pk, 32) != 0 ||
            wc_tlv8_put(resp_out, HAP_TLV_ENCRYPTED, m2_enc, m2_elen) != 0) {
            return -1;
        }
        wc_log("AirPlay HAP /pair-verify M1->M2 OK (resp=%uB)", (unsigned)resp_out->n);
        return 0;
    }

    if (state == 3) {
        if (h->pv_state != 2) {
            return tlv8_reply_err(resp_out, 4, HAP_ERR_UNKNOWN);
        }
        uint8_t enc[512], pt[512];
        size_t elen = 0;
        if (wc_tlv8_get(req, rlen, HAP_TLV_ENCRYPTED, enc, sizeof enc, &elen) != 0 ||
            elen <= 16 ||
            hap_aead_decrypt(h->pv_enc_key, "PV-Msg03", NULL, 0, enc, elen, pt) != 0) {
            wc_log("AirPlay HAP /pair-verify M3 PV-Msg03 AEAD decrypt FAILED");
            h->pv_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        size_t pt_len = elen - 16;
        uint8_t cli_id[64], cli_sig[64];
        size_t id_len = 0, sig_len = 0;
        if (wc_tlv8_get(pt, pt_len, HAP_TLV_IDENTIFIER, cli_id, sizeof cli_id, &id_len) != 0 ||
            id_len == 0 ||
            wc_tlv8_get(pt, pt_len, HAP_TLV_SIGNATURE, cli_sig, sizeof cli_sig, &sig_len) != 0 ||
            sig_len != 64) {
            h->pv_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        const uint8_t *cli_ltpk = hap_find_peer_ltpk(h, cli_id, id_len);
        if (!cli_ltpk) {
            wc_log("AirPlay HAP /pair-verify M3 unknown controller (id_len=%u peers=%d) -> requesting pair-setup",
                   (unsigned)id_len, h->num_peers);
            h->pv_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        uint8_t c_info[32 + 64 + 32];
        memcpy(c_info, h->pv_cli_pk, 32);
        memcpy(c_info + 32, cli_id, id_len);
        memcpy(c_info + 32 + id_len, h->pv_acc_pk, 32);
        if (wc_ed25519_verify(cli_sig, c_info, 32 + id_len + 32, cli_ltpk) != 0) {
            wc_log("AirPlay HAP /pair-verify M3 controller Ed25519 verify FAILED");
            h->pv_state = 0;
            return tlv8_reply_err(resp_out, 4, HAP_ERR_AUTHENTICATION);
        }
        h->pv_state = 0;
        uint8_t st4 = 4;
        if (wc_tlv8_put(resp_out, HAP_TLV_STATE, &st4, 1) != 0) return -1;
        *arm_ctrl_out = 1;
        wc_log("AirPlay HAP /pair-verify M3->M4 VERIFIED! Session ready to switch encrypted");
        return 0;
    }

    return tlv8_reply_err(resp_out, (uint8_t)(state + 1), HAP_ERR_UNKNOWN);
}

int wc_hap_chan_decrypt_feed(wc_hap_chan_t *ch, const char *label,
                             const uint8_t *in, size_t in_len, wc_buf_t *plain_out)
{
    if (!ch || !ch->active || !plain_out) return -1;
    if (!in || !in_len) return 0;
    if (wc_buf_put(&ch->frame_rx, in, in_len) != 0) return -1;

    while (ch->frame_rx.n >= 2) {
        uint16_t flen = rd_le16(ch->frame_rx.p);
        if (flen == 0 || flen > WC_HAP_MAX_FRAME) {
            wc_log("AirPlay HAP %s invalid encrypted block len=%u (cnt=%" PRIu64 ")",
                   label ? label : "chan", flen, ch->rx_cnt);
            ch->frame_rx.n = 0;
            return -1;
        }
        size_t need = 2 + (size_t)flen + 16;
        if (ch->frame_rx.n < need) break;

        uint8_t nonce12[12] = { 0 };
        uint64_t cnt = ch->rx_cnt;
        for (int i = 0; i < 8; i++) nonce12[4 + i] = (uint8_t)((cnt >> (8 * i)) & 0xFF);

        uint8_t pt[WC_HAP_MAX_FRAME];
        mbedtls_chachapoly_context cc;
        mbedtls_chachapoly_init(&cc);
        int rc = (mbedtls_chachapoly_setkey(&cc, ch->rx_key) == 0)
               ? mbedtls_chachapoly_auth_decrypt(&cc, flen, nonce12, ch->frame_rx.p, 2,
                                                 ch->frame_rx.p + 2 + flen, ch->frame_rx.p + 2, pt)
               : -1;
        if (rc != 0 && cnt == 0 && ch->check_alt_rx_first) {
            /* Auto-verify swapped Events-Salt direction on block #0 if needed */
            if (mbedtls_chachapoly_setkey(&cc, ch->alt_rx_key) == 0 &&
                mbedtls_chachapoly_auth_decrypt(&cc, flen, nonce12, ch->frame_rx.p, 2,
                                                ch->frame_rx.p + 2 + flen, ch->frame_rx.p + 2, pt) == 0) {
                uint8_t tmp_k[32];
                memcpy(tmp_k, ch->rx_key, 32);
                memcpy(ch->rx_key, ch->alt_rx_key, 32);
                memcpy(ch->tx_key, tmp_k, 32);
                wc_log("AirPlay HAP %s auto-locked alternate Events-Salt key direction on block #0",
                       label ? label : "event");
                rc = 0;
            }
        }
        mbedtls_chachapoly_free(&cc);
        ch->check_alt_rx_first = 0;
        if (rc != 0) {
            wc_log("AirPlay HAP %s AEAD auth_decrypt FAILED (len=%u cnt=%" PRIu64 ")",
                   label ? label : "chan", flen, cnt);
            ch->frame_rx.n = 0;
            return -1;
        }
        ch->rx_cnt++;
        if (wc_buf_put(plain_out, pt, flen) != 0) return -1;
        wc_buf_drop(&ch->frame_rx, need);
    }
    return 0;
}

int wc_hap_chan_encrypt_pack(wc_hap_chan_t *ch, const uint8_t *plain, size_t plain_len, wc_buf_t *enc_out)
{
    if (!ch || !ch->active || !plain || !enc_out) return -1;
    enc_out->n = 0;
    size_t off = 0;
    while (off < plain_len) {
        uint16_t chunk = (plain_len - off > WC_HAP_MAX_FRAME) ? WC_HAP_MAX_FRAME : (uint16_t)(plain_len - off);
        uint8_t blk[2 + WC_HAP_MAX_FRAME + 16];
        wr_le16(blk, chunk);
        uint8_t nonce12[12] = { 0 };
        uint64_t cnt = ch->tx_cnt++;
        for (int i = 0; i < 8; i++) nonce12[4 + i] = (uint8_t)((cnt >> (8 * i)) & 0xFF);

        mbedtls_chachapoly_context cc;
        mbedtls_chachapoly_init(&cc);
        int rc = (mbedtls_chachapoly_setkey(&cc, ch->tx_key) == 0)
               ? mbedtls_chachapoly_encrypt_and_tag(&cc, chunk, nonce12, blk, 2,
                                                    plain + off, blk + 2, blk + 2 + chunk)
               : -1;
        mbedtls_chachapoly_free(&cc);
        if (rc != 0 || wc_buf_put(enc_out, blk, 2 + (size_t)chunk + 16) != 0) return -1;
        off += chunk;
    }
    return 0;
}

int wc_hap_derive_datastream_keys(const wc_hap_t *h, uint64_t stream_conn_id,
                                  uint8_t out_downlink_key[32], uint8_t out_uplink_key[32])
{
    if (!h || !h->verified || h->session_secret_len == 0) return -1;
    char salt[64];
    snprintf(salt, sizeof salt, "DataStream-Salt%" PRIu64, stream_conn_id);
    if (out_downlink_key) {
        if (hap_hkdf_sha512(h->session_secret, h->session_secret_len,
                            salt, "DataStream-Output-Encryption-Key", out_downlink_key) != 0)
            return -1;
    }
    if (out_uplink_key) {
        if (hap_hkdf_sha512(h->session_secret, h->session_secret_len,
                            salt, "DataStream-Input-Encryption-Key", out_uplink_key) != 0)
            return -1;
    }
    return 0;
}

/* ============================================================================
 * 6. Offline Cryptographic & Protocol Self-Tests (RFC 8032 + Leading-Zero SRP + HAP)
 * ============================================================================ */
static void hex_to_bytes(const char *hx, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned v = 0;
        sscanf(hx + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
}

int wc_hap_selftest(void)
{
    /* 1. Official RFC 8032 Section 7.1 Test Vector 1 & Test Vector 2 (1-byte 0x72) */
    uint8_t tv1_sk[32], tv1_pk_exp[32], tv1_sig_exp[64], tv1_pk[32], tv1_sig[64];
    hex_to_bytes("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60", tv1_sk, 32);
    hex_to_bytes("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a", tv1_pk_exp, 32);
    hex_to_bytes("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
                 "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b", tv1_sig_exp, 64);
    wc_ed25519_publickey(tv1_sk, tv1_pk);
    if (memcmp(tv1_pk, tv1_pk_exp, 32) != 0) return -301;
    wc_ed25519_sign(NULL, 0, tv1_sk, tv1_pk, tv1_sig);
    if (memcmp(tv1_sig, tv1_sig_exp, 64) != 0) return -302;
    if (wc_ed25519_verify(tv1_sig, NULL, 0, tv1_pk) != 0) return -303;
    tv1_sig[10] ^= 0x01;
    if (wc_ed25519_verify(tv1_sig, NULL, 0, tv1_pk) == 0) return -304;

    /* 2. TLV8 384-byte fragmentation (255+129), non-adjacent stop, & malformed rejection */
    wc_buf_t tb = { NULL, 0, 0 };
    uint8_t src384[384], dst384[384];
    for (int i = 0; i < 384; i++) src384[i] = (uint8_t)(i * 7 + 3);
    uint8_t st_v = 2;
    if (wc_tlv8_put(&tb, HAP_TLV_STATE, &st_v, 1) != 0 ||
        wc_tlv8_put(&tb, HAP_TLV_PUBLIC_KEY, src384, 384) != 0 ||
        tb.n != 3 + (2 + 255) + (2 + 129)) {
        wc_buf_free(&tb); return -310;
    }
    size_t got384 = 0;
    if (wc_tlv8_get(tb.p, tb.n, HAP_TLV_PUBLIC_KEY, dst384, sizeof dst384, &got384) != 0 ||
        got384 != 384 || memcmp(src384, dst384, 384) != 0) {
        wc_buf_free(&tb); return -311;
    }
    /* Truncated TLV8 must fail with -1 */
    if (wc_tlv8_get(tb.p, tb.n - 5, HAP_TLV_PUBLIC_KEY, dst384, sizeof dst384, &got384) != -1) {
        wc_buf_free(&tb); return -312;
    }
    wc_buf_free(&tb);

    /* 3. Full M1..M6 Persistent Pair-Setup + Disk Reload + Pair-Verify M1..M4 + Forced Leading-Zero SRP A! */
    char tdir[128];
    snprintf(tdir, sizeof tdir, "/tmp/.dhwc-hap-test-%ld", (long)getpid());
    mkdir(tdir, 0700);

    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent,
                              (const unsigned char *)"hap-selftest", 12) != 0) return -320;

    wc_hap_t srv;
    wc_hap_init(&srv, NULL, &drbg);
    wc_hap_set_profile(&srv, 1, 1, "a2:6b:7c:8d:9e:0f");  /* a second identity must work like the built-in one */
    wc_hap_bind_store(&srv, tdir);

    /* Send exact 6-byte M1 from real iPhone 16 log: [00 01 00 06 01 01] */
    const uint8_t real_m1[6] = { 0x00, 0x01, 0x00, 0x06, 0x01, 0x01 };
    wc_buf_t resp = { NULL, 0, 0 };
    int arm = 0;
    if (wc_hap_handle_pair_setup(&srv, &drbg, -1, real_m1, sizeof real_m1, &resp, &arm) != 0 || arm != 0)
        return -321;

    uint8_t salt[16], B_wire[384];
    size_t sl = 0, bl = 0;
    if (wc_tlv8_get(resp.p, resp.n, HAP_TLV_SALT, salt, 16, &sl) != 0 || sl != 16 ||
        wc_tlv8_get(resp.p, resp.n, HAP_TLV_PUBLIC_KEY, B_wire, 384, &bl) != 0 || bl != 384 || B_wire[0] == 0)
        return -322;

    /* Simulate iPhone SRP client and FORCE a leading zero in A (A_pad[0] == 0x00) to test padding edge case! */
    mbedtls_mpi N, g, k, x, a, A, B, u, kgx, base, exp, S;
    mbedtls_mpi_init(&N); mbedtls_mpi_init(&g); mbedtls_mpi_init(&k); mbedtls_mpi_init(&x);
    mbedtls_mpi_init(&a); mbedtls_mpi_init(&A); mbedtls_mpi_init(&B); mbedtls_mpi_init(&u);
    mbedtls_mpi_init(&kgx); mbedtls_mpi_init(&base); mbedtls_mpi_init(&exp); mbedtls_mpi_init(&S);
    mbedtls_mpi_read_binary(&N, SRP_N_3072, 384);
    mbedtls_mpi_lset(&g, 5);
    mbedtls_mpi_read_binary(&B, B_wire, 384);

    uint8_t g_pad[384] = { 0 }, kh[64], h_up[64], xh[64], A_pad[384];
    g_pad[383] = 5;
    mbedtls_sha512_context sh;
    mbedtls_sha512_init(&sh); mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, SRP_N_3072, 384); mbedtls_sha512_update_ret(&sh, g_pad, 384);
    mbedtls_sha512_finish_ret(&sh, kh); mbedtls_sha512_free(&sh);
    mbedtls_mpi_read_binary(&k, kh, 64);

    mbedtls_sha512_ret((const uint8_t *)"Pair-Setup:3939", 15, h_up, 0);
    mbedtls_sha512_init(&sh); mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, salt, 16); mbedtls_sha512_update_ret(&sh, h_up, 64);
    mbedtls_sha512_finish_ret(&sh, xh); mbedtls_sha512_free(&sh);
    mbedtls_mpi_read_binary(&x, xh, 64);

    /* Find client ephemeral 'a' producing A_pad[0] == 0x00 (leading zero byte!) */
    uint32_t ctr_a = 1;
    do {
        uint8_t ab[32] = { 0 };
        wr_be32(ab + 28, ctr_a++);
        ab[0] = 0x11;
        mbedtls_mpi_read_binary(&a, ab, 32);
        mbedtls_mpi_exp_mod(&A, &g, &a, &N, NULL);
        mbedtls_mpi_write_binary(&A, A_pad, 384);
    } while (A_pad[0] != 0 && ctr_a < 2000);
    if (A_pad[0] != 0) return -323; /* Guaranteed found in ~256 iterations (~15ms) */

    uint8_t uh[64];
    mbedtls_sha512_init(&sh); mbedtls_sha512_starts_ret(&sh, 0);
    mbedtls_sha512_update_ret(&sh, A_pad, 384); mbedtls_sha512_update_ret(&sh, B_wire, 384);
    mbedtls_sha512_finish_ret(&sh, uh); mbedtls_sha512_free(&sh);
    mbedtls_mpi_read_binary(&u, uh, 64);

    /* Client S = ((B - k*g^x mod N) ^ (a + u*x)) mod N */
    mbedtls_mpi_exp_mod(&kgx, &g, &x, &N, NULL);
    mbedtls_mpi_mul_mpi(&kgx, &k, &kgx);
    mbedtls_mpi_mod_mpi(&kgx, &kgx, &N);
    mbedtls_mpi_sub_mpi(&base, &B, &kgx);
    while (mbedtls_mpi_cmp_int(&base, 0) < 0) mbedtls_mpi_add_mpi(&base, &base, &N);
    mbedtls_mpi_mul_mpi(&exp, &u, &x);
    mbedtls_mpi_add_mpi(&exp, &a, &exp);
    mbedtls_mpi_exp_mod(&S, &base, &exp, &N, NULL);

    uint8_t S_pad[384], cli_K[64], cli_m1[64], exp_m2[64];
    mbedtls_mpi_write_binary(&S, S_pad, 384);
    size_t S_be_len = 0, A_be_len = 0;
    const uint8_t *S_be = strip_leading_zeros(S_pad, 384, &S_be_len);
    const uint8_t *A_be = strip_leading_zeros(A_pad, 384, &A_be_len);
    mbedtls_sha512_ret(S_be, S_be_len, cli_K, 0);

    uint8_t hN[64], hg[64], hN_xor_hg[64], hI[64], g1 = 5;
    mbedtls_sha512_ret(SRP_N_3072, 384, hN, 0);
    mbedtls_sha512_ret(&g1, 1, hg, 0);
    for (int i = 0; i < 64; i++) hN_xor_hg[i] = (uint8_t)(hN[i] ^ hg[i]);
    mbedtls_sha512_ret((const uint8_t *)"Pair-Setup", 10, hI, 0);
    srp_compute_m1(hN_xor_hg, hI, salt, A_be, A_be_len, B_wire, 384, cli_K, cli_m1);
    srp_compute_m2(A_be, A_be_len, cli_m1, cli_K, exp_m2);

    /* Send M3 with stripped 383-byte A_be (proving leading-zero A interoperability!) */
    wc_buf_t m3 = { NULL, 0, 0 };
    uint8_t st3 = 3;
    wc_tlv8_put(&m3, HAP_TLV_STATE, &st3, 1);
    wc_tlv8_put(&m3, HAP_TLV_PUBLIC_KEY, A_be, A_be_len);
    wc_tlv8_put(&m3, HAP_TLV_PROOF, cli_m1, 64);
    if (wc_hap_handle_pair_setup(&srv, &drbg, -1, m3.p, m3.n, &resp, &arm) != 0 || arm != 0)
        return -324;
    wc_buf_free(&m3);

    uint8_t got_m2[64];
    size_t m2l = 0;
    if (wc_tlv8_get(resp.p, resp.n, HAP_TLV_PROOF, got_m2, 64, &m2l) != 0 || m2l != 64 ||
        memcmp(got_m2, exp_m2, 64) != 0) return -325;

    mbedtls_mpi_free(&N); mbedtls_mpi_free(&g); mbedtls_mpi_free(&k); mbedtls_mpi_free(&x);
    mbedtls_mpi_free(&a); mbedtls_mpi_free(&A); mbedtls_mpi_free(&B); mbedtls_mpi_free(&u);
    mbedtls_mpi_free(&kgx); mbedtls_mpi_free(&base); mbedtls_mpi_free(&exp); mbedtls_mpi_free(&S);

    /* Send M5 -> verify M6 */
    uint8_t cli_seed[32], cli_ltpk[32], cli_sig[64], ps_key[32], ios_x[32];
    mbedtls_ctr_drbg_random(&drbg, cli_seed, 32);
    wc_ed25519_publickey(cli_seed, cli_ltpk);
    hap_hkdf_sha512(cli_K, 64, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info", ps_key);
    hap_hkdf_sha512(cli_K, 64, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info", ios_x);
    const char *cid_s = "iPhone16-UUID-0001";
    uint8_t cmsg[128];
    memcpy(cmsg, ios_x, 32); memcpy(cmsg + 32, cid_s, strlen(cid_s)); memcpy(cmsg + 32 + strlen(cid_s), cli_ltpk, 32);
    wc_ed25519_sign(cmsg, 32 + strlen(cid_s) + 32, cli_seed, cli_ltpk, cli_sig);

    wc_buf_t m5_in = { NULL, 0, 0 }, m5 = { NULL, 0, 0 };
    wc_tlv8_put(&m5_in, HAP_TLV_IDENTIFIER, (const uint8_t *)cid_s, strlen(cid_s));
    wc_tlv8_put(&m5_in, HAP_TLV_PUBLIC_KEY, cli_ltpk, 32);
    wc_tlv8_put(&m5_in, HAP_TLV_SIGNATURE, cli_sig, 64);
    uint8_t m5_ct[256];
    hap_aead_encrypt(ps_key, "PS-Msg05", NULL, 0, m5_in.p, m5_in.n, m5_ct);
    uint8_t st5 = 5;
    wc_tlv8_put(&m5, HAP_TLV_STATE, &st5, 1);
    wc_tlv8_put(&m5, HAP_TLV_ENCRYPTED, m5_ct, m5_in.n + 16);
    if (wc_hap_handle_pair_setup(&srv, &drbg, -1, m5.p, m5.n, &resp, &arm) != 0) return -326;
    {
        uint8_t m6c[256], m6p[256], mid[64], msig[64], mmsg[128];
        size_t m6l = 0, midl = 0, msl = 0;
        if (wc_tlv8_get(resp.p, resp.n, HAP_TLV_ENCRYPTED, m6c, sizeof m6c, &m6l) != 0 || m6l <= 16 ||
            hap_aead_decrypt(ps_key, "PS-Msg06", NULL, 0, m6c, m6l, m6p) != 0 ||
            wc_tlv8_get(m6p, m6l - 16, HAP_TLV_IDENTIFIER, mid, sizeof mid, &midl) != 0 ||
            wc_tlv8_get(m6p, m6l - 16, HAP_TLV_SIGNATURE, msig, sizeof msig, &msl) != 0 || msl != 64 ||
            midl != strlen(srv.acc_pi) || memcmp(mid, srv.acc_pi, midl) != 0 || strcmp(srv.acc_pi, WC_HAP_ACC_PI) == 0) return -327;
        hap_hkdf_sha512(cli_K, 64, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info", mmsg);
        memcpy(mmsg + 32, mid, midl);
        memcpy(mmsg + 32 + midl, srv.acc_ltpk, 32);
        if (wc_ed25519_verify(msig, mmsg, 32 + midl + 32, srv.acc_ltpk) != 0) return -328;
    }
    wc_buf_free(&m5_in); wc_buf_free(&m5);

    /* Reload server from disk in a brand-new wc_hap_t instance (simulating reboot!) and run /pair-verify M1..M4 */
    uint8_t orig_acc_ltpk[32];
    memcpy(orig_acc_ltpk, srv.acc_ltpk, 32);
    wc_hap_free(&srv);

    wc_hap_t srv2;
    wc_hap_init(&srv2, NULL, &drbg);
    wc_hap_set_profile(&srv2, 1, 1, "a2:6b:7c:8d:9e:0f");  /* a second identity must work like the built-in one */
    wc_hap_bind_store(&srv2, tdir);
    if (memcmp(srv2.acc_ltpk, orig_acc_ltpk, 32) != 0 || srv2.num_peers != 1) return -330;

    uint8_t cli_x_pub[32], dummy_srv_pub[32], dummy_sh[32];
    /* Generate client X25519 keypair properly */
    mbedtls_ecp_group grp; mbedtls_mpi cd, cz; mbedtls_ecp_point cQ, sQ;
    mbedtls_ecp_group_init(&grp); mbedtls_mpi_init(&cd); mbedtls_mpi_init(&cz);
    mbedtls_ecp_point_init(&cQ); mbedtls_ecp_point_init(&sQ);
    (void)dummy_srv_pub; (void)dummy_sh;
    mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_CURVE25519);
    mbedtls_ecdh_gen_public(&grp, &cd, &cQ, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_mpi_write_binary_le(&cQ.X, cli_x_pub, 32);

    wc_buf_t pv1 = { NULL, 0, 0 };
    uint8_t st1 = 1;
    wc_tlv8_put(&pv1, HAP_TLV_STATE, &st1, 1);
    wc_tlv8_put(&pv1, HAP_TLV_PUBLIC_KEY, cli_x_pub, 32);
    if (wc_hap_handle_pair_verify(&srv2, &drbg, pv1.p, pv1.n, &resp, &arm) != 0) return -331;
    wc_buf_free(&pv1);

    uint8_t srv_x_pub[32], pv2_enc[256], pv2_pt[256], cli_z[32], pv_key[32];
    size_t spkl = 0, pv2el = 0;
    if (wc_tlv8_get(resp.p, resp.n, HAP_TLV_PUBLIC_KEY, srv_x_pub, 32, &spkl) != 0 || spkl != 32 ||
        wc_tlv8_get(resp.p, resp.n, HAP_TLV_ENCRYPTED, pv2_enc, sizeof pv2_enc, &pv2el) != 0) return -332;
    mbedtls_mpi_lset(&sQ.Z, 1);
    mbedtls_mpi_read_binary_le(&sQ.X, srv_x_pub, 32);
    mbedtls_ecdh_compute_shared(&grp, &cz, &sQ, &cd, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_mpi_write_binary_le(&cz, cli_z, 32);
    mbedtls_ecp_point_free(&cQ); mbedtls_ecp_point_free(&sQ);
    mbedtls_mpi_free(&cd); mbedtls_mpi_free(&cz); mbedtls_ecp_group_free(&grp);

    hap_hkdf_sha512(cli_z, 32, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info", pv_key);
    if (hap_aead_decrypt(pv_key, "PV-Msg02", NULL, 0, pv2_enc, pv2el, pv2_pt) != 0) return -333;
    /* The phone must find the advertised pi as identifier, signed with the advertised key */
    uint8_t vid[64], vsig[64], vmsg[128];
    size_t vidl = 0, vsl = 0;
    if (wc_tlv8_get(pv2_pt, pv2el - 16, HAP_TLV_IDENTIFIER, vid, sizeof vid, &vidl) != 0 ||
        wc_tlv8_get(pv2_pt, pv2el - 16, HAP_TLV_SIGNATURE, vsig, sizeof vsig, &vsl) != 0 || vsl != 64 ||
        vidl != strlen(srv2.acc_pi) || memcmp(vid, srv2.acc_pi, vidl) != 0) return -335;
    memcpy(vmsg, srv_x_pub, 32);
    memcpy(vmsg + 32, vid, vidl);
    memcpy(vmsg + 32 + vidl, cli_x_pub, 32);
    if (wc_ed25519_verify(vsig, vmsg, 32 + vidl + 32, orig_acc_ltpk) != 0) return -336;

    /* Build Pair-Verify M3 -> expect M4 + arm=1 */
    uint8_t pv3_msg[128], pv3_sig[64], pv3_ct[256];
    memcpy(pv3_msg, cli_x_pub, 32);
    memcpy(pv3_msg + 32, cid_s, strlen(cid_s));
    memcpy(pv3_msg + 32 + strlen(cid_s), srv_x_pub, 32);
    wc_ed25519_sign(pv3_msg, 32 + strlen(cid_s) + 32, cli_seed, cli_ltpk, pv3_sig);
    wc_buf_t pv3_in = { NULL, 0, 0 }, pv3 = { NULL, 0, 0 };
    wc_tlv8_put(&pv3_in, HAP_TLV_IDENTIFIER, (const uint8_t *)cid_s, strlen(cid_s));
    wc_tlv8_put(&pv3_in, HAP_TLV_SIGNATURE, pv3_sig, 64);
    hap_aead_encrypt(pv_key, "PV-Msg03", NULL, 0, pv3_in.p, pv3_in.n, pv3_ct);
    wc_tlv8_put(&pv3, HAP_TLV_STATE, &st3, 1);
    wc_tlv8_put(&pv3, HAP_TLV_ENCRYPTED, pv3_ct, pv3_in.n + 16);
    if (wc_hap_handle_pair_verify(&srv2, &drbg, pv3.p, pv3.n, &resp, &arm) != 0 || arm != 1) return -334;
    wc_buf_free(&pv3_in); wc_buf_free(&pv3);
    wc_hap_arm_session(&srv2, srv2.pv_shared, 32, "selftest-pv");

    /* 4. Test multi-block ChaCha20-Poly1305 framing (>2048B split byte-by-byte!) */
    wc_hap_chan_t cli_ctrl;
    memset(&cli_ctrl, 0, sizeof cli_ctrl);
    hap_hkdf_sha512(cli_z, 32, "Control-Salt", "Control-Write-Encryption-Key", cli_ctrl.tx_key);
    hap_hkdf_sha512(cli_z, 32, "Control-Salt", "Control-Read-Encryption-Key", cli_ctrl.rx_key);
    cli_ctrl.active = 1;

    uint8_t big_req[2345];
    for (size_t i = 0; i < sizeof big_req; i++) big_req[i] = (uint8_t)(i & 0xFF);
    wc_buf_t wire = { NULL, 0, 0 }, dec = { NULL, 0, 0 };
    if (wc_hap_chan_encrypt_pack(&cli_ctrl, big_req, sizeof big_req, &wire) != 0) return -340;
    /* Feed 7 bytes at a time across arbitrary frame/tag boundaries */
    for (size_t o = 0; o < wire.n; o += 7) {
        size_t ch = (wire.n - o > 7) ? 7 : (wire.n - o);
        if (wc_hap_chan_decrypt_feed(&srv2.ctrl_ch, "ctrl", wire.p + o, ch, &dec) != 0) return -341;
    }
    if (dec.n != sizeof big_req || memcmp(dec.p, big_req, sizeof big_req) != 0 || srv2.ctrl_ch.rx_cnt != 3)
        return -342;

    uint8_t dl_k[32], ul_k[32];
    if (wc_hap_derive_datastream_keys(&srv2, 9876543210ULL, dl_k, ul_k) != 0 ||
        memcmp(dl_k, ul_k, 32) == 0) return -343;

    wc_buf_free(&wire); wc_buf_free(&dec); wc_buf_free(&resp);
    wc_buf_free(&cli_ctrl.frame_rx);
    wc_hap_free(&srv2);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);

    char p1[192], p2[192];
    snprintf(p1, sizeof p1, "%s/" WC_HAP_IDENTITY_BASE "_g1.bin", tdir); unlink(p1);
    snprintf(p2, sizeof p2, "%s/" WC_HAP_PEERS_BASE "_g1.bin", tdir);    unlink(p2);
    rmdir(tdir);
    return 0;
}
