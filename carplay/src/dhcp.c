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
 *   -A cmd   audio sink   : S16LE PCM for media/nav/alert is written to `cmd`'s stdin
 *                           (e.g. aplay). Rate/channels change per stream -> see -r.
 *   -M cmd   mic source   : 16 kHz mono S16LE PCM read from `cmd`'s stdout, sent to
 *                           the phone (Siri / phone calls).  (addy99o's open issue.)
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
#include <signal.h>
#include <sys/wait.h>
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
    C_WIFI5=25, C_LEFT=100, C_RIGHT=101, C_SELDOWN=104, C_SELUP=105, C_BACK=106,
    C_UP=113, C_DOWN=114, C_HOME=200, C_PLAY=201, C_PAUSE=202, C_PLAYPAUSE=203,
    C_NEXT=204, C_PREV=205, C_ACCEPT=300, C_REJECT=301, C_VFOCUS_REQ=500,
    C_VFOCUS_REL=501, C_WIFI_EN=1000, C_WIFI_CONNECT=1002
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
static int cfg_w = 1280, cfg_h = 720, cfg_fps = 20, cfg_dpi = 160;
static int cfg_night = 0, cfg_hand = 0;            /* hand: 0 LHD, 1 RHD */
static int cfg_wifi5 = 1, cfg_boxmic = 0;
static const char *video_cmd, *audio_cmd, *mic_cmd, *touch_dev, *touch_fifo;
static int touch_grab;                              /* -g : EVIOCGRAB the touch device */
static int test_rfd = -1, test_wfd = -1;           /* -t rfd,wfd : pipe transport for tests */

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
            uh = h; found = 1;
            lg("dongle %04x:%04x ep in %02x out %02x", d.idVendor, d.idProduct, ep_in, ep_out);
        } else U.close(h);
    }
    U.free_device_list(list, 1);
    return found;
}

static pthread_mutex_t tx_lock = PTHREAD_MUTEX_INITIALIZER;

static int need_usb_reset;
static volatile int hb_failed;

static void usb_open(void)
{
    static int loaded;
    if (!loaded) { usb_load(); loaded = 1; }
    pthread_mutex_lock(&tx_lock);
    void *old_uh = uh; uh = NULL;
    pthread_mutex_unlock(&tx_lock);
    if (old_uh) {
        if (need_usb_reset) {
            lg("resetting dongle USB link for resync");
            U.reset_device(old_uh);
            need_usb_reset = 0;
        }
        U.release_interface(old_uh, 0);
        U.close(old_uh);
    }
    lg("waiting for CarLinkit dongle...");
    /* idle-bus quirk: the adapter leaves the bus ~3s of every 12s until Open; just retry */
    while (!usb_scan()) sleep(1);
}

/* raw bulk write of a whole buffer */
static int usb_write(const uint8_t *p, size_t n)
{
    if (!uh) return -1;
    while (n) {
        int got = 0, chunk = n > 16384 ? 16384 : (int)n;
        int r = U.bulk_transfer(uh, ep_out, (unsigned char *)p, chunk, &got, 2000);
        if (r || got <= 0) return -1;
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
        if (rb_pos == rb_len) {
            int got = 0, r = U.bulk_transfer(uh, ep_in, rb, sizeof rb, &got, 2000);
            if (r == -7 && !got) {
                if (hb_failed) { lg("heartbeat failed; reconnecting"); return -1; }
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
    char j[192];
    int n = snprintf(j, sizeof j,
        "{\"mediaDelay\":300,\"syncTime\":%lld,\"androidAutoSizeW\":%d,\"androidAutoSizeH\":%d}",
        ms, cfg_w, cfg_h);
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

static int video_fd = -1, audio_fd = -1;
static pid_t video_pid = -1, audio_pid = -1;
static int audio_rate, audio_ch;            /* rate/ch the current audio sink was opened for */
static int audio_templated;                 /* -A has %r/%c -> respawn the sink on format change */
static time_t last_video_respawn;

static void reap_child_pg(pid_t pid)
{
    if (pid <= 0) return;
    if (kill(-pid, SIGTERM) < 0 && errno == ESRCH) kill(pid, SIGTERM);
    int st = 0, reaped = 0;
    for (int i = 0; i < 10; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) { reaped = 1; break; }
        usleep(20000);
    }
    if (!reaped) {
        if (kill(-pid, SIGKILL) < 0 && errno == ESRCH) kill(pid, SIGKILL);
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    }
    kill(-pid, SIGKILL);
}

static void video_sink_close(void)
{
    if (video_fd >= 0) { close(video_fd); video_fd = -1; }
    if (video_pid > 0) { reap_child_pg(video_pid); video_pid = -1; }
}

static int video_sink_ensure(void)
{
    if (!video_cmd) return 0;
    if (video_fd >= 0) return 0;
    time_t now = time(NULL);
    if (last_video_respawn && now - last_video_respawn < 2) return -1;
    last_video_respawn = now;
    int pid = spawn_sink(video_cmd, &video_fd);
    if (pid < 0) { lg("video sink failed"); video_fd = -1; video_pid = -1; return -1; }
    video_pid = (pid_t)pid;
    lg("video sink started (pid=%d)", pid);
    return 0;
}

static void audio_sink_close(void)
{
    if (audio_fd >= 0) { close(audio_fd); audio_fd = -1; }
    if (audio_pid > 0) { reap_child_pg(audio_pid); audio_pid = -1; }
    audio_rate = 0; audio_ch = 0;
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

/* make sure the audio sink is open for (rate,ch); respawn it if the format changed */
static void audio_sink_ensure(int rate, int ch)
{
    if (!audio_cmd) return;
    if (!audio_templated) {                 /* fixed command: open once, keep it */
        if (audio_fd < 0) audio_pid = spawn_sink(audio_cmd, &audio_fd);
        return;
    }
    if (audio_fd >= 0 && rate == audio_rate && ch == audio_ch) return;
    audio_sink_close();
    char cmd[512]; expand_audio_cmd(cmd, sizeof cmd, audio_cmd, rate, ch);
    audio_pid = spawn_sink(cmd, &audio_fd);
    audio_rate = rate; audio_ch = ch;
    vlg("audio sink -> %d Hz %d ch", rate, ch);
}

/* ========================================================================
 * On-demand Mic thread: spawns cp-mic.sh ONLY during Siri / phone calls so
 * stock Bluetooth HFP and VR always have free access to Cirrus capture!
 * ===================================================================== */
static pthread_mutex_t mic_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int mic_active;
static int mic_running;
static pthread_t mic_th;
static int mic_pipe_fd = -1;
static pid_t mic_child_pid = -1;

static void kill_cp_mic_pg(pid_t pid, int sig)
{
    if (pid > 0 && kill(-pid, sig) < 0 && errno == ESRCH) kill(pid, sig);
}

static void *mic_worker(void *arg)
{
    (void)arg;
    int16_t buf[1024];
    for (;;) {
        if (!mic_active) break;
        int fd = mic_pipe_fd;
        if (fd < 0) break;
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 100);
        if (pr <= 0) continue;
        if (pfd.revents & (POLLIN | POLLHUP)) {
            ssize_t r = read(fd, buf, sizeof buf);
            if (r <= 0) break;
            if (mic_active) send_mic(buf, (size_t)r / 2);
        }
        if (pfd.revents & (POLLERR | POLLNVAL)) break;
    }
    pthread_mutex_lock(&mic_lock);
    int fd = mic_pipe_fd; mic_pipe_fd = -1;
    pid_t pid = mic_child_pid; mic_child_pid = -1;
    pthread_mutex_unlock(&mic_lock);
    if (fd >= 0) close(fd);
    if (pid > 0) reap_child_pg(pid);
    return NULL;
}

static void cp_mic_stop(void)
{
    pthread_mutex_lock(&mic_lock);
    mic_active = 0;
    kill_cp_mic_pg(mic_child_pid, SIGTERM);
    int was = mic_running;
    pthread_t th = mic_th;
    mic_running = 0;
    pthread_mutex_unlock(&mic_lock);
    if (was) pthread_join(th, NULL);
}

static void cp_mic_start(void)
{
    cp_mic_stop();
    if (!mic_cmd || cfg_boxmic) return;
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
    pthread_mutex_lock(&mic_lock);
    mic_pipe_fd = pfd[0];
    mic_child_pid = pid;
    mic_active = 1;
    if (pthread_create(&mic_th, NULL, mic_worker, NULL) != 0) {
        mic_active = 0; mic_pipe_fd = -1; mic_child_pid = -1;
        pthread_mutex_unlock(&mic_lock);
        close(pfd[0]); reap_child_pg(pid);
        return;
    }
    mic_running = 1;
    pthread_mutex_unlock(&mic_lock);
}

/* ========================================================================
 * X11 window management: show the CarPlay picture only while the chosen stock app
 * (its WM_CLASS given with -D, e.g. the Media screen) is the front window, exactly as
 * aahu does. libX11 is loaded at run time; no X headers in the build.
 * ===================================================================== */
static volatile int session_live;      /* set while a dongle session is running */
static volatile int shown;             /* CarPlay picture is currently visible + focused */
static const char *host_app;           /* -D WM_CLASS of the stock app we take the screen from */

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

/* set visibility: toggle CarPlay video focus so the phone pauses/resumes the stream */
static void set_shown(int on)
{
    static int last = -1;
    if (on == last) return;
    last = on;
    shown = on;
    if (session_live) send_command(on ? C_VFOCUS_REQ : C_VFOCUS_REL);
    lg("CarPlay screen %s", on ? "shown (video focus requested)" : "hidden (video focus released)");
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
    while (1) {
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
        set_shown(want && video);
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
    int fd = open(touch_dev, O_RDONLY);
    if (fd < 0) { lg("touch: cannot open %s: %s", touch_dev, strerror(errno)); return NULL; }
    struct input_absinfo ax = { 0 }, ay = { 0 };
    ioctl(fd, EVIOCGABS(ABS_X), &ax); ioctl(fd, EVIOCGABS(ABS_Y), &ay);
    if (ax.maximum <= ax.minimum) ax.maximum = ax.minimum + 1;
    if (ay.maximum <= ay.minimum) ay.maximum = ay.minimum + 1;
    if (touch_grab && ioctl(fd, EVIOCGRAB, 1)) lg("touch: grab failed: %s", strerror(errno));
    lg("touch %s: x %d..%d y %d..%d%s", touch_dev, ax.minimum, ax.maximum, ay.minimum, ay.maximum,
       touch_grab ? " (grabbed)" : "");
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
    for (;;) {
        FILE *f = fopen(touch_fifo, "r");
        if (!f) { lg("fifo: cannot open %s: %s", touch_fifo, strerror(errno)); sleep(1); continue; }
        char line[128];
        while (fgets(line, sizeof line, f)) {
            if (line[0] == 'n' && line[1] == ' ') {
                int nv = atoi(line + 2);
                cfg_night = nv ? 1 : 0;
                if (session_live) send_command(cfg_night ? C_NIGHT_ON : C_NIGHT_OFF);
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
    static const uint8_t h264_aud[6] = { 0x00, 0x00, 0x00, 0x01, 0x09, 0xf0 };
    if (n <= 20) return;
    /* 20-byte sub-header: width,height,flags,length,unknown; then H.264 Annex-B */
    const uint8_t *nal = p + 20; uint32_t nlen = n - 20;
    if (video_cmd) {
        int respawned = (video_fd < 0);
        if (video_sink_ensure() != 0) return;
        if (respawned && session_live) send_command(C_FRAME);
        if (write_all(video_fd, nal, nlen) != 0 || write_all(video_fd, h264_aud, sizeof h264_aud) != 0) {
            lg("video sink broken; restarting");
            video_sink_close();
            if (video_sink_ensure() == 0) {
                if (session_live) send_command(C_FRAME);
                write_all(video_fd, nal, nlen);
                write_all(video_fd, h264_aud, sizeof h264_aud);
            }
        }
    } else {
        write_all(1, nal, nlen);               /* default: stdout */
    }
}

static void handle_audio(const uint8_t *p, uint32_t n)
{
    if (n < 12) return;
    uint32_t dt = get_u32(p + 0);
    /* float volume at +4, audioType at +8 */
    uint32_t rest = n - 12;
    if (rest == 1) {
        int cmd = (int8_t)p[12];
        const char *name = "?";
        switch (cmd) {
            case AC_OUT_START: name="out-start"; break;  case AC_OUT_STOP: name="out-stop"; break;
            case AC_IN_CONFIG: name="in-config"; break;
            case AC_CALL_START: name="call-start"; cp_mic_start(); break;
            case AC_CALL_STOP:  name="call-stop";  cp_mic_stop(); break;
            case AC_NAVI_START: name="navi-start"; break; case AC_NAVI_STOP: name="navi-stop"; break;
            case AC_SIRI_START: name="siri-start"; cp_mic_start(); break;
            case AC_SIRI_STOP:  name="siri-stop";  cp_mic_stop(); break;
            case AC_MEDIA_START: name="media-start"; break; case AC_MEDIA_STOP: name="media-stop"; break;
            case AC_ALERT_START: name="alert-start"; break; case AC_ALERT_STOP: name="alert-stop"; break;
        }
        vlg("audio cmd %s (dt %u)", name, dt);
        return;
    }
    if (rest == 4) { vlg("audio volumeDuration"); return; }
    /* PCM samples: S16LE, rate/ch from decodeType */
    int rate, ch; audio_fmt(dt, &rate, &ch);
    audio_sink_ensure(rate, ch);
    if (audio_fd >= 0 && write_all(audio_fd, p + 12, rest) != 0) {
        lg("audio sink broken; closing");
        audio_sink_close();
    }
}

static void handle_media(const uint8_t *p, uint32_t n)
{
    if (n < 4) return;
    uint32_t type = get_u32(p);
    if (type == 1 && n > 5) {
        /* JSON (drop trailing NUL) */
        lg("media: %.*s", (int)(n - 5), (const char *)(p + 4));
    } else if (type == 3) {
        vlg("media: album cover %u bytes", n - 4);
    }
}

static void handle_message(uint32_t type, const uint8_t *p, uint32_t n)
{
    switch (type) {
        case T_VIDEO:    handle_video(p, n); break;
        case T_AUDIO:    handle_audio(p, n); break;
        case T_MEDIA:    handle_media(p, n); break;
        case T_PLUGGED:
            lg("phone plugged (type %u%s)", n>=4?get_u32(p):0, n==8?", wifi":"");
            send_command(cfg_night ? C_NIGHT_ON : C_NIGHT_OFF);
            if (shown) send_command(C_VFOCUS_REQ);   /* ask the phone to start streaming */
            break;
        case T_UNPLUGGED:
            lg("phone unplugged");
            cp_mic_stop();
            audio_sink_close();
            break;
        case T_DISCONNECT:
        case T_CLOSE:
            lg("phone disconnected (%02x)", type);
            cp_mic_stop();
            audio_sink_close();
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
        case T_COMMAND:  vlg("dongle command %u", n>=4?get_u32(p):0); break;
        default:         vlg("msg type %02x len %u", type, n); break;
    }
}

/* ========================================================================
 * Dongle session
 * ===================================================================== */
static uint8_t *payload_buf; static size_t payload_cap;

static int read_one_message(void)
{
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
    /* init sequence (node-CarPlay DongleDriver.start order) */
    send_file_u32("/tmp/screen_dpi", cfg_dpi);
    send_open();
    send_file_u32("/tmp/night_mode", cfg_night);
    send_file_u32("/tmp/hand_drive_mode", cfg_hand);
    send_file_u32("/tmp/charge_mode", 1);
    send_file_str("/etc/box_name", "nodePlay");
    send_box_settings();
    send_command(C_WIFI_EN);
    send_command(cfg_wifi5 ? C_WIFI5 : C_WIFI24);
    send_command(cfg_boxmic ? C_BOXMIC : C_MIC);
    send_command(C_AUDIO_OFF);
    lg("init sent; requesting wifi connect");
    usleep(1000 * 1000);
    send_command(C_WIFI_CONNECT);
}

/* heartbeat thread (generation-gated so old threads never accumulate across reconnects) */
static volatile unsigned hb_gen;
static void *hb_thread(void *arg)
{
    unsigned my_gen = (unsigned)(uintptr_t)arg;
    while (hb_gen == my_gen) {
        sleep(2);
        if (hb_gen != my_gen || !session_live) break;
        if (send_msg(T_HEARTBEAT, NULL, 0)) { hb_failed = 1; break; }
    }
    return NULL;
}

/* ========================================================================
 * main
 * ===================================================================== */
static void usage(void)
{
    fprintf(stderr,
        "usage: dhcp [-V video-cmd] [-A audio-cmd] [-M mic-cmd] [-T touch-dev] [-P fifo]\n"
        "            [-D stock-app-wmclass] [-g] [-w 24|5] [-m os|box] [-n] [-R] [-W WxH] [-f fps] [-U] [-d]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    int c;
    while ((c = getopt(argc, argv, "V:A:M:T:P:D:gw:m:nRW:f:Udt:")) != -1) {
        switch (c) {
            case 'V': video_cmd = optarg; break;
            case 'A': audio_cmd = optarg; break;
            case 'M': mic_cmd = optarg; break;
            case 'T': touch_dev = optarg; break;
            case 'P': touch_fifo = optarg; break;
            case 'D': host_app = optarg; break;
            case 'g': touch_grab = 1; break;
            case 'w': cfg_wifi5 = atoi(optarg) == 5; break;
            case 'm': cfg_boxmic = strcmp(optarg, "box") == 0; break;
            case 'n': cfg_night = 1; break;
            case 'R': cfg_hand = 1; break;
            case 'W': if (sscanf(optarg, "%dx%d", &cfg_w, &cfg_h) != 2) usage(); break;
            case 'f': { int fv = atoi(optarg); if (fv >= 10 && fv <= 60) cfg_fps = fv; break; }
            case 'U': usb_probe_all = 1; break;
            case 'd': verbose = 1; break;
            case 't': if (sscanf(optarg, "%d,%d", &test_rfd, &test_wfd) != 2) usage(); break;
            default: usage();
        }
    }

    if (video_cmd) { video_sink_ensure(); }
    if (audio_cmd) { audio_templated = strstr(audio_cmd, "%r") || strstr(audio_cmd, "%c"); }

    if (touch_dev)   { pthread_t t; pthread_create(&t, NULL, touch_thread, NULL); pthread_detach(t); }
    if (touch_fifo)  { pthread_t t; pthread_create(&t, NULL, fifo_thread, NULL); pthread_detach(t); }
    if (host_app)    { pthread_t t; pthread_create(&t, NULL, xwin_thread, NULL); pthread_detach(t); }
    else shown = 1;   /* no -D: the CarPlay picture is always the front window */

    for (;;) {                                  /* session loop */
        hb_failed = 0;
        transport_open();
        start_session();
        session_live = 1;
        unsigned g = ++hb_gen;
        pthread_t hb; pthread_create(&hb, NULL, hb_thread, (void *)(uintptr_t)g); pthread_detach(hb);
        lg("session running (fps=%d)", cfg_fps);
        while (read_one_message() == 0) { }
        session_live = 0;
        ++hb_gen;
        cp_mic_stop();
        audio_sink_close();
        lg("session ended; reconnecting");
        if (test_rfd >= 0) break;               /* tests: one session only */
        sleep(2);
    }
    video_sink_close();
    return 0;
}
