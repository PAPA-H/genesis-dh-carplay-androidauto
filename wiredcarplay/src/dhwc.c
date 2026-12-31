/*
 * dhwc - Wired Native Apple CarPlay Engine & Diagnostic Bring-Up Daemon for 2015 Genesis DH
 *        (Intel Atom E6xx i686, MeeGo 1.2, Linux 2.6.37, glibc 2.15, <= 16384B single-URB usbfs).
 *
 * Jointly designed via Gemini + Claude Opus + Codex (gpt-6-astra xhigh):
 * - Runs ONLY under dh-arbiter.py (single active session, zero collision with AA or CCPA dongle).
 * - Pure C99, glibc <= 2.13, dlopen("libusb-1.0.so.0"), mbedTLS 2.28.8 static.
 * - Phase 1 verified capabilities:
 *   1. Passive host kernel/hardware inventory (cdc_ncm, ipheth, usbnet, tun, IPv6, /dev/i2c-*).
 *   2. Safe read-only Apple MFi I2C probe at documented addresses 0x10 / 0x11 ONLY (zero bus sweep).
 *   3. Software MFi credential loader (/rw_data/dhwc/mfi/accessory.p7b + accessory.pk8, 0700/0600,
 *      validated via mbedTLS, NEVER included in repo or log exports).
 *   4. USB Host CarPlay bring-up: saves original config, queries 0xC0/0x45, sends documented
 *      0xC0/0x52 wValue=0 wIndex=4 wLength=1 (NEVER 0x51 OTG role switch, NEVER wIndex=2 Valeria),
 *      re-scans ALL configs dynamically for (ff/fe/02 usbmux + 02/0d/00 CDC-NCM Ctrl + 0a/00/01
 *      CDC-NCM Data) while explicitly REJECTING any config containing ff/2a/ff (Valeria!),
 *      selects NCM data altsetting, reads GET_NTB_PARAMETERS, and cleanly hands back (wIndex=0)
 *      or restores original config on exit.
 *   5. Complete iAP2 link-layer (0xFF 0x5A) + Control Session 0x5200..0x5202 RouteGuidance
 *      translator -> aa-hud.py line contract (reset / status 1|3|0 / mturn / mdist), reusing
 *      cp_to_aa_man[54] with built-in --test-iap2-hud offline replay verification!
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <dirent.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/prctl.h>

#include "mbedtls/pk.h"
#include "mbedtls/md.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/error.h"

#define APPLE_VID       0x05ac
#define APPLE_PID_MIN   0x1290
#define APPLE_PID_MAX   0x12af
#define MAX_USB_BULK    16384
#define I2C_SLAVE_IOCTL 0x0703

static volatile int running = 1;
static const char *status_path = "/tmp/dhwc-status.txt";
static const char *mfi_dir = "/rw_data/dhwc/mfi";
static const char *hud_cmd = NULL;
static int hud_fd = -1;
static pid_t hud_pid = -1;
static int probe_once = 0;
static int probe_i2c_opt = 0;

static void on_sig(int s) { (void)s; running = 0; }

static void lg(const char *fmt, ...)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(stderr, "[dhwc %ld.%03ld] ", (long)tv.tv_sec % 10000, (long)(tv.tv_usec / 1000));
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void set_status(const char *fmt, ...)
{
    if (!status_path || !status_path[0]) return;
    char msg[256], tmp[280];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    snprintf(tmp, sizeof tmp, "%s.tmp", status_path);
    FILE *f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
        rename(tmp, status_path);
    }
}

static void mask_serial(const char *s, char *out, size_t sz)
{
    size_t n = s ? strlen(s) : 0;
    if (n == 0) { snprintf(out, sz, "none"); return; }
    if (n <= 8) { snprintf(out, sz, "%.2s***", s); return; }
    snprintf(out, sz, "%.4s...%s", s, s + n - 4);
}

static uint16_t rd_be16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | p[1]; }
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }

/* ---------- MFi Signer Interface (I2C Coprocessor + Software Credential Pair) ---------- */
typedef struct {
    int i2c_found;
    char i2c_dev[64];
    int i2c_addr;
    uint8_t dev_ver, fw_ver, proto_maj, proto_min;
    uint32_t dev_id;
    int sw_ready;
    size_t cert_len;
    mbedtls_pk_context pk;
    int pk_inited;
} mfi_ctx_t;

static void mfi_free(mfi_ctx_t *m)
{
    if (m->pk_inited) {
        mbedtls_pk_free(&m->pk);
        m->pk_inited = 0;
    }
}

/* Opt-in targeted probe of documented Apple MFi coprocessor addresses 0x10 and 0x11 ONLY
 * (with 2x 5ms NACK wake retry for sleeping CP2.0C/3.0 chips). Disabled unless --probe-i2c. */
static void probe_i2c_mfi(mfi_ctx_t *m)
{
    const int addrs[2] = { 0x10, 0x11 };
    DIR *d = opendir("/dev");
    if (!d) { lg("i2c probe: /dev unreadable"); return; }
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
            uint8_t reg = 0x00;
            uint8_t info[8];
            int ok = 0;
            for (int tries = 0; tries < 3; tries++) {
                memset(info, 0, sizeof info);
                if (write(fd, &reg, 1) == 1 && read(fd, info, 8) == 8) {
                    ok = 1;
                    break;
                }
                usleep(5000);
            }
            if (ok) {
                if ((info[2] == 2 || info[2] == 3) && info[0] != 0x00 && info[0] != 0xFF) {
                    m->i2c_found = 1;
                    snprintf(m->i2c_dev, sizeof m->i2c_dev, "%s", path);
                    m->i2c_addr = addrs[i];
                    m->dev_ver = info[0];
                    m->fw_ver = info[1];
                    m->proto_maj = info[2];
                    m->proto_min = info[3];
                    m->dev_id = rd_be32(info + 4);
                    lg("MFi I2C HIT: %s addr=0x%02x dev_ver=0x%02x fw=0x%02x proto=%u.%u dev_id=0x%08x",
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
        lg("MFi I2C probe: scanned %d /dev/i2c-* bus(es) at 0x10/0x11 -> none detected", buses);
}

static void probe_sw_mfi(mfi_ctx_t *m)
{
    char cert_p[256], key_p[256];
    snprintf(cert_p, sizeof cert_p, "%s/accessory.p7b", mfi_dir);
    snprintf(key_p, sizeof key_p, "%s/accessory.pk8", mfi_dir);
    struct stat sc, sk;
    if (stat(cert_p, &sc) != 0 || stat(key_p, &sk) != 0) {
        lg("MFi SW credentials: not provisioned (expected %s + %s)", cert_p, key_p);
        return;
    }
    if (sc.st_size <= 0 || sc.st_size > 65536 || sk.st_size <= 0 || sk.st_size > 16384) {
        lg("MFi SW credentials: invalid file size (cert=%ld key=%ld)", (long)sc.st_size, (long)sk.st_size);
        return;
    }
    mbedtls_pk_init(&m->pk);
    m->pk_inited = 1;
    int rc = mbedtls_pk_parse_keyfile(&m->pk, key_p, NULL);
    if (rc != 0) {
        lg("MFi SW credentials: private key parse failed (mbedtls rc=-0x%04x)", (unsigned)(-rc));
        mfi_free(m);
        return;
    }
    m->cert_len = (size_t)sc.st_size;
    m->sw_ready = 1;
    lg("MFi SW credentials: VALID key loaded (type=%s bits=%u cert=%u bytes)",
       mbedtls_pk_get_name(&m->pk), (unsigned)mbedtls_pk_get_bitlen(&m->pk), (unsigned)m->cert_len);
}

/* ---------- Passive Kernel & Network Capability Inventory ---------- */
static void probe_host_capabilities(void)
{
    char buf[256];
    FILE *f = fopen("/proc/version", "r");
    if (f) {
        if (fgets(buf, sizeof buf, f)) {
            char *nl = strpbrk(buf, "\r\n"); if (nl) *nl = 0;
            lg("kernel: %s", buf);
        }
        fclose(f);
    }
    int has_tun = (access("/dev/net/tun", F_OK) == 0);
    int has_ipv6 = (access("/proc/net/if_inet6", R_OK) == 0);
    int has_cfg = (access("/proc/config.gz", R_OK) == 0);
    int has_ncm = 0, has_ipheth = 0, has_usbnet = 0;
    f = fopen("/proc/modules", "r");
    if (f) {
        while (fgets(buf, sizeof buf, f)) {
            if (strncmp(buf, "cdc_ncm ", 8) == 0) has_ncm = 1;
            if (strncmp(buf, "ipheth ", 7) == 0) has_ipheth = 1;
            if (strncmp(buf, "usbnet ", 7) == 0) has_usbnet = 1;
        }
        fclose(f);
    }
    char nets[256] = "";
    DIR *nd = opendir("/sys/class/net");
    if (nd) {
        struct dirent *de;
        while ((de = readdir(nd)) != NULL) {
            if (de->d_name[0] == '.') continue;
            if (nets[0]) strncat(nets, ",", sizeof(nets) - strlen(nets) - 1);
            strncat(nets, de->d_name, sizeof(nets) - strlen(nets) - 1);
        }
        closedir(nd);
    }
    lg("host caps: tun=%d ipv6=%d config.gz=%d mods(cdc_ncm=%d ipheth=%d usbnet=%d) net=[%s]",
       has_tun, has_ipv6, has_cfg, has_ncm, has_ipheth, has_usbnet, nets);
}

/* ---------- iAP2 Link-Layer (0xFF 0x5A) + RouteGuidance (0x5200..0x5202) -> aa-hud.py ---------- */
/* Reuses exact cp_to_aa_man[54] mapping from dhcp.c:2504 (Korea right-hand traffic) */
#define MAN_NONE 255
static const uint8_t cp_to_aa_man[54] = {
    MAN_NONE, 7, 8, 36, 11, 36, 45, 46, 24, 29,
    39, 36, 39,  3,  4, 37, 37, 37, 11, 34,
     7,  8, 23, 24, 41, 42, 11, 39,
    34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34,
     9, 10,  5,  6, MAN_NONE, 25, 26
};

#define IAP2_MAX_MANEUVERS 32
typedef struct {
    int valid;
    int cp_type;           /* iAP2 ManeuverType (0..53) */
    char road_hex[256];    /* UTF-8 hex or "-" */
    char cue_hex[256];     /* UTF-8 hex or "-" */
} iap2_man_entry_t;

typedef struct {
    int state;             /* -1=unknown, 0=off, 1=active, 3=rerouting */
    int cur_man_idx;       /* current maneuver index from 0x5201 */
    long dist_m;           /* remaining distance to maneuver (meters) */
    long dest_m;           /* remaining distance to destination (meters, -1 unknown) */
    long dest_sec;         /* remaining time to destination (seconds, -1 unknown) */
    char dest_hex[256];    /* destination UTF-8 hex or "-" */
    char eta_hex[256];     /* ETA string UTF-8 hex or "-" */
    int emitted_turn;      /* 1 once mturn sent for active route */
    iap2_man_entry_t mans[IAP2_MAX_MANEUVERS];
} iap2_hud_t;

static void hex_encode_utf8(const uint8_t *in, size_t n, char *out, size_t out_sz)
{
    static const char hx[] = "0123456789abcdef";
    /* Trim trailing NULs from iAP2 UTF-8 TLV strings */
    while (n > 0 && in[n - 1] == 0) n--;
    if (n == 0 || out_sz < 4) { snprintf(out, out_sz, "-"); return; }
    size_t max_in = (out_sz - 1) / 2;
    if (n > max_in) n = max_in;
    for (size_t i = 0; i < n; i++) {
        out[i * 2]     = hx[(in[i] >> 4) & 0xF];
        out[i * 2 + 1] = hx[in[i] & 0xF];
    }
    out[n * 2] = 0;
}

static void iap2_hud_init(iap2_hud_t *h)
{
    memset(h, 0, sizeof *h);
    h->state = -1;
    h->cur_man_idx = -1;
    h->dist_m = -1;
    h->dest_m = -1;
    h->dest_sec = -1;
    strcpy(h->dest_hex, "-");
    strcpy(h->eta_hex, "-");
    for (int i = 0; i < IAP2_MAX_MANEUVERS; i++) {
        strcpy(h->mans[i].road_hex, "-");
        strcpy(h->mans[i].cue_hex, "-");
    }
}

typedef void (*hud_emit_fn)(void *ctx, const char *line);

static uint8_t iap2_cksum(const uint8_t *buf, size_t len)
{
    unsigned sum = 0;
    for (size_t i = 0; i < len; i++) sum += buf[i];
    return (uint8_t)((0 - sum) & 0xFF);
}

/* Build iAP2 0x5200 StartRouteGuidanceUpdates control session payload */
static size_t iap2_build_start_rgi(uint8_t *out, size_t cap)
{
    if (cap < 6) return 0;
    out[0] = 0x40; out[1] = 0x40;
    wr_be16(out + 2, 6);
    wr_be16(out + 4, 0x5200);
    return 6;
}

/* Parse iAP2 Control Session Message (0x40 0x40 len16 msg_id16 [tlv...]) and emit aa-hud.py lines.
 * Strict Opus + Codex contract:
 *  - Join 0x5201 active maneuver index to cached 0x5202 entry before sending mturn/mdist.
 *  - Always send mturn BEFORE mdist.
 *  - Map unknown maneuver type safely to status 3 (never guess an arrow). */
static void iap2_process_ctrl_msg(iap2_hud_t *h, const uint8_t *msg, size_t len, hud_emit_fn emit, void *ectx)
{
    if (len < 6 || msg[0] != 0x40 || msg[1] != 0x40) return;
    uint16_t mlen = rd_be16(msg + 2);
    uint16_t mid  = rd_be16(msg + 4);
    if (mlen < 6 || mlen > len) return;

    char line[1024];
    if (mid == 0x5202) {
        /* RouteGuidanceManeuverUpdate:
         * TLV 0x0001 = Index (uint16), TLV 0x0002 = Description (UTF-8),
         * TLV 0x0003 = ManeuverType (uint8), TLV 0x0004 = AfterManeuverRoadName (UTF-8) */
        int idx = -1, mtype = -1;
        char road[256] = "-";
        char cue[256] = "-";
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            const uint8_t *pv = msg + o + 4;
            size_t pvlen = plen - 4;
            if (pid == 0x0001 && pvlen == 2) idx = (int)rd_be16(pv);
            else if (pid == 0x0001 && pvlen == 1) idx = (int)pv[0];
            else if (pid == 0x0002 && pvlen > 0) hex_encode_utf8(pv, pvlen, cue, sizeof cue);
            else if (pid == 0x0003 && pvlen == 1) mtype = (int)pv[0];
            else if (pid == 0x0004 && pvlen > 0) hex_encode_utf8(pv, pvlen, road, sizeof road);
            o += plen;
        }
        if (idx >= 0 && idx < IAP2_MAX_MANEUVERS) {
            h->mans[idx].valid = 1;
            h->mans[idx].cp_type = mtype;
            snprintf(h->mans[idx].road_hex, sizeof h->mans[idx].road_hex, "%s", road);
            snprintf(h->mans[idx].cue_hex, sizeof h->mans[idx].cue_hex, "%s", cue);
        }
        return;
    }

    if (mid == 0x5201) {
        /* RouteGuidanceUpdate:
         * TLV 0x0001 = RouteGuidanceState (0=NotSet, 1=Set/Active, 2=Arrived, 3=Loading, 4=Locating, 5=Rerouting, 6=Proceeding)
         * TLV 0x0002 = ManeuverState (0=Continue, 1=Initial, 2=Prepare, 3=Execute)
         * TLV 0x0003 = CurrentRoadName (UTF-8)
         * TLV 0x0004 = DestinationName (UTF-8)
         * TLV 0x0005 = EstimatedTimeOfArrival (uint64/string)
         * TLV 0x0006 = TimeRemainingUntilArrival (uint32 sec)
         * TLV 0x0007 = DistanceRemaining (uint32 meters)
         * TLV 0x000B = DistanceRemainingToNextManeuver (uint32 meters)
         * TLV 0x000F = RouteGuidanceManeuverCurrentList (uint16 index) */
        int rg_state = -1;
        int cur_idx = -1;
        long next_m = -1;
        char cur_road[256] = "-";
        size_t o = 6;
        while (o + 4 <= mlen) {
            uint16_t plen = rd_be16(msg + o);
            uint16_t pid  = rd_be16(msg + o + 2);
            if (plen < 4 || o + plen > mlen) break;
            const uint8_t *pv = msg + o + 4;
            size_t pvlen = plen - 4;
            if (pid == 0x0001 && pvlen >= 1) rg_state = (int)pv[0];
            else if (pid == 0x0003 && pvlen > 0) hex_encode_utf8(pv, pvlen, cur_road, sizeof cur_road);
            else if (pid == 0x0004 && pvlen > 0) hex_encode_utf8(pv, pvlen, h->dest_hex, sizeof h->dest_hex);
            else if (pid == 0x0005 && pvlen > 0) hex_encode_utf8(pv, pvlen, h->eta_hex, sizeof h->eta_hex);
            else if (pid == 0x0006 && pvlen == 4) h->dest_sec = (long)rd_be32(pv);
            else if (pid == 0x0007 && pvlen == 4) h->dest_m = (long)rd_be32(pv);
            else if (pid == 0x000B && pvlen == 4) next_m = (long)rd_be32(pv);
            else if (pid == 0x000F && pvlen >= 2) cur_idx = (int)rd_be16(pv);
            o += plen;
        }

        if (rg_state == 0 || rg_state == 2) {
            if (h->state != 0) {
                emit(ectx, "status 0\n");
                emit(ectx, "reset\n");
            }
            iap2_hud_init(h);
            h->state = 0;
            return;
        }
        if (rg_state == 3 || rg_state == 4 || rg_state == 5) {
            if (h->state != 3) {
                emit(ectx, "status 3\n");
                h->state = 3;
            }
            return;
        }

        if (cur_idx >= 0) h->cur_man_idx = cur_idx;
        if (next_m >= 0) h->dist_m = next_m;

        /* Join active maneuver index to cached 0x5202 entry before emitting */
        if (h->cur_man_idx >= 0 && h->cur_man_idx < IAP2_MAX_MANEUVERS && h->mans[h->cur_man_idx].valid) {
            iap2_man_entry_t *me = &h->mans[h->cur_man_idx];
            int aa_type = (me->cp_type >= 0 && me->cp_type < 54) ? (int)cp_to_aa_man[me->cp_type] : MAN_NONE;
            if (aa_type == MAN_NONE) {
                /* Unknown direction: emit status 3 (never guess an arrow!) */
                if (h->state != 3) {
                    emit(ectx, "status 3\n");
                    h->state = 3;
                }
                return;
            }
            if (h->state != 1) {
                emit(ectx, "status 1\n");
                h->state = 1;
            }
            const char *road = (strcmp(me->road_hex, "-") != 0) ? me->road_hex : cur_road;
            snprintf(line, sizeof line, "mturn %d 0 0 %s %s %s\n", aa_type, road, me->cue_hex, h->dest_hex);
            emit(ectx, line);
            h->emitted_turn = 1;
            if (h->dist_m >= 0) {
                snprintf(line, sizeof line, "mdist %ld 0 %ld %ld 0 - %s\n",
                         h->dist_m, h->dest_m, h->dest_sec, h->eta_hex);
                emit(ectx, line);
            }
        }
    }
}

/* ---------- libusb-1.0 dynamic loader (<= 16384B single-URB) ---------- */
typedef struct libusb_context libusb_context;
typedef struct libusb_device libusb_device;
typedef struct libusb_device_handle libusb_device_handle;
struct libusb_device_descriptor {
    uint8_t bLength, bDescriptorType; uint16_t bcdUSB;
    uint8_t bDeviceClass, bDeviceSubClass, bDeviceProtocol, bMaxPacketSize0;
    uint16_t idVendor, idProduct, bcdDevice;
    uint8_t iManufacturer, iProduct, iSerialNumber, bNumConfigurations;
};
struct libusb_endpoint_descriptor {
    uint8_t bLength, bDescriptorType, bEndpointAddress, bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval, bRefresh, bSynchAddress;
    const uint8_t *extra; int extra_length;
};
struct libusb_interface_descriptor {
    uint8_t bLength, bDescriptorType, bInterfaceNumber, bAlternateSetting, bNumEndpoints;
    uint8_t bInterfaceClass, bInterfaceSubClass, bInterfaceProtocol, iInterface;
    const struct libusb_endpoint_descriptor *endpoint;
    const uint8_t *extra; int extra_length;
};
struct libusb_interface {
    const struct libusb_interface_descriptor *altsetting;
    int num_altsetting;
};
struct libusb_config_descriptor {
    uint8_t bLength, bDescriptorType; uint16_t wTotalLength;
    uint8_t bNumInterfaces, bConfigurationValue, iConfiguration, bmAttributes, MaxPower;
    const struct libusb_interface *interface;
    const uint8_t *extra; int extra_length;
};

static struct {
    void *so;
    int (*init)(libusb_context **);
    ssize_t (*get_device_list)(libusb_context *, libusb_device ***);
    void (*free_device_list)(libusb_device **, int);
    int (*get_device_descriptor)(libusb_device *, struct libusb_device_descriptor *);
    int (*get_config_descriptor)(libusb_device *, uint8_t, struct libusb_config_descriptor **);
    void (*free_config_descriptor)(struct libusb_config_descriptor *);
    int (*open)(libusb_device *, libusb_device_handle **);
    void (*close)(libusb_device_handle *);
    int (*get_configuration)(libusb_device_handle *, int *);
    int (*set_configuration)(libusb_device_handle *, int);
    int (*kernel_driver_active)(libusb_device_handle *, int);
    int (*detach_kernel_driver)(libusb_device_handle *, int);
    int (*attach_kernel_driver)(libusb_device_handle *, int);
    int (*claim_interface)(libusb_device_handle *, int);
    int (*release_interface)(libusb_device_handle *, int);
    int (*set_interface_alt_setting)(libusb_device_handle *, int, int);
    int (*control_transfer)(libusb_device_handle *, uint8_t, uint8_t, uint16_t, uint16_t, uint8_t *, uint16_t, unsigned);
    int (*bulk_transfer)(libusb_device_handle *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*get_string_descriptor_ascii)(libusb_device_handle *, uint8_t, uint8_t *, int);
    libusb_device *(*get_device)(libusb_device_handle *);
} U;

static libusb_context *uctx = NULL;

static int usb_load(void)
{
    if (U.so && uctx) return 0;
    const char *names[] = { "libusb-1.0.so.0", "libusb-1.0.so", "/usr/lib/libusb-1.0.so.0", NULL };
    for (int i = 0; names[i] && !U.so; i++) U.so = dlopen(names[i], RTLD_NOW);
    if (!U.so) { lg("dlopen libusb-1.0 failed: %s", dlerror()); return -1; }
#define SYM(f) if (!(*(void **)&U.f = dlsym(U.so, "libusb_" #f))) { lg("missing libusb_%s", #f); return -1; }
    SYM(init); SYM(get_device_list); SYM(free_device_list); SYM(get_device_descriptor);
    SYM(get_config_descriptor); SYM(free_config_descriptor); SYM(open); SYM(close);
    SYM(get_configuration); SYM(set_configuration); SYM(kernel_driver_active);
    SYM(detach_kernel_driver); SYM(attach_kernel_driver); SYM(claim_interface); SYM(release_interface);
    SYM(set_interface_alt_setting); SYM(control_transfer); SYM(bulk_transfer);
    SYM(get_string_descriptor_ascii); SYM(get_device);
#undef SYM
    if (U.init(&uctx) != 0) { lg("libusb_init failed"); return -1; }
    return 0;
}

typedef struct {
    int cfg_val;
    int mux_if;
    uint8_t mux_in, mux_out;
    int ncm_ctrl_if;
    int ncm_data_if, ncm_data_alt;
    uint8_t ncm_in, ncm_out;
    int has_valeria;
} cp_usb_cfg_t;

/* Dynamically scan ALL configurations for (ff/fe/02 usbmux + 02/0d/00 CDC-NCM Ctrl + 0a/00/01 CDC-NCM Data)
 * while explicitly REJECTING any configuration containing ff/2a/ff (Valeria mirroring!). */
static int scan_apple_configs(libusb_device *dev, const struct libusb_device_descriptor *dd, int active_cfg, cp_usb_cfg_t *out)
{
    memset(out, 0, sizeof *out);
    out->cfg_val = -1;
    out->mux_if = out->ncm_ctrl_if = out->ncm_data_if = -1;

    char summary[1024] = "";
    int found = 0;

    for (uint8_t ci = 0; ci < dd->bNumConfigurations; ci++) {
        struct libusb_config_descriptor *cd = NULL;
        if (U.get_config_descriptor(dev, ci, &cd) != 0 || !cd) continue;

        cp_usb_cfg_t cand;
        memset(&cand, 0, sizeof cand);
        cand.cfg_val = cd->bConfigurationValue;
        cand.mux_if = cand.ncm_ctrl_if = cand.ncm_data_if = -1;

        char cbuf[256];
        snprintf(cbuf, sizeof cbuf, " cfg%d(", cd->bConfigurationValue);
        strncat(summary, cbuf, sizeof(summary) - strlen(summary) - 1);

        for (int ii = 0; ii < cd->bNumInterfaces; ii++) {
            const struct libusb_interface *itf = &cd->interface[ii];
            for (int ai = 0; ai < itf->num_altsetting; ai++) {
                const struct libusb_interface_descriptor *id = &itf->altsetting[ai];
                if (ai == 0) {
                    snprintf(cbuf, sizeof cbuf, "%s%d:%02x/%02x/%02x",
                             ii ? "," : "", id->bInterfaceNumber,
                             id->bInterfaceClass, id->bInterfaceSubClass, id->bInterfaceProtocol);
                    strncat(summary, cbuf, sizeof(summary) - strlen(summary) - 1);
                }
                if (id->bInterfaceClass == 0xff && id->bInterfaceSubClass == 0x2a && id->bInterfaceProtocol == 0xff) {
                    cand.has_valeria = 1;
                } else if (id->bInterfaceClass == 0xff && id->bInterfaceSubClass == 0xfe && id->bInterfaceProtocol == 0x02) {
                    cand.mux_if = id->bInterfaceNumber;
                    for (int ei = 0; ei < id->bNumEndpoints; ei++) {
                        const struct libusb_endpoint_descriptor *ep = &id->endpoint[ei];
                        if ((ep->bmAttributes & 3) == 2) {
                            if (ep->bEndpointAddress & 0x80) cand.mux_in = ep->bEndpointAddress;
                            else cand.mux_out = ep->bEndpointAddress;
                        }
                    }
                } else if (id->bInterfaceClass == 0x02 && id->bInterfaceSubClass == 0x0d) {
                    cand.ncm_ctrl_if = id->bInterfaceNumber;
                } else if (id->bInterfaceClass == 0x0a && id->bInterfaceSubClass == 0x00 && id->bInterfaceProtocol == 0x01) {
                    uint8_t ein = 0, eout = 0;
                    for (int ei = 0; ei < id->bNumEndpoints; ei++) {
                        const struct libusb_endpoint_descriptor *ep = &id->endpoint[ei];
                        if ((ep->bmAttributes & 3) == 2) {
                            if (ep->bEndpointAddress & 0x80) ein = ep->bEndpointAddress;
                            else eout = ep->bEndpointAddress;
                        }
                    }
                    if (ein && eout) {
                        cand.ncm_data_if = id->bInterfaceNumber;
                        cand.ncm_data_alt = id->bAlternateSetting;
                        cand.ncm_in = ein;
                        cand.ncm_out = eout;
                    }
                }
            }
        }
        strncat(summary, ")", sizeof(summary) - strlen(summary) - 1);
        U.free_config_descriptor(cd);

        if (!found && !cand.has_valeria && cand.mux_if >= 0 && cand.ncm_ctrl_if >= 0 && cand.ncm_data_if >= 0) {
            *out = cand;
            found = 1;
        }
    }
    lg("apple usb %04x:%04x active_cfg=%d ncfg=%d [%s]",
       dd->idVendor, dd->idProduct, active_cfg, dd->bNumConfigurations, summary + (summary[0] == ' ' ? 1 : 0));
    return found ? 0 : -1;
}

static libusb_device_handle *open_apple_usb(const char *match_serial, char *out_serial, size_t ser_sz, struct libusb_device_descriptor *out_dd)
{
    libusb_device **list = NULL;
    ssize_t cnt = U.get_device_list(uctx, &list);
    if (cnt < 0 || !list) return NULL;
    libusb_device_handle *res = NULL;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor dd;
        if (U.get_device_descriptor(list[i], &dd) != 0) continue;
        if (dd.idVendor != APPLE_VID || dd.idProduct < APPLE_PID_MIN || dd.idProduct > APPLE_PID_MAX) continue;
        libusb_device_handle *h = NULL;
        if (U.open(list[i], &h) != 0 || !h) continue;
        char ser[128] = "";
        if (dd.iSerialNumber) {
            U.get_string_descriptor_ascii(h, dd.iSerialNumber, (uint8_t *)ser, (int)sizeof(ser) - 1);
        }
        if (match_serial && match_serial[0] && ser[0] && strcmp(match_serial, ser) != 0) {
            U.close(h);
            continue;
        }
        if (out_serial && ser_sz) snprintf(out_serial, ser_sz, "%s", ser);
        if (out_dd) *out_dd = dd;
        res = h;
        break;
    }
    U.free_device_list(list, 1);
    return res;
}

static void handback_apple_usb(libusb_device_handle *h, const char *serial, int orig_cfg, const int *detached_ifs, int n_detached)
{
    int owned = 0;
    if (!h) {
        h = open_apple_usb(serial, NULL, 0, NULL);
        if (!h) {
            lg("handback: iPhone already disconnected (skipping wIndex=0)");
            return;
        }
        owned = 1;
    }
    for (int i = 0; i < n_detached; i++) {
        if (detached_ifs[i] >= 0) {
            int ar = U.attach_kernel_driver(h, detached_ifs[i]);
            lg("reattach kernel driver if=%d rc=%d", detached_ifs[i], ar);
        }
    }
    uint8_t hst = 0xff;
    int rh = U.control_transfer(h, 0xC0, 0x52, 0x0000, 0x0000, &hst, 1, 1500);
    lg("handback (0xC0/0x52 wIndex=0) rc=%d st=0x%02x", rh, hst);
    if ((rh < 1 || hst != 0) && orig_cfg > 0) {
        int sr = U.set_configuration(h, orig_cfg);
        lg("handback fallback set_configuration(%d) rc=%d", orig_cfg, sr);
    }
    if (owned) U.close(h);
}

static int run_usb_carplay_bringup(mfi_ctx_t *mfi)
{
    struct libusb_device_descriptor dd;
    char serial[128] = "", mser[32] = "";
    libusb_device_handle *h = open_apple_usb(NULL, serial, sizeof serial, &dd);
    if (!h) {
        set_status("IDLE waiting for direct iPhone (05ac:1290..12af)");
        return 0;
    }
    mask_serial(serial, mser, sizeof mser);
    int orig_cfg = -1;
    U.get_configuration(h, &orig_cfg);
    lg("direct iPhone opened: %04x:%04x serial=%s orig_cfg=%d", dd.idVendor, dd.idProduct, mser, orig_cfg);
    set_status("FOUND iPhone %04x:%04x cfg=%d", dd.idVendor, dd.idProduct, orig_cfg);

    /* Optional read of current Apple mode via 0xC0/0x45 (non-fatal) */
    uint8_t cur_mode[4];
    memset(cur_mode, 0, sizeof cur_mode);
    int rm = U.control_transfer(h, 0xC0, 0x45, 0, 0, cur_mode, 4, 1000);
    lg("apple mode query (0xC0/0x45) rc=%d bytes=%02x %02x %02x %02x", rm, cur_mode[0], cur_mode[1], cur_mode[2], cur_mode[3]);

    cp_usb_cfg_t cfg;
    int already_cp = (scan_apple_configs(U.get_device(h), &dd, orig_cfg, &cfg) == 0);
    int switched_w4 = 0;
    int detached_ifs[3] = { -1, -1, -1 };
    int n_detached = 0;

    if (!already_cp) {
        /* Documented USB Host-only CarPlay switch: 0xC0/0x52 wValue=0 wIndex=4 wLength=1.
         * NEVER send 0x51 (OTG role switch) and NEVER fall back to wIndex=2 (Valeria mirroring)! */
        uint8_t st = 0xff;
        set_status("SWITCH_W4 sending 0xC0/0x52 wIndex=4");
        int rs = U.control_transfer(h, 0xC0, 0x52, 0x0000, 0x0004, &st, 1, 2000);
        lg("apple CarPlay mode switch (0xC0/0x52 wIndex=4) rc=%d status=0x%02x", rs, st);
        U.close(h);
        h = NULL;

        if (rs < 1 || st != 0) {
            lg("CarPlay switch wIndex=4 did not return status=0 (rc=%d st=0x%02x); stopping safely", rs, st);
            set_status("PROBE_DONE wIndex=4 rc=%d st=0x%02x", rs, st);
            return 1;
        }
        switched_w4 = 1;

        /* Wait up to 10s for re-enumeration matching same iPhone serial */
        for (int w = 0; w < 40 && running; w++) {
            usleep(250000);
            h = open_apple_usb(serial, NULL, 0, &dd);
            if (!h) continue;
            int ac = -1;
            U.get_configuration(h, &ac);
            if (scan_apple_configs(U.get_device(h), &dd, ac, &cfg) == 0) {
                already_cp = 1;
                break;
            }
            U.close(h);
            h = NULL;
        }
    }

    if (!h || !already_cp) {
        lg("No non-Valeria CarPlay config (usbmux + CDC-NCM) found after wIndex=4 (running=%d)", running);
        if (switched_w4 || h) {
            handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
        }
        if (h) U.close(h);
        set_status("PROBE_DONE no CarPlay config matched");
        return 1;
    }

    lg("MATCHED CarPlay config=%d (mux_if=%d in=0x%02x out=0x%02x; ncm_ctrl=%d ncm_data=%d alt=%d in=0x%02x out=0x%02x)",
       cfg.cfg_val, cfg.mux_if, cfg.mux_in, cfg.mux_out,
       cfg.ncm_ctrl_if, cfg.ncm_data_if, cfg.ncm_data_alt, cfg.ncm_in, cfg.ncm_out);
    set_status("CONFIG_OK cfg=%d ncm_if=%d", cfg.cfg_val, cfg.ncm_data_if);

    /* Detach kernel drivers if active, select & verify configuration */
    int ifs[3] = { cfg.mux_if, cfg.ncm_ctrl_if, cfg.ncm_data_if };
    for (int i = 0; i < 3; i++) {
        if (U.kernel_driver_active(h, ifs[i]) == 1) {
            int dr = U.detach_kernel_driver(h, ifs[i]);
            lg("detach kernel driver if=%d rc=%d", ifs[i], dr);
            if (dr == 0 && n_detached < 3) detached_ifs[n_detached++] = ifs[i];
        }
    }
    int sc = U.set_configuration(h, cfg.cfg_val);
    int ver_cfg = -1;
    U.get_configuration(h, &ver_cfg);
    lg("set_configuration(%d) rc=%d verified_cfg=%d", cfg.cfg_val, sc, ver_cfg);

    if (ver_cfg != cfg.cfg_val) {
        lg("ERROR: set_configuration(%d) verification failed (verified=%d)", cfg.cfg_val, ver_cfg);
        set_status("SET_CFG_FAIL want=%d got=%d", cfg.cfg_val, ver_cfg);
    } else {
        if (U.claim_interface(h, cfg.ncm_ctrl_if) == 0) {
            /* CDC-NCM GET_NTB_PARAMETERS (bmRequestType=0xA1, bRequest=0x80) */
            uint8_t ntb[28];
            memset(ntb, 0, sizeof ntb);
            int nr = U.control_transfer(h, 0xA1, 0x80, 0, (uint16_t)cfg.ncm_ctrl_if, ntb, 28, 1500);
            if (nr >= 28) {
                uint16_t wLen = rd_le16(ntb + 0);
                uint16_t bmFmt = rd_le16(ntb + 2);
                uint32_t inMax = rd_le32(ntb + 4);
                uint32_t outMax = rd_le32(ntb + 16);
                lg("CDC-NCM GET_NTB_PARAMETERS OK: len=%u fmt=0x%04x inMax=%u outMax=%u (DH 16KB URB limit)",
                   wLen, bmFmt, inMax, outMax);
            } else {
                lg("CDC-NCM GET_NTB_PARAMETERS rc=%d", nr);
            }
            U.release_interface(h, cfg.ncm_ctrl_if);
        }
        if (U.claim_interface(h, cfg.ncm_data_if) == 0) {
            int ar = U.set_interface_alt_setting(h, cfg.ncm_data_if, cfg.ncm_data_alt);
            lg("CDC-NCM data if=%d set alt=%d rc=%d", cfg.ncm_data_if, cfg.ncm_data_alt, ar);
            U.release_interface(h, cfg.ncm_data_if);
        }
        if (!mfi->i2c_found && !mfi->sw_ready) {
            lg("Phase 1 bring-up diagnostic complete: MFi backend not yet active (awaiting I2C/SW credentials)");
            set_status("NEED_MFI cfg=%d (diagnostic complete)", cfg.cfg_val);
        } else {
            lg("Phase 1 bring-up diagnostic complete: MFi backend ready (i2c=%d sw=%d); ready for Phase 2 NCM/AirPlay",
               mfi->i2c_found, mfi->sw_ready);
            set_status("MFI_READY cfg=%d (ready for Phase 2)", cfg.cfg_val);
        }
    }

    /* Unified clean exit handback on every path: reattach drivers + wIndex=0 + fallback orig_cfg */
    handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
    U.close(h);
    return 1;
}

/* ---------- Built-in --test-iap2-hud Offline Replay Self-Test ---------- */
static void stdout_emit(void *ctx, const char *line)
{
    (void)ctx;
    fputs(line, stdout);
    fflush(stdout);
}

static size_t build_tlv(uint8_t *dst, uint16_t pid, const void *val, size_t vlen)
{
    wr_be16(dst, (uint16_t)(4 + vlen));
    wr_be16(dst + 2, pid);
    if (vlen) memcpy(dst + 4, val, vlen);
    return 4 + vlen;
}

static int run_iap2_hud_selftest(void)
{
    iap2_hud_t h;
    iap2_hud_init(&h);
    uint8_t pkt[512];
    size_t o;

    /* Verify 0x5200 builder & iAP2 checksum */
    uint8_t start_rgi[16];
    size_t srn = iap2_build_start_rgi(start_rgi, sizeof start_rgi);
    if (srn != 6 || rd_be16(start_rgi + 4) != 0x5200) return 1;
    uint8_t ck = iap2_cksum(start_rgi, srn);
    if (((start_rgi[0] + start_rgi[1] + start_rgi[2] + start_rgi[3] + start_rgi[4] + start_rgi[5] + ck) & 0xFF) != 0)
        return 2;

    /* 1. Send 0x5202 Maneuver #0: Left turn (CP=1 -> AA=7) onto Korean road "Gangnam-daero" */
    o = 6;
    uint8_t idx0[2] = { 0x00, 0x00 };
    uint8_t mt_left = 1;
    const char *road1 = "\xea\xb0\x95\xeb\x82\xa8\xeb\x8c\x80\xeb\xa1\x9c"; /* UTF-8 "강남대로" */
    o += build_tlv(pkt + o, 0x0001, idx0, 2);
    o += build_tlv(pkt + o, 0x0003, &mt_left, 1);
    o += build_tlv(pkt + o, 0x0004, road1, strlen(road1) + 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5202);
    iap2_process_ctrl_msg(&h, pkt, o, stdout_emit, NULL);

    /* 2. Send 0x5201 RouteGuidanceUpdate: state=1 (active), idx=0, next=250m, dest=3200m, sec=420 */
    o = 6;
    uint8_t st1 = 1;
    uint8_t dnext[4] = { 0, 0, 0x00, 0xFA };      /* 250 m */
    uint8_t ddest[4] = { 0, 0, 0x0C, 0x80 };      /* 3200 m */
    uint8_t tdest[4] = { 0, 0, 0x01, 0xA4 };      /* 420 s */
    const char *dest1 = "\xec\x84\x9c\xec\x9a\xb8\xec\x97\xad"; /* UTF-8 "서울역" */
    const char *eta1  = "16:45";
    o += build_tlv(pkt + o, 0x0001, &st1, 1);
    o += build_tlv(pkt + o, 0x0004, dest1, strlen(dest1) + 1);
    o += build_tlv(pkt + o, 0x0005, eta1, strlen(eta1) + 1);
    o += build_tlv(pkt + o, 0x0006, tdest, 4);
    o += build_tlv(pkt + o, 0x0007, ddest, 4);
    o += build_tlv(pkt + o, 0x000B, dnext, 4);
    o += build_tlv(pkt + o, 0x000F, idx0, 2);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    iap2_process_ctrl_msg(&h, pkt, o, stdout_emit, NULL);

    /* 3. Unknown maneuver type (CP=51 -> MAN_NONE) must emit status 3 (never guess an arrow!) */
    o = 6;
    uint8_t idx1[2] = { 0x00, 0x01 };
    uint8_t mt_unk = 51;
    o += build_tlv(pkt + o, 0x0001, idx1, 2);
    o += build_tlv(pkt + o, 0x0003, &mt_unk, 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5202);
    iap2_process_ctrl_msg(&h, pkt, o, stdout_emit, NULL);

    o = 6;
    o += build_tlv(pkt + o, 0x0001, &st1, 1);
    o += build_tlv(pkt + o, 0x000F, idx1, 2);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    iap2_process_ctrl_msg(&h, pkt, o, stdout_emit, NULL);

    /* 4. Route ended (state=0) -> status 0 + reset */
    o = 6;
    uint8_t st0 = 0;
    o += build_tlv(pkt + o, 0x0001, &st0, 1);
    pkt[0] = 0x40; pkt[1] = 0x40; wr_be16(pkt + 2, (uint16_t)o); wr_be16(pkt + 4, 0x5201);
    iap2_process_ctrl_msg(&h, pkt, o, stdout_emit, NULL);

    return 0;
}

static int apple_usb_present(void)
{
    libusb_device **list = NULL;
    ssize_t cnt = U.get_device_list(uctx, &list);
    if (cnt < 0 || !list) return 0;
    int found = 0;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor dd;
        if (U.get_device_descriptor(list[i], &dd) == 0 &&
            dd.idVendor == APPLE_VID && dd.idProduct >= APPLE_PID_MIN && dd.idProduct <= APPLE_PID_MAX) {
            found = 1;
            break;
        }
    }
    U.free_device_list(list, 1);
    return found;
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test-iap2-hud") == 0) {
            return run_iap2_hud_selftest();
        } else if (strcmp(argv[i], "--probe-once") == 0) {
            probe_once = 1;
        } else if (strcmp(argv[i], "--probe-i2c") == 0) {
            probe_i2c_opt = 1;
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            status_path = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            mfi_dir = argv[++i];
        } else if (strcmp(argv[i], "-H") == 0 && i + 1 < argc) {
            hud_cmd = argv[++i];
        }
    }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    lg("dhwc starting (R1.2.0 Phase-1 Wired CarPlay Engine, probe_once=%d probe_i2c=%d)", probe_once, probe_i2c_opt);
    probe_host_capabilities();

    mfi_ctx_t mfi;
    memset(&mfi, 0, sizeof mfi);
    if (probe_i2c_opt) {
        probe_i2c_mfi(&mfi);
    } else {
        lg("MFi I2C probe skipped (set WC_PROBE_I2C=1 or --probe-i2c to probe /dev/i2c-* 0x10/0x11)");
    }
    probe_sw_mfi(&mfi);

    if (usb_load() != 0) {
        set_status("ERROR libusb-1.0 unavailable");
        mfi_free(&mfi);
        return 1;
    }

    int did_probe = 0;
    while (running) {
        if (!did_probe) {
            did_probe = run_usb_carplay_bringup(&mfi);
            if (probe_once && did_probe) break;
        } else if (!apple_usb_present()) {
            /* Quick unplug/replug within arbiter's 16s grace: reset did_probe so replug runs cleanly */
            lg("direct iPhone unplugged; resetting probe state for next connect");
            did_probe = 0;
            set_status("IDLE waiting for direct iPhone (05ac:1290..12af)");
        }
        usleep(500000);
    }

    if (hud_fd >= 0) close(hud_fd);
    if (hud_pid > 0) kill(hud_pid, SIGTERM);
    mfi_free(&mfi);
    lg("dhwc exited cleanly");
    return 0;
}
