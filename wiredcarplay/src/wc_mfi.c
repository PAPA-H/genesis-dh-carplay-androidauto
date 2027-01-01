#define _GNU_SOURCE
#include "wc_mfi.h"
#include "wc_common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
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
    if (pthread_mutex_init(&m->lock, NULL) == 0) m->lock_inited = 1;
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
    if (m->lock_inited) {
        pthread_mutex_destroy(&m->lock);
        m->lock_inited = 0;
    }
}

/* Read N bytes from register `reg`; reports distinct write/read errno if out_stage/out_err provided.
 * Apple MFi 2.0C sleeps after ~10ms of I2C idle and NACKs (EIO) the wake start byte:
 * retry up to 12 times with 10ms spacing so sleep wake & transient OEM AppMediaPlayer contention recover. */
static int i2c_read_reg_ex(int fd, uint8_t reg, uint8_t *out, size_t n, char *out_stage, int *out_err)
{
    char stg = 'w';
    int last_e = 0;
    for (int tries = 0; tries < 12; tries++) {
        errno = 0;
        ssize_t wr = write(fd, &reg, 1);
        if (wr == 1) {
            usleep(1500);
            errno = 0;
            ssize_t rr = read(fd, out, n);
            if (rr == (ssize_t)n)
                return 0;
            stg = 'r';
            last_e = (rr < 0 && errno) ? errno : EIO;
        } else {
            stg = 'w';
            last_e = (wr < 0 && errno) ? errno : EIO;
        }
        usleep(10000);
    }
    if (out_stage) *out_stage = stg;
    if (out_err) *out_err = last_e;
    return -1;
}

static int i2c_read_reg(int fd, uint8_t reg, uint8_t *out, size_t n)
{
    return i2c_read_reg_ex(fd, reg, out, n, NULL, NULL);
}

static int i2c_write_reg(int fd, uint8_t reg, const uint8_t *data, size_t n)
{
    if (n > 256) return -1;
    uint8_t buf[257];
    buf[0] = reg;
    if (n) memcpy(buf + 1, data, n);
    for (int tries = 0; tries < 6; tries++) {
        errno = 0;
        if (write(fd, buf, 1 + n) == (ssize_t)(1 + n))
            return 0;
        usleep(5000);
    }
    return -1;
}

static void log_stock_ipod_inventory(void)
{
    const char *dirs[3] = { "/dev", "/app/lib", "/usr/lib" };
    char found[512] = "";
    for (int di = 0; di < 3; di++) {
        DIR *d = opendir(dirs[di]);
        if (!d) continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            const char *nm = de->d_name;
            if (strcasestr(nm, "ipod") || strcasestr(nm, "iap") ||
                strcasestr(nm, "mfi") || strcasestr(nm, "apple") || strcasestr(nm, "auth")) {
                char item[96];
                snprintf(item, sizeof item, "%s%s/%s", found[0] ? "," : "", dirs[di], nm);
                if (strlen(found) + strlen(item) + 1 < sizeof found) strcat(found, item);
            }
        }
        closedir(d);
    }
    wc_log("stock iPod/MFi inventory: [%s]", found[0] ? found : "none");
}

static int probe_one_bus(wc_mfi_t *m, const char *bus_name, char *detail, size_t detail_sz)
{
    const int addrs[2] = { 0x10, 0x11 };
    char path[64];
    snprintf(path, sizeof path, "/dev/%s", bus_name);
    if (access(path, F_OK) != 0) return 0;

    int fd = open(path, O_RDWR);
    if (fd < 0) {
        char tmp[64];
        snprintf(tmp, sizeof tmp, "%s%s:open=%d", detail[0] ? " " : "", bus_name, errno);
        strncat(detail, tmp, detail_sz - strlen(detail) - 1);
        return 1;
    }

    for (int i = 0; i < 2; i++) {
        /* NEVER use I2C_SLAVE_FORCE: if EBUSY, log it explicitly as a finding! */
        if (ioctl(fd, I2C_SLAVE_IOCTL, addrs[i]) < 0) {
            char tmp[64];
            snprintf(tmp, sizeof tmp, "%s%s@%02x:ioctl=%d", detail[0] ? " " : "", bus_name, addrs[i], errno);
            strncat(detail, tmp, detail_sz - strlen(detail) - 1);
            continue;
        }
        /* Read registers 0x00..0x07 ONE BYTE AT A TIME (never assume 8-byte auto-increment!) */
        uint8_t info[8];
        memset(info, 0, sizeof info);
        int ok = 1;
        char stg = 'w';
        int last_e = 0;
        for (uint8_t reg = 0; reg < 8; reg++) {
            if (i2c_read_reg_ex(fd, reg, &info[reg], 1, &stg, &last_e) != 0) {
                ok = 0;
                break;
            }
        }
        if (ok) {
            wc_log("MFi I2C RAW %s@0x%02x: %02x %02x %02x %02x %02x %02x %02x %02x",
                   path, addrs[i], info[0], info[1], info[2], info[3], info[4], info[5], info[6], info[7]);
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
        } else {
            char tmp[64];
            snprintf(tmp, sizeof tmp, "%s%s@%02x:%c=%d", detail[0] ? " " : "", bus_name, addrs[i], stg, last_e);
            strncat(detail, tmp, detail_sz - strlen(detail) - 1);
        }
    }
    close(fd);
    return 1;
}

void wc_mfi_probe_i2c(wc_mfi_t *m)
{
    if (!m) return;
    if (m->lock_inited) pthread_mutex_lock(&m->lock);
    /* Verified on real 2015 Genesis DH: onboard Apple MFi 2.0C sits at /dev/i2c-0@0x11!
     * Keep i2c-9 (AppCamera bus) strictly LAST! */
    static const char *ordered[4] = { "i2c-0", "i2c-1", "i2c-8", "i2c-9" };
    char detail[512] = "";
    FILE *cf = fopen("/rw_data/dhwc/mfi-i2c.cache", "r");
    if (cf) {
        char cbus[32] = "";
        unsigned caddr = 0;
        if (fscanf(cf, "%31s 0x%x", cbus, &caddr) == 2 && (caddr == 0x10 || caddr == 0x11)) {
            int allowed = 0;
            for (int i = 0; i < 4; i++) {
                if (strcmp(cbus, ordered[i]) == 0) { allowed = 1; break; }
            }
            if (allowed) {
                probe_one_bus(m, cbus, detail, sizeof detail);
                if (m->i2c_found) {
                    wc_log("MFi I2C probe: verified cached bus %s@0x%02x without full scan", m->i2c_dev, m->i2c_addr);
                    fclose(cf);
                    if (m->lock_inited) pthread_mutex_unlock(&m->lock);
                    return;
                }
            }
        }
        fclose(cf);
    }

    int buses = 0;
    for (int i = 0; i < 4 && !m->i2c_found; i++) {
        buses += probe_one_bus(m, ordered[i], detail, sizeof detail);
    }
    if (m->i2c_found) {
        const char *bn = strrchr(m->i2c_dev, '/');
        FILE *wf = fopen("/rw_data/dhwc/mfi-i2c.cache", "w");
        if (wf && bn) {
            fprintf(wf, "%s 0x%02x\n", bn + 1, m->i2c_addr);
            fclose(wf);
        } else if (wf) {
            fclose(wf);
        }
    } else {
        wc_log("MFi I2C probe: scanned %d /dev/i2c-* bus(es) in safe order (0,1,8,9) -> none (%s)", buses, detail);
        log_stock_ipod_inventory();
    }
    if (m->lock_inited) pthread_mutex_unlock(&m->lock);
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
    if (m->lock_inited) pthread_mutex_lock(&m->lock);
    if (m->i2c_found) {
        if (m->i2c_cert_len > 0 && m->i2c_cert_len <= cap) {
            memcpy(out, m->i2c_cert_cache, m->i2c_cert_len);
            *out_len = m->i2c_cert_len;
            if (m->lock_inited) pthread_mutex_unlock(&m->lock);
            return 0;
        }
        int rc = -1;
        int fd = open(m->i2c_dev, O_RDWR);
        if (fd >= 0) {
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
                        if (ok && clen >= 16 && out[0] == 0x30) {
                            *out_len = clen;
                            if (clen <= sizeof m->i2c_cert_cache) {
                                memcpy(m->i2c_cert_cache, out, clen);
                                m->i2c_cert_len = clen;
                            }
                            rc = 0;
                        } else if (ok) {
                            wc_log("MFi I2C cert rejected (corrupt header 0x%02x clen=%u)", out[0], (unsigned)clen);
                        }
                    }
                }
            }
            close(fd);
        }
        if (m->lock_inited) pthread_mutex_unlock(&m->lock);
        return rc;
    }
    if (m->sw_ready && m->cert_der && m->cert_len > 0 && m->cert_len <= cap) {
        memcpy(out, m->cert_der, m->cert_len);
        *out_len = m->cert_len;
        if (m->lock_inited) pthread_mutex_unlock(&m->lock);
        return 0;
    }
    if (m->lock_inited) pthread_mutex_unlock(&m->lock);
    return -1;
}

int wc_mfi_sign_challenge(wc_mfi_t *m, const uint8_t *challenge, size_t clen,
                          uint8_t *sig_out, size_t sig_cap, size_t *sig_len)
{
    if (!m || !challenge || !sig_out || !sig_len) return -1;
    if (clen != 20 && clen != 32) {
        wc_log("MFi sign FAILED: unsupported challenge length=%u", (unsigned)clen);
        return -1;
    }
    if (m->lock_inited) pthread_mutex_lock(&m->lock);
    if (m->i2c_found) {
        int rc = -1;
        for (int attempt = 0; attempt < 2 && rc != 0; attempt++) {
            int fd = open(m->i2c_dev, O_RDWR);
            if (fd < 0) {
                wc_log("MFi I2C sign FAILED: open(%s) errno=%d", m->i2c_dev, errno);
                break;
            }
            if (ioctl(fd, I2C_SLAVE_IOCTL, m->i2c_addr) != 0) {
                wc_log("MFi I2C sign FAILED: ioctl(I2C_SLAVE 0x%02x) errno=%d", m->i2c_addr, errno);
                close(fd);
                break;
            }
            uint8_t len_be[2];
            wr_be16(len_be, (uint16_t)clen);
            uint8_t start_cmd = 0x01;
            uint8_t st = 0, err_reg = 0;
            int st_ok = 0, er_ok = 0;
            const char *fail_step = "poll_timeout";
            if (i2c_write_reg(fd, 0x20, len_be, 2) != 0) {
                fail_step = "write_0x20_len";
            } else if (i2c_write_reg(fd, 0x21, challenge, clen) != 0) {
                fail_step = "write_0x21_chal";
            } else if (i2c_write_reg(fd, 0x10, &start_cmd, 1) != 0) {
                fail_step = "write_0x10_start";
            } else {
                for (int w = 0; w < 150; w++) {
                    usleep(10000);
                    if (i2c_read_reg(fd, 0x10, &st, 1) == 0) {
                        st_ok = 1;
                        if ((st & 0x70) == 0x10) {
                            uint8_t slb[2];
                            if (i2c_read_reg(fd, 0x11, slb, 2) != 0) {
                                fail_step = "read_0x11_siglen";
                            } else {
                                size_t sl = rd_be16(slb);
                                if (sl == 0 || sl > sig_cap || sl > 256) {
                                    fail_step = "bad_siglen";
                                } else if (i2c_read_reg(fd, 0x12, sig_out, sl) != 0) {
                                    fail_step = "read_0x12_sig";
                                } else {
                                    *sig_len = sl;
                                    rc = 0;
                                }
                            }
                            break;
                        }
                        if (st & 0x80) { fail_step = "chip_err_bit"; break; }
                    }
                }
            }
            if (rc != 0) {
                er_ok = (i2c_read_reg(fd, 0x05, &err_reg, 1) == 0);
                wc_log("MFi I2C sign attempt %d FAILED: step=%s clen=%u st_ok=%d status_reg(0x10)=0x%02x er_ok=%d err_reg(0x05)=0x%02x",
                       attempt + 1, fail_step, (unsigned)clen, st_ok, st, er_ok, err_reg);
            }
            close(fd);
            if (rc != 0 && attempt == 0) usleep(50000);
        }
        if (m->lock_inited) pthread_mutex_unlock(&m->lock);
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
            if (m->lock_inited) pthread_mutex_unlock(&m->lock);
            return 0;
        }
        wc_log("MFi SW sign failed (mbedtls rc=-0x%04x sl=%u cap=%u)", (unsigned)(-rc), (unsigned)sl, (unsigned)sig_cap);
    }
    if (m->lock_inited) pthread_mutex_unlock(&m->lock);
    return -1;
}

int wc_mfi_selftest(void)
{
    wc_mfi_t m;
    wc_mfi_init(&m);
    if (!m.rng_inited) { wc_mfi_free(&m); return -1; }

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
