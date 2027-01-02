#define _GNU_SOURCE
#include "wc_usbmux.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

#include "mbedtls/base64.h"
#include "mbedtls/rsa.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/bignum.h"

#define MUX_PROTO_VERSION 0
#define MUX_PROTO_SETUP   2
#define MUX_PROTO_TCP     6

#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_ACK 0x10

static uint16_t g_next_sport = 2042;

static int mux_aborted(const wc_mux_t *m)
{
    return (!g_running) || (m && m->abort_flag && *m->abort_flag);
}

static void mux_sleep_ms(const wc_mux_t *m, unsigned ms)
{
    for (unsigned elapsed = 0; elapsed < ms && !mux_aborted(m); elapsed += 100) {
        usleep(100000);
    }
}

static void sanitize_udid(const char *in, char *out, size_t cap)
{
    size_t j = 0;
    if (in) {
        for (size_t i = 0; in[i] && j + 1 < cap; i++) {
            char c = in[i];
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                (c >= 'a' && c <= 'z') || c == '-' || c == '_') {
                out[j++] = c;
            }
        }
    }
    if (j == 0) snprintf(out, cap, "default");
    else out[j] = 0;
}

/* ---------- Per-Car RSA-2048 Host Identity & Pairing Helpers (0700/0600) ---------- */
typedef struct {
    int ready;
    char dir[256];
    char host_id[48];
    char system_buid[48];
    char root_key_pem[2400];
    char root_cert_pem[2400];
    char host_key_pem[2400];
    char host_cert_pem[2400];
} wc_host_id_t;

static wc_host_id_t g_host_id;

static int write_file_secure(const char *path, const void *data, size_t len)
{
    mode_t old_um = umask(0077);
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", path, (long)getpid());
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    umask(old_um);
    if (fd < 0) return -1;
    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, (const uint8_t *)data + off, len - off);
        if (w <= 0) { close(fd); unlink(tmp); return -1; }
        off += (size_t)w;
    }
    fsync(fd);
    close(fd);
    if (rename(tmp, path) != 0) { unlink(tmp); return -1; }
    chmod(path, 0600);
    return 0;
}

static char *read_file_all(const char *path, size_t *out_len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > MAX_PLIST_LEN) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)sz + 1);
    if (!b) { fclose(f); return NULL; }
    size_t rn = fread(b, 1, (size_t)sz, f);
    fclose(f);
    b[rn] = 0;
    if (out_len) *out_len = rn;
    return b;
}

static int xml_extract_tag(const char *xml, const char *key, const char *val_tag, char *out, size_t out_sz)
{
    char kpat[96];
    snprintf(kpat, sizeof kpat, "<key>%s</key>", key);
    const char *p = strstr(xml, kpat);
    if (!p) return -1;
    p += strlen(kpat);
    char op[32], cl[32];
    snprintf(op, sizeof op, "<%s>", val_tag);
    snprintf(cl, sizeof cl, "</%s>", val_tag);
    const char *s = strstr(p, op);
    if (!s) return -1;
    s += strlen(op);
    const char *e = strstr(s, cl);
    if (!e) return -1;
    size_t n = (size_t)(e - s);
    while (n > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; n--; }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
}

static int xml_has_bool_true(const char *xml, const char *key)
{
    char kpat[96];
    snprintf(kpat, sizeof kpat, "<key>%s</key>", key);
    const char *p = strstr(xml, kpat);
    if (!p) return 0;
    p += strlen(kpat);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return (strncmp(p, "<true/>", 7) == 0);
}

static int b64_encode_str(const uint8_t *in, size_t in_len, char *out, size_t out_sz)
{
    size_t olen = 0;
    if (mbedtls_base64_encode((unsigned char *)out, out_sz, &olen, in, in_len) != 0) return -1;
    out[olen] = 0;
    return 0;
}

static int b64_decode_str(const char *b64, uint8_t *out, size_t out_sz, size_t *out_len)
{
    size_t blen = strlen(b64);
    char *clean = malloc(blen + 1);
    if (!clean) return -1;
    size_t j = 0;
    for (size_t i = 0; i < blen; i++) {
        char c = b64[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') clean[j++] = c;
    }
    clean[j] = 0;
    int rc = mbedtls_base64_decode(out, out_sz, out_len, (const unsigned char *)clean, j);
    free(clean);
    return (rc == 0) ? 0 : -1;
}

static void gen_uuid(mbedtls_ctr_drbg_context *drbg, char out[37])
{
    uint8_t r[16];
    mbedtls_ctr_drbg_random(drbg, r, 16);
    r[6] = (r[6] & 0x0f) | 0x40;
    r[8] = (r[8] & 0x3f) | 0x80;
    snprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             r[0],r[1],r[2],r[3], r[4],r[5], r[6],r[7], r[8],r[9], r[10],r[11],r[12],r[13],r[14],r[15]);
}

static int make_x509_pem(mbedtls_ctr_drbg_context *drbg, mbedtls_pk_context *subj_key,
                         mbedtls_pk_context *issuer_key, const char *subj_cn, const char *issuer_cn,
                         int is_ca, uint32_t serial_num, char *pem_out, size_t pem_sz)
{
    mbedtls_x509write_cert crt;
    mbedtls_mpi serial;
    mbedtls_x509write_crt_init(&crt);
    mbedtls_mpi_init(&serial);
    int rc = -1;
    if (mbedtls_mpi_lset(&serial, (mbedtls_mpi_sint)serial_num) != 0) goto out;
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, subj_key);
    mbedtls_x509write_crt_set_issuer_key(&crt, issuer_key);
    if (mbedtls_x509write_crt_set_subject_name(&crt, subj_cn) != 0) goto out;
    if (mbedtls_x509write_crt_set_issuer_name(&crt, issuer_cn) != 0) goto out;
    if (mbedtls_x509write_crt_set_serial(&crt, &serial) != 0) goto out;
    if (mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20360101000000") != 0) goto out;
    if (mbedtls_x509write_crt_set_basic_constraints(&crt, is_ca, is_ca ? 0 : -1) != 0) goto out;
    if (mbedtls_x509write_crt_set_subject_key_identifier(&crt) != 0) goto out;
    if (mbedtls_x509write_crt_set_key_usage(&crt, is_ca
            ? (MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_CERT_SIGN)
            : (MBEDTLS_X509_KU_DIGITAL_SIGNATURE | MBEDTLS_X509_KU_KEY_ENCIPHERMENT)) != 0) goto out;
    if (mbedtls_x509write_crt_pem(&crt, (unsigned char *)pem_out, pem_sz,
                                  mbedtls_ctr_drbg_random, drbg) == 0) rc = 0;
out:
    mbedtls_mpi_free(&serial);
    mbedtls_x509write_crt_free(&crt);
    return rc;
}

/* Random source of the long key calculation: an error ends it at once when the program has to stop */
static int keygen_rng(void *ctx, unsigned char *out, size_t n)
{
    return g_running ? mbedtls_ctr_drbg_random(ctx, out, n) : -1;
}

static int ensure_host_identity(const char *lockdown_dir)
{
    if (!lockdown_dir || !lockdown_dir[0]) return -1;
    if (g_host_id.ready && strcmp(g_host_id.dir, lockdown_dir) == 0) return 0;

    mkdir(lockdown_dir, 0700);
    chmod(lockdown_dir, 0700);
    char path[320];
    snprintf(path, sizeof path, "%s/host.plist", lockdown_dir);
    size_t flen = 0;
    char *xml = read_file_all(path, &flen);
    if (xml) {
        char b1[3200], b2[3200], b3[3200], b4[3200];
        size_t o1 = 0, o2 = 0, o3 = 0, o4 = 0;
        if (xml_extract_tag(xml, "HostID", "string", g_host_id.host_id, sizeof g_host_id.host_id) == 0 &&
            xml_extract_tag(xml, "SystemBUID", "string", g_host_id.system_buid, sizeof g_host_id.system_buid) == 0 &&
            xml_extract_tag(xml, "RootPrivateKey", "data", b1, sizeof b1) == 0 &&
            xml_extract_tag(xml, "RootCertificate", "data", b2, sizeof b2) == 0 &&
            xml_extract_tag(xml, "HostPrivateKey", "data", b3, sizeof b3) == 0 &&
            xml_extract_tag(xml, "HostCertificate", "data", b4, sizeof b4) == 0 &&
            b64_decode_str(b1, (uint8_t *)g_host_id.root_key_pem, sizeof g_host_id.root_key_pem - 1, &o1) == 0 &&
            b64_decode_str(b2, (uint8_t *)g_host_id.root_cert_pem, sizeof g_host_id.root_cert_pem - 1, &o2) == 0 &&
            b64_decode_str(b3, (uint8_t *)g_host_id.host_key_pem, sizeof g_host_id.host_key_pem - 1, &o3) == 0 &&
            b64_decode_str(b4, (uint8_t *)g_host_id.host_cert_pem, sizeof g_host_id.host_cert_pem - 1, &o4) == 0) {
            g_host_id.root_key_pem[o1] = g_host_id.root_cert_pem[o2] = 0;
            g_host_id.host_key_pem[o3] = g_host_id.host_cert_pem[o4] = 0;
            snprintf(g_host_id.dir, sizeof g_host_id.dir, "%s", lockdown_dir);
            g_host_id.ready = 1;
            free(xml);
            return 0;
        }
        free(xml);
    }

    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context rk, hk;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_pk_init(&rk);
    mbedtls_pk_init(&hk);
    int rc = -1;
    const char *pers = "dhwc-lockdown-id";
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent,
                              (const unsigned char *)pers, strlen(pers)) != 0) goto fail;

    wc_log("generating per-car RSA-2048 lockdownd identity in %s (one-time)...", path);
    wc_set_status("FIRST_SETUP");
    uint64_t gen_t0 = wc_mono_ms();
    gen_uuid(&drbg, g_host_id.host_id);
    gen_uuid(&drbg, g_host_id.system_buid);
    if (mbedtls_pk_setup(&rk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(rk), keygen_rng, &drbg, 2048, 65537) != 0) goto fail;
    if (mbedtls_pk_setup(&hk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(hk), keygen_rng, &drbg, 2048, 65537) != 0) goto fail;
    if (mbedtls_pk_write_key_pem(&rk, (unsigned char *)g_host_id.root_key_pem, sizeof g_host_id.root_key_pem) != 0) goto fail;
    if (mbedtls_pk_write_key_pem(&hk, (unsigned char *)g_host_id.host_key_pem, sizeof g_host_id.host_key_pem) != 0) goto fail;
    if (make_x509_pem(&drbg, &rk, &rk, "CN=DH-CarPlay-Root", "CN=DH-CarPlay-Root", 1, 1,
                      g_host_id.root_cert_pem, sizeof g_host_id.root_cert_pem) != 0) goto fail;
    if (make_x509_pem(&drbg, &hk, &rk, "CN=DH-CarPlay-Host", "CN=DH-CarPlay-Root", 0, 2,
                      g_host_id.host_cert_pem, sizeof g_host_id.host_cert_pem) != 0) goto fail;

    char e1[3400], e2[3400], e3[3400], e4[3400];
    b64_encode_str((const uint8_t *)g_host_id.root_key_pem, strlen(g_host_id.root_key_pem), e1, sizeof e1);
    b64_encode_str((const uint8_t *)g_host_id.root_cert_pem, strlen(g_host_id.root_cert_pem), e2, sizeof e2);
    b64_encode_str((const uint8_t *)g_host_id.host_key_pem, strlen(g_host_id.host_key_pem), e3, sizeof e3);
    b64_encode_str((const uint8_t *)g_host_id.host_cert_pem, strlen(g_host_id.host_cert_pem), e4, sizeof e4);
    char *doc = malloc(16384);
    if (doc) {
        int n = snprintf(doc, 16384,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>HostID</key><string>%s</string>\n"
            "<key>SystemBUID</key><string>%s</string>\n"
            "<key>RootPrivateKey</key><data>%s</data>\n"
            "<key>RootCertificate</key><data>%s</data>\n"
            "<key>HostPrivateKey</key><data>%s</data>\n"
            "<key>HostCertificate</key><data>%s</data>\n"
            "</dict></plist>\n",
            g_host_id.host_id, g_host_id.system_buid, e1, e2, e3, e4);
        if (n > 0 && write_file_secure(path, doc, (size_t)n) == 0) {
            snprintf(g_host_id.dir, sizeof g_host_id.dir, "%s", lockdown_dir);
            g_host_id.ready = 1;
            rc = 0;
            wc_log("lockdownd identity ready (%llums)", (unsigned long long)(wc_mono_ms() - gen_t0));
        }
        free(doc);
    }
fail:
    mbedtls_pk_free(&rk);
    mbedtls_pk_free(&hk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
    return rc;
}

int wc_lockdown_prepare(const char *lockdown_dir)
{
    return ensure_host_identity(lockdown_dir);
}

static int sign_device_cert(const uint8_t *dev_pubkey_pem, size_t dev_pubkey_len,
                            char *dev_cert_pem_out, size_t out_sz)
{
    mbedtls_entropy_context ent;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_pk_context rk, dk;
    mbedtls_entropy_init(&ent);
    mbedtls_ctr_drbg_init(&drbg);
    mbedtls_pk_init(&rk);
    mbedtls_pk_init(&dk);
    int rc = -1;
    char *pk_str = malloc(dev_pubkey_len + 1);
    if (!pk_str) goto out;
    memcpy(pk_str, dev_pubkey_pem, dev_pubkey_len);
    pk_str[dev_pubkey_len] = 0;
    const char *pers = "dhwc-devcert";
    if (mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &ent,
                              (const unsigned char *)pers, strlen(pers)) != 0) goto out;
    if (mbedtls_pk_parse_key(&rk, (const unsigned char *)g_host_id.root_key_pem,
                             strlen(g_host_id.root_key_pem) + 1, NULL, 0) != 0) goto out;
    if (mbedtls_pk_parse_public_key(&dk, (const unsigned char *)pk_str, dev_pubkey_len + 1) != 0) {
        if (mbedtls_pk_parse_public_key(&dk, dev_pubkey_pem, dev_pubkey_len) != 0) goto out;
    }
    rc = make_x509_pem(&drbg, &dk, &rk, "CN=DH-CarPlay-Device", "CN=DH-CarPlay-Root", 0, 3,
                       dev_cert_pem_out, out_sz);
out:
    free(pk_str);
    mbedtls_pk_free(&rk);
    mbedtls_pk_free(&dk);
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&ent);
    return rc;
}

/* ---------- Core usbmux v2 + pseudo-TCP engine ---------- */
void wc_mux_init(wc_mux_t *m, wc_mux_io_write_fn wr_fn, wc_mux_io_read_fn rd_fn, void *io_ctx, volatile int *abort_flag)
{
    memset(m, 0, sizeof *m);
    m->wr_fn = wr_fn;
    m->rd_fn = rd_fn;
    m->io_ctx = io_ctx;
    m->abort_flag = abort_flag;
}

static int mux_send_pkt(wc_mux_t *m, uint32_t proto, const uint8_t *hdr, size_t hlen,
                        const uint8_t *data, size_t dlen)
{
    size_t mhlen = (m->version < 2) ? 8 : 16;
    size_t total = mhlen + hlen + dlen;
    if (total > MAX_USB_BULK || !m->wr_fn) return -1;
    uint8_t pkt[MAX_USB_BULK];
    wr_be32(pkt, proto);
    wr_be32(pkt + 4, (uint32_t)total);
    if (m->version >= 2) {
        wr_be32(pkt + 8, 0xfeedfaceU);
        if (proto == MUX_PROTO_SETUP) { m->tx_seq = 0; m->rx_seq = 0xffff; }
        wr_be16(pkt + 12, m->tx_seq++);
        wr_be16(pkt + 14, m->rx_seq);
    }
    if (hlen) memcpy(pkt + mhlen, hdr, hlen);
    if (dlen) memcpy(pkt + mhlen + hlen, data, dlen);
    return m->wr_fn(m->io_ctx, pkt, total, 2000);
}

static int mux_send_tcp(wc_mux_t *m, uint8_t flags, const uint8_t *data, size_t dlen)
{
    uint8_t th[20];
    memset(th, 0, sizeof th);
    wr_be16(th + 0, m->sport);
    wr_be16(th + 2, m->dport);
    wr_be32(th + 4, m->tcp_tx_seq);
    wr_be32(th + 8, m->tcp_tx_ack);
    th[12] = (20 / 4) << 4;
    th[13] = flags;
    wr_be16(th + 14, 512);
    int rc = mux_send_pkt(m, MUX_PROTO_TCP, th, 20, data, dlen);
    if (rc == 0) {
        if (flags & TCP_SYN) m->tcp_tx_seq++;
        m->tcp_tx_seq += (uint32_t)dlen;
    }
    return rc;
}

static int mux_recv_one(wc_mux_t *m, uint8_t *out, size_t cap, unsigned tmo_ms)
{
    uint64_t end_ms = wc_mono_ms() + tmo_ms;
    while (!mux_aborted(m)) {
        if (m->mux_rx.n >= 8) {
            uint32_t expect = rd_be32(m->mux_rx.p + 4);
            if (expect < 8 || expect > cap) return -1;
            if (m->mux_rx.n >= expect) {
                memcpy(out, m->mux_rx.p, expect);
                wc_buf_drop(&m->mux_rx, expect);
                return (int)expect;
            }
        }
        if (wc_mono_ms() >= end_ms) break;
        uint8_t tmp[MAX_USB_BULK];
        int r = m->rd_fn ? m->rd_fn(m->io_ctx, tmp, sizeof tmp, 250) : -1;
        if (r < 0) return -1;
        if (r > 0 && wc_buf_put(&m->mux_rx, tmp, (size_t)r) != 0) return -1;
    }
    return 0;
}

int wc_mux_handshake(wc_mux_t *m)
{
    uint8_t vh[12];
    wr_be32(vh, 2); wr_be32(vh + 4, 0); wr_be32(vh + 8, 0);
    m->version = 0;
    if (mux_send_pkt(m, MUX_PROTO_VERSION, vh, 12, NULL, 0) != 0) return -1;
    uint8_t rx[MAX_USB_BULK];
    uint64_t end_ms = wc_mono_ms() + 3000;
    while (wc_mono_ms() < end_ms && !mux_aborted(m)) {
        int n = mux_recv_one(m, rx, sizeof rx, 500);
        if (n < 0) return -1;
        if (n < 20) continue;
        if (rd_be32(rx) != MUX_PROTO_VERSION) continue;
        uint32_t w2 = rd_be32(rx + 8);
        uint32_t maj = (n >= 28 && (w2 == 0xfeedfaceU || w2 == 0xfacefaceU)) ? rd_be32(rx + 16) : w2;
        if (maj > 10) return -1;
        m->version = (int)maj;
        if (m->version >= 2) {
            uint8_t sb = 0x07;
            if (mux_send_pkt(m, MUX_PROTO_SETUP, NULL, 0, &sb, 1) != 0) return -1;
        }
        return 0;
    }
    return -1;
}

static void mux_tls_teardown(wc_mux_t *m)
{
    if (!m->tls_active) return;
    mbedtls_ssl_free(&m->ssl);
    mbedtls_ssl_config_free(&m->conf);
    mbedtls_x509_crt_free(&m->host_crt);
    mbedtls_x509_crt_free(&m->ca_crt);
    mbedtls_pk_free(&m->host_pk);
    mbedtls_ctr_drbg_free(&m->drbg);
    mbedtls_entropy_free(&m->ent);
    m->tls_active = 0;
}

int wc_mux_tcp_connect(wc_mux_t *m, uint16_t dport)
{
    mux_tls_teardown(m);
    if (m->tcp_open) {
        mux_send_tcp(m, TCP_RST, NULL, 0);
        m->tcp_open = 0;
    }
    m->sport = g_next_sport++;
    if (g_next_sport < 2042 || g_next_sport > 60000) g_next_sport = 2042;
    m->dport = dport;
    m->tcp_tx_seq = 0;
    m->tcp_tx_ack = 0;
    m->tcp_rx.n = 0;
    m->tcp_open = 0;
    if (mux_send_tcp(m, TCP_SYN, NULL, 0) != 0) return -1;
    uint8_t *rx = malloc(65536);
    if (!rx) return -1;
    uint64_t end_ms = wc_mono_ms() + 3000;
    while (wc_mono_ms() < end_ms && !mux_aborted(m)) {
        int n = mux_recv_one(m, rx, 65536, 500);
        if (n < 0) { free(rx); return -1; }
        if (n == 0) continue;
        size_t mhlen = (m->version < 2) ? 8 : 16;
        if (m->version >= 2 && n >= 16) m->rx_seq = rd_be16(rx + 12);
        if (rd_be32(rx) != MUX_PROTO_TCP || (size_t)n < mhlen + 20) continue;
        const uint8_t *th = rx + mhlen;
        if (rd_be16(th) != m->dport || rd_be16(th + 2) != m->sport) continue;
        uint8_t fl = th[13];
        if (fl & TCP_RST) { free(rx); return -1; }
        if ((fl & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            m->tcp_tx_ack = rd_be32(th + 4) + 1;
            int rc = mux_send_tcp(m, TCP_ACK, NULL, 0);
            free(rx);
            if (rc != 0) return -1;
            m->tcp_open = 1;
            return 0;
        }
    }
    free(rx);
    return -1;
}

int wc_mux_tcp_send_all(wc_mux_t *m, const uint8_t *data, size_t len)
{
    size_t max_seg = MAX_USB_BULK - 512 - 16 - 20;
    size_t off = 0;
    while (off < len) {
        size_t chunk = (len - off > max_seg) ? max_seg : (len - off);
        if (mux_send_tcp(m, TCP_ACK, data + off, chunk) != 0) return -1;
        off += chunk;
    }
    return 0;
}

int wc_mux_tcp_recv_some(wc_mux_t *m, uint8_t *out, size_t cap, unsigned tmo_ms)
{
    if (m->tcp_rx.n > 0) {
        size_t cp = (m->tcp_rx.n < cap) ? m->tcp_rx.n : cap;
        memcpy(out, m->tcp_rx.p, cp);
        wc_buf_drop(&m->tcp_rx, cp);
        return (int)cp;
    }
    uint8_t *rx = malloc(65536);
    if (!rx) return -1;
    int n = mux_recv_one(m, rx, 65536, tmo_ms);
    if (n <= 0) { free(rx); return n; }
    size_t mhlen = (m->version < 2) ? 8 : 16;
    if (m->version >= 2 && n >= 16) m->rx_seq = rd_be16(rx + 12);
    if (rd_be32(rx) != MUX_PROTO_TCP || (size_t)n < mhlen + 20) { free(rx); return 0; }
    const uint8_t *th = rx + mhlen;
    if (rd_be16(th) != m->dport || rd_be16(th + 2) != m->sport) { free(rx); return 0; }
    uint8_t fl = th[13];
    if (fl & TCP_RST) { free(rx); return -1; }
    size_t doff = (size_t)((th[12] >> 4) * 4);
    if (doff < 20 || doff > (size_t)n - mhlen) { free(rx); return 0; }
    size_t plen = (size_t)n - mhlen - doff;
    if (plen > 0) {
        uint32_t seg_seq = rd_be32(th + 4);
        int32_t diff = (int32_t)(m->tcp_tx_ack - seg_seq);
        if (diff == 0) {
            if (wc_buf_put(&m->tcp_rx, th + doff, plen) != 0) { free(rx); return -1; }
            m->tcp_tx_ack += (uint32_t)plen;
        } else if (diff > 0 && (size_t)diff < plen) {
            size_t skip = (size_t)diff;
            if (wc_buf_put(&m->tcp_rx, th + doff + skip, plen - skip) != 0) { free(rx); return -1; }
            m->tcp_tx_ack += (uint32_t)(plen - skip);
        }
        mux_send_tcp(m, TCP_ACK, NULL, 0);
    }
    free(rx);
    if (m->tcp_rx.n > 0) {
        size_t cp = (m->tcp_rx.n < cap) ? m->tcp_rx.n : cap;
        memcpy(out, m->tcp_rx.p, cp);
        wc_buf_drop(&m->tcp_rx, cp);
        return (int)cp;
    }
    return (fl & TCP_FIN) ? -1 : 0;
}

int wc_mux_tcp_recv_exact(wc_mux_t *m, uint8_t *out, size_t want, unsigned tmo_ms)
{
    uint64_t end_ms = wc_mono_ms() + tmo_ms;
    size_t got = 0;
    while (got < want && wc_mono_ms() < end_ms && !mux_aborted(m)) {
        int r = wc_mux_tcp_recv_some(m, out + got, want - got, 300);
        if (r < 0) return -1;
        got += (size_t)r;
    }
    return (got == want) ? 0 : -1;
}

/* ---------- mbedTLS Client Upgrade over usbmux TCP ---------- */
static int mux_tls_bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    wc_mux_t *m = (wc_mux_t *)ctx;
    if (wc_mux_tcp_send_all(m, buf, len) != 0) return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
    return (int)len;
}

static int mux_tls_bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    wc_mux_t *m = (wc_mux_t *)ctx;
    int r = wc_mux_tcp_recv_some(m, buf, len, 500);
    if (r < 0) return MBEDTLS_ERR_SSL_CONN_EOF;
    if (r == 0) return MBEDTLS_ERR_SSL_WANT_READ;
    return r;
}

int wc_mux_tls_upgrade(wc_mux_t *m, const char *lockdown_dir)
{
    if (m->tls_active) return 0;
    if (ensure_host_identity(lockdown_dir) != 0) return -1;

    mbedtls_ssl_init(&m->ssl);
    mbedtls_ssl_config_init(&m->conf);
    mbedtls_x509_crt_init(&m->host_crt);
    mbedtls_x509_crt_init(&m->ca_crt);
    mbedtls_pk_init(&m->host_pk);
    mbedtls_entropy_init(&m->ent);
    mbedtls_ctr_drbg_init(&m->drbg);
    m->tls_active = 1;

    const char *pers = "dhwc-tls";
    if (mbedtls_ctr_drbg_seed(&m->drbg, mbedtls_entropy_func, &m->ent,
                              (const unsigned char *)pers, strlen(pers)) != 0 ||
        mbedtls_x509_crt_parse(&m->ca_crt, (const unsigned char *)g_host_id.root_cert_pem,
                               strlen(g_host_id.root_cert_pem) + 1) != 0 ||
        mbedtls_x509_crt_parse(&m->host_crt, (const unsigned char *)g_host_id.host_cert_pem,
                               strlen(g_host_id.host_cert_pem) + 1) != 0 ||
        mbedtls_pk_parse_key(&m->host_pk, (const unsigned char *)g_host_id.host_key_pem,
                             strlen(g_host_id.host_key_pem) + 1, NULL, 0) != 0 ||
        mbedtls_ssl_config_defaults(&m->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
        mux_tls_teardown(m);
        return -1;
    }
    mbedtls_ssl_conf_authmode(&m->conf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_ca_chain(&m->conf, &m->ca_crt, NULL);
    mbedtls_ssl_conf_own_cert(&m->conf, &m->host_crt, &m->host_pk);
    mbedtls_ssl_conf_rng(&m->conf, mbedtls_ctr_drbg_random, &m->drbg);
    if (mbedtls_ssl_setup(&m->ssl, &m->conf) != 0) {
        mux_tls_teardown(m);
        return -1;
    }
    mbedtls_ssl_set_bio(&m->ssl, m, mux_tls_bio_send, mux_tls_bio_recv, NULL);

    uint64_t end_ms = wc_mono_ms() + 8000;
    while (!mux_aborted(m) && wc_mono_ms() < end_ms) {
        int r = mbedtls_ssl_handshake(&m->ssl);
        if (r == 0) {
            wc_log("usbmux TLS handshake OK (%s)", mbedtls_ssl_get_ciphersuite(&m->ssl));
            return 0;
        }
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            wc_log("usbmux TLS handshake failed (-0x%04x)", (unsigned)(-r));
            mux_tls_teardown(m);
            return -1;
        }
    }
    mux_tls_teardown(m);
    return -1;
}

int wc_mux_stream_write(wc_mux_t *m, const uint8_t *data, size_t len)
{
    if (!m->tls_active) return wc_mux_tcp_send_all(m, data, len);
    size_t off = 0;
    while (off < len && !mux_aborted(m)) {
        int r = mbedtls_ssl_write(&m->ssl, data + off, len - off);
        if (r > 0) { off += (size_t)r; continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
        return -1;
    }
    return (off == len) ? 0 : -1;
}

int wc_mux_stream_read(wc_mux_t *m, uint8_t *out, size_t cap, unsigned tmo_ms)
{
    if (!m->tls_active) return wc_mux_tcp_recv_some(m, out, cap, tmo_ms);
    uint64_t end_ms = wc_mono_ms() + tmo_ms;
    while (!mux_aborted(m)) {
        int r = mbedtls_ssl_read(&m->ssl, out, cap);
        if (r > 0) return r;
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (wc_mono_ms() >= end_ms) return 0;
            continue;
        }
        return -1;
    }
    return 0;
}

static int mux_stream_read_exact(wc_mux_t *m, uint8_t *out, size_t want, unsigned tmo_ms)
{
    uint64_t end_ms = wc_mono_ms() + tmo_ms;
    size_t got = 0;
    while (got < want && wc_mono_ms() < end_ms && !mux_aborted(m)) {
        int r = wc_mux_stream_read(m, out + got, want - got, 300);
        if (r < 0) return -1;
        got += (size_t)r;
    }
    return (got == want) ? 0 : -1;
}

void wc_mux_close(wc_mux_t *m)
{
    mux_tls_teardown(m);
    if (m->tcp_open) {
        mux_send_tcp(m, TCP_RST, NULL, 0);
        m->tcp_open = 0;
    }
    wc_buf_free(&m->mux_rx);
    wc_buf_free(&m->tcp_rx);
}

static int lockdown_rpc(wc_mux_t *m, const char *req_xml, char **resp_out)
{
    size_t rlen = strlen(req_xml);
    uint8_t lbuf[4];
    wr_be32(lbuf, (uint32_t)rlen);
    if (wc_mux_stream_write(m, lbuf, 4) != 0) return -1;
    if (wc_mux_stream_write(m, (const uint8_t *)req_xml, rlen) != 0) return -1;
    if (mux_stream_read_exact(m, lbuf, 4, 5000) != 0) return -1;
    uint32_t dlen = rd_be32(lbuf);
    if (dlen == 0 || dlen > MAX_PLIST_LEN) return -1;
    char *resp = malloc(dlen + 1);
    if (!resp) return -1;
    if (mux_stream_read_exact(m, (uint8_t *)resp, dlen, 5000) != 0) { free(resp); return -1; }
    resp[dlen] = 0;
    *resp_out = resp;
    return 0;
}

int wc_lockdown_start_carkit(wc_mux_t *m, const char *lockdown_dir, const char *udid, int *out_port, int *out_ssl)
{
    *out_port = 0;
    if (out_ssl) *out_ssl = 0;
    if (ensure_host_identity(lockdown_dir) != 0) { wc_log("lockdown host identity init failed"); return -1; }
    if (wc_mux_handshake(m) != 0) { wc_log("usbmux v2 handshake failed"); return -1; }
    if (wc_mux_tcp_connect(m, 62078) != 0) { wc_log("usbmux connect lockdownd(62078) failed"); return -1; }

    char mudid[32];
    wc_mask_serial(udid, mudid, sizeof mudid);

    const char *qtype =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Label</key><string>dh-wired-cp</string>"
        "<key>ProtocolVersion</key><string>2</string>"
        "<key>Request</key><string>QueryType</string>"
        "</dict></plist>\n";
    char *resp = NULL;
    if (lockdown_rpc(m, qtype, &resp) != 0) { wc_log("lockdownd QueryType failed"); return -1; }
    wc_log("lockdownd QueryType OK (%s)", strstr(resp, "com.apple.mobile.lockdown") ? "lockdown" : "other");
    free(resp); resp = NULL;

    /* 1. Try cached pairing record -> StartSession (sanitized UDID path) */
    char safe_udid[96], pair_path[384];
    sanitize_udid(udid, safe_udid, sizeof safe_udid);
    snprintf(pair_path, sizeof pair_path, "%s/%s.plist", lockdown_dir, safe_udid);
    int session_ok = 0;
    int used_cached = 0;
    int need_ssl = 0;
    size_t plen = 0;
    char *saved = read_file_all(pair_path, &plen);
    if (saved) {
        char hid[64], sbuid[64];
        if (xml_extract_tag(saved, "HostID", "string", hid, sizeof hid) == 0 &&
            xml_extract_tag(saved, "SystemBUID", "string", sbuid, sizeof sbuid) == 0) {
            char req[1024];
            snprintf(req, sizeof req,
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<plist version=\"1.0\"><dict>"
                "<key>Label</key><string>dh-wired-cp</string>"
                "<key>ProtocolVersion</key><string>2</string>"
                "<key>Request</key><string>StartSession</string>"
                "<key>HostID</key><string>%s</string>"
                "<key>SystemBUID</key><string>%s</string>"
                "</dict></plist>\n", hid, sbuid);
            if (lockdown_rpc(m, req, &resp) == 0) {
                char err_s[64] = { 0 };
                if (xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s) != 0) {
                    need_ssl = xml_has_bool_true(resp, "EnableSessionSSL");
                    session_ok = 1;
                    used_cached = 1;
                    wc_log("lockdownd StartSession OK (cached trust, ssl=%d)", need_ssl);
                    wc_set_status("TRUSTED");
                } else {
                    wc_log("lockdownd StartSession rejected (%s), re-pairing", err_s);
                    if (strcmp(err_s, "InvalidHostID") == 0 ||
                        strcmp(err_s, "InvalidPairRecord") == 0) {
                        unlink(pair_path);
                    }
                }
                free(resp); resp = NULL;
            }
        }
        free(saved);
    }

    /* 2. Fresh pairing if needed: GetValue(DevicePublicKey) -> Pair -> StartSession */
    if (!session_ok) {
        const char *getpk =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>"
            "<key>Label</key><string>dh-wired-cp</string>"
            "<key>ProtocolVersion</key><string>2</string>"
            "<key>Request</key><string>GetValue</string>"
            "<key>Key</key><string>DevicePublicKey</string>"
            "</dict></plist>\n";
        char dev_pk_b64[2400];
        uint8_t dev_pk_raw[1800];
        size_t dev_pk_len = 0;
        for (int attempt = 0; attempt < 20 && !mux_aborted(m); attempt++) {
            if (lockdown_rpc(m, getpk, &resp) != 0) { wc_log("GetValue(DevicePublicKey) RPC failed"); return -1; }
            if (xml_extract_tag(resp, "Value", "data", dev_pk_b64, sizeof dev_pk_b64) == 0 &&
                b64_decode_str(dev_pk_b64, dev_pk_raw, sizeof dev_pk_raw, &dev_pk_len) == 0) {
                free(resp); resp = NULL;
                break;
            }
            char err_s[64] = { 0 };
            xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s);
            free(resp); resp = NULL;
            wc_set_status("UNLOCK_PHONE");
            if (attempt == 0 || attempt % 5 == 0)
                wc_log("iPhone %s waiting for unlock (%s)...", mudid, err_s[0] ? err_s : "locked");
            mux_sleep_ms(m, 1500);
        }
        if (dev_pk_len == 0) return -1;

        char dev_cert_pem[2400];
        if (sign_device_cert(dev_pk_raw, dev_pk_len, dev_cert_pem, sizeof dev_cert_pem) != 0) {
            wc_log("sign_device_cert failed"); return -1;
        }
        char dcert_b64[3400], hcert_b64[3400], rcert_b64[3400];
        b64_encode_str((const uint8_t *)dev_cert_pem, strlen(dev_cert_pem), dcert_b64, sizeof dcert_b64);
        b64_encode_str((const uint8_t *)g_host_id.host_cert_pem, strlen(g_host_id.host_cert_pem), hcert_b64, sizeof hcert_b64);
        b64_encode_str((const uint8_t *)g_host_id.root_cert_pem, strlen(g_host_id.root_cert_pem), rcert_b64, sizeof rcert_b64);

        char *pair_req = malloc(16384);
        if (!pair_req) return -1;
        snprintf(pair_req, 16384,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>"
            "<key>Label</key><string>dh-wired-cp</string>"
            "<key>ProtocolVersion</key><string>2</string>"
            "<key>Request</key><string>Pair</string>"
            "<key>PairingOptions</key><dict><key>ExtendedPairingErrors</key><true/></dict>"
            "<key>PairRecord</key><dict>"
            "<key>DeviceCertificate</key><data>%s</data>"
            "<key>HostCertificate</key><data>%s</data>"
            "<key>RootCertificate</key><data>%s</data>"
            "<key>HostID</key><string>%s</string>"
            "<key>SystemBUID</key><string>%s</string>"
            "</dict></dict></plist>\n",
            dcert_b64, hcert_b64, rcert_b64, g_host_id.host_id, g_host_id.system_buid);

        int paired = 0;
        for (int attempt = 0; attempt < 40 && !mux_aborted(m); attempt++) {
            if (lockdown_rpc(m, pair_req, &resp) != 0) { wc_log("Pair RPC failed"); break; }
            char err_s[64] = { 0 };
            if (xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s) != 0) {
                char escrow[1024] = { 0 };
                xml_extract_tag(resp, "EscrowBag", "data", escrow, sizeof escrow);
                char *rec = malloc(16384);
                if (rec) {
                    int n = snprintf(rec, 16384,
                        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                        "<plist version=\"1.0\"><dict>"
                        "<key>DeviceCertificate</key><data>%s</data>"
                        "<key>HostCertificate</key><data>%s</data>"
                        "<key>RootCertificate</key><data>%s</data>"
                        "<key>HostID</key><string>%s</string>"
                        "<key>SystemBUID</key><string>%s</string>"
                        "%s%s%s"
                        "</dict></plist>\n",
                        dcert_b64, hcert_b64, rcert_b64, g_host_id.host_id, g_host_id.system_buid,
                        escrow[0] ? "<key>EscrowBag</key><data>" : "", escrow, escrow[0] ? "</data>" : "");
                    if (n > 0) write_file_secure(pair_path, rec, (size_t)n);
                    free(rec);
                }
                free(resp); resp = NULL;
                paired = 1;
                wc_log("iPhone %s PAIRED (saved 0600)", mudid);
                wc_set_status("PAIRED");        /* takes the "tap Trust" notice off the screen */
                break;
            }
            free(resp); resp = NULL;
            if (strcmp(err_s, "UserDeniedPairing") == 0) {
                wc_set_status("USER_DENIED");
                wc_log("iPhone %s user denied Trust", mudid);
                break;
            }
            wc_set_status(strcmp(err_s, "PasswordProtected") == 0 ? "UNLOCK_PHONE" : "PAIRING_WAIT");
            if (attempt == 0 || attempt % 5 == 0)
                wc_log("iPhone %s waiting for [Trust] (%s)...", mudid, err_s);
            mux_sleep_ms(m, 1500);
        }
        free(pair_req);
        if (!paired) return -1;

        char sreq[1024];
        snprintf(sreq, sizeof sreq,
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>"
            "<key>Label</key><string>dh-wired-cp</string>"
            "<key>ProtocolVersion</key><string>2</string>"
            "<key>Request</key><string>StartSession</string>"
            "<key>HostID</key><string>%s</string>"
            "<key>SystemBUID</key><string>%s</string>"
            "</dict></plist>\n", g_host_id.host_id, g_host_id.system_buid);
        if (lockdown_rpc(m, sreq, &resp) != 0) { wc_log("lockdownd StartSession after Pair failed"); return -1; }
        char serr[64] = { 0 };
        if (xml_extract_tag(resp, "Error", "string", serr, sizeof serr) == 0) {
            wc_log("lockdownd StartSession after Pair rejected (%s)", serr);
            free(resp);
            return -1;
        }
        need_ssl = xml_has_bool_true(resp, "EnableSessionSSL");
        free(resp); resp = NULL;
    }

    if (need_ssl) {
        if (wc_mux_tls_upgrade(m, lockdown_dir) != 0) {
            wc_log("lockdownd EnableSessionSSL TLS upgrade failed (used_cached=%d); preserving pair record", used_cached);
            /* Do NOT unlink pair_path on transient EOF (-0x7280): iOS closes TLS while locked!
             * Retry once on a fresh TCP connection to lockdownd(62078) if cached trust was used. */
            if (used_cached && !mux_aborted(m)) {
                mux_sleep_ms(m, 600);
                if (wc_mux_tcp_connect(m, 62078) == 0 &&
                    lockdown_rpc(m, qtype, &resp) == 0) {
                    free(resp); resp = NULL;
                    size_t plen2 = 0;
                    char *saved2 = read_file_all(pair_path, &plen2);
                    int retry_ok = 0;
                    if (saved2) {
                        char hid2[64], sbuid2[64];
                        if (xml_extract_tag(saved2, "HostID", "string", hid2, sizeof hid2) == 0 &&
                            xml_extract_tag(saved2, "SystemBUID", "string", sbuid2, sizeof sbuid2) == 0) {
                            char req2[1024];
                            snprintf(req2, sizeof req2,
                                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                                "<plist version=\"1.0\"><dict>"
                                "<key>Label</key><string>dh-wired-cp</string>"
                                "<key>ProtocolVersion</key><string>2</string>"
                                "<key>Request</key><string>StartSession</string>"
                                "<key>HostID</key><string>%s</string>"
                                "<key>SystemBUID</key><string>%s</string>"
                                "</dict></plist>\n", hid2, sbuid2);
                            if (lockdown_rpc(m, req2, &resp) == 0) {
                                char e2[64] = { 0 };
                                if (xml_extract_tag(resp, "Error", "string", e2, sizeof e2) != 0) {
                                    if (!xml_has_bool_true(resp, "EnableSessionSSL") ||
                                        wc_mux_tls_upgrade(m, lockdown_dir) == 0) {
                                        retry_ok = 1;
                                    }
                                }
                                free(resp); resp = NULL;
                            }
                        }
                        free(saved2);
                    }
                    if (!retry_ok) return -1;
                } else {
                    return -1;
                }
            } else {
                return -1;
            }
        }
    }

    const char *ckreq =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Label</key><string>dh-wired-cp</string>"
        "<key>ProtocolVersion</key><string>2</string>"
        "<key>Request</key><string>StartService</string>"
        "<key>Service</key><string>com.apple.carkit.service</string>"
        "</dict></plist>\n";
    if (lockdown_rpc(m, ckreq, &resp) != 0) { wc_log("lockdownd StartService(carkit) RPC failed"); return -1; }
    char port_s[32] = { 0 };
    if (xml_extract_tag(resp, "Port", "integer", port_s, sizeof port_s) == 0) {
        int p = atoi(port_s);
        if (p >= 1 && p <= 65535) *out_port = p;
    }
    if (out_ssl) *out_ssl = xml_has_bool_true(resp, "EnableServiceSSL");
    char err_s[64] = { 0 };
    xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s);
    wc_log("lockdownd StartService(com.apple.carkit.service) -> port=%d ssl=%d err=%s",
           *out_port, out_ssl ? *out_ssl : 0, err_s[0] ? err_s : "none");
    free(resp);
    return (*out_port > 0) ? 0 : -1;
}

/* ---------- Offline Self-Test (usbmux v2 handshake + pseudo-TCP SYN/ACK + data) ---------- */
typedef struct {
    wc_buf_t rx_queue;
    int seen_ver, seen_setup, seen_syn, seen_data;
} mux_mock_t;

static int mock_mux_wr(void *ctx, const uint8_t *buf, size_t len, unsigned tmo_ms)
{
    (void)tmo_ms;
    mux_mock_t *mk = (mux_mock_t *)ctx;
    if (len < 8) return -1;
    uint32_t proto = rd_be32(buf);
    if (proto == MUX_PROTO_VERSION) {
        mk->seen_ver++;
        uint8_t rep[20];
        wr_be32(rep + 0, MUX_PROTO_VERSION);
        wr_be32(rep + 4, 20);
        wr_be32(rep + 8, 2);
        wr_be32(rep + 12, 0);
        wr_be32(rep + 16, 0);
        wc_buf_put(&mk->rx_queue, rep, sizeof rep);
    } else if (proto == MUX_PROTO_SETUP) {
        mk->seen_setup++;
    } else if (proto == MUX_PROTO_TCP && len >= 36) {
        const uint8_t *th = buf + 16;
        uint16_t sp = rd_be16(th + 0), dp = rd_be16(th + 2);
        uint32_t seq = rd_be32(th + 4);
        uint8_t fl = th[13];
        if (fl & TCP_SYN) {
            mk->seen_syn++;
            uint8_t sa[36];
            memset(sa, 0, sizeof sa);
            wr_be32(sa + 0, MUX_PROTO_TCP);
            wr_be32(sa + 4, 36);
            wr_be32(sa + 8, 0xfeedfaceU);
            wr_be16(sa + 16, dp);
            wr_be16(sa + 18, sp);
            wr_be32(sa + 20, 500);
            wr_be32(sa + 24, seq + 1);
            sa[28] = (20 / 4) << 4;
            sa[29] = TCP_SYN | TCP_ACK;
            wr_be16(sa + 30, 512);
            wc_buf_put(&mk->rx_queue, sa, sizeof sa);
        } else if (len > 36) {
            mk->seen_data++;
            /* Echo payload back over usbmux TCP */
            size_t plen = len - 36;
            uint8_t *ec = malloc(36 + plen);
            if (ec) {
                memset(ec, 0, 36);
                wr_be32(ec + 0, MUX_PROTO_TCP);
                wr_be32(ec + 4, (uint32_t)(36 + plen));
                wr_be32(ec + 8, 0xfeedfaceU);
                wr_be16(ec + 16, dp);
                wr_be16(ec + 18, sp);
                wr_be32(ec + 20, 501);
                wr_be32(ec + 24, seq + (uint32_t)plen);
                ec[28] = (20 / 4) << 4;
                ec[29] = TCP_ACK;
                wr_be16(ec + 30, 512);
                memcpy(ec + 36, buf + 36, plen);
                wc_buf_put(&mk->rx_queue, ec, 36 + plen);
                free(ec);
            }
        }
    }
    return 0;
}

static int mock_mux_rd(void *ctx, uint8_t *buf, size_t cap, unsigned tmo_ms)
{
    (void)tmo_ms;
    mux_mock_t *mk = (mux_mock_t *)ctx;
    if (mk->rx_queue.n == 0) return 0;
    size_t cp = (mk->rx_queue.n < cap) ? mk->rx_queue.n : cap;
    memcpy(buf, mk->rx_queue.p, cp);
    wc_buf_drop(&mk->rx_queue, cp);
    return (int)cp;
}

int wc_mux_selftest(void)
{
    mux_mock_t mk;
    memset(&mk, 0, sizeof mk);
    wc_mux_t m;
    wc_mux_init(&m, mock_mux_wr, mock_mux_rd, &mk, NULL);
    if (wc_mux_handshake(&m) != 0 || m.version != 2 || mk.seen_ver != 1 || mk.seen_setup != 1) {
        wc_mux_close(&m); wc_buf_free(&mk.rx_queue); return -1;
    }
    if (wc_mux_tcp_connect(&m, 62078) != 0 || !m.tcp_open || mk.seen_syn != 1) {
        wc_mux_close(&m); wc_buf_free(&mk.rx_queue); return -2;
    }
    const uint8_t msg[8] = { 0xFF, 0x5A, 0x00, 0x09, 0x80, 0x01, 0x00, 0x00 };
    uint8_t echoed[8];
    if (wc_mux_tcp_send_all(&m, msg, sizeof msg) != 0 ||
        wc_mux_tcp_recv_exact(&m, echoed, sizeof echoed, 1000) != 0 ||
        memcmp(msg, echoed, sizeof msg) != 0) {
        wc_mux_close(&m); wc_buf_free(&mk.rx_queue); return -3;
    }
    wc_mux_close(&m);
    wc_buf_free(&mk.rx_queue);
    return 0;
}
