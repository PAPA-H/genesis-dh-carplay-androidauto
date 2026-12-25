/*
 * aahu - minimal Android Auto head unit for the 2015 Genesis DH (MeeGo, i386).
 *
 * Head-unit side of the AA protocol: framing, version exchange, TLS (mbedTLS),
 * service discovery, channel open, video/audio setup + acks, sensors, focus, ping.
 * Video (H.264 Annex B) and audio (PCM) are written to sink commands (popen),
 * e.g. gst-launch-0.10 fdsrc ... on the head unit.
 *
 * Transports:  -t host:port   TCP (test against fakephone.py, or AA head unit server)
 *              -u             USB, Android Open Accessory (libusb-1.0 loaded with dlopen)
 *
 * Protocol constants follow the public aasdk sources (f1xpl/aasdk).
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
#include <dirent.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <termios.h>
#include <pthread.h>
#include <linux/input.h>
#include <poll.h>
#include <setjmp.h>

#include "mbedtls/ssl.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/pk.h"
#include "mbedtls/error.h"

#include "aa_cert.h"

/* ---------- log ---------- */
static int verbose = 1;
static void lg(const char *fmt, ...)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(stderr, "[%ld.%03ld] ", (long)tv.tv_sec % 1000, (long)tv.tv_usec / 1000);
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
}
static void die(const char *m) { lg("FATAL %s", m); exit(1); }

/* ---------- byte buffer ---------- */
typedef struct { uint8_t *p; size_t n, cap; } buf_t;
static void b_need(buf_t *b, size_t add)
{
    if (b->n + add <= b->cap) return;
    size_t c = b->cap ? b->cap : 256;
    while (c < b->n + add) c *= 2;
    b->p = realloc(b->p, c); if (!b->p) die("oom");
    b->cap = c;
}
static void b_put(buf_t *b, const void *d, size_t n) { if (!n) return; b_need(b, n); memcpy(b->p + b->n, d, n); b->n += n; }
static void b_u8(buf_t *b, uint8_t v) { b_put(b, &v, 1); }
static void b_u16(buf_t *b, uint16_t v) { uint8_t t[2] = { v >> 8, v }; b_put(b, t, 2); }
static void b_drop(buf_t *b, size_t n) { if (n >= b->n) b->n = 0; else { memmove(b->p, b->p + n, b->n - n); b->n -= n; } }

/* ---------- protobuf writer / reader (just what AA needs) ---------- */
static void pb_varint(buf_t *b, uint64_t v) { while (v >= 0x80) { b_u8(b, (uint8_t)(v | 0x80)); v >>= 7; } b_u8(b, (uint8_t)v); }
static void pb_int(buf_t *b, int f, uint64_t v) { pb_varint(b, (uint64_t)f << 3); pb_varint(b, v); }
static void pb_bytes(buf_t *b, int f, const void *d, size_t n) { pb_varint(b, ((uint64_t)f << 3) | 2); pb_varint(b, n); b_put(b, d, n); }
static void pb_str(buf_t *b, int f, const char *s) { pb_bytes(b, f, s, strlen(s)); }
static void pb_msg(buf_t *b, int f, buf_t *sub) { pb_bytes(b, f, sub->p, sub->n); sub->n = 0; }

/* find first varint field f in msg; returns 1 if found (32-bit size_t overflow-safe) */
static int pb_get(const uint8_t *p, size_t n, int f, uint64_t *out)
{
    size_t i = 0;
    while (i < n) {
        uint64_t key = 0; int sh = 0, done = 0;
        while (i < n) {
            if (sh >= 64) return 0;
            uint8_t c = p[i++]; key |= (uint64_t)(c & 0x7f) << sh; sh += 7;
            if (!(c & 0x80)) { done = 1; break; }
        }
        if (!done) return 0;
        int wt = (int)(key & 7), fn = (int)(key >> 3);
        uint64_t v = 0; sh = 0; done = 0;
        switch (wt) {
        case 0:
            while (i < n) {
                if (sh >= 64) return 0;
                uint8_t c = p[i++]; v |= (uint64_t)(c & 0x7f) << sh; sh += 7;
                if (!(c & 0x80)) { done = 1; break; }
            }
            if (!done) return 0;
            if (fn == f) { *out = v; return 1; }
            break;
        case 1:
            if (n - i < 8) return 0;
            i += 8; break;
        case 5:
            if (n - i < 4) return 0;
            i += 4; break;
        case 2:
            while (i < n) {
                if (sh >= 64) return 0;
                uint8_t c = p[i++]; v |= (uint64_t)(c & 0x7f) << sh; sh += 7;
                if (!(c & 0x80)) { done = 1; break; }
            }
            if (!done || v > (uint64_t)(n - i)) return 0;
            i += (size_t)v; break;
        default: return 0;
        }
    }
    return 0;
}
/* find length-delimited field f; returns pointer or NULL (32-bit size_t overflow-safe) */
static const uint8_t *pb_sub(const uint8_t *p, size_t n, int f, size_t *len)
{
    size_t i = 0;
    while (i < n) {
        uint64_t key = 0; int sh = 0, done = 0;
        while (i < n) {
            if (sh >= 64) return NULL;
            uint8_t c = p[i++]; key |= (uint64_t)(c & 0x7f) << sh; sh += 7;
            if (!(c & 0x80)) { done = 1; break; }
        }
        if (!done) return NULL;
        int wt = (int)(key & 7), fn = (int)(key >> 3);
        uint64_t v = 0; sh = 0; done = 0;
        if (wt == 0) {
            int cnt = 0;
            while (i < n) {
                uint8_t c = p[i++];
                if (!(c & 0x80)) { done = 1; break; }
                if (++cnt >= 10) return NULL;
            }
            if (!done) return NULL;
            continue;
        }
        if (wt == 1) { if (n - i < 8) return NULL; i += 8; continue; }
        if (wt == 5) { if (n - i < 4) return NULL; i += 4; continue; }
        if (wt != 2) return NULL;
        while (i < n) {
            if (sh >= 64) return NULL;
            uint8_t c = p[i++]; v |= (uint64_t)(c & 0x7f) << sh; sh += 7;
            if (!(c & 0x80)) { done = 1; break; }
        }
        if (!done || v > (uint64_t)(n - i)) return NULL;
        if (fn == f) { *len = (size_t)v; return p + i; }
        i += (size_t)v;
    }
    return NULL;
}

/* ---------- transport ---------- */
static int (*tr_read)(uint8_t *p, size_t n);          /* returns bytes (>0), 0 timeout, <0 error */
static int (*tr_write)(const uint8_t *p, size_t n);   /* returns 0 ok */

static int tcp_fd = -1;
static int tcp_read(uint8_t *p, size_t n)
{
    int r = (int)recv(tcp_fd, p, n, 0);
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;   /* 1 s timeout */
    return r == 0 ? -1 : r;
}
static int tcp_write(const uint8_t *p, size_t n)
{
    while (n) { ssize_t r = send(tcp_fd, p, n, MSG_NOSIGNAL); if (r <= 0) return -1; p += r; n -= r; }
    return 0;
}
static int tcp_open(const char *hp)   /* 0 = connected */
{
    char host[128]; const char *c = strrchr(hp, ':'); if (!c) die("-t host:port");
    snprintf(host, sizeof host, "%.*s", (int)(c - hp), hp);
    struct addrinfo hints = { 0 }, *ai; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, c + 1, &hints, &ai)) return -1;
    if (tcp_fd >= 0) close(tcp_fd);
    tcp_fd = socket(ai->ai_family, SOCK_STREAM, 0);
    int r = connect(tcp_fd, ai->ai_addr, ai->ai_addrlen);
    freeaddrinfo(ai);
    if (r) return -1;
    struct timeval tv = { 1, 0 }; setsockopt(tcp_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    tr_read = tcp_read; tr_write = tcp_write;
    lg("tcp connected %s", hp);
    return 0;
}

/* serial / character device (VM lab: QEMU serial port bridged to the fake phone) */
static int dev_fd = -1;
static int dev_read(uint8_t *p, size_t n)
{
    struct pollfd pf = { dev_fd, POLLIN, 0 };
    if (poll(&pf, 1, 1000) <= 0) return 0;                     /* 1 s timeout */
    int r = (int)read(dev_fd, p, n);
    return r < 0 && (errno == EINTR || errno == EAGAIN) ? 0 : (r == 0 ? 0 : r);
}
static int dev_write(const uint8_t *p, size_t n)
{
    while (n) { ssize_t r = write(dev_fd, p, n); if (r < 0 && errno == EINTR) continue; if (r <= 0) return -1; p += r; n -= r; }
    return 0;
}
static void dev_open(const char *path)
{
    dev_fd = open(path, O_RDWR | O_NOCTTY);
    if (dev_fd < 0) die("open serial device");
    struct termios t;
    if (tcgetattr(dev_fd, &t) == 0) {
        cfmakeraw(&t); cfsetispeed(&t, B115200); cfsetospeed(&t, B115200);
        t.c_cc[VMIN] = 1; t.c_cc[VTIME] = 0;
        tcsetattr(dev_fd, TCSANOW, &t);
    }
    tr_read = dev_read; tr_write = dev_write;
    lg("serial %s open", path);
}

/* USB (AOA) through libusb-1.0, resolved at run time so the build needs no headers */
struct usb_devdesc { uint8_t bLength, bDescriptorType; uint16_t bcdUSB; uint8_t cls, sub, proto, mps0;
                     uint16_t idVendor, idProduct, bcdDevice; uint8_t iMan, iProd, iSer, nConf; };
static struct {
    int (*init)(void **); ssize_t (*get_device_list)(void *, void ***); void (*free_device_list)(void **, int);
    int (*get_device_descriptor)(void *, struct usb_devdesc *); int (*open)(void *, void **); void (*close)(void *);
    int (*control_transfer)(void *, uint8_t, uint8_t, uint16_t, uint16_t, unsigned char *, uint16_t, unsigned);
    int (*claim_interface)(void *, int); int (*kernel_driver_active)(void *, int); int (*detach_kernel_driver)(void *, int);
    int (*bulk_transfer)(void *, unsigned char, unsigned char *, int, int *, unsigned);
    int (*reset_device)(void *);
    uint8_t (*get_bus_number)(void *); uint8_t (*get_device_address)(void *);
} U;
/* Which devices get the AOA "are you an Android phone?" request. In the car other USB devices
 * (BT/DMB/GPS modules, iPod port, memory sticks) must not be poked: only Android phone vendors,
 * once per plug-in (bus/address), never Apple. -U probes every vendor (PC lab). */
static int usb_probe_all;
static const uint16_t phone_vendors[] = {
    0x04e8 /* Samsung */, 0x18d1 /* Google */, 0x1004 /* LG */, 0x22b8 /* Motorola */, 0x0fce /* Sony */,
    0x0bb4 /* HTC */, 0x12d1 /* Huawei */, 0x2717 /* Xiaomi */, 0x2a70 /* OnePlus */, 0x22d9 /* OPPO/realme */,
    0x2d95 /* vivo */, 0x0b05 /* ASUS */, 0x19d2 /* ZTE */, 0x17ef /* Lenovo */, 0x2e04 /* HMD/Nokia */,
    0x10a9 /* Pantech */, 0x1949 /* Amazon */, 0x2ae5 /* Fairphone */, 0x0489 /* Foxconn/Sharp */, 0x04dd /* Sharp */,
};
static int is_phone_vendor(uint16_t v)
{
    for (size_t i = 0; i < sizeof phone_vendors / sizeof *phone_vendors; i++) if (phone_vendors[i] == v) return 1;
    return 0;
}
static uint16_t probed[64]; static unsigned nprobed;  /* bus << 8 | address already asked this plug-in */
static int already_probed(uint16_t key)
{
    int lim = nprobed < 64 ? (int)nprobed : 64;
    for (int i = 0; i < lim; i++) if (probed[i] == key) return 1;
    probed[nprobed++ % 64] = key;
    return 0;
}
static void *uctx, *uh; static uint8_t ep_in, ep_out;
static volatile int usb_no_device = 0;

/* Bulk IN must be a multiple of wMaxPacketSize (512B) AND <= 16384B (Linux 2.6.37 usbfs
 * MAX_BULK_BUFFER_LENGTH). Larger transfers split into multi-URB BULK_CONTINUATION chains that
 * hit -121 (-EREMOTEIO) -> LIBUSB_ERROR_OTHER (-99) on short packets in MeeGo 1.2 libusb-1.0. */
static uint8_t usb_rb[16384]; static size_t usb_rb_pos, usb_rb_len;
static int usb_read(uint8_t *p, size_t n)
{
    if (usb_rb_pos == usb_rb_len) {
        int got = 0, r = U.bulk_transfer(uh, ep_in, usb_rb, sizeof usb_rb, &got, 1000);
        if (r == -7 && !got) return 0;                     /* -7 = LIBUSB_ERROR_TIMEOUT */
        if (r && r != -7) {
            if (r == -4) usb_no_device = 1;                /* -4 = LIBUSB_ERROR_NO_DEVICE */
            lg("usb read error %d", r);
            return -1;
        }
        usb_rb_pos = 0; usb_rb_len = (size_t)got;
    }
    size_t k = usb_rb_len - usb_rb_pos; if (k > n) k = n;
    memcpy(p, usb_rb + usb_rb_pos, k); usb_rb_pos += k;
    return (int)k;
}
static int usb_write(const uint8_t *p, size_t n)
{
    if (!uh) return -1;
    while (n) {
        int got = 0, chunk = n > 16384 ? 16384 : (int)n;
        int r = U.bulk_transfer(uh, ep_out, (unsigned char *)p, chunk, &got, 5000);
        if ((r && !(r == -7 && got > 0)) || got <= 0) {
            if (r == -4) usb_no_device = 1;                /* unplugged: usb_open() skips the 3 s reset */
            lg("usb write error %d (%d/%d bytes)%s", r, got, chunk, r == -4 ? " phone unplugged" : "");
            return -1;
        }
        p += got; n -= got;
    }
    return 0;
}
static void usb_load(void)
{
    void *l = dlopen("libusb-1.0.so.0", RTLD_NOW); if (!l) die("dlopen libusb-1.0.so.0");
#define S(f) *(void **)&U.f = dlsym(l, "libusb_" #f); if (!U.f) die("libusb_" #f);
    S(init) S(get_device_list) S(free_device_list) S(get_device_descriptor) S(open) S(close)
    S(control_transfer) S(claim_interface) S(kernel_driver_active) S(detach_kernel_driver) S(bulk_transfer)
    S(reset_device) S(get_bus_number) S(get_device_address)
#undef S
    if (U.init(&uctx)) die("libusb_init");
}
static int aoa_send_str(void *h, int idx, const char *s)
{
    return U.control_transfer(h, 0x40, 52, 0, idx, (unsigned char *)s, (uint16_t)(strlen(s) + 1), 1000) < 0;
}
/* one scan: open an accessory-mode device if present, else switch the first phone-like device. */
static int usb_scan(void)
{
    void **list = NULL; ssize_t cnt = U.get_device_list(uctx, &list); int found = 0;
    if (cnt < 0 || !list) return 0;
    for (ssize_t i = 0; i < cnt && !found; i++) {
        struct usb_devdesc d; if (U.get_device_descriptor(list[i], &d)) continue;
        if (d.cls == 9) continue;                                   /* hubs */
        int accessory = d.idVendor == 0x18d1 && (d.idProduct == 0x2d00 || d.idProduct == 0x2d01);
        if (!accessory) {
            /* not yet in accessory mode: ask Android phones only, once per plug-in, never Apple */
            if (d.idVendor == 0x05ac || (!usb_probe_all && !is_phone_vendor(d.idVendor))) continue;
            if (already_probed((uint16_t)(U.get_bus_number(list[i]) << 8 | U.get_device_address(list[i])))) continue;
        }
        void *h; if (U.open(list[i], &h)) continue;
        if (accessory) {
            unsigned char cfg[512]; int len = U.control_transfer(h, 0x80, 6, 0x0200, 0, cfg, sizeof cfg, 1000);
            ep_in = ep_out = 0;
            for (int o = 0; o + 4 <= len && cfg[o] >= 2 && o + cfg[o] <= len; o += cfg[o]) {
                if (cfg[o + 1] == 4 && cfg[o] >= 9 && cfg[o + 2] != 0 && (ep_in || ep_out)) break;  /* past interface 0 */
                if (cfg[o + 1] == 5 && cfg[o] >= 7 && (cfg[o + 3] & 3) == 2) {
                    if (cfg[o + 2] & 0x80) { if (!ep_in) ep_in = cfg[o + 2]; } else if (!ep_out) ep_out = cfg[o + 2];
                }
            }
            if (U.kernel_driver_active(h, 0) == 1) U.detach_kernel_driver(h, 0);
            if (ep_in && ep_out && U.claim_interface(h, 0) == 0) {
                uh = h; found = 1;
                lg("usb accessory %04x:%04x ep in %02x out %02x", d.idVendor, d.idProduct, ep_in, ep_out);
                break;
            }
            U.close(h); continue;
        }
        unsigned char ver[2] = { 0 };
        if (U.control_transfer(h, 0xc0, 51, 0, 0, ver, 2, 1000) == 2 && (ver[0] | ver[1] << 8) >= 1) {
            lg("usb %04x:%04x supports AOA v%d, switching", d.idVendor, d.idProduct, ver[0] | ver[1] << 8);
            if (!aoa_send_str(h, 0, "Android") && !aoa_send_str(h, 1, "Android Auto") &&
                !aoa_send_str(h, 2, "Android Auto") && !aoa_send_str(h, 3, "2.0.1") &&
                !aoa_send_str(h, 4, "https://f1xstudio.com") && !aoa_send_str(h, 5, "HU-AAAAAA001")) {
                if (U.control_transfer(h, 0x40, 53, 0, 0, NULL, 0, 1000) < 0) lg("usb: AOA start failed");
                else { U.close(h); U.free_device_list(list, 1); usleep(400000); return -2; }  /* fast re-enum */
            } else lg("usb: AOA identification failed");
        }
        U.close(h);
    }
    U.free_device_list(list, 1);
    return found;
}
/* one lock for the TLS context and the transport write side (main loop + touch thread) */
static pthread_mutex_t io_lock = PTHREAD_MUTEX_INITIALIZER;

static void usb_open(void)
{
    static int loaded;
    if (!loaded) { usb_load(); loaded = 1; }
    pthread_mutex_lock(&io_lock);
    void *old_uh = uh; uh = NULL;
    pthread_mutex_unlock(&io_lock);
    if (old_uh) {
        /* after a session the phone's AA side is closed: a USB reset drops it out of accessory
         * mode, EXCEPT after LIBUSB_ERROR_NO_DEVICE (-4) where the handle is already gone. */
        if (usb_no_device) {
            lg("usb: device already gone (-4), closing stale handle without 3s reset");
            U.close(old_uh);
            usb_no_device = 0;
        } else {
            lg("usb: resetting the phone for a fresh start");
            U.reset_device(old_uh); U.close(old_uh); sleep(3);
        }
    }
    usb_no_device = 0;
    usb_rb_pos = usb_rb_len = 0;
    lg("usb: waiting for phone / adapter");
    int fast_polls = 0;
    for (;;) {
        int r = usb_scan();
        if (r > 0) break;
        if (r == -2) { fast_polls = 24; continue; }   /* poll every 250ms for up to 6s after AOA switch */
        if (fast_polls > 0) { fast_polls--; usleep(250000); }
        else sleep(1);
    }
    tr_read = usb_read; tr_write = usb_write;
}

/* ---------- TLS (head unit is the TLS client) ---------- */
static mbedtls_ssl_context ssl; static mbedtls_ssl_config sslconf;
static mbedtls_ctr_drbg_context drbg; static mbedtls_entropy_context entropy;
static mbedtls_x509_crt crt; static mbedtls_pk_context pk;
static buf_t tls_in, tls_out;
static int tls_up;

static int bio_send(void *c, const unsigned char *p, size_t n) { (void)c; b_put(&tls_out, p, n); return (int)n; }
static int bio_recv(void *c, unsigned char *p, size_t n)
{
    (void)c; if (!tls_in.n) return MBEDTLS_ERR_SSL_WANT_READ;
    if (n > tls_in.n) n = tls_in.n;
    memcpy(p, tls_in.p, n); b_drop(&tls_in, n); return (int)n;
}
static void tls_init(void)
{
    char e[128]; int r;
    mbedtls_ssl_init(&ssl); mbedtls_ssl_config_init(&sslconf); mbedtls_ctr_drbg_init(&drbg);
    mbedtls_entropy_init(&entropy); mbedtls_x509_crt_init(&crt); mbedtls_pk_init(&pk);
    if ((r = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, (const unsigned char *)"aahu", 4))) goto err;
    if ((r = mbedtls_x509_crt_parse(&crt, (const unsigned char *)aa_cert, sizeof aa_cert))) goto err;
    if ((r = mbedtls_pk_parse_key(&pk, (const unsigned char *)aa_key, sizeof aa_key, NULL, 0))) goto err;
    if ((r = mbedtls_ssl_config_defaults(&sslconf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT))) goto err;
    mbedtls_ssl_conf_authmode(&sslconf, MBEDTLS_SSL_VERIFY_NONE);
    mbedtls_ssl_conf_rng(&sslconf, mbedtls_ctr_drbg_random, &drbg);
    mbedtls_ssl_conf_min_version(&sslconf, MBEDTLS_SSL_MAJOR_VERSION_3, MBEDTLS_SSL_MINOR_VERSION_3);
    if ((r = mbedtls_ssl_conf_own_cert(&sslconf, &crt, &pk))) goto err;
    if ((r = mbedtls_ssl_setup(&ssl, &sslconf))) goto err;
    mbedtls_ssl_set_bio(&ssl, NULL, bio_send, bio_recv, NULL);
    return;
err:
    mbedtls_strerror(r, e, sizeof e); lg("tls init: %s", e); exit(1);
}

/* ---------- session errors ---------- */
/* A broken session never exits the program: the main loop tears the session down and waits for
 * the phone again. Main thread: sess_fail() jumps back to the session loop. Other threads only
 * set sess_broken, which the main loop checks. */
static volatile int sess_broken, sess_done;
static jmp_buf sess_jmp;
static void sess_fail(const char *m) { lg("session ended: %s", m); sess_broken = 1; longjmp(sess_jmp, 1); }

/* ---------- framing ---------- */
enum { F_FIRST = 1, F_LAST = 2, F_CONTROL = 4, F_ENC = 8 };
#define MAX_FRAME 0x4000

static int send_raw_frame(int ch, int flags, const uint8_t *p, size_t n, size_t total)
{
    buf_t f = { 0 };
    b_u8(&f, ch); b_u8(&f, flags); b_u16(&f, (uint16_t)n);
    if ((flags & 3) == F_FIRST) { b_u16(&f, total >> 16); b_u16(&f, (uint16_t)total); }
    b_put(&f, p, n);
    int r = tr_write(f.p, f.n);
    free(f.p);
    return r;
}
/* send message: ch, enc?, control?, msg id, body (io_lock held by the caller) */
static void send_msg_locked(int ch, int enc, int ctl, uint16_t id, const uint8_t *body, size_t blen)
{
    if (sess_broken) return;
    buf_t m = { 0 };
    b_u16(&m, id); if (blen) b_put(&m, body, blen);
    size_t off = 0; int nfr = (int)((m.n + MAX_FRAME - 1) / MAX_FRAME); if (!nfr) nfr = 1;
    for (int i = 0; i < nfr && !sess_broken; i++) {
        size_t n = m.n - off; if (n > MAX_FRAME) n = MAX_FRAME;
        int fl = (i == 0 ? F_FIRST : 0) | (i == nfr - 1 ? F_LAST : 0) | (ctl ? F_CONTROL : 0) | (enc ? F_ENC : 0);
        if (enc) {
            tls_out.n = 0;
            size_t w = 0;
            while (w < n) {
                int r = mbedtls_ssl_write(&ssl, m.p + off + w, n - w);
                if (r <= 0) { lg("ssl_write failed"); sess_broken = 1; break; }
                w += r;
            }
            if (!sess_broken && send_raw_frame(ch, fl, tls_out.p, tls_out.n, m.n)) { lg("transport write failed"); sess_broken = 1; }
            tls_out.n = 0;
        } else if (send_raw_frame(ch, fl, m.p + off, n, m.n)) { lg("transport write failed"); sess_broken = 1; }
        off += n;
    }
    if (verbose > 1) lg("-> ch%d id %04x len %zu%s", ch, id, blen, enc ? " enc" : "");
    free(m.p);
}
static void send_msg(int ch, int enc, int ctl, uint16_t id, const uint8_t *body, size_t blen)
{
    pthread_mutex_lock(&io_lock);
    send_msg_locked(ch, enc, ctl, id, body, blen);
    pthread_mutex_unlock(&io_lock);
}
static void send_pb(int ch, int ctl, uint16_t id, buf_t *b) { send_msg(ch, 1, ctl, id, b->p, b->n); b->n = 0; }

static uint64_t mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

/* blocking read of exactly n bytes from the transport (with a stream buffer for USB packets) */
static buf_t rxq;
static int rx_idle_limit = 0;      /* seconds without data that end a session (0 = wait forever) */
static void rx_exact(uint8_t *out, size_t n)
{
    uint64_t last = mono_ms();
    while (rxq.n < n) {
        static uint8_t tmp[65536];
        int r = tr_read(tmp, sizeof tmp);
        if (r < 0) sess_fail("transport closed");
        if (sess_broken) sess_fail("write side broken");
        if (r > 0) { b_put(&rxq, tmp, r); last = mono_ms(); }
        else if (rx_idle_limit && mono_ms() - last > (uint64_t)rx_idle_limit * 1000ULL) sess_fail("phone silent (no ping answers)");
    }
    memcpy(out, rxq.p, n); b_drop(&rxq, n);
}

/* ---------- head unit state ---------- */
enum { CH_CONTROL, CH_INPUT, CH_SENSOR, CH_VIDEO, CH_MEDIA, CH_SPEECH, CH_SYSTEM, CH_MIC, CH_NAV, CH_MSTAT };
static const char *video_cmd, *audio_cmd[8];
static int sink_fd[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static pid_t sink_pid[8] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static unsigned audio_gen[8];
static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static int session[8];

static int reap_child_pg_rc(pid_t pid, int wait_ms)
{
    if (pid <= 0) return -1;
    int st = 0;
    /* Optional graceful wait before SIGTERM (used for draining aplay on TTS stop or letting wrapper log exit code) */
    for (int i = 0; i < wait_ms / 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0 && errno == ECHILD) return -1;
        usleep(20000);
    }
    if (kill(-pid, SIGTERM) < 0 && errno == ESRCH) kill(pid, SIGTERM);
    for (int i = 0; i < 10; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) { kill(-pid, SIGKILL); return WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
        if (r < 0 && errno == ECHILD) { kill(-pid, SIGKILL); return -1; }
        usleep(20000);
    }
    if (kill(-pid, SIGKILL) < 0 && errno == ESRCH) kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    kill(-pid, SIGKILL);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void reap_child_pg(pid_t pid, int wait_ms)
{
    (void)reap_child_pg_rc(pid, wait_ms);
}

static int spawn_sink_pg(const char *cmd, int *out_fd)
{
    int p[2];
    if (pipe(p) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        if (setpgid(0, 0) < 0) {}
        signal(SIGPIPE, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) _exit(0);
        dup2(p[0], 0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    *out_fd = p[1];
    return (int)pid;
}

static int write_fd_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static int write_fd_timeout(int fd, const uint8_t *p, size_t n, int timeout_ms)
{
    uint64_t end_ms = mono_ms() + (uint64_t)timeout_ms;
    while (n) {
        uint64_t now = mono_ms();
        if (now >= end_ms) { errno = ETIMEDOUT; return -2; }
        struct pollfd pfd = { fd, POLLOUT, 0 };
        int pr = poll(&pfd, 1, (int)(end_ms - now));
        if (pr < 0) { if (errno == EINTR) continue; return -1; }
        if (pr == 0) { errno = ETIMEDOUT; return -2; }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) { errno = EPIPE; return -1; }
        ssize_t w = write(fd, p, n);
        if (w < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

static void close_sink_sync(int ch, int wait_ms)
{
    int fd = sink_fd[ch]; sink_fd[ch] = -1;
    pid_t pid = sink_pid[ch]; sink_pid[ch] = -1;
    if (fd >= 0) close(fd);
    if (pid > 0) reap_child_pg(pid, wait_ms);
}
/* -N: non-blocking HUD TBT helper (e.g. "/usr/bin/python /rw_data/aahu/aa-hud.py").
 * Advertises AA NavigationStatusService (CH_NAV, type=ENUM) only when -N is given.
 * Uses O_NONBLOCK pipe so slow Python/D-Bus can NEVER stall USB IN rx_frame(). */
static const char *hud_cmd;
static int hud_fd = -1;
static pid_t hud_pid = -1;
static const char *mic_cmd;
static void hud_open(void)
{
    if (!hud_cmd || hud_fd >= 0) return;
    int pfd[2];
    if (pipe(pfd) != 0) { lg("hud pipe failed"); return; }
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); lg("hud fork failed"); return; }
    if (pid == 0) {
        setpgid(0, 0);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) _exit(0);
        dup2(pfd[0], 0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl("/bin/sh", "sh", "-c", hud_cmd, (char *)NULL);
        _exit(127);
    }
    close(pfd[0]);
    int fl = fcntl(pfd[1], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[1], F_SETFL, fl | O_NONBLOCK);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    hud_fd = pfd[1]; hud_pid = pid;
    lg("hud helper: %s started (pid=%d)", hud_cmd, (int)pid);
}
static void hud_send(const char *fmt, ...)
{
    if (!hud_cmd) return;
    if (hud_fd < 0) hud_open();
    if (hud_fd < 0) return;
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    ssize_t w = write(hud_fd, buf, (size_t)n);
    if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        lg("hud helper pipe broken (%s)", strerror(errno));
        close(hud_fd); hud_fd = -1;
        if (hud_pid > 0) { reap_child_pg(hud_pid, 0); hud_pid = -1; }
    }
}
static void hex_enc(const uint8_t *src, size_t len, char *dst, size_t dst_sz)
{
    static const char hx[] = "0123456789abcdef";
    if (!src || !len || dst_sz < 3) { dst[0] = '-'; dst[1] = 0; return; }
    size_t max_in = (dst_sz - 1) / 2;
    if (len > max_in) len = max_in;
    for (size_t i = 0; i < len; i++) {
        dst[i * 2] = hx[src[i] >> 4];
        dst[i * 2 + 1] = hx[src[i] & 15];
    }
    dst[len * 2] = 0;
}
/* -M: speaker mix helper for phone guidance voice / system sounds. Started once, gets lines
 * "on <ch>" / "off <ch>" on stdin. In the car it asks the Micom to mix the navigation channel
 * into the speakers (the stock navigation does the same through UIStateManagerDaemon). */
static const char *mix_cmd;
static FILE *mix_pipe;
static int mix_active;          /* bit per channel currently playing */
static void mix_set_locked(int ch, int on)
{
    int was = mix_active;
    if (on) mix_active |= 1 << ch; else mix_active &= ~(1 << ch);
    if (!mix_cmd || !!was == !!mix_active) return;
    if (!mix_pipe) {
        mix_pipe = popen(mix_cmd, "w");
        if (mix_pipe) fcntl(fileno(mix_pipe), F_SETFD, FD_CLOEXEC);
        lg("mix helper: %s %s", mix_cmd, mix_pipe ? "started" : "FAILED");
    }
    if (!mix_pipe) return;
    if (fprintf(mix_pipe, "%s %d\n", mix_active ? "on" : "off", ch) < 0 || fflush(mix_pipe)) {
        lg("mix helper broken"); pclose(mix_pipe); mix_pipe = NULL;
        return;
    }
    lg("speaker mix %s (ch%d)", mix_active ? "on" : "off", ch);
}
static void mix_set(int ch, int on)
{
    pthread_mutex_lock(&mix_lock);
    mix_set_locked(ch, on);
    pthread_mutex_unlock(&mix_lock);
}
/* only if no newer prompt has started on ch since gen was read */
static void mix_set_if_gen(int ch, int on, unsigned gen)
{
    pthread_mutex_lock(&mix_lock);
    if (audio_gen[ch] == gen) mix_set_locked(ch, on);
    pthread_mutex_unlock(&mix_lock);
}

static void mix_prewarm(void)
{
    pthread_mutex_lock(&mix_lock);
    if (mix_cmd && !mix_pipe) {
        mix_pipe = popen(mix_cmd, "w");
        if (mix_pipe) fcntl(fileno(mix_pipe), F_SETFD, FD_CLOEXEC);
        lg("mix helper prewarmed: %s %s", mix_cmd, mix_pipe ? "started" : "FAILED");
    }
    pthread_mutex_unlock(&mix_lock);
}

static int disp_w = 1280, disp_h = 720, dpi = 180;
static volatile int running = 1;

static volatile int shown = 1;
static const char *host_app;
static int aa_guard_cfg = 1;            /* hold plughw:0,0 (mix OFF) while AA is shown so AppNavi cannot overlap/EBUSY */
static int aa_guard_blocked = 0;        /* another OEM player (not AppNavi) owns plughw:0,0: yield until next show */

/* ---------- AA-first on-demand voice/system PCM streamer + software gain (v7.5-beta3) ----------
 * Opens plughw:0,0 on demand when AA speaks (with 4s ring buffer + 220ms lead cushion so 0ms is
 * ever clipped) and releases plughw:0,0 after 2.0s of silence so OEM AppNavi / GSTAudioRouter
 * never hit permanent EBUSY or mute Line-Out Playback Switch!
 * A sink that cannot open the device (OEM chime = EBUSY) costs nothing but delay: queued speech keeps
 * the speaker mix open and is replayed from its first chunk, until no sink has worked for 3s.
 * Independent AA Navi volume (0..30) scales PCM 0%..200% in real time without touching amp vol. */
#define VOICE_RING_SZ (262144)  /* ~8.2s @ 16kHz mono S16LE (> 6s VOICE_GIVE_UP_MS + 220ms lead-in) */
static pthread_mutex_t voice_lock = PTHREAD_MUTEX_INITIALIZER;
static uint8_t voice_ring[VOICE_RING_SZ];
static size_t voice_rpos, voice_wpos, voice_len;
static size_t voice_speech_queued = 0;      /* bytes of CH_SPEECH currently in voice_ring */
static uint64_t voice_last_pcm_ms = 0;      /* last real PCM/start activity (reconciles stalled speaking ch) */
static volatile int voice_vol = 15;           /* 0=mute, 15=100% unity (no clip), 30=200% boost */
static volatile int voice_session_live = 0;
static int voice_speaking_mask = 0;           /* bits for CH_SPEECH / CH_SYSTEM currently streaming */
static int voice_stalled_mask = 0;            /* bits cleared by 8s stall guard (re-open mix if PCM resumes) */
static int voice_stop_mask = 0;               /* channels awaiting drain + tail silence */
static unsigned voice_start_gen[8];
static unsigned voice_stop_gen[8];
static int voice_tail_chunks = 0;             /* 20ms silence chunks remaining before mix OFF */
static int voice_fd = -1;
static pid_t voice_pid = -1;
static int voice_started_thread = 0;
/* voice_thread private state (never touched by another thread, no lock) */
#define VOICE_CHUNK 640                       /* 20ms @ 16kHz mono S16LE */
#define VOICE_PIPE_MAX 2560                   /* <=80ms waiting in the pipe of a working sink */
#define VOICE_GIVE_UP_MS 3500
static uint64_t voice_prewarm_until_ms = 0;   /* pre-open aplay when audio focus 3->1 arrives before ch5 start */
static int voice_had_audio = 0;               /* 1 if real audio played on current sink (else prewarm-only!) */
static uint8_t voice_retry_buf[VOICE_CHUNK];  /* the one chunk (gain applied) no sink has read yet */
static size_t voice_retry_len;
static size_t voice_sent;                     /* bytes given to the current sink while it was unproven */
static int voice_proven;                      /* current sink has read data, so it really opened the device */
static uint64_t voice_open_ms;                /* when the current sink was started */
static uint64_t voice_fail_since;             /* start of the current run of failing sinks, 0 = none */
static int voice_fail_logged;
static int voice_reopen_mask;                 /* channels still speaking when their mix was given up, ... */
static unsigned voice_reopen_gen[8];          /* ... and which prompt that was */

static void voice_load_vol(void)
{
    FILE *f = fopen("/rw_data/aahu/navi-vol", "r");
    if (f) {
        int v = 15;
        if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 30) voice_vol = v;
        fclose(f);
    }
    lg("aa navi volume loaded: %d/30 (pure SW PCM gain, OEM navi untouched)", voice_vol);
}

static void voice_set_vol(int v)
{
    if (v < 0) v = 0;
    if (v > 30) v = 30;
    voice_vol = v;
    FILE *f = fopen("/rw_data/aahu/navi-vol.tmp", "w");
    if (f) {
        fprintf(f, "%d\n", v);
        fclose(f);
        rename("/rw_data/aahu/navi-vol.tmp", "/rw_data/aahu/navi-vol");
    }
    lg("aa navi volume -> %d/30", v);
}

static void voice_ring_push_locked(const uint8_t *data, size_t n)
{
    n &= ~((size_t)1);
    if (!n) return;
    if (n > VOICE_RING_SZ) { data += (n - VOICE_RING_SZ); n = VOICE_RING_SZ; }
    if (voice_len + n > VOICE_RING_SZ) {
        size_t drop = (voice_len + n) - VOICE_RING_SZ;
        drop = (drop + 1) & ~((size_t)1);  /* round UP to 16-bit sample boundary so voice_len never exceeds cap */
        if (drop > voice_len) drop = voice_len;
        voice_rpos = (voice_rpos + drop) % VOICE_RING_SZ;
        voice_len -= drop;
    }
    size_t first = VOICE_RING_SZ - voice_wpos;
    if (first > n) first = n;
    memcpy(voice_ring + voice_wpos, data, first);
    if (n > first) memcpy(voice_ring, data + first, n - first);
    voice_wpos = (voice_wpos + n) % VOICE_RING_SZ;
    voice_len += n;
    voice_last_pcm_ms = mono_ms();
}

static size_t voice_ring_pop_locked(uint8_t *dst, size_t want)
{
    size_t n = voice_len < want ? voice_len : want;
    n &= ~((size_t)1);
    if (!n) return 0;
    size_t first = VOICE_RING_SZ - voice_rpos;
    if (first > n) first = n;
    memcpy(dst, voice_ring + voice_rpos, first);
    if (n > first) memcpy(dst + first, voice_ring, n - first);
    voice_rpos = (voice_rpos + n) % VOICE_RING_SZ;
    voice_len -= n;
    return n;
}

static void voice_close_sink(void)
{
    if (voice_fd >= 0) { close(voice_fd); voice_fd = -1; }
    if (voice_pid > 0) { reap_child_pg(voice_pid, 200); voice_pid = -1; }
}

/* The tail countdown in voice_thread only runs on a working sink, so after a failure the speaker mix is
 * closed here: when nothing is left to say, or (give_up) when no sink has worked for VOICE_GIVE_UP_MS, which
 * also drops the stale prompt. Speech still waiting in the ring keeps the mix open: the retry will play it.
 * Returns 1 when no audio is pending any more. */
static int voice_reconcile_mix_off(int give_up)
{
    int off_mask = 0, done = 0;
    unsigned off_gen[8] = { 0 };
    pthread_mutex_lock(&mix_lock);
    for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) off_gen[c] = audio_gen[c];
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_lock(&voice_lock);
    if (give_up || (voice_len == 0 && voice_retry_len == 0 && !voice_speaking_mask)) {
        done = 1;
        off_mask = voice_stop_mask | voice_speaking_mask;
        voice_reopen_mask = voice_speaking_mask;
        for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) {
            voice_reopen_gen[c] = off_gen[c];
            if (voice_stop_mask & (1 << c)) off_gen[c] = voice_stop_gen[c];
        }
        voice_stop_mask = 0;
        voice_tail_chunks = 0;
        voice_rpos = voice_wpos = voice_len = voice_speech_queued = 0;
    }
    pthread_mutex_unlock(&voice_lock);
    for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) {
        if (off_mask & (1 << c)) mix_set_if_gen(c, 0, off_gen[c]);
    }
    return done;
}

/* Who holds the single-open playback device right now? Read-only /proc scan. */
static void pcm_owner_text(char *out, size_t cap)
{
    size_t on = 0;
    out[0] = 0;
    DIR *pd = opendir("/proc");
    struct dirent *pe;
    while (pd && (pe = readdir(pd)) != NULL) {
        if (pe->d_name[0] < '0' || pe->d_name[0] > '9') continue;
        char path[80];
        snprintf(path, sizeof path, "/proc/%.16s/fd", pe->d_name);
        DIR *fd = opendir(path);
        if (!fd) continue;
        struct dirent *fe;
        while ((fe = readdir(fd)) != NULL) {
            char lp[128], tgt[64];
            snprintf(lp, sizeof lp, "%s/%.16s", path, fe->d_name);
            ssize_t n = readlink(lp, tgt, sizeof tgt - 1);
            if (n <= 0) continue;
            tgt[n] = 0;
            if (strcmp(tgt, "/dev/snd/pcmC0D0p") != 0) continue;
            char comm[32] = "?";
            snprintf(lp, sizeof lp, "/proc/%.16s/comm", pe->d_name);
            FILE *cf = fopen(lp, "r");
            if (cf) {
                if (fgets(comm, sizeof comm, cf)) comm[strcspn(comm, "\n")] = 0;
                fclose(cf);
            }
            if (on + 64 < cap)
                on += (size_t)snprintf(out + on, cap - on, " %s(%.16s)", comm, pe->d_name);
            break;
        }
        closedir(fd);
    }
    if (pd) closedir(pd);
}
static void *pcm_owner_scan(void *arg)
{
    const char *why = arg;
    char out[256];
    pcm_owner_text(out, sizeof out);
    lg("pcm owner (%s): pcmC0D0p held by%s", why, out[0] ? out : " nobody");
    return NULL;
}
static int aa_guard_wanted(void)
{
    if (!shown) { aa_guard_blocked = 0; return 0; }
    return aa_guard_cfg && host_app && voice_session_live && !aa_guard_blocked && voice_vol > 0;
}
static void log_pcm_owner(const char *why)      /* why: string literal */
{
    static uint64_t last_ms;
    uint64_t now = mono_ms();
    if (last_ms && now - last_ms < 5000ULL) return;
    last_ms = now;
    pthread_t t;
    if (pthread_create(&t, NULL, pcm_owner_scan, (void *)why) == 0) pthread_detach(t);
}

/* The current sink could not start, closed, stalled or refused a write. Returns after the retry delay. */
static void voice_sink_failed(void)
{
    uint64_t now = mono_ms();
    if (voice_fail_since == 0) voice_fail_since = voice_proven ? now : voice_open_ms;
    int give_up = (now - voice_fail_since >= VOICE_GIVE_UP_MS);
    if (!voice_proven || give_up) log_pcm_owner(give_up ? "prompt dropped" : "voice sink failed");
    voice_close_sink();
    voice_proven = 0;
    if (voice_reconcile_mix_off(give_up)) voice_retry_len = 0;
    if (give_up) {
        lg("voice: no working sink for %ums -> prompt dropped, speaker mix closed", (unsigned)(now - voice_fail_since));
        voice_fail_since = 0;
    }
    usleep(250000);
}

/* aplay opens the PCM before it reads stdin, so the first bytes it takes prove that the device is ours */
static void voice_sink_proven(void)
{
    voice_proven = 1;
    voice_retry_len = 0;
    voice_fail_since = 0;
    if (voice_fail_logged) { lg("voice streamer working again"); voice_fail_logged = 0; }
    if (voice_reopen_mask) {
        /* the mix was given up in the middle of a prompt: open it again if there is still something to hear */
        pthread_mutex_lock(&voice_lock);
        int live = voice_speaking_mask | ((voice_len > 0 || voice_retry_len > 0) ? voice_stop_mask : 0);
        pthread_mutex_unlock(&voice_lock);
        for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) {
            if (voice_reopen_mask & live & (1 << c)) mix_set_if_gen(c, 1, voice_reopen_gen[c]);
        }
        voice_reopen_mask = 0;
    }
}

static void *voice_thread(void *arg)
{
    (void)arg;
    /* Audio MUST preempt video decoding on single-core Atom E6xx to prevent stutter/underrun */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
    static const uint8_t zero_chunk[VOICE_CHUNK];
    uint8_t chunk[VOICE_CHUNK];
    uint64_t stall_since = 0;
    uint64_t idle_since = 0;
    uint64_t guard_next_ms = 0, guard_scan_ms = 0;
    unsigned guard_fails = 0;
    int guard_held = 0, guard_unproven = 0;
    while (running) {
        const char *vcmd = audio_cmd[CH_SPEECH] ? audio_cmd[CH_SPEECH] : audio_cmd[CH_SYSTEM];
        if (!voice_session_live || !vcmd) {
            if (voice_fd >= 0 || voice_pid > 0) {
                voice_close_sink();
                lg("voice streamer released plughw:0,0 (session idle)");
            }
            voice_fail_logged = 0;
            voice_fail_since = 0;
            voice_retry_len = 0;
            voice_reopen_mask = 0;
            stall_since = 0;
            idle_since = 0;
            guard_held = 0; guard_unproven = 0; guard_fails = 0; guard_scan_ms = 0;
            usleep(100000);
            continue;
        }
        pthread_mutex_lock(&voice_lock);
        uint64_t now_v = mono_ms();
        int active = (voice_len > 0 || voice_retry_len > 0 || voice_speaking_mask != 0 ||
                      voice_stop_mask != 0 || (voice_prewarm_until_ms > now_v));
        pthread_mutex_unlock(&voice_lock);
        if (!active) {
            voice_retry_len = 0;        /* never replay the end of an old prompt into the next one */
            voice_reopen_mask = 0;
            int guard = aa_guard_wanted();
            if (!guard && !aa_guard_blocked) { guard_scan_ms = 0; guard_fails = 0; }
            if (guard) {
                uint64_t now_g = mono_ms();
                if (voice_fd < 0) {
                    if (now_g >= guard_next_ms) {
                        int fd = -1;
                        guard_next_ms = now_g + 500ULL;
                        int pid = spawn_sink_pg(vcmd, &fd);
                        if (pid > 0 && fd >= 0) {
                            int fl = fcntl(fd, F_GETFL, 0);
                            if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                            voice_fd = fd;
                            voice_pid = (pid_t)pid;
                            voice_open_ms = now_g;
                            voice_proven = 0;
                            voice_had_audio = 0;
                            voice_sent = 0;
                            stall_since = 0;
                            idle_since = 0;
                            guard_held = 1;
                            guard_unproven = 1;
                        }
                    }
                    usleep(20000);
                    continue;
                }
                /* Sink is open under AA guard: monitor health so OEM EBUSY yields cleanly, hold while healthy (0x70 OFF) */
                struct pollfd gpfd = { voice_fd, POLLOUT, 0 };
                int gpr = poll(&gpfd, 1, 0);
                if (gpr > 0 && (gpfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    voice_close_sink();
                    voice_proven = 0;
                    guard_held = 0;
                    if (guard_unproven) {
                        char own[256];
                        own[0] = 0;
                        guard_unproven = 0;
                        if (guard_scan_ms == 0 || now_g - guard_scan_ms >= 1000ULL) {
                            pcm_owner_text(own, sizeof own);
                            guard_scan_ms = now_g;
                        }
                        if (own[0] && !strstr(own, "AppNavi(") && !strstr(own, "aplay(")) {
                            aa_guard_blocked = 1;
                            lg("audio device belongs to%s: stock navi voice is not blocked this time", own);
                        } else if (guard_fails++ == 0) {
                            lg("audio device busy (%s ), retrying", own);
                        }
                        guard_next_ms = now_g + (guard_fails > 20 ? 2000ULL : 300ULL);
                    } else {
                        guard_next_ms = now_g + 500ULL;
                    }
                    usleep(20000);
                    continue;
                }
                guard_held = 1;
                if (guard_unproven && now_g - voice_open_ms >= 1000ULL) {
                    guard_unproven = 0;
                    guard_fails = 0;
                    lg("stock navi voice blocked (audio device held while AA is shown)");
                }
                idle_since = 0;
                usleep(20000);
                continue;
            }
            if (voice_fd < 0) {
                guard_held = 0; guard_unproven = 0;
                voice_fail_logged = 0;
                voice_fail_since = 0;
                stall_since = 0;
                idle_since = 0;
                usleep(20000);
                continue;
            }
            uint64_t now_i = mono_ms();
            uint64_t idle_limit = (guard_held || !voice_had_audio) ? 0ULL : 3000ULL;
            if (idle_since == 0 && idle_limit > 0) {
                idle_since = now_i;
            } else if (idle_limit == 0 || (now_i - idle_since >= idle_limit)) {
                /* Re-check under voice_lock right before closing so a newly arrived ch5 start never races! */
                pthread_mutex_lock(&voice_lock);
                int still_idle = (voice_len == 0 && voice_retry_len == 0 && voice_speaking_mask == 0 &&
                                  voice_stop_mask == 0 && voice_prewarm_until_ms <= mono_ms());
                pthread_mutex_unlock(&voice_lock);
                if (!still_idle) {
                    idle_since = 0;
                    continue;
                }
                voice_close_sink();
                lg("voice streamer idle %ums -> released plughw:0,0 for OEM", (unsigned)idle_limit);
                voice_had_audio = 0;
                guard_held = 0; guard_unproven = 0;
                voice_fail_logged = 0;
                voice_fail_since = 0;
                stall_since = 0;
                idle_since = 0;
                usleep(20000);
                continue;
            }
        } else {
            idle_since = 0;
            guard_unproven = 0;
            if (guard_held && !voice_proven && voice_sent == 0) {
                voice_open_ms = now_v;  /* measure 3.5s give-up window from prompt start, not idle guard open! */
            }
        }
        if (voice_fd < 0) {
            int fd = -1;
            voice_open_ms = mono_ms();
            voice_proven = 0;
            voice_had_audio = 0;
            voice_sent = 0;
            int pid = spawn_sink_pg(vcmd, &fd);
            if (pid > 0 && fd >= 0) {
                int fl = fcntl(fd, F_GETFL, 0);
                if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                voice_fd = fd;
                voice_pid = (pid_t)pid;
                stall_since = 0;
                idle_since = 0;
                if (!voice_fail_logged) lg("voice streamer opened on demand: %s (pid=%d)", vcmd, pid);
            } else {
                if (!voice_fail_logged) { lg("voice streamer spawn failed, retrying every 500ms"); voice_fail_logged = 1; }
                voice_sink_failed();
                continue;
            }
        }
        /* Check pipe health BEFORE FIONREAD gate so a dead reader can never wedge voice_thread! */
        {
            struct pollfd pfd = { voice_fd, POLLOUT, 0 };
            int pr = poll(&pfd, 1, 0);
            if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                if (!voice_fail_logged) {
                    lg("voice streamer sink closed (revents=0x%x, %s), retrying every 500ms", pfd.revents,
                       voice_proven ? "was playing" : "device busy?");
                    voice_fail_logged = 1;
                }
                voice_sink_failed();
                stall_since = 0;
                continue;
            }
        }
        /* Cap kernel pipe occupancy to <=80ms (2560B) BEFORE popping voice_ring or decrementing
         * voice_tail_chunks! A sink that has not read anything yet gets ONE chunk only, so a device that turns
         * out to be busy cannot swallow the start of the prompt. Enforce 2s monotonic stall deadline so a
         * wedged sink always recovers. */
        int pending = 0;
        if (ioctl(voice_fd, FIONREAD, &pending) != 0 || pending < 0) pending = 0;
        if (!voice_proven && voice_sent > 0 && (size_t)pending < voice_sent) voice_sink_proven();
        if (pending >= (voice_proven ? VOICE_PIPE_MAX : 1)) {
            uint64_t now = mono_ms();
            if (stall_since == 0) stall_since = now;
            int give_up_now = (!voice_proven && voice_fail_since && now - voice_fail_since >= VOICE_GIVE_UP_MS);
            if (now - stall_since >= 2000 || give_up_now) {
                if (!voice_fail_logged) {
                    lg("voice streamer pipe stalled >=2s (%dB pending), restarting sink", pending);
                    voice_fail_logged = 1;
                }
                voice_sink_failed();
                stall_since = 0;
                continue;
            }
            usleep(10000);
            continue;
        }
        stall_since = 0;

        size_t got = 0;
        int do_off_mask = 0;
        int need_tail_zero = 0;
        unsigned off_gen[8] = { 0 };
        if (voice_retry_len == 0) {
            pthread_mutex_lock(&voice_lock);
            got = voice_ring_pop_locked(chunk, sizeof chunk);
            if (got > 0 && voice_speech_queued > 0) {
                if (got >= voice_speech_queued) voice_speech_queued = 0;
                else voice_speech_queued -= got;
            }
            if (got == 0) {
                /* Stalled speaking channel guard: if START arrived without AV STOP for >=8s of silence, reconcile cleanly */
                if (voice_speaking_mask && voice_last_pcm_ms > 0 && mono_ms() - voice_last_pcm_ms >= 8000ULL) {
                    voice_stalled_mask |= voice_speaking_mask;
                    voice_stop_mask |= voice_speaking_mask;
                    for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) {
                        if (voice_speaking_mask & (1 << c)) voice_stop_gen[c] = voice_start_gen[c];
                    }
                    voice_speaking_mask = 0;
                    if (voice_tail_chunks < 5) voice_tail_chunks = 5;
                }
                /* Only emit/decrement tail silence when ALL speaking channels are idle (never inject mid-speech!) */
                if (voice_speaking_mask == 0 && voice_stop_mask && voice_tail_chunks > 0) {
                    need_tail_zero = 1;
                    voice_tail_chunks--;
                    if (voice_tail_chunks == 0) {
                        do_off_mask = voice_stop_mask;
                        for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) off_gen[c] = voice_stop_gen[c];
                        voice_stop_mask = 0;
                    }
                }
            }
            pthread_mutex_unlock(&voice_lock);
        }

        if (do_off_mask) {
            for (int c = CH_SPEECH; c <= CH_SYSTEM; c++) {
                if (do_off_mask & (1 << c)) mix_set_if_gen(c, 0, off_gen[c]);
            }
        }

        /* CRITICAL FIX (v7.8): NEVER stuff zero_chunk into aplay while actively speaking (got==0 && !need_tail_zero)!
         * Previously, stuffing 20ms silence every 10ms right after the first 60-100ms syllable cut guidance mid-word!
         * Only write zero_chunk to probe an unproven sink or to drain tail silence AFTER av channel 5 stop. */
        if (voice_retry_len == 0 && got == 0 && !need_tail_zero && voice_proven) {
            usleep(5000);
            continue;
        }

        const uint8_t *outp = zero_chunk;
        size_t outn = sizeof zero_chunk;
        if (voice_retry_len > 0) {
            outp = voice_retry_buf;     /* the previous sink never read this one; gain is already applied */
            outn = voice_retry_len;
        } else if (got > 0) {
            voice_had_audio = 1;
            /* Write exact `got` bytes (NEVER zero-pad partial PCM packets mid-prompt!) */
            int v = voice_vol;
            int gain_q8 = (v <= 0) ? 0 : (v <= 15 ? (v * 256 / 15) : (256 + (v - 15) * 256 / 15));
            if (gain_q8 == 0) {
                memset(chunk, 0, got);
            } else if (gain_q8 != 256) {
                int16_t *sp = (int16_t *)chunk;
                for (size_t i = 0; i < got / 2; i++) {
                    int32_t s = ((int32_t)sp[i] * gain_q8) >> 8;
                    if (s > 32767) s = 32767;
                    else if (s < -32768) s = -32768;
                    sp[i] = (int16_t)s;
                }
            }
            outp = chunk;
            outn = got;
        }
        int wrc = write_fd_timeout(voice_fd, outp, outn, 2000);
        int we = errno;
        if (got > 0 && (wrc != 0 || !voice_proven)) {
            /* keep this chunk for the next sink until we know that this one has read it */
            memcpy(voice_retry_buf, chunk, got);
            voice_retry_len = got;
        }
        if (wrc != 0) {
            if (!voice_fail_logged) {
                lg("voice streamer write broken (rc=%d errno=%d %s), backing off 500ms", wrc, we, strerror(we));
                voice_fail_logged = 1;
            }
            voice_sink_failed();
        } else {
            if (!voice_proven) voice_sent += outn;
            if (outp == zero_chunk) usleep(10000);
        }
    }
    voice_close_sink();
    return NULL;
}

static void voice_on_start(int ch)
{
    static const uint8_t lead_sil[7040];
    pthread_mutex_lock(&mix_lock);
    unsigned gen = ++audio_gen[ch];
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_lock(&voice_lock);
    /* NEVER clear the shared speech ring on interleaved SPEECH/SYSTEM starts! */
    int mix_already_hot = (voice_len > 0 || voice_speaking_mask != 0 || (voice_stop_mask & (1 << CH_SPEECH)) != 0);
    voice_speaking_mask |= (1 << ch);
    voice_stalled_mask &= ~(1 << ch);
    voice_start_gen[ch] = gen;
    voice_last_pcm_ms = mono_ms();
    voice_stop_mask &= ~(1 << ch);
    if (ch == CH_SPEECH || ch == CH_SYSTEM) {
        if (!mix_already_hot) {
            /* 220ms lead silence (7040B) absorbs Micom 0x70 mix-ON latency only when mix was OFF */
            voice_ring_push_locked(lead_sil, sizeof lead_sil);
        } else if (voice_len < 3200) {
            /* 100ms cushion absorbs jitter on back-to-back prompts */
            voice_ring_push_locked(lead_sil, 3200);
        }
    }
    pthread_mutex_unlock(&voice_lock);
    mix_set(ch, 1);
}

static void voice_on_pcm(int ch, const uint8_t *d, size_t dn)
{
    if (!dn) return;
    int need_reopen_mix = 0;
    pthread_mutex_lock(&voice_lock);
    /* Guidance speech always preempts system chimes (including undrained queued speech!) */
    if (ch == CH_SYSTEM && ((voice_speaking_mask & (1 << CH_SPEECH)) || voice_speech_queued > 0)) {
        pthread_mutex_unlock(&voice_lock);
        return;
    }
    /* If 8s stall guard cleared speaking_mask and phone later resumes on same channel, restore mix! */
    if ((voice_stalled_mask & (1 << ch)) && !(voice_speaking_mask & (1 << ch))) {
        voice_stalled_mask &= ~(1 << ch);
        voice_speaking_mask |= (1 << ch);
        voice_stop_mask &= ~(1 << ch);
        need_reopen_mix = 1;
    }
    voice_ring_push_locked(d, dn);
    if (ch == CH_SPEECH) {
        size_t even = dn & ~((size_t)1);
        voice_speech_queued += even;
        if (voice_speech_queued > voice_len) voice_speech_queued = voice_len;
    }
    pthread_mutex_unlock(&voice_lock);
    if (need_reopen_mix) mix_set(ch, 1);
}

static void voice_on_stop(int ch)
{
    pthread_mutex_lock(&mix_lock);
    unsigned gen = audio_gen[ch];
    pthread_mutex_unlock(&mix_lock);
    pthread_mutex_lock(&voice_lock);
    voice_speaking_mask &= ~(1 << ch);
    voice_stalled_mask &= ~(1 << ch);
    voice_stop_mask |= (1 << ch);
    voice_stop_gen[ch] = gen;
    voice_tail_chunks = 30;  /* 30 * 20ms = 600ms tail AFTER pipe drains (<80ms) + 320ms ALSA buf */
    pthread_mutex_unlock(&voice_lock);
}

/* Forward declarations for AppCamera-safe video queue guards */
static volatile int video_ready;
static volatile int dismissed;

/* Generation-stamped video MediaAck identity (transport + AV session).
 * Updated under io_lock on every transport reconnect and CH_VIDEO STOP/START so delayed ACKs from a
 * previous connection or previous AV session can NEVER leak or corrupt a new session! */
typedef struct { int sess; unsigned tgen, avgen; } vack_t;
static unsigned v_transport_gen = 0;
static unsigned v_av_gen = 0;

static void send_video_ack_safe(vack_t a)
{
    buf_t b = { 0 };
    pb_int(&b, 1, a.sess); pb_int(&b, 2, 1);
    pthread_mutex_lock(&io_lock);
    if (video_ready && !sess_broken && a.tgen == v_transport_gen && a.avgen == v_av_gen && a.sess == session[CH_VIDEO])
        send_msg_locked(CH_VIDEO, 1, 0, 0x8004, b.p, b.n);
    pthread_mutex_unlock(&io_lock);
    free(b.p);
}
static void send_video_acks(const vack_t *acks, int n)
{
    for (int i = 0; i < n; i++) send_video_ack_safe(acks[i]);
}

/* Unrequested VideoFocus, but only while AA is on screen. Checked under io_lock, so the UNFOCUSED that
 * set_shown(0) sends after clearing `shown` can never be overtaken by our FOCUSED. */
static int send_focus_if_shown(int on)
{
    buf_t b = { 0 };
    pb_int(&b, 1, on ? 1 : 2); pb_int(&b, 2, 1);
    pthread_mutex_lock(&io_lock);
    int ok = (video_ready && shown && !dismissed && !sess_broken);
    if (ok) send_msg_locked(CH_VIDEO, 1, 0, 0x8008, b.p, b.n);
    pthread_mutex_unlock(&io_lock);
    free(b.p);
    return ok;
}

/* ---------- Async bounded video writer thread (v7.5-beta3: HD 720p default + hidden force-480p) ----------
 * Keeps blocking decoder pipe writes completely off the USB/TLS RX thread so IDR stalls
 * NEVER freeze audio, HUD, touch, or control pings. Never auto-downgrades HD -> 480p!
 * Flow control is the phone's own max_unacked=3 window: a packet is ACKed only after the decoder pipe took it,
 * so a slow decoder slows the phone down instead of overflowing this queue. */
#define VWR_SLOTS 12
typedef struct {
    uint8_t *buf; size_t len; int is_frame; int is_idr; unsigned gen;
    int need_ack;
    vack_t ack;                 /* MediaAck still owed to the phone for this packet, generation-stamped */
} vwr_item_t;
static pthread_mutex_t vwr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vwr_not_empty;
static int vwr_empty_mono = 0;
static vwr_item_t vwr_q[VWR_SLOTS];
static int vwr_head, vwr_tail, vwr_cnt, vwr_reset_req, vwr_started_thread;
static int vwr_inflight_need = 0;       /* ACK debt for the single dequeued item currently in vwr_thread */
static vack_t vwr_inflight_ack;
static unsigned vwr_gen = 0;
static pid_t vwr_active_pid = -1;
static int vwr_hidden = 0;
static volatile int video_res_enum = 2;       /* 2=1280x720 (HD), 1=800x480 (480p) */
static volatile int v_stats_reset = 1;
static unsigned long v_wr_sum_ms, v_wr_max_ms, v_wr_cnt;
static unsigned long v_drops, v_drops_sess;  /* since the last stats line / since the phone connected */
#define V_PULSE_FIRST_MS    4500ULL          /* wait for phone's natural IDR before VideoFocus pulse (avoids ch3 stop/start flicker!) */
#define V_PULSE_REPEAT_MS   6000ULL          /* repeat pulse only if still stuck without IDR */
#define V_PULSE_COOLDOWN_MS 5000ULL          /* never pulse closer than 5s, whoever asks */
static int v_wait_next_idr = 0;
static uint64_t v_wait_idr_ms = 0;
static uint64_t v_last_idr_pulse_ms = 0;
static uint64_t v_last_ovf_log_ms = 0;
static int v_idr_pulsed_once = 0;

/* Focus off -> on makes the phone restart its encoder with SPS/PPS + IDR. Stamps cooldown at actual send time. */
static void pulse_video_focus(const char *why)
{
    if (!send_focus_if_shown(0)) return;
    lg("video: %s -> pulsing VideoFocus for a fresh IDR", why);
    usleep(20000);
    send_focus_if_shown(1);
    pthread_mutex_lock(&vwr_lock);
    v_last_idr_pulse_ms = mono_ms();
    pthread_mutex_unlock(&vwr_lock);
}
static uint8_t v_sps_nal[2048];
static size_t v_sps_nlen = 0;
static uint8_t v_pps_nal[2048];
static size_t v_pps_nlen = 0;
static int v_need_sps_replay = 0;
static int v_idr_urgent = 0;
static int native_fail_cnt = 0;
static int native_rc31_cnt = 0;

static void h264_classify_annexb(const uint8_t *d, size_t n, int *has_idr, int *has_sps, int *has_pps, int *has_vcl, int *all_nonref)
{
    *has_idr = 0;
    *has_sps = 0;
    *has_pps = 0;
    *has_vcl = 0;
    *all_nonref = 0;
    int all_vcl_nonref = 1;
    size_t i = 0;
    while (i + 3 < n) {
        size_t sc = 0;
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) sc = 3;
            else if (i + 4 < n && d[i + 2] == 0 && d[i + 3] == 1) sc = 4;
        }
        if (sc) {
            uint8_t h0 = d[i + sc];
            int nt = h0 & 0x1f;
            int nref = (h0 >> 5) & 3;
            if (nt == 5) *has_idr = 1;
            if (nt == 7) *has_sps = 1;
            if (nt == 8) *has_pps = 1;
            if (nt >= 1 && nt <= 5) {
                *has_vcl = 1;
                if (nref != 0) all_vcl_nonref = 0;
            }
            i += sc + 1;
        } else {
            i++;
        }
    }
    *all_nonref = (*has_vcl && !*has_idr && !*has_sps && !*has_pps && all_vcl_nonref);
}

static void h264_cache_sps_pps_locked(const uint8_t *d, size_t n)
{
    size_t i = 0;
    while (i + 3 < n) {
        size_t sc = 0;
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) sc = 3;
            else if (i + 4 < n && d[i + 2] == 0 && d[i + 3] == 1) sc = 4;
        }
        if (!sc) { i++; continue; }
        size_t start = i;
        size_t j = i + sc + 1;
        while (j + 3 < n) {
            if (d[j] == 0 && d[j + 1] == 0 && (d[j + 2] == 1 || (j + 4 < n && d[j + 2] == 0 && d[j + 3] == 1)))
                break;
            j++;
        }
        size_t end = (j + 3 < n) ? j : n;
        int nt = d[start + sc] & 0x1f;
        size_t nal_sz = end - start;
        if (nt == 7 && nal_sz <= sizeof v_sps_nal) {
            memcpy(v_sps_nal, d + start, nal_sz);
            v_sps_nlen = nal_sz;
        } else if (nt == 8 && nal_sz <= sizeof v_pps_nal) {
            memcpy(v_pps_nal, d + start, nal_sz);
            v_pps_nlen = nal_sz;
        }
        i = end;
    }
}

static void read_active_dec_backend(char *out, size_t sz)
{
    out[0] = 0;
    FILE *f = fopen("/tmp/aa-active-dec", "r");
    if (!f) return;
    if (fgets(out, (int)sz, f)) {
        char *nl = strpbrk(out, "\r\n \t");
        if (nl) *nl = 0;
    }
    fclose(f);
}

static void arm_nativedec_gst_only(const char *reason)
{
    FILE *ff = fopen("/tmp/aa-nativedec-failed.tmp", "w");
    if (ff) {
        int ok = (fprintf(ff, "%s\n", reason) > 0 && fflush(ff) == 0);
        int frc = fclose(ff);
        if (ok && frc == 0) {
            rename("/tmp/aa-nativedec-failed.tmp", "/tmp/aa-nativedec-failed");
        }
    }
    lg("native decoder disabled (%s) -> falling back to legacy gst-launch ffdec_h264", reason);
}

static void write_active_res_file(int is_480)
{
    FILE *ff = fopen("/tmp/aa-active-res.tmp", "w");
    if (ff) {
        int ok = (fprintf(ff, "%s\n", is_480 ? "480p" : "720p") > 0 && fflush(ff) == 0);
        int frc = fclose(ff);
        if (ok && frc == 0) {
            rename("/tmp/aa-active-res.tmp", "/tmp/aa-active-res");
        }
    }
}

/* Empty the queue (vwr_lock held). The phone still waits for an ACK of every removed packet: their identities go
 * to acks[], to be sent by the caller AFTER unlocking. Returns how many. */
static int vwr_drain_locked(vack_t acks[VWR_SLOTS])
{
    int n = 0;
    while (vwr_cnt > 0) {
        vwr_item_t *it = &vwr_q[vwr_head];
        if (it->need_ack) acks[n++] = it->ack;
        it->need_ack = 0;
        free(it->buf);
        it->buf = NULL;
        vwr_head = (vwr_head + 1) % VWR_SLOTS;
        vwr_cnt--;
    }
    return n;
}

/* Reconcile ALL outstanding ACKs (queued + currently dequeued in-flight item) on CH_VIDEO STOP or
 * replacement START BEFORE advancing v_av_gen / session[CH_VIDEO], so zero credits are ever leaked! */
static void vwr_reconcile_acks_for_rollover(void)
{
    vack_t acks[VWR_SLOTS + 1];
    int nack = 0;
    pthread_mutex_lock(&vwr_lock);
    nack = vwr_drain_locked(acks);
    if (vwr_inflight_need) {
        acks[nack++] = vwr_inflight_ack;
        vwr_inflight_need = 0;
    }
    pthread_mutex_unlock(&vwr_lock);
    send_video_acks(acks, nack);
}

/* Nothing but an IDR is decodable from here on (vwr_lock held) */
static void vwr_await_idr_locked(void)
{
    v_wait_next_idr = 1;
    v_wait_idr_ms = mono_ms();
    v_idr_pulsed_once = 0;
    v_need_sps_replay = 1;
}

/* The one gate for every IDR request (vwr_lock held): 1 = pulse VideoFocus now. Overflow, sink failure and
 * vwr_thread's own retry all come through here, so no two pulses are ever closer than V_PULSE_COOLDOWN_MS. */
static int vwr_idr_request_due_locked(uint64_t now)
{
    if (v_wait_idr_ms == 0) v_wait_idr_ms = now;
    if (!v_idr_urgent && now - v_wait_idr_ms < (v_idr_pulsed_once ? V_PULSE_REPEAT_MS : V_PULSE_FIRST_MS)) return 0;
    if (v_last_idr_pulse_ms != 0 && now - v_last_idr_pulse_ms < V_PULSE_COOLDOWN_MS) return 0;
    v_idr_urgent = 0;
    v_idr_pulsed_once = 1;
    v_wait_idr_ms = now;
    v_last_idr_pulse_ms = now;
    return 1;
}

/* The decoder is gone (vwr_lock held): what is queued cannot be decoded any more, and a static screen sends
 * nothing new by itself, so the request for an IDR is urgent. Returns the number of ACKs owed, see drain. */
static int vwr_decoder_lost_locked(vack_t acks[VWR_SLOTS])
{
    vwr_active_pid = -1;
    vwr_gen++;
    v_drops += (unsigned long)vwr_cnt;
    v_drops_sess += (unsigned long)vwr_cnt;
    vwr_await_idr_locked();
    v_idr_urgent = 1;
    return vwr_drain_locked(acks);
}

static void vwr_flush_and_close_mode(int hide_val)
{
    vack_t acks[VWR_SLOTS];
    pthread_mutex_lock(&vwr_lock);
    int nack = vwr_drain_locked(acks);
    if (hide_val >= 0) vwr_hidden = hide_val;
    vwr_reset_req = 1;
    vwr_gen++;
    vwr_await_idr_locked();
    v_idr_urgent = 0;           /* showing AA again (or a new session) brings an IDR by itself */
    pid_t kpid = vwr_active_pid;
    pthread_cond_broadcast(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
    /* AppCamera safety: kill the decoder BEFORE any USB I/O, the ACKs below may have to wait for io_lock */
    if (kpid > 0) {
        if (kill(-kpid, SIGTERM) < 0 && errno == ESRCH) kill(kpid, SIGTERM);
    }
    send_video_acks(acks, nack);
}

static void vwr_flush_and_close(void) { vwr_flush_and_close_mode(-1); }

static void arm_mixvideo_fallback(const char *reason)
{
    FILE *ff = fopen("/tmp/aa-mixvideo-failed.tmp", "w");
    if (ff) {
        int ok = (fprintf(ff, "%s\n", reason) > 0 && fflush(ff) == 0);
        int frc = fclose(ff);
        if (ok && frc == 0) {
            rename("/tmp/aa-mixvideo-failed.tmp", "/tmp/aa-mixvideo-failed");
        }
    }
    lg("MixVideo HW decode disabled (%s) -> falling back to dh-h264dec", reason);
}

static void arm_hwdec_sw_only(const char *reason)
{
    /* Stay in 720p HD via SW ffdec_h264; NEVER auto-downgrade user to blurry 480p! */
    FILE *ff = fopen("/tmp/aa-hwdec-failed", "w");
    if (ff) { fprintf(ff, "%s\n", reason); fclose(ff); }
    lg("video HW decode disabled (%s) -> staying in 720p SW ffdec_h264", reason);
}

/* NAL types found in one packet, see h264_classify_annexb() */
typedef struct { int idr, sps, pps, vcl, nonref; } nal_info_t;
enum { VWR_QUEUED = 1, VWR_PULSE = 2, VWR_OVERFLOW = 4 };

/* Queueing decision for vwr_enqueue() (vwr_lock held). Returns VWR_* bits; evicted packets go to acks[]. */
static int vwr_enqueue_locked(const uint8_t *d, size_t dn, int add_aud, vack_t ack, const nal_info_t *ni,
                              vack_t acks[VWR_SLOTS], int *nack)
{
    static const uint8_t h264_aud[6] = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xf0 };
    int params_only = ((ni->sps || ni->pps) && !ni->vcl);
    uint64_t now = mono_ms();

    if (ni->sps || ni->pps) h264_cache_sps_pps_locked(d, dn);
    if (!running || sess_broken || vwr_hidden || (host_app && !shown)) return 0;
    if (v_wait_next_idr && !ni->idr) {
        if (params_only) return 0;              /* cached above, replayed in front of the IDR */
        v_drops++; v_drops_sess++;
        return vwr_idr_request_due_locked(now) ? VWR_PULSE : 0;
    }
    if (vwr_cnt >= VWR_SLOTS) {                 /* only a phone that ignores max_unacked=3 gets here */
        if (ni->idr) {
            /* Drain all older queued items so fresh IDR (+ cached SPS/PPS) enters cleanly */
            v_drops += (unsigned long)vwr_cnt;
            v_drops_sess += (unsigned long)vwr_cnt;
            *nack = vwr_drain_locked(acks);
            v_need_sps_replay = 1;
        } else if (params_only) {
            v_need_sps_replay = 1;
            return 0;
        } else {
            v_drops++; v_drops_sess++;
            if (ni->nonref) return 0;           /* nothing refers to it: the stream stays decodable */
            vwr_await_idr_locked();
            if (v_last_ovf_log_ms != 0 && now - v_last_ovf_log_ms < 5000ULL) return 0;
            v_last_ovf_log_ms = now;
            return VWR_OVERFLOW;
        }
    }
    int need_pre = (v_need_sps_replay || v_wait_next_idr || ni->sps || ni->pps);
    int pre_sps = (ni->idr && need_pre && !ni->sps && v_sps_nlen > 0);
    int pre_pps = (ni->idr && need_pre && !ni->pps && v_pps_nlen > 0);
    size_t pre = (pre_sps ? v_sps_nlen : 0) + (pre_pps ? v_pps_nlen : 0);
    size_t tot = pre + dn + (add_aud ? sizeof h264_aud : 0);
    uint8_t *cp = malloc(tot ? tot : 1);
    if (!cp) {
        v_drops++; v_drops_sess++;
        vwr_await_idr_locked();
        return 0;
    }
    size_t p_off = 0;
    if (pre_sps) { memcpy(cp + p_off, v_sps_nal, v_sps_nlen); p_off += v_sps_nlen; }
    if (pre_pps) { memcpy(cp + p_off, v_pps_nal, v_pps_nlen); p_off += v_pps_nlen; }
    if (dn) memcpy(cp + pre, d, dn);
    if (add_aud) memcpy(cp + pre + dn, h264_aud, sizeof h264_aud);
    vwr_item_t *it = &vwr_q[vwr_tail];
    it->buf = cp;
    it->len = tot;
    it->is_frame = add_aud;
    it->is_idr = ni->idr;
    it->gen = vwr_gen;
    it->need_ack = 1;                           /* vwr_thread owns the MediaAck from here on */
    it->ack = ack;
    vwr_tail = (vwr_tail + 1) % VWR_SLOTS;
    vwr_cnt++;
    if (ni->idr) {
        v_wait_next_idr = 0;
        v_wait_idr_ms = 0;
        v_idr_pulsed_once = 0;
        v_idr_urgent = 0;
        if ((ni->sps || pre_sps) && (ni->pps || pre_pps)) v_need_sps_replay = 0;
    }
    pthread_cond_signal(&vwr_not_empty);
    return VWR_QUEUED;
}

/* Hand one video packet to vwr_thread. NEVER waits: audio, touch and HUD share this RX thread.
 * MediaAck ownership: VWR_QUEUED means vwr_thread will ACK it once it is written; any other outcome (hidden,
 * parameter sets only, waiting for an IDR, overflow, out of memory) has already been ACKed here.
 * VWR_PULSE: the caller should call pulse_video_focus(), the cooldown has been checked. */
static int vwr_enqueue(const uint8_t *d, size_t dn, int add_aud, vack_t ack)
{
    vack_t acks[VWR_SLOTS];
    int nack = 0, res = 0;
    if (video_cmd && vwr_started_thread) {
        nal_info_t ni;
        h264_classify_annexb(d, dn, &ni.idr, &ni.sps, &ni.pps, &ni.vcl, &ni.nonref);
        pthread_mutex_lock(&vwr_lock);
        res = vwr_enqueue_locked(d, dn, add_aud, ack, &ni, acks, &nack);
        pthread_mutex_unlock(&vwr_lock);
    }
    send_video_acks(acks, nack);
    if (!(res & VWR_QUEUED)) send_video_ack_safe(ack);
    if (res & VWR_OVERFLOW) lg("video queue full (%d slots) -> waiting cleanly for next IDR", VWR_SLOTS);
    return res;
}

/* vwr_thread is finished with a packet, written or dropped: free it and return its credit unless STOP/START already did */
static void vwr_item_done(vwr_item_t *it)
{
    free(it->buf);
    it->buf = NULL;
    int do_ack = 0;
    vack_t a = { 0, 0, 0 };
    pthread_mutex_lock(&vwr_lock);
    if (vwr_inflight_need) {
        do_ack = 1;
        a = vwr_inflight_ack;
        vwr_inflight_need = 0;
    }
    pthread_mutex_unlock(&vwr_lock);
    it->need_ack = 0;
    if (do_ack) send_video_ack_safe(a);
}

static void vwr_handle_sink_failure(int *vfd_p, pid_t *vpid_p, int *broken_streak_p,
                                    unsigned long *native_ok_p, unsigned cur_gen, int werr, int err,
                                    const char *ctx_msg)
{
    int intentional = 0;
    int do_pulse = 0;
    vack_t acks[VWR_SLOTS];
    int nack = 0;
    int vfd = *vfd_p;
    pid_t vpid = *vpid_p;
    *vfd_p = -1;
    *vpid_p = -1;
    *native_ok_p = 0;
    lg("sink ch%d %s (errno=%d)", CH_VIDEO, ctx_msg, err);
    pthread_mutex_lock(&vwr_lock);
    intentional = (vwr_hidden || vwr_reset_req || !running || vwr_gen != cur_gen);
    if (!intentional) nack = vwr_decoder_lost_locked(acks);
    pthread_mutex_unlock(&vwr_lock);
    send_video_acks(acks, nack);
    if (vfd >= 0) close(vfd);
    /* On pipe break (not 3s stall), give aa-video.sh up to 200ms to finish logging and exit with its real rc (e.g. 31) */
    int sink_rc = (vpid > 0) ? reap_child_pg_rc(vpid, werr == -2 ? 0 : 200) : -1;
    if (!intentional) {
        (*broken_streak_p)++;
        char backend[32];
        read_active_dec_backend(backend, sizeof backend);
        if (strcmp(backend, "vaapi") == 0 && access("/tmp/aa-hwdec-failed", F_OK) != 0 &&
            (werr == -2 || *broken_streak_p >= 2)) {
            arm_hwdec_sw_only(werr == -2 ? "stall_3s" : "sink_broken");
            *broken_streak_p = 0;
        } else if (strcmp(backend, "mixvideo") == 0 && access("/tmp/aa-mixvideo-failed", F_OK) != 0) {
            arm_mixvideo_fallback(werr == -2 ? "stall_3s" : "sink_exit");
            *broken_streak_p = 0;
        } else if (strcmp(backend, "native") == 0 && access("/tmp/aa-nativedec-failed", F_OK) != 0) {
            if (werr != -2 && sink_rc == 31) {
                pthread_mutex_lock(&vwr_lock);
                native_rc31_cnt++;
                int nr31 = native_rc31_cnt;
                pthread_mutex_unlock(&vwr_lock);
                lg("native transient stream restart (rc=31, %d/6) -> keeping dh-h264dec active", nr31);
                if (nr31 >= 6) {
                    arm_nativedec_gst_only("native_rc31_loop");
                    *broken_streak_p = 0;
                }
            } else {
                pthread_mutex_lock(&vwr_lock);
                native_fail_cnt++;
                int nf = native_fail_cnt;
                pthread_mutex_unlock(&vwr_lock);
                if (werr == -2 || nf >= 2) {
                    arm_nativedec_gst_only(werr == -2 ? "stall_3s" : "native_broken");
                    *broken_streak_p = 0;
                }
            }
        }
        /* Ask for an IDR unless one is already queued or a pulse went out <2.5s ago. In the second case
         * v_idr_urgent stays set and vwr_thread (or the next P-frame) asks as soon as the cooldown is over. */
        pthread_mutex_lock(&vwr_lock);
        do_pulse = (v_idr_urgent && vwr_idr_request_due_locked(mono_ms()));
        pthread_mutex_unlock(&vwr_lock);
    }
    if (do_pulse) pulse_video_focus("decoder restart");
    usleep(200000);
}

static void *vwr_thread(void *arg)
{
    (void)arg;
    int vfd = -1;
    pid_t vpid = -1;
    unsigned active_gen = 0;
    int broken_streak = 0;
    unsigned long native_ok_frames = 0;
    while (running) {
        pthread_mutex_lock(&vwr_lock);
        while (vwr_cnt == 0 && !vwr_reset_req && running) {
            if (vfd >= 0 || v_idr_urgent) {     /* decoder health check / IDR request held by the cooldown */
                struct timespec ts;
                if (vwr_empty_mono) {
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                } else {
                    struct timeval tv;
                    gettimeofday(&tv, NULL);
                    ts.tv_sec = tv.tv_sec;
                    ts.tv_nsec = (long)tv.tv_usec * 1000L;
                }
                long nsec = ts.tv_nsec + 500000000L;
                ts.tv_sec += nsec / 1000000000L;
                ts.tv_nsec = nsec % 1000000000L;
                if (pthread_cond_timedwait(&vwr_not_empty, &vwr_lock, &ts) == ETIMEDOUT) {
                    break;
                }
            } else {
                pthread_cond_wait(&vwr_not_empty, &vwr_lock);
            }
        }
        if (vwr_reset_req) {
            vwr_reset_req = 0;
            vwr_active_pid = -1;
            /* vwr_flush_and_close_mode() armed "wait for an IDR" when it set the request. Do not arm it again
             * here: an IDR accepted since then is in the queue, and all its P-frames would be thrown away. */
            pthread_mutex_unlock(&vwr_lock);
            if (vfd >= 0) { close(vfd); vfd = -1; }
            if (vpid > 0) { reap_child_pg(vpid, 0); vpid = -1; }
            broken_streak = 0;
            native_ok_frames = 0;
            continue;
        }
        if (!running) { pthread_mutex_unlock(&vwr_lock); break; }
        if (vwr_cnt == 0) {
            int do_pulse = (v_idr_urgent && vwr_idr_request_due_locked(mono_ms()));
            pthread_mutex_unlock(&vwr_lock);
            if (do_pulse) pulse_video_focus("decoder restart (after cooldown)");
            if (vfd >= 0) {
                struct pollfd pfd = { vfd, POLLOUT, 0 };
                int pr = poll(&pfd, 1, 0);
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    vwr_handle_sink_failure(&vfd, &vpid, &broken_streak, &native_ok_frames, active_gen, -1, EPIPE,
                                            "idle POLLERR/HUP");
                }
            }
            continue;
        }
        vwr_item_t it = vwr_q[vwr_head];
        vwr_q[vwr_head].buf = NULL;
        vwr_q[vwr_head].need_ack = 0;
        vwr_inflight_need = it.need_ack;
        vwr_inflight_ack = it.ack;
        vwr_head = (vwr_head + 1) % VWR_SLOTS;
        vwr_cnt--;
        int drop_stale = (vwr_hidden || it.gen != vwr_gen);
        pthread_mutex_unlock(&vwr_lock);

        if (drop_stale || !video_cmd) { vwr_item_done(&it); continue; }
        if (vfd < 0) {
            pthread_mutex_lock(&vwr_lock);
            int cancel_spawn = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
            pthread_mutex_unlock(&vwr_lock);
            if (cancel_spawn) { vwr_item_done(&it); continue; }
            unlink("/tmp/aa-active-dec");
            int fd = -1;
            int pid = spawn_sink_pg(video_cmd, &fd);
            if (pid > 0 && fd >= 0) {
                int fl = fcntl(fd, F_GETFL, 0);
                if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                pthread_mutex_lock(&vwr_lock);
                int abort_new = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
                if (!abort_new) vwr_active_pid = (pid_t)pid;
                pthread_mutex_unlock(&vwr_lock);
                if (abort_new) {
                    close(fd);
                    reap_child_pg((pid_t)pid, 0);
                    vwr_item_done(&it);
                    continue;
                }
                vfd = fd; vpid = (pid_t)pid; active_gen = it.gen; native_ok_frames = 0;
                lg("sink ch%d: %s started (pid=%d, mode=%s)", CH_VIDEO, video_cmd, pid,
                   video_res_enum == 1 ? "480p-A" : "720p-B");
            } else {
                lg("sink ch%d: %s FAILED", CH_VIDEO, video_cmd);
                vack_t acks[VWR_SLOTS];
                pthread_mutex_lock(&vwr_lock);
                int nack = vwr_decoder_lost_locked(acks);
                pthread_mutex_unlock(&vwr_lock);
                vwr_item_done(&it);
                send_video_acks(acks, nack);
                usleep(250000);
                continue;
            }
        }
        uint64_t t0 = mono_ms();
        int werr = write_fd_timeout(vfd, it.buf, it.len, 3000);
        int we = errno;
        uint64_t t1 = mono_ms();
        vwr_item_done(&it);     /* the ACK goes out right after the write: this is what paces the phone */
        if (werr) {
            vwr_handle_sink_failure(&vfd, &vpid, &broken_streak, &native_ok_frames, active_gen, werr, we,
                                    werr == -2 ? "stalled >3s" : "broken");
        } else {
            broken_streak = 0;
            if (it.is_frame) {
                native_ok_frames++;
                if (native_ok_frames == 150) {
                    pthread_mutex_lock(&vwr_lock);
                    native_fail_cnt = 0;
                    native_rc31_cnt = 0;
                    pthread_mutex_unlock(&vwr_lock);
                }
                unsigned long ms = (unsigned long)(t1 >= t0 ? (t1 - t0) : 0);
                pthread_mutex_lock(&vwr_lock);
                v_wr_sum_ms += ms;
                if (ms > v_wr_max_ms) v_wr_max_ms = ms;
                v_wr_cnt++;
                pthread_mutex_unlock(&vwr_lock);
            }
        }
    }
    pthread_mutex_lock(&vwr_lock);
    vwr_active_pid = -1;
    pthread_mutex_unlock(&vwr_lock);
    if (vfd >= 0) close(vfd);
    if (vpid > 0) reap_child_pg(vpid, 0);
    return NULL;
}

static int video_mode_forced(void)
{
    if ((access("/navi/AA_INSTALL/force-480p", F_OK) == 0) ||
        (access("/rw_data/aahu/force-480p", F_OK) == 0)) return 1;
    if ((access("/navi/AA_INSTALL/force-720p", F_OK) == 0) ||
        (access("/rw_data/aahu/force-720p", F_OK) == 0)) return 2;
    return 0;
}

static void select_video_mode(void)
{
    int want_480 = (video_mode_forced() == 1);
    if (want_480) {
        disp_w = 800; disp_h = 480; dpi = 105; video_res_enum = 1;
        write_active_res_file(1);
        lg("video mode selected: 480p (force-480p override)");
    } else {
        disp_w = 1280; disp_h = 720; dpi = 180; video_res_enum = 2;
        const char *edpi = getenv("AAHU_DPI");
        if (edpi && *edpi) {
            int v = atoi(edpi);
            if (v >= 80 && v <= 320) dpi = v;
        }
        write_active_res_file(0);
        lg("video mode selected: HD 720p (1280x720@30, dpi=%d, HW->Native->SW stays 720p)", dpi);
    }
}
/* AA audio channels to declare, bits: 1 media, 2 speech (guidance), 4 system, 8 mic.
 * Default 14: everything but media, so music stays on the car's Bluetooth (A2DP). A real phone
 * (SM-F711N, AA 1.7) drops the session unless speech/system audio AND the mic are declared
 * (tried 0, 1, 6, 7, 8: rejected; 14, 15: accepted). -a = 15, -C n = custom mask. */
static int aa_audio = 14;

/* ---------- touch: evdev device -> AA touch events on the input channel ---------- */
static const char *touch_dev; static int touch_grab;
static int scr_w = 1280, scr_h = 720;          /* screen the touch device spans (video sits at 0,0) */
static volatile int input_open;
static volatile int touch_fd = -1;
/* shown: the AA picture is on screen. Touches are forwarded (and the device grabbed) only then.
 * Without -D it is always 1; with -D the X thread follows the host app's window. */
/* video_ready: the phone set up the video channel this session (focus indications may be sent).
 * dismissed: the phone asked for the native UI (AA's "exit" / return-to-car button). The AA picture
 * stays hidden until the host app leaves the front; the next time it comes to the front, AA shows again. */
static volatile int video_ready, dismissed;
static void send_video_focus(int on, int unrequested)
{
    buf_t b = { 0 };
    pb_int(&b, 1, on ? 1 : 2); pb_int(&b, 2, unrequested);    /* VideoFocusMode FOCUSED / UNFOCUSED */
    send_pb(CH_VIDEO, 0, 0x8008, &b); free(b.p);
}
static void set_shown(int on)
{
    if (shown == on) return;
    if (!on) {
        /* P0 AppCamera safety: release touch & kill decoder IMMEDIATELY BEFORE any USB focus I/O! */
        shown = 0;
        v_stats_reset = 1;
        if (touch_grab && touch_fd >= 0) ioctl(touch_fd, EVIOCGRAB, 0);
        vwr_flush_and_close_mode(1);
        if (video_ready) send_video_focus(0, 1);
    } else {
        pthread_mutex_lock(&vwr_lock);
        vwr_hidden = 0;
        vwr_await_idr_locked();
        pthread_mutex_unlock(&vwr_lock);
        shown = 1;
        v_stats_reset = 1;
        if (touch_grab && touch_fd >= 0) ioctl(touch_fd, EVIOCGRAB, 1);
        if (video_ready) send_video_focus(1, 1);
    }
    lg("AA screen %s", on ? "shown (touch grabbed)" : "hidden (touch & decoder released)");
}

static volatile int tls_ready;
static volatile int night_mode = 0;
static volatile int sensor_night_open = 0;

static void send_night_mode(int on)
{
    night_mode = on ? 1 : 0;
    if (!tls_ready || sess_broken || !sensor_night_open) return;
    buf_t e = { 0 }, d = { 0 };
    pb_int(&d, 1, night_mode);
    pb_msg(&e, 10, &d);
    send_pb(CH_SENSOR, 0, 0x8003, &e);
    lg("night mode -> %s", night_mode ? "NIGHT" : "DAY");
    free(e.p); free(d.p);
}

static void send_mtouch(int action, int action_idx, int count, const int *ids, const int *xs, const int *ys)
{
    if (count < 1 || count > 5) return;
    buf_t te = { 0 }, ev = { 0 };
    struct timeval tv; gettimeofday(&tv, NULL);
    for (int i = 0; i < count; i++) {
        buf_t loc = { 0 };
        pb_int(&loc, 1, xs[i]); pb_int(&loc, 2, ys[i]); pb_int(&loc, 3, ids[i]);
        pb_msg(&te, 1, &loc);
        free(loc.p);
    }
    pb_int(&te, 2, action_idx); pb_int(&te, 3, action);
    pb_int(&ev, 1, (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec); pb_msg(&ev, 3, &te);
    send_pb(CH_INPUT, 0, 0x8001, &ev);
    if (verbose) lg("mtouch act=%d idx=%d cnt=%d p0=%d,%d", action, action_idx, count, xs[0], ys[0]);
    free(te.p); free(ev.p);
}

static void send_key(int keycode, int down)
{
    if (!input_open || !tls_ready || sess_broken) return;
    buf_t ke = { 0 }, ks = { 0 }, ev = { 0 };
    struct timeval tv; gettimeofday(&tv, NULL);
    pb_int(&ke, 1, (uint64_t)keycode);
    pb_int(&ke, 2, down ? 1 : 0);
    pb_int(&ke, 3, 0);
    pb_int(&ke, 4, 0);
    pb_msg(&ks, 1, &ke);
    pb_int(&ev, 1, (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec);
    pb_msg(&ev, 4, &ks);
    send_pb(CH_INPUT, 0, 0x8001, &ev);
    lg("key input code=%d down=%d", keycode, down ? 1 : 0);
    free(ke.p); free(ks.p); free(ev.p);
}

static void send_rotary(int delta)
{
    if (!input_open || !tls_ready || sess_broken || !delta) return;
    buf_t re = { 0 }, rs = { 0 }, ev = { 0 };
    struct timeval tv; gettimeofday(&tv, NULL);
    pb_int(&re, 1, 65536);                         /* KEYCODE_ROTARY_CONTROLLER (0x10000) */
    pb_int(&re, 2, (uint64_t)(int64_t)delta);      /* protobuf int32 signed varint */
    pb_msg(&rs, 1, &re);
    pb_int(&ev, 1, (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec);
    pb_msg(&ev, 6, &rs);
    send_pb(CH_INPUT, 0, 0x8001, &ev);
    if (verbose) lg("rotary input delta=%d", delta);
    free(re.p); free(rs.p); free(ev.p);
}

static void send_touch(int x, int y, int action)
{
    int id = 0;
    send_mtouch(action, 0, 1, &id, &x, &y);
}
static void *touch_thread(void *arg)
{
    (void)arg;
    const char *tb = strrchr(touch_dev, '/');
    tb = tb ? tb + 1 : touch_dev;
    if (!strcmp(tb, "event1") || !strcmp(tb, "event2")) {
        lg("touch: REFUSING to open/grab DIS hardkey/jog device %s", touch_dev);
        return NULL;
    }
    int fd = open(touch_dev, O_RDONLY);
    if (fd < 0) { lg("touch: cannot open %s: %s", touch_dev, strerror(errno)); return NULL; }
    struct input_absinfo ax = { 0 }, ay = { 0 };
    ioctl(fd, EVIOCGABS(ABS_X), &ax); ioctl(fd, EVIOCGABS(ABS_Y), &ay);
    if (ax.maximum <= ax.minimum) ax.maximum = ax.minimum + 1;
    if (ay.maximum <= ay.minimum) ay.maximum = ay.minimum + 1;
    touch_fd = fd;
    if (touch_grab && shown && ioctl(fd, EVIOCGRAB, 1)) lg("touch: grab failed: %s", strerror(errno));
    lg("touch %s: x %d..%d y %d..%d -> screen %dx%d%s", touch_dev, ax.minimum, ax.maximum, ay.minimum, ay.maximum,
       scr_w, scr_h, touch_grab ? " (grab while shown)" : "");
    int rx = 0, ry = 0, down = 0, was = 0, lx = -1, ly = -1, moved = 0;
    struct input_event e;
    while (running && read(fd, &e, sizeof e) == (ssize_t)sizeof e) {
        if (e.type == EV_ABS && e.code == ABS_X) { rx = e.value; moved = 1; }
        else if (e.type == EV_ABS && e.code == ABS_Y) { ry = e.value; moved = 1; }
        else if (e.type == EV_KEY && (e.code == BTN_TOUCH || e.code == BTN_LEFT)) down = e.value != 0;
        else if (e.type == EV_SYN && e.code == SYN_REPORT) {
            int x = (int)((long long)(rx - ax.minimum) * scr_w / (ax.maximum - ax.minimum + 1));
            int y = (int)((long long)(ry - ay.minimum) * scr_h / (ay.maximum - ay.minimum + 1));
            if (!shown) down = 0;      /* hidden: the stock UI owns the touches; never leave a press open */
            if (input_open && (shown || was) && y < disp_h && x < disp_w) {
                if (down && !was) send_touch(x, y, 0);
                else if (!down && was) send_touch(x, y, 1);
                else if (down && moved && (x != lx || y != ly)) send_touch(x, y, 2);
            }
            was = down; lx = x; ly = y; moved = 0;
        }
    }
    touch_fd = -1;
    close(fd);
    return NULL;
}

/* -P FIFO: lines from dh-ui.py or desktop viewer:
 *   "<action> <x> <y>"                         legacy single-touch (0=DOWN, 1=UP, 2=MOVE)
 *   "m <act> <idx> <cnt> <id0> <x0> <y0> ..."  multi-touch (0=DOWN, 1=UP, 2=MOVE, 5=PTR_DOWN, 6=PTR_UP)
 *   "n <0|1>"                                  auto day/night sensor update (0=DAY, 1=NIGHT)
 *   "v <0..30>"                                independent AA navigation voice volume (0=mute..30=200%)
 *   "k <keycode> <0|1>"                        DIS hard key / VR button -> AA ButtonEvent
 *   "r <delta>"                                DIS rotary jog dial -> AA RelativeInputEvent */
static const char *touch_fifo;
static int scale_coord(int v, int src_max, int dst_max)
{
    if (src_max <= 0 || dst_max <= 0) return 0;
    int out = (src_max == dst_max) ? v : (int)((long long)v * dst_max / src_max);
    if (out < 0) out = 0;
    if (out >= dst_max) out = dst_max - 1;
    return out;
}
static void *fifo_thread(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
    mkfifo(touch_fifo, 0600);
    int touch_held = 0;
    for (;;) {
        FILE *f = fopen(touch_fifo, "r");          /* blocks until the viewer opens it */
        if (!f) { lg("touch fifo %s: %s", touch_fifo, strerror(errno)); return NULL; }
        lg("touch fifo %s: viewer connected", touch_fifo);
        char line[256];
        while (fgets(line, sizeof line, f)) {
            if (line[0] == 'n' && line[1] == ' ') {
                int nv = atoi(line + 2);
                send_night_mode(nv != 0);
                continue;
            }
            if (line[0] == 'v' && line[1] == ' ') {
                voice_set_vol(atoi(line + 2));
                continue;
            }
            if (line[0] == 'k' && line[1] == ' ') {
                int kc = 0, dn = 0;
                if (sscanf(line + 2, "%d %d", &kc, &dn) == 2 && kc > 0) send_key(kc, dn);
                continue;
            }
            if (line[0] == 'r' && line[1] == ' ') {
                int dl = atoi(line + 2);
                if (dl != 0) send_rotary(dl);
                continue;
            }
            if (line[0] == 'm' && line[1] == ' ') {
                int act = -1, idx = 0, cnt = 0;
                const char *sp = line + 2;
                int off = 0;
                if (sscanf(sp, "%d %d %d%n", &act, &idx, &cnt, &off) == 3 &&
                    cnt >= 1 && cnt <= 5 && idx >= 0 && idx < cnt &&
                    (act == 0 || act == 1 || act == 2 || act == 5 || act == 6)) {
                    sp += off;
                    int ids[5], xs[5], ys[5], ok = 1;
                    for (int i = 0; i < cnt; i++) {
                        int nread = 0, rx = 0, ry = 0;
                        if (sscanf(sp, "%d %d %d%n", &ids[i], &rx, &ry, &nread) != 3 ||
                            rx < 0 || ry < 0 || rx >= scr_w || ry >= scr_h) { ok = 0; break; }
                        xs[i] = scale_coord(rx, scr_w, disp_w);
                        ys[i] = scale_coord(ry, scr_h, disp_h);
                        sp += nread;
                    }
                    if (ok && input_open) {
                        if (shown) {
                            send_mtouch(act, idx, cnt, ids, xs, ys);
                            touch_held = (act != 1);
                        } else if ((act == 6 || act == 1) && touch_held) {
                            send_mtouch(act, idx, cnt, ids, xs, ys);
                            if (act == 1) touch_held = 0;
                        }
                    }
                }
                continue;
            }
            int a, x, y;
            if (sscanf(line, "%d %d %d", &a, &x, &y) == 3) {
                if (input_open && a >= 0 && a <= 2 && x >= 0 && y >= 0 && x < scr_w && y < scr_h) {
                    int sx = scale_coord(x, scr_w, disp_w);
                    int sy = scale_coord(y, scr_h, disp_h);
                    if (shown) {
                        send_touch(sx, sy, a);
                        touch_held = (a != 1);
                    } else if (a == 1 && touch_held) {
                        send_touch(sx, sy, 1);
                        touch_held = 0;
                    }
                }
            }
        }
        touch_held = 0;
        fclose(f);
    }
    return NULL;
}

/* ---------- X: show the AA picture only while the host app (DMB) is the front app ----------
 * Stock DH apps keep 1280x720 top-level windows; only the front app's window is mapped.
 * With -D AppMobileTv: while a window of that class is viewable and the video window exists,
 * map+raise the video window (WM_NAME "gst-launch-0.10"); otherwise unmap it.
 * libX11 is loaded at run time; prototypes are declared here (no X headers in the build). */
typedef unsigned long XID_;
typedef struct {
    int x, y, width, height, border_width, depth; void *visual; XID_ root; int c_class;
    int bit_gravity, win_gravity, backing_store; unsigned long backing_planes, backing_pixel;
    int save_under; XID_ colormap; int map_installed; int map_state;
    long all_event_masks, your_event_mask, do_not_propagate_mask; int override_redirect; void *screen;
} XWinAttr_;
typedef struct { char *res_name, *res_class; } XClassHint_;
static struct {
    void *(*OpenDisplay)(const char *); XID_ (*DefaultRootWindow)(void *);
    int (*QueryTree)(void *, XID_, XID_ *, XID_ *, XID_ **, unsigned *);
    int (*GetWindowAttributes)(void *, XID_, XWinAttr_ *); int (*GetClassHint)(void *, XID_, XClassHint_ *);
    int (*FetchName)(void *, XID_, char **); int (*Free)(void *);
    int (*MapRaised)(void *, XID_); int (*UnmapWindow)(void *, XID_); int (*Sync)(void *, int);
    void *(*SetErrorHandler)(int (*)(void *, void *));
} X;
static const char *host_app;          /* -D: WM_CLASS of the stock app whose screen AA takes over */
static int x_ignore_errors(void *d, void *e) { (void)d; (void)e; return 0; }   /* windows come and go */

static void *xwin_thread(void *arg)
{
    (void)arg;
    void *l = dlopen("libX11.so.6", RTLD_NOW);
    if (!l) { lg("X: no libX11 (%s), AA screen always shown", dlerror()); set_shown(1); return NULL; }
#define S(f) *(void **)&X.f = dlsym(l, "X" #f); if (!X.f) { lg("X: missing X" #f); return NULL; }
    S(OpenDisplay) S(DefaultRootWindow) S(QueryTree) S(GetWindowAttributes) S(GetClassHint)
    S(FetchName) S(Free) S(MapRaised) S(UnmapWindow) S(Sync) S(SetErrorHandler)
#undef S
    X.SetErrorHandler(x_ignore_errors);
    void *d = NULL;
    int last_host = -1;
    while (running) {
        if (!d && !(d = X.OpenDisplay(NULL))) { sleep(2); continue; }
        XID_ root = X.DefaultRootWindow(d), r, p, *kids = NULL; unsigned n = 0;
        int host_up = 0, camera_up = 0; XID_ video = 0; int video_viewable = 0, video_top = 0;
        if (X.QueryTree(d, root, &r, &p, &kids, &n)) {
            for (unsigned i = 0; i < n; i++) {        /* bottom -> top */
                XWinAttr_ a; if (!X.GetWindowAttributes(d, kids[i], &a)) continue;
                int viewable = a.map_state == 2;     /* IsViewable */
                char *name = NULL; X.FetchName(d, kids[i], &name);
                if (name && !strncmp(name, "gst-launch", 10)) { video = kids[i]; video_viewable = viewable; video_top = 1; }
                else if (viewable && a.width >= 1280 && a.height >= 720) video_top = 0;   /* a full app window above it */
                if (name) X.Free(name);
                XClassHint_ ch = { 0 };
                if (viewable && X.GetClassHint(d, kids[i], &ch)) {
                    if ((ch.res_class && !strcmp(ch.res_class, host_app)) || (ch.res_name && !strcmp(ch.res_name, host_app))) host_up = 1;
                    if ((ch.res_class && !strcmp(ch.res_class, "AppCamera")) || (ch.res_name && !strcmp(ch.res_name, "AppCamera"))) camera_up = 1;
                    if (ch.res_name) X.Free(ch.res_name);
                    if (ch.res_class) X.Free(ch.res_class);
                }
            }
            if (kids) X.Free(kids);
        }
        if (host_up != last_host) { lg("X: %s %s", host_app, host_up ? "is the front app" : "left the front"); last_host = host_up; }
        if (!host_up && dismissed) { dismissed = 0; lg("X: AA comes back next time %s is opened", host_app); }
        int want = host_up && !dismissed && !camera_up;
        if (video) {
            if (want && (!video_viewable || !video_top)) X.MapRaised(d, video);
            if (!want && video_viewable) X.UnmapWindow(d, video);
            X.Sync(d, 0);
        }
        set_shown(want && video);
        usleep(300000);
    }
    return NULL;
}

/* keep-alive: ping the phone; a session with no answers for rx_idle_limit seconds is dropped */
static void *ping_thread(void *arg)
{
    (void)arg;
    while (running) {
        sleep(5);
        if (!tls_ready || sess_broken) continue;
        buf_t b = { 0 }; struct timeval tv; gettimeofday(&tv, NULL);
        pb_int(&b, 1, (uint64_t)tv.tv_sec * 1000000 + tv.tv_usec);
        send_msg(0, 0, 0, 0x0b, b.p, b.n);
        free(b.p);
    }
    return NULL;
}

/* -I: on-demand vehicle microphone capture (16 kHz mono S16LE raw PCM on stdout).
 * Spawned ONLY when phone sends gal.MicrophoneRequest (0x8005 open=1) for Gemini/Assistant,
 * and process-group killed immediately on open=0 or teardown so ALSA capture stays free for BT calls. */
static pthread_mutex_t mic_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int mic_want;
static volatile int mic_go;
static int mic_running;
static pthread_t mic_th;
static int mic_pipe_fd = -1;
static pid_t mic_child_pid = -1;
static int mic_sess_id;
static volatile unsigned long mic_acks;

static void kill_mic_pg(pid_t pid, int sig)
{
    if (pid > 0 && kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

static void mic_diag_log(const char *fmt, ...)
{
    static const char *mp = "/rw_data/aahu/mic-diag.log";
    struct stat st;
    if (stat(mp, &st) == 0 && st.st_size > 65536) {
        /* Trim to last 32KB in-place instead of wiping history */
        FILE *rf = fopen(mp, "rb");
        if (rf) {
            char *tb = malloc(32768);
            if (tb) {
                fseek(rf, -32768L, SEEK_END);
                size_t rn = fread(tb, 1, 32768, rf);
                fclose(rf);
                size_t skip = 0;
                while (skip < rn && tb[skip] != '\n') skip++;
                if (skip < rn) skip++;
                FILE *wf = fopen(mp, "wb");
                if (wf) { fwrite(tb + skip, 1, rn - skip, wf); fclose(wf); }
                free(tb);
            } else fclose(rf);
        }
    }
    FILE *f = fopen(mp, "a");
    if (!f) return;
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(f, "[%ld.%03ld] ", (long)tv.tv_sec, (long)(tv.tv_usec / 1000));
    va_list ap; va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fclose(f);
}

static void *mic_worker(void *arg)
{
    (void)arg;
    /* 1024 B = 32 ms @ 16 kHz mono S16LE (halves voice start latency vs 64 ms) */
    uint8_t pkt[8 + 1024];
    unsigned long frames = 0;
    int max_peak = 0;
    size_t have = 0;
    int eof_err = 0;
    int exit_st = -1;
    struct timeval tv_start; gettimeofday(&tv_start, NULL);
    long first_pcm_ms = -1;
    for (;;) {
        if (!mic_want || !tls_ready || sess_broken || !running) break;
        int fd = mic_pipe_fd;
        if (fd < 0) break;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr < 0) {
            if (errno == EINTR) continue;
            eof_err = errno;
            break;
        }
        if (pr == 0) continue;
        if (pfd.revents & (POLLIN | POLLHUP)) {
            ssize_t r = read(fd, pkt + 8 + have, 1024 - have);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) { if (r < 0) eof_err = errno; break; }
            if (first_pcm_ms < 0) {
                struct timeval tv_f; gettimeofday(&tv_f, NULL);
                first_pcm_ms = (tv_f.tv_sec - tv_start.tv_sec) * 1000L + (tv_f.tv_usec - tv_start.tv_usec) / 1000L;
            }
            have += (size_t)r;
            if (have >= 1024) {
                for (size_t i = 0; i + 1 < have; i += 2) {
                    int16_t s = (int16_t)((uint16_t)pkt[8 + i] | ((uint16_t)pkt[8 + i + 1] << 8));
                    int a = s < 0 ? -((int)s) : (int)s;
                    if (a > max_peak) max_peak = a;
                }
                if (mic_go && mic_want && tls_ready && !sess_broken) {
                    struct timeval tv; gettimeofday(&tv, NULL);
                    uint64_t ts = (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)tv.tv_usec;
                    for (int i = 7; i >= 0; i--) { pkt[i] = (uint8_t)(ts & 0xff); ts >>= 8; }
                    send_msg(CH_MIC, 1, 0, 0x0000, pkt, 8 + have);
                    frames++;
                }
                have = 0;
            }
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) break;
    }
    pthread_mutex_lock(&mic_lock);
    int fd = mic_pipe_fd; mic_pipe_fd = -1;
    pid_t pid = mic_child_pid; mic_child_pid = -1;
    pthread_mutex_unlock(&mic_lock);
    if (fd >= 0) close(fd);
    if (pid > 0) {
        kill_mic_pg(pid, SIGTERM);
        int st = 0, reaped = 0;
        for (int i = 0; i < 10; i++) {
            if (waitpid(pid, &st, WNOHANG) == pid) { reaped = 1; exit_st = st; break; }
            usleep(20000);
        }
        if (!reaped) {
            kill_mic_pg(pid, SIGKILL);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            exit_st = st;
        }
        /* Always sweep the process group even after leader reap so descendant arecord/awk never linger */
        kill(-pid, SIGTERM);
        usleep(20000);
        kill(-pid, SIGKILL);
    }
    int rc_code = (exit_st >= 0 && WIFEXITED(exit_st)) ? WEXITSTATUS(exit_st) : -1;
    int rc_sig  = (exit_st >= 0 && WIFSIGNALED(exit_st)) ? WTERMSIG(exit_st) : 0;
    lg("mic worker stopped (first_ms=%ld frames=%lu acks=%lu peak=%d err=%d rc=%d sig=%d)",
       first_pcm_ms, frames, mic_acks, max_peak, eof_err, rc_code, rc_sig);
    mic_diag_log("stop first_ms=%ld frames=%lu acks=%lu peak=%d err=%d rc=%d sig=%d",
       first_pcm_ms, frames, mic_acks, max_peak, eof_err, rc_code, rc_sig);
    return NULL;
}

static void mic_stop(void)
{
    pthread_mutex_lock(&mic_lock);
    mic_want = 0;
    mic_go = 0;
    kill_mic_pg(mic_child_pid, SIGTERM);
    int was_running = mic_running;
    pthread_t th = mic_th;
    mic_running = 0;
    pthread_mutex_unlock(&mic_lock);
    if (was_running) pthread_join(th, NULL);
}

static int mic_start(void)
{
    mic_stop();
    if (!mic_cmd) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) { lg("mic pipe failed"); return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); lg("mic fork failed"); return -1; }
    if (pid == 0) {
        if (setsid() < 0) setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() == 1) _exit(0);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, 0); if (dn > 2) close(dn); }
        dup2(pfd[1], 1);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl("/bin/sh", "sh", "-c", mic_cmd, (char *)NULL);
        _exit(127);
    }
    close(pfd[1]);
    pthread_mutex_lock(&mic_lock);
    mic_pipe_fd = pfd[0];
    mic_child_pid = pid;
    mic_acks = 0;
    mic_go = 0;
    mic_want = 1;
    mic_sess_id = (mic_sess_id <= 0 || mic_sess_id >= 0x7fffffff) ? 1 : (mic_sess_id + 1);
    int sid = mic_sess_id;
    if (pthread_create(&mic_th, NULL, mic_worker, NULL) != 0) {
        mic_want = 0;
        mic_pipe_fd = -1;
        mic_child_pid = -1;
        pthread_mutex_unlock(&mic_lock);
        close(pfd[0]);
        kill_mic_pg(pid, SIGKILL);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        lg("mic thread create failed");
        return -1;
    }
    mic_running = 1;
    pthread_mutex_unlock(&mic_lock);
    return sid;
}

static int open_sink(int ch)
{
    if (sink_fd[ch] >= 0) return sink_fd[ch];
    const char *cmd = ch == CH_VIDEO ? video_cmd : audio_cmd[ch];
    if (!cmd) return -1;
    int fd = -1;
    int pid = spawn_sink_pg(cmd, &fd);
    if (pid > 0 && fd >= 0) {
        sink_fd[ch] = fd;
        sink_pid[ch] = (pid_t)pid;
        lg("sink ch%d: %s started (pid=%d)", ch, cmd, pid);
    } else {
        lg("sink ch%d: %s FAILED", ch, cmd);
    }
    return sink_fd[ch];
}

static void add_audio_channel(buf_t *sd, int ch, int atype, int rate, int chans)
{
    buf_t c = { 0 }, av = { 0 }, ac = { 0 };
    pb_int(&ac, 1, rate); pb_int(&ac, 2, 16); pb_int(&ac, 3, chans);
    pb_int(&av, 1, 1); pb_int(&av, 2, atype); pb_msg(&av, 3, &ac);
    pb_int(&c, 1, ch); pb_msg(&c, 3, &av);
    pb_msg(sd, 1, &c);
    free(c.p); free(av.p); free(ac.p);
}
static void send_service_discovery(void)
{
    select_video_mode();
    buf_t sd = { 0 }, c = { 0 }, s = { 0 }, x = { 0 }, y = { 0 };
    /* input: touch screen + DIS hard keys + voice assist + rotary jog controller */
    static const int keys[] = { 3 /*HOME*/, 4 /*BACK*/, 19, 20, 21, 22, 23 /*DPAD*/, 84 /*SEARCH*/, 85, 87, 88, 126, 127, 231 /*VOICE_ASSIST*/, 65536 /*ROTARY*/ };
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) pb_int(&x, 1, keys[i]);
    pb_int(&y, 1, disp_w); pb_int(&y, 2, disp_h); pb_msg(&x, 2, &y);
    pb_int(&c, 1, CH_INPUT); pb_msg(&c, 4, &x); pb_msg(&sd, 1, &c);
    /* sensors: driving status + night mode (both required by phones) */
    pb_int(&y, 1, 13); pb_msg(&s, 1, &y);
    pb_int(&y, 1, 10); pb_msg(&s, 1, &y);
    pb_int(&c, 1, CH_SENSOR); pb_msg(&c, 2, &s); pb_msg(&sd, 1, &c);
    /* video: Mode B = 1280x720@30 (enum 2), Mode A = 800x480@30 (enum 1); fps enum 2 = VIDEO_FPS_30 */
    pb_int(&y, 1, video_res_enum); pb_int(&y, 2, 2); pb_int(&y, 3, 0); pb_int(&y, 4, 0); pb_int(&y, 5, dpi);
    pb_int(&x, 1, 3); pb_int(&x, 5, 1); pb_msg(&x, 4, &y);
    pb_int(&c, 1, CH_VIDEO); pb_msg(&c, 3, &x); pb_msg(&sd, 1, &c);
    int nch = 3;
    if (aa_audio) {
        /* audio over AA; mask bits (-C): 1 media, 2 speech, 4 system, 8 mic. -a = all.
         * A real phone (SM-F711N, AA protocol 1.7) drops the session when no audio channel is declared. */
        if (aa_audio & 1) { add_audio_channel(&sd, CH_MEDIA, 3, 48000, 2); nch++; }
        if (aa_audio & 2) { add_audio_channel(&sd, CH_SPEECH, 1, 16000, 1); nch++; }
        if (aa_audio & 4) { add_audio_channel(&sd, CH_SYSTEM, 2, 16000, 1); nch++; }
        if (aa_audio & 8) {     /* microphone */
            pb_int(&y, 1, 16000); pb_int(&y, 2, 16); pb_int(&y, 3, 1);
            pb_int(&x, 1, 1); pb_msg(&x, 2, &y);
            pb_int(&c, 1, CH_MIC); pb_msg(&c, 5, &x); pb_msg(&sd, 1, &c);
            nch++;
        }
    }
    if (hud_cmd) {              /* NavigationStatusService: ch 8, min_interval=500ms, type=ENUM(2) */
        pb_int(&x, 1, 500); pb_int(&x, 2, 2);
        pb_int(&c, 1, CH_NAV); pb_msg(&c, 8, &x); pb_msg(&sd, 1, &c);
        nch++;
        /* MediaPlaybackStatusService: ch 9, field 9 (empty message) for cluster media title/time */
        pb_int(&c, 1, CH_MSTAT); pb_bytes(&c, 9, "", 0); pb_msg(&sd, 1, &c);
        nch++;
    }

    pb_str(&sd, 2, "DH");               /* head_unit_name */
    pb_str(&sd, 3, "Genesis");          /* car_model */
    pb_str(&sd, 4, "2015");             /* car_year */
    pb_str(&sd, 5, "0000");             /* car_serial */
    pb_int(&sd, 6, 1);                  /* left hand drive */
    pb_str(&sd, 7, "LGE");              /* headunit_manufacturer */
    pb_str(&sd, 8, "DH 9.2");           /* headunit_model */
    pb_str(&sd, 9, "1");                /* sw_build */
    pb_str(&sd, 10, "1.0");             /* sw_version */
    pb_int(&sd, 11, 0); pb_int(&sd, 12, 0);
    send_pb(CH_CONTROL, 0, 6, &sd);
    lg("service discovery response sent (%d channels, audio mask %d, media %s)", nch, aa_audio,
       aa_audio & 1 ? "over AA" : "over Bluetooth");
    free(sd.p); free(c.p); free(s.p); free(x.p); free(y.p);
}

static void handle_control(uint16_t id, const uint8_t *p, size_t n, int enc)
{
    buf_t b = { 0 }; uint64_t v;
    switch (id) {
    case 2: {   /* version response */
        int maj = n >= 2 ? p[0] << 8 | p[1] : 0, min = n >= 4 ? p[2] << 8 | p[3] : 0, st = n >= 6 ? p[4] << 8 | p[5] : -1;
        lg("version response %d.%d status %d", maj, min, st);
        if (st != 0) sess_fail("version mismatch");
        mbedtls_ssl_handshake(&ssl);                     /* produces ClientHello */
        send_msg(CH_CONTROL, 0, 0, 3, tls_out.p, tls_out.n); tls_out.n = 0;
        break;
    }
    case 3: {   /* TLS handshake data */
        b_put(&tls_in, p, n);
        int r = mbedtls_ssl_handshake(&ssl);
        if (tls_out.n) { send_msg(CH_CONTROL, 0, 0, 3, tls_out.p, tls_out.n); tls_out.n = 0; }
        if (r == 0) {
            tls_up = 1; tls_ready = 1;
            lg("TLS up: %s %s", mbedtls_ssl_get_version(&ssl), mbedtls_ssl_get_ciphersuite(&ssl));
            pb_int(&b, 1, 0); send_msg(CH_CONTROL, 0, 0, 4, b.p, b.n);   /* auth complete OK (plain) */
        } else if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            char e[128]; mbedtls_strerror(r, e, sizeof e); lg("handshake: %s", e); sess_fail("tls handshake");
        }
        break;
    }
    case 5: {   /* service discovery request */
        size_t l; const uint8_t *s = pb_sub(p, n, 4, &l);
        size_t l2; const uint8_t *s2 = pb_sub(p, n, 5, &l2);
        lg("service discovery request from '%.*s' '%.*s'", s ? (int)l : 0, s ? (const char *)s : "", s2 ? (int)l2 : 0, s2 ? (const char *)s2 : "");
        send_service_discovery();
        break;
    }
    case 0x0b:  /* ping request -> response with same timestamp */
        pb_int(&b, 1, pb_get(p, n, 1, &v) ? v : 0); send_msg(CH_CONTROL, enc, 0, 0x0c, b.p, b.n); break;
    case 0x0c: break;
    case 0x0d:  /* navigation focus request */
        pb_int(&b, 1, 2); send_pb(CH_CONTROL, 0, 0x0e, &b); lg("navigation focus granted"); break;
    case 0x0f:  /* shutdown request */
        send_pb(CH_CONTROL, 0, 0x10, &b); lg("phone asked to shut down"); sess_done = 1; break;
    case 0x12: { /* audio focus request */
        uint64_t t = 0; pb_get(p, n, 1, &t);
        int st = t == 4 ? 3 /*LOSS*/ : t == 2 ? 2 /*GAIN_TRANSIENT*/ : 1 /*GAIN*/;
        pb_int(&b, 1, st); send_pb(CH_CONTROL, 0, 0x13, &b);
        lg("audio focus request %d -> %d", (int)t, st);
        if ((t == 3 || t == 2) && (aa_audio & 6)) {
            /* Pre-warm aplay 150-380ms BEFORE av channel 5 start arrives so first syllable starts seamlessly! */
            pthread_mutex_lock(&voice_lock);
            voice_prewarm_until_ms = mono_ms() + 1500ULL;
            pthread_mutex_unlock(&voice_lock);
        }
        break;
    }
    case 0x11: lg("voice session request"); break;
    default: lg("control: unhandled id %04x len %zu", id, n);
    }
    free(b.p);
}

static void handle_channel(int ch, int ctl, uint16_t id, const uint8_t *p, size_t n)
{
    buf_t b = { 0 }; uint64_t v;
    if (ctl && id == 7) {       /* channel open request */
        pb_int(&b, 1, 0); send_pb(ch, 1, 8, &b);
        lg("channel %d opened", ch);
        if (ch == CH_INPUT) input_open = 1;
        free(b.p); return;
    }
    if (ch == CH_SENSOR && id == 0x8001) {
        uint64_t t = 0; pb_get(p, n, 1, &t);
        pb_int(&b, 1, 0); send_pb(ch, 0, 0x8002, &b);
        buf_t e = { 0 }, d = { 0 };
        if (t == 13) { pb_int(&d, 1, 0); pb_msg(&e, 13, &d); }            /* driving status: unrestricted */
        if (t == 10) { sensor_night_open = 1; pb_int(&d, 1, night_mode); pb_msg(&e, 10, &d); }
        if (e.n) send_pb(ch, 0, 0x8003, &e);
        lg("sensor %d started (night=%d)", (int)t, night_mode);
        free(e.p); free(d.p); free(b.p); return;
    }
    if (ch == CH_INPUT && id == 0x8002) {   /* binding request */
        pb_int(&b, 1, 0); send_pb(ch, 0, 0x8003, &b); lg("input binding ok"); free(b.p); return;
    }
    if (ch >= CH_VIDEO && ch <= CH_SYSTEM) {
        switch (id) {
        case 0x8000:            /* setup request: 3 video credits to eliminate stop-and-wait stalls, 1 for audio */
            pb_int(&b, 1, 2); pb_int(&b, 2, ch == CH_VIDEO ? 3 : 1); pb_int(&b, 3, 0); send_pb(ch, 0, 0x8003, &b);
            if (ch == CH_VIDEO) { video_ready = 1; send_video_focus(shown, 0); }
            lg("av channel %d setup (max_unacked=%d)", ch, ch == CH_VIDEO ? 3 : 1);
            break;
        case 0x8001:            /* start */
            if (ch == CH_VIDEO) vwr_reconcile_acks_for_rollover();
            pthread_mutex_lock(&io_lock);           /* vwr_thread compares it in send_video_ack_safe() */
            session[ch] = pb_get(p, n, 1, &v) ? (int)v : 0;
            if (ch == CH_VIDEO) v_av_gen++;
            pthread_mutex_unlock(&io_lock);
            lg("av channel %d start session %d", ch, session[ch]);
            if (ch == CH_VIDEO) {
                v_stats_reset = 1;
            } else if (ch == CH_SPEECH || ch == CH_SYSTEM) {
                voice_on_start(ch);
            }
            break;
        case 0x8002:
            lg("av channel %d stop", ch);
            if (ch == CH_VIDEO) {
                vwr_reconcile_acks_for_rollover();
                pthread_mutex_lock(&io_lock);
                v_av_gen++;
                pthread_mutex_unlock(&io_lock);
            } else if (ch == CH_SPEECH || ch == CH_SYSTEM) {
                voice_on_stop(ch);
            }
            break;
        case 0x8007: {          /* video focus request from phone */
            uint64_t m = 0; pb_get(p, n, 2, &m);
            if (m == 2 && host_app && !dismissed) {   /* UNFOCUSED: user pressed AA's exit -> stock screen */
                dismissed = 1; lg("phone asked for the native screen: AA hidden until %s is reopened", host_app);
            }
            lg("video focus request mode %d", (int)m);
            /* answer with what is (or is about to be) on screen; the X thread applies it within 0.3 s */
            send_video_focus(host_app ? (shown && !dismissed) : 1, 0);
            break;
        }
        case 0x0000: case 0x0001: {   /* media (0 = with 8-byte timestamp) */
            /* v_rx = frames received, v_frames / v_bytes = those that really went to the decoder */
            static unsigned long v_rx, v_frames, v_bytes, v_gap_sum_ms;
            static uint64_t v_last_rx_ms, v_win_ms;
            const uint8_t *d = p; size_t dn = n;
            if (id == 0 && dn >= 8) { d += 8; dn -= 8; }
            if (ch == CH_VIDEO) {
                if (v_stats_reset) {
                    v_stats_reset = 0;
                    v_rx = v_frames = v_bytes = v_gap_sum_ms = 0;
                    v_last_rx_ms = v_win_ms = 0;
                    pthread_mutex_lock(&vwr_lock);
                    v_wr_sum_ms = v_wr_max_ms = v_wr_cnt = 0;  /* NOT v_drops: no drop may go unreported */
                    pthread_mutex_unlock(&vwr_lock);
                }
                if (id == 0) {
                    uint64_t t0_ms = mono_ms();
                    if (v_last_rx_ms && t0_ms >= v_last_rx_ms) {
                        uint64_t g = t0_ms - v_last_rx_ms;
                        if (g < 2000) v_gap_sum_ms += (unsigned long)g;
                    }
                }
                /* P0 AppCamera safety: pass hidden frames through vwr_enqueue ONLY so SPS/PPS stay cached;
                 * vwr_enqueue returns immediately without queueing or pulsing while hidden.
                 * No MediaAck here: vwr_enqueue() and vwr_thread send exactly one per packet. */
                pthread_mutex_lock(&io_lock);
                vack_t cur_ack = { session[ch], v_transport_gen, v_av_gen };
                pthread_mutex_unlock(&io_lock);
                int vr = vwr_enqueue(d, dn, id == 0, cur_ack);
                if (vr & VWR_PULSE) pulse_video_focus("still no IDR in the stream");
                if (id == 0) {
                    uint64_t t1_ms = mono_ms();
                    v_last_rx_ms = t1_ms;
                    if (!v_win_ms) v_win_ms = t1_ms;
                    v_rx++;
                    if (vr & VWR_QUEUED) { v_frames++; v_bytes += (unsigned long)dn; }
                    uint64_t dt_ms = t1_ms >= v_win_ms ? (t1_ms - v_win_ms) : 0;
                    if (dt_ms >= 5000) {
                        double fps = (double)v_frames * 1000.0 / (double)dt_ms;
                        double kbps = (double)v_bytes * 8.0 / (double)dt_ms;
                        unsigned long avg_gap = v_rx ? (v_gap_sum_ms / v_rx) : 0;
                        pthread_mutex_lock(&vwr_lock);
                        unsigned long avg_wr = v_wr_cnt ? (v_wr_sum_ms / v_wr_cnt) : 0;
                        unsigned long max_wr = v_wr_max_ms;
                        unsigned long drops = v_drops, drops_sess = v_drops_sess;
                        int qlen = vwr_cnt;
                        v_wr_sum_ms = v_wr_max_ms = v_wr_cnt = v_drops = 0;
                        pthread_mutex_unlock(&vwr_lock);
                        lg("video stats: mode=%s fps=%.1f frames=%lu rx=%lu kbps=%.0f wr=%lu/%lums gap=%lums q=%d "
                           "drops=%lu (session %lu)", video_res_enum == 1 ? "480p-A" : "720p-B", fps, v_frames, v_rx,
                           kbps, avg_wr, max_wr, avg_gap, qlen, drops, drops_sess);
                        v_win_ms = t1_ms; v_rx = 0; v_frames = 0; v_bytes = 0; v_gap_sum_ms = 0;
                    }
                }
            } else if (ch == CH_SPEECH || ch == CH_SYSTEM) {
                voice_on_pcm(ch, d, dn);
                pb_int(&b, 1, session[ch]); pb_int(&b, 2, 1); send_pb(ch, 0, 0x8004, &b);
            } else {
                int sfd = open_sink(ch);
                if (sfd >= 0 && write_fd_all(sfd, d, dn)) {
                    lg("sink ch%d broken (errno=%d)", ch, errno);
                    close_sink_sync(ch, 0);
                }
                pb_int(&b, 1, session[ch]); pb_int(&b, 2, 1); send_pb(ch, 0, 0x8004, &b);
            }
            break;
        }
        default: lg("av ch%d: unhandled id %04x len %zu", ch, id, n);
        }
        free(b.p); return;
    }
    if (ch == CH_MIC) {
        if (id == 0x8000) {     /* AVChannelSetupRequest (if phone sends setup on CH_MIC) */
            pb_int(&b, 1, 2); pb_int(&b, 2, 1); pb_int(&b, 3, 0);
            send_pb(ch, 0, 0x8003, &b);
            lg("mic channel setup ok");
        } else if (id == 0x8005) {     /* gal.MicrophoneRequest (AVInputOpenRequest) */
            uint64_t open_req = 0; pb_get(p, n, 1, &open_req);
            if (open_req) {
                if (mic_cmd) {
                    int sid = mic_start();
                    if (sid > 0) {
                        /* Send 0x8006 OK before releasing mic_go so PCM never races ahead of 0x8006 */
                        pb_int(&b, 1, 0); pb_int(&b, 2, (uint64_t)sid);
                        send_pb(ch, 0, 0x8006, &b);
                        mic_go = 1;
                        lg("mic open (session %d, streaming via %s)", sid, mic_cmd);
                        mic_diag_log("open sid=%d cmd=%s", sid, mic_cmd);
                    } else {
                        pb_int(&b, 1, 1); pb_int(&b, 2, 0);
                        send_pb(ch, 0, 0x8006, &b);
                        lg("mic open FAILED (%s)", mic_cmd);
                        mic_diag_log("open_failed cmd=%s", mic_cmd);
                    }
                } else {
                    pb_int(&b, 1, 1); pb_int(&b, 2, 0);
                    send_pb(ch, 0, 0x8006, &b);
                    lg("mic open rejected (no mic source configured)");
                    mic_diag_log("open_rejected no_cmd");
                }
            } else {
                mic_stop();
                pb_int(&b, 1, 0); pb_int(&b, 2, 0);
                send_pb(ch, 0, 0x8006, &b);
                lg("mic close requested by phone");
                mic_diag_log("close_req");
            }
        } else if (id == 0x8004) {
            /* AVMediaAckIndication from phone for our uplink mic PCM frames */
            mic_acks++;
        } else lg("mic: unhandled id %04x", id);
        free(b.p); return;
    }
    if (ch == CH_NAV) {
        char h1[256], h2[256], h3[256];
        if (id == 0x8003) {     /* gal.NavigationStatus */
            uint64_t st = 0; pb_get(p, n, 1, &st);
            hud_send("status %llu\n", (unsigned long long)st);
        } else if (id == 0x8004) { /* legacy gal.NavigationNextTurnEvent */
            size_t rl = 0; const uint8_t *rp = pb_sub(p, n, 1, &rl);
            uint64_t side = 0, ev = 0, num = 0, ang = 0;
            pb_get(p, n, 2, &side); pb_get(p, n, 3, &ev);
            pb_get(p, n, 5, &num);  pb_get(p, n, 6, &ang);
            hex_enc(rp, rl, h1, sizeof h1);
            hud_send("lturn %llu %llu %llu %llu %s\n",
                (unsigned long long)ev, (unsigned long long)side,
                (unsigned long long)num, (unsigned long long)ang, h1);
        } else if (id == 0x8005) { /* legacy gal.NavigationNextTurnDistanceEvent */
            uint64_t m = 0, sec = 0, de3 = 0, unit = 0;
            pb_get(p, n, 1, &m); pb_get(p, n, 2, &sec);
            pb_get(p, n, 3, &de3); pb_get(p, n, 4, &unit);
            hud_send("ldist %llu %llu %llu %llu\n",
                (unsigned long long)m, (unsigned long long)sec,
                (unsigned long long)de3, (unsigned long long)unit);
        } else if (id == 0x8006) { /* modern gal.NavigationState */
            uint64_t mtype = 0, exnum = 0, exang = 0;
            const uint8_t *road = NULL, *cue = NULL, *dest = NULL;
            size_t rl = 0, cl = 0, dl = 0;
            size_t sl = 0; const uint8_t *step = pb_sub(p, n, 1, &sl);
            if (step) {
                size_t ml = 0; const uint8_t *man = pb_sub(step, sl, 1, &ml);
                if (man) {
                    pb_get(man, ml, 1, &mtype);
                    pb_get(man, ml, 2, &exnum);
                    pb_get(man, ml, 3, &exang);
                }
                size_t rml = 0; const uint8_t *rm = pb_sub(step, sl, 2, &rml);
                if (rm) road = pb_sub(rm, rml, 1, &rl);
                size_t cml = 0; const uint8_t *cm = pb_sub(step, sl, 4, &cml);
                if (cm) cue = pb_sub(cm, cml, 1, &cl);
            }
            size_t dml = 0; const uint8_t *dm = pb_sub(p, n, 2, &dml);
            if (dm) dest = pb_sub(dm, dml, 1, &dl);
            if (step) {
                hex_enc(road, rl, h1, sizeof h1);
                hex_enc(cue,  cl, h2, sizeof h2);
                hex_enc(dest, dl, h3, sizeof h3);
                hud_send("mturn %llu %llu %llu %s %s %s\n",
                    (unsigned long long)mtype, (unsigned long long)exnum,
                    (unsigned long long)exang, h1, h2, h3);
            }
        } else if (id == 0x8007) { /* modern gal.NavigationCurrentPosition */
            uint64_t meters = 0, step_sec = 0, dest_m = 0, dest_sec = 0, unit = 0;
            const uint8_t *cur_road = NULL, *eta = NULL;
            size_t crl = 0, el = 0;
            size_t sdl = 0; const uint8_t *sdm = pb_sub(p, n, 1, &sdl);
            int has_meters = 0;
            if (sdm) {
                size_t dl2 = 0; const uint8_t *dm2 = pb_sub(sdm, sdl, 1, &dl2);
                if (dm2) { has_meters = pb_get(dm2, dl2, 1, &meters); pb_get(dm2, dl2, 3, &unit); }
                pb_get(sdm, sdl, 2, &step_sec);
            }
            size_t ddl = 0; const uint8_t *ddm = pb_sub(p, n, 2, &ddl);
            int has_dest_m = 0, has_dest_sec = 0;
            if (ddm) {
                size_t dl3 = 0; const uint8_t *dm3 = pb_sub(ddm, ddl, 1, &dl3);
                if (dm3) has_dest_m = pb_get(dm3, dl3, 1, &dest_m);
                eta = pb_sub(ddm, ddl, 2, &el);
                has_dest_sec = pb_get(ddm, ddl, 3, &dest_sec);
            }
            size_t crl2 = 0; const uint8_t *crm = pb_sub(p, n, 3, &crl2);
            if (crm) cur_road = pb_sub(crm, crl2, 1, &crl);
            if (sdm && has_meters) {
                hex_enc(cur_road, crl, h1, sizeof h1);
                hex_enc(eta, el, h2, sizeof h2);
                hud_send("mdist %llu %llu %lld %lld %llu %s %s\n",
                    (unsigned long long)meters, (unsigned long long)step_sec,
                    has_dest_m ? (long long)dest_m : -1LL,
                    has_dest_sec ? (long long)dest_sec : -1LL,
                    (unsigned long long)unit, h1, h2);
            }
        } else {
            lg("nav: unhandled id %04x len %zu", id, n);
        }
        free(b.p); return;
    }
    if (ch == CH_MSTAT) {
        char h1[256], h2[256], h3[256];
        if (id == 0x8001) {     /* gal.MediaPlaybackStatus */
            uint64_t st = 0, psec = 0;
            int has_st = pb_get(p, n, 1, &st);
            int has_ps = pb_get(p, n, 3, &psec);
            size_t sl = 0; const uint8_t *sp = pb_sub(p, n, 2, &sl);
            if (has_st || has_ps || sl) {
                hex_enc(sp, sl, h1, sizeof h1);
                hud_send("mstat %d %lld %s\n",
                    has_st ? (int)st : -1,
                    has_ps ? (long long)psec : -1LL,
                    h1);
            }
        } else if (id == 0x8003) { /* gal.MediaPlaybackMetadata */
            size_t sl = 0, al = 0, pl = 0;
            const uint8_t *sp = pb_sub(p, n, 1, &sl);
            const uint8_t *ap = pb_sub(p, n, 2, &al);
            const uint8_t *pp = pb_sub(p, n, 5, &pl);
            uint64_t dur = 0;
            int has_dur = pb_get(p, n, 6, &dur);
            hex_enc(sp, sl, h1, sizeof h1);
            hex_enc(ap, al, h2, sizeof h2);
            hex_enc(pp, pl, h3, sizeof h3);
            hud_send("mmeta %s %s %s %lld\n", h1, h2, h3, has_dur ? (long long)dur : -1LL);
        } else {
            lg("mstat: unhandled id %04x len %zu", id, n);
        }
        free(b.p); return;
    }
    lg("ch%d: unhandled id %04x len %zu%s", ch, id, n, ctl ? " ctl" : "");
    free(b.p);
}

/* ---------- receive loop ---------- */
static buf_t asm_[256]; static size_t asm_total[256];

static void dispatch(int ch, int flags, uint8_t *p, size_t n)
{
    if (n < 2) return;
    uint16_t id = p[0] << 8 | p[1];
    if (verbose > 1) lg("<- ch%d id %04x len %zu%s", ch, id, n - 2, flags & F_ENC ? " enc" : "");
    if (ch == CH_CONTROL && !(flags & F_CONTROL)) handle_control(id, p + 2, n - 2, flags & F_ENC);
    else handle_channel(ch, flags & F_CONTROL, id, p + 2, n - 2);
}

static uint8_t *rx_fbuf;

static void rx_frame(void)
{
    uint8_t h[4]; rx_exact(h, 4);
    int ch = h[0], fl = h[1]; size_t len = h[2] << 8 | h[3];
    if ((fl & 3) == F_FIRST) { uint8_t t[4]; rx_exact(t, 4); asm_total[ch] = (size_t)t[0] << 24 | t[1] << 16 | t[2] << 8 | t[3]; }
    free(rx_fbuf);
    rx_fbuf = malloc(len ? len : 1);
    if (!rx_fbuf) sess_fail("oom");
    rx_exact(rx_fbuf, len);
    uint8_t *data = rx_fbuf; rx_fbuf = NULL;
    buf_t plain = { 0 };
    if (fl & F_ENC) {
        pthread_mutex_lock(&io_lock);
        b_put(&tls_in, data, len);
        uint8_t tmp[MAX_FRAME + 256];
        for (;;) {
            int r = mbedtls_ssl_read(&ssl, tmp, sizeof tmp);
            if (r > 0) { b_put(&plain, tmp, r); continue; }
            if (r == MBEDTLS_ERR_SSL_WANT_READ || r == 0) break;
            char e[128]; mbedtls_strerror(r, e, sizeof e); lg("ssl_read: %s", e);
            pthread_mutex_unlock(&io_lock); free(data); free(plain.p); sess_fail("decrypt");
        }
        pthread_mutex_unlock(&io_lock);
    } else b_put(&plain, data, len);
    free(data);
    if ((fl & 3) == (F_FIRST | F_LAST)) { dispatch(ch, fl, plain.p, plain.n); free(plain.p); return; }
    if (fl & F_FIRST) asm_[ch].n = 0;
    if (asm_[ch].n + plain.n > 16u * 1024 * 1024) { free(plain.p); asm_[ch].n = 0; sess_fail("frame too large"); }
    b_put(&asm_[ch], plain.p, plain.n); free(plain.p);
    if (fl & F_LAST) { dispatch(ch, fl, asm_[ch].p, asm_[ch].n); asm_[ch].n = 0; }
}

static void usage(void)
{
    fprintf(stderr,
        "usage: aahu (-t host:port | -s serial-dev | -u) [-V video-cmd] [-a [-A media-audio-cmd] [-S speech-cmd]\n"
        "            [-Y system-cmd]] [-i touch-evdev [-g] [-T WxH]] [-v]\n"
        "  -a: carry audio + mic over AA (default: phone keeps audio on the car's Bluetooth)\n"
        "  video-cmd gets raw H.264 Annex B on stdin; audio cmds get S16LE PCM\n"
        "  (media 48k stereo, speech/system 16k mono); speech/system players are closed at each stop\n"
        "  -u: USB phone (AOA). Only Android phone vendors are asked, once per plug-in, never Apple;\n"
        "      -U asks every USB device (PC lab only: in the car other modules sit on USB)\n"
        "  -M mix-cmd: helper started once, told \"on <ch>\" / \"off <ch>\" when guidance/system sound\n"
        "              starts and stops (car: open the Micom navigation mix channel)\n"
        "  -i: evdev touch/tablet device, -g grab it exclusively, -T screen size it spans (default 1280x720)\n"
        "  -D app: show the AA picture only while the stock app with this WM_CLASS is in front\n"
        "          (e.g. AppMobileTv = the DMB icon); touches are grabbed only then\n"
        "  -P fifo: touches from a desktop viewer, lines \"<0 press|1 release|2 drag> x y\" in video pixels\n"
        "  -1: one session then exit (tests); default: wait for the phone again after each session\n");
    exit(2);
}

int main(int argc, char **argv)
{
    const char *tcp = NULL, *ser = NULL; int usb = 0, o, once = 0;
    signal(SIGPIPE, SIG_IGN);
    while ((o = getopt(argc, argv, "t:s:uUaC:V:A:S:Y:M:N:I:i:gT:D:P:1vq")) != -1) switch (o) {
        case 'U': usb_probe_all = 1; break;
        case 'M': mix_cmd = optarg; break;
        case 'N': hud_cmd = optarg; break;
        case 'I': mic_cmd = optarg; break;
        case 'D': host_app = optarg; break;
        case 'P': touch_fifo = optarg; break;
        case '1': once = 1; break;
        case 'a': aa_audio = 15; break;
        case 'C': aa_audio = atoi(optarg) & 15; break;
        case 't': tcp = optarg; break;
        case 's': ser = optarg; break;
        case 'u': usb = 1; break;
        case 'i': touch_dev = optarg; break;
        case 'g': touch_grab = 1; break;
        case 'T': if (sscanf(optarg, "%dx%d", &scr_w, &scr_h) != 2) usage(); break;
        case 'V': video_cmd = optarg; break;
        case 'A': audio_cmd[CH_MEDIA] = optarg; break;
        case 'S': audio_cmd[CH_SPEECH] = optarg; break;
        case 'Y': audio_cmd[CH_SYSTEM] = optarg; break;
        case 'v': verbose++; break;
        case 'q': verbose = 0; break;
        default: usage();
    }
    if (!!tcp + !!ser + usb != 1) usage();
    tls_init();
    {
        pthread_condattr_t ca;
        if (pthread_condattr_init(&ca) == 0) {
            if (pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0) {
                if (pthread_cond_init(&vwr_not_empty, &ca) == 0) vwr_empty_mono = 1;
            }
            pthread_condattr_destroy(&ca);
        }
        if (!vwr_empty_mono) pthread_cond_init(&vwr_not_empty, NULL);
    }
    pthread_t th;
    if (host_app) { shown = 0; vwr_hidden = 1; pthread_create(&th, NULL, xwin_thread, NULL); pthread_detach(th); }
    if (touch_dev) { pthread_create(&th, NULL, touch_thread, NULL); pthread_detach(th); }
    if (touch_fifo) { pthread_create(&th, NULL, fifo_thread, NULL); pthread_detach(th); }
    pthread_create(&th, NULL, ping_thread, NULL); pthread_detach(th);
    voice_load_vol();
    if (video_cmd && !vwr_started_thread) {
        if (pthread_create(&th, NULL, vwr_thread, NULL) == 0) {
            vwr_started_thread = 1;
            pthread_detach(th);
        } else {
            lg("FATAL-WARN: vwr_thread creation failed");
        }
    }
    { const char *e = getenv("AAHU_NAVI_MUTE"); if (e && *e == '0') aa_guard_cfg = 0; }
    if ((audio_cmd[CH_SPEECH] || audio_cmd[CH_SYSTEM]) && !voice_started_thread) {
        if (pthread_create(&th, NULL, voice_thread, NULL) == 0) {
            voice_started_thread = 1;
            pthread_detach(th);
        } else {
            lg("FATAL-WARN: voice_thread creation failed");
        }
    }
    mix_prewarm();
    int result = 0;
    for (int n = 1; running; n++) {
        /* one AA session */
        if (tcp) { while (tcp_open(tcp)) { if (once) die("connect"); sleep(2); } }
        else if (ser) { if (dev_fd < 0) dev_open(ser); else tcflush(dev_fd, TCIOFLUSH); }
        else usb_open();
        pthread_mutex_lock(&io_lock);
        sess_broken = sess_done = 0; tls_up = tls_ready = 0; input_open = 0; video_ready = 0; dismissed = 0; sensor_night_open = 0;
        session[CH_VIDEO] = -1;
        v_transport_gen++;
        v_av_gen++;
        rxq.n = tls_in.n = tls_out.n = 0;
        for (int i = 0; i < 256; i++) asm_[i].n = 0;
        mbedtls_ssl_session_reset(&ssl);
        pthread_mutex_unlock(&io_lock);
        v_stats_reset = 1;
        pthread_mutex_lock(&vwr_lock);
        v_sps_nlen = 0;
        v_pps_nlen = 0;
        v_need_sps_replay = 0;
        v_wait_idr_ms = 0;              /* V_PULSE_FIRST_MS must not count from the last teardown */
        v_idr_pulsed_once = 0;
        v_idr_urgent = 0;
        v_last_idr_pulse_ms = 0;
        v_last_ovf_log_ms = 0;
        v_drops = v_drops_sess = 0;
        native_fail_cnt = 0;
        native_rc31_cnt = 0;
        pthread_mutex_unlock(&vwr_lock);
        voice_session_live = 1;
        if (!setjmp(sess_jmp)) {
            lg("session %d: version request", n);
            uint8_t ver[4] = { 0, 1, 0, 1 };
            send_msg(CH_CONTROL, 0, 0, 1, ver, 4);
            while (running && !sess_done) {
                rx_idle_limit = tls_ready ? 20 : 25;     /* pings every 5 s once TLS is up; cap stuck handshake at 25 s */
                rx_frame();
                if (sess_broken) sess_fail("write side broken");
            }
        } else result = 1;
        free(rx_fbuf); rx_fbuf = NULL;
        /* tear down under io_lock so concurrent threads cannot touch ssl/uh mid-teardown */
        pthread_mutex_lock(&io_lock);
        sess_broken = 1; input_open = 0; tls_ready = 0; video_ready = 0; sensor_night_open = 0;
        pthread_mutex_unlock(&io_lock);
        mic_stop();
        voice_session_live = 0;
        pthread_mutex_lock(&voice_lock);
        voice_rpos = voice_wpos = voice_len = voice_speech_queued = 0;
        voice_speaking_mask = voice_stalled_mask = voice_stop_mask = voice_tail_chunks = 0;
        pthread_mutex_unlock(&voice_lock);
        vwr_flush_and_close();
        for (int i = 0; i < 8; i++) close_sink_sync(i, 0);
        pthread_mutex_lock(&mix_lock);                  /* never leave the speakers on the mix */
        audio_gen[CH_SPEECH]++; audio_gen[CH_SYSTEM]++; /* voids a re-open that voice_thread is about to do */
        mix_set_locked(CH_SPEECH, 0); mix_set_locked(CH_SYSTEM, 0);
        pthread_mutex_unlock(&mix_lock);
        hud_send("reset\n");                            /* clear HUD arrow/text if we turned it on */
        pthread_mutex_lock(&vwr_lock);
        unsigned long drops = v_drops_sess;
        pthread_mutex_unlock(&vwr_lock);
        lg("session %d over%s, video drops=%lu", n, sess_done ? " (phone shut down)" : "", drops);
        if (once) break;
        sleep(1);
    }
    lg("bye");
    return once && !sess_done ? (result ? 1 : 0) : 0;
}
