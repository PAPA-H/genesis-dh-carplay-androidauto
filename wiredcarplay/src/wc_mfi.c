#define _GNU_SOURCE
#include "wc_mfi.h"
#include "wc_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

#include "mbedtls/md.h"
#include "mbedtls/rsa.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pem.h"

#define I2C_SLAVE_IOCTL 0x0703

void wc_mfi_init(wc_mfi_t *m)
{
    memset(m, 0, sizeof *m);
    mbedtls_entropy_init(&m->ent);
    mbedtls_ctr_drbg_init(&m->drbg);
    const char *pers = "dhwc-mfi-rng";
    if (mbedtls_ctr_drbg_seed(&m->drbg, mbedtls_entropy_func, &m->ent,
                              (const uint8_t *)pers, strlen(pers)) == 0) {
        m->rng_inited = 1;
    }
}

void wc_mfi_free(wc_mfi_t *m)
{
    if (!m) return;
    free(m->cert_der);
    m->cert_der = NULL;
    m->cert_len = 0;
    if (m->pk_inited) {
        mbedtls_pk_free(&m->pk);
        m->pk_inited = 0;
    }
    if (m->rng_inited) {
        mbedtls_ctr_drbg_free(&m->drbg);
        mbedtls_entropy_free(&m->ent);
        m->rng_inited = 0;
    }
}

static int i2c_read_reg(int fd, uint8_t reg, uint8_t *out, size_t n)
{
    for (int tries = 0; tries < 4; tries++) {
        if (write(fd, &reg, 1) == 1 && read(fd, out, n) == (ssize_t)n)
            return 0;
        usleep(5000);
    }
    return -1;
}

static int i2c_write_reg(int fd, uint8_t reg, const uint8_t *data, size_t n)
{
    if (n > 256) return -1;
    uint8_t buf[257];
    buf[0] = reg;
    if (n) memcpy(buf + 1, data, n);
    for (int tries = 0; tries < 4; tries++) {
        if (write(fd, buf, 1 + n) == (ssize_t)(1 + n))
            return 0;
        usleep(5000);
    }
    return -1;
}

void wc_mfi_probe_i2c(wc_mfi_t *m)
{
    const int addrs[2] = { 0x10, 0x11 };
    DIR *d = opendir("/dev");
    if (!d) { wc_log("MFi I2C probe: /dev unreadable"); return; }
    struct dirent *de;
    int buses = 0;
    while ((de = readdir(d)) != NULL) {
        if (strncmp(de->d_name, "i2c-", 4) != 0) continue;
        buses++;
        char path[64];
        snprintf(path, sizeof path, "/dev/%s", de->d_name);
        int fd = open(path, O_RDWR);
        if (fd < 0) continue;
        for (int i = 0; i < 2; i++) {
            if (ioctl(fd, I2C_SLAVE_IOCTL, addrs[i]) < 0) continue;
            uint8_t info[8];
            memset(info, 0, sizeof info);
            if (i2c_read_reg(fd, 0x00, info, 8) == 0) {
                if ((info[2] == 2 || info[2] == 3) && info[0] != 0x00 && info[0] != 0xFF) {
                    m->i2c_found = 1;
                    snprintf(m->i2c_dev, sizeof m->i2c_dev, "%s", path);
                    m->i2c_addr = addrs[i];
                    m->dev_ver = info[0];
                    m->fw_ver = info[1];
                    m->proto_maj = info[2];
                    m->proto_min = info[3];
                    m->dev_id = rd_be32(info + 4);
                    wc_log("MFi I2C HIT: %s addr=0x%02x dev_ver=0x%02x fw=0x%02x proto=%u.%u dev_id=0x%08x",
                           m->i2c_dev, m->i2c_addr, m->dev_ver, m->fw_ver, m->proto_maj, m->proto_min, m->dev_id);
                    break;
                }
            }
        }
        close(fd);
        if (m->i2c_found) break;
    }
    closedir(d);
    if (!m->i2c_found)
        wc_log("MFi I2C probe: scanned %d /dev/i2c-* bus(es) at 0x10/0x11 -> none detected", buses);
}

void wc_mfi_probe_sw(wc_mfi_t *m, const char *mfi_dir)
{
    char cert_p[256], key_p[256];
    snprintf(cert_p, sizeof cert_p, "%s/accessory.p7b", mfi_dir);
    snprintf(key_p, sizeof key_p, "%s/accessory.pk8", mfi_dir);
    struct stat sc, sk;
    if (stat(cert_p, &sc) != 0 || stat(key_p, &sk) != 0) {
        wc_log("MFi SW credentials: not provisioned (expected %s + %s)", cert_p, key_p);
        return;
    }
    if (sc.st_size <= 0 || sc.st_size > 65536 || sk.st_size <= 0 || sk.st_size > 16384) {
        wc_log("MFi SW credentials: invalid size (cert=%ld key=%ld)", (long)sc.st_size, (long)sk.st_size);
        return;
    }
    FILE *fc = fopen(cert_p, "rb");
    if (!fc) return;
    uint8_t *cbuf = malloc((size_t)sc.st_size + 1);
    if (!cbuf) { fclose(fc); return; }
    size_t nr = fread(cbuf, 1, (size_t)sc.st_size, fc);
    fclose(fc);
    if (nr != (size_t)sc.st_size) { free(cbuf); return; }
    cbuf[nr] = 0;

    /* Support raw DER (.p7b/.der) and PEM-encoded X.509 / PKCS7 certificate */
    if (strstr((char *)cbuf, "-----BEGIN ")) {
        mbedtls_pem_context pem;
        mbedtls_pem_init(&pem);
        size_t use_len = 0;
        int ok_pem = (mbedtls_pem_read_buffer(&pem, "-----BEGIN CERTIFICATE-----", "-----END CERTIFICATE-----",
                                              cbuf, NULL, 0, &use_len) == 0 && pem.buflen > 0);
        if (!ok_pem) {
            mbedtls_pem_free(&pem);
            mbedtls_pem_init(&pem);
            ok_pem = (mbedtls_pem_read_buffer(&pem, "-----BEGIN PKCS7-----", "-----END PKCS7-----",
                                              cbuf, NULL, 0, &use_len) == 0 && pem.buflen > 0);
        }
        if (ok_pem) {
            uint8_t *der = malloc(pem.buflen);
            if (der) {
                memcpy(der, pem.buf, pem.buflen);
                free(cbuf);
                cbuf = der;
                nr = pem.buflen;
            }
        }
        mbedtls_pem_free(&pem);
    }
    if (nr == 0 || nr > 2048) {
        wc_log("MFi SW credentials: certificate size %u out of iAP2 bounds (1..2048)", (unsigned)nr);
        free(cbuf);
        return;
    }

    mbedtls_pk_init(&m->pk);
    m->pk_inited = 1;
    int rc = mbedtls_pk_parse_keyfile(&m->pk, key_p, NULL);
    if (rc != 0) {
        wc_log("MFi SW credentials: key parse failed (mbedtls rc=-0x%04x)", (unsigned)(-rc));
        free(cbuf);
        mbedtls_pk_free(&m->pk);
        m->pk_inited = 0;
        return;
    }
    m->cert_der = cbuf;
    m->cert_len = nr;
    m->sw_ready = 1;
    wc_log("MFi SW credentials: READY (type=%s bits=%u cert=%u bytes)",
           mbedtls_pk_get_name(&m->pk), (unsigned)mbedtls_pk_get_bitlen(&m->pk), (unsigned)m->cert_len);
}

int wc_mfi_is_ready(const wc_mfi_t *m)
{
    return m && (m->i2c_found || m->sw_ready);
}

int wc_mfi_get_cert(wc_mfi_t *m, uint8_t *out, size_t cap, size_t *out_len)
{
    if (!m || !out || !out_len) return -1;
    /* Use one consistent backend: I2C if detected, otherwise SW (never mix cert & key across backends!) */
    if (m->i2c_found) {
        int rc = -1;
        int fd = open(m->i2c_dev, O_RDWR);
        if (fd < 0) return -1;
        if (ioctl(fd, I2C_SLAVE_IOCTL, m->i2c_addr) == 0) {
            uint8_t lb[2];
            if (i2c_read_reg(fd, 0x30, lb, 2) == 0) {
                size_t clen = rd_be16(lb);
                if (clen > 0 && clen <= cap && clen <= 1280) {
                    size_t off = 0;
                    int ok = 1;
                    for (uint8_t pg = 0; off < clen && pg < 10; pg++) {
                        size_t chunk = (clen - off > 128) ? 128 : (clen - off);
                        if (i2c_read_reg(fd, (uint8_t)(0x31 + pg), out + off, chunk) != 0) {
                            ok = 0; break;
                        }
                        off += chunk;
                    }
                    if (ok) { *out_len = clen; rc = 0; }
                }
            }
        }
        close(fd);
        return rc;
    }
    if (m->sw_ready && m->cert_der && m->cert_len > 0 && m->cert_len <= cap) {
        memcpy(out, m->cert_der, m->cert_len);
        *out_len = m->cert_len;
        return 0;
    }
    return -1;
}

int wc_mfi_sign_challenge(wc_mfi_t *m, const uint8_t *challenge, size_t clen,
                          uint8_t *sig_out, size_t sig_cap, size_t *sig_len)
{
    if (!m || !challenge || !sig_out || !sig_len || (clen != 20 && clen != 32)) return -1;
    if (m->i2c_found) {
        int rc = -1;
        int fd = open(m->i2c_dev, O_RDWR);
        if (fd < 0) return -1;
        if (ioctl(fd, I2C_SLAVE_IOCTL, m->i2c_addr) == 0) {
            uint8_t len_be[2];
            wr_be16(len_be, (uint16_t)clen);
            uint8_t start_cmd = 0x01;
            if (i2c_write_reg(fd, 0x20, len_be, 2) == 0 &&
                i2c_write_reg(fd, 0x21, challenge, clen) == 0 &&
                i2c_write_reg(fd, 0x10, &start_cmd, 1) == 0) {
                uint8_t st = 0;
                for (int w = 0; w < 50; w++) {
                    usleep(10000);
                    if (i2c_read_reg(fd, 0x10, &st, 1) == 0 && (st & 0x70) == 0x10) {
                        uint8_t slb[2];
                        if (i2c_read_reg(fd, 0x11, slb, 2) == 0) {
                            size_t sl = rd_be16(slb);
                            if (sl > 0 && sl <= sig_cap && sl <= 256 &&
                                i2c_read_reg(fd, 0x12, sig_out, sl) == 0) {
                                *sig_len = sl;
                                rc = 0;
                            }
                        }
                        break;
                    }
                }
            }
        }
        close(fd);
        return rc;
    }
    if (m->sw_ready && m->pk_inited && m->rng_inited) {
        uint8_t tmp_sig[MBEDTLS_MPI_MAX_SIZE];
        mbedtls_md_type_t md_alg = (clen == 32) ? MBEDTLS_MD_SHA256 : MBEDTLS_MD_SHA1;
        size_t sl = 0;
        int rc = mbedtls_pk_sign(&m->pk, md_alg, challenge, clen,
                                 tmp_sig, &sl, mbedtls_ctr_drbg_random, &m->drbg);
        if (rc == 0 && sl > 0 && sl <= sig_cap) {
            memcpy(sig_out, tmp_sig, sl);
            *sig_len = sl;
            return 0;
        }
        wc_log("MFi SW sign failed (mbedtls rc=-0x%04x sl=%u cap=%u)", (unsigned)(-rc), (unsigned)sl, (unsigned)sig_cap);
    }
    return -1;
}

int wc_mfi_selftest(void)
{
    wc_mfi_t m;
    wc_mfi_init(&m);
    if (!m.rng_inited) { wc_mfi_free(&m); return -1; }

    /* Generate an ephemeral in-memory RSA-1024 key (fast on Atom/emulated i386) and verify sign + verify */
    mbedtls_pk_init(&m.pk);
    m.pk_inited = 1;
    if (mbedtls_pk_setup(&m.pk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0) {
        wc_mfi_free(&m); return -2;
    }
    if (mbedtls_rsa_gen_key(mbedtls_pk_rsa(m.pk), mbedtls_ctr_drbg_random, &m.drbg, 1024, 65537) != 0) {
        wc_mfi_free(&m); return -3;
    }
    static const uint8_t fake_cert[16] = { 0x30, 0x0e, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                           0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e };
    m.cert_der = malloc(sizeof fake_cert);
    if (!m.cert_der) { wc_mfi_free(&m); return -4; }
    memcpy(m.cert_der, fake_cert, sizeof fake_cert);
    m.cert_len = sizeof fake_cert;
    m.sw_ready = 1;

    uint8_t cert_out[64];
    size_t clen = 0;
    if (wc_mfi_get_cert(&m, cert_out, sizeof cert_out, &clen) != 0 || clen != sizeof fake_cert) {
        wc_mfi_free(&m); return -5;
    }
    uint8_t chal[20];
    for (int i = 0; i < 20; i++) chal[i] = (uint8_t)(0xA0 + i);
    uint8_t sig[256];
    size_t slen = 0;
    if (wc_mfi_sign_challenge(&m, chal, sizeof chal, sig, sizeof sig, &slen) != 0) {
        wc_mfi_free(&m); return -6;
    }
    if (mbedtls_pk_verify(&m.pk, MBEDTLS_MD_SHA1, chal, sizeof chal, sig, slen) != 0) {
        wc_mfi_free(&m); return -7;
    }
    wc_mfi_free(&m);
    return 0;
}
