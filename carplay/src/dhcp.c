/*
 * dhcp - DH CarPlay client for the Genesis DH (2015, Intel Atom x86, MeeGo) head unit.
 *
 * Talks to a CarLinkit CPC200-CCPA dongle (USB VID 0x1314) over libusb and drives
 * wireless Apple CarPlay: the dongle does Apple MFi auth + the wireless link to the
 * iPhone, this client handles video (H.264 -> stdout/decoder), audio (PCM -> sink),
 * touch, buttons and the microphone.  No firmware signing is touched: this is a plain
 * user-space USB app.  Protocol from node-CarPlay (rhysmorgan134) + carlinkit-cluster-video.
 *
 * Single file, no build headers needed: libusb is resolved at run time via dlopen,
 * exactly like the sibling Android Auto receiver (aahu.c).
 *
 * Pipes (all optional; a missing one is simply skipped):
 *   -V cmd   video sink   : H.264 Annex-B NAL bytes are written to `cmd`'s stdin
 *                           (e.g. a gstreamer/vaapi pipeline). Default: stdout.
 *                           Written by an async bounded writer thread (never blocks USB RX);
 *                           the sink is only spawned once the picture is shown and video arrives.
 *   -A cmd   audio sink   : S16LE PCM for media/nav/alert is written to `cmd`'s stdin
 *                           (e.g. aplay). Rate/channels change per stream -> see -r.
 *                           Written by an async bounded writer thread; the sink (and with it
 *                           plughw:0,0) is released after ~2 s of silence.
 *   -M cmd   mic source   : 16 kHz mono S16LE PCM read from `cmd`'s stdout, sent to
 *                           the phone (Siri / phone calls).  (addy99o's open issue.)
 *   -X cmd   speaker mix  : optional helper (e.g. "/usr/bin/python /rw_data/aahu/aa-mix.py") that
 *                           gets "on 1" / "off 1" lines while CarPlay audio plays.
 *   -B       BT audio mode: ask the dongle to keep audio on the car's Bluetooth (AudioTransferOn)
 *   -w 24|5  wifi band (default 5)
 *   -m os|box  microphone owner (default os = car mic)
 *   -n       start in night mode
 *   -R       right-hand drive
 *   -W wxh   panel size (default 1280x720)
 *   -U       probe every USB device, not just the CarLinkit VID (lab use)
 *   -d       verbose
 */

#define _GNU_SOURCE
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <dlfcn.h>
#include <dirent.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/prctl.h>
#include <poll.h>
#include <fcntl.h>
#include <errno.h>
#include <linux/input.h>
#include <pthread.h>

/* ---------- log ---------- */
static int verbose;
static void lg(const char *fmt, ...)
{
    va_list a; va_start(a, fmt);
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(stderr, "[dhcp %ld.%03ld] ", (long)tv.tv_sec, (long)tv.tv_usec / 1000);
    vfprintf(stderr, fmt, a); fputc('\n', stderr); va_end(a);
}
static void vlg(const char *fmt, ...)
{
    if (!verbose) return;
    va_list a; va_start(a, fmt);
    fprintf(stderr, "[dhcp] "); vfprintf(stderr, fmt, a); fputc('\n', stderr); va_end(a);
}
static void die(const char *m) { lg("FATAL %s", m); exit(1); }

/* ---------- monotonic time + condition variables on CLOCK_MONOTONIC ---------- */
static uint64_t mono_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

/* returns 1 if the condvar runs on CLOCK_MONOTONIC, 0 if it fell back to the wall clock */
static int cond_init_mono(pthread_cond_t *c)
{
    pthread_condattr_t ca;
    int mono = 0;
    if (pthread_condattr_init(&ca) == 0) {
        if (pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) == 0 && pthread_cond_init(c, &ca) == 0) mono = 1;
        pthread_condattr_destroy(&ca);
    }
    if (!mono) pthread_cond_init(c, NULL);
    return mono;
}

/* absolute deadline `ms` from now on the clock the condvar uses */
static void cond_deadline(struct timespec *ts, int mono, long ms)
{
    if (mono) {
        clock_gettime(CLOCK_MONOTONIC, ts);
    } else {
        struct timeval tv; gettimeofday(&tv, NULL);
        ts->tv_sec = tv.tv_sec; ts->tv_nsec = (long)tv.tv_usec * 1000L;
    }
    long nsec = ts->tv_nsec + (ms % 1000L) * 1000000L;
    ts->tv_sec += ms / 1000L + nsec / 1000000000L;
    ts->tv_nsec = nsec % 1000000000L;
}

/* ---------- little-endian helpers ---------- */
static void put_u32(uint8_t *p, uint32_t v) { p[0]=v; p[1]=v>>8; p[2]=v>>16; p[3]=v>>24; }
static uint32_t get_u32(const uint8_t *p) { return (uint32_t)p[0] | p[1]<<8 | p[2]<<16 | (uint32_t)p[3]<<24; }
static void put_f32(uint8_t *p, float f) { uint32_t v; memcpy(&v, &f, 4); put_u32(p, v); }

/* ---------- protocol constants ---------- */
#define MAGIC 0x55AA55AAu
enum {                                  /* MessageType */
    T_OPEN=0x01, T_PLUGGED=0x02, T_PHASE=0x03, T_UNPLUGGED=0x04, T_TOUCH=0x05,
    T_VIDEO=0x06, T_AUDIO=0x07, T_COMMAND=0x08, T_LOGO=0x09, T_BTADDR=0x0a,
    T_BTPIN=0x0c, T_BTNAME=0x0d, T_WIFINAME=0x0e, T_DISCONNECT=0x0f, T_BTLIST=0x12,
    T_MFI=0x14, T_CLOSE=0x15, T_MULTITOUCH=0x17, T_HICAR=0x18, T_BOXSETTINGS=0x19,
    T_MEDIA=0x2a, T_CLUSTER=0x2c, T_SENDFILE=0x99, T_HEARTBEAT=0xaa, T_SWVER=0xcc,
    T_REBOOT=0xcd, T_USBRESET=0xce
};
enum {                                  /* CommandMapping (subset we use) */
    C_STARTREC=1, C_STOPREC=2, C_HOSTUI=3, C_SIRI=5, C_MIC=7, C_FRAME=12, C_BOXMIC=15,
    C_NIGHT_ON=16, C_NIGHT_OFF=17, C_AUDIO_ON=22, C_AUDIO_OFF=23, C_WIFI24=24,
    C_WIFI5=25, C_PHONEMIC=21, C_LEFT=100, C_RIGHT=101, C_SELDOWN=104, C_SELUP=105, C_BACK=106,
    C_UP=113, C_DOWN=114, C_HOME=200, C_PLAY=201, C_PAUSE=202, C_PLAYPAUSE=203,
    C_NEXT=204, C_PREV=205, C_ACCEPT=300, C_REJECT=301, C_VFOCUS_TAKE=500,
    C_VFOCUS_GIVE=501, C_WIFI_EN=1000, C_WIFI_CONNECT=1002
};
enum { TOUCH_DOWN=14, TOUCH_MOVE=15, TOUCH_UP=16 };
enum { AC_OUT_START=1, AC_OUT_STOP=2, AC_IN_CONFIG=3, AC_CALL_START=4, AC_CALL_STOP=5,
       AC_NAVI_START=6, AC_NAVI_STOP=7, AC_SIRI_START=8, AC_SIRI_STOP=9,
       AC_MEDIA_START=10, AC_MEDIA_STOP=11, AC_ALERT_START=12, AC_ALERT_STOP=13 };
enum { PH_NEGOTIATING=7, PH_STREAMING=8, PH_FAILED=13 };
enum { PT_CARPLAY=3, PT_IPHONE_MIRROR=4 };

/* decodeType -> sample rate / channels */
static void audio_fmt(uint32_t dt, int *rate, int *ch)
{
    switch (dt) {
        case 1: case 2: *rate=44100; *ch=2; break;
        case 3: *rate=8000;  *ch=1; break;
        case 4: *rate=48000; *ch=2; break;
        case 5: *rate=16000; *ch=1; break;
        case 6: *rate=24000; *ch=1; break;
        case 7: *rate=16000; *ch=2; break;
        default: *rate=44100; *ch=2; break;
    }
}

/* ---------- config ---------- */
static int cfg_w = 1280, cfg_h = 720, cfg_fps = 20, cfg_dpi = 120;
static int cfg_night = 0, cfg_hand = 0;            /* hand: 0 LHD, 1 RHD */
static int cfg_wifi5 = 1, cfg_boxmic = 0;           /* boxmic: 0 car, 1 dongle, 2 the phone's own mic */
static int bt_audio;                                /* -B : audio stays on the car Bluetooth (AudioTransferOn) */
static const char *video_cmd, *audio_cmd, *mic_cmd, *mix_cmd, *touch_dev, *touch_fifo;
static int touch_grab;                              /* -g : EVIOCGRAB the touch device */
static volatile int touch_fd = -1;                  /* open touch device (so set_shown can drop the grab) */
static int test_rfd = -1, test_wfd = -1;           /* -t rfd,wfd : pipe transport for tests */

static volatile sig_atomic_t g_running = 1;
static void on_sig(int s) { (void)s; g_running = 0; }

static volatile int session_live;      /* set while a dongle session is running */
static volatile int shown;             /* CarPlay picture is currently visible + focused */
static const char *host_app;           /* -D WM_CLASS of the stock app we take the screen from */

/* ---------- transport (USB by default, or a pair of fds for tests) ---------- */
static int (*tr_write)(const uint8_t *, size_t);
static int (*tr_read_exact)(uint8_t *, size_t);

/* ========================================================================
 * USB transport (libusb via dlopen) - adapted from aahu.c, no AOA, no TLS.
 * ===================================================================== */
struct usb_devdesc { uint8_t bLength, bDescriptorType; uint16_t bcdUSB; uint8_t cls, sub, proto, mps0;
    uint16_t idVendor, idProduct, bcdDevice; uint8_t iM, iP, iS, nConfig; };
static struct {
    int (*init)(void **); void (*exit)(void *);
    ssize_t (*get_device_list)(void *, void ***); void (*free_device_list)(void **, int);
    int (*get_device_descriptor)(void *, struct usb_devdesc *);
    uint8_t (*get_bus_number)(void *); uint8_t (*get_device_address)(void *);
    int (*open)(void *, void **); void (*close)(void *);
    int (*get_configuration)(void *, int *);
    int (*set_configuration)(void *, int);
    int (*claim_interface)(void *, int); int (*release_interface)(void *, int);
    int (*kernel_driver_active)(void *, int); int (*detach_kernel_driver)(void *, int);
    int (*control_transfer)(void *, uint8_t, uint8_t, uint16_t, uint16_t, unsigned char *, uint16_t, unsigned);
    int (*bulk_transfer)(void *, uint8_t, unsigned char *, int, int *, unsigned);
    int (*reset_device)(void *);
} U;
static void *uctx, *uh;
static uint8_t ep_in, ep_out;
static int usb_probe_all;

static const uint16_t dongle_vid = 0x1314;
static const uint16_t dongle_pids[] = { 0x1520, 0x1521 };

static void usb_load(void)
{
    void *l = dlopen("libusb-1.0.so.0", RTLD_NOW);
    if (!l) l = dlopen("libusb-1.0.so", RTLD_NOW);
    if (!l) die("libusb not found");
#define S(f) *(void **)&U.f = dlsym(l, "libusb_" #f); if (!U.f) die("libusb_" #f " missing")
    S(init); S(exit); S(get_device_list); S(free_device_list); S(get_device_descriptor);
    S(get_bus_number); S(get_device_address); S(open); S(close); S(get_configuration);
    S(set_configuration); S(claim_interface); S(release_interface); S(kernel_driver_active);
    S(detach_kernel_driver); S(control_transfer); S(bulk_transfer); S(reset_device);
#undef S
    if (U.init(&uctx)) die("libusb_init");
}

static int is_dongle(const struct usb_devdesc *d)
{
    if (d->idVendor != dongle_vid) return 0;
    for (size_t i = 0; i < sizeof dongle_pids / sizeof dongle_pids[0]; i++)
        if (d->idProduct == dongle_pids[i]) return 1;
    return usb_probe_all;   /* -U: accept any product id on the vendor */
}

static pthread_mutex_t tx_lock = PTHREAD_MUTEX_INITIALIZER;

static int need_usb_reset;
static volatile int hb_failed;
static volatile int usb_no_device;      /* a bulk transfer returned LIBUSB_ERROR_NO_DEVICE (-4): the dongle left the bus */

/* open the dongle and claim interface 0, picking the bulk IN/OUT endpoints. */
static int usb_scan(void)
{
    void **list = NULL; ssize_t cnt = U.get_device_list(uctx, &list); int found = 0;
    if (cnt < 0 || !list) return 0;
    for (ssize_t i = 0; i < cnt && !found; i++) {
        struct usb_devdesc d; if (U.get_device_descriptor(list[i], &d)) continue;
        if (d.cls == 9) continue;              /* skip hubs */
        if (!is_dongle(&d)) continue;          /* CarLinkit VID (any PID with -U) */
        void *h; if (U.open(list[i], &h)) continue;
        /* read the configuration descriptor to find interface 0's bulk endpoints */
        unsigned char c[1024]; int len = U.control_transfer(h, 0x80, 6, 0x0200, 0, c, sizeof c, 1000);
        ep_in = ep_out = 0;
        for (int o = 0; o + 4 <= len && c[o] >= 2 && o + c[o] <= len; o += c[o]) {
            if (c[o + 1] == 4 && c[o] >= 9 && c[o + 2] != 0 && (ep_in || ep_out)) break;  /* past interface 0 */
            if (c[o + 1] == 5 && c[o] >= 7 && (c[o + 3] & 3) == 2) {                      /* bulk endpoint */
                if (c[o + 2] & 0x80) { if (!ep_in) ep_in = c[o + 2]; }
                else if (!ep_out) ep_out = c[o + 2];
            }
        }
        int cur = 0; U.get_configuration(h, &cur);
        if (cur != 1) U.set_configuration(h, 1);
        if (U.kernel_driver_active(h, 0) == 1) U.detach_kernel_driver(h, 0);
        if (ep_in && ep_out && U.claim_interface(h, 0) == 0) {
            pthread_mutex_lock(&tx_lock);
            uh = h;
            pthread_mutex_unlock(&tx_lock);
            found = 1;
            lg("dongle %04x:%04x ep in %02x out %02x", d.idVendor, d.idProduct, ep_in, ep_out);
        } else U.close(h);
    }
    U.free_device_list(list, 1);
    return found;
}

static void usb_open(void)
{
    static int loaded;
    if (!loaded) { usb_load(); loaded = 1; }
    pthread_mutex_lock(&tx_lock);
    void *old_uh = uh; uh = NULL;
    pthread_mutex_unlock(&tx_lock);
    if (old_uh) {
        if (need_usb_reset && usb_no_device) {
            lg("dongle left the bus (NO_DEVICE); skipping USB reset");
        } else if (need_usb_reset) {
            lg("resetting dongle USB link for resync");
            U.reset_device(old_uh);
        }
        need_usb_reset = 0;
        U.release_interface(old_uh, 0);
        U.close(old_uh);
    }
    lg("waiting for CarLinkit dongle...");
    /* idle-bus quirk: the adapter leaves the bus ~3s of every 12s until Open; just retry */
    while (g_running && !usb_scan()) sleep(1);
    usb_no_device = 0;
}

/* raw bulk write of a whole buffer */
static int usb_write(const uint8_t *p, size_t n)
{
    if (!uh) return -1;
    size_t sent_any = 0;
    while (n) {
        int got = 0, chunk = n > 16384 ? 16384 : (int)n;
        int r = U.bulk_transfer(uh, ep_out, (unsigned char *)p, chunk, &got, 2000);
        if (r == -4) usb_no_device = 1;
        /* a timeout that still moved bytes is partial progress, anything else is a hard failure */
        if ((r && !(r == -7 && got > 0)) || got <= 0) {
            if (sent_any || got > 0) {
                if (!usb_no_device) need_usb_reset = 1;
                hb_failed = 1;
            }
            return -1;
        }
        sent_any += (size_t)got;
        p += got; n -= got;
    }
    return 0;
}

/* blocking read of exactly n bytes with finite timeout so wedged dongle cannot hang forever */
/* Keep bulk IN <= 16384B (Linux 2.6.37 usbfs single-URB limit) to avoid -121 EREMOTEIO / -99 */
static uint8_t rb[16384]; static size_t rb_pos, rb_len;
static int usb_read_exact(uint8_t *out, size_t n)
{
    int idle_ms = 0;
    while (n) {
        if (!g_running || hb_failed) return -1;
        if (rb_pos == rb_len) {
            int got = 0, r = U.bulk_transfer(uh, ep_in, rb, sizeof rb, &got, 2000);
            if (r == -4) usb_no_device = 1;
            if (r == -7 && !got) {
                if (!g_running || hb_failed) { lg("heartbeat/signal ended session; reconnecting"); return -1; }
                idle_ms += 2000;
                if (idle_ms >= 20000) { lg("usb read idle timeout (20s)"); return -1; }
                continue;
            }
            if ((r && r != -7) || got <= 0) return -1;
            idle_ms = 0;
            rb_pos = 0; rb_len = (size_t)got;
        }
        size_t k = rb_len - rb_pos; if (k > n) k = n;
        memcpy(out, rb + rb_pos, k); rb_pos += k; out += k; n -= k;
    }
    return 0;
}

/* ---------- test transport over a pair of fds ---------- */
static int fd_write(const uint8_t *p, size_t n)
{
    while (n) { ssize_t w = write(test_wfd, p, n); if (w <= 0) return -1; p += w; n -= w; }
    return 0;
}
static int fd_read_exact(uint8_t *out, size_t n)
{
    while (n) { ssize_t r = read(test_rfd, out, n); if (r <= 0) return -1; out += r; n -= r; }
    return 0;
}

static void transport_open(void)
{
    if (test_rfd >= 0) {
        tr_write = fd_write; tr_read_exact = fd_read_exact;
        lg("test transport fds %d/%d", test_rfd, test_wfd);
        return;
    }
    usb_open();
    rb_pos = rb_len = 0;
    tr_write = usb_write; tr_read_exact = usb_read_exact;
}

/* ========================================================================
 * Message framing
 * ===================================================================== */

/* send one message: 16-byte header + optional payload (held under tx_lock) */
static int send_msg(uint32_t type, const uint8_t *payload, uint32_t plen)
{
    uint8_t hdr[16];
    put_u32(hdr + 0, MAGIC);
    put_u32(hdr + 4, plen);
    put_u32(hdr + 8, type);
    put_u32(hdr + 12, ~type);
    pthread_mutex_lock(&tx_lock);
    int r = tr_write(hdr, 16);
    if (!r && plen) r = tr_write(payload, plen);
    pthread_mutex_unlock(&tx_lock);
    if (r) lg("send type %02x failed", type);
    return r;
}

static int send_command(uint32_t cmd)
{
    uint8_t b[4]; put_u32(b, cmd); return send_msg(T_COMMAND, b, 4);
}

/* SendFile: u32 nameLen(incl NUL) | name\0 | u32 contentLen | content */
static int send_file(const char *name, const uint8_t *content, uint32_t clen)
{
    size_t nl = strlen(name) + 1;
    uint32_t plen = 4 + nl + 4 + clen;
    uint8_t *b = malloc(plen); if (!b) return -1;
    put_u32(b, (uint32_t)nl);
    memcpy(b + 4, name, nl);
    put_u32(b + 4 + nl, clen);
    if (clen) memcpy(b + 4 + nl + 4, content, clen);
    int r = send_msg(T_SENDFILE, b, plen);
    free(b);
    return r;
}
static int send_file_u32(const char *name, uint32_t v)
{
    uint8_t b[4]; put_u32(b, v); return send_file(name, b, 4);
}
static int send_file_str(const char *name, const char *s)
{
    return send_file(name, (const uint8_t *)s, (uint32_t)strlen(s));
}

/* Open: 7 x u32 width,height,fps,format,packetMax,iBoxVersion,phoneWorkMode */
static int send_open(void)
{
    uint8_t b[28];
    put_u32(b + 0,  cfg_w);
    put_u32(b + 4,  cfg_h);
    put_u32(b + 8,  cfg_fps);
    put_u32(b + 12, 5);            /* format */
    put_u32(b + 16, 49152);        /* packetMax */
    put_u32(b + 20, 2);            /* iBoxVersion */
    put_u32(b + 24, 2);            /* phoneWorkMode */
    return send_msg(T_OPEN, b, 28);
}

static int send_box_settings(void)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    long long ms = (long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
    /* HUD (dhcp.conf DHCP_DASHINFO, run-dhcp.sh sends 7 by default): ask the dongle for route guidance JSON
     * (bit 2). The dongle STORES this value, so 1 (media only) has to be sent once to undo it. */
    char dash[32] = "";
    const char *de = getenv("DHCP_DASHINFO");
    int dv = de ? atoi(de) : 0;
    if (dv >= 1 && dv <= 7) {
        snprintf(dash, sizeof dash, ",\"DashboardInfo\":%d", dv);
        lg("HUD: requesting DashboardInfo=%d", dv);
    }
    char j[288];
    int n = snprintf(j, sizeof j,
        "{\"mediaDelay\":300,\"syncTime\":%lld,\"dpi\":%d,\"androidAutoSizeW\":%d,\"androidAutoSizeH\":%d%s}",
        ms, cfg_dpi, cfg_w, cfg_h, dash);
    return send_msg(T_BOXSETTINGS, (uint8_t *)j, n);
}

/* touch: action,x,y,flags - x/y normalised 0..1 scaled to 0..10000 */
static int send_touch(int action, float xn, float yn)
{
    int x = (int)(10000 * xn + 0.5f), y = (int)(10000 * yn + 0.5f);
    if (x < 0) x = 0; if (x > 10000) x = 10000;
    if (y < 0) y = 0; if (y > 10000) y = 10000;
    uint8_t b[16];
    put_u32(b + 0, action); put_u32(b + 4, x); put_u32(b + 8, y); put_u32(b + 12, 0);
    return send_msg(T_TOUCH, b, 16);
}

/* mic PCM -> phone: 12-byte audio header decodeType=5(16k mono) vol=0 audioType=3 + S16LE */
static int send_mic(const int16_t *pcm, size_t samples)
{
    uint32_t plen = 12 + samples * 2;
    uint8_t *b = malloc(plen); if (!b) return -1;
    put_u32(b + 0, 5); put_f32(b + 4, 0.0f); put_u32(b + 8, 3);
    memcpy(b + 12, pcm, samples * 2);
    int r = send_msg(T_AUDIO, b, plen);
    free(b);
    return r;
}

/* ========================================================================
 * Sinks: video / audio child processes (popen-style, but we keep the fd)
 * ===================================================================== */
static int spawn_sink(const char *cmd, int *in_fd)   /* returns pid, writes child stdin fd */
{
    int p[2]; if (pipe(p)) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        setpgid(0, 0);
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
    *in_fd = p[1];
    return pid;
}

/* Stop a sink's process group and return its exit code (-1 if killed / unknown).
 * wait_ms > 0 first gives it that long to exit by itself (e.g. aplay draining after EOF, or
 * cp-video.sh logging its real exit status) before SIGTERM, then SIGKILL after 200 ms. */
static int reap_child_pg_rc(pid_t pid, int wait_ms)
{
    if (pid <= 0) return -1;
    int st = 0;
    for (int i = 0; i < wait_ms / 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) { kill(-pid, SIGKILL); return WIFEXITED(st) ? WEXITSTATUS(st) : -1; }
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
    pid_t fr;
    while ((fr = waitpid(pid, &st, 0)) < 0 && errno == EINTR) {}
    kill(-pid, SIGKILL);
    return (fr == pid && WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
}

/* test runs (-t) give the sinks a moment to consume what is in their pipe before they are stopped,
 * so the data the fake dongle sent is always delivered; the car never waits. */
static int sink_grace_ms(void)
{
    return test_rfd >= 0 ? 500 : 0;
}

static int write_all(int fd, const uint8_t *p, size_t n)
{
    if (fd < 0) return -1;
    while (n) {
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* write to a non-blocking pipe: 0 ok, -1 broken, -2 stalled for timeout_ms */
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

/* expand %r (rate) and %c (channels) in an audio sink command template */
static void expand_audio_cmd(char *out, size_t cap, const char *tpl, int rate, int ch)
{
    size_t o = 0;
    for (const char *s = tpl; *s && o + 16 < cap; s++) {
        if (s[0] == '%' && s[1] == 'r') { o += snprintf(out + o, cap - o, "%d", rate); s++; }
        else if (s[0] == '%' && s[1] == 'c') { o += snprintf(out + o, cap - o, "%d", ch); s++; }
        else out[o++] = *s;
    }
    out[o] = 0;
}

/* ========================================================================
 * Async bounded video writer (modeled on aahu.c): the USB RX thread only classifies and queues a
 * frame (never waits), vwr_thread owns the decoder pipe.  A slow H.264 decoder therefore can never
 * stall audio, heartbeat, touch or control traffic.  The decoder (cp-video.sh) is spawned lazily by
 * vwr_thread when the first frame arrives while CarPlay is shown, and killed IMMEDIATELY (process
 * group) by set_shown(0) so AppCamera can take the EMGD Xv overlay at once.
 * ===================================================================== */
#define VWR_SLOTS 12
typedef struct { uint8_t *buf; size_t len; int is_frame; unsigned gen; } vwr_item_t;
static pthread_mutex_t vwr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vwr_not_empty;
static int vwr_mono;                    /* vwr_not_empty runs on CLOCK_MONOTONIC */
static vwr_item_t vwr_q[VWR_SLOTS];
static int vwr_head, vwr_tail, vwr_cnt;
static int vwr_reset_req, vwr_quit, vwr_busy, vwr_started;
static pthread_t vwr_th;
static unsigned vwr_gen;
static pid_t vwr_active_pid = -1;
static int vwr_hidden;                  /* nothing may be queued or decoded (AppCamera / stock UI in front) */

#define V_IDR_FIRST_MS    1000ULL       /* P-frames without an IDR for this long: ask for one ... */
#define V_IDR_REPEAT_MS   3000ULL       /* ... and again every 3 s */
#define V_IDR_COOLDOWN_MS 2000ULL       /* but never two C_FRAME requests closer than 2.0 s, whoever asks */
static int v_wait_next_idr, v_idr_urgent, v_idr_pulsed_once, v_need_sps_replay;
static uint64_t v_wait_idr_ms, v_last_idr_req_ms, v_last_ovf_log_ms;
static uint8_t v_sps_nal[2048], v_pps_nal[2048];
static size_t v_sps_nlen, v_pps_nlen;
static unsigned long v_wr_sum_ms, v_wr_max_ms, v_wr_cnt;
static unsigned long v_drops, v_drops_sess;     /* since the last stats line / since the phone connected */
static volatile int v_stats_reset = 1;
static int native_fail_cnt, native_rc31_cnt;

typedef struct { int idr, sps, pps, vcl, nonref; } nal_info_t;
enum { VWR_QUEUED = 1, VWR_REQ_IDR = 2, VWR_OVERFLOW = 4 };

static void h264_classify_annexb(const uint8_t *d, size_t n, int *has_idr, int *has_sps, int *has_pps,
                                 int *has_vcl, int *all_nonref)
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

/* remember the newest SPS / PPS NAL (start code included); vwr_lock held */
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
    FILE *f = fopen("/tmp/cp-active-dec", "r");
    if (!f) return;
    if (fgets(out, (int)sz, f)) {
        char *nl = strpbrk(out, "\r\n \t");
        if (nl) *nl = 0;
    }
    fclose(f);
}

static void arm_mixvideo_fallback(const char *reason)
{
    FILE *ff = fopen("/tmp/cp-mixvideo-failed.tmp", "w");
    if (ff) {
        int ok = (fprintf(ff, "%s\n", reason) > 0 && fflush(ff) == 0);
        int frc = fclose(ff);
        if (ok && frc == 0) rename("/tmp/cp-mixvideo-failed.tmp", "/tmp/cp-mixvideo-failed");
    }
    lg("MixVideo HW decode disabled (%s) -> falling back to dh-h264dec", reason);
}

static void arm_nativedec_gst_only(const char *reason)
{
    FILE *ff = fopen("/tmp/cp-nativedec-failed.tmp", "w");
    if (ff) {
        int ok = (fprintf(ff, "%s\n", reason) > 0 && fflush(ff) == 0);
        int frc = fclose(ff);
        if (ok && frc == 0) rename("/tmp/cp-nativedec-failed.tmp", "/tmp/cp-nativedec-failed");
    }
    lg("native decoder disabled (%s) -> falling back to legacy gst-launch ffdec_h264", reason);
}

/* drop everything queued (vwr_lock held) */
static void vwr_drain_locked(void)
{
    while (vwr_cnt > 0) {
        free(vwr_q[vwr_head].buf);
        vwr_q[vwr_head].buf = NULL;
        vwr_head = (vwr_head + 1) % VWR_SLOTS;
        vwr_cnt--;
    }
}

static volatile int phone_live = 0;
static uint64_t v_plug_ms = 0;
static uint64_t v_recover_gap_ms = 1500ULL;
static int ctrl_started = 0;
static void ctrl_post(int focus_val, int req_frame);

/* Nothing but an IDR is decodable from here on (vwr_lock held) */
static void vwr_await_idr_locked(void)
{
    v_wait_next_idr = 1;
    v_wait_idr_ms = mono_ms();
    v_idr_pulsed_once = 0;
    v_need_sps_replay = 1;
}

/* The one gate for every IDR request (vwr_lock held): 1 = send C_FRAME now (AFTER unlocking!).
 * Overflow, decoder loss and the P-frame path all come through here, so two requests are never
 * closer than V_IDR_COOLDOWN_MS. */
static int vwr_idr_request_due_locked(uint64_t now)
{
    if (v_wait_idr_ms == 0) v_wait_idr_ms = now;
    if (!v_idr_urgent && now - v_wait_idr_ms < (v_idr_pulsed_once ? V_IDR_REPEAT_MS : V_IDR_FIRST_MS)) return 0;
    if (v_last_idr_req_ms != 0 && now - v_last_idr_req_ms < V_IDR_COOLDOWN_MS) return 0;
    v_idr_urgent = 0;
    v_idr_pulsed_once = 1;
    v_wait_idr_ms = now;
    v_last_idr_req_ms = now;
    return 1;
}

/* The decoder is gone (vwr_lock held): what is queued cannot be decoded any more, and a static screen
 * sends nothing new by itself, so the request for an IDR is urgent. */
static void vwr_decoder_lost_locked(void)
{
    vwr_active_pid = -1;
    vwr_gen++;
    v_drops += (unsigned long)vwr_cnt;
    v_drops_sess += (unsigned long)vwr_cnt;
    vwr_await_idr_locked();
    v_idr_urgent = 1;
    vwr_drain_locked();
}

/* Flush the queue, make vwr_thread close the decoder pipe, and SIGTERM the decoder's process group
 * right here (AppCamera safety: no USB I/O may come before this).  hide_val >= 0 also sets vwr_hidden. */
static void vwr_flush_and_close_mode(int hide_val)
{
    if (!vwr_started) return;
    pthread_mutex_lock(&vwr_lock);
    vwr_drain_locked();
    if (hide_val >= 0) vwr_hidden = hide_val;
    vwr_reset_req = 1;
    vwr_gen++;
    vwr_await_idr_locked();
    v_idr_urgent = 0;           /* showing CarPlay again (or a new session) brings an IDR by itself */
    pid_t kpid = vwr_active_pid;
    /* Send SIGTERM while still holding vwr_lock so vwr_thread cannot reap & recycle kpid first! */
    if (kpid > 0 && test_rfd < 0) {
        if (kill(-kpid, SIGTERM) < 0 && errno == ESRCH) kill(kpid, SIGTERM);
    }
    pthread_cond_broadcast(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
}

/* new dongle session: forget everything about the previous stream */
static void video_session_reset(void)
{
    phone_live = 0;
    pthread_mutex_lock(&vwr_lock);
    v_sps_nlen = 0;
    v_pps_nlen = 0;
    v_idr_urgent = 0;
    v_last_idr_req_ms = 0;
    v_last_ovf_log_ms = 0;
    v_recover_gap_ms = 1500ULL;
    v_drops = v_drops_sess = 0;
    native_fail_cnt = 0;
    native_rc31_cnt = 0;
    vwr_await_idr_locked();
    v_need_sps_replay = 0;
    pthread_mutex_unlock(&vwr_lock);
    v_stats_reset = 1;
}

/* Queueing decision for one real-USB video packet (vwr_lock held).  Returns VWR_* bits. */
static int vwr_enqueue_locked(const uint8_t *d, size_t dn, const nal_info_t *ni)
{
    static const uint8_t h264_aud[6] = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xf0 };
    int params_only = ((ni->sps || ni->pps) && !ni->vcl);
    int add_aud = !params_only;
    uint64_t now = mono_ms();

    if (ni->sps || ni->pps) h264_cache_sps_pps_locked(d, dn);
    if (vwr_hidden || !shown) return 0;
    if (v_wait_next_idr && !ni->idr) {
        if (params_only) return 0;              /* cached above, replayed in front of the IDR */
        v_drops++; v_drops_sess++;
        return vwr_idr_request_due_locked(now) ? VWR_REQ_IDR : 0;
    }
    if (vwr_cnt >= VWR_SLOTS) {
        if (ni->idr) {
            /* a fresh IDR (+ cached SPS/PPS) replaces everything older */
            v_drops += (unsigned long)vwr_cnt;
            v_drops_sess += (unsigned long)vwr_cnt;
            vwr_drain_locked();
            v_need_sps_replay = 1;
        } else if (params_only) {
            v_need_sps_replay = 1;
            return 0;
        } else {
            v_drops++; v_drops_sess++;
            if (ni->nonref) return 0;           /* nothing refers to it: the stream stays decodable */
            vwr_await_idr_locked();             /* a reference frame is lost: wait cleanly for the next IDR */
            v_idr_urgent = 1;                   /* static screen may send no more P-frames: let vwr_thread ask */
            pthread_cond_signal(&vwr_not_empty);
            if (v_last_ovf_log_ms != 0 && now - v_last_ovf_log_ms < 5000ULL) return 0;
            v_last_ovf_log_ms = now;
            return VWR_OVERFLOW;
        }
    } else if (ni->nonref && vwr_cnt >= VWR_SLOTS - 2) {
        /* decoder is falling behind: shed non-reference frames first, keep headroom for references / IDR */
        v_drops++; v_drops_sess++;
        return 0;
    }
    int need_pre = (v_need_sps_replay || v_wait_next_idr || ni->sps || ni->pps);
    /* NEVER prepend cached PPS before an inline SPS: if inline SPS is present without PPS, prepend cached SPS+PPS! */
    int pre_sps = (ni->idr && need_pre && ((!ni->sps && v_sps_nlen > 0) || (ni->sps && !ni->pps && v_sps_nlen > 0 && v_pps_nlen > 0)));
    int pre_pps = (ni->idr && need_pre && !ni->pps && v_pps_nlen > 0 && (!ni->sps || pre_sps));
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
    it->gen = vwr_gen;
    vwr_tail = (vwr_tail + 1) % VWR_SLOTS;
    vwr_cnt++;
    if (ni->idr) {
        v_wait_next_idr = 0;
        v_wait_idr_ms = 0;
        v_idr_pulsed_once = 0;
        v_idr_urgent = 0;
        v_recover_gap_ms = 1500ULL;
        if ((ni->sps || pre_sps) && (ni->pps || pre_pps)) v_need_sps_replay = 0;
    }
    pthread_cond_signal(&vwr_not_empty);
    return VWR_QUEUED;
}

/* test transport (-t): the bytes go to the sink verbatim (no AUD, no shedding), and a full queue waits */
static void vwr_enqueue_raw(const uint8_t *d, size_t dn)
{
    uint8_t *cp = malloc(dn ? dn : 1);
    if (!cp) return;
    if (dn) memcpy(cp, d, dn);
    pthread_mutex_lock(&vwr_lock);
    for (int i = 0; i < 5000 && vwr_cnt >= VWR_SLOTS; i++) {
        pthread_mutex_unlock(&vwr_lock);
        usleep(1000);
        pthread_mutex_lock(&vwr_lock);
    }
    if (vwr_cnt >= VWR_SLOTS) {
        pthread_mutex_unlock(&vwr_lock);
        free(cp);
        return;
    }
    vwr_item_t *it = &vwr_q[vwr_tail];
    it->buf = cp;
    it->len = dn;
    it->is_frame = 0;
    it->gen = vwr_gen;
    vwr_tail = (vwr_tail + 1) % VWR_SLOTS;
    vwr_cnt++;
    pthread_cond_signal(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
}

/* vwr_thread is finished with a packet, written or dropped */
static void vwr_item_done(vwr_item_t *it)
{
    free(it->buf);
    it->buf = NULL;
    pthread_mutex_lock(&vwr_lock);
    vwr_busy = 0;
    pthread_mutex_unlock(&vwr_lock);
}

static void vwr_handle_sink_failure(int *vfd_p, pid_t *vpid_p, unsigned long *ok_p, unsigned cur_gen,
                                    int werr, int err, const char *ctx_msg)
{
    int intentional, do_req = 0;
    int vfd = *vfd_p;
    pid_t vpid = *vpid_p;
    *vfd_p = -1;
    *vpid_p = -1;
    *ok_p = 0;
    lg("video sink %s (errno=%d)", ctx_msg, err);
    pthread_mutex_lock(&vwr_lock);
    intentional = (vwr_hidden || vwr_reset_req || vwr_quit || vwr_gen != cur_gen);
    if (!intentional) vwr_decoder_lost_locked();
    vwr_active_pid = -1;                /* never kill a recycled pid later */
    pthread_mutex_unlock(&vwr_lock);
    if (vfd >= 0) close(vfd);
    /* On a pipe break (not a 3s stall) give cp-video.sh up to 200ms to finish logging and exit with its real rc */
    int sink_rc = (vpid > 0) ? reap_child_pg_rc(vpid, werr == -2 ? 0 : 200) : -1;
    if (!intentional) {
        char backend[32];
        read_active_dec_backend(backend, sizeof backend);
        if (strcmp(backend, "mixvideo") == 0 && access("/tmp/cp-mixvideo-failed", F_OK) != 0) {
            arm_mixvideo_fallback(werr == -2 ? "stall_3s" : "sink_exit");
        } else if (strcmp(backend, "native") == 0 && access("/tmp/cp-nativedec-failed", F_OK) != 0) {
            if (werr != -2 && sink_rc == 31) {
                /* dh-h264dec asked for a transient stream restart: keep it, unless it never recovers */
                pthread_mutex_lock(&vwr_lock);
                native_rc31_cnt++;
                int nr31 = native_rc31_cnt;
                pthread_mutex_unlock(&vwr_lock);
                lg("native transient stream restart (rc=31, %d/6) -> keeping dh-h264dec active", nr31);
                if (nr31 >= 6) arm_nativedec_gst_only("native_rc31_loop");
            } else {
                pthread_mutex_lock(&vwr_lock);
                native_fail_cnt++;
                int nf = native_fail_cnt;
                pthread_mutex_unlock(&vwr_lock);
                if (werr == -2 || nf >= 2) arm_nativedec_gst_only(werr == -2 ? "stall_3s" : "native_broken");
            }
        }
        /* Ask for an IDR unless the cooldown holds it back: v_idr_urgent stays set and vwr_thread
         * asks as soon as the cooldown is over. */
        pthread_mutex_lock(&vwr_lock);
        do_req = (v_idr_urgent && vwr_idr_request_due_locked(mono_ms()));
        pthread_mutex_unlock(&vwr_lock);
    }
    if (do_req && session_live) send_command(C_FRAME);
    usleep(200000);
}

static void *vwr_thread(void *arg)
{
    (void)arg;
    int vfd = -1;
    pid_t vpid = -1;
    unsigned active_gen = 0;
    unsigned long ok_frames = 0;
    for (;;) {
        pthread_mutex_lock(&vwr_lock);
        while (vwr_cnt == 0 && !vwr_reset_req && !vwr_quit) {
            if (vfd >= 0 || v_idr_urgent || (shown && session_live && phone_live && !vwr_hidden)) {
                /* decoder health check / IDR request cooldown / periodic recovery while awaiting first frame */
                struct timespec ts;
                cond_deadline(&ts, vwr_mono, 500);
                if (pthread_cond_timedwait(&vwr_not_empty, &vwr_lock, &ts) == ETIMEDOUT) break;
            } else {
                pthread_cond_wait(&vwr_not_empty, &vwr_lock);
            }
        }
        if (vwr_reset_req) {
            vwr_reset_req = 0;
            vwr_active_pid = -1;
            pthread_mutex_unlock(&vwr_lock);
            if (vfd >= 0) { close(vfd); vfd = -1; }
            if (vpid > 0) { (void)reap_child_pg_rc(vpid, sink_grace_ms()); vpid = -1; }
            ok_frames = 0;
            continue;
        }
        if (vwr_cnt == 0) {
            if (vwr_quit) { pthread_mutex_unlock(&vwr_lock); break; }
            uint64_t now_v = mono_ms();
            /* Skip first 2s after cold T_PLUGGED so dongle stream setup is not interrupted; back off 1.5s->3s->6s */
            int cold_grace = (v_plug_ms > 0 && now_v >= v_plug_ms && now_v - v_plug_ms < 2000ULL);
            int need_recover = (!cold_grace && vfd < 0 && shown && session_live && phone_live && !vwr_hidden &&
                                (v_last_idr_req_ms == 0 || (now_v >= v_last_idr_req_ms && now_v - v_last_idr_req_ms >= v_recover_gap_ms)));
            int do_req = 0;
            if (need_recover) {
                v_idr_urgent = 0;
                v_idr_pulsed_once = 1;
                v_wait_idr_ms = now_v;
                v_last_idr_req_ms = now_v;
                if (v_recover_gap_ms < 6000ULL) v_recover_gap_ms *= 2ULL;
                do_req = 1;
            } else if (v_idr_urgent) {
                do_req = vwr_idr_request_due_locked(now_v);
            }
            pthread_mutex_unlock(&vwr_lock);
            if (do_req && session_live) {
                if (need_recover) {
                    lg("awaiting CarPlay video -> requesting C_VFOCUS_GIVE(501) + C_FRAME(12)");
                    if (ctrl_started) ctrl_post(1, 1);
                    else { send_command(C_VFOCUS_GIVE); usleep(80000); send_command(C_FRAME); }
                } else {
                    if (ctrl_started) ctrl_post(-1, 1);
                    else send_command(C_FRAME);
                }
            }
            if (vfd >= 0) {
                struct pollfd pfd = { vfd, POLLOUT, 0 };
                int pr = poll(&pfd, 1, 0);
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)))
                    vwr_handle_sink_failure(&vfd, &vpid, &ok_frames, active_gen, -1, EPIPE, "idle POLLERR/HUP");
            }
            continue;
        }
        vwr_item_t it = vwr_q[vwr_head];
        vwr_q[vwr_head].buf = NULL;
        vwr_head = (vwr_head + 1) % VWR_SLOTS;
        vwr_cnt--;
        vwr_busy = 1;
        int drop_stale = (vwr_hidden || it.gen != vwr_gen);
        pthread_mutex_unlock(&vwr_lock);

        if (drop_stale || !video_cmd) { vwr_item_done(&it); continue; }
        if (vfd < 0) {
            pthread_mutex_lock(&vwr_lock);
            int cancel_spawn = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
            pthread_mutex_unlock(&vwr_lock);
            if (cancel_spawn) { vwr_item_done(&it); continue; }
            unlink("/tmp/cp-active-dec");
            int fd = -1;
            int pid = spawn_sink(video_cmd, &fd);
            if (pid > 0 && fd >= 0) {
                int fl = fcntl(fd, F_GETFL, 0);
                if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
                pthread_mutex_lock(&vwr_lock);
                int abort_new = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
                if (!abort_new) vwr_active_pid = (pid_t)pid;
                pthread_mutex_unlock(&vwr_lock);
                if (abort_new) {
                    close(fd);
                    (void)reap_child_pg_rc((pid_t)pid, 0);
                    vwr_item_done(&it);
                    continue;
                }
                vfd = fd; vpid = (pid_t)pid; active_gen = it.gen; ok_frames = 0;
                lg("video sink started (pid=%d)", pid);
            } else {
                lg("video sink spawn FAILED");
                pthread_mutex_lock(&vwr_lock);
                vwr_decoder_lost_locked();
                pthread_mutex_unlock(&vwr_lock);
                vwr_item_done(&it);
                usleep(250000);
                continue;
            }
        }
        uint64_t t0 = mono_ms();
        int werr = write_fd_timeout(vfd, it.buf, it.len, 3000);
        int we = errno;
        uint64_t t1 = mono_ms();
        int was_frame = it.is_frame;
        vwr_item_done(&it);
        if (werr) {
            vwr_handle_sink_failure(&vfd, &vpid, &ok_frames, active_gen, werr, we,
                                    werr == -2 ? "stalled >3s" : "broken");
        } else if (was_frame) {
            ok_frames++;
            if (ok_frames == 150) {         /* a healthy decoder: forgive earlier restarts */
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
    pthread_mutex_lock(&vwr_lock);
    vwr_active_pid = -1;
    pthread_mutex_unlock(&vwr_lock);
    if (vfd >= 0) close(vfd);
    if (vpid > 0) (void)reap_child_pg_rc(vpid, sink_grace_ms());
    return NULL;
}

/* tests: wait (bounded) until everything queued has been written to the sink */
static void vwr_wait_drained(int ms)
{
    if (!vwr_started) return;
    uint64_t end = mono_ms() + (uint64_t)ms;
    for (;;) {
        pthread_mutex_lock(&vwr_lock);
        int done = (vwr_cnt == 0 && !vwr_busy);
        pthread_mutex_unlock(&vwr_lock);
        if (done || mono_ms() >= end) break;
        usleep(2000);
    }
}

static void vwr_shutdown(void)
{
    if (!vwr_started) return;
    pthread_mutex_lock(&vwr_lock);
    vwr_drain_locked();
    vwr_quit = 1;
    pthread_cond_broadcast(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
    pthread_join(vwr_th, NULL);
    vwr_started = 0;
}

/* ========================================================================
 * Async bounded audio writer: handle_audio() only queues PCM (with its rate/channel format), awr_thread
 * (nice -10) owns the sink process, so cp-audio.sh / aplay start-up and format respawns never block USB RX.
 * The sink - and with it plughw:0,0 - is opened on demand and released after 2 s without PCM
 * (or ~400 ms after the phone ends a stream), so the stock apps never meet a permanently busy card.
 * ===================================================================== */
#define AWR_SLOTS 64
#define AWR_MAX_MS 1500UL               /* queued audio never exceeds ~1.5 s: oldest chunks are dropped */
#define AWR_IDLE_MS 2000ULL             /* no PCM for this long past playout -> release the sink */
#define AWR_STOP_GRACE_MS 400ULL        /* ... or this long after all output streams ended + playout drained */
#define AWR_STREAM_OUT   1
#define AWR_STREAM_MEDIA 2
#define AWR_STREAM_NAVI  4
#define AWR_STREAM_ALERT 8
typedef struct { uint8_t *buf; size_t len; int rate, ch; int silent; unsigned long ms; unsigned gen; } awr_item_t;
static pthread_mutex_t awr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t awr_cond;
static int awr_mono;
static awr_item_t awr_q[AWR_SLOTS];
static int awr_head, awr_tail, awr_cnt;
static int awr_busy, awr_close_req, awr_quit, awr_started, awr_sink_open;
static unsigned awr_gen = 0;
static int awr_stream_mask = 0;
static unsigned long awr_ms, awr_drops, awr_drops_logged;
static uint64_t awr_last_pcm_ms, awr_stop_ms;
static pthread_t awr_th;

/* sink state: owned by awr_thread only */
static int audio_fd = -1;
static pid_t audio_pid = -1;
static int audio_rate, audio_ch;            /* rate/ch the current audio sink was opened for */
static int audio_templated;                 /* -A has %r/%c -> respawn the sink on format change */

/* -X: speaker mix helper.  Started once (prewarmed in main), gets "on 1" / "off 1" lines on stdin.
 * State is committed ONLY after successful write+flush; retries popen once on broken pipe when turning ON. */
static pthread_mutex_t mix_lock = PTHREAD_MUTEX_INITIALIZER;
static FILE *mix_pipe;
static int mix_active;

/* Independent CarPlay USB-overlay software PCM volume (0=mute .. 15=100% unity .. 30=+6dB clamped).
 * Stored separately from AA's navi-vol so music & nav levels never collide. */
#define CP_VOL_PATH "/rw_data/dhcp/cp-vol"
static const uint16_t cp_vol_q8[31] = {
      0,  10,  13,  16,  20,  26,  32,  41,  51,  64,
     81, 102, 128, 162, 203, 256, 268, 281, 294, 308,
    322, 337, 353, 370, 387, 406, 425, 445, 466, 488, 511
};
static pthread_mutex_t cp_vol_lock = PTHREAD_MUTEX_INITIALIZER;
static int cp_vol = 15;
static int cp_vol_saved = -1;

static int cp_vol_get(void)
{
    pthread_mutex_lock(&cp_vol_lock);
    int v = cp_vol;
    pthread_mutex_unlock(&cp_vol_lock);
    return v;
}

static void cp_vol_load(void)
{
    if (test_rfd >= 0) return;
    FILE *f = fopen(CP_VOL_PATH, "r");
    if (!f) return;
    int v = 15;
    if (fscanf(f, "%d", &v) == 1 && v >= 0 && v <= 30) {
        pthread_mutex_lock(&cp_vol_lock);
        cp_vol = v;
        cp_vol_saved = v;
        pthread_mutex_unlock(&cp_vol_lock);
        lg("loaded cp-vol=%d/30", v);
    }
    fclose(f);
}

static void awr_mute_release(void);

static void cp_vol_set(int v)
{
    if (v < 0) v = 0;
    if (v > 30) v = 30;
    int need_save = 0;
    pthread_mutex_lock(&cp_vol_lock);
    cp_vol = v;
    if (test_rfd < 0 && v != cp_vol_saved) need_save = 1;
    pthread_mutex_unlock(&cp_vol_lock);
    /* Request sink + 0x70 release BEFORE any flash I/O so mute takes effect immediately! */
    if (v == 0) awr_mute_release();
    if (need_save) {
        const char *tmp = CP_VOL_PATH ".tmp";
        FILE *f = fopen(tmp, "w");
        if (f) {
            int ok = (fprintf(f, "%d\n", v) > 0 && fflush(f) == 0);
            if (fclose(f) != 0) ok = 0;
            if (ok && rename(tmp, CP_VOL_PATH) == 0) {
                pthread_mutex_lock(&cp_vol_lock);
                if (cp_vol == v) cp_vol_saved = v;
                pthread_mutex_unlock(&cp_vol_lock);
            } else {
                unlink(tmp);
            }
        }
    }
    lg("cp-vol set -> %d/30 (gain_q8=%u)", v, (unsigned)cp_vol_q8[v]);
}

static int pcm_is_silent(const uint8_t *pcm, size_t len)
{
    const int16_t *s = (const int16_t *)pcm;
    size_t n = len / 2;
    for (size_t i = 0; i < n; i++) {
        int v = (int)s[i];
        if (v > 2 || v < -2) return 0;
    }
    return 1;
}

static unsigned long cp_vol_scale_s16(int16_t *pcm, size_t samples, int vol)
{
    if (vol <= 0) {
        memset(pcm, 0, samples * sizeof(int16_t));
        return 0;
    }
    if (vol == 15) return 0; /* exact unity: bit-identical pass-through */
    if (vol > 30) vol = 30;
    int32_t g = (int32_t)cp_vol_q8[vol];
    unsigned long clips = 0;
    for (size_t i = 0; i < samples; i++) {
        int32_t x = ((int32_t)pcm[i] * g + 128) >> 8;
        if (x > 32767) { x = 32767; clips++; }
        else if (x < -32768) { x = -32768; clips++; }
        pcm[i] = (int16_t)x;
    }
    return clips;
}

static unsigned long isqrt64(uint64_t n)
{
    uint64_t x = n, y = (x + 1) >> 1;
    while (y < x) { x = y; y = (x + n / x) >> 1; }
    return (unsigned long)x;
}

static void mix_prewarm(void)
{
    if (!mix_cmd) return;
    pthread_mutex_lock(&mix_lock);
    if (!mix_pipe) {
        mix_pipe = popen(mix_cmd, "w");
        if (mix_pipe) fcntl(fileno(mix_pipe), F_SETFD, FD_CLOEXEC);
        lg("mix helper prewarmed: %s %s", mix_cmd, mix_pipe ? "started" : "FAILED");
    }
    pthread_mutex_unlock(&mix_lock);
}

static void mix_close(void)
{
    pthread_mutex_lock(&mix_lock);
    if (mix_pipe) {
        if (mix_active) {
            fprintf(mix_pipe, "off 1\n");
            fflush(mix_pipe);
        }
        pclose(mix_pipe);
        mix_pipe = NULL;
    }
    mix_active = 0;
    pthread_mutex_unlock(&mix_lock);
}

static void mix_set(int on)
{
    if (!mix_cmd) return;
    int want = on ? 1 : 0;
    pthread_mutex_lock(&mix_lock);
    if (want == mix_active) {
        pthread_mutex_unlock(&mix_lock);
        return;
    }
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!mix_pipe) {
            mix_pipe = popen(mix_cmd, "w");
            if (mix_pipe) fcntl(fileno(mix_pipe), F_SETFD, FD_CLOEXEC);
            lg("mix helper: %s %s", mix_cmd, mix_pipe ? "started" : "FAILED");
            if (!mix_pipe) { mix_active = 0; break; }
        }
        if (fprintf(mix_pipe, "%s 1\n", want ? "on" : "off") >= 0 && fflush(mix_pipe) == 0) {
            mix_active = want;
            lg("speaker mix %s", mix_active ? "on" : "off");
            break;
        }
        lg("mix helper broken (attempt %d)", attempt + 1);
        pclose(mix_pipe);
        mix_pipe = NULL;
        mix_active = 0;
        if (!want) break;
    }
    pthread_mutex_unlock(&mix_lock);
}

static int mix_is_active(void)
{
    pthread_mutex_lock(&mix_lock);
    int a = mix_active;
    pthread_mutex_unlock(&mix_lock);
    return a;
}

static void audio_sink_close_wait(int wait_ms)
{
    if (audio_fd >= 0) { close(audio_fd); audio_fd = -1; }
    if (audio_pid > 0) { (void)reap_child_pg_rc(audio_pid, wait_ms); audio_pid = -1; }
    audio_rate = 0; audio_ch = 0;
    pthread_mutex_lock(&awr_lock);
    awr_sink_open = 0;
    pthread_mutex_unlock(&awr_lock);
}

static int audio_sink_open(const char *cmd, int rate, int ch)
{
    int fd = -1;
    int pid = spawn_sink(cmd, &fd);
    if (pid <= 0 || fd < 0) { lg("audio sink spawn failed"); return 0; }
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    audio_fd = fd; audio_pid = (pid_t)pid;
    audio_rate = rate; audio_ch = ch;
    pthread_mutex_lock(&awr_lock);
    awr_sink_open = 1;
    pthread_mutex_unlock(&awr_lock);
    return 1;
}

/* make sure the audio sink is open for (rate,ch); respawn it if the format changed.
 * Returns 1 when a new sink was just started, 0 if already open, -1 if open failed. */
static int audio_sink_ensure(int rate, int ch)
{
    if (!audio_cmd) return -1;
    if (!audio_templated) {                 /* fixed command: open once, keep it */
        if (audio_fd >= 0) return 0;
        return audio_sink_open(audio_cmd, rate, ch) ? 1 : -1;
    }
    if (audio_fd >= 0 && rate == audio_rate && ch == audio_ch) return 0;
    audio_sink_close_wait(120);             /* let aplay drain what it already has */
    char cmd[512]; expand_audio_cmd(cmd, sizeof cmd, audio_cmd, rate, ch);
    int r = audio_sink_open(cmd, rate, ch);
    if (r) vlg("audio sink -> %d Hz %d ch", rate, ch);
    return r ? 1 : -1;
}

/* drop the oldest queued chunk (awr_lock held) */
static void awr_drop_oldest_locked(void)
{
    awr_item_t *it = &awr_q[awr_head];
    free(it->buf);
    it->buf = NULL;
    if (awr_ms >= it->ms) awr_ms -= it->ms; else awr_ms = 0;
    awr_head = (awr_head + 1) % AWR_SLOTS;
    awr_cnt--;
}

static void awr_enqueue(const uint8_t *pcm, size_t len, int rate, int ch)
{
    if (bt_audio || !awr_started || !audio_cmd || !len || len > 1048576U || rate <= 0 || ch <= 0) return;
    if (cp_vol_get() <= 0) return;          /* muted: never open plughw:0,0 or 0x70 mix (preserves AUX!) */
    int silent = (test_rfd < 0) ? pcm_is_silent(pcm, len) : 0;
    uint64_t ms64 = ((uint64_t)len * 1000ULL) / ((uint64_t)rate * (uint64_t)ch * 2ULL);
    unsigned long ms = (ms64 == 0ULL) ? 1UL : (unsigned long)ms64;
    uint64_t now = mono_ms();
    pthread_mutex_lock(&awr_lock);
    if (silent) {
        /* Drop silent PCM when sink is closed, or once paused silence exceeds idle/stop grace so
         * awr_thread wakes on timeout and releases plughw:0,0 + 0x70 mix cleanly (restores AUX!). */
        if ((!awr_sink_open && !awr_busy && awr_cnt == 0) ||
            (awr_last_pcm_ms == 0ULL) ||
            (now >= awr_last_pcm_ms && now - awr_last_pcm_ms >= AWR_IDLE_MS) ||
            (awr_stop_ms != 0ULL && awr_stream_mask == 0)) {
            pthread_mutex_unlock(&awr_lock);
            return;
        }
    }
    uint8_t *cp = malloc(len);
    if (!cp) { pthread_mutex_unlock(&awr_lock); return; }
    memcpy(cp, pcm, len);
    if (test_rfd >= 0) {                    /* tests never drop: wait for room instead */
        for (int i = 0; i < 5000 && awr_cnt > 0 && (awr_cnt >= AWR_SLOTS || awr_ms + ms > AWR_MAX_MS); i++) {
            pthread_mutex_unlock(&awr_lock);
            usleep(1000);
            pthread_mutex_lock(&awr_lock);
        }
    }
    while (awr_cnt > 0 && (awr_cnt >= AWR_SLOTS || awr_ms + ms > AWR_MAX_MS)) {
        awr_drop_oldest_locked();           /* keep latency bounded, never stall USB RX */
        awr_drops++;
    }
    unsigned long cur_drops = awr_drops;
    int log_drops = (cur_drops >= awr_drops_logged + 50);
    if (log_drops) awr_drops_logged = cur_drops;
    awr_item_t *it = &awr_q[awr_tail];
    it->buf = cp; it->len = len; it->rate = rate; it->ch = ch; it->silent = silent; it->ms = ms; it->gen = awr_gen;
    awr_tail = (awr_tail + 1) % AWR_SLOTS;
    awr_cnt++;
    awr_ms += ms;
    if (!silent) {
        awr_last_pcm_ms = now;              /* all-zero paused silence NEVER resets idle release timer! */
        awr_stop_ms = 0;                    /* non-silent PCM cancels a pending "stream ended" release */
    }
    pthread_cond_signal(&awr_cond);
    pthread_mutex_unlock(&awr_lock);
    if (log_drops) lg("audio queue dropped %lu chunks (backpressure)", cur_drops);
}

static void awr_note_start(int bit)
{
    if (!awr_started) return;
    pthread_mutex_lock(&awr_lock);
    awr_stream_mask |= bit;
    awr_stop_ms = 0;                        /* starting any stream cancels pending stop-release */
    pthread_mutex_unlock(&awr_lock);
}

/* the phone ended a stream (AC_*_STOP): arm quick release ONLY once all active output streams stopped */
static void awr_note_stop(int bit)
{
    if (!awr_started) return;
    pthread_mutex_lock(&awr_lock);
    awr_stream_mask &= ~bit;
    if (awr_stream_mask == 0) awr_stop_ms = mono_ms();
    pthread_mutex_unlock(&awr_lock);
}

/* Who holds the single-open playback device right now? Read-only /proc scan on its own detached thread (the audio
 * thread never waits for it), at most once per 5 s. Called when a sink could not play and when a prompt is dropped. */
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
static void log_pcm_owner(const char *why)      /* why: string literal */
{
    static uint64_t last_ms;
    uint64_t now = mono_ms();
    if (last_ms && now - last_ms < 5000ULL) return;
    last_ms = now;
    pthread_t t;
    if (pthread_create(&t, NULL, pcm_owner_scan, (void *)why) == 0) pthread_detach(t);
}

/* Stock navi guidance must not talk over CarPlay.  plughw:0,0 can be opened by one program only, so while the CarPlay
 * picture is in front the sink stays open (without the speaker mix) and AppNavi cannot start a prompt.  AppNavi itself
 * keeps running: nothing is frozen, screen changes and the reverse camera are not involved.  Off: DHCP_NAVI_MUTE=0. */
static int guard_cfg = 1;
static int guard_blocked;               /* a stock player (not AppNavi) owns the device: leave it alone until the next show */
static void awr_wake(void)
{
    if (!awr_started) return;
    pthread_mutex_lock(&awr_lock);
    pthread_cond_signal(&awr_cond);
    pthread_mutex_unlock(&awr_lock);
}
static int guard_wanted(void)
{
    if (!shown) { guard_blocked = 0; return 0; }
    return guard_cfg && host_app && phone_live && !bt_audio && test_rfd < 0 && !guard_blocked && cp_vol_get() > 0;
}

static void *awr_thread(void *arg)
{
    (void)arg;
    uint64_t guard_next_ms = 0, guard_scan_ms = 0, mix_retry_ms = 0;
    int awr_last_rate = 0, awr_last_ch = 0;
    unsigned guard_fails = 0;
    int guard_held = 0;                 /* the guard kept the sink open; let go at once when the picture leaves */
    int guard_unproven = 0;             /* sink was opened by the guard and has not survived 1 s yet */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -10);
    uint64_t playout_until_ms = 0;          /* estimated wall time when buffered pipe+ALSA audio finishes */
    uint64_t sink_open_ms = 0;
    uint64_t backoff_until_ms = 0;
    unsigned backoff_ms = 500;
    for (;;) {
        pthread_mutex_lock(&awr_lock);
        while (awr_cnt == 0 && !awr_close_req && !awr_quit) {
            if ((audio_fd >= 0 || mix_is_active() || (guard_cfg && host_app)) && test_rfd < 0) {
                struct timespec ts;
                cond_deadline(&ts, awr_mono, audio_fd >= 0 || mix_is_active() ? 100 : 250);
                if (pthread_cond_timedwait(&awr_cond, &awr_lock, &ts) == ETIMEDOUT) break;
            } else {
                pthread_cond_wait(&awr_cond, &awr_lock);
            }
        }
        if (awr_close_req) {
            awr_close_req = 0;
            awr_stream_mask = 0;
            guard_unproven = 0; guard_held = 0;
            pthread_mutex_unlock(&awr_lock);
            audio_sink_close_wait(sink_grace_ms());
            mix_set(0);
            playout_until_ms = 0;
            backoff_until_ms = 0;
            backoff_ms = 500;
            continue;
        }
        if (awr_cnt == 0) {
            if (awr_quit) { pthread_mutex_unlock(&awr_lock); break; }
            int release_wait = -1;
            int sink_dead = 0, guard = guard_wanted(), guard_open = 0;
            if (!guard && !guard_blocked) { guard_scan_ms = 0; guard_fails = 0; }
            if (audio_fd >= 0 && test_rfd < 0) {
                struct pollfd pfd = { audio_fd, POLLOUT, 0 };
                int pr = poll(&pfd, 1, 0);
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))) {
                    sink_dead = 1;
                } else {
                    uint64_t now = mono_ms();
                    uint64_t drained_ms = (playout_until_ms > 0) ? (playout_until_ms + 350ULL) : 0;
                    if (!guard && guard_held && now >= drained_ms && !mix_is_active()) {
                        release_wait = 0;       /* nothing audible is left: stock sounds get the device back now */
                        awr_stop_ms = 0; guard_held = 0;
                    } else if (guard) {        /* keep the device, but give the speaker mix back as soon as CarPlay is quiet */
                        guard_held = 1;
                        if (guard_unproven && now - sink_open_ms >= 1000ULL) {
                            guard_unproven = 0; guard_fails = 0;
                            lg("stock navi voice blocked (audio device held while CarPlay is shown)");
                        }
                        int stopped = awr_stop_ms != 0 && awr_stream_mask == 0 && now >= awr_stop_ms && now - awr_stop_ms >= AWR_STOP_GRACE_MS;
                        if (now >= drained_ms && mix_is_active() &&
                            (stopped || (now >= awr_last_pcm_ms && now - awr_last_pcm_ms >= AWR_IDLE_MS))) {
                            release_wait = -2;
                            awr_stop_ms = 0;
                        }
                    } else if (now >= drained_ms && now >= awr_last_pcm_ms && now - awr_last_pcm_ms >= AWR_IDLE_MS) {
                        release_wait = 200;
                        awr_stream_mask = 0;
                        lg("audio idle >= 2.0s -> releasing audio sink");
                    } else if (awr_stop_ms != 0 && awr_stream_mask == 0 &&
                               now >= drained_ms && now >= awr_stop_ms && now - awr_stop_ms >= AWR_STOP_GRACE_MS) {
                        release_wait = 400;
                        awr_stop_ms = 0;
                        vlg("audio stream stopped -> releasing audio sink");
                    }
                }
            } else if (audio_fd < 0 && test_rfd < 0 && mix_is_active()) {
                /* replacement sink failed to open: never leave Micom 0x70 mix stuck ON! */
                release_wait = 0;
            } else if (guard && audio_fd < 0) {
                uint64_t now = mono_ms();
                guard_open = now >= guard_next_ms && now >= backoff_until_ms;
            }
            pthread_mutex_unlock(&awr_lock);
            if (guard_open) {
                static int last_rate = 44100, last_ch = 2;
                if (awr_last_rate) { last_rate = awr_last_rate; last_ch = awr_last_ch; }
                guard_next_ms = mono_ms() + 500ULL;
                if (audio_sink_ensure(last_rate, last_ch) > 0) { sink_open_ms = mono_ms(); guard_unproven = 1; guard_held = 1; }
            } else if (sink_dead && guard_unproven) {   /* somebody else owns the device right now */
                char own[256];
                audio_sink_close_wait(0);
                mix_set(0);
                playout_until_ms = 0; guard_unproven = 0; guard_held = 0;
                own[0] = 0;             /* the /proc scan is not free on this CPU: at once on a new show, then once per second */
                if (guard_scan_ms == 0 || mono_ms() - guard_scan_ms >= 1000ULL) { pcm_owner_text(own, sizeof own); guard_scan_ms = mono_ms(); }
                if (own[0] && !strstr(own, "AppNavi(") && !strstr(own, "aplay(")) {
                    guard_blocked = 1;
                    lg("audio device belongs to%s: stock navi voice is not blocked this time", own);
                } else if (guard_fails++ == 0) lg("audio device busy (%s ), retrying", own);
                guard_next_ms = mono_ms() + (guard_fails > 20 ? 2000ULL : 300ULL);
            } else if (sink_dead) {
                uint64_t now = mono_ms();
                lg("audio sink closed while idle (EBUSY?), backing off %ums", backoff_ms);
                log_pcm_owner("sink closed");
                audio_sink_close_wait(0);
                mix_set(0);
                playout_until_ms = 0;
                if (sink_open_ms && now - sink_open_ms < 1000ULL) {
                    backoff_until_ms = now + backoff_ms;
                    if (backoff_ms < 1000) backoff_ms *= 2;
                } else {
                    backoff_ms = 500;
                }
            } else if (release_wait == -2) {
                mix_set(0);
                playout_until_ms = 0;
            } else if (release_wait >= 0) {
                audio_sink_close_wait(release_wait);
                mix_set(0);
                playout_until_ms = 0;
            }
            continue;
        }
        awr_item_t it = awr_q[awr_head];
        awr_q[awr_head].buf = NULL;
        if (awr_ms >= it.ms) awr_ms -= it.ms; else awr_ms = 0;
        awr_head = (awr_head + 1) % AWR_SLOTS;
        awr_cnt--;
        int drop_stale = (it.gen != awr_gen);
        awr_busy = 1;
        pthread_mutex_unlock(&awr_lock);

        if (drop_stale || bt_audio) {
            free(it.buf);
            pthread_mutex_lock(&awr_lock); awr_busy = 0; pthread_mutex_unlock(&awr_lock);
            continue;
        }
        int cur_vol = cp_vol_get();
        if (cur_vol <= 0) {
            /* Muted: close sink & release 0x70 immediately so AUX/radio is never ducked by silence */
            free(it.buf);
            if (audio_fd >= 0 || mix_is_active()) {
                audio_sink_close_wait(0);
                mix_set(0);
                playout_until_ms = 0;
            }
            pthread_mutex_lock(&awr_lock); awr_busy = 0; pthread_mutex_unlock(&awr_lock);
            continue;
        }
        uint64_t now = mono_ms();
        if (test_rfd < 0 && backoff_until_ms > 0 && now < backoff_until_ms) {
            /* Drop PCM during EBUSY backoff so we never storm fork/exec + Micom D-Bus */
            free(it.buf);
            pthread_mutex_lock(&awr_lock); awr_drops++; awr_busy = 0; pthread_mutex_unlock(&awr_lock);
            continue;
        }
        backoff_until_ms = 0;

        int orc = audio_sink_ensure(it.rate, it.ch);
        if (orc < 0) {
            mix_set(0);
            if (test_rfd < 0) {
                backoff_until_ms = now + backoff_ms;
                if (backoff_ms < 1000) backoff_ms *= 2;
            }
        } else {
            int lead_in = 0;
            awr_last_rate = it.rate; awr_last_ch = it.ch;
            /* second case: the guard kept the sink open with the mix off (a silent chunk does not turn it on) */
            if (orc > 0 || (mix_cmd && test_rfd < 0 && !it.silent && !mix_is_active() && now >= mix_retry_ms)) {
                int was_mix = mix_is_active();
                if (orc > 0) { sink_open_ms = now; guard_unproven = 0; }
                playout_until_ms = now;
                if (cp_vol_get() > 0) {
                    mix_set(1);
                    mix_retry_ms = mix_is_active() ? 0 : now + 2000ULL;     /* only a failed switch-on is throttled */
                    if (test_rfd < 0 && !was_mix && mix_is_active()) lead_in = 1;
                }
            }
            if (audio_fd >= 0) {
                int werr = 0;
                int muted_mid = 0;
                if (lead_in) {
                    /* 220ms lead-in silence absorbs Micom 0x70 ~221ms open delay (no clipped first syllable!) */
                    size_t fsz = (size_t)it.ch * 2U;
                    size_t zbytes = ((size_t)it.rate * fsz * 220U / 1000U);
                    zbytes -= (zbytes % fsz);
                    uint8_t zbuf[4096];
                    memset(zbuf, 0, sizeof zbuf);
                    size_t sent = 0;
                    while (sent < zbytes && !werr) {
                        if (cp_vol_get() <= 0) { muted_mid = 1; break; }
                        size_t n = zbytes - sent;
                        if (n > sizeof zbuf) n = sizeof zbuf;
                        werr = write_fd_timeout(audio_fd, zbuf, n, 1000);
                        sent += n;
                    }
                    if (!werr && !muted_mid) playout_until_ms += 220ULL;
                }
                cur_vol = cp_vol_get();
                if (muted_mid || cur_vol <= 0) {
                    audio_sink_close_wait(0);
                    mix_set(0);
                    playout_until_ms = 0;
                } else if (!werr) {
                    static unsigned long clip_tot, clip_logged;
                    if (cur_vol != 15) {
                        clip_tot += cp_vol_scale_s16((int16_t *)it.buf, it.len / 2, cur_vol);
                        if (clip_tot >= clip_logged + 50000UL) {
                            clip_logged = clip_tot;
                            vlg("cp-vol boost clipping samples=%lu (vol=%d/30)", clip_tot, cur_vol);
                        }
                    }
                    werr = write_fd_timeout(audio_fd, it.buf, it.len, 2000);
                    if (werr) {
                        guard_unproven = 0;
                        if (test_rfd < 0) log_pcm_owner("sink write failed");
                        lg("audio sink %s; closing (backoff %ums)", werr == -2 ? "stalled >2s" : "broken", backoff_ms);
                        audio_sink_close_wait(0);
                        mix_set(0);
                        playout_until_ms = 0;
                        if (test_rfd < 0) {
                            uint64_t nf = mono_ms();
                            backoff_until_ms = nf + backoff_ms;
                            if (sink_open_ms && nf - sink_open_ms < 1000ULL && backoff_ms < 1000) backoff_ms *= 2;
                            else backoff_ms = 500;
                        }
                    } else {
                        uint64_t nw = mono_ms();
                        if (sink_open_ms && nw - sink_open_ms >= 1000ULL) backoff_ms = 500;
                        if (!it.silent) {
                            if (playout_until_ms < nw) playout_until_ms = nw;
                            playout_until_ms += it.ms;
                        }
                    }
                } else {
                    lg("audio sink %s; closing (backoff %ums)", werr == -2 ? "stalled >2s" : "broken", backoff_ms);
                    if (test_rfd < 0) log_pcm_owner("lead-in write failed");
                    audio_sink_close_wait(0);
                    mix_set(0);
                    playout_until_ms = 0;
                    if (test_rfd < 0) {
                        uint64_t nf = mono_ms();
                        backoff_until_ms = nf + backoff_ms;
                        if (sink_open_ms && nf - sink_open_ms < 1000ULL && backoff_ms < 1000) backoff_ms *= 2;
                        else backoff_ms = 500;
                    }
                }
            }
        }
        free(it.buf);
        pthread_mutex_lock(&awr_lock);
        awr_busy = 0;
        pthread_mutex_unlock(&awr_lock);
    }
    audio_sink_close_wait(sink_grace_ms());
    mix_set(0);
    return NULL;
}

/* tests: wait (bounded) until all queued PCM has been written to the sink */
static void awr_wait_drained(int ms)
{
    if (!awr_started) return;
    uint64_t end = mono_ms() + (uint64_t)ms;
    for (;;) {
        pthread_mutex_lock(&awr_lock);
        int done = (awr_cnt == 0 && !awr_busy);
        pthread_mutex_unlock(&awr_lock);
        if (done || mono_ms() >= end) break;
        usleep(2000);
    }
}

/* mute (v=0): immediately drop queued PCM and request sink + 0x70 release without draining */
static void awr_mute_release(void)
{
    if (!awr_started) return;
    pthread_mutex_lock(&awr_lock);
    while (awr_cnt > 0) awr_drop_oldest_locked();
    awr_gen++;
    awr_close_req = 1;
    awr_stop_ms = 0;
    pthread_cond_signal(&awr_cond);
    pthread_mutex_unlock(&awr_lock);
}

/* unplug / disconnect / session end: forget queued PCM, invalidate any dequeued chunk, close sink + mix */
static void awr_flush_and_close(void)
{
    if (!awr_started) return;
    if (test_rfd >= 0) awr_wait_drained(3000);
    pthread_mutex_lock(&awr_lock);
    while (awr_cnt > 0) awr_drop_oldest_locked();
    awr_gen++;
    awr_stream_mask = 0;
    awr_close_req = 1;
    awr_stop_ms = 0;
    pthread_cond_signal(&awr_cond);
    pthread_mutex_unlock(&awr_lock);
}

static void awr_shutdown(void)
{
    if (!awr_started) return;
    pthread_mutex_lock(&awr_lock);
    while (awr_cnt > 0) awr_drop_oldest_locked();
    awr_quit = 1;
    pthread_cond_broadcast(&awr_cond);
    pthread_mutex_unlock(&awr_lock);
    pthread_join(awr_th, NULL);
    awr_started = 0;
}

/* ========================================================================
 * On-demand Mic thread: spawns cp-mic.sh ONLY during Siri / phone calls so
 * stock Bluetooth HFP and VR always have free access to Cirrus capture!
 * ===================================================================== */
#define MIC_OWN_CALL 1
#define MIC_OWN_SIRI 2
#define MIC_OWN_REC  4
static pthread_mutex_t mic_lock = PTHREAD_MUTEX_INITIALIZER;
static int mic_active;
static int mic_owners = 0;
static int mic_thread_live;     /* 1 while mic_worker() is executing */
static int mic_joinable;        /* 1 while mic_th still needs pthread_join() */
static pthread_t mic_th;
static int mic_pipe_fd = -1;
static pid_t mic_child_pid = -1;

static int mic_is_active(void)
{
    pthread_mutex_lock(&mic_lock);
    int a = mic_active;
    pthread_mutex_unlock(&mic_lock);
    return a;
}

static void kill_cp_mic_pg(pid_t pid, int sig)
{
    if (pid > 0 && kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

static void mic_log_diag(const char *msg)
{
    lg("%s", msg);
    if (test_rfd >= 0) return;
    const char *p = "/rw_data/dhcp/mic-diag.log";
    struct stat st;
    if (stat(p, &st) == 0 && st.st_size > 32768) {
        (void)rename(p, "/rw_data/dhcp/mic-diag.log.old");
    }
    FILE *f = fopen(p, "a");
    if (f) {
        fprintf(f, "[dhcp %.3f] %s\n", (double)mono_ms() / 1000.0, msg);
        fclose(f);
    }
}

static void *mic_worker(void *arg)
{
    (void)arg;
    int16_t acc_s16[512]; /* fixed 32ms frame = 512 S16LE mono samples (1024B, aligned int16_t!) */
    uint8_t *acc = (uint8_t *)acc_s16;
    size_t acc_len = 0;
    uint64_t start_ms = mono_ms();
    long first_pcm_ms = -1;
    unsigned long frames = 0, total_bytes = 0, send_errs = 0;
    unsigned long total_samples = 0, zero_samples = 0;
    uint64_t sum_sq = 0;
    int peak_abs = 0;

    for (;;) {
        pthread_mutex_lock(&mic_lock);
        int active = mic_active;
        int fd = mic_pipe_fd;
        pthread_mutex_unlock(&mic_lock);
        if (!active || fd < 0) break;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLIN | POLLHUP)) {
            ssize_t r = read(fd, acc + acc_len, sizeof(acc_s16) - acc_len);
            if (r <= 0) break;
            if (first_pcm_ms < 0) first_pcm_ms = (long)(mono_ms() - start_ms);
            acc_len += (size_t)r;
            if (acc_len == sizeof(acc_s16)) {
                for (size_t i = 0; i < 512; i++) {
                    int v = (int)acc_s16[i];
                    int av = v < 0 ? -v : v;
                    if (av > peak_abs) peak_abs = av;
                    if (av == 0) zero_samples++;
                    sum_sq += (uint64_t)av * (uint64_t)av;
                }
                total_samples += 512;
                total_bytes += sizeof(acc_s16);
                frames++;
                if (mic_is_active() && send_mic(acc_s16, 512) != 0) send_errs++;
                acc_len = 0;
            }
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) break;
    }
    if (mic_is_active() && acc_len >= 2) {
        /* Zero-pad partial EOF tail so every outgoing mic frame is strictly 1024B (32ms) */
        size_t ns = acc_len / 2;
        if (acc_len < sizeof(acc_s16)) memset(acc + acc_len, 0, sizeof(acc_s16) - acc_len);
        for (size_t i = 0; i < ns; i++) {
            int v = (int)acc_s16[i];
            int av = v < 0 ? -v : v;
            if (av > peak_abs) peak_abs = av;
            if (av == 0) zero_samples++;
            sum_sq += (uint64_t)av * (uint64_t)av;
        }
        total_samples += (unsigned long)ns;
        total_bytes += sizeof(acc_s16);
        frames++;
        if (send_mic(acc_s16, 512) != 0) send_errs++;
    }

    pthread_mutex_lock(&mic_lock);
    mic_active = 0;
    mic_thread_live = 0;
    int fd = mic_pipe_fd; mic_pipe_fd = -1;
    pid_t pid = mic_child_pid; mic_child_pid = -1;
    pthread_mutex_unlock(&mic_lock);
    if (fd >= 0) close(fd);
    int rc = -1;
    /* Give cp-mic.sh up to 200ms to finish IEC958 amixer restore before escalating signals */
    if (pid > 0) rc = reap_child_pg_rc(pid, 200);

    unsigned long rms = total_samples ? isqrt64(sum_sq / (uint64_t)total_samples) : 0;
    double zero_pct = total_samples ? ((double)zero_samples * 100.0 / (double)total_samples) : 100.0;
    char sbuf[256];
    snprintf(sbuf, sizeof sbuf,
             "cp-mic stats: frames=%lu bytes=%lu first_ms=%ld peak=%d rms=%lu zero=%.1f%% send_err=%lu rc=%d",
             frames, total_bytes, first_pcm_ms, peak_abs, rms, zero_pct, send_errs, rc);
    mic_log_diag(sbuf);
    return NULL;
}

static void cp_mic_stop_all(void)
{
    pthread_mutex_lock(&mic_lock);
    mic_owners = 0;
    mic_active = 0;
    kill_cp_mic_pg(mic_child_pid, SIGTERM);
    int was = mic_joinable;
    pthread_t th = mic_th;
    mic_joinable = 0;
    pthread_mutex_unlock(&mic_lock);
    if (was) pthread_join(th, NULL);
}

static void cp_mic_stop_owner(int owner)
{
    pthread_mutex_lock(&mic_lock);
    mic_owners &= ~owner;
    if (mic_owners != 0) {
        /* e.g. Siri-to-call handoff: SIRI_STOP arrived right after CALL_START -> keep mic alive! */
        pthread_mutex_unlock(&mic_lock);
        return;
    }
    mic_active = 0;
    kill_cp_mic_pg(mic_child_pid, SIGTERM);
    int was = mic_joinable;
    pthread_t th = mic_th;
    mic_joinable = 0;
    pthread_mutex_unlock(&mic_lock);
    if (was) pthread_join(th, NULL);
}

static void cp_mic_start_owner(int owner)
{
    if (cfg_boxmic == 2) lg("phone mic selected, but the dongle asked this side for mic audio (not sent)");
    if (!mic_cmd || cfg_boxmic) return;
    if (bt_audio) {
        static int bt_mic_logged;
        if (!bt_mic_logged) {
            bt_mic_logged = 1;
            lg("BT audio mode: skipping host mic capture (OEM HFP owns mic)");
        }
        return;
    }
    pthread_mutex_lock(&mic_lock);
    mic_owners |= owner;
    if (mic_thread_live && mic_active) {
        pthread_mutex_unlock(&mic_lock);
        return;
    }
    /* If a previous worker died early (EOF/error), join it cleanly before respawning! */
    int need_join = (!mic_thread_live && mic_joinable);
    pthread_t old_th = mic_th;
    if (need_join) mic_joinable = 0;
    pthread_mutex_unlock(&mic_lock);
    if (need_join) pthread_join(old_th, NULL);

    int pfd[2];
    if (pipe(pfd) != 0) return;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return; }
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
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    pthread_mutex_lock(&mic_lock);
    if (mic_owners == 0 || mic_thread_live) {
        pthread_mutex_unlock(&mic_lock);
        close(pfd[0]); (void)reap_child_pg_rc(pid, 200);
        return;
    }
    mic_pipe_fd = pfd[0];
    mic_child_pid = pid;
    mic_active = 1;
    mic_thread_live = 1;
    if (pthread_create(&mic_th, NULL, mic_worker, NULL) != 0) {
        mic_active = 0; mic_thread_live = 0; mic_pipe_fd = -1; mic_child_pid = -1;
        pthread_mutex_unlock(&mic_lock);
        close(pfd[0]); (void)reap_child_pg_rc(pid, 200);
        return;
    }
    mic_joinable = 1;
    pthread_mutex_unlock(&mic_lock);
}

/* ========================================================================
 * X11 window management: show the CarPlay picture only while the chosen stock app
 * (its WM_CLASS given with -D, e.g. the Media screen) is the front window, exactly as
 * aahu does. libX11 is loaded at run time; no X headers in the build.
 * ===================================================================== */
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
static int x_ignore_errors(void *d, void *e) { (void)d; (void)e; return 0; }

/* Dedicated non-blocking control sender so xwin_thread NEVER blocks on USB tx_lock during AppCamera scans! */
static pthread_mutex_t ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ctrl_cond = PTHREAD_COND_INITIALIZER;
static int ctrl_pend_focus = -1;   /* -1 = none, 0 = C_VFOCUS_REL, 1 = C_VFOCUS_REQ */
static int ctrl_pend_frame = 0;
static int ctrl_quit = 0;
static pthread_t ctrl_th;

static void ctrl_post(int focus_val, int req_frame)
{
    pthread_mutex_lock(&ctrl_lock);
    if (focus_val >= 0) ctrl_pend_focus = focus_val;
    if (req_frame) ctrl_pend_frame = 1;
    pthread_cond_signal(&ctrl_cond);
    pthread_mutex_unlock(&ctrl_lock);
}

static void *ctrl_tx_thread(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&ctrl_lock);
        while (ctrl_pend_focus < 0 && !ctrl_pend_frame && !ctrl_quit) {
            pthread_cond_wait(&ctrl_cond, &ctrl_lock);
        }
        int fv = ctrl_pend_focus; ctrl_pend_focus = -1;
        int rf = ctrl_pend_frame; ctrl_pend_frame = 0;
        int quit = ctrl_quit;
        pthread_mutex_unlock(&ctrl_lock);
        if (quit) break;
        if (session_live) {
            /* Verified on CarLinkit CPC200-CCPA (A15W): 501 gives screen back to CarPlay (phase 8 streaming),
             * while 500 takes focus away and halts/wedged the dongle stream! Never send 500 on hide;
             * instead discard hidden frames locally and send 501 + 80ms + C_FRAME(12) on show. */
            if (fv > 0) {
                send_command(C_VFOCUS_GIVE);
                if (rf) { usleep(80000); send_command(C_FRAME); }
            } else if (rf) {
                send_command(C_FRAME);
            }
        }
    }
    return NULL;
}

static void ctrl_shutdown(void)
{
    if (!ctrl_started) return;
    pthread_mutex_lock(&ctrl_lock);
    ctrl_quit = 1;
    pthread_cond_broadcast(&ctrl_cond);
    pthread_mutex_unlock(&ctrl_lock);
    pthread_join(ctrl_th, NULL);
    ctrl_started = 0;
}

/* set visibility: toggle CarPlay video focus asynchronously (xwin_thread NEVER blocks on USB tx_lock!).
 * Hiding is AppCamera-critical: picture marked hidden, touch grab dropped, decoder killed IMMEDIATELY! */
static void set_shown(int on)
{
    static int last = -1;
    if (on == last) return;
    last = on;
    if (!on) {
        shown = 0;
        v_stats_reset = 1;
        if (touch_grab && touch_fd >= 0) ioctl(touch_fd, EVIOCGRAB, 0);
        vwr_flush_and_close_mode(1);
        awr_wake();
    } else {
        int want_frame = 0;
        pthread_mutex_lock(&vwr_lock);
        shown = 1;
        vwr_hidden = 0;
        v_recover_gap_ms = 1500ULL;
        vwr_await_idr_locked();
        v_idr_urgent = 1;
        if (session_live && phone_live) want_frame = vwr_idr_request_due_locked(mono_ms());
        pthread_cond_signal(&vwr_not_empty);
        pthread_mutex_unlock(&vwr_lock);
        v_stats_reset = 1;
        if (touch_grab && touch_fd >= 0) ioctl(touch_fd, EVIOCGRAB, 1);
        ctrl_post(1, want_frame);
        awr_wake();
    }
    lg("CarPlay screen %s", on ? "shown (501 focus + IDR requested)" : "hidden (decoder released)");
}

static void *xwin_thread(void *arg)
{
    (void)arg;
    void *l = dlopen("libX11.so.6", RTLD_NOW);
    if (!l) { lg("X: no libX11 (%s), CarPlay screen always shown", dlerror()); set_shown(1); return NULL; }
#define S(f) *(void **)&X.f = dlsym(l, "X" #f); if (!X.f) { lg("X: missing X" #f); return NULL; }
    S(OpenDisplay) S(DefaultRootWindow) S(QueryTree) S(GetWindowAttributes) S(GetClassHint)
    S(FetchName) S(Free) S(MapRaised) S(UnmapWindow) S(Sync) S(SetErrorHandler)
#undef S
    X.SetErrorHandler(x_ignore_errors);
    void *d = NULL;
    int last_host = -1;
    while (g_running) {
        if (!d && !(d = X.OpenDisplay(NULL))) { sleep(2); continue; }
        XID_ root = X.DefaultRootWindow(d), r, p, *kids = NULL; unsigned n = 0;
        int host_up = 0, camera_up = 0; XID_ video = 0; int video_viewable = 0, video_top = 0;
        if (X.QueryTree(d, root, &r, &p, &kids, &n)) {
            for (unsigned i = 0; i < n; i++) {        /* bottom -> top */
                XWinAttr_ a; if (!X.GetWindowAttributes(d, kids[i], &a)) continue;
                int viewable = a.map_state == 2;      /* IsViewable */
                char *name = NULL; X.FetchName(d, kids[i], &name);
                if (name && !strncmp(name, "gst-launch", 10)) { video = kids[i]; video_viewable = viewable; video_top = 1; }
                else if (viewable && a.width >= 1280 && a.height >= 720) video_top = 0;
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
        int want = host_up && !camera_up;
        if (video) {
            if (want && (!video_viewable || !video_top)) X.MapRaised(d, video);
            if (!want && video_viewable) X.UnmapWindow(d, video);
            X.Sync(d, 0);
        }
        /* set_shown(want) directly: prevents spurious hide/show bounce on rc=31 decoder restarts & allows standalone -D! */
        set_shown(want);
        usleep(300000);
    }
    return NULL;
}

/* ========================================================================
 * Touch input: evdev device -> CarPlay touch (0x05). Coordinates normalised 0..1.
 * ===================================================================== */

static void *touch_thread(void *arg)
{
    (void)arg;
    const char *tb = strrchr(touch_dev, '/');
    tb = tb ? tb + 1 : touch_dev;
    if (!strcmp(tb, "event1") || !strcmp(tb, "event2")) {
        lg("touch: REFUSING to open/grab DIS hardkey/jog device %s", touch_dev);
        return NULL;
    }
    int fd = open(touch_dev, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { lg("touch: cannot open %s: %s", touch_dev, strerror(errno)); return NULL; }
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    struct input_absinfo ax = { 0 }, ay = { 0 };
    ioctl(fd, EVIOCGABS(ABS_X), &ax); ioctl(fd, EVIOCGABS(ABS_Y), &ay);
    if (ax.maximum <= ax.minimum) ax.maximum = ax.minimum + 1;
    if (ay.maximum <= ay.minimum) ay.maximum = ay.minimum + 1;
    touch_fd = fd;
    /* the touch device is only grabbed while the CarPlay picture is shown (set_shown() follows it) */
    int grabbed_now = 0;
    if (touch_grab && shown) {
        if (ioctl(fd, EVIOCGRAB, 1)) lg("touch: grab failed: %s", strerror(errno));
        else grabbed_now = 1;
    }
    lg("touch %s: x %d..%d y %d..%d%s", touch_dev, ax.minimum, ax.maximum, ay.minimum, ay.maximum,
       grabbed_now ? " (grabbed)" : "");
    int rx = 0, ry = 0, down = 0, was = 0, moved = 0;
    struct input_event e;
    while (read(fd, &e, sizeof e) == (ssize_t)sizeof e) {
        if (e.type == EV_ABS && e.code == ABS_X) { rx = e.value; moved = 1; }
        else if (e.type == EV_ABS && e.code == ABS_Y) { ry = e.value; moved = 1; }
        else if (e.type == EV_KEY && (e.code == BTN_TOUCH || e.code == BTN_LEFT)) down = e.value != 0;
        else if (e.type == EV_SYN && e.code == SYN_REPORT) {
            float xn = (float)(rx - ax.minimum) / (ax.maximum - ax.minimum);
            float yn = (float)(ry - ay.minimum) / (ay.maximum - ay.minimum);
            /* while hidden the stock UI owns the touches; never leave a press open */
            int live = session_live && (!host_app || shown);
            if (!live) down = 0;
            if (session_live && (shown || was)) {
                if (down && !was)       send_touch(TOUCH_DOWN, xn, yn);
                else if (!down && was)  send_touch(TOUCH_UP, xn, yn);
                else if (down && moved) send_touch(TOUCH_MOVE, xn, yn);
            }
            was = down; moved = 0;
        }
    }
    touch_fd = -1;
    close(fd);
    return NULL;
}

/* -P FIFO: touches/buttons from a test viewer, one line each:
 *   "t <action> <xnorm> <ynorm>"  action 0 down / 1 up / 2 move, coords 0..1
 *   "c <command-id>"              send a raw Command (e.g. 200 home, 5 siri)
 */
static void *fifo_thread(void *arg)
{
    (void)arg;
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -5);
    int touch_held = 0;
    for (; g_running; ) {
        FILE *f = fopen(touch_fifo, "r");
        if (!f) { lg("fifo: cannot open %s: %s", touch_fifo, strerror(errno)); sleep(1); continue; }
        fcntl(fileno(f), F_SETFD, FD_CLOEXEC);
        char line[128];
        while (fgets(line, sizeof line, f)) {
            if (line[0] == 'n' && line[1] == ' ') {
                int nv = atoi(line + 2);
                cfg_night = nv ? 1 : 0;
                if (session_live) send_command(cfg_night ? C_NIGHT_ON : C_NIGHT_OFF);
                continue;
            }
            if (line[0] == 'v' && line[1] == ' ') {
                /* Independent CP SW volume (0..30): handled BEFORE session_live gate for startup sync! */
                cp_vol_set(atoi(line + 2));
                continue;
            }
            if (!session_live) { touch_held = 0; continue; }
            int a, cmd; float x, y;
            if (sscanf(line, "t %d %f %f", &a, &x, &y) == 3) {
                int act = a == 0 ? TOUCH_DOWN : a == 1 ? TOUCH_UP : TOUCH_MOVE;
                if (shown) {
                    send_touch(act, x, y);
                    touch_held = (a != 1);
                } else if (a == 1 && touch_held) {
                    send_touch(TOUCH_UP, x, y);
                    touch_held = 0;
                }
            } else if (sscanf(line, "c %d", &cmd) == 1) {
                send_command(cmd);
            }
        }
        touch_held = 0;
        fclose(f);
    }
    return NULL;
}

/* ========================================================================
 * Receive handlers
 * ===================================================================== */
static void handle_video(const uint8_t *p, uint32_t n)
{
    static unsigned long v_rx, v_frames, v_bytes;
    static uint64_t v_win_ms;
    if (n <= 20) return;
    /* 20-byte sub-header: width,height,flags,length,unknown; then H.264 Annex-B */
    const uint8_t *nal = p + 20; uint32_t nlen = n - 20;
    if (!video_cmd) {
        write_all(1, nal, nlen);               /* default: stdout */
        return;
    }
    if (!vwr_started) return;
    if (test_rfd >= 0) {                       /* tests: the NAL bytes reach the sink verbatim */
        vwr_enqueue_raw(nal, nlen);
        return;
    }

    if (v_stats_reset) {
        v_stats_reset = 0;
        v_rx = v_frames = v_bytes = 0;
        v_win_ms = 0;
        pthread_mutex_lock(&vwr_lock);
        v_wr_sum_ms = v_wr_max_ms = v_wr_cnt = 0;      /* NOT v_drops: no drop may go unreported */
        pthread_mutex_unlock(&vwr_lock);
    }
    nal_info_t ni;
    h264_classify_annexb(nal, nlen, &ni.idr, &ni.sps, &ni.pps, &ni.vcl, &ni.nonref);
    pthread_mutex_lock(&vwr_lock);
    int res = vwr_enqueue_locked(nal, nlen, &ni);
    pthread_mutex_unlock(&vwr_lock);
    /* send_command() takes tx_lock: only ever called with vwr_lock released */
    if ((res & VWR_REQ_IDR) && session_live) send_command(C_FRAME);
    if (res & VWR_OVERFLOW) lg("video queue full (%d slots) -> waiting cleanly for next IDR", VWR_SLOTS);

    uint64_t now = mono_ms();
    if (!v_win_ms) v_win_ms = now;
    v_rx++;
    if (res & VWR_QUEUED) { v_frames++; v_bytes += (unsigned long)nlen; }
    uint64_t dt_ms = now >= v_win_ms ? (now - v_win_ms) : 0;
    if (dt_ms >= 5000) {
        double fps = (double)v_frames * 1000.0 / (double)dt_ms;
        double kbps = (double)v_bytes * 8.0 / (double)dt_ms;
        pthread_mutex_lock(&vwr_lock);
        unsigned long avg_wr = v_wr_cnt ? (v_wr_sum_ms / v_wr_cnt) : 0;
        unsigned long max_wr = v_wr_max_ms;
        unsigned long drops = v_drops, drops_sess = v_drops_sess;
        int qlen = vwr_cnt;
        v_wr_sum_ms = v_wr_max_ms = v_wr_cnt = v_drops = 0;
        pthread_mutex_unlock(&vwr_lock);
        lg("video stats: fps=%.1f frames=%lu rx=%lu kbps=%.0f wr=%lu/%lums q=%d drops=%lu (session %lu)",
           fps, v_frames, v_rx, kbps, avg_wr, max_wr, qlen, drops, drops_sess);
        v_win_ms = now; v_rx = 0; v_frames = 0; v_bytes = 0;
    }
}

static void handle_audio(const uint8_t *p, uint32_t n)
{
    if (n < 12) return;
    uint32_t dt = get_u32(p + 0);
    float vol_f = 0.0f;
    memcpy(&vol_f, p + 4, 4);
    uint32_t atype = get_u32(p + 8);
    uint32_t rest = n - 12;
    if (rest == 1) {
        int cmd = (int8_t)p[12];
        const char *name = "?";
        switch (cmd) {
            case AC_OUT_START:   name="out-start";   if (!bt_audio) awr_note_start(AWR_STREAM_OUT);   break;
            case AC_OUT_STOP:    name="out-stop";    if (!bt_audio) awr_note_stop(AWR_STREAM_OUT);    break;
            case AC_IN_CONFIG: {
                int ir, ic; audio_fmt(dt, &ir, &ic);
                name="in-config";
                lg("audio cmd in-config (dt %u -> %dHz %dch type=%u)", dt, ir, ic, atype);
                return;
            }
            case AC_CALL_START:  name="call-start";  cp_mic_start_owner(MIC_OWN_CALL); break;
            case AC_CALL_STOP:   name="call-stop";   cp_mic_stop_owner(MIC_OWN_CALL);  break;
            case AC_NAVI_START:  name="navi-start";  if (!bt_audio) awr_note_start(AWR_STREAM_NAVI);  break;
            case AC_NAVI_STOP:   name="navi-stop";   if (!bt_audio) awr_note_stop(AWR_STREAM_NAVI);   break;
            case AC_SIRI_START:  name="siri-start";  cp_mic_start_owner(MIC_OWN_SIRI); break;
            case AC_SIRI_STOP:   name="siri-stop";   cp_mic_stop_owner(MIC_OWN_SIRI);  break;
            case AC_MEDIA_START: name="media-start"; if (!bt_audio) awr_note_start(AWR_STREAM_MEDIA); break;
            case AC_MEDIA_STOP:  name="media-stop";  if (!bt_audio) awr_note_stop(AWR_STREAM_MEDIA);  break;
            case AC_ALERT_START: name="alert-start"; if (!bt_audio) awr_note_start(AWR_STREAM_ALERT); break;
            case AC_ALERT_STOP:  name="alert-stop";  if (!bt_audio) awr_note_stop(AWR_STREAM_ALERT);  break;
        }
        vlg("audio cmd %s (dt %u type=%u vol=%.2f)", name, dt, atype, (double)vol_f);
        return;
    }
    if (rest == 4) {
        uint32_t dur = get_u32(p + 12);
        vlg("audio volumeDuration (dt=%u type=%u vol=%.2f dur=%u)", dt, atype, (double)vol_f, dur);
        return;
    }
    if (bt_audio) {
        /* C-level enforcement: NEVER play local PCM or open 0x70 mix in BT Direct mode (zero echo!) */
        static unsigned long bt_pcm_pkts, bt_pcm_bytes;
        static uint64_t bt_pcm_log_ms;
        bt_pcm_pkts++;
        bt_pcm_bytes += (unsigned long)rest;
        uint64_t now = mono_ms();
        if (bt_pcm_pkts == 1 || (now >= bt_pcm_log_ms && now - bt_pcm_log_ms >= 5000ULL)) {
            bt_pcm_log_ms = now;
            lg("BT mode: suppressed residual USB PCM pkts=%lu bytes=%lu (dt=%u type=%u)",
               bt_pcm_pkts, bt_pcm_bytes, dt, atype);
        }
        return;
    }
    /* PCM samples: S16LE, rate/ch from decodeType; queued for awr_thread, never written here */
    int rate, ch; audio_fmt(dt, &rate, &ch);
    awr_enqueue(p + 12, rest, rate, ch);
}

/* ---- -N: HUD.  CarPlay route data -> the SAME text lines Android Auto feeds to aa-hud.py (status / mturn /
 * mdist / reset), so arrows, distance, CAN whitelist and stock-navi priority all stay in that one proven helper.
 * The pipe is O_NONBLOCK: a slow helper can never stall the USB RX thread. ---- */
static const char *hud_cmd;
static int hud_fd = -1;
static pid_t hud_pid = -1;
static int hud_resync;                  /* a line was lost: send status + turn again with the next route message */

static void hud_open(void)
{
    if (!hud_cmd || hud_fd >= 0) return;
    static uint64_t last_try;
    uint64_t now = mono_ms();
    if (last_try && now - last_try < 5000) return;      /* a helper that dies at once must not be respawned per message */
    last_try = now;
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
    if (hud_fd < 0) { hud_resync = 1; return; }
    char buf[1024];
    va_list ap; va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n <= 0 || n >= (int)sizeof buf) return;
    ssize_t w = write(hud_fd, buf, (size_t)n);
    if (w != n) hud_resync = 1;
    if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        lg("hud helper pipe broken (%s)", strerror(errno));
        close(hud_fd); hud_fd = -1;
        if (hud_pid > 0) { (void)reap_child_pg_rc(hud_pid, 0); hud_pid = -1; }
    }
}

/* CarPlay maneuver number (CPManeuverType 0..53) -> Android Auto maneuver number used by aa-hud.py.
 * Korea drives on the right: undirected U-turn = left, undirected exit = right, roundabout = counterclockwise. */
#define MAN_NONE 255
static const uint8_t cp_to_aa_man[54] = {
    MAN_NONE, 7, 8, 36, 11, 36, 45, 46, 24, 29, /*  0 none (no arrow), left, right, straight, U-turn, follow road, roundabout in/out, exit, on-ramp */
    39, 36, 39,  3,  4, 37, 37, 37, 11, 34,     /* 10 end, proceed, arrived, keep L/R, ferry x3, U-turn to route, roundabout U-turn */
     7,  8, 23, 24, 41, 42, 11, 39,             /* 20 road end L/R, exit L/R, arrived L/R, U-turn when possible, end of directions */
    34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34, 34,     /* 28..46 roundabout, exit 1..19 */
     9, 10,  5,  6, MAN_NONE, 25, 26            /* 47 sharp L/R, slight L/R, change highway (side not told: no arrow), L, R */
};

static struct {
    int status, man;                            /* -1 = not known yet */
    long dist;
    uint64_t man_ms, dist_ms;                   /* arrival time of the last maneuver / distance message */
    char road[256];                             /* hex of UTF-8, "-" = none */
    int dist_up;                /* the distance has jumped up and no turn has claimed it yet */
    int dist_valid;             /* 1 once a distance belonging to the current maneuver has been received */
    char dest[256], eta[256];
    long dest_m, dest_sec;
} hn = { -1, -1, 0, 0, 0, "-", 0, 0, "-", "-", -1, -1 };

static struct {
    char song[256], artist[256], app[256];
    long dur;
    int time_ms;
} cm = { "-", "-", "-", -1, 0 };

static void hud_media_forget(void)
{
    strcpy(cm.song, "-"); strcpy(cm.artist, "-"); strcpy(cm.app, "-");
    cm.dur = -1; cm.time_ms = 0;
}

static void hud_nav_forget(void)
{
    hn.man = -1; hn.dist = 0; hn.dist_up = 0; hn.dist_valid = 0; hn.man_ms = hn.dist_ms = 0;
    strcpy(hn.road, "-"); strcpy(hn.dest, "-"); strcpy(hn.eta, "-");
    hn.dest_m = -1; hn.dest_sec = -1;
}

static void hud_nav_reset(void)
{
    hn.status = -1; hud_nav_forget(); hud_media_forget();
    if (hud_fd >= 0) hud_send("reset\n");
}

/* Value of "key" in a flat JSON object. A quote inside a string is always escaped, so "key" cannot match there. */
static const char *json_val(const char *j, const char *key)
{
    size_t kl = strlen(key);
    for (const char *s = j; (s = strchr(s, '"')) != NULL; s++) {
        if (strncmp(s + 1, key, kl) != 0 || s[1 + kl] != '"') continue;
        const char *q = s + kl + 2;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        if (*q != ':') continue;
        q++;
        while (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n') q++;
        return q;
    }
    return NULL;
}

static int json_int(const char *j, const char *key, long *out)
{
    const char *v = json_val(j, key);
    if (!v) return 0;
    if (*v == '"') v++;
    char *e; long x = strtol(v, &e, 10);
    if (e == v) return 0;
    *out = x;
    return 1;
}

static int json_hex4(const char *s, unsigned *out)
{
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i]; unsigned d;
        if (c >= '0' && c <= '9') d = (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (unsigned)(c - 'a') + 10;
        else if (c >= 'A' && c <= 'F') d = (unsigned)(c - 'A') + 10;
        else return 0;
        v = v * 16 + d;
    }
    *out = v;
    return 1;
}

/* String value as hex of UTF-8 ("-" when empty). Whole characters only, at most 120 bytes. */
static int json_str_hex(const char *j, const char *key, char *dst, size_t dsz)
{
    static const char hx[] = "0123456789abcdef";
    const char *v = json_val(j, key);
    if (!v || *v != '"') return 0;
    size_t o = 0;
    for (v++; *v && *v != '"'; ) {
        uint8_t u[4]; int n = 0;
        if (*v == '\\') {
            unsigned c;
            v++;
            if (!*v) break;
            if (*v == 'u') {
                unsigned lo;
                if (!json_hex4(v + 1, &c)) break;
                v += 5;
                if (c >= 0xD800 && c < 0xDC00 && v[0] == '\\' && v[1] == 'u' && json_hex4(v + 2, &lo) && lo >= 0xDC00 && lo < 0xE000) {
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00); v += 6;
                }
                if (c >= 0xD800 && c < 0xE000) continue;        /* half of a pair */
            } else { c = strchr("nrtbf", *v) ? ' ' : (unsigned char)*v; v++; }
            if (c < 0x80) u[n++] = (uint8_t)c;
            else if (c < 0x800) { u[n++] = (uint8_t)(0xC0 | (c >> 6)); u[n++] = (uint8_t)(0x80 | (c & 63)); }
            else if (c < 0x10000) { u[n++] = (uint8_t)(0xE0 | (c >> 12)); u[n++] = (uint8_t)(0x80 | ((c >> 6) & 63)); u[n++] = (uint8_t)(0x80 | (c & 63)); }
            else { u[n++] = (uint8_t)(0xF0 | (c >> 18)); u[n++] = (uint8_t)(0x80 | ((c >> 12) & 63)); u[n++] = (uint8_t)(0x80 | ((c >> 6) & 63)); u[n++] = (uint8_t)(0x80 | (c & 63)); }
        } else {
            u[n++] = (uint8_t)*v++;
            while (n < 4 && ((uint8_t)*v & 0xC0) == 0x80) u[n++] = (uint8_t)*v++;
        }
        if (o + (size_t)n * 2 + 1 > dsz || o + (size_t)n * 2 > 240) break;
        for (int i = 0; i < n; i++) { dst[o++] = hx[u[i] >> 4]; dst[o++] = hx[u[i] & 15]; }
    }
    if (!o) dst[o++] = '-';
    dst[o] = 0;
    return 1;
}

/* One NaviJSON message. Updates are partial: a missing key means "unchanged". */
static void hud_nav_json(const uint8_t *p, size_t n)
{
    if (!hud_cmd || n == 0 || n > 262144) return;
    char *j = malloc(n + 1);
    if (!j) return;
    memcpy(j, p, n); j[n] = 0;
    long v; char road[256];
    if (json_int(j, "NaviStatus", &v) && (int)v != hn.status) {
        lg("hud: route status %d -> %ld", hn.status, v);
        if (v == 1) { hud_send("status 1\n"); hn.status = 1; }
        else {
            hud_send("status 0\n");
            hn.status = (int)v; hud_nav_forget();
        }
    }
    if (hn.status != 1 && hn.status != -1) { free(j); return; } /* stopped: wait for status 1 (-1 = not told yet) */
    int resync = hud_resync;
    if (resync) { hud_resync = 0; hud_send("status 1\n"); }
    int has_road = json_str_hex(j, "NaviRoadName", road, sizeof road);
    int has_man = json_int(j, "NaviManeuverType", &v);
    int prev_man = hn.man;
    uint64_t now = mono_ms();
    if (has_man) {
        /* The dongle may send the turn after the next one right behind the current one (public CPC200-CCPA notes:
         * same burst, < 50 ms). It is only a preview: keep the current arrow. */
        int preview = hn.man >= 0 && hn.man_ms && now - hn.man_ms < 50;
        if (preview) { vlg("hud: preview maneuver %ld ignored", v); free(j); return; }   /* its distance is not ours either */
        hn.man_ms = now;        /* accepted turns only: a preview must not extend the window */
        hn.man = (v < 0 || v > 53 || cp_to_aa_man[v] == MAN_NONE) ? -1 : (int)v;
        if (hn.man < 0) {       /* never guess a direction: take the old arrow off and wait for the next turn */
            lg("hud: maneuver %ld has no known direction, arrow removed", v);
            hud_send("status 3\n");
        }
    }
    if (has_road) strcpy(hn.road, road);
    int has_dist = json_int(j, "NaviRemainDistance", &v) && v >= 0;
    if (has_dist) {
        if (v > hn.dist) hn.dist_up = 1;
        hn.dist = v; hn.dist_ms = now; hn.dist_valid = 1;
    }
    /* At a turn change the new distance (a jump up) comes before the new maneuver: show both together at once.
     * Without that jump the last distance belongs to the old turn and is not used again. */
    else if (has_man && hn.dist_up && now - hn.dist_ms < 2000) {
        has_dist = 1;
        hn.dist_valid = 1;
    } else if (has_man && hn.man != prev_man) {
        hn.dist_valid = 0;
    }
    if (has_man) hn.dist_up = 0;
    char dest[256], eta[256];
    int has_dest = (json_str_hex(j, "NaviDestinationName", dest, sizeof dest) ||
                    json_str_hex(j, "NaviDestName", dest, sizeof dest));
    if (has_dest) strcpy(hn.dest, dest);
    int has_eta = json_str_hex(j, "NaviEta", eta, sizeof eta);
    if (has_eta) strcpy(hn.eta, eta);
    long vdm = -1, vds = -1;
    int has_dm = (json_int(j, "NaviDistanceToDestination", &vdm) ||
                  json_int(j, "NaviDestRemainDistance", &vdm) ||
                  json_int(j, "NaviDestinationDistance", &vdm));
    if (has_dm && vdm >= 0) hn.dest_m = vdm;
    int has_ds = (json_int(j, "NaviTimeToDestination", &vds) ||
                  json_int(j, "NaviDestRemainTime", &vds) ||
                  json_int(j, "NaviDestinationTime", &vds));
    if (has_ds && vds >= 0) hn.dest_sec = vds;
    if ((has_man || has_road || has_dest || resync) && hn.man >= 0)
        hud_send("mturn %d 0 0 %s - %s\n", cp_to_aa_man[hn.man], hn.road, hn.dest);
    if ((has_dist || ((has_dm || has_ds || has_eta) && hn.dist_valid)) && hn.man >= 0)
        hud_send("mdist %ld 0 %ld %ld 0 - %s\n", hn.dist, hn.dest_m, hn.dest_sec, hn.eta);
    free(j);
}

/* Forward CarPlay media JSON (T_MEDIA type=1) to aa-hud.py for cluster iPod media display (0x114 + 0x48F). */
static void hud_media_json(const uint8_t *p, size_t n)
{
    if (!hud_cmd || n == 0 || n > 65536) return;
    char *j = malloc(n + 1);
    if (!j) return;
    memcpy(j, p, n); j[n] = 0;
    char song[256], artist[256], app[256];
    int has_song = json_str_hex(j, "MediaSongName", song, sizeof song);
    int has_art  = json_str_hex(j, "MediaArtistName", artist, sizeof artist);
    int has_app  = json_str_hex(j, "MediaAPPName", app, sizeof app);
    if (has_song) strcpy(cm.song, song);
    if (has_art)  strcpy(cm.artist, artist);
    if (has_app)  strcpy(cm.app, app);
    long dur = -1, ptime = -1, pstat = -1;
    int has_dur  = json_int(j, "MediaSongDuration", &dur);
    int has_pt   = json_int(j, "MediaSongPlayTime", &ptime);
    /* Support both LIVI/CPC200-CCPA captured key ("MediaPlayStatus") and alias ("MediaSongPlayStatus") */
    int has_pst  = (json_int(j, "MediaPlayStatus", &pstat) ||
                    json_int(j, "MediaSongPlayStatus", &pstat));
    /* CarLinkit dongles report duration/playtime in ms on modern firmwares (normal songs < 3600s, >= 4000ms) */
    if ((has_dur && dur > 3600) || (has_pt && ptime > 3600)) cm.time_ms = 1;
    if (cm.time_ms) {
        if (has_dur && dur > 0) dur /= 1000;
        if (has_pt && ptime > 0) ptime /= 1000;
    }
    if (has_dur && dur >= 0) cm.dur = dur;
    if ((has_song || has_art || has_dur) && (strcmp(cm.song, "-") != 0 || strcmp(cm.artist, "-") != 0)) {
        hud_send("mmeta %s %s %s %ld\n", cm.song, cm.artist, cm.app, cm.dur);
    }
    if (has_pst || has_pt || has_app) {
        /* Map CarLinkit MediaPlayStatus (1=playing, 0=paused) -> AA convention (2=PLAYING, 3=PAUSED) */
        int st = -1;
        if (has_pst) st = (pstat == 1) ? 2 : 3;
        hud_send("mstat %d %ld %s\n", st, has_pt ? ptime : -1L, cm.app);
    }
    free(j);
}

static void handle_media(const uint8_t *p, uint32_t n)
{
    if (n < 4) return;
    uint32_t type = get_u32(p);
    if (type == 1 && n > 5) {
        /* JSON (drop trailing NUL) */
        size_t jlen = n - 4;
        while (jlen > 0 && p[4 + jlen - 1] == '\0') jlen--;
        lg("media: %.*s", (int)jlen, (const char *)(p + 4));
        hud_media_json(p + 4, jlen);
    } else if (type == 3) {
        vlg("media: album cover %u bytes", n - 4);
    } else if (type == 200 && n > 4) {
        /* CarPlay NaviMetaData JSON */
        hud_nav_json(p + 4, n - 4);
        static unsigned long navi_msgs;     /* about one per second while guiding: log the first 80, then 1 in 60 */
        navi_msgs++;
        int mlen = (n - 4 > 512) ? 512 : (int)(n - 4);
        while (mlen > 0 && p[4 + mlen - 1] == '\0') mlen--;
        if (navi_msgs <= 80 || navi_msgs % 60 == 0)
            lg("media navi(200) #%lu: %.*s", navi_msgs, mlen, (const char *)(p + 4));
    } else {
        vlg("media: subtype=%u len=%u", type, n - 4);
    }
}

static void handle_message(uint32_t type, const uint8_t *p, uint32_t n)
{
    switch (type) {
        case T_VIDEO:    handle_video(p, n); break;
        case T_AUDIO:    handle_audio(p, n); break;
        case T_MEDIA:    handle_media(p, n); break;
        case T_CLUSTER:  vlg("cluster msg len=%u", n); break;
        case T_PLUGGED:
            lg("phone plugged (type %u%s)", n>=4?get_u32(p):0, n==8?", wifi":"");
            video_session_reset();
            phone_live = 1;
            send_command(cfg_night ? C_NIGHT_ON : C_NIGHT_OFF);
            if (bt_audio) send_command(C_AUDIO_ON);
            pthread_mutex_lock(&vwr_lock);
            v_plug_ms = mono_ms();
            v_recover_gap_ms = 1500ULL;
            if (shown) {
                v_last_idr_req_ms = v_plug_ms;
                v_wait_idr_ms = v_plug_ms;
                v_idr_pulsed_once = 1;
                v_idr_urgent = 0;
            }
            pthread_cond_signal(&vwr_not_empty);
            pthread_mutex_unlock(&vwr_lock);
            if (shown) {
                if (ctrl_started) ctrl_post(1, 1);
                else { send_command(C_VFOCUS_GIVE); send_command(C_FRAME); }
            }
            break;
        case T_UNPLUGGED:
            lg("phone unplugged");
            hud_nav_reset();
            phone_live = 0;
            cp_mic_stop_all();
            awr_flush_and_close();
            if (test_rfd < 0) vwr_flush_and_close_mode(-1);
            break;
        case T_DISCONNECT:
        case T_CLOSE:
            lg("phone disconnected (%02x)", type);
            hud_nav_reset();
            phone_live = 0;
            cp_mic_stop_all();
            awr_flush_and_close();
            if (test_rfd < 0) vwr_flush_and_close_mode(-1);
            break;
        case T_PHASE: {
            uint32_t ph = n>=4?get_u32(p):0;
            lg("phase %u (%s)", ph, ph==PH_STREAMING?"streaming":ph==PH_NEGOTIATING?"negotiating":
               ph==PH_FAILED?"failed":"?");
            break;
        }
        case T_BTADDR:   vlg("bt addr: %.*s", (int)n, p); break;
        case T_BTPIN:    vlg("bt pin: %.*s", (int)n, p); break;
        case T_BTNAME:   vlg("bt name: %.*s", (int)n, p); break;
        case T_WIFINAME: vlg("wifi name: %.*s", (int)n, p); break;
        case T_HICAR:    vlg("hicar: %.*s", (int)n, p); break;
        case T_BTLIST:   vlg("bt paired list"); break;
        case T_MFI:      vlg("manufacturer info"); break;
        case T_BOXSETTINGS: vlg("box settings: %.*s", (int)n, p); break;
        case T_SWVER:    lg("dongle firmware: %.*s", (int)n, p); break;
        case T_COMMAND: {
            uint32_t dcmd = n>=4?get_u32(p):0;
            vlg("dongle command %u", dcmd);
            if (dcmd == C_STARTREC) cp_mic_start_owner(MIC_OWN_REC);
            else if (dcmd == C_STOPREC) cp_mic_stop_owner(MIC_OWN_REC);
            break;
        }
        default:         vlg("msg type %02x len %u", type, n); break;
    }
}

/* ========================================================================
 * Dongle session
 * ===================================================================== */
static uint8_t *payload_buf; static size_t payload_cap;

static int read_one_message(void)
{
    if (!g_running || hb_failed) return -1;
    uint8_t hdr[16];
    if (tr_read_exact(hdr, 16)) return -1;
    if (get_u32(hdr) != MAGIC) { lg("bad magic %08x", get_u32(hdr)); need_usb_reset = 1; return -1; }
    uint32_t plen = get_u32(hdr + 4);
    uint32_t type = get_u32(hdr + 8);
    if (get_u32(hdr + 12) != (~type & 0xffffffffu)) { lg("bad type_check"); return -1; }
    if (plen) {
        if (plen > 64u * 1024 * 1024) { lg("payload too big %u", plen); return -1; }
        if (plen > payload_cap) {
            uint8_t *nb = realloc(payload_buf, plen);
            if (!nb) { lg("payload oom %u", plen); return -1; }
            payload_buf = nb; payload_cap = plen;
        }
        if (tr_read_exact(payload_buf, plen)) return -1;
    }
    handle_message(type, payload_buf, plen);
    return 0;
}

static void start_session(void)
{
    /* init sequence (node-CarPlay DongleDriver.start order; send screen_dpi both before & after Open
     * plus inside T_BOXSETTINGS JSON so both older and newer CPC200-CCPA firmwares pick up cfg_dpi) */
    send_file_u32("/tmp/screen_dpi", cfg_dpi);
    send_open();
    send_file_u32("/tmp/screen_dpi", cfg_dpi);
    send_file_u32("/tmp/night_mode", cfg_night);
    send_file_u32("/tmp/hand_drive_mode", cfg_hand);
    send_file_u32("/tmp/charge_mode", 1);
    send_file_str("/etc/box_name", "nodePlay");
    send_box_settings();
    lg("screen config: %dx%d@%dfps dpi=%d", cfg_w, cfg_h, cfg_fps, cfg_dpi);
    send_command(C_WIFI_EN);
    send_command(cfg_wifi5 ? C_WIFI5 : C_WIFI24);
    send_command(cfg_boxmic == 2 ? C_PHONEMIC : cfg_boxmic ? C_BOXMIC : C_MIC);
    lg("mic source: %s", cfg_boxmic == 2 ? "phone (21)" : cfg_boxmic ? "dongle (15)" : "car (7)");
    send_command(bt_audio ? C_AUDIO_ON : C_AUDIO_OFF);
    lg("init sent; requesting wifi connect");
    usleep(1000 * 1000);
    send_command(C_WIFI_CONNECT);
}

/* heartbeat thread (generation-gated so old threads never accumulate across reconnects) */
static volatile unsigned hb_gen;
static void *hb_thread(void *arg)
{
    unsigned my_gen = (unsigned)(uintptr_t)arg;
    while (g_running && hb_gen == my_gen) {
        sleep(2);
        if (!g_running || hb_gen != my_gen || !session_live) break;
        if (send_msg(T_HEARTBEAT, NULL, 0)) {
            if (hb_gen == my_gen && session_live) hb_failed = 1;
            break;
        }
    }
    return NULL;
}

/* ========================================================================
 * main
 * ===================================================================== */
static void usage(void)
{
    fprintf(stderr,
        "usage: dhcp [-V video-cmd] [-A audio-cmd] [-M mic-cmd] [-X mix-cmd] [-N hud-cmd] [-T touch-dev] [-P fifo]\n"
        "            [-D stock-app-wmclass] [-g] [-B] [-w 24|5] [-m os|box|phone] [-n] [-R] [-W WxH] [-f fps] [-p dpi] [-U] [-d]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    int c;
    while ((c = getopt(argc, argv, "V:A:M:X:T:P:D:gBw:m:nRW:f:p:Udt:N:")) != -1) {
        switch (c) {
            case 'V': video_cmd = optarg; break;
            case 'A': audio_cmd = optarg; break;
            case 'M': mic_cmd = optarg; break;
            case 'X': mix_cmd = optarg; break;
            case 'N': hud_cmd = optarg; break;
            case 'T': touch_dev = optarg; break;
            case 'P': touch_fifo = optarg; break;
            case 'D': host_app = optarg; break;
            case 'g': touch_grab = 1; break;
            case 'B': bt_audio = 1; break;
            case 'w': cfg_wifi5 = atoi(optarg) == 5; break;
            case 'm': cfg_boxmic = !strcmp(optarg, "phone") ? 2 : !strcmp(optarg, "box"); break;
            case 'n': cfg_night = 1; break;
            case 'R': cfg_hand = 1; break;
            case 'W': if (sscanf(optarg, "%dx%d", &cfg_w, &cfg_h) != 2) usage(); break;
            case 'f': { int fv = atoi(optarg); if (fv >= 10 && fv <= 60) cfg_fps = fv; break; }
            case 'p': { int dv = atoi(optarg); if (dv >= 80 && dv <= 320) cfg_dpi = dv; break; }
            case 'U': usb_probe_all = 1; break;
            case 'd': verbose = 1; break;
            case 't': if (sscanf(optarg, "%d,%d", &test_rfd, &test_wfd) != 2) usage(); break;
            default: usage();
        }
    }

    { const char *e = getenv("DHCP_NAVI_MUTE"); if (e && *e == '0') guard_cfg = 0; }
    if (audio_cmd) { audio_templated = strstr(audio_cmd, "%r") || strstr(audio_cmd, "%c"); }
    cp_vol_load();

    vwr_mono = cond_init_mono(&vwr_not_empty);
    awr_mono = cond_init_mono(&awr_cond);
    /* with -D the picture starts hidden: nothing is decoded (and no decoder spawned) until the host app is
     * in front, set_shown(1) opens the gate and the first frame then starts the decoder */
    if (host_app) { shown = 0; vwr_hidden = 1; }
    else { shown = 1; vwr_hidden = 0; }   /* no -D: the CarPlay picture is always the front window */

    if (video_cmd) {
        if (pthread_create(&vwr_th, NULL, vwr_thread, NULL) == 0) vwr_started = 1;
        else lg("FATAL-WARN: vwr_thread creation failed");
    }
    if (audio_cmd && !bt_audio) {
        if (pthread_create(&awr_th, NULL, awr_thread, NULL) == 0) awr_started = 1;
        else lg("FATAL-WARN: awr_thread creation failed");
    }
    if (host_app) {
        if (pthread_create(&ctrl_th, NULL, ctrl_tx_thread, NULL) == 0) ctrl_started = 1;
        else lg("FATAL-WARN: ctrl_tx_thread creation failed");
    }
    if (!bt_audio) mix_prewarm();

    if (touch_dev)   { pthread_t t; pthread_create(&t, NULL, touch_thread, NULL); pthread_detach(t); }
    if (touch_fifo)  { pthread_t t; pthread_create(&t, NULL, fifo_thread, NULL); pthread_detach(t); }
    if (host_app)    { pthread_t t; pthread_create(&t, NULL, xwin_thread, NULL); pthread_detach(t); }

    while (g_running) {                         /* session loop */
        hb_failed = 0;
        transport_open();
        if (!g_running) break;
        video_session_reset();
        start_session();
        session_live = 1;
        pthread_mutex_lock(&vwr_lock);
        pthread_cond_signal(&vwr_not_empty);
        pthread_mutex_unlock(&vwr_lock);
        unsigned g = ++hb_gen;
        pthread_t hb; pthread_create(&hb, NULL, hb_thread, (void *)(uintptr_t)g); pthread_detach(hb);
        lg("session running (fps=%d)", cfg_fps);
        while (g_running && read_one_message() == 0) { }
        session_live = 0;
        phone_live = 0;
        ++hb_gen;
        hud_nav_reset();
        cp_mic_stop_all();
        if (test_rfd >= 0) {                    /* tests: deliver every queued byte before anything is closed */
            vwr_wait_drained(3000);
            awr_wait_drained(3000);
        }
        awr_flush_and_close();
        vwr_flush_and_close_mode(-1);
        lg("session ended; reconnecting");
        if (test_rfd >= 0 || !g_running) break; /* tests or SIGTERM: exit cleanly */
        sleep(2);
    }
    ctrl_shutdown();
    vwr_shutdown();
    awr_shutdown();
    mix_close();
    if (hud_fd >= 0) { close(hud_fd); hud_fd = -1; }     /* EOF: the helper clears the HUD and exits */
    if (hud_pid > 0) (void)reap_child_pg_rc(hud_pid, 1000);
    return 0;
}
