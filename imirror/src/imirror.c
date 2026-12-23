/*
 * imirror - Dongle-Free iPhone USB Screen Mirroring (View-Only) for 2015 Genesis DH (MeeGo i686).
 *
 * Designed via 3-model architecture review (Gemini Carbon High + Codex Astra 6.3 + Claude Opus 5.6):
 * - Pure C99, glibc <= 2.13, dlopen("libusb-1.0.so.0"), mbedTLS 2.28.8 (same toolchain as aahu/dhcp).
 * - Strict <= 16384B single-URB Bulk I/O for Linux 2.6.37 usbfs compatibility.
 * - Built-in usbmux v2 + lockdownd XML plist pairing (per-head-unit RSA-2048 Root/Host CA generated
 *   once on device, per-iPhone /rw_data/imirror/lockdown/<UDID>.plist stored 0600, masked in logs).
 * - Correct Apple vendor mode switch: 0xC0/0x52 wIndex=2 wLength=1 (IN) with 0x40 fallback on EPIPE,
 *   dynamic Valeria (FF:2A:FF) configuration discovery, clean handback (wIndex=0) on stop.
 * - Bit-exact CoreMedia CMIO (Valeria) handshake: PING, CWPA + HPD1 (H.264 only, NO HEVC), CVRP +
 *   NEED, CLOK, TIME, AFMT, SKEW, OG, STOP, FEED (sbuf/fdsc/avcC/sdat -> Annex-B + AUD), EAT! drop.
 * - Audio kept on car Bluetooth A2DP (omits HPA1, discards EAT!, zero ALSA/Micom contention).
 * - Rotation-safe (respawns video sink on SPS/PPS dimension change), bounded VWR_SLOTS=3 backlog
 *   shedder (drops non-ref / P-frames to next IDR), instant AppCamera decoder release on !shown.
 * - Passive until user taps [ iPhone Mirror ] ("start" on FIFO) so stock iPod/charging is untouched.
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
#include <math.h>
#include <dlfcn.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/prctl.h>
#include <fcntl.h>
#include <dirent.h>
#include <pthread.h>
#include <poll.h>

#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/bignum.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/base64.h"
#include "mbedtls/error.h"

#define APPLE_VID           0x05ac
#define APPLE_PID_MIN       0x1290
#define APPLE_PID_MAX       0x12af
#define MAX_USB_BULK        16384
#define MAX_CMIO_FRAME      (2 * 1024 * 1024)
#define MAX_PLIST_LEN       (256 * 1024)

/* ---------- logging & status ---------- */
static int verbose = 1;
static volatile int running = 1;
static const char *status_path = "/tmp/im-status.txt";
static const char *lockdown_dir = "/rw_data/imirror/lockdown";
static const char *video_cmd = NULL;
static const char *host_app = NULL;
static const char *ctrl_fifo = NULL;
static int disp_w = 1280, disp_h = 720;

static void lg(const char *fmt, ...)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    fprintf(stderr, "[im %ld.%03ld] ", (long)tv.tv_sec % 10000, (long)(tv.tv_usec / 1000));
    va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void mask_udid(const char *udid, char *out, size_t out_sz)
{
    size_t n = udid ? strlen(udid) : 0;
    if (n == 0) { snprintf(out, out_sz, "none"); return; }
    if (n <= 10) { snprintf(out, out_sz, "%.3s***", udid); return; }
    snprintf(out, out_sz, "%.6s...%s", udid, udid + n - 4);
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

static uint64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    struct timeval tv; gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000000ULL + (uint64_t)tv.tv_usec * 1000ULL;
}

static uint64_t mono_ms(void) { return mono_ns() / 1000000ULL; }

/* ---------- little/big-endian helpers ---------- */
static uint16_t rd_le16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd_le64(const uint8_t *p) {
    return (uint64_t)rd_le32(p) | ((uint64_t)rd_le32(p + 4) << 32);
}
static void wr_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr_le64(uint8_t *p, uint64_t v) { wr_le32(p, (uint32_t)v); wr_le32(p + 4, (uint32_t)(v >> 32)); }
static uint16_t rd_be16(const uint8_t *p) { return ((uint16_t)p[0] << 8) | (uint16_t)p[1]; }
static uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void wr_be16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}

typedef struct { uint8_t *p; size_t n, cap; } buf_t;
static int b_need(buf_t *b, size_t add)
{
    if (add > (size_t)64 * 1024 * 1024 || b->n + add < b->n) return -1;
    if (b->n + add <= b->cap) return 0;
    size_t c = b->cap ? b->cap : 256;
    while (c < b->n + add) c *= 2;
    uint8_t *np = realloc(b->p, c);
    if (!np) return -1;
    b->p = np; b->cap = c;
    return 0;
}
static int b_put(buf_t *b, const void *d, size_t n)
{
    if (!n) return 0;
    if (b_need(b, n) != 0) return -1;
    memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}
static void b_drop(buf_t *b, size_t n)
{
    if (n >= b->n) b->n = 0;
    else { memmove(b->p, b->p + n, b->n - n); b->n -= n; }
}

/* ---------- process & async bounded video sink writer (VWR_SLOTS=3) ---------- */
static void reap_child_pg(pid_t pid, int wait_ms)
{
    if (pid <= 0) return;
    int st = 0;
    for (int i = 0; i < wait_ms / 20; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) return;
        usleep(20000);
    }
    if (kill(-pid, SIGTERM) < 0 && errno == ESRCH) kill(pid, SIGTERM);
    for (int i = 0; i < 10; i++) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid || (r < 0 && errno == ECHILD)) { kill(-pid, SIGKILL); return; }
        usleep(20000);
    }
    if (kill(-pid, SIGKILL) < 0 && errno == ESRCH) kill(pid, SIGKILL);
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    kill(-pid, SIGKILL);
}

static int spawn_sink_pg(const char *cmd, int *out_fd)
{
    int p[2];
    if (pipe(p) != 0) return -1;
    pid_t parent_pid = getpid();
    pid_t pid = fork();
    if (pid < 0) { close(p[0]); close(p[1]); return -1; }
    if (pid == 0) {
        if (setpgid(0, 0) < 0) {}
        signal(SIGPIPE, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (getppid() != parent_pid) _exit(0);
        dup2(p[0], 0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    close(p[0]);
    int fl = fcntl(p[1], F_GETFL, 0);
    if (fl >= 0) fcntl(p[1], F_SETFL, fl | O_NONBLOCK);
    fcntl(p[1], F_SETFD, FD_CLOEXEC);
    *out_fd = p[1];
    return (int)pid;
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

#define VWR_SLOTS 3
typedef struct { uint8_t *buf; size_t len; unsigned gen; } vwr_item_t;
static volatile int shown = 1;
static pthread_mutex_t vwr_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t ctrl_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t vwr_not_empty = PTHREAD_COND_INITIALIZER;
static vwr_item_t vwr_q[VWR_SLOTS];
static int vwr_head, vwr_tail, vwr_cnt, vwr_busy, vwr_reset_req, vwr_started;
static int vwr_hidden = 0;
static pid_t vwr_active_pid = -1;
static unsigned vwr_gen = 0;
static pthread_t vwr_th;
static unsigned long v_wr_sum_ms, v_wr_max_ms, v_wr_cnt;

static void vwr_close_mode_ex(int immediate_kill, int hide_val)
{
    pid_t kill_pid = -1;
    pthread_mutex_lock(&vwr_lock);
    if (hide_val >= 0) vwr_hidden = hide_val;
    if (immediate_kill) {
        while (vwr_cnt > 0) {
            free(vwr_q[vwr_head].buf);
            vwr_q[vwr_head].buf = NULL;
            vwr_head = (vwr_head + 1) % VWR_SLOTS;
            vwr_cnt--;
        }
        kill_pid = vwr_active_pid;
    }
    vwr_reset_req = 1;
    vwr_gen++;
    pthread_cond_broadcast(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
    if (kill_pid > 0) {
        if (kill(-kill_pid, SIGTERM) < 0 && errno == ESRCH) kill(kill_pid, SIGTERM);
    }
}

static void vwr_close_mode(int immediate_kill) { vwr_close_mode_ex(immediate_kill, -1); }
static void vwr_flush_and_close(void) { vwr_close_mode_ex(1, -1); }

static unsigned vwr_get_gen(void)
{
    pthread_mutex_lock(&vwr_lock);
    unsigned g = vwr_gen;
    pthread_mutex_unlock(&vwr_lock);
    return g;
}

static int vwr_get_qlen(void)
{
    pthread_mutex_lock(&vwr_lock);
    int c = vwr_cnt;
    pthread_mutex_unlock(&vwr_lock);
    return c;
}

static int vwr_is_idle(void)
{
    pthread_mutex_lock(&vwr_lock);
    int idle = (vwr_cnt == 0 && !vwr_busy);
    pthread_mutex_unlock(&vwr_lock);
    return idle;
}

/* Non-blocking enqueue: returns 1 if queued, 0 if full or hidden (caller drops to next IDR) */
static int vwr_try_enqueue(uint8_t *owned_buf, size_t len, int is_idr)
{
    if (!video_cmd || !vwr_started) { free(owned_buf); return 1; }
    pthread_mutex_lock(&vwr_lock);
    if (vwr_hidden || (host_app && !shown)) {
        pthread_mutex_unlock(&vwr_lock);
        free(owned_buf);
        return 0;
    }
    if (vwr_cnt >= VWR_SLOTS) {
        if (is_idr) {
            /* Evict obsolete queued frames so a fresh IDR enters cleanly */
            while (vwr_cnt > 0) {
                free(vwr_q[vwr_head].buf);
                vwr_q[vwr_head].buf = NULL;
                vwr_head = (vwr_head + 1) % VWR_SLOTS;
                vwr_cnt--;
            }
            vwr_head = vwr_tail = 0;
        } else {
            pthread_mutex_unlock(&vwr_lock);
            free(owned_buf);
            return 0;
        }
    }
    vwr_q[vwr_tail].buf = owned_buf;
    vwr_q[vwr_tail].len = len;
    vwr_q[vwr_tail].gen = vwr_gen;
    vwr_tail = (vwr_tail + 1) % VWR_SLOTS;
    vwr_cnt++;
    pthread_cond_signal(&vwr_not_empty);
    pthread_mutex_unlock(&vwr_lock);
    return 1;
}

static void *vwr_thread(void *arg)
{
    (void)arg;
    int vfd = -1;
    pid_t vpid = -1;
    while (running) {
        pthread_mutex_lock(&vwr_lock);
        while (vwr_cnt == 0 && !vwr_reset_req && running) {
            pthread_cond_wait(&vwr_not_empty, &vwr_lock);
        }
        if (vwr_reset_req) {
            vwr_reset_req = 0;
            vwr_active_pid = -1;
            pthread_mutex_unlock(&vwr_lock);
            if (vfd >= 0) { close(vfd); vfd = -1; }
            if (vpid > 0) { reap_child_pg(vpid, 150); vpid = -1; }
            continue;
        }
        if (!running) { pthread_mutex_unlock(&vwr_lock); break; }
        vwr_item_t it = vwr_q[vwr_head];
        vwr_q[vwr_head].buf = NULL;
        vwr_head = (vwr_head + 1) % VWR_SLOTS;
        vwr_cnt--;
        int drop_stale = (vwr_hidden || it.gen != vwr_gen);
        if (!drop_stale) vwr_busy = 1;
        pthread_mutex_unlock(&vwr_lock);

        if (drop_stale || !video_cmd) {
            free(it.buf);
            if (!drop_stale) { pthread_mutex_lock(&vwr_lock); vwr_busy = 0; pthread_mutex_unlock(&vwr_lock); }
            continue;
        }
        if (vfd < 0) {
            pthread_mutex_lock(&vwr_lock);
            int cancel_spawn = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
            if (cancel_spawn) vwr_busy = 0;
            pthread_mutex_unlock(&vwr_lock);
            if (cancel_spawn) { free(it.buf); continue; }
            int fd = -1;
            int pid = spawn_sink_pg(video_cmd, &fd);
            if (pid > 0 && fd >= 0) {
                pthread_mutex_lock(&vwr_lock);
                int abort_new = (vwr_hidden || vwr_reset_req || it.gen != vwr_gen);
                if (!abort_new) vwr_active_pid = (pid_t)pid;
                else vwr_busy = 0;
                pthread_mutex_unlock(&vwr_lock);
                if (abort_new) {
                    close(fd);
                    reap_child_pg((pid_t)pid, 0);
                    free(it.buf);
                    continue;
                }
                vfd = fd; vpid = (pid_t)pid;
                lg("video sink started: %s (pid=%d)", video_cmd, pid);
            } else {
                lg("video sink spawn FAILED");
                free(it.buf);
                pthread_mutex_lock(&vwr_lock);
                vwr_gen++;
                vwr_busy = 0;
                pthread_mutex_unlock(&vwr_lock);
                usleep(250000);
                continue;
            }
        }
        uint64_t t0 = mono_ms();
        int werr = write_fd_timeout(vfd, it.buf, it.len, 3000);
        uint64_t dt = mono_ms() - t0;
        free(it.buf);
        if (werr != 0) {
            lg("video sink %s (errno=%d)", werr == -2 ? "stalled >3s" : "broken", errno);
            pthread_mutex_lock(&vwr_lock); vwr_active_pid = -1; vwr_gen++; vwr_busy = 0; pthread_mutex_unlock(&vwr_lock);
            close(vfd); vfd = -1;
            /* On pipe break (not 3s stall), give im-video.sh up to 150ms to finish logging & rc=31/transient handling */
            reap_child_pg(vpid, werr == -2 ? 0 : 150); vpid = -1;
            usleep(150000);
        } else {
            pthread_mutex_lock(&vwr_lock);
            v_wr_sum_ms += (unsigned long)dt;
            if ((unsigned long)dt > v_wr_max_ms) v_wr_max_ms = (unsigned long)dt;
            v_wr_cnt++;
            vwr_busy = 0;
            pthread_mutex_unlock(&vwr_lock);
        }
    }
    pthread_mutex_lock(&vwr_lock); vwr_active_pid = -1; pthread_mutex_unlock(&vwr_lock);
    if (vfd >= 0) close(vfd);
    if (vpid > 0) reap_child_pg(vpid, 150);
    return NULL;
}

/* ---------- X11 visibility & AppCamera safety monitor ---------- */
static volatile int want_active = 0;   /* 1 when user tapped [ iPhone Mirror ] or -1 test mode */
static volatile int session_abort = 0;

static void set_shown(int on)
{
    if (shown == on) return;
    if (!on) {
        shown = 0;
        /* Immediately release video decoder & mark hidden atomically when AppCamera opens */
        vwr_close_mode_ex(1, 1);
    } else {
        pthread_mutex_lock(&vwr_lock);
        vwr_hidden = 0;
        pthread_mutex_unlock(&vwr_lock);
        shown = 1;
    }
    lg("mirror screen %s", on ? "shown" : "hidden (decoder released)");
}

static int x_ignore_err(void *d, void *e) { (void)d; (void)e; return 0; }

static void *xwin_thread(void *arg)
{
    (void)arg;
    void *lib = dlopen("libX11.so.6", RTLD_LAZY);
    if (!lib) { lg("xwin: libX11 unavailable; keeping shown=1"); shown = 1; return NULL; }
    typedef unsigned long XID;
    /* Exact 23-field i386 XWindowAttributes ABI (92 bytes, including XID colormap!) */
    typedef struct {
        int x, y, width, height, bw, depth; void *vis; XID root;
        int cls, bg, wg, bs; unsigned long bp, bpx;
        int su; XID colormap; int mi, map_state;
        long aem, yem, dnpm; int ovr; void *scr;
    } XWA;
    typedef struct { char *res_name, *res_class; } XCH;
    void *(*xopen)(const char *) = dlsym(lib, "XOpenDisplay");
    void *(*xseterr)(int (*)(void *, void *)) = dlsym(lib, "XSetErrorHandler");
    XID (*xroot)(void *) = dlsym(lib, "XDefaultRootWindow");
    int (*xtree)(void *, XID, XID *, XID *, XID **, unsigned *) = dlsym(lib, "XQueryTree");
    int (*xattr)(void *, XID, XWA *) = dlsym(lib, "XGetWindowAttributes");
    int (*xcls)(void *, XID, XCH *) = dlsym(lib, "XGetClassHint");
    int (*xname)(void *, XID, char **) = dlsym(lib, "XFetchName");
    int (*xmapraised)(void *, XID) = dlsym(lib, "XMapRaised");
    int (*xunmap)(void *, XID) = dlsym(lib, "XUnmapWindow");
    int (*xsync)(void *, int) = dlsym(lib, "XSync");
    int (*xflush)(void *) = dlsym(lib, "XFlush");
    int (*xfree)(void *) = dlsym(lib, "XFree");
    if (!xopen || !xroot || !xtree || !xattr || !xcls || !xname || !xmapraised || !xunmap || !xsync || !xflush || !xfree) return NULL;
    if (xseterr) xseterr(x_ignore_err);
    void *dpy = NULL;
    for (int i = 0; i < 40 && running && !dpy; i++) { dpy = xopen(NULL); if (!dpy) usleep(500000); }
    if (!dpy) return NULL;
    XID root = xroot(dpy);
    int was_want = 0;
    while (running) {
        if (!want_active && !was_want) {
            set_shown(0);
            usleep(150000);
            continue;
        }
        XID rr, rp, *kids = NULL; unsigned nk = 0;
        int host_up = 0, cam_up = 0, gst_view = 0;
        XID gst_win = 0, top_win = 0;
        if (xtree(dpy, root, &rr, &rp, &kids, &nk) && kids) {
            for (unsigned i = 0; i < nk; i++) {
                XWA wa;
                if (!xattr(dpy, kids[i], &wa)) continue;
                int viewable = (wa.map_state == 2);
                XCH ch = { NULL, NULL };
                if (viewable && xcls(dpy, kids[i], &ch)) {
                    if ((ch.res_class && strcmp(ch.res_class, "AppCamera") == 0) ||
                        (ch.res_name && strcmp(ch.res_name, "AppCamera") == 0)) cam_up = 1;
                    if (host_app && ((ch.res_class && strcmp(ch.res_class, host_app) == 0) ||
                        (ch.res_name && strcmp(ch.res_name, host_app) == 0))) host_up = 1;
                    if (ch.res_name) xfree(ch.res_name);
                    if (ch.res_class) xfree(ch.res_class);
                }
                char *nm = NULL;
                int is_ours = 0, is_gst = 0;
                if (xname(dpy, kids[i], &nm) && nm) {
                    if (strncmp(nm, "DHIM", 4) == 0 || strcmp(nm, "DHSwitchHostIM") == 0) is_ours = 1;
                    if (strncmp(nm, "gst-launch", 10) == 0 && wa.width >= 200 && wa.height >= 200) {
                        gst_win = kids[i];
                        gst_view = viewable;
                        is_gst = 1;
                    }
                    xfree(nm);
                }
                /* Only track fullscreen app/gst windows in top_win (NEVER fight StatusBar or bury Exit pill!) */
                if (viewable && !is_ours &&
                    (is_gst || (wa.width >= 1000 && wa.height >= 500))) {
                    top_win = kids[i];
                }
            }
            xfree(kids);
        }
        int want = (!cam_up) && host_up && want_active;
        if (want) {
            if (gst_win && (!gst_view || top_win != gst_win)) {
                /* Raise gst-launch above stock fullscreen app/statusbar, leaving im-ui.py Exit pill to re-raise */
                xmapraised(dpy, gst_win);
                xsync(dpy, 0);
            }
        } else if (was_want && gst_win && gst_view) {
            xunmap(dpy, gst_win);
            xsync(dpy, 0);
        }
        set_shown(want);
        was_want = want;
        if (cam_up && want_active) {
            pthread_mutex_lock(&ctrl_lock);
            want_active = 0;
            session_abort = 1;
            pthread_mutex_unlock(&ctrl_lock);
            lg("AppCamera detected -> stopping iPhone mirror immediately");
        }
        usleep(100000);
    }
    return NULL;
}

/* ---------- control FIFO thread (/tmp/im.fifo) ---------- */
static void forget_all_pairings(void)
{
    DIR *dp = opendir(lockdown_dir);
    if (!dp) return;
    struct dirent *de;
    int removed = 0;
    while ((de = readdir(dp)) != NULL) {
        size_t n = strlen(de->d_name);
        if (n <= 6 || strcmp(de->d_name + n - 6, ".plist") != 0) continue;
        if (strcmp(de->d_name, "host.plist") == 0) continue;
        char full[384];
        snprintf(full, sizeof full, "%s/%s", lockdown_dir, de->d_name);
        if (unlink(full) == 0) removed++;
    }
    closedir(dp);
    lg("cleared %d saved iPhone pairing(s) in %s", removed, lockdown_dir);
}

static void *fifo_thread(void *arg)
{
    (void)arg;
    /* Open O_RDWR so reader NEVER hits EOF/100ms reopen gap when writers close! */
    int fd = -1;
    while (running && fd < 0) {
        fd = open(ctrl_fifo, O_RDWR);
        if (fd < 0) usleep(200000);
    }
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "r");
    if (!f) { close(fd); return NULL; }
    char line[256];
    while (running && fgets(line, sizeof line, f)) {
        char *nl = strpbrk(line, "\r\n"); if (nl) *nl = 0;
        if (strcmp(line, "start") == 0) {
            lg("FIFO: start requested");
            pthread_mutex_lock(&ctrl_lock);
            session_abort = 0;
            want_active = 1;
            pthread_mutex_unlock(&ctrl_lock);
        } else if (strcmp(line, "stop") == 0) {
            lg("FIFO: stop requested");
            pthread_mutex_lock(&ctrl_lock);
            want_active = 0;
            session_abort = 1;
            pthread_mutex_unlock(&ctrl_lock);
            vwr_flush_and_close();
        } else if (strcmp(line, "forget") == 0) {
            forget_all_pairings();
        } else if (strncmp(line, "res ", 4) == 0) {
            int w = 0, h = 0;
            if (sscanf(line + 4, "%dx%d", &w, &h) == 2 && w >= 320 && h >= 240 && w <= 1920 && h <= 1200) {
                disp_w = w; disp_h = h;
                lg("FIFO: target DisplaySize -> %dx%d", disp_w, disp_h);
            }
        }
    }
    fclose(f);
    return NULL;
}

/* ---------- libusb-1.0 via dlopen (same proven ABI as aahu/dhcp, <= 16384B URBs) ---------- */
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
    int (*get_active_config_descriptor)(libusb_device *, struct libusb_config_descriptor **);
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
    int (*clear_halt)(libusb_device_handle *, uint8_t);
    int (*control_transfer)(libusb_device_handle *, uint8_t, uint8_t, uint16_t, uint16_t, uint8_t *, uint16_t, unsigned);
    int (*bulk_transfer)(libusb_device_handle *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*get_string_descriptor_ascii)(libusb_device_handle *, uint8_t, uint8_t *, int);
    int (*reset_device)(libusb_device_handle *);
    libusb_device *(*get_device)(libusb_device_handle *);
} U;

static libusb_context *uctx = NULL;

static int usb_load(void)
{
    if (U.so && uctx) return 0;
    const char *names[] = { "libusb-1.0.so.0", "libusb-1.0.so", "/usr/lib/libusb-1.0.so.0", NULL };
    void *so = NULL;
    for (int i = 0; names[i] && !so; i++) so = dlopen(names[i], RTLD_LAZY);
    if (!so) { lg("cannot load libusb-1.0.so.0: %s", dlerror()); return -1; }
    #define SYM(x) do { U.x = dlsym(so, "libusb_" #x); if (!U.x) { lg("missing libusb_" #x); dlclose(so); return -1; } } while (0)
    SYM(init); SYM(get_device_list); SYM(free_device_list); SYM(get_device_descriptor);
    SYM(get_config_descriptor); SYM(get_active_config_descriptor); SYM(free_config_descriptor);
    SYM(open); SYM(close); SYM(get_configuration); SYM(set_configuration);
    SYM(kernel_driver_active); SYM(detach_kernel_driver); SYM(claim_interface); SYM(release_interface);
    SYM(clear_halt); SYM(control_transfer); SYM(bulk_transfer); SYM(get_string_descriptor_ascii);
    SYM(reset_device); SYM(get_device);
    #undef SYM
    U.attach_kernel_driver = dlsym(so, "libusb_attach_kernel_driver");
    if (U.init(&uctx) != 0) { lg("libusb_init failed"); dlclose(so); uctx = NULL; return -1; }
    U.so = so;
    return 0;
}

typedef struct {
    int cfg_val;
    int mux_iface; uint8_t mux_in, mux_out;
    int qt_iface;  uint8_t qt_in, qt_out;
    int ptp_iface;
} apple_cfg_t;

static int inspect_config(struct libusb_config_descriptor *cfg, apple_cfg_t *out)
{
    memset(out, 0, sizeof *out);
    out->cfg_val = cfg->bConfigurationValue;
    out->mux_iface = out->qt_iface = out->ptp_iface = -1;
    for (int i = 0; i < cfg->bNumInterfaces; i++) {
        const struct libusb_interface *ifc = &cfg->interface[i];
        if (!ifc->num_altsetting) continue;
        const struct libusb_interface_descriptor *a = &ifc->altsetting[0];
        if (a->bInterfaceClass == 0xff && a->bInterfaceSubClass == 0xfe && a->bInterfaceProtocol == 0x02) {
            uint8_t ein = 0, eout = 0;
            for (int e = 0; e < a->bNumEndpoints; e++) {
                uint8_t ep = a->endpoint[e].bEndpointAddress;
                if ((a->endpoint[e].bmAttributes & 3) != 2) continue;
                if (ep & 0x80) ein = ep; else eout = ep;
            }
            if (ein && eout) { out->mux_iface = a->bInterfaceNumber; out->mux_in = ein; out->mux_out = eout; }
        } else if (a->bInterfaceClass == 0xff && a->bInterfaceSubClass == 0x2a) {
            uint8_t ein = 0, eout = 0;
            for (int e = 0; e < a->bNumEndpoints; e++) {
                uint8_t ep = a->endpoint[e].bEndpointAddress;
                if ((a->endpoint[e].bmAttributes & 3) != 2) continue;
                if (ep & 0x80) ein = ep; else eout = ep;
            }
            if (ein && eout) { out->qt_iface = a->bInterfaceNumber; out->qt_in = ein; out->qt_out = eout; }
        } else if (a->bInterfaceClass == 0x06) {
            out->ptp_iface = a->bInterfaceNumber;
        }
    }
    return (out->mux_iface >= 0 || out->qt_iface >= 0) ? 1 : 0;
}

/* Strictly <= 16384B bulk write, with terminating ZLP on exact 512B multiples (usbmuxd parity) */
static int usb_bulk_write_all(libusb_device_handle *h, uint8_t ep, const uint8_t *buf, size_t len, unsigned timeout_ms)
{
    size_t off = 0;
    int stalled = 0;            /* the previous transfer stalled: one retry, then give up */
    while (off < len) {
        int chunk = (int)((len - off > MAX_USB_BULK) ? MAX_USB_BULK : (len - off));
        int done = 0;
        int r = U.bulk_transfer(h, ep, (uint8_t *)(buf + off), chunk, &done, timeout_ms);
        if (r == -9 /* LIBUSB_ERROR_PIPE */ && !stalled) {
            /* The phone has the first `done` bytes already: retry only the rest, never send them twice */
            stalled = 1;
            if (done > 0) off += (size_t)done;
            int cr = U.clear_halt(h, ep);
            lg("bulk write ep=0x%02x STALL (-9) after %d/%d bytes -> clear_halt rc=%d, retrying the rest", ep, done, chunk, cr);
            if (cr != 0) return cr;
            continue;
        }
        if (r != 0 || done <= 0) {
            lg("bulk write error ep=0x%02x r=%d done=%d chunk=%d", ep, r, done, chunk);
            return (r != 0) ? r : -1;
        }
        off += (size_t)done;
        stalled = 0;
    }
    if (len > 0 && (len % 512) == 0) {
        int z = 0;
        int zr = U.bulk_transfer(h, ep, NULL, 0, &z, timeout_ms);
        if (zr != 0) return zr;
    }
    return 0;
}

/* ---------- Generic Transport (USB bulk endpoints OR TCP loopback for testing) ---------- */
typedef struct {
    int tcp_fd; /* >=0 for TCP loopback test mode */
    libusb_device_handle *uh;
    uint8_t ep_in, ep_out;
    int last_err;
} xport_t;

static int xp_write_tmo(xport_t *x, const uint8_t *buf, size_t len, unsigned timeout_ms)
{
    x->last_err = 0;
    if (x->tcp_fd >= 0) {
        return write_fd_timeout(x->tcp_fd, buf, len, (int)timeout_ms);
    }
    int r = usb_bulk_write_all(x->uh, x->ep_out, buf, len, timeout_ms);
    if (r != 0) x->last_err = r;
    return r;
}

static int xp_write(xport_t *x, const uint8_t *buf, size_t len)
{
    return xp_write_tmo(x, buf, len, 3000);
}

/* Read up to MAX_USB_BULK bytes. Returns >0 bytes, 0 on timeout, <0 on fatal error */
static int xp_read(xport_t *x, uint8_t *buf, size_t cap, unsigned timeout_ms)
{
    x->last_err = 0;
    if (cap > MAX_USB_BULK) cap = MAX_USB_BULK;
    if (x->tcp_fd >= 0) {
        struct pollfd pfd = { x->tcp_fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, (int)timeout_ms);
        if (pr == 0) return 0;
        if (pr < 0) return (errno == EINTR) ? 0 : -1;
        if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
        ssize_t r = read(x->tcp_fd, buf, cap);
        return (r <= 0) ? -1 : (int)r;
    }
    for (int tries = 0; tries < 3; tries++) {
        int done = 0;
        int r = U.bulk_transfer(x->uh, x->ep_in, buf, (int)cap, &done, timeout_ms);
        if (r == 0) return done;
        if (r == -7 /* LIBUSB_ERROR_TIMEOUT */) return done;
        if (r == -9 /* LIBUSB_ERROR_PIPE / STALL */) {
            int cr = U.clear_halt(x->uh, x->ep_in);
            lg("bulk read ep=0x%02x STALL (-9) -> clear_halt rc=%d (try %d/3)", x->ep_in, cr, tries + 1);
            if (cr == 0) { usleep(30000); continue; }
        }
        x->last_err = r;
        lg("bulk read error ep=0x%02x r=%d done=%d", x->ep_in, r, done);
        return -1;
    }
    x->last_err = -9;
    return -1;
}

/* ---------- mbedTLS Per-Host CA + Pairing Certificate Generator ---------- */
static mbedtls_entropy_context g_ent;
static mbedtls_ctr_drbg_context g_drbg;
static int g_rng_ready = 0;

static int rng_init(void)
{
    if (g_rng_ready) return 0;
    mbedtls_entropy_init(&g_ent);
    mbedtls_ctr_drbg_init(&g_drbg);
    const char *pers = "dh-imirror-pair";
    if (mbedtls_ctr_drbg_seed(&g_drbg, mbedtls_entropy_func, &g_ent,
                              (const unsigned char *)pers, strlen(pers)) != 0)
        return -1;
    g_rng_ready = 1;
    return 0;
}

static void gen_uuid(char out[37])
{
    uint8_t r[16];
    mbedtls_ctr_drbg_random(&g_drbg, r, 16);
    r[6] = (r[6] & 0x0f) | 0x40;
    r[8] = (r[8] & 0x3f) | 0x80;
    snprintf(out, 37, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             r[0],r[1],r[2],r[3], r[4],r[5], r[6],r[7], r[8],r[9], r[10],r[11],r[12],r[13],r[14],r[15]);
}

typedef struct {
    char host_id[48];
    char system_buid[48];
    char root_key_pem[2400];
    char root_cert_pem[2400];
    char host_key_pem[2400];
    char host_cert_pem[2400];
} host_identity_t;

static host_identity_t g_host;
static int g_host_ready = 0;

static int write_file_secure(const char *path, const void *data, size_t len)
{
    char tmp[320];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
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

static int make_x509_pem(mbedtls_pk_context *subj_key, mbedtls_pk_context *issuer_key,
                         const char *subj_cn, const char *issuer_cn, int is_ca,
                         uint32_t serial_num, char *pem_out, size_t pem_sz)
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
                                  mbedtls_ctr_drbg_random, &g_drbg) == 0) rc = 0;
out:
    mbedtls_mpi_free(&serial);
    mbedtls_x509write_crt_free(&crt);
    return rc;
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
    /* trim leading/trailing whitespace */
    while (n > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; n--; }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    if (n >= out_sz) n = out_sz - 1;
    memcpy(out, s, n);
    out[n] = 0;
    return 0;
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
    /* Strip whitespace/newlines from plist <data> base64 */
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
    return rc == 0 ? 0 : -1;
}

static int ensure_host_identity(void)
{
    if (g_host_ready) return 0;
    if (rng_init() != 0) return -1;
    mkdir(lockdown_dir, 0700);
    chmod(lockdown_dir, 0700);
    char path[320];
    snprintf(path, sizeof path, "%s/host.plist", lockdown_dir);
    size_t flen = 0;
    char *xml = read_file_all(path, &flen);
    if (xml) {
        char b1[3200], b2[3200], b3[3200], b4[3200];
        size_t o1, o2, o3, o4;
        if (xml_extract_tag(xml, "HostID", "string", g_host.host_id, sizeof g_host.host_id) == 0 &&
            xml_extract_tag(xml, "SystemBUID", "string", g_host.system_buid, sizeof g_host.system_buid) == 0 &&
            xml_extract_tag(xml, "RootPrivateKey", "data", b1, sizeof b1) == 0 &&
            xml_extract_tag(xml, "RootCertificate", "data", b2, sizeof b2) == 0 &&
            xml_extract_tag(xml, "HostPrivateKey", "data", b3, sizeof b3) == 0 &&
            xml_extract_tag(xml, "HostCertificate", "data", b4, sizeof b4) == 0 &&
            b64_decode_str(b1, (uint8_t *)g_host.root_key_pem, sizeof g_host.root_key_pem - 1, &o1) == 0 &&
            b64_decode_str(b2, (uint8_t *)g_host.root_cert_pem, sizeof g_host.root_cert_pem - 1, &o2) == 0 &&
            b64_decode_str(b3, (uint8_t *)g_host.host_key_pem, sizeof g_host.host_key_pem - 1, &o3) == 0 &&
            b64_decode_str(b4, (uint8_t *)g_host.host_cert_pem, sizeof g_host.host_cert_pem - 1, &o4) == 0) {
            g_host.root_key_pem[o1] = g_host.root_cert_pem[o2] = 0;
            g_host.host_key_pem[o3] = g_host.host_cert_pem[o4] = 0;
            free(xml);
            g_host_ready = 1;
            return 0;
        }
        free(xml);
    }

    lg("generating per-car RSA-2048 pairing identity in %s (one-time)...", path);
    gen_uuid(g_host.host_id);
    gen_uuid(g_host.system_buid);
    mbedtls_pk_context rk, hk;
    mbedtls_pk_init(&rk); mbedtls_pk_init(&hk);
    int rc = -1;
    if (mbedtls_pk_setup(&rk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(rk), mbedtls_ctr_drbg_random, &g_drbg, 2048, 65537) != 0) goto fail;
    if (mbedtls_pk_setup(&hk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
        mbedtls_rsa_gen_key(mbedtls_pk_rsa(hk), mbedtls_ctr_drbg_random, &g_drbg, 2048, 65537) != 0) goto fail;
    if (mbedtls_pk_write_key_pem(&rk, (unsigned char *)g_host.root_key_pem, sizeof g_host.root_key_pem) != 0) goto fail;
    if (mbedtls_pk_write_key_pem(&hk, (unsigned char *)g_host.host_key_pem, sizeof g_host.host_key_pem) != 0) goto fail;
    if (make_x509_pem(&rk, &rk, "CN=DH-IMirror-Root", "CN=DH-IMirror-Root", 1, 1,
                      g_host.root_cert_pem, sizeof g_host.root_cert_pem) != 0) goto fail;
    if (make_x509_pem(&hk, &rk, "CN=DH-IMirror-Host", "CN=DH-IMirror-Root", 0, 2,
                      g_host.host_cert_pem, sizeof g_host.host_cert_pem) != 0) goto fail;

    char e1[3400], e2[3400], e3[3400], e4[3400];
    b64_encode_str((const uint8_t *)g_host.root_key_pem, strlen(g_host.root_key_pem), e1, sizeof e1);
    b64_encode_str((const uint8_t *)g_host.root_cert_pem, strlen(g_host.root_cert_pem), e2, sizeof e2);
    b64_encode_str((const uint8_t *)g_host.host_key_pem, strlen(g_host.host_key_pem), e3, sizeof e3);
    b64_encode_str((const uint8_t *)g_host.host_cert_pem, strlen(g_host.host_cert_pem), e4, sizeof e4);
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
            g_host.host_id, g_host.system_buid, e1, e2, e3, e4);
        if (n > 0 && write_file_secure(path, doc, (size_t)n) == 0) {
            g_host_ready = 1;
            rc = 0;
        }
        free(doc);
    }
fail:
    mbedtls_pk_free(&rk); mbedtls_pk_free(&hk);
    return rc;
}

static int sign_device_cert(const uint8_t *dev_pubkey_pem, size_t dev_pubkey_len,
                            char *dev_cert_pem_out, size_t out_sz)
{
    mbedtls_pk_context rk, dk;
    mbedtls_pk_init(&rk); mbedtls_pk_init(&dk);
    int rc = -1;
    /* mbedtls expects NUL-terminated PEM; copy safely */
    char *pk_str = malloc(dev_pubkey_len + 1);
    if (!pk_str) return -1;
    memcpy(pk_str, dev_pubkey_pem, dev_pubkey_len);
    pk_str[dev_pubkey_len] = 0;

    if (mbedtls_pk_parse_key(&rk, (const unsigned char *)g_host.root_key_pem,
                             strlen(g_host.root_key_pem) + 1, NULL, 0) != 0) goto out;
    if (mbedtls_pk_parse_public_key(&dk, (const unsigned char *)pk_str, dev_pubkey_len + 1) != 0) {
        /* Some iOS builds return raw PKCS#1 RSA public key DER inside <data> */
        if (mbedtls_pk_parse_public_key(&dk, dev_pubkey_pem, dev_pubkey_len) != 0) goto out;
    }
    rc = make_x509_pem(&dk, &rk, "CN=DH-IMirror-Device", "CN=DH-IMirror-Root", 0, 3,
                       dev_cert_pem_out, out_sz);
out:
    free(pk_str);
    mbedtls_pk_free(&rk); mbedtls_pk_free(&dk);
    return rc;
}

/* ---------- Minimal usbmux v2 + pseudo-TCP client (port 62078 lockdownd) ---------- */
#define MUX_PROTO_VERSION 0
#define MUX_PROTO_SETUP   2
#define MUX_PROTO_TCP     6
#define TCP_FIN 0x01
#define TCP_SYN 0x02
#define TCP_RST 0x04
#define TCP_ACK 0x10

typedef struct {
    xport_t *xp;
    int version;
    uint16_t tx_seq, rx_seq;
    uint16_t sport, dport;
    uint32_t tcp_tx_seq, tcp_tx_ack;
    buf_t mux_rx;
    buf_t tcp_rx;
    int tcp_open;
} mux_ctx_t;

static int mux_send_pkt(mux_ctx_t *m, uint32_t proto, const uint8_t *hdr, size_t hlen,
                        const uint8_t *data, size_t dlen)
{
    size_t mhlen = (m->version < 2) ? 8 : 16;
    size_t total = mhlen + hlen + dlen;
    if (total > MAX_USB_BULK) return -1;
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
    return xp_write(m->xp, pkt, total);
}

static int mux_send_tcp(mux_ctx_t *m, uint8_t flags, const uint8_t *data, size_t dlen)
{
    uint8_t th[20];
    memset(th, 0, sizeof th);
    wr_be16(th + 0, m->sport);
    wr_be16(th + 2, m->dport);
    wr_be32(th + 4, m->tcp_tx_seq);
    wr_be32(th + 8, m->tcp_tx_ack);
    th[12] = (20 / 4) << 4;
    th[13] = flags;
    wr_be16(th + 14, 512); /* window = 512 << 8 = 131072 */
    int rc = mux_send_pkt(m, MUX_PROTO_TCP, th, 20, data, dlen);
    if (rc == 0) {
        if (flags & TCP_SYN) m->tcp_tx_seq++;
        m->tcp_tx_seq += (uint32_t)dlen;
    }
    return rc;
}

/* Read one complete usbmux packet (stream-safe across both USB bulk & TCP loopback). */
static int mux_recv_one(mux_ctx_t *m, uint8_t *out, size_t cap, unsigned timeout_ms)
{
    uint64_t end_ms = mono_ms() + timeout_ms;
    while (running && !session_abort) {
        if (m->mux_rx.n >= 8) {
            uint32_t expect = rd_be32(m->mux_rx.p + 4);
            if (expect < 8 || expect > cap) return -1;
            if (m->mux_rx.n >= expect) {
                memcpy(out, m->mux_rx.p, expect);
                b_drop(&m->mux_rx, expect);
                return (int)expect;
            }
        }
        if (mono_ms() >= end_ms) break;
        uint8_t tmp[MAX_USB_BULK];
        int r = xp_read(m->xp, tmp, sizeof tmp, 250);
        if (r < 0) return -1;
        if (r > 0 && b_put(&m->mux_rx, tmp, (size_t)r) != 0) return -1;
    }
    return 0;
}

static int mux_handshake(mux_ctx_t *m)
{
    uint8_t vh[12];
    wr_be32(vh, 2); wr_be32(vh + 4, 0); wr_be32(vh + 8, 0);
    m->version = 0;
    if (mux_send_pkt(m, MUX_PROTO_VERSION, vh, 12, NULL, 0) != 0) return -1;
    uint8_t rx[65536];
    uint64_t end_ms = mono_ms() + 3000;
    while (mono_ms() < end_ms && running && !session_abort) {
        int n = mux_recv_one(m, rx, sizeof rx, 600);
        if (n < 0) return -1;
        if (n < 20) continue;
        uint32_t proto = rd_be32(rx);
        if (proto != MUX_PROTO_VERSION) continue;
        uint32_t w2 = rd_be32(rx + 8);
        uint32_t maj = (n >= 28 && (w2 == 0xfeedfaceU || w2 == 0xfacefaceU)) ? rd_be32(rx + 16) : w2;
        if (maj > 10) return -1;
        m->version = (int)maj;
        if (m->version >= 2) {
            uint8_t setup_byte = 0x07;
            if (mux_send_pkt(m, MUX_PROTO_SETUP, NULL, 0, &setup_byte, 1) != 0) return -1;
        }
        return 0;
    }
    return -1;
}

static uint16_t g_next_sport = 1042;
static int mux_tcp_connect(mux_ctx_t *m, uint16_t dport)
{
    m->sport = g_next_sport++;
    if (g_next_sport < 1042 || g_next_sport > 60000) g_next_sport = 1042;
    m->dport = dport;
    m->tcp_tx_seq = 0;
    m->tcp_tx_ack = 0;
    m->tcp_rx.n = 0;
    m->tcp_open = 0;
    if (mux_send_tcp(m, TCP_SYN, NULL, 0) != 0) return -1;
    uint8_t rx[65536];
    uint64_t end_ms = mono_ms() + 3000;
    while (mono_ms() < end_ms && running && !session_abort) {
        int n = mux_recv_one(m, rx, sizeof rx, 500);
        if (n < 0) return -1;
        if (n == 0) continue;
        size_t mhlen = (m->version < 2) ? 8 : 16;
        if (m->version >= 2 && n >= 16) m->rx_seq = rd_be16(rx + 12);
        if (rd_be32(rx) != MUX_PROTO_TCP || (size_t)n < mhlen + 20) continue;
        const uint8_t *th = rx + mhlen;
        uint16_t sp = rd_be16(th), dp = rd_be16(th + 2);
        if (sp != m->dport || dp != m->sport) continue;
        uint8_t fl = th[13];
        if (fl & TCP_RST) return -1;
        if ((fl & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            m->tcp_tx_ack = rd_be32(th + 4) + 1;
            if (mux_send_tcp(m, TCP_ACK, NULL, 0) != 0) return -1;
            m->tcp_open = 1;
            return 0;
        }
    }
    return -1;
}

static int mux_tcp_send_all(mux_ctx_t *m, const uint8_t *data, size_t len)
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

static int mux_tcp_recv_exact(mux_ctx_t *m, uint8_t *out, size_t want, unsigned timeout_ms)
{
    uint8_t rx[65536];
    uint64_t end_ms = mono_ms() + timeout_ms;
    while (m->tcp_rx.n < want && mono_ms() < end_ms && running && !session_abort) {
        int n = mux_recv_one(m, rx, sizeof rx, 400);
        if (n < 0) return -1;
        if (n == 0) continue;
        size_t mhlen = (m->version < 2) ? 8 : 16;
        if (m->version >= 2 && n >= 16) m->rx_seq = rd_be16(rx + 12);
        if (rd_be32(rx) != MUX_PROTO_TCP || (size_t)n < mhlen + 20) continue;
        const uint8_t *th = rx + mhlen;
        if (rd_be16(th) != m->dport || rd_be16(th + 2) != m->sport) continue;
        uint8_t fl = th[13];
        if (fl & TCP_RST) return -1;
        size_t doff = (size_t)((th[12] >> 4) * 4);
        if (doff < 20 || doff > (size_t)n - mhlen) continue;
        size_t plen = (size_t)n - mhlen - doff;
        uint32_t seg_seq = rd_be32(th + 4);
        if (plen > 0) {
            int32_t diff = (int32_t)(m->tcp_tx_ack - seg_seq);
            if (diff == 0) {
                if (b_put(&m->tcp_rx, th + doff, plen) != 0) return -1;
                m->tcp_tx_ack += (uint32_t)plen;
            } else if (diff > 0 && (size_t)diff < plen) {
                size_t skip = (size_t)diff;
                if (b_put(&m->tcp_rx, th + doff + skip, plen - skip) != 0) return -1;
                m->tcp_tx_ack += (uint32_t)(plen - skip);
            }
            mux_send_tcp(m, TCP_ACK, NULL, 0);
        }
        if (fl & TCP_FIN) break;
    }
    if (m->tcp_rx.n < want) return -1;
    memcpy(out, m->tcp_rx.p, want);
    b_drop(&m->tcp_rx, want);
    return 0;
}

static void mux_tcp_close(mux_ctx_t *m)
{
    if (m->tcp_open) {
        mux_send_tcp(m, TCP_RST, NULL, 0);
        m->tcp_open = 0;
    }
    free(m->mux_rx.p); m->mux_rx.p = NULL; m->mux_rx.n = m->mux_rx.cap = 0;
    free(m->tcp_rx.p); m->tcp_rx.p = NULL; m->tcp_rx.n = m->tcp_rx.cap = 0;
}

static int lockdown_rpc(mux_ctx_t *m, const char *req_xml, char **resp_out)
{
    size_t rlen = strlen(req_xml);
    uint8_t lbuf[4];
    wr_be32(lbuf, (uint32_t)rlen);
    if (mux_tcp_send_all(m, lbuf, 4) != 0) return -1;
    if (mux_tcp_send_all(m, (const uint8_t *)req_xml, rlen) != 0) return -1;
    if (mux_tcp_recv_exact(m, lbuf, 4, 5000) != 0) return -1;
    uint32_t dlen = rd_be32(lbuf);
    if (dlen == 0 || dlen > MAX_PLIST_LEN) return -1;
    char *resp = malloc(dlen + 1);
    if (!resp) return -1;
    if (mux_tcp_recv_exact(m, (uint8_t *)resp, dlen, 5000) != 0) { free(resp); return -1; }
    resp[dlen] = 0;
    *resp_out = resp;
    return 0;
}

/* Ensure iPhone is cryptographically paired via lockdownd (port 62078). Returns 0 if paired. */
static int ensure_iphone_paired(xport_t *mux_xp, const char *udid)
{
    if (ensure_host_identity() != 0) { lg("host identity init failed"); return -1; }
    char mudid[32]; mask_udid(udid, mudid, sizeof mudid);

    mux_ctx_t m;
    memset(&m, 0, sizeof m);
    m.xp = mux_xp;
    int rc = -1;
    char *resp = NULL;
    if (mux_handshake(&m) != 0) { lg("usbmux v2 handshake failed"); goto out; }
    if (mux_tcp_connect(&m, 62078) != 0) { lg("usbmux connect lockdownd(62078) failed"); goto out; }

    const char *qtype =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Label</key><string>dh-imirror</string>"
        "<key>ProtocolVersion</key><string>2</string>"
        "<key>Request</key><string>QueryType</string>"
        "</dict></plist>\n";
    if (lockdown_rpc(&m, qtype, &resp) != 0) { lg("lockdownd QueryType failed"); goto out; }
    if (!strstr(resp, "com.apple.mobile.lockdown")) { lg("unexpected QueryType reply"); goto out; }
    free(resp); resp = NULL;

    /* 1. Try existing pairing record first via iOS 7+ StartSession (ValidatePair is deprecated on modern iOS) */
    char pair_path[320];
    snprintf(pair_path, sizeof pair_path, "%s/%s.plist", lockdown_dir, udid);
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
                "<key>Label</key><string>dh-imirror</string>"
                "<key>ProtocolVersion</key><string>2</string>"
                "<key>Request</key><string>StartSession</string>"
                "<key>HostID</key><string>%s</string>"
                "<key>SystemBUID</key><string>%s</string>"
                "</dict></plist>\n",
                hid, sbuid);
            if (lockdown_rpc(&m, req, &resp) == 0) {
                char err_s[64] = { 0 };
                if (xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s) != 0) {
                    lg("iPhone %s StartSession OK (cached trust)", mudid);
                    free(saved); free(resp); resp = NULL;
                    rc = 0; goto out;
                }
                lg("iPhone %s StartSession rejected (%s), re-pairing", mudid, err_s);
                free(resp); resp = NULL;
            }
        }
        free(saved);
    }

    /* 2. Fresh pairing flow: GetValue(DevicePublicKey) -> sign DeviceCert -> Pair retry loop */
    const char *getpk =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Label</key><string>dh-imirror</string>"
        "<key>ProtocolVersion</key><string>2</string>"
        "<key>Request</key><string>GetValue</string>"
        "<key>Key</key><string>DevicePublicKey</string>"
        "</dict></plist>\n";
    char dev_pk_b64[2400];
    uint8_t dev_pk_raw[1800];
    size_t dev_pk_len = 0;
    for (int attempt = 0; attempt < 20 && running && !session_abort; attempt++) {
        if (lockdown_rpc(&m, getpk, &resp) != 0) { lg("GetValue(DevicePublicKey) RPC failed"); goto out; }
        if (xml_extract_tag(resp, "Value", "data", dev_pk_b64, sizeof dev_pk_b64) == 0 &&
            b64_decode_str(dev_pk_b64, dev_pk_raw, sizeof dev_pk_raw, &dev_pk_len) == 0) {
            free(resp); resp = NULL;
            break;
        }
        char err_s[64] = { 0 };
        xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s);
        free(resp); resp = NULL;
        set_status("UNLOCK_PHONE");
        lg("iPhone %s waiting for unlock (%s)...", mudid, err_s[0] ? err_s : "locked");
        usleep(1500000);
    }
    if (dev_pk_len == 0) goto out;

    char dev_cert_pem[2400];
    if (sign_device_cert(dev_pk_raw, dev_pk_len, dev_cert_pem, sizeof dev_cert_pem) != 0) {
        lg("sign_device_cert failed"); goto out;
    }
    char dcert_b64[3400], hcert_b64[3400], rcert_b64[3400];
    b64_encode_str((const uint8_t *)dev_cert_pem, strlen(dev_cert_pem), dcert_b64, sizeof dcert_b64);
    b64_encode_str((const uint8_t *)g_host.host_cert_pem, strlen(g_host.host_cert_pem), hcert_b64, sizeof hcert_b64);
    b64_encode_str((const uint8_t *)g_host.root_cert_pem, strlen(g_host.root_cert_pem), rcert_b64, sizeof rcert_b64);

    char *pair_req = malloc(16384);
    if (!pair_req) goto out;
    snprintf(pair_req, 16384,
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<plist version=\"1.0\"><dict>"
        "<key>Label</key><string>dh-imirror</string>"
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
        dcert_b64, hcert_b64, rcert_b64, g_host.host_id, g_host.system_buid);

    for (int attempt = 0; attempt < 40 && running && !session_abort; attempt++) {
        if (lockdown_rpc(&m, pair_req, &resp) != 0) { lg("Pair RPC failed"); break; }
        char err_s[64] = { 0 };
        if (xml_extract_tag(resp, "Error", "string", err_s, sizeof err_s) != 0) {
            /* Success! Extract EscrowBag if present and save pairing record atomically (0600) */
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
                    dcert_b64, hcert_b64, rcert_b64, g_host.host_id, g_host.system_buid,
                    escrow[0] ? "<key>EscrowBag</key><data>" : "", escrow, escrow[0] ? "</data>" : "");
                int saved_ok = (n > 0 && write_file_secure(pair_path, rec, (size_t)n) == 0);
                free(rec);
                lg("iPhone %s PAIRED (%s)", mudid, saved_ok ? "saved 0600" : "WARN save failed");
            }
            free(resp); resp = NULL;
            rc = 0;
            break;
        }
        free(resp); resp = NULL;
        if (strcmp(err_s, "UserDeniedPairing") == 0) {
            set_status("USER_DENIED");
            want_active = 0;
            lg("iPhone %s user denied trust -> stopping retry", mudid);
            break;
        }
        set_status(strcmp(err_s, "PasswordProtected") == 0 ? "UNLOCK_PHONE" : "PAIRING_WAIT");
        if (attempt == 0 || attempt % 5 == 0)
            lg("iPhone %s waiting for [Trust] (%s)...", mudid, err_s);
        usleep(1500000);
    }
    free(pair_req);
out:
    free(resp);
    mux_tcp_close(&m);
    return rc;
}

/* ---------- CoreMedia CMIO (Valeria) Binary Protocol ---------- */
#define M_PING 0x70696e67U
#define M_SYNC 0x73796e63U
#define M_ASYN 0x6173796eU
#define M_RPLY 0x72706c79U
#define M_CWPA 0x63777061U
#define M_CVRP 0x63767270U
#define M_AFMT 0x61666d74U
#define M_CLOK 0x636c6f6bU
#define M_TIME 0x74696d65U
#define M_SKEW 0x736b6577U
#define M_OG   0x676f2120U
#define M_STOP 0x73746f70U
#define M_HPD1 0x68706431U
#define M_HPD0 0x68706430U
#define M_HPA0 0x68706130U
#define M_NEED 0x6e656564U
#define M_FEED 0x66656564U
#define M_EAT  0x65617421U
#define M_RELS 0x72656c73U
#define M_DICT 0x64696374U
#define M_KEYV 0x6b657976U
#define M_STRK 0x7374726bU
#define M_IDXK 0x6964786bU
#define M_BULV 0x62756c76U
#define M_NMBV 0x6e6d6276U
#define M_DATV 0x64617476U
#define M_STRV 0x73747276U
#define M_SBUF 0x73627566U
#define M_SDAT 0x73646174U
#define M_FDSC 0x66647363U
#define M_MDIA 0x6d646961U
#define M_VIDE 0x76696465U
#define M_VDIM 0x7664696dU
#define M_CODC 0x636f6463U
#define M_AVC1 0x61766331U
#define M_EXTN 0x6578746eU
#define EMPTY_CFTYPE 1ULL

static size_t cm_put_hdr(uint8_t *p, uint32_t len, uint32_t magic)
{
    wr_le32(p, len); wr_le32(p + 4, magic); return 8;
}

static size_t cm_kv_bool(uint8_t *p, const char *k, int v)
{
    size_t kl = strlen(k);
    uint32_t klen = (uint32_t)(8 + kl), vlen = 9, tot = 8 + klen + vlen;
    cm_put_hdr(p, tot, M_KEYV);
    cm_put_hdr(p + 8, klen, M_STRK); memcpy(p + 16, k, kl);
    cm_put_hdr(p + 8 + klen, vlen, M_BULV); p[8 + klen + 8] = v ? 1 : 0;
    return tot;
}

static size_t cm_kv_u32(uint8_t *p, const char *k, uint32_t v)
{
    size_t kl = strlen(k);
    uint32_t klen = (uint32_t)(8 + kl), vlen = 13, tot = 8 + klen + vlen;
    cm_put_hdr(p, tot, M_KEYV);
    cm_put_hdr(p + 8, klen, M_STRK); memcpy(p + 16, k, kl);
    cm_put_hdr(p + 8 + klen, vlen, M_NMBV);
    p[8 + klen + 8] = 3; wr_le32(p + 8 + klen + 9, v);
    return tot;
}

static size_t cm_kv_f64(uint8_t *p, const char *k, double v)
{
    size_t kl = strlen(k);
    uint32_t klen = (uint32_t)(8 + kl), vlen = 17, tot = 8 + klen + vlen;
    uint64_t bits = 0; memcpy(&bits, &v, 8);
    cm_put_hdr(p, tot, M_KEYV);
    cm_put_hdr(p + 8, klen, M_STRK); memcpy(p + 16, k, kl);
    cm_put_hdr(p + 8 + klen, vlen, M_NMBV);
    p[8 + klen + 8] = 6; wr_le64(p + 8 + klen + 9, bits);
    return tot;
}

/* Build ASYN HPD1 with Valeria=true + DisplaySize={Width,Height} (NO HEVC!) */
static size_t build_asyn_hpd1(uint8_t *out, int w, int h)
{
    uint8_t dsz[128];
    size_t doff = 8;
    doff += cm_kv_f64(dsz + doff, "Width", (double)w);
    doff += cm_kv_f64(dsz + doff, "Height", (double)h);
    cm_put_hdr(dsz, (uint32_t)doff, M_DICT);

    uint8_t dict[256];
    size_t off = 8;
    off += cm_kv_bool(dict + off, "Valeria", 1);
    /* DisplaySize keyv entry */
    const char *dsk = "DisplaySize";
    size_t dskl = strlen(dsk);
    uint32_t klen = (uint32_t)(8 + dskl), kvlen = (uint32_t)(8 + klen + doff);
    cm_put_hdr(dict + off, kvlen, M_KEYV);
    cm_put_hdr(dict + off + 8, klen, M_STRK); memcpy(dict + off + 16, dsk, dskl);
    memcpy(dict + off + 8 + klen, dsz, doff);
    off += kvlen;
    cm_put_hdr(dict, (uint32_t)off, M_DICT);

    uint32_t tot = (uint32_t)(20 + off);
    wr_le32(out, tot);
    wr_le32(out + 4, M_ASYN);
    wr_le64(out + 8, EMPTY_CFTYPE);
    wr_le32(out + 16, M_HPD1);
    memcpy(out + 20, dict, off);
    return tot;
}

static size_t build_asyn_simple(uint8_t *out, uint64_t clk_ref, uint32_t subtype)
{
    wr_le32(out, 20);
    wr_le32(out + 4, M_ASYN);
    wr_le64(out + 8, clk_ref);
    wr_le32(out + 16, subtype);
    return 20;
}

static size_t build_clk_reply(uint8_t *out, uint64_t corr, uint64_t clk_ref)
{
    wr_le32(out, 28);
    wr_le32(out + 4, M_RPLY);
    wr_le64(out + 8, corr);
    wr_le32(out + 16, 0);
    wr_le64(out + 20, clk_ref);
    return 28;
}

static size_t build_afmt_reply(uint8_t *out, uint64_t corr)
{
    uint8_t dict[64];
    size_t off = 8;
    off += cm_kv_u32(dict + off, "Error", 0);
    cm_put_hdr(dict, (uint32_t)off, M_DICT);
    uint32_t tot = (uint32_t)(20 + off);
    wr_le32(out, tot);
    wr_le32(out + 4, M_RPLY);
    wr_le64(out + 8, corr);
    wr_le32(out + 16, 0);
    memcpy(out + 20, dict, off);
    return tot;
}

/* Parse IndexKeyDict to find uint16 key -> pointer & len of value payload (after 8B header) */
static const uint8_t *idxdict_find(const uint8_t *p, size_t n, uint32_t exp_magic, uint16_t want_k,
                                   uint32_t *out_vmagic, size_t *out_vlen)
{
    if (n < 8) return NULL;
    uint32_t dlen = rd_le32(p), dmag = rd_le32(p + 4);
    if (dmag != exp_magic || dlen < 8 || dlen > n) return NULL;
    size_t off = 8;
    while (dlen - off >= 8) {
        uint32_t kvlen = rd_le32(p + off), kvmag = rd_le32(p + off + 4);
        if (kvmag != M_KEYV || kvlen < 16 || kvlen > dlen - off) break;
        const uint8_t *kv = p + off + 8;
        size_t kvrem = kvlen - 8;
        if (kvrem < 18) break;
        uint32_t klen = rd_le32(kv), kmag = rd_le32(kv + 4);
        if (kmag == M_IDXK && klen >= 10 && klen <= kvrem - 8) {
            uint16_t k = rd_le16(kv + 8);
            const uint8_t *val = kv + klen;
            uint32_t vlen = rd_le32(val), vmag = rd_le32(val + 4);
            if (k == want_k && vlen >= 8 && vlen <= kvrem - klen) {
                if (out_vmagic) *out_vmagic = vmag;
                if (out_vlen) *out_vlen = vlen;
                return val;
            }
        }
        off += kvlen;
    }
    return NULL;
}

/* Extract Annex-B SPS/PPS from ISO 14496-15 avcC record */
static int parse_avcc_to_annexb(const uint8_t *avcc, size_t n, buf_t *out, int *nal_len_bytes)
{
    if (n < 7 || avcc[0] != 1) return -1;
    *nal_len_bytes = (avcc[4] & 3) + 1;
    out->n = 0;
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    size_t off = 6;
    int nsps = avcc[5] & 0x1f;
    for (int i = 0; i < nsps; i++) {
        if (off + 2 > n) return -1;
        uint16_t sl = rd_be16(avcc + off); off += 2;
        if (off + sl > n) return -1;
        if (b_put(out, sc, 4) != 0 || b_put(out, avcc + off, sl) != 0) return -1;
        off += sl;
    }
    if (off >= n) return (out->n > 0) ? 0 : -1;
    int npps = avcc[off++];
    for (int i = 0; i < npps; i++) {
        if (off + 2 > n) return -1;
        uint16_t pl = rd_be16(avcc + off); off += 2;
        if (off + pl > n) return -1;
        if (b_put(out, sc, 4) != 0 || b_put(out, avcc + off, pl) != 0) return -1;
        off += pl;
    }
    return (out->n > 0) ? 0 : -1;
}

typedef struct {
    xport_t *xp;
    uint64_t dev_audio_clk;
    uint64_t dev_video_clk;
    uint64_t host_clk_start_ns;
    int have_video_clk;
    uint32_t cur_w, cur_h;
    int nal_len_bytes;
    buf_t sps_pps;
    int wait_next_idr;
    uint64_t wait_idr_since_ms;
    int need_pending;
    int need_reconnect;
    int sent_sps_pps;
    unsigned last_vwr_gen;
    unsigned long frames, drops, bytes;
    uint64_t stat_t0_ms;
    int got_rels;
    int got_ping, got_cwpa, got_cvrp, got_video;    /* protocol progress; got_video = first FEED */
} cmio_t;

static void cmio_handle_fdsc(cmio_t *c, const uint8_t *p, size_t n)
{
    if (n < 8 || rd_le32(p + 4) != M_FDSC) return;
    uint32_t flen = rd_le32(p);
    if (flen < 8 || flen > n) return;
    size_t off = 8;
    uint32_t mdia = 0, w = 0, h = 0, codc = 0;
    const uint8_t *extn = NULL; size_t extn_n = 0;
    while (flen - off >= 8) {
        uint32_t alen = rd_le32(p + off), amag = rd_le32(p + off + 4);
        if (alen < 8 || alen > flen - off) break;
        if (amag == M_MDIA && alen >= 12) mdia = rd_le32(p + off + 8);
        else if (amag == M_VDIM && alen >= 16) { w = rd_le32(p + off + 8); h = rd_le32(p + off + 12); }
        else if (amag == M_CODC && alen >= 12) codc = rd_le32(p + off + 8);
        else if (amag == M_EXTN) { extn = p + off; extn_n = alen; }
        off += alen;
    }
    if (mdia != M_VIDE) return;
    if (codc != M_AVC1) {
        lg("UNSUPPORTED codec 0x%08x (need avc1 H.264, DH cannot decode HEVC)", codc);
        set_status("ERROR UNSUPPORTED_CODEC");
        want_active = 0;
        session_abort = 1;
        return;
    }
    if (extn) {
        uint32_t vm1 = 0, vm2 = 0; size_t vl1 = 0, vl2 = 0;
        const uint8_t *d49 = idxdict_find(extn, extn_n, M_EXTN, 49, &vm1, &vl1);
        if (d49 && vm1 == M_DICT) {
            const uint8_t *d105 = idxdict_find(d49, vl1, M_DICT, 105, &vm2, &vl2);
            if (d105 && vm2 == M_DATV && vl2 > 8) {
                buf_t tmp_sps = { 0 };
                int tmp_nlb = 4;
                if (parse_avcc_to_annexb(d105 + 8, vl2 - 8, &tmp_sps, &tmp_nlb) == 0) {
                    free(c->sps_pps.p);
                    c->sps_pps = tmp_sps;
                    c->nal_len_bytes = tmp_nlb;
                    c->sent_sps_pps = 0;
                    if (w != c->cur_w || h != c->cur_h) {
                        lg("video format %ux%u (was %ux%u), SPS+PPS=%zuB -> clean sink reset",
                           w, h, c->cur_w, c->cur_h, c->sps_pps.n);
                        if (c->cur_w != 0) vwr_flush_and_close();
                        c->cur_w = w; c->cur_h = h;
                        c->wait_next_idr = 1;
                        set_status("STREAMING %ux%u", w, h);
                    }
                } else {
                    free(tmp_sps.p);
                }
            }
        }
    }
}

static void cmio_handle_sdat(cmio_t *c, const uint8_t *sdat, size_t sn)
{
    if (!sn || !shown || sn > MAX_CMIO_FRAME) return;
    unsigned vg = vwr_get_gen();
    if (vg != c->last_vwr_gen) {
        c->last_vwr_gen = vg;
        c->wait_next_idr = 1;
        c->sent_sps_pps = 0;
    }
    int nlb = (c->nal_len_bytes >= 1 && c->nal_len_bytes <= 4) ? c->nal_len_bytes : 4;
    static const uint8_t sc[4] = { 0, 0, 0, 1 };
    static const uint8_t aud[6] = { 0, 0, 0, 1, 9, 0xf0 };

    /* 32-bit wrap-safe scan of AVCC NALUs */
    int has_idr = 0, all_nonref = 1;
    size_t off = 0, nal_cnt = 0;
    while (sn - off >= (size_t)nlb) {
        uint32_t nl = 0;
        for (int i = 0; i < nlb; i++) nl = (nl << 8) | sdat[off + i];
        off += (size_t)nlb;
        if (nl == 0 || nl > sn - off) break;
        uint8_t h0 = sdat[off];
        int ntype = h0 & 0x1f;
        int nref = (h0 >> 5) & 3;
        if (ntype == 5) has_idr = 1;
        if (nref != 0) all_nonref = 0;
        nal_cnt++;
        off += nl;
    }
    if (nal_cnt == 0) return;

    int qlen = vwr_get_qlen();
    uint64_t now_f = mono_ms();
    if (c->wait_next_idr && !has_idr) {
        c->drops++;
        if (c->wait_idr_since_ms == 0) c->wait_idr_since_ms = now_f;
        else if (now_f - c->wait_idr_since_ms > 3000) {
            lg("wait_next_idr stuck >3s -> requesting clean CMIO reconnect for fresh IDR");
            c->need_reconnect = 1;
        }
        return;
    }
    if (qlen >= 2 && all_nonref && !has_idr) { c->drops++; return; }
    if (qlen >= VWR_SLOTS && !has_idr) {
        c->wait_next_idr = 1;
        if (c->wait_idr_since_ms == 0) c->wait_idr_since_ms = now_f;
        c->drops++;
        return;
    }

    /* Exact capacity even when nlb < 4 (each NALU grows by at most 4 - nlb bytes) */
    size_t extra_sc = (size_t)(4 - nlb) * nal_cnt;
    size_t cap = sn + extra_sc + 64 + ((has_idr || !c->sent_sps_pps) ? c->sps_pps.n : 0);
    uint8_t *au = malloc(cap);
    if (!au) return;
    size_t outn = 0;
    int incl_sps = 0;
    if ((has_idr || !c->sent_sps_pps) && c->sps_pps.n > 0) {
        memcpy(au + outn, c->sps_pps.p, c->sps_pps.n);
        outn += c->sps_pps.n;
        incl_sps = 1;
    }
    off = 0;
    while (sn - off >= (size_t)nlb) {
        uint32_t nl = 0;
        for (int i = 0; i < nlb; i++) nl = (nl << 8) | sdat[off + i];
        off += (size_t)nlb;
        if (nl == 0 || nl > sn - off) break;
        if (cap - outn < 10 || nl > cap - outn - 10) break;
        memcpy(au + outn, sc, 4); outn += 4;
        memcpy(au + outn, sdat + off, nl); outn += nl;
        off += nl;
    }
    if (outn == 0) { free(au); return; }
    memcpy(au + outn, aud, 6); outn += 6;

    if (vwr_try_enqueue(au, outn, has_idr)) {
        if (incl_sps) c->sent_sps_pps = 1;
        if (has_idr) { c->wait_next_idr = 0; c->wait_idr_since_ms = 0; }
        c->got_video = 1;
        c->frames++;
        c->bytes += (unsigned long)outn;
    } else {
        c->wait_next_idr = 1;
        if (c->wait_idr_since_ms == 0) c->wait_idr_since_ms = mono_ms();
        c->drops++;
    }

    uint64_t now = mono_ms();
    if (c->stat_t0_ms == 0) c->stat_t0_ms = now;
    if (now - c->stat_t0_ms >= 5000) {
        double dt = (double)(now - c->stat_t0_ms);
        double fps = (double)c->frames * 1000.0 / dt;
        double kbps = (double)c->bytes * 8.0 / dt;
        pthread_mutex_lock(&vwr_lock);
        unsigned long avg_wr = v_wr_cnt ? (v_wr_sum_ms / v_wr_cnt) : 0;
        unsigned long max_wr = v_wr_max_ms;
        v_wr_sum_ms = v_wr_max_ms = v_wr_cnt = 0;
        pthread_mutex_unlock(&vwr_lock);
        lg("stats: res=%ux%u fps=%.1f kbps=%.0f wr=%lu/%lums drops=%lu",
           c->cur_w, c->cur_h, fps, kbps, avg_wr, max_wr, c->drops);
        c->frames = c->drops = c->bytes = 0;
        c->stat_t0_ms = now;
    }
}

static void cmio_handle_feed(cmio_t *c, const uint8_t *payload, size_t plen)
{
    if (plen < 8 || rd_le32(payload + 4) != M_SBUF) return;
    uint32_t slen = rd_le32(payload);
    if (slen > plen) slen = (uint32_t)plen;
    if (slen < 8) return;
    size_t off = 8;
    const uint8_t *sdat = NULL; size_t sdat_n = 0;
    while (slen - off >= 8) {
        uint32_t alen = rd_le32(payload + off), amag = rd_le32(payload + off + 4);
        if (alen < 8 || alen > slen - off) break;
        if (amag == M_FDSC) cmio_handle_fdsc(c, payload + off, alen);
        else if (amag == M_SDAT && alen > 8) { sdat = payload + off + 8; sdat_n = alen - 8; }
        off += alen;
    }
    if (sdat && sdat_n) cmio_handle_sdat(c, sdat, sdat_n);
}

/* Dispatch one CMIO frame (payload AFTER the outer 4-byte LE length field) */
static int cmio_dispatch(cmio_t *c, const uint8_t *d, size_t n)
{
    if (n < 4) return 0;
    uint32_t magic = rd_le32(d);
    uint8_t out[512];
    if (magic == M_PING) {
        if (!c->got_ping) { c->got_ping = 1; lg("CMIO PING received -> replying"); }
        wr_le32(out, 16); wr_le32(out + 4, M_PING); wr_le64(out + 8, 0x0000000100000000ULL);
        return xp_write(c->xp, out, 16);
    }
    if (magic == M_SYNC && n >= 24) {
        uint64_t clk_ref = rd_le64(d + 4);
        uint32_t sub = rd_le32(d + 12);
        uint64_t corr = rd_le64(d + 16);
        (void)clk_ref;
        if (sub == M_CWPA && n >= 32) {
            c->dev_audio_clk = rd_le64(d + 24);
            size_t hlen = build_asyn_hpd1(out, disp_w, disp_h);
            /* Match QuickTime/QVH: send HPD1 twice before CWPA reply; omit HPA1 to keep BT A2DP! */
            if (xp_write(c->xp, out, hlen) != 0) return -1;
            if (xp_write(c->xp, out, hlen) != 0) return -1;
            size_t rlen = build_clk_reply(out, corr, c->dev_audio_clk + 1000ULL);
            lg("CMIO CWPA -> sent HPD1(%dx%d, H.264 only) x2 + RPLY (no HPA1 -> BT A2DP)", disp_w, disp_h);
            if (xp_write(c->xp, out, rlen) != 0) return -1;
            c->got_cwpa = 1;
            return 0;
        }
        if (sub == M_CVRP && n >= 32) {
            c->dev_video_clk = rd_le64(d + 24);
            c->have_video_clk = 1;
            size_t nlen = build_asyn_simple(out, c->dev_video_clk, M_NEED);
            if (xp_write(c->xp, out, nlen) != 0) return -1;
            size_t rlen = build_clk_reply(out, corr, c->dev_video_clk + 0x1000AFULL);
            lg("CMIO CVRP -> sent NEED + RPLY");
            if (xp_write(c->xp, out, rlen) != 0) return -1;
            c->got_cvrp = 1;
            return 0;
        }
        if (sub == M_CLOK) {
            c->host_clk_start_ns = mono_ns();
            size_t rlen = build_clk_reply(out, corr, clk_ref + 0x10000ULL);
            return xp_write(c->xp, out, rlen);
        }
        if (sub == M_TIME) {
            uint64_t elapsed = mono_ns() - c->host_clk_start_ns;
            wr_le32(out, 44); wr_le32(out + 4, M_RPLY); wr_le64(out + 8, corr); wr_le32(out + 16, 0);
            wr_le64(out + 20, elapsed); wr_le32(out + 28, 1000000000U); wr_le32(out + 32, 1); wr_le64(out + 36, 0);
            return xp_write(c->xp, out, 44);
        }
        if (sub == M_AFMT) {
            size_t rlen = build_afmt_reply(out, corr);
            return xp_write(c->xp, out, rlen);
        }
        if (sub == M_SKEW) {
            double sk = 48000.0; uint64_t bits = 0; memcpy(&bits, &sk, 8);
            wr_le32(out, 28); wr_le32(out + 4, M_RPLY); wr_le64(out + 8, corr); wr_le32(out + 16, 0);
            wr_le64(out + 20, bits);
            return xp_write(c->xp, out, 28);
        }
        if (sub == M_OG || sub == M_STOP) {
            wr_le32(out, 24); wr_le32(out + 4, M_RPLY); wr_le64(out + 8, corr); wr_le64(out + 16, 0);
            int rc = xp_write(c->xp, out, 24);
            if (sub == M_STOP) { lg("CMIO STOP received"); return 1; }
            return rc;
        }
        lg("CMIO unknown SYNC sub=0x%08x", sub);
        return 0;
    }
    if (magic == M_ASYN && n >= 16) {
        uint32_t sub = rd_le32(d + 12);
        if (sub == M_FEED) {
            cmio_handle_feed(c, d + 16, n - 16);
            if (c->need_reconnect) return -1;
            if (c->have_video_clk) {
                /* Credit-based NEED backpressure: withhold NEED while sink queue is saturated (e.g. cold gst-launch) */
                if (vwr_get_qlen() < VWR_SLOTS - 1) {
                    size_t nlen = build_asyn_simple(out, c->dev_video_clk, M_NEED);
                    c->need_pending = 0;
                    return xp_write(c->xp, out, nlen);
                }
                c->need_pending = 1;
            }
            return 0;
        }
        if (sub == M_EAT) return 0; /* discard audio samples; iPhone stays on BT A2DP */
        if (sub == M_RELS) { c->got_rels = 1; return 0; }
        return 0;
    }
    return 0;
}

/* want_cfg: USB configuration that carries Valeria (-1 for the TCP test transport).
 * handshake_ok (may be NULL): set to 1 when the phone got as far as CWPA or sent video. */
static int run_cmio_loop(xport_t *qt_xp, int enforce_want_active, int want_cfg, int *handshake_ok)
{
    cmio_t c;
    memset(&c, 0, sizeof c);
    c.xp = qt_xp;
    c.host_clk_start_ns = mono_ns();
    c.nal_len_bytes = 4;

    buf_t rx = { 0 };
    uint8_t tmp[MAX_USB_BULK];
    uint64_t loop_start_ms = mono_ms();
    uint64_t startup_deadline_ms = loop_start_ms + 12000ULL;
    uint64_t last_rx_ms = loop_start_ms;
    int prev_stage = 0;
    int got_any_rx = 0;
    int kicked_halt = 0;
    int rc = 0;

    while (running && !session_abort && (!enforce_want_active || want_active)) {
        /* Rolling startup deadline through PING -> CWPA -> CVRP -> first validated video AU */
        if (qt_xp->uh && !c.got_video) {
            int stage = (c.got_cvrp ? 3 : (c.got_cwpa ? 2 : (c.got_ping ? 1 : 0)));
            uint64_t now_s = mono_ms();
            if (stage > prev_stage) {
                prev_stage = stage;
                startup_deadline_ms = now_s + 12000ULL;
            }
            if (now_s >= startup_deadline_ms) {
                int cchk = -1;
                int gr = U.get_configuration(qt_xp->uh, &cchk);
                lg("CMIO startup timeout: ping=%d cwpa=%d cvrp=%d vid=%d (active_cfg=%d rc=%d) -> retrying cleanly",
                   c.got_ping, c.got_cwpa, c.got_cvrp, c.got_video, cchk, gr);
                rc = -1;
                break;
            }
            if (!kicked_halt && !got_any_rx && now_s - loop_start_ms >= 4000) {
                kicked_halt = 1;
                int cchk = -1;
                int gr = U.get_configuration(qt_xp->uh, &cchk);
                int c1 = U.clear_halt(qt_xp->uh, qt_xp->ep_in);
                int c2 = U.clear_halt(qt_xp->uh, qt_xp->ep_out);
                lg("CMIO waiting for PING (4s): active_cfg=%d(rc=%d, want %d) clear_halt in=%d out=%d",
                   cchk, gr, want_cfg, c1, c2);
                if (gr != 0 || (cchk > 0 && cchk != want_cfg)) { rc = -1; break; }
            }
        }
        if (c.need_pending && c.have_video_clk && vwr_get_qlen() < VWR_SLOTS - 1) {
            uint8_t nbuf[20];
            size_t nlen = build_asyn_simple(nbuf, c.dev_video_clk, M_NEED);
            c.need_pending = 0;
            if (xp_write(qt_xp, nbuf, nlen) != 0) { rc = -1; break; }
        }
        int r = xp_read(qt_xp, tmp, sizeof tmp, c.need_pending ? 20 : 300);
        if (r < 0) { lg("CMIO transport read error (err=%d got_rx=%d)", qt_xp->last_err, got_any_rx); rc = -1; break; }
        if (r == 0) {
            uint64_t now_r = mono_ms();
            if (c.wait_next_idr && c.wait_idr_since_ms > 0 && now_r - c.wait_idr_since_ms > 3000) {
                lg("idle wait_next_idr >3s -> requesting clean CMIO reconnect for fresh IDR");
                c.need_reconnect = 1;
                rc = -1;
                break;
            }
            /* Static/locked iPhone sends 0 packets when HPA1 is omitted; probe USB liveness instead of killing! */
            if (now_r - last_rx_ms > 5000) {
                last_rx_ms = now_r;
                if (qt_xp->uh) {
                    int cchk = -1;
                    if (U.get_configuration(qt_xp->uh, &cchk) != 0) { lg("USB device gone"); rc = -1; break; }
                }
            }
            continue;
        }
        if (!got_any_rx) {
            got_any_rx = 1;
            lg("CMIO first RX: %d bytes (hdr=%02x %02x %02x %02x %02x %02x %02x %02x)",
               r, r > 0 ? tmp[0] : 0, r > 1 ? tmp[1] : 0, r > 2 ? tmp[2] : 0, r > 3 ? tmp[3] : 0,
               r > 4 ? tmp[4] : 0, r > 5 ? tmp[5] : 0, r > 6 ? tmp[6] : 0, r > 7 ? tmp[7] : 0);
        }
        last_rx_ms = mono_ms();
        if (b_put(&rx, tmp, (size_t)r) != 0) { rc = -1; break; }
        while (rx.n >= 4) {
            uint32_t flen = rd_le32(rx.p);
            if (flen < 8 || flen > MAX_CMIO_FRAME) {
                lg("CMIO invalid frame len=%u -> abort", flen);
                rc = -1; goto done;
            }
            if (rx.n < flen) break;
            int dr = cmio_dispatch(&c, rx.p + 4, flen - 4);
            b_drop(&rx, flen);
            if (dr != 0) { rc = (dr > 0) ? 0 : -1; goto done; }
        }
    }
done:
    lg("CMIO loop over: rc=%d ping=%d cwpa=%d cvrp=%d vid=%d", rc, c.got_ping, c.got_cwpa, c.got_cvrp, c.got_video);
    if (handshake_ok) *handshake_ok = c.got_video;
    /* Bounded 400ms HPA0/HPD0 teardown on real stop or IDR reconnect so shutdown stays well within start-im.sh's 4s budget */
    int real_stop = (!want_active || !running || session_abort || c.got_rels || rc == 0);
    if (real_stop || c.need_reconnect) {
        uint8_t stop_pkt[20];
        if (c.dev_audio_clk) {
            build_asyn_simple(stop_pkt, c.dev_audio_clk, M_HPA0);
            xp_write_tmo(qt_xp, stop_pkt, 20, 400);
        }
        build_asyn_simple(stop_pkt, EMPTY_CFTYPE, M_HPD0);
        xp_write_tmo(qt_xp, stop_pkt, 20, 400);
    }
    if (rc == 0) {
        for (int w = 0; w < 30 && !vwr_is_idle(); w++) usleep(20000);
        vwr_close_mode(0);
    } else {
        vwr_flush_and_close();
    }
    free(rx.p);
    free(c.sps_pps.p);
    return rc;
}

/* ---------- USB Apple Device Discovery, Mode Switch & Session ---------- */
static int find_apple_device(libusb_device_handle **out_h, char udid_out[64],
                             apple_cfg_t *out_qt_cfg, apple_cfg_t *out_mux_cfg,
                             const char *match_udid)
{
    libusb_device **list = NULL;
    ssize_t cnt = U.get_device_list(uctx, &list);
    if (cnt < 0 || !list) return -1;
    int found = 0;
    memset(out_qt_cfg, 0, sizeof *out_qt_cfg); out_qt_cfg->qt_iface = -1;
    memset(out_mux_cfg, 0, sizeof *out_mux_cfg); out_mux_cfg->mux_iface = -1;

    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor dd;
        if (U.get_device_descriptor(list[i], &dd) != 0) continue;
        if (dd.idVendor != APPLE_VID || dd.idProduct < APPLE_PID_MIN || dd.idProduct > APPLE_PID_MAX) continue;
        libusb_device_handle *h = NULL;
        if (U.open(list[i], &h) != 0) continue;

        udid_out[0] = 0;
        if (dd.iSerialNumber)
            U.get_string_descriptor_ascii(h, dd.iSerialNumber, (uint8_t *)udid_out, 63);
        if (!udid_out[0]) snprintf(udid_out, 64, "apple-%04x", dd.idProduct);
        if (match_udid && match_udid[0] && strcmp(udid_out, match_udid) != 0) {
            U.close(h);
            continue;
        }

        int active_cfg = -1;
        U.get_configuration(h, &active_cfg);

        char summary[256];
        size_t slen = 0;
        summary[0] = 0;
        for (uint8_t ci = 0; ci < dd.bNumConfigurations; ci++) {
            struct libusb_config_descriptor *cfg = NULL;
            if (U.get_config_descriptor(list[i], ci, &cfg) != 0 || !cfg) continue;
            if (slen < sizeof summary - 32) {
                slen += (size_t)snprintf(summary + slen, sizeof summary - slen, "%scfg%u(", ci ? " " : "", cfg->bConfigurationValue);
                for (int ii = 0; ii < cfg->bNumInterfaces && slen < sizeof summary - 24; ii++) {
                    if (cfg->interface[ii].num_altsetting > 0) {
                        const struct libusb_interface_descriptor *a = &cfg->interface[ii].altsetting[0];
                        slen += (size_t)snprintf(summary + slen, sizeof summary - slen, "%s%d:%02x/%02x/%02x",
                            ii ? "," : "", a->bInterfaceNumber, a->bInterfaceClass, a->bInterfaceSubClass, a->bInterfaceProtocol);
                    }
                }
                if (slen < sizeof summary - 4) slen += (size_t)snprintf(summary + slen, sizeof summary - slen, ")");
            }
            apple_cfg_t ac;
            if (inspect_config(cfg, &ac)) {
                if (ac.qt_iface >= 0 && out_qt_cfg->qt_iface < 0) *out_qt_cfg = ac;
                /* Prefer active USB configuration for usbmux pairing (avoids -EBUSY against OEM Config 4!) */
                if (ac.mux_iface >= 0 && (out_mux_cfg->mux_iface < 0 || ac.cfg_val == active_cfg)) {
                    *out_mux_cfg = ac;
                }
            }
            U.free_config_descriptor(cfg);
        }
        static uint16_t last_dump_pid = 0;
        static int last_dump_cfg = -99;
        if (dd.idProduct != last_dump_pid || active_cfg != last_dump_cfg) {
            last_dump_pid = dd.idProduct;
            last_dump_cfg = active_cfg;
            lg("apple usb %04x:%04x active_cfg=%d ncfg=%u [%s]",
               dd.idVendor, dd.idProduct, active_cfg, dd.bNumConfigurations, summary);
        }
        if (out_qt_cfg->qt_iface >= 0 || out_mux_cfg->mux_iface >= 0) {
            *out_h = h;
            found = 1;
            break;
        }
        U.close(h);
    }
    U.free_device_list(list, 1);
    return found ? 0 : -1;
}

static int send_apple_mode_switch(libusb_device_handle *h, uint16_t mode_idx)
{
    uint8_t st = 0xff;
    /* Official Apple vendor IN request (usbmuxd APPLE_VEND_SPECIFIC_SET_MODE): require >=1B & status==0 */
    int r = U.control_transfer(h, 0xC0, 0x52, 0x0000, mode_idx, &st, 1, 2000);
    if (r >= 1 && st == 0) { lg("apple mode switch (0xC0/0x52 idx=%u) -> OK", mode_idx); return 0; }
    /* Fallback to legacy QVH OUT request only on STALL/EPIPE */
    if (r == -9 /* LIBUSB_ERROR_PIPE */) {
        r = U.control_transfer(h, 0x40, 0x52, 0x0000, mode_idx, NULL, 0, 2000);
        if (r >= 0) { lg("apple mode switch fallback (0x40/0x52 idx=%u) OK", mode_idx); return 0; }
    }
    lg("apple mode switch (idx=%u) failed: r=%d st=%u", mode_idx, r, st);
    return -1;
}

static void record_detached_if(int ifn, int *det_ifs, int *ndet, int max_det)
{
    for (int i = 0; i < *ndet; i++) if (det_ifs[i] == ifn) return;
    if (*ndet < max_det) det_ifs[(*ndet)++] = ifn;
}

static void detach_all_active_ifaces(libusb_device_handle *h, int *det_ifs, int *ndet, int max_det)
{
    int max_if = 16;
    struct libusb_config_descriptor *acfg = NULL;
    libusb_device *dev = U.get_device ? U.get_device(h) : NULL;
    if (dev && U.get_active_config_descriptor(dev, &acfg) == 0 && acfg) {
        if (acfg->bNumInterfaces > 0) max_if = acfg->bNumInterfaces;
        for (int i = 0; i < acfg->bNumInterfaces; i++) {
            if (acfg->interface[i].num_altsetting > 0) {
                int ifn = acfg->interface[i].altsetting[0].bInterfaceNumber;
                if (U.kernel_driver_active(h, ifn) == 1) {
                    int dr = U.detach_kernel_driver(h, ifn);
                    lg("detached kernel driver on if=%d (rc=%d)", ifn, dr);
                    if (dr == 0) record_detached_if(ifn, det_ifs, ndet, max_det);
                }
            }
        }
        U.free_config_descriptor(acfg);
    }
    for (int ifn = 0; ifn < max_if; ifn++) {
        if (U.kernel_driver_active(h, ifn) == 1) {
            if (U.detach_kernel_driver(h, ifn) == 0)
                record_detached_if(ifn, det_ifs, ndet, max_det);
        }
    }
}

static void reattach_ifaces(libusb_device_handle *h, const int *det_ifs, int ndet)
{
    if (!h || !U.attach_kernel_driver || ndet <= 0) return;
    for (int i = 0; i < ndet; i++) {
        U.attach_kernel_driver(h, det_ifs[i]);
    }
}

static int switch_usb_config(libusb_device_handle *h, int want_cfg, int *det_ifs, int *ndet, int max_det)
{
    int cur_cfg = -1;
    if (U.get_configuration(h, &cur_cfg) == 0 && cur_cfg == want_cfg) return 0;
    /* Detach OEM kernel drivers ONLY after user tapped Mirror; abort cleanly on -EBUSY (never reset!) */
    detach_all_active_ifaces(h, det_ifs, ndet, max_det);
    int r = U.set_configuration(h, want_cfg);
    if (r != 0) {
        lg("libusb_set_configuration(%d) failed (%d) - OEM may hold device; aborting cleanly without USB reset", want_cfg, r);
        return -1;
    }
    return 0;
}

static int claim_if_safe(libusb_device_handle *h, int iface, int *det_ifs, int *ndet, int max_det)
{
    if (iface < 0) return -1;
    if (U.kernel_driver_active(h, iface) == 1) {
        if (U.detach_kernel_driver(h, iface) == 0)
            record_detached_if(iface, det_ifs, ndet, max_det);
    }
    return U.claim_interface(h, iface);
}

/* What we took over from the OEM stack. A retry keeps it, because by then the phone shows OUR configuration and has no
 * kernel drivers left: only the final stop (restore_iphone) hands the phone back, in the state it had before the FIRST
 * attempt. Used by the main thread only. */
#define OWN_MAX_IFS 16
static struct {
    char udid[64];              /* "" = no phone taken over */
    int orig_cfg;               /* active configuration before the first attempt, <= 0 = unknown */
    int cfg_changed;
    int valeria;                /* FF:2A mode is (or may be) on, only 0x52 idx=0 ends it */
    int det_ifs[OWN_MAX_IFS];   /* interfaces whose kernel driver we detached */
    int ndet;
} own;
static int consec_no_cmio = 0;  /* attempts in a row that ended in Valeria mode without any CMIO handshake */

/* Final hand-back. After 0x52 idx=0 the phone re-enumerates and the kernel picks the configuration and binds its drivers
 * by itself. Without Valeria mode (or if that request fails) we put both back. h may be NULL: the stop came while the
 * phone was re-enumerating, or between two attempts. */
static void restore_iphone(libusb_device_handle *h)
{
    char udid[64];
    apple_cfg_t qt, mux;
    uint64_t end_ms = mono_ms() + (own.valeria ? 1500 : 0);
    while (!h && find_apple_device(&h, udid, &qt, &mux, own.udid) != 0 && mono_ms() < end_ms) usleep(100000);
    if (h) {
        if (!own.valeria || send_apple_mode_switch(h, 0) != 0) {
            int cur = -1;
            if (own.cfg_changed && own.orig_cfg > 0 &&
                (U.get_configuration(h, &cur) != 0 || cur != own.orig_cfg)) {
                int r = U.set_configuration(h, own.orig_cfg);
                lg("USB configuration %d -> %d restored (rc=%d)", cur, own.orig_cfg, r);
            }
            reattach_ifaces(h, own.det_ifs, own.ndet);
        }
        U.close(h);
    }
    memset(&own, 0, sizeof own);
    consec_no_cmio = 0;
}

/* After 0x52 idx=0: wait (bounded) until the phone is back without FF:2A, so the next attempt starts from scratch */
static int wait_normal_mode(void)
{
    uint64_t end_ms = mono_ms() + 8000;
    while (mono_ms() < end_ms && running && !session_abort && want_active) {
        libusb_device_handle *h = NULL;
        char udid[64];
        apple_cfg_t qt = { 0 }, mux = { 0 };
        usleep(200000);
        if (find_apple_device(&h, udid, &qt, &mux, own.udid) != 0) continue;
        U.close(h);
        if (qt.qt_iface < 0) return 1;
    }
    return 0;
}

static int run_usb_session(void)
{
    if (usb_load() != 0) return -1;
    libusb_device_handle *h = NULL;
    char udid[64] = { 0 };
    char target_udid[64] = { 0 };
    apple_cfg_t qt_cfg, mux_cfg;
    int switched_mode = 0;
    int claimed_qt = -1, claimed_mux = -1;
    int entered_cmio = 0, handshake = 0;
    int rc = -1;

    set_status("CONNECTING");
    if (find_apple_device(&h, udid, &qt_cfg, &mux_cfg, NULL) != 0) {
        set_status("IDLE");
        return -1;
    }
    snprintf(target_udid, sizeof target_udid, "%s", udid);
    char mudid[32]; mask_udid(target_udid, mudid, sizeof mudid);
    if (strcmp(own.udid, target_udid) != 0) {   /* first attempt on this phone: remember how the OEM had it */
        memset(&own, 0, sizeof own);
        snprintf(own.udid, sizeof own.udid, "%s", target_udid);
        U.get_configuration(h, &own.orig_cfg);
        /* the Valeria configuration itself is a leftover of ours, never the OEM's choice: nothing to go back to */
        if (qt_cfg.qt_iface >= 0 && own.orig_cfg == qt_cfg.cfg_val) own.orig_cfg = 0;
        consec_no_cmio = 0;
    }
    own.valeria = (qt_cfg.qt_iface >= 0);
    lg("found iPhone %s (orig_cfg=%d qt_cfg=%d qt_if=%d mux_cfg=%d mux_if=%d)",
       mudid, own.orig_cfg, qt_cfg.cfg_val, qt_cfg.qt_iface, mux_cfg.cfg_val, mux_cfg.mux_iface);

    /* Step 1: Ensure trust pairing via usbmux + lockdownd (NEVER fall through to 0x52 on failure!) */
    if (mux_cfg.mux_iface >= 0) {
        int pair_cfg = (qt_cfg.qt_iface >= 0 && qt_cfg.mux_iface >= 0) ? qt_cfg.cfg_val : mux_cfg.cfg_val;
        int pair_if  = (qt_cfg.qt_iface >= 0 && qt_cfg.mux_iface >= 0) ? qt_cfg.mux_iface : mux_cfg.mux_iface;
        uint8_t min_ep = (qt_cfg.qt_iface >= 0 && qt_cfg.mux_iface >= 0) ? qt_cfg.mux_in : mux_cfg.mux_in;
        uint8_t mout_ep = (qt_cfg.qt_iface >= 0 && qt_cfg.mux_iface >= 0) ? qt_cfg.mux_out : mux_cfg.mux_out;
        if (switch_usb_config(h, pair_cfg, own.det_ifs, &own.ndet, OWN_MAX_IFS) != 0) {
            lg("cannot switch to usbmux cfg=%d - aborting cleanly", pair_cfg);
            set_status("ERROR USB_BUSY");
            pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
            goto teardown;
        }
        if (pair_cfg != own.orig_cfg) own.cfg_changed = 1;
        if (claim_if_safe(h, pair_if, own.det_ifs, &own.ndet, OWN_MAX_IFS) != 0) {
            lg("cannot claim usbmux interface (cfg=%d if=%d) - aborting cleanly", pair_cfg, pair_if);
            set_status("ERROR USB_BUSY");
            pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
            goto teardown;
        }
        claimed_mux = pair_if;
        U.clear_halt(h, min_ep); U.clear_halt(h, mout_ep);
        xport_t mxp = { -1, h, min_ep, mout_ep, 0 };
        int prc = ensure_iphone_paired(&mxp, target_udid);
        U.release_interface(h, claimed_mux); claimed_mux = -1;
        if (prc != 0 || !want_active || session_abort || !running) {
            goto teardown;
        }
    }

    /* Step 2: If hidden Valeria FF:2A interface is not exposed yet, trigger 0x52 mode=2 once */
    if (qt_cfg.qt_iface < 0) {
        if (send_apple_mode_switch(h, 2) != 0) {
            set_status("ERROR MODE_SWITCH");
            pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
            goto teardown;
        }
        switched_mode = 1;
        own.valeria = 1;
        U.close(h); h = NULL;
        uint64_t end_ms = mono_ms() + 10000;
        while (mono_ms() < end_ms && running && !session_abort && want_active) {
            usleep(100000);
            if (find_apple_device(&h, udid, &qt_cfg, &mux_cfg, target_udid) == 0) {
                if (qt_cfg.qt_iface >= 0) { own.ndet = 0; break; }  /* re-enumerated: the kernel has bound its drivers anew */
                U.close(h); h = NULL;
            }
        }
        if (!want_active || session_abort || !running) {
            goto teardown;
        }
        if (!h || qt_cfg.qt_iface < 0) {
            lg("iPhone %s did not expose Valeria FF:2A after mode switch", mudid);
            set_status("ERROR NO_VALERIA");
            pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
            goto teardown;
        }
    }

    /* Step 3: Select Valeria config, run post-0x52 usbmux/StartSession on cfg=5 (wakes iOS lockdownd/Valeria
     * after USB re-enumeration!), claim FF:2A, clear endpoint halts, and stream CMIO */
    if (switch_usb_config(h, qt_cfg.cfg_val, own.det_ifs, &own.ndet, OWN_MAX_IFS) != 0) {
        set_status("ERROR USB_BUSY");
        pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
        goto teardown;
    }
    if (qt_cfg.cfg_val != own.orig_cfg) own.cfg_changed = 1;
    if (qt_cfg.mux_iface >= 0) {
        if (claim_if_safe(h, qt_cfg.mux_iface, own.det_ifs, &own.ndet, OWN_MAX_IFS) != 0) {
            lg("cannot claim Valeria usbmux interface %d -> aborting cleanly", qt_cfg.mux_iface);
            set_status("ERROR USB_BUSY");
            pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
            goto teardown;
        }
        claimed_mux = qt_cfg.mux_iface;
        if (switched_mode) {
            /* After 0x52 re-enumeration, iOS expects a fresh usbmux v2 + StartSession on the new Valeria bus instance */
            U.clear_halt(h, qt_cfg.mux_in);
            U.clear_halt(h, qt_cfg.mux_out);
            xport_t mxp2 = { -1, h, qt_cfg.mux_in, qt_cfg.mux_out, 0 };
            int prc2 = ensure_iphone_paired(&mxp2, target_udid);
            lg("post-0x52 StartSession on cfg=%d if=%d -> rc=%d", qt_cfg.cfg_val, qt_cfg.mux_iface, prc2);
            if (prc2 != 0 || !want_active || session_abort || !running) goto teardown;
        }
    }
    if (!want_active || session_abort || !running) goto teardown;
    if (claim_if_safe(h, qt_cfg.qt_iface, own.det_ifs, &own.ndet, OWN_MAX_IFS) != 0) {
        lg("cannot claim Valeria interface %d", qt_cfg.qt_iface);
        set_status("ERROR USB_BUSY");
        pthread_mutex_lock(&ctrl_lock); want_active = 0; pthread_mutex_unlock(&ctrl_lock);
        goto teardown;
    }
    claimed_qt = qt_cfg.qt_iface;
    {
        int ch_in = U.clear_halt(h, qt_cfg.qt_in);
        int ch_out = U.clear_halt(h, qt_cfg.qt_out);
        lg("Valeria streaming started on cfg=%d if=%d ep_in=0x%02x ep_out=0x%02x (clear_halt=%d/%d)",
           qt_cfg.cfg_val, qt_cfg.qt_iface, qt_cfg.qt_in, qt_cfg.qt_out, ch_in, ch_out);
    }
    xport_t qxp = { -1, h, qt_cfg.qt_in, qt_cfg.qt_out, 0 };
    entered_cmio = 1;
    rc = run_cmio_loop(&qxp, 1, qt_cfg.cfg_val, &handshake);

teardown:
    if (h) {
        if (claimed_mux >= 0) { U.release_interface(h, claimed_mux); claimed_mux = -1; }
        if (claimed_qt >= 0) { U.release_interface(h, claimed_qt); claimed_qt = -1; }
    }
    if (!want_active || !running || session_abort) {
        restore_iphone(h);                      /* stopping: hand the phone back to the OEM stack */
        h = NULL;
    } else {
        /* Retry: only count attempts that actually entered CMIO without producing video! */
        if (handshake) consec_no_cmio = 0;
        else if (entered_cmio && own.valeria) consec_no_cmio++;
        if (h && consec_no_cmio >= 2) {
            lg("no CMIO handshake %d times in a row -> mode 0, the next attempt re-cycles 0x52 idx=2", consec_no_cmio);
            int mr = send_apple_mode_switch(h, 0);
            U.close(h);
            h = NULL;
            if (mr == 0) {
                consec_no_cmio = 0;
                if (wait_normal_mode()) { own.valeria = 0; own.ndet = 0; }
            }
        } else if (h) {
            U.close(h);
            h = NULL;
        }
    }
    if (want_active && running) set_status("IDLE");
    return rc;
}

/* ---------- TCP loopback test transport (-t host:port) ---------- */
static int tcp_connect_host(const char *hp)
{
    char host[128] = { 0 }, port[16] = { 0 };
    const char *c = strchr(hp, ':');
    if (!c) return -1;
    size_t hl = (size_t)(c - hp);
    if (hl >= sizeof host) return -1;
    memcpy(host, hp, hl);
    snprintf(port, sizeof port, "%s", c + 1);
    struct addrinfo hints = { 0 }, *res = NULL;
    hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, port, &hints, &res) != 0 || !res) return -1;
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) != 0) { close(fd); fd = -1; }
    freeaddrinfo(res);
    return fd;
}

static void on_sig(int s) { (void)s; running = 0; session_abort = 1; }

int main(int argc, char **argv)
{
    const char *tcp_mux = NULL, *tcp_qt = NULL;
    int usb_mode = 0, once = 0, o;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    while ((o = getopt(argc, argv, "ut:T:V:D:P:L:S:W:H:1vq")) != -1) switch (o) {
        case 'u': usb_mode = 1; break;
        case 't': tcp_qt = optarg; break;
        case 'T': tcp_mux = optarg; break;
        case 'V': video_cmd = optarg; break;
        case 'D': host_app = optarg; break;
        case 'P': ctrl_fifo = optarg; break;
        case 'L': lockdown_dir = optarg; break;
        case 'S': status_path = optarg; break;
        case 'W': disp_w = atoi(optarg); break;
        case 'H': disp_h = atoi(optarg); break;
        case '1': once = 1; want_active = 1; break;
        case 'v': verbose++; break;
        case 'q': verbose = 0; break;
        default:
            fprintf(stderr, "usage: imirror (-u | -t host:qtport [-T host:muxport]) [-V video-cmd] [-D host-app] [-P fifo] [-L dir] [-S status] [-W w -H h] [-1]\n");
            return 2;
    }
    if (!usb_mode && !tcp_qt && !tcp_mux) {
        fprintf(stderr, "specify -u (USB) or -t host:port (test)\n");
        return 2;
    }

    pthread_t th;
    if (host_app) {
        shown = 0;
        vwr_hidden = 1;
        if (pthread_create(&th, NULL, xwin_thread, NULL) == 0) pthread_detach(th);
    }
    if (ctrl_fifo) {
        if (pthread_create(&th, NULL, fifo_thread, NULL) == 0) pthread_detach(th);
    }
    if (video_cmd) {
        if (pthread_create(&vwr_th, NULL, vwr_thread, NULL) == 0) { vwr_started = 1; }
    }

    set_status("IDLE");
    if (!usb_mode) {
        /* Loopback test mode against fakeiphone.py */
        if (tcp_mux) {
            int mfd = tcp_connect_host(tcp_mux);
            if (mfd < 0) { lg("TCP mux connect failed"); return 1; }
            xport_t mxp = { mfd, NULL, 0, 0, 0 };
            int prc = ensure_iphone_paired(&mxp, "00008120-TESTUDID0001");
            close(mfd);
            if (prc != 0) { lg("test pairing FAILED"); return 1; }
            lg("test pairing PASS");
        }
        if (tcp_qt) {
            int qfd = tcp_connect_host(tcp_qt);
            if (qfd < 0) { lg("TCP qt connect failed"); return 1; }
            xport_t qxp = { qfd, NULL, 0, 0, 0 };
            int rc = run_cmio_loop(&qxp, 0, -1, NULL);
            close(qfd);
            /* Let video sink drain remaining queued AU in test mode */
            for (int i = 0; i < 30 && !vwr_is_idle(); i++) usleep(20000);
            running = 0;
            vwr_close_mode(rc != 0);
            if (vwr_started) pthread_join(vwr_th, NULL);
            return rc == 0 ? 0 : 1;
        }
        running = 0;
        vwr_flush_and_close();
        if (vwr_started) pthread_join(vwr_th, NULL);
        return 0;
    }

    while (running) {
        pthread_mutex_lock(&ctrl_lock);
        int go = want_active;
        if (go) session_abort = 0;
        pthread_mutex_unlock(&ctrl_lock);
        if (!go) {
            if (own.udid[0]) restore_iphone(NULL);      /* the stop came between two attempts */
            usleep(200000);
            continue;
        }
        run_usb_session();
        if (once) break;
        if (want_active && running) usleep(1000000);
    }
    running = 0;
    vwr_flush_and_close();
    if (own.udid[0]) restore_iphone(NULL);
    if (vwr_started) pthread_join(vwr_th, NULL);
    set_status("IDLE");
    lg("imirror exited cleanly");
    return 0;
}
