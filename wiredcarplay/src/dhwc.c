/*
 * dhwc - Full End-to-End Wired Native Apple CarPlay Engine for 2015 Genesis DH
 *        (Intel Atom E6xx i686, MeeGo 1.2, Linux 2.6.37, glibc 2.15, <= 16384B single-URB usbfs).
 *
 * Modular C99 architecture (audited by Claude Opus + Codex gpt-6-astra xhigh):
 *  - wc_mfi.c     : Unified MFi signer (opt-in I2C CP2.0C/3.0 + SW accessory.p7b/accessory.pk8)
 *  - wc_iap2.c    : iAP2 Link (0xFF 0x5A) + Auth + CarPlay Ident + live 0x5200..0x5202 -> aa-hud.py
 *  - wc_ncm.c     : Zero-kernel-dep userspace CDC-NCM (NTB16 <= 16KB) + IPv6/NDP/mDNS/TCP/UDP
 *  - wc_hap.c     : Pure-C99 HAP/CoreUtils SRP-6a(3072/SHA-512) + Ed25519 + X25519 + AEAD framing
 *  - wc_airplay.c : CarPlay AirPlay RTSP :7000/:7001 + HAP + ChaCha20-Poly1305 + AVCC->Annex-B+AUD
 *  - wc_usbmux.c  : usbmux v2 + lockdownd(62078) Pair/StartSession/TLS + StartService(carkit)
 *  - dhwc.c       : USB Host 0xC0/0x52 wIndex=4 + X11 AppCamera/DHSwitchHostWC guard + nonblocking sinks + handback
 */
#define _GNU_SOURCE
#include "wc_common.h"
#include "wc_mfi.h"
#include "wc_hap.h"
#include "wc_iap2.h"
#include "wc_ncm.h"
#include "wc_airplay.h"
#include "wc_usbmux.h"

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <time.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <dirent.h>
#include <grp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/prctl.h>

extern char **environ;

volatile int g_running = 1;
static volatile int g_video_shown = 0; /* FAIL CLOSED until xwin_thread verifies !AppCamera && DHSwitchHostWC! */
static volatile int g_vid_hide_req = 0; /* Set BEFORE g_vq_lock by xwin_thread for instant AppCamera abort */
static volatile int g_vid_close_pend = 0; /* Edge trigger from NCM RTSP close -> NCM loop calls vid_signal_session_close() */
static int g_vid_close_req = 0; /* Protected by g_vq_lock */
static int g_vid_prewarm_req = 0; /* Protected by g_vq_lock */
static int g_vid_pipe_open = 0; /* Protected by g_vq_lock */
/* Decoder started before the picture is shown (first connect): it gets no video, so it has no window. Protected by g_vq_lock */
static int g_vid_prestart = 0;
static uint64_t g_vid_prestart_end = 0;
static volatile int g_xw_cam = 1;        /* rear camera on screen, or not known yet */
static volatile int g_prestart_opt = 1;  /* --no-prestart; also cleared when a hidden decoder showed a window */
#define VID_PRESTART_MS 20000ULL         /* the stock screen can be up to some seconds later than the session at boot */
static volatile int g_wait_idr = 1;
static volatile int g_need_kf = 0;
static volatile int g_night_mode = 0;

static const char *status_path = "/tmp/dhwc-status.txt";
static const char *mfi_dir = "/rw_data/dhwc/mfi";
static const char *lockdown_dir = "/rw_data/dhwc/lockdown";
static const char *video_cmd = NULL;
static const char *audio_cmd = NULL;
static const char *mix_cmd = NULL;
static const char *mic_cmd = NULL;
static const char *hud_cmd = NULL;
static const char *ctrl_fifo = NULL;
static int disp_w = 1280, disp_h = 720, disp_fps = 20, disp_dpi = 180;
static int probe_once = 0;
static int probe_i2c_opt = 0;
static int probe_i2c_only = 0;
static int auth_only_opt = 0;
#define WC_SPLIT_TAG "R1.4.20"           /* run-dhwc.sh: an "off" note of another version is ignored */
static int bt_audio_opt = 0;
static int split_retry = 0;             /* split turned off because a connection with it failed: 1 = for now, 2 = note it when it works */
static const char *split_flag = NULL;   /* --nav-split FILE: bt_audio_opt=2; FILE is written when the split did not work */
static int no_xwin = 0;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_sig(int s) { (void)s; g_running = 0; }

/* ---------- Shared wc_common.h utilities ---------- */
void wc_log(const char *fmt, ...)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    char line[1024];
    int n = snprintf(line, sizeof line, "[dhwc %ld.%03ld] ", (long)tv.tv_sec % 10000, (long)(tv.tv_usec / 1000));
    if (n < 0) n = 0;
    va_list ap; va_start(ap, fmt);
    vsnprintf(line + n, sizeof(line) - (size_t)n, fmt, ap);
    va_end(ap);
    pthread_mutex_lock(&g_log_lock);
    fprintf(stderr, "%s\n", line);
    fflush(stderr);
    pthread_mutex_unlock(&g_log_lock);
}

void wc_set_status(const char *fmt, ...)
{
    if (!status_path || !status_path[0]) return;
    char msg[256], tmp[320];
    va_list ap; va_start(ap, fmt); vsnprintf(msg, sizeof msg, fmt, ap); va_end(ap);
    snprintf(tmp, sizeof tmp, "%s.tmp.%ld", status_path, (long)getpid());
    pthread_mutex_lock(&g_log_lock);
    FILE *f = fopen(tmp, "w");
    if (f) {
        fprintf(f, "%s\n", msg);
        fclose(f);
        rename(tmp, status_path);
    }
    pthread_mutex_unlock(&g_log_lock);
}

void wc_mask_serial(const char *s, char *out, size_t sz)
{
    size_t n = s ? strlen(s) : 0;
    if (n == 0) { snprintf(out, sz, "none"); return; }
    if (n <= 8) { snprintf(out, sz, "%.2s***", s); return; }
    snprintf(out, sz, "%.4s...%s", s, s + n - 4);
}

uint64_t wc_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
    struct timeval tv; gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000ULL);
}

int wc_buf_put(wc_buf_t *b, const void *d, size_t n)
{
    if (!n) return 0;
    if (n > (size_t)(16 * 1024 * 1024) || b->n + n < b->n || b->n + n > (size_t)(16 * 1024 * 1024))
        return -1;
    if (b->n + n > b->cap) {
        size_t c = b->cap ? b->cap : 512;
        while (c < b->n + n) c *= 2;
        uint8_t *np = realloc(b->p, c);
        if (!np) return -1;
        b->p = np; b->cap = c;
    }
    memcpy(b->p + b->n, d, n);
    b->n += n;
    return 0;
}

void wc_buf_drop(wc_buf_t *b, size_t n)
{
    if (n >= b->n) b->n = 0;
    else { memmove(b->p, b->p + n, b->n - n); b->n -= n; }
}

void wc_buf_free(wc_buf_t *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

/* ---------- Non-Blocking Process-Group Child Sink Helpers (Video / Audio / HUD) ---------- */
typedef struct {
    int fd;
    pid_t pid;
    uint64_t next_spawn_ms;
    int fail_streak;
    pthread_mutex_t lock;
} wc_pipe_t;

static wc_pipe_t g_vid = { -1, -1, 0, 0, PTHREAD_MUTEX_INITIALIZER };
static wc_pipe_t g_aud = { -1, -1, 0, 0, PTHREAD_MUTEX_INITIALIZER };
static wc_pipe_t g_mix = { -1, -1, 0, 0, PTHREAD_MUTEX_INITIALIZER };
static wc_pipe_t g_hud = { -1, -1, 0, 0, PTHREAD_MUTEX_INITIALIZER };
static volatile int g_mix_on = 0;
static volatile int g_mix_off_pending = 0;
static uint64_t g_aud_last_ms = 0;
static int g_aud_sr = 0;
static int g_aud_ch = 0;
static int g_w4_stall_retries = 0;
static int g_cfg_theft_retries = 0;

/* ---------- Async Bounded Video Writer Queue (NEVER blocks NCM USB RX or g_sess_lock!) ---------- */
#define VID_Q_CAP       12
#define VID_Q_MAX_BYTES (2 * 1024 * 1024)

typedef struct {
    uint8_t *data;
    size_t len;
    int is_idr;
    uint32_t gen;
} vid_frame_t;

static pthread_mutex_t g_vq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_vq_cond = PTHREAD_COND_INITIALIZER;
static vid_frame_t g_vq[VID_Q_CAP];
static int g_vq_head = 0, g_vq_tail = 0, g_vq_cnt = 0;
static size_t g_vq_bytes = 0;
static uint32_t g_vid_gen = 1;
static pid_t g_vid_active_pid = -1;
static uint32_t g_vid_q_drops = 0;

static void vid_q_drop_all_locked(void)
{
    while (g_vq_cnt > 0) {
        free(g_vq[g_vq_head].data);
        g_vq[g_vq_head].data = NULL;
        g_vq[g_vq_head].len = 0;
        g_vq_head = (g_vq_head + 1) % VID_Q_CAP;
        g_vq_cnt--;
    }
    g_vq_head = g_vq_tail = 0;
    g_vq_bytes = 0;
}

static void vid_blacklist_mixvideo_if_active(const char *reason)
{
    char dec[32] = "";
    FILE *rf = fopen("/tmp/cp-active-dec", "r");
    if (!rf) return;
    if (fgets(dec, sizeof dec, rf)) {
        char *nl = strpbrk(dec, "\r\n");
        if (nl) *nl = 0;
    }
    fclose(rf);
    if (strcmp(dec, "mixvideo") != 0) return;
    FILE *wf = fopen("/tmp/cp-mixvideo-failed.tmp", "w");
    if (wf) {
        int ok = (fprintf(wf, "%s\n", reason ? reason : "dhwc_stall") > 0);
        int frc = fclose(wf);
        if (ok && frc == 0) (void)rename("/tmp/cp-mixvideo-failed.tmp", "/tmp/cp-mixvideo-failed");
        else unlink("/tmp/cp-mixvideo-failed.tmp");
    }
    wc_log("MixVideo backend failed (%s) -> blacklisted for boot, falling back to dh-h264dec", reason ? reason : "stall");
}

/* Instant non-blocking hide signal from xwin_thread / session teardown (writer thread owns pipe reaping!) */
static void vid_signal_hide(int set_not_shown)
{
    g_vid_hide_req = 1;
    pthread_mutex_lock(&g_vq_lock);
    if (set_not_shown) g_video_shown = 0;
    g_vid_gen++;
    g_wait_idr = 1;
    g_vid_prewarm_req = 0;
    g_vid_prestart = 0;
    vid_q_drop_all_locked();
    pid_t p = g_vid_active_pid;
    pthread_cond_broadcast(&g_vq_cond);
    pthread_mutex_unlock(&g_vq_lock);
    if (p > 0) {
        kill(-p, SIGTERM);
        kill(p, SIGTERM);
    }
}

static void vid_signal_session_close(void)
{
    pthread_mutex_lock(&g_vq_lock);
    g_vid_close_req = 1;
    g_vid_gen++;
    g_wait_idr = 1;
    g_vid_prewarm_req = 0;
    g_vid_prestart = 0;
    vid_q_drop_all_locked();
    pid_t p = g_vid_active_pid;
    pthread_cond_broadcast(&g_vq_cond);
    pthread_mutex_unlock(&g_vq_lock);
    if (p > 0) {
        kill(-p, SIGTERM);
        kill(p, SIGTERM);
    }
}

/* g_vq_lock held: may a decoder process exist now? Video is only ever written while the picture is shown. */
static int vid_may_run_locked(void)
{
    return (g_video_shown && !g_vid_hide_req) || g_vid_prestart;
}

/* The iPhone has accepted us, the picture follows in about 2 s: start the decoder now, it needs 1-3.6 s. */
static void vid_prestart(void)
{
    if (!g_prestart_opt || !video_cmd || !video_cmd[0] || g_xw_cam) return;
    int go = 0;
    pthread_mutex_lock(&g_vq_lock);
    if (!g_video_shown && !g_vid_prestart && !g_vid_pipe_open && !g_vid_close_req) {
        g_vid_prestart = 1;
        g_vid_prestart_end = wc_mono_ms() + VID_PRESTART_MS;
        g_vid_prewarm_req = 1;
        go = 1;
        pthread_cond_broadcast(&g_vq_cond);
    }
    pthread_mutex_unlock(&g_vq_lock);
    if (go) wc_log("video decoder started ahead (hidden, no video yet)");
}

/* ---------- Zero-Race Apple USB Bus + Device Node Locking & drivers_autoprobe Guard ---------- */
#define WC_ORIG_PERMS_PATH "/tmp/dhwc-usb-orig-perms.txt"
#define WC_ORIG_AP_PATH    "/tmp/dhwc-orig-autoprobe"

static int g_lock_proven = 0;
static int g_last_apple_devnum = -1;

static int orig_perms_has_path(const char *path)
{
    FILE *f = fopen(WC_ORIG_PERMS_PATH, "r");
    if (!f) return 0;
    char line[256];
    size_t plen = strlen(path);
    int found = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, path, plen) == 0 && line[plen] == '|') {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static void apple_lock_path(const char *path, mode_t target_mode, int is_dir)
{
    if (!path || !path[0]) return;
    struct stat st;
    if (stat(path, &st) != 0) return;
    if (!orig_perms_has_path(path)) {
        FILE *f = fopen(WC_ORIG_PERMS_PATH, "a");
        if (!f) return; /* Never mutate permissions if we cannot persist restoration record! */
        fprintf(f, "%s|%u|%u|%o|%d\n", path, (unsigned)st.st_uid, (unsigned)st.st_gid,
                (unsigned)(st.st_mode & 07777), is_dir ? 1 : 0);
        fclose(f);
    }
    (void)chown(path, 0, 0);
    (void)chmod(path, target_mode);
}

/* Returns 1 if uid=500 open(O_RDWR) failed specifically with EACCES/EPERM (or node absent when !must_exist) */
static int test_uid500_blocked(const char *path, int must_exist)
{
    if (!path || access(path, F_OK) != 0) return must_exist ? 0 : 1;
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid == 0) {
        (void)setgroups(0, NULL);
        if (setgid(500) != 0 || setuid(500) != 0) _exit(2);
        int fd = open(path, O_RDWR);
        if (fd >= 0) { close(fd); _exit(0); }
        _exit((errno == EACCES || errno == EPERM) ? 1 : 3);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return 0;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 1) ? 1 : 0;
}

static void apple_unlock_all(void)
{
    FILE *f = fopen(WC_ORIG_PERMS_PATH, "r");
    if (f) {
        for (int pass = 0; pass < 2; pass++) {
            rewind(f);
            char line[256];
            while (fgets(line, sizeof line, f)) {
                char p[160];
                unsigned uid = 0, gid = 0, mode = 0;
                int is_dir = 0;
                if (sscanf(line, "%159[^|]|%u|%u|%o|%d", p, &uid, &gid, &mode, &is_dir) == 5 &&
                    is_dir == pass && access(p, F_OK) == 0) {
                    (void)chown(p, (uid_t)uid, (gid_t)gid);
                    (void)chmod(p, (mode_t)mode);
                }
            }
        }
        fclose(f);
        unlink(WC_ORIG_PERMS_PATH);
    }
    g_lock_proven = 0;
}

static void usb_set_autoprobe(int en)
{
    const char *p = "/sys/bus/usb/drivers_autoprobe";
    if (!en) {
        if (access(WC_ORIG_AP_PATH, F_OK) != 0) {
            int orig = 1;
            FILE *rf = fopen(p, "r");
            if (rf) {
                int v = 1;
                if (fscanf(rf, "%d", &v) == 1) orig = v ? 1 : 0;
                fclose(rf);
            }
            FILE *wf = fopen(WC_ORIG_AP_PATH, "w");
            if (wf) { fprintf(wf, "%d\n", orig); fclose(wf); }
        }
        int fd = open(p, O_WRONLY);
        if (fd < 0 || write(fd, "0\n", 2) != 2) {
            wc_log("WARN: failed to disable drivers_autoprobe (errno=%d)", errno);
        }
        if (fd >= 0) close(fd);
    } else {
        int orig = 1;
        FILE *sf = fopen(WC_ORIG_AP_PATH, "r");
        if (sf) {
            int v = 1;
            if (fscanf(sf, "%d", &v) == 1) orig = v ? 1 : 0;
            fclose(sf);
            unlink(WC_ORIG_AP_PATH);
            int fd = open(p, O_WRONLY);
            const char *val = orig ? "1\n" : "0\n";
            if (fd < 0 || write(fd, val, 2) != 2) {
                wc_log("WARN: failed to restore drivers_autoprobe=%d (errno=%d)", orig, errno);
            }
            if (fd >= 0) close(fd);
        }
    }
}

static void reap_pgrp(pid_t p)
{
    if (p <= 0) return;
    kill(-p, SIGTERM);
    kill(p, SIGTERM);
    for (int i = 0; i < 15; i++) {
        if (waitpid(p, NULL, WNOHANG) == p) {
            kill(-p, SIGKILL); /* Ensure any non-exec decoder descendants in pgrp are gone too */
            return;
        }
        usleep(20000);
    }
    kill(-p, SIGKILL);
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
}

static void pipe_close(wc_pipe_t *wp)
{
    pthread_mutex_lock(&wp->lock);
    if (wp->fd >= 0) { close(wp->fd); wp->fd = -1; }
    pid_t p = wp->pid;
    wp->pid = -1;
    pthread_mutex_unlock(&wp->lock);
    reap_pgrp(p);
}

static int pipe_ensure_locked(wc_pipe_t *wp, const char *cmd)
{
    if (!cmd || !cmd[0]) return -1;
    if (wp->fd >= 0) return 0;
    uint64_t now = wc_mono_ms();
    if (wp->next_spawn_ms && now < wp->next_spawn_ms) return -1;
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    /* Prepare execve argv BEFORE fork (glibc <2.24 async-signal-safety; NEVER call execl after fork!) */
    char *sh_argv[4];
    sh_argv[0] = (char *)"sh";
    sh_argv[1] = (char *)"-c";
    sh_argv[2] = (char *)cmd;
    sh_argv[3] = NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]); close(pfd[1]);
        wp->next_spawn_ms = now + 5000;
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        dup2(pfd[0], 0);
        for (int fd = 3; fd < 64; fd++) close(fd);
        execve("/bin/sh", sh_argv, environ);
        _exit(127);
    }
    close(pfd[0]);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFL, O_NONBLOCK);
#ifdef F_SETPIPE_SZ
    (void)fcntl(pfd[1], F_SETPIPE_SZ, 262144);
#else
    (void)fcntl(pfd[1], 1031, 262144); /* Linux 2.6.35+ F_SETPIPE_SZ */
#endif
    wp->fd = pfd[1];
    wp->pid = pid;
    return 0;
}

/* The player ended by itself. Video: 1000 ms (inside dh-ui.py's 3.0 s grace), 5000 ms after repeated crashes. A prompt is
 * over in 3 seconds: when the stock navi chime has the sound device, try again quickly. */
static uint64_t pipe_respawn_ms(wc_pipe_t *wp)
{
    wp->fail_streak++;
    if (wp == &g_aud && bt_audio_opt == 2) {
        static unsigned busy_n;
        if (busy_n++ < 20 || busy_n % 100 == 0) wc_log("nav split: the player ended (sound device busy?), trying again (#%u)", busy_n);
        return wc_mono_ms() + 150ULL;
    }
    return wc_mono_ms() + (wp->fail_streak >= 3 ? 5000ULL : 1000ULL);
}

/* Bounded non-blocking write: returns 0 if full buffer written, 1 if dropped/backpressure, -1 on error */
static int pipe_write_nb(wc_pipe_t *wp, const char *cmd, const uint8_t *data, size_t len, unsigned max_wait_ms, int require_shown)
{
    if (!cmd || !cmd[0] || !len || !g_running) return -1;
    pid_t dead_pid = -1;
    int dropped = 0;
    pthread_mutex_lock(&wp->lock);
    /* Check g_video_shown & g_vid_hide_req INSIDE wp->lock so decoder can NEVER respawn right after AppCamera closes it! */
    if (require_shown && (!g_video_shown || g_vid_hide_req)) {
        pthread_mutex_unlock(&wp->lock);
        return -1;
    }
    if (pipe_ensure_locked(wp, cmd) != 0) {
        pthread_mutex_unlock(&wp->lock);
        return -1;
    }
    size_t off = 0;
    uint64_t end_ms = wc_mono_ms() + max_wait_ms;
    while (off < len && g_running && wp->fd >= 0) {
        if (require_shown && (!g_video_shown || g_vid_hide_req)) { dropped = 1; break; }
        ssize_t w = write(wp->fd, data + off, len - off);
        if (w > 0) { off += (size_t)w; continue; }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            uint64_t now = wc_mono_ms();
            if (now >= end_ms) { dropped = 1; break; }
            struct pollfd pfd = { wp->fd, POLLOUT, 0 };
            int rem = (int)(end_ms - now);
            if (rem > 20) rem = 20;
            int pr = poll(&pfd, 1, rem);
            if (pr < 0) {
                if (errno == EINTR) continue;
                dropped = 1;
                break;
            }
            if (pr == 0) continue; /* re-check g_vid_hide_req & end_ms every <=20ms! */
            if (pfd.revents & (POLLERR | POLLHUP)) {
                close(wp->fd); wp->fd = -1;
                dead_pid = wp->pid; wp->pid = -1;
                wp->next_spawn_ms = pipe_respawn_ms(wp);
                dropped = 1;
                break;
            }
            continue;
        }
        close(wp->fd); wp->fd = -1;
        dead_pid = wp->pid; wp->pid = -1;
        wp->next_spawn_ms = pipe_respawn_ms(wp);
        dropped = 1;
        break;
    }
    if (!dropped && off == len) wp->fail_streak = 0;
    pthread_mutex_unlock(&wp->lock);
    if (dead_pid > 0) reap_pgrp(dead_pid);
    return (dropped || off < len) ? 1 : 0;
}

static void live_hud_emit(void *ctx, const char *line)
{
    (void)ctx;
    if (hud_cmd && line) pipe_write_nb(&g_hud, hud_cmd, (const uint8_t *)line, strlen(line), 25, 0);
}

static void mix_set(int on)
{
    if (!mix_cmd || !mix_cmd[0]) return;
    if (on) {
        g_mix_off_pending = 0;
        int dead = 0;
        pthread_mutex_lock(&g_mix.lock);
        dead = (g_mix.fd < 0);
        pthread_mutex_unlock(&g_mix.lock);
        if (!g_mix_on || dead) {
            if (pipe_write_nb(&g_mix, mix_cmd, (const uint8_t *)"on 0\n", 5, 25, 0) == 0)
                g_mix_on = 1;
            else
                g_mix_on = 0;
        }
    } else if (g_mix_on || g_mix_off_pending) {
        if (pipe_write_nb(&g_mix, mix_cmd, (const uint8_t *)"off 0\n", 6, 25, 0) == 0) {
            g_mix_on = 0;
            g_mix_off_pending = 0;
        } else {
            g_mix_off_pending = 1;
        }
    }
}

static void live_video_cb(void *ctx, const uint8_t *annexb, size_t len, int is_idr)
{
    (void)ctx;
    if (!video_cmd || !annexb || !len || len > VID_Q_MAX_BYTES) return;
    uint8_t *copy = NULL;
    pthread_mutex_lock(&g_vq_lock);
    if (!g_video_shown || g_vid_hide_req) {
        pthread_mutex_unlock(&g_vq_lock);
        return;
    }
    if (g_wait_idr) {
        if (!is_idr) {
            pthread_mutex_unlock(&g_vq_lock);
            return;
        }
        g_wait_idr = 0;
    }
    if (g_vq_cnt >= VID_Q_CAP || g_vq_bytes + len > VID_Q_MAX_BYTES) {
        vid_q_drop_all_locked();
        g_vid_q_drops++;
        g_need_kf = 1;
        if (!is_idr) {
            g_wait_idr = 1;
            pthread_mutex_unlock(&g_vq_lock);
            return;
        }
    }
    uint32_t gen = g_vid_gen;
    pthread_mutex_unlock(&g_vq_lock);

    copy = malloc(len);
    if (!copy) {
        g_need_kf = 1;
        return;
    }
    memcpy(copy, annexb, len);

    pthread_mutex_lock(&g_vq_lock);
    if (!g_video_shown || g_vid_hide_req || gen != g_vid_gen) {
        pthread_mutex_unlock(&g_vq_lock);
        free(copy);
        return;
    }
    if (g_vq_cnt >= VID_Q_CAP || g_vq_bytes + len > VID_Q_MAX_BYTES) {
        vid_q_drop_all_locked();
        g_vid_q_drops++;
        g_need_kf = 1;
        if (!is_idr) {
            g_wait_idr = 1;
            pthread_mutex_unlock(&g_vq_lock);
            free(copy);
            return;
        }
    }
    g_vq[g_vq_tail].data = copy;
    g_vq[g_vq_tail].len = len;
    g_vq[g_vq_tail].is_idr = is_idr;
    g_vq[g_vq_tail].gen = gen;
    g_vq_tail = (g_vq_tail + 1) % VID_Q_CAP;
    g_vq_cnt++;
    g_vq_bytes += len;
    pthread_cond_signal(&g_vq_cond);
    pthread_mutex_unlock(&g_vq_lock);
}

static void *vid_writer_thread(void *arg)
{
    (void)arg;
    int first_drain_seen = 0;
    int ahead_spawn = 0;
    uint64_t total_written = 0;

    while (g_running) {
        vid_frame_t fr = { NULL, 0, 0, 0 };
        int do_close = 0, do_prewarm = 0, ahead = 0;

        pthread_mutex_lock(&g_vq_lock);
        while (g_running && g_vq_cnt == 0 && !g_vid_close_req && !g_vid_prewarm_req &&
               !(g_vid_pipe_open && !vid_may_run_locked())) {
            if (g_vid_prestart && wc_mono_ms() >= g_vid_prestart_end) {
                g_vid_prestart = 0;
                g_vid_prewarm_req = 0;
                wc_log("video decoder started ahead was not needed -> stopped");
                continue;
            }
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 100000000L;
            if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
            pthread_cond_timedwait(&g_vq_cond, &g_vq_lock, &ts);
        }
        if (!g_running) {
            pthread_mutex_unlock(&g_vq_lock);
            break;
        }
        if (g_vid_close_req || !vid_may_run_locked()) {
            g_vid_close_req = 0;
            g_vid_prewarm_req = 0;
            vid_q_drop_all_locked();
            do_close = 1;
        } else if (g_vq_cnt > 0) {
            fr = g_vq[g_vq_head];
            g_vq[g_vq_head].data = NULL;
            g_vq[g_vq_head].len = 0;
            g_vq_head = (g_vq_head + 1) % VID_Q_CAP;
            g_vq_cnt--;
            g_vq_bytes -= fr.len;
        } else if (g_vid_prewarm_req) {
            g_vid_prewarm_req = 0;
            do_prewarm = 1;
        }
        ahead = g_vid_prestart;     /* now: the picture may be shown while the decoder is being started */
        pthread_mutex_unlock(&g_vq_lock);

        if (do_close) {
            /* Intentional close (AppCamera / HOME / session end) -> NEVER blacklist MixVideo! */
            pthread_mutex_lock(&g_vq_lock);
            g_vid_active_pid = -1;
            g_vid_pipe_open = 0;
            pthread_mutex_unlock(&g_vq_lock);
            pipe_close(&g_vid);
            first_drain_seen = 0;
            total_written = 0;
            continue;
        }

        if ((do_prewarm || fr.data) && g_vid.fd < 0 && video_cmd && video_cmd[0]) {
            int ok_spawn = 0;
            pthread_mutex_lock(&g_vid.lock);
            if (((g_video_shown && !g_vid_hide_req) || g_vid_prestart) && pipe_ensure_locked(&g_vid, video_cmd) == 0) {
                ok_spawn = 1;
            }
            pid_t new_pid = g_vid.pid;
            pthread_mutex_unlock(&g_vid.lock);
            if (ok_spawn) {
                pthread_mutex_lock(&g_vq_lock);
                g_vid_active_pid = new_pid;
                g_vid_pipe_open = 1;
                ahead_spawn = ahead;
                pthread_mutex_unlock(&g_vq_lock);
                first_drain_seen = 0;
                total_written = 0;
            }
        }

        if (!fr.data) continue;

        /* Verify generation & visibility before writing; also if pipe failed to spawn, drop & wait IDR */
        pthread_mutex_lock(&g_vq_lock);
        int valid = (g_video_shown && !g_vid_hide_req && fr.gen == g_vid_gen && g_vid.fd >= 0);
        pthread_mutex_unlock(&g_vq_lock);
        if (!valid) {
            free(fr.data);
            if (g_vid.fd < 0) {
                pthread_mutex_lock(&g_vq_lock);
                g_wait_idr = 1;
                pthread_mutex_unlock(&g_vq_lock);
                g_need_kf = 1;
            }
            continue;
        }

        /* Write full Annex-B frame preserving exact partial-write offset; never hold g_vq_lock across I/O! */
        size_t off = 0;
        uint64_t last_prog_ms = wc_mono_ms();
        int sink_dead = 0, sink_stalled = 0, aborted_hide = 0;
        while (off < fr.len && g_running) {
            pthread_mutex_lock(&g_vq_lock);
            int hide_now = (!g_video_shown || g_vid_hide_req || fr.gen != g_vid_gen);
            pthread_mutex_unlock(&g_vq_lock);
            if (hide_now) { aborted_hide = 1; break; }

            ssize_t w = write(g_vid.fd, fr.data + off, fr.len - off);
            if (w > 0) {
                off += (size_t)w;
                total_written += (uint64_t)w;
                last_prog_ms = wc_mono_ms();
                /* Two full pipes written: the decoder really consumes. An empty pipe alone proves nothing,
                 * fdsrc takes the small first frame before MixVideo/EMGD is ready. */
                if (!first_drain_seen && total_written > 524288ULL) first_drain_seen = 1;
                continue;
            }
            if (w < 0 && errno == EINTR) continue;
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                uint64_t now = wc_mono_ms();
                /* Cold-start grace: 12s without progress (MixVideo/EMGD init); 3s once steady. Measured from the
                 * last progress, not from the spawn: a prewarmed decoder may get its first video much later. */
                uint64_t limit_ms = first_drain_seen ? 3000ULL : 12000ULL;
                if (now - last_prog_ms >= limit_ms) {
                    sink_stalled = 1;
                    break;
                }
                struct pollfd pfd = { g_vid.fd, POLLOUT, 0 };
                int pr = poll(&pfd, 1, 20);
                if (pr < 0) {
                    if (errno == EINTR) continue;
                    sink_dead = 1;
                    break;
                }
                if (pr > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
                    sink_dead = 1;
                    break;
                }
                continue;
            }
            sink_dead = 1;
            break;
        }
        free(fr.data);

        if (aborted_hide) {
            pthread_mutex_lock(&g_vq_lock);
            g_vid_active_pid = -1;
            g_vid_pipe_open = 0;
            pthread_mutex_unlock(&g_vq_lock);
            pipe_close(&g_vid);
            first_drain_seen = 0;
            total_written = 0;
        } else if (sink_dead || sink_stalled) {
            pthread_mutex_lock(&g_vq_lock);
            int still_shown = (g_video_shown && !g_vid_hide_req && fr.gen == g_vid_gen);
            g_vid_active_pid = -1;
            g_vid_pipe_open = 0;
            g_wait_idr = 1;
            vid_q_drop_all_locked();
            pthread_mutex_unlock(&g_vq_lock);

            if (still_shown) {
                wc_log("video decoder %s (first_drain=%d written=%lluB) -> restarting sink",
                       sink_stalled ? "stalled" : "exited unexpectedly",
                       first_drain_seen, (unsigned long long)total_written);
                /* One that ended while it waited for its first video says nothing about how it plays: give it a normal start */
                if (!(ahead_spawn && sink_dead && total_written == 0))
                    vid_blacklist_mixvideo_if_active(sink_stalled ? "dhwc_mixvideo_stall" : "dhwc_mixvideo_exit");
            }
            pipe_close(&g_vid);
            pthread_mutex_lock(&g_vid.lock);
            g_vid.fail_streak++;
            g_vid.next_spawn_ms = wc_mono_ms() + (g_vid.fail_streak >= 3 ? 5000ULL : 500ULL);
            pthread_mutex_unlock(&g_vid.lock);
            first_drain_seen = 0;
            total_written = 0;
            g_need_kf = 1;
        } else {
            pthread_mutex_lock(&g_vid.lock);
            g_vid.fail_streak = 0;
            pthread_mutex_unlock(&g_vid.lock);
        }
    }

    pthread_mutex_lock(&g_vq_lock);
    g_vid_active_pid = -1;
    g_vid_pipe_open = 0;
    vid_q_drop_all_locked();
    pthread_mutex_unlock(&g_vq_lock);
    pipe_close(&g_vid);
    return NULL;
}

static void live_audio_cb(void *ctx, const uint8_t *pcm, size_t len)
{
    if (!audio_cmd || !audio_cmd[0] || !pcm || !len) return;
    const wc_airplay_t *ap = (const wc_airplay_t *)ctx;
    int sr = ap ? ap->aud_sr : 44100;
    if (sr < 8000 || sr > 48000) sr = 44100;
    int ch = (ap && (ap->aud_ch == 1 || ap->aud_ch == 2)) ? ap->aud_ch : ((sr <= 24000) ? 1 : 2);
    int fmt_changed = 0;
    uint64_t now = wc_mono_ms();
    if (bt_audio_opt == 2) {
        /* Silence between two prompts must not hold the speaker mix (it lowers the Bluetooth music) */
        const int16_t *sm = (const int16_t *)(const void *)pcm;
        size_t ns = len / 2, k = 0;
        while (k < ns && sm[k] >= -8 && sm[k] <= 8) k++;
        if (k == ns) {
            pthread_mutex_lock(&g_aud.lock);
            int closed = (g_aud.fd < 0) || g_aud_sr != sr || g_aud_ch != ch;
            pthread_mutex_unlock(&g_aud.lock);
            if (closed) return;
            now = g_aud_last_ms;        /* played, but it does not count as sound */
        }
    }
    pthread_mutex_lock(&g_aud.lock);
    if (g_aud_sr != sr || g_aud_ch != ch) {
        fmt_changed = (g_aud.fd >= 0);
        g_aud_sr = sr;
        g_aud_ch = ch;
    }
    g_aud_last_ms = now;
    pthread_mutex_unlock(&g_aud.lock);
    if (fmt_changed) {
        wc_log("audio format changed -> restarting sink (%dHz %dch)", sr, ch);
        pipe_close(&g_aud);
    }
    mix_set(1);
    char acmd[512];
    snprintf(acmd, sizeof acmd, "%s %d %d", audio_cmd, sr, ch);
    pipe_write_nb(&g_aud, acmd, pcm, len, 15, 0);
}

/* ---------- X11 Visibility, Video Raise & AppCamera Safety Monitor ---------- */
static int x_ignore_err(void *d, void *e) { (void)d; (void)e; return 0; }

typedef unsigned long wc_xid_t;
/* Exact 23-field i386 XWindowAttributes ABI (92 bytes, including XID colormap!) */
typedef struct {
    int x, y, width, height, bw, depth; void *vis; wc_xid_t root;
    int cls, bg, wg, bs; unsigned long bp, bpx;
    int su; wc_xid_t colormap; int mi, map_state;
    long aem, yem, dnpm; int ovr; void *scr;
} wc_xwa_t;
typedef struct { char *res_name, *res_class; } wc_xch_t;

typedef struct {
    void *(*xopen)(const char *);
    void *(*xseterr)(int (*)(void *, void *));
    wc_xid_t (*xroot)(void *);
    int (*xtree)(void *, wc_xid_t, wc_xid_t *, wc_xid_t *, wc_xid_t **, unsigned *);
    int (*xattr)(void *, wc_xid_t, wc_xwa_t *);
    int (*xcls)(void *, wc_xid_t, wc_xch_t *);
    int (*xfetch)(void *, wc_xid_t, char **);
    int (*xmapr)(void *, wc_xid_t);
    int (*xunmap)(void *, wc_xid_t);
    int (*xsync)(void *, int);
    int (*xfree)(void *);
    int (*xclose)(void *);
} wc_x11_t;

static char g_xw_top[32] = "-";  /* topmost full-screen stock window of the last scan (xwin thread only) */

static int xwin_scan_once(const wc_x11_t *xf, void *dpy, wc_xid_t root,
                          int *cam_up_o, int *host_up_o, int *block_raise_o,
                          wc_xid_t *video_o, int *vid_view_o, int *vid_top_o)
{
    *cam_up_o = 0; *host_up_o = 0; *block_raise_o = 0;
    *video_o = 0; *vid_view_o = 0; *vid_top_o = 0;
    int full_holds = 0, popup_holds = 0;
    snprintf(g_xw_top, sizeof g_xw_top, "-");
    wc_xid_t rr = 0, rp = 0, *kids = NULL;
    unsigned nk = 0;
    if (!xf->xtree(dpy, root, &rr, &rp, &kids, &nk) || !kids) {
        *block_raise_o = 1;
        return -1;
    }
    for (unsigned i = 0; i < nk; i++) {
        wc_xwa_t wa;
        if (!xf->xattr(dpy, kids[i], &wa)) continue;
        int viewable = (wa.map_state == 2);
        char *wname = NULL;
        int is_video = 0;
        if (xf->xfetch(dpy, kids[i], &wname) && wname) {
            /* Match real decoder window ONLY (exclude 1x1 gst-launch-init kickstarter!) */
            if (strncmp(wname, "gst-launch", 10) == 0 &&
                strcmp(wname, "gst-launch-init") != 0 &&
                wa.width >= 320 && wa.height >= 240) {
                is_video = 1;
                *video_o = kids[i];
                *vid_view_o = viewable;
                *vid_top_o = viewable;
            }
            xf->xfree(wname);
        }
        if (is_video || !viewable) continue;

        wc_xch_t ch = { NULL, NULL };
        int has_cls = xf->xcls(dpy, kids[i], &ch);
        const char *rc = has_cls ? ch.res_class : NULL;
        const char *rn = has_cls ? ch.res_name : NULL;
        int holds = 0;
        if ((rc && strcmp(rc, "AppCamera") == 0) || (rn && strcmp(rn, "AppCamera") == 0)) {
            *cam_up_o = 1;
            *block_raise_o = 1;
        }
        if ((rc && strcmp(rc, "DHSwitchHostWC") == 0) || (rn && strcmp(rn, "DHSwitchHostWC") == 0)) {
            *host_up_o = 1;
        }
        if ((rc && (strcmp(rc, "AppBtPhone") == 0 || strcmp(rc, "AppPhone") == 0 || strcmp(rc, "AppStandBy") == 0)) ||
            (rn && (strcmp(rn, "AppBtPhone") == 0 || strcmp(rn, "AppPhone") == 0 || strcmp(rn, "AppStandBy") == 0))) {
            holds = 1;
        }
        /* SOS / BlueLink call screen: never cover it (small helper windows of that app do not count) */
        if (wa.width >= 400 && wa.height >= 200 &&
            ((rc && strcasecmp(rc, "AppIBox") == 0) || (rn && strcasecmp(rn, "AppIBox") == 0))) {
            holds = 1;
        }
        if (wa.width >= disp_w && wa.height >= disp_h) {
            *vid_top_o = 0;
            /* Ambiguous/unnamed viewable fullscreen window -> never raise video over it! */
            if (!has_cls || ((!rc || !rc[0]) && (!rn || !rn[0]))) holds = 1;
            /* Children come bottom to top: a phone/standby window left mapped UNDER this one is not visible */
            full_holds = holds;
            popup_holds = 0;
            snprintf(g_xw_top, sizeof g_xw_top, "%s", (rc && rc[0]) ? rc : (rn && rn[0]) ? rn : "unnamed");
        } else if (holds) {
            popup_holds = 1;
        }
        if (has_cls) {
            if (ch.res_name) xf->xfree(ch.res_name);
            if (ch.res_class) xf->xfree(ch.res_class);
        }
    }
    if (full_holds || popup_holds) *block_raise_o = 1;
    xf->xfree(kids);
    return 0;
}

static void *xwin_thread(void *arg)
{
    (void)arg;
    if (no_xwin) {
        pthread_mutex_lock(&g_vq_lock); g_video_shown = 1; g_vid_hide_req = 0; pthread_mutex_unlock(&g_vq_lock);
        return NULL;
    }
    if (!video_cmd) return NULL;
    void *lib = dlopen("libX11.so.6", RTLD_LAZY);
    if (!lib) {
        /* FAIL CLOSED for automotive camera safety! */
        wc_log("xwin: libX11 unavailable -> FAIL CLOSED (video disabled)");
        pthread_mutex_lock(&g_vq_lock); g_video_shown = 0; pthread_mutex_unlock(&g_vq_lock);
        return NULL;
    }
    wc_x11_t xf;
    memset(&xf, 0, sizeof xf);
    *(void **)&xf.xopen   = dlsym(lib, "XOpenDisplay");
    *(void **)&xf.xseterr = dlsym(lib, "XSetErrorHandler");
    *(void **)&xf.xroot   = dlsym(lib, "XDefaultRootWindow");
    *(void **)&xf.xtree   = dlsym(lib, "XQueryTree");
    *(void **)&xf.xattr   = dlsym(lib, "XGetWindowAttributes");
    *(void **)&xf.xcls    = dlsym(lib, "XGetClassHint");
    *(void **)&xf.xfetch  = dlsym(lib, "XFetchName");
    *(void **)&xf.xmapr   = dlsym(lib, "XMapRaised");
    *(void **)&xf.xunmap  = dlsym(lib, "XUnmapWindow");
    *(void **)&xf.xsync   = dlsym(lib, "XSync");
    *(void **)&xf.xfree   = dlsym(lib, "XFree");
    *(void **)&xf.xclose  = dlsym(lib, "XCloseDisplay");
    if (!xf.xopen || !xf.xroot || !xf.xtree || !xf.xattr || !xf.xcls ||
        !xf.xfetch || !xf.xmapr || !xf.xunmap || !xf.xsync || !xf.xfree) {
        wc_log("xwin: missing X11 symbols -> FAIL CLOSED (video disabled)");
        pthread_mutex_lock(&g_vq_lock); g_video_shown = 0; pthread_mutex_unlock(&g_vq_lock);
        return NULL;
    }
    if (xf.xseterr) xf.xseterr(x_ignore_err);
    void *dpy = xf.xopen(NULL);
    if (!dpy) {
        wc_log("xwin: XOpenDisplay failed -> FAIL CLOSED (video disabled; pass --no-xwin on headless bench)");
        pthread_mutex_lock(&g_vq_lock); g_video_shown = 0; pthread_mutex_unlock(&g_vq_lock);
        return NULL;
    }
    /* On DH car X11, start hidden until DHSwitchHostWC is mapped & AppCamera is absent! */
    pthread_mutex_lock(&g_vq_lock);
    g_video_shown = 0;
    g_wait_idr = 1;
    pthread_mutex_unlock(&g_vq_lock);
    wc_xid_t root = xf.xroot(dpy);
    wc_xid_t last_raised_vid = 0;
    uint64_t last_raise_ms = 0;
    uint64_t last_top_warn_ms = 0;
    wc_log("xwin: watching AppCamera + DHSwitchHostWC + gst-launch raise (40ms safety cadence)");
    while (g_running) {
        int cam_up = 0, host_up = 0, block_raise = 0, vid_view = 0, vid_top = 0;
        wc_xid_t video = 0;
        int s_rc = xwin_scan_once(&xf, dpy, root, &cam_up, &host_up, &block_raise, &video, &vid_view, &vid_top);
        int want = (s_rc == 0) && (!cam_up) && host_up;
        g_xw_cam = (s_rc != 0) || cam_up;

        if (!want) {
            /* Unmap video window FIRST + XSync so AppCamera is uncovered immediately! */
            if (video && vid_view) {
                xf.xunmap(dpy, video);
                xf.xsync(dpy, 0);
            }
            pthread_mutex_lock(&g_vq_lock);
            int cur_shown = g_video_shown;
            int ahead = g_vid_prestart;
            pthread_mutex_unlock(&g_vq_lock);
            if (!cur_shown && ahead && (g_xw_cam || (video && vid_view))) {
                vid_signal_hide(1);
                if (!g_xw_cam) g_prestart_opt = 0;      /* this decoder opens its window without video: never again */
                wc_log("xwin: decoder started ahead stopped (%s)",
                       cam_up ? "AppCamera" : g_xw_cam ? "X11 scan err" : "it opened a window, switched off for this run");
            }
            if (cur_shown) {
                vid_signal_hide(1);
                wc_log("xwin: video hidden (%s) -> unmapped + decoder stopped immediately",
                       cam_up ? "AppCamera" : (s_rc != 0 ? "X11 scan err" : "host unmapped"));
            }
        } else {
            pthread_mutex_lock(&g_vq_lock);
            int cur_shown = g_video_shown;
            if (!cur_shown) {
                g_vid_hide_req = 0;
                g_wait_idr = 1;
                g_video_shown = 1;
                g_vid_prestart = 0;     /* from now on the normal rules */
                pthread_cond_broadcast(&g_vq_cond);
            } else {
                g_vid_hide_req = 0;
            }
            pthread_mutex_unlock(&g_vq_lock);
            if (!cur_shown) {
                g_need_kf = 1; /* Request immediate IDR keyframe on return from AppCamera/HOME! */
                last_raised_vid = 0;
                wc_log("xwin: DHSwitchHostWC active -> video enabled (requesting IDR)");
            }

            /* Raise real CarPlay video window above stock UI (rate-limited 250ms, camera double-checked!) */
            uint64_t now = wc_mono_ms();
            if (video && (!vid_view || !vid_top) && block_raise && now - last_top_warn_ms >= 5000ULL) {
                last_top_warn_ms = now;
                wc_log("xwin: video window 0x%lx held back by %s (viewable=%d)", (unsigned long)video, g_xw_top, vid_view);
            }
            if (video && (!vid_view || !vid_top) && !block_raise && (now - last_raise_ms >= 250ULL)) {
                int c2 = 0, h2 = 0, b2 = 0, vv2 = 0, vt2 = 0;
                wc_xid_t v2 = 0;
                if (xwin_scan_once(&xf, dpy, root, &c2, &h2, &b2, &v2, &vv2, &vt2) == 0 &&
                    !c2 && h2 && !b2 && v2 == video && (!vv2 || !vt2)) {
                    xf.xmapr(dpy, video);
                    xf.xsync(dpy, 0);
                    last_raise_ms = now;
                    /* Immediate post-raise AppCamera verify (ZERO 40ms sleep before safety check!) */
                    int c3 = 0, h3 = 0, b3 = 0, vv3 = 0, vt3 = 0;
                    wc_xid_t v3 = 0;
                    if (xwin_scan_once(&xf, dpy, root, &c3, &h3, &b3, &v3, &vv3, &vt3) != 0 || c3 || !h3) {
                        xf.xunmap(dpy, video);
                        xf.xsync(dpy, 0);
                        vid_signal_hide(1);
                        wc_log("xwin: AppCamera appeared during raise -> unmapped immediately");
                    } else if (video != last_raised_vid) {
                        last_raised_vid = video;
                        last_top_warn_ms = now;
                        wc_log("xwin: raised video window 0x%lx above stock UI (after raise: viewable=%d top=%d)",
                               (unsigned long)video, vv3, vt3);
                    } else if (!vt3 && now - last_top_warn_ms >= 5000ULL) {
                        last_top_warn_ms = now;
                        wc_log("xwin: WARN video window 0x%lx still covered by %s after raise (viewable=%d blocked=%d)",
                               (unsigned long)video, g_xw_top, vv3, b3);
                    }
                }
            }
        }
        usleep(40000);
    }
    if (xf.xclose) xf.xclose(dpy);
    return NULL;
}

/* ---------- Passive Kernel & Network Capability Inventory ---------- */
static void probe_host_capabilities(void)
{
    char buf[256];
    FILE *f = fopen("/proc/version", "r");
    if (f) {
        if (fgets(buf, sizeof buf, f)) {
            char *nl = strpbrk(buf, "\r\n"); if (nl) *nl = 0;
            wc_log("kernel: %s", buf);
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
    char i2cs[256] = "";
    DIR *id = opendir("/sys/bus/i2c/devices");
    if (id) {
        struct dirent *de;
        while ((de = readdir(id)) != NULL) {
            if (de->d_name[0] == '.') continue;
            char np[128], nm[48] = "";
            snprintf(np, sizeof np, "/sys/bus/i2c/devices/%s/name", de->d_name);
            FILE *nf = fopen(np, "r");
            if (nf) {
                if (fgets(nm, sizeof nm, nf)) { char *nl = strpbrk(nm, "\r\n"); if (nl) *nl = 0; }
                fclose(nf);
            }
            char item[80];
            snprintf(item, sizeof item, "%s%s(%s)", i2cs[0] ? "," : "", de->d_name, nm[0] ? nm : "?");
            strncat(i2cs, item, sizeof(i2cs) - strlen(i2cs) - 1);
        }
        closedir(id);
    }
    wc_log("host caps: tun=%d ipv6=%d config.gz=%d mods(cdc_ncm=%d ipheth=%d usbnet=%d) net=[%s] i2c=[%s]",
           has_tun, has_ipv6, has_cfg, has_ncm, has_ipheth, has_usbnet, nets, i2cs);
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
    int (*set_interface_alt_setting)(libusb_device_handle *, int, int);
    int (*control_transfer)(libusb_device_handle *, uint8_t, uint8_t, uint16_t, uint16_t, uint8_t *, uint16_t, unsigned);
    int (*bulk_transfer)(libusb_device_handle *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*interrupt_transfer)(libusb_device_handle *, uint8_t, uint8_t *, int, int *, unsigned);
    int (*get_string_descriptor_ascii)(libusb_device_handle *, uint8_t, uint8_t *, int);
    libusb_device *(*get_device)(libusb_device_handle *);
    void (*exit)(libusb_context *);
    uint8_t (*get_bus_number)(libusb_device *);
    uint8_t (*get_device_address)(libusb_device *);
    int (*clear_halt)(libusb_device_handle *, uint8_t);
} U;

static libusb_context *uctx = NULL;

static int usb_load(void)
{
    if (U.so && uctx) return 0;
    const char *names[] = { "libusb-1.0.so.0", "libusb-1.0.so", "/usr/lib/libusb-1.0.so.0", NULL };
    for (int i = 0; names[i] && !U.so; i++) U.so = dlopen(names[i], RTLD_NOW);
    if (!U.so) { wc_log("dlopen libusb-1.0 failed: %s", dlerror()); return -1; }
#define SYM(f) if (!(*(void **)&U.f = dlsym(U.so, "libusb_" #f))) { wc_log("missing libusb_%s", #f); return -1; }
    SYM(init); SYM(get_device_list); SYM(free_device_list); SYM(get_device_descriptor);
    SYM(get_config_descriptor); SYM(get_active_config_descriptor); SYM(free_config_descriptor);
    SYM(open); SYM(close); SYM(get_configuration); SYM(set_configuration);
    SYM(kernel_driver_active); SYM(detach_kernel_driver); SYM(attach_kernel_driver);
    SYM(claim_interface); SYM(release_interface); SYM(set_interface_alt_setting);
    SYM(control_transfer); SYM(bulk_transfer); SYM(interrupt_transfer); SYM(get_string_descriptor_ascii); SYM(get_device);
#undef SYM
    *(void **)&U.exit = dlsym(U.so, "libusb_exit");
    *(void **)&U.get_bus_number = dlsym(U.so, "libusb_get_bus_number");
    *(void **)&U.get_device_address = dlsym(U.so, "libusb_get_device_address");
    *(void **)&U.clear_halt = dlsym(U.so, "libusb_clear_halt");
    if (U.init(&uctx) != 0) { wc_log("libusb_init failed"); return -1; }
    return 0;
}

static int g_usb_list_err = 0;  /* last libusb_get_device_list() failed (not merely "no iPhone") */

/* Call only while no device handle is open and no session thread is running */
static void usb_reinit_ctx(void)
{
    if (!U.so || !U.exit || !U.init || !uctx) { (void)usb_load(); return; }
    if (uctx) {
        U.exit(uctx);
        uctx = NULL;
    }
    if (g_usb_list_err) {
        /* Seen in the car: enumeration kept failing for 30s across exit/init, yet worked in the next process.
         * Unload the library too, so that its static backend state starts afresh. */
        dlclose(U.so);
        memset(&U, 0, sizeof U);
        g_usb_list_err = 0;
        int lr = usb_load();
        wc_log("libusb library reloaded after enumeration error (rc=%d)", lr);
        return;
    }
    int rc = U.init(&uctx);
    wc_log("libusb context refreshed (rc=%d)", rc);
}

static int read_sysfs_line(const char *path, char *out, size_t sz)
{
    out[0] = 0;
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    if (fgets(out, (int)sz, f)) {
        char *nl = strpbrk(out, "\r\n");
        if (nl) *nl = 0;
    }
    fclose(f);
    return out[0] ? 0 : -1;
}

/* Inspect /sys/bus/usb/devices directly (independent of libusb cache) to detect Apple iPhone & /dev/bus/usb node */
static int sysfs_apple_info(char *out, size_t sz)
{
    if (out && sz) out[0] = 0;
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return 0;
    int found = 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' || strchr(de->d_name, ':')) continue;
        char p[192], vid[16], pid[16];
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idVendor", de->d_name);
        if (read_sysfs_line(p, vid, sizeof vid) != 0) continue;
        if (strcasecmp(vid, "05ac") != 0) continue;
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idProduct", de->d_name);
        if (read_sysfs_line(p, pid, sizeof pid) != 0) continue;
        unsigned long pn = strtoul(pid, NULL, 16);
        if (pn < APPLE_PID_MIN || pn > APPLE_PID_MAX) continue;
        char bus[16] = "?", dev[16] = "?", cfg[16] = "?", ncfg[16] = "?";
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/busnum", de->d_name);
        read_sysfs_line(p, bus, sizeof bus);
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/devnum", de->d_name);
        read_sysfs_line(p, dev, sizeof dev);
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/bConfigurationValue", de->d_name);
        read_sysfs_line(p, cfg, sizeof cfg);
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/bNumConfigurations", de->d_name);
        read_sysfs_line(p, ncfg, sizeof ncfg);
        int bnum = atoi(bus), dnum = atoi(dev);
        char devnode[64], procnode[64];
        snprintf(devnode, sizeof devnode, "/dev/bus/usb/%03d/%03d", bnum, dnum);
        snprintf(procnode, sizeof procnode, "/proc/bus/usb/%03d/%03d", bnum, dnum);
        int has_dev = (bnum > 0 && dnum > 0 && access(devnode, F_OK) == 0);
        int has_proc = (bnum > 0 && dnum > 0 && access(procnode, F_OK) == 0);
        if (out && sz) {
            snprintf(out, sz, "sysfs=%s %s:%s bus=%s dev=%s cfg=%s/%s devnode=%d procnode=%d",
                     de->d_name, vid, pid, bus, dev, cfg, ncfg, has_dev, has_proc);
        }
        found = 1;
        break;
    }
    closedir(d);
    return found;
}

static int usb_bulk_write_16k_ex(libusb_device_handle *h, uint8_t ep, const uint8_t *buf, size_t len,
                                 unsigned tmo_ms, int max_tmo_retries)
{
    size_t off = 0;
    int retries = 0;
    while (off < len) {
        int chunk = (int)((len - off > MAX_USB_BULK) ? MAX_USB_BULK : (len - off));
        int xfer = 0;
        int rc = U.bulk_transfer(h, ep, (uint8_t *)(buf + off), chunk, &xfer, tmo_ms);
        if (rc == 0) {
            if (xfer <= 0) return -1;
            off += (size_t)xfer;
            retries = 0;
            continue;
        }
        if (rc == -7) {
            if (xfer > 0) off += (size_t)xfer;
            if (off >= len) break;
            if (retries < max_tmo_retries) {
                retries++;
                continue;
            }
        }
        return (rc < 0) ? rc : -1;
    }
    if (len > 0 && (len % 512) == 0) {
        int z = 0;
        int rc = U.bulk_transfer(h, ep, NULL, 0, &z, tmo_ms);
        if (rc == -7 && max_tmo_retries > 0) {
            rc = U.bulk_transfer(h, ep, NULL, 0, &z, tmo_ms);
        }
        if (rc != 0) return (rc < 0) ? rc : -1;
    }
    return 0;
}

static int usb_bulk_write_16k(libusb_device_handle *h, uint8_t ep, const uint8_t *buf, size_t len, unsigned tmo_ms)
{
    return usb_bulk_write_16k_ex(h, ep, buf, len, tmo_ms, 0);
}

typedef struct {
    int ctrl_if;
    uint8_t int_ep;
    int data_if, data_alt;
    uint8_t in_ep, out_ep;
    uint8_t i_ctrl_str, i_data_str;
    uint8_t i_mac_str;      /* CDC iMACAddress: the MAC the iPhone expects the host to use on this link */
    uint8_t host_mac[6];
    int has_host_mac;
    char ctrl_str[64];
} cp_ncm_pair_t;

typedef struct {
    int cfg_val;
    int mux_if;
    uint8_t mux_in, mux_out;
    cp_ncm_pair_t ncm_pairs[2];
    int num_ncm_pairs;
    int active_ncm;
    int ncm_ctrl_if;
    uint8_t ncm_int_ep;
    int ncm_data_if, ncm_data_alt;
    uint8_t ncm_in, ncm_out;
    int has_valeria;
} cp_usb_cfg_t;

static void sync_active_ncm_fields(cp_usb_cfg_t *cfg)
{
    if (cfg->num_ncm_pairs <= 0) return;
    if (cfg->active_ncm < 0 || cfg->active_ncm >= cfg->num_ncm_pairs) cfg->active_ncm = 0;
    const cp_ncm_pair_t *p = &cfg->ncm_pairs[cfg->active_ncm];
    cfg->ncm_ctrl_if  = p->ctrl_if;
    cfg->ncm_int_ep   = p->int_ep;
    cfg->ncm_data_if  = p->data_if;
    cfg->ncm_data_alt = p->data_alt;
    cfg->ncm_in       = p->in_ep;
    cfg->ncm_out      = p->out_ep;
}

static int str_contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return 0;
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i]) {
            char a = p[i], b = needle[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
            if (a != b) break;
            i++;
        }
        if (i == nlen) return 1;
    }
    return 0;
}

static void populate_ncm_pair_strings(libusb_device_handle *h, cp_usb_cfg_t *cfg)
{
    int preferred = -1;
    for (int i = 0; i < cfg->num_ncm_pairs; i++) {
        cp_ncm_pair_t *p = &cfg->ncm_pairs[i];
        p->ctrl_str[0] = 0;
        if (p->i_ctrl_str) {
            int n = U.get_string_descriptor_ascii(h, p->i_ctrl_str, (uint8_t *)p->ctrl_str, (int)sizeof(p->ctrl_str) - 1);
            if (n > 0 && n < (int)sizeof(p->ctrl_str)) p->ctrl_str[n] = 0;
        }
        if (!p->ctrl_str[0] && p->i_data_str) {
            int n = U.get_string_descriptor_ascii(h, p->i_data_str, (uint8_t *)p->ctrl_str, (int)sizeof(p->ctrl_str) - 1);
            if (n > 0 && n < (int)sizeof(p->ctrl_str)) p->ctrl_str[n] = 0;
        }
        wc_log("NCM pair[%d]: ctrl=%d data=%d alt=%d in=0x%02x out=0x%02x int=0x%02x str='%s'",
               i, p->ctrl_if, p->data_if, p->data_alt, p->in_ep, p->out_ep, p->int_ep,
               p->ctrl_str[0] ? p->ctrl_str : "-");
        if (!p->has_host_mac && p->i_mac_str) {
            char ms[32] = "";
            int n = -1;
            for (int t = 0; t < 3 && n <= 0; t++) {
                n = U.get_string_descriptor_ascii(h, p->i_mac_str, (uint8_t *)ms, (int)sizeof(ms) - 1);
                if (n <= 0) usleep(50000);
            }
            ms[(n > 0 && n < (int)sizeof ms) ? n : 0] = 0;
            p->has_host_mac = (wc_ncm_parse_mac12(ms, p->host_mac) == 0);
            wc_log("NCM pair[%d]: iMACAddress #%u rc=%d -> %s", i, p->i_mac_str, n, p->has_host_mac ? ms : "INVALID");
        }
        if (preferred < 0 && str_contains_ci(p->ctrl_str, "carplay")) {
            preferred = i;
        }
    }
    if (preferred >= 0) {
        cfg->active_ncm = preferred;
        sync_active_ncm_fields(cfg);
        wc_log("NCM pair[%d] selected by interface name ('%s')", preferred, cfg->ncm_pairs[preferred].ctrl_str);
    }
}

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
        for (int k = 0; k < 2; k++) {
            cand.ncm_pairs[k].ctrl_if = -1;
            cand.ncm_pairs[k].data_if = -1;
        }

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
                    /* Record ALL CDC-NCM pairs (real iPhone cfg5 exposes pair0=2/3 and pair1=4/5!) */
                    int slot = -1;
                    for (int k = 0; k < 2; k++) {
                        if (cand.ncm_pairs[k].ctrl_if == id->bInterfaceNumber) { slot = k; break; }
                        if (cand.ncm_pairs[k].ctrl_if < 0) { slot = k; break; }
                    }
                    if (slot >= 0) {
                        cand.ncm_pairs[slot].ctrl_if = id->bInterfaceNumber;
                        if (id->iInterface && !cand.ncm_pairs[slot].i_ctrl_str)
                            cand.ncm_pairs[slot].i_ctrl_str = id->iInterface;
                        if (!cand.ncm_pairs[slot].i_mac_str)
                            cand.ncm_pairs[slot].i_mac_str = wc_ncm_ether_mac_index(id->extra, id->extra_length);
                        for (int ei = 0; ei < id->bNumEndpoints; ei++) {
                            const struct libusb_endpoint_descriptor *ep = &id->endpoint[ei];
                            if ((ep->bmAttributes & 3) == 3 && (ep->bEndpointAddress & 0x80)) {
                                cand.ncm_pairs[slot].int_ep = ep->bEndpointAddress;
                            }
                        }
                    }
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
                        int slot = -1;
                        for (int k = 0; k < 2; k++) {
                            if (cand.ncm_pairs[k].ctrl_if >= 0 && cand.ncm_pairs[k].data_if < 0) { slot = k; break; }
                        }
                        if (slot >= 0) {
                            cand.ncm_pairs[slot].data_if = id->bInterfaceNumber;
                            cand.ncm_pairs[slot].data_alt = id->bAlternateSetting;
                            cand.ncm_pairs[slot].in_ep = ein;
                            cand.ncm_pairs[slot].out_ep = eout;
                            if (id->iInterface && !cand.ncm_pairs[slot].i_data_str)
                                cand.ncm_pairs[slot].i_data_str = id->iInterface;
                        }
                    }
                }
            }
        }
        strncat(summary, ")", sizeof(summary) - strlen(summary) - 1);
        U.free_config_descriptor(cd);

        /* Compact valid NCM pairs (both ctrl_if and data_if present) */
        int nvalid = 0;
        for (int k = 0; k < 2; k++) {
            if (cand.ncm_pairs[k].ctrl_if >= 0 && cand.ncm_pairs[k].data_if >= 0 &&
                cand.ncm_pairs[k].in_ep && cand.ncm_pairs[k].out_ep) {
                if (nvalid != k) cand.ncm_pairs[nvalid] = cand.ncm_pairs[k];
                nvalid++;
            }
        }
        cand.num_ncm_pairs = nvalid;
        cand.active_ncm = 0;
        sync_active_ncm_fields(&cand);

        if (!found && !cand.has_valeria && cand.mux_if >= 0 && cand.num_ncm_pairs > 0) {
            *out = cand;
            found = 1;
        }
    }
    wc_log("apple usb %04x:%04x active_cfg=%d ncfg=%d [%s]",
           dd->idVendor, dd->idProduct, active_cfg, dd->bNumConfigurations, summary + (summary[0] == ' ' ? 1 : 0));
    return found ? 0 : -1;
}

static void detach_active_config_drivers(libusb_device_handle *h)
{
    struct libusb_config_descriptor *cd = NULL;
    if (U.get_active_config_descriptor(U.get_device(h), &cd) != 0 || !cd) return;
    for (int i = 0; i < cd->bNumInterfaces; i++) {
        if (cd->interface[i].num_altsetting <= 0) continue;
        int ifn = cd->interface[i].altsetting[0].bInterfaceNumber;
        if (U.kernel_driver_active(h, ifn) == 1) {
            int dr = U.detach_kernel_driver(h, ifn);
            wc_log("pre-setcfg detach kernel driver if=%d rc=%d", ifn, dr);
        }
    }
    U.free_config_descriptor(cd);
}

static libusb_device_handle *open_apple_usb_ex(const char *match_serial, char *out_serial, size_t ser_sz,
                                               struct libusb_device_descriptor *out_dd, int log_diag)
{
    if (!uctx) return NULL;
    libusb_device **list = NULL;
    ssize_t cnt = U.get_device_list(uctx, &list);
    g_usb_list_err = (cnt < 0);
    if (cnt < 0 || !list) {
        if (log_diag) wc_log("usb-diag: libusb_get_device_list rc=%ld", (long)cnt);
        return NULL;
    }
    int apple_cnt = 0;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor dd;
        if (U.get_device_descriptor(list[i], &dd) == 0 &&
            dd.idVendor == APPLE_VID && dd.idProduct >= APPLE_PID_MIN && dd.idProduct <= APPLE_PID_MAX) {
            apple_cnt++;
        }
    }
    if (log_diag && apple_cnt == 0) {
        wc_log("usb-diag: libusb sees %ld total devs, 0 Apple (05ac:1290..12af)", (long)cnt);
    }
    libusb_device_handle *res = NULL;
    for (ssize_t i = 0; i < cnt; i++) {
        struct libusb_device_descriptor dd;
        if (U.get_device_descriptor(list[i], &dd) != 0) continue;
        if (dd.idVendor != APPLE_VID || dd.idProduct < APPLE_PID_MIN || dd.idProduct > APPLE_PID_MAX) continue;
        unsigned bnum = U.get_bus_number ? U.get_bus_number(list[i]) : 0;
        unsigned dnum = U.get_device_address ? U.get_device_address(list[i]) : 0;
        libusb_device_handle *h = NULL;
        int orc = U.open(list[i], &h);
        if (orc != 0 || !h) {
            if (log_diag) wc_log("usb-diag: open %04x:%04x bus=%u addr=%u failed rc=%d",
                                 dd.idVendor, dd.idProduct, bnum, dnum, orc);
            continue;
        }
        char ser[128] = "";
        int src = 0;
        if (dd.iSerialNumber) {
            src = U.get_string_descriptor_ascii(h, dd.iSerialNumber, (uint8_t *)ser, (int)sizeof(ser) - 1);
            if (src > 0 && src < (int)sizeof(ser)) ser[src] = 0;
        }
        if (match_serial && match_serial[0]) {
            if (ser[0]) {
                if (strcmp(match_serial, ser) != 0) {
                    if (log_diag) wc_log("usb-diag: serial mismatch on bus=%u addr=%u", bnum, dnum);
                    U.close(h);
                    continue;
                }
            } else if (apple_cnt == 1) {
                /* Transient serial string read failure during re-enumeration on sole Apple device: accept it! */
                wc_log("usb-diag: serial read rc=%d on sole Apple bus=%u addr=%u (ncfg=%d) -> accepting",
                       src, bnum, dnum, dd.bNumConfigurations);
                snprintf(ser, sizeof ser, "%s", match_serial);
            } else {
                if (log_diag) wc_log("usb-diag: serial read rc=%d on bus=%u addr=%u (apple_cnt=%d)",
                                     src, bnum, dnum, apple_cnt);
                U.close(h);
                continue;
            }
        }
        if (out_serial && ser_sz) snprintf(out_serial, ser_sz, "%s", ser);
        if (out_dd) *out_dd = dd;
        res = h;
        break;
    }
    U.free_device_list(list, 1);
    return res;
}

static libusb_device_handle *open_apple_usb(const char *match_serial, char *out_serial, size_t ser_sz, struct libusb_device_descriptor *out_dd)
{
    return open_apple_usb_ex(match_serial, out_serial, ser_sz, out_dd, 0);
}

static int apple_usb_present(void)
{
    if (sysfs_apple_info(NULL, 0)) return 1;
    if (!uctx) return 0;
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

static int sysfs_apple_devnum(void)
{
    DIR *d = opendir("/sys/bus/usb/devices");
    if (!d) return -1;
    int res = -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.' || strchr(de->d_name, ':')) continue;
        char p[192], vid[16], pid[16], dev[16];
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idVendor", de->d_name);
        if (read_sysfs_line(p, vid, sizeof vid) != 0 || strcasecmp(vid, "05ac") != 0) continue;
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idProduct", de->d_name);
        if (read_sysfs_line(p, pid, sizeof pid) != 0) continue;
        unsigned long pn = strtoul(pid, NULL, 16);
        if (pn < APPLE_PID_MIN || pn > APPLE_PID_MAX) continue;
        snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/devnum", de->d_name);
        if (read_sysfs_line(p, dev, sizeof dev) == 0) {
            res = atoi(dev);
            break;
        }
    }
    closedir(d);
    return res;
}

static void apple_lock_now(int run_proof)
{
    int found_any = 0;
    int all_blocked = 1;
    int last_bus = 0, last_dev = 0;
    int last_db = 0, last_pb = 0;

    apple_lock_path("/proc/dh_usb_port_reset", 0600, 0);
    int rb = run_proof ? test_uid500_blocked("/proc/dh_usb_port_reset", 0) : 1;
    if (run_proof && !rb) all_blocked = 0;

    DIR *d = opendir("/sys/bus/usb/devices");
    if (d) {
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            if (de->d_name[0] == '.' || strchr(de->d_name, ':')) continue;
            char p[192], vid[16], pid[16], bus[16], dev[16];
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idVendor", de->d_name);
            if (read_sysfs_line(p, vid, sizeof vid) != 0 || strcasecmp(vid, "05ac") != 0) continue;
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/idProduct", de->d_name);
            if (read_sysfs_line(p, pid, sizeof pid) != 0) continue;
            unsigned long pn = strtoul(pid, NULL, 16);
            if (pn < APPLE_PID_MIN || pn > APPLE_PID_MAX) continue;
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/busnum", de->d_name);
            if (read_sysfs_line(p, bus, sizeof bus) != 0) continue;
            snprintf(p, sizeof p, "/sys/bus/usb/devices/%s/devnum", de->d_name);
            if (read_sysfs_line(p, dev, sizeof dev) != 0) continue;
            int bnum = atoi(bus), dnum = atoi(dev);
            if (bnum <= 0 || dnum <= 0) continue;
            char bdir[64], pdir[64], dnode[64], pnode[64];
            snprintf(bdir, sizeof bdir, "/dev/bus/usb/%03d", bnum);
            snprintf(pdir, sizeof pdir, "/proc/bus/usb/%03d", bnum);
            snprintf(dnode, sizeof dnode, "/dev/bus/usb/%03d/%03d", bnum, dnum);
            snprintf(pnode, sizeof pnode, "/proc/bus/usb/%03d/%03d", bnum, dnum);
            apple_lock_path(bdir, 0700, 1);
            apple_lock_path(pdir, 0700, 1);
            apple_lock_path(dnode, 0600, 0);
            apple_lock_path(pnode, 0600, 0);
            last_bus = bnum; last_dev = dnum;
            if (run_proof) {
                last_db = test_uid500_blocked(dnode, 1);
                last_pb = test_uid500_blocked(pnode, 0);
                if (!last_db || !last_pb) all_blocked = 0;
            }
            found_any = 1;
        }
        closedir(d);
    }
    if (!found_any) {
        /* Keep DH front console bus 002 gated across wIndex=4 disconnect/re-enumeration gap */
        apple_lock_path("/dev/bus/usb/002", 0700, 1);
        apple_lock_path("/proc/bus/usb/002", 0700, 1);
    }
    if (run_proof && found_any) {
        g_lock_proven = all_blocked ? 1 : 0;
        wc_log("USB LOCK PROOF bus=%d addr=%d dev_blocked=%d proc_blocked=%d reset_blocked=%d uid500_blocked=%d",
               last_bus, last_dev, last_db, last_pb, rb, g_lock_proven);
    }
}

static void restore_stock_udev_if_auth_only(void)
{
    if (!auth_only_opt) return;
    int removed = 0;
    if (unlink("/run/udev/rules.d/99-dh-wc-noipod.rules") == 0) removed = 1;
    if (unlink("/dev/.udev/rules.d/99-dh-wc-noipod.rules") == 0) removed = 1;
    if (unlink("/dev/.udev/rules.d/10-dh-wc-noipod.rules") == 0) removed = 1;
    if (removed) {
        pid_t pid = fork();
        if (pid == 0) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
            char *av[4] = { "/sbin/udevadm", "control", "--reload-rules", NULL };
            execve(av[0], av, environ);
            av[0] = "/usr/bin/udevadm";
            execve(av[0], av, environ);
            _exit(127);
        } else if (pid > 0) {
            int st = 0;
            waitpid(pid, &st, 0);
        }
    }
    apple_unlock_all();
}

static void handback_apple_usb(libusb_device_handle *h, const char *serial, int orig_cfg, const int *detached_ifs, int n_detached)
{
    restore_stock_udev_if_auth_only();
    int owned = 0;
    if (!h) {
        h = open_apple_usb(serial, NULL, 0, NULL);
        if (!h) {
            wc_log("handback: iPhone already disconnected (skipping wIndex=0)");
            return;
        }
        owned = 1;
    }
    /* Restore Apple mode/configuration FIRST, THEN reattach kernel drivers */
    uint8_t hst = 0xff;
    int rh = U.control_transfer(h, 0xC0, 0x52, 0x0000, 0x0000, &hst, 1, 1500);
    wc_log("handback (0xC0/0x52 wIndex=0) rc=%d st=0x%02x", rh, hst);
    if ((rh < 1 || hst != 0) && orig_cfg > 0) {
        int sr = U.set_configuration(h, orig_cfg);
        wc_log("handback fallback set_configuration(%d) rc=%d", orig_cfg, sr);
        for (int i = 0; i < n_detached; i++) {
            if (detached_ifs[i] >= 0) {
                int ar = U.attach_kernel_driver(h, detached_ifs[i]);
                wc_log("reattach kernel driver if=%d rc=%d", detached_ifs[i], ar);
            }
        }
    }
    if (owned) U.close(h);
}

/* ---------- Live Wired CarPlay Session Context (NCM + AirPlay + usbmux/iAP2 + Mic + FIFO) ---------- */
typedef struct {
    libusb_device_handle *h;
    cp_usb_cfg_t cfg;
    char serial[128];
    wc_mfi_t *mfi;
    wc_ncm_t ncm;
    wc_airplay_t ap;
    wc_iap2_t iap2;
    wc_mux_t mux;
    int rtsp_conn_id;
    int event_conn_id;
    int video_conn_id;
    int ctrl_conn_id;
    uint16_t ctrl_peer_port;
    int ncm_link_up;
    int out_err_streak;
    int rtsp_tx_desync;
    int event_tx_desync;
    int rtsp_ever_connected;
    int cp_start_sent_flag;
    int cp_start_acked_flag;
    int cp_no_syn_warned;
    uint64_t cp_start_last_ms;   /* published copies of the iAP2 thread's 0x4301 state */
    int cp_start_repeated;
    int pending_req_ui;
    volatile int mic_want;
    volatile int active;
    volatile int abort;
} live_sess_t;

static live_sess_t *g_sess = NULL;

/* ---------- Self-recovery when the iPhone does not open AirPlay ----------
 * An iPhone can accept 0x4301 and still never connect to :7000; then nothing but a new CarPlay mode request
 * helps (DiPlay #907 does the same). Each new attempt also presents us differently, so one plug-in tries all:
 *   0 = as it last worked   1 = other version/feature values   2 = new identity   3 = new identity + other values
 * The combination that reaches RECORD is stored and used first from then on. */
#define CP_TRY_MAX 4
typedef struct { unsigned gen; int v2; } cp_profile_t;
static const char *cp_try_file = "/tmp/dhwc-cp-try";  /* survives the arbiter restarting dhwc during one drive */
static int g_cp_try = -1;                             /* -1 = not loaded yet */

static cp_profile_t cp_profile_of(cp_profile_t base, int step)
{
    cp_profile_t p;
    p.v2 = (base.v2 ? 1 : 0) ^ (step & 1);
    p.gen = (base.gen + (unsigned)(step >> 1)) & 0x7FU;
    return p;
}

static cp_profile_t cp_profile_load(void)
{
    cp_profile_t p = { 0, 0 };
    char path[320];
    unsigned gen = 0;
    int v2 = 0;
    snprintf(path, sizeof path, "%s/cp_profile", lockdown_dir);
    FILE *f = fopen(path, "r");
    if (!f) return p;
    if (fscanf(f, "%u %d", &gen, &v2) == 2 && gen < 128U) { p.gen = gen; p.v2 = v2 ? 1 : 0; }
    fclose(f);
    return p;
}

static void cp_profile_save(cp_profile_t p)
{
    cp_profile_t cur = cp_profile_load();
    if (cur.gen == p.gen && cur.v2 == p.v2) return;
    char path[320], tmp[332];
    snprintf(path, sizeof path, "%s/cp_profile", lockdown_dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    int ok = fprintf(f, "%u %d\n", p.gen, p.v2) > 0;
    if (fclose(f) != 0 || !ok || rename(tmp, path) != 0) unlink(tmp);
}

static void cp_try_set(int step)
{
    g_cp_try = step;
    if (step <= 0) { unlink(cp_try_file); return; }
    FILE *f = fopen(cp_try_file, "w");
    if (!f) return;
    fprintf(f, "%d\n", step);
    fclose(f);
}

static int cp_try_get(void)
{
    if (g_cp_try < 0) {
        int step = 0;
        FILE *f = fopen(cp_try_file, "r");
        if (f) { if (fscanf(f, "%d", &step) != 1) step = 0; fclose(f); }
        g_cp_try = (step > 0 && step < CP_TRY_MAX) ? step : 0;
    }
    return g_cp_try;
}

/* Time for the next attempt? sent_ms = latest 0x4301; repeated = its one repeat already went out (or is not possible);
 * closed_ms = since when :7000 is closed again after a handshake without RECORD (0 = open or never opened);
 * unpaired = no pairing under this identity yet: the driver may still have to answer a question on the iPhone */
/* bt_audio_opt=2: has a connection that got as far as AirPlay ended without a video stream? Then the next one is made
 * without the typed prompt entries (same audio part as R1.4.17), before the other ways are tried. */
static int split_failed(uint32_t hs_cnt, int vid_seen, uint64_t now, uint64_t closed_ms, int unpaired)
{
    return bt_audio_opt == 2 && hs_cnt > 0 && !vid_seen && closed_ms != 0 && now - closed_ms >= (unpaired ? 20000ULL : 8000ULL);
}

/* The iPhone opened AirPlay long ago and nothing came of it, whether it holds the connection open or opens it again and
 * again. In the car the picture came within seconds. Without the split the limit is wide: that way is known to work. */
static int cp_stalled(uint64_t now, uint64_t opened_ms, int unpaired, int split)
{
    uint64_t lim = split ? (unpaired ? 40000ULL : 20000ULL) : (unpaired ? 90000ULL : 45000ULL);
    return opened_ms != 0 && now - opened_ms >= lim;
}
static void split_off_note(void)
{
    int ffd = split_flag ? open(split_flag, O_WRONLY | O_CREAT | O_TRUNC, 0644) : -1;
    int wok = ffd >= 0 && write(ffd, WC_SPLIT_TAG "\n", sizeof WC_SPLIT_TAG) == (ssize_t)sizeof WC_SPLIT_TAG;
    if (ffd >= 0) { (void)fsync(ffd); close(ffd); }
    wc_log("nav split switched off (saved=%d)", wok);
}

static int cp_next_try_due(uint64_t now, uint64_t sent_ms, int repeated, int tx_ok, uint32_t hs_cnt,
                           int ever_recorded, uint64_t closed_ms, int unpaired)
{
    if (ever_recorded || sent_ms == 0) return 0;
    if (hs_cnt > 0) return closed_ms != 0 && now - closed_ms >= (unpaired ? 20000ULL : 10000ULL);
    if (repeated && tx_ok && !unpaired) return now - sent_ms >= 8000ULL;
    return now - sent_ms >= 30000ULL;
}
static pthread_mutex_t g_sess_lock = PTHREAD_MUTEX_INITIALIZER;

static int live_ncm_usb_tx(void *ctx, const uint8_t *ntb, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    int tx_proven = (s->ncm.tx_ok_cnt > 0);
    int rx_seen = (s->ncm.rx_ntb_cnt > 0 || s->ncm_link_up);
    /* Opus P1 #4: 50ms probe before RX, 150ms/0-retry until first TX succeeds, 350ms/1-retry once TX is proven */
    unsigned tmo = tx_proven ? 350U : (rx_seen ? 150U : 50U);
    int rc = usb_bulk_write_16k_ex(s->h, s->cfg.ncm_out, ntb, len, tmo, tx_proven ? 1 : 0);
    if (rc == 0) {
        s->out_err_streak = 0;
    } else if (s->ncm.rx_ntb_cnt > 0 && ++s->out_err_streak >= 5) {
        s->out_err_streak = 0;
        if (U.clear_halt) {
            int chr = U.clear_halt(s->h, s->cfg.ncm_out);
            wc_log("NCM OUT clear_halt(0x%02x) after 5 TX errors rc=%d", s->cfg.ncm_out, chr);
        }
    }
    return rc;
}

static int live_ap_tx(void *ctx, const uint8_t *data, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (s->rtsp_conn_id < 0 || s->rtsp_tx_desync) return -1;
    int rc = wc_ncm_tcp_send(&s->ncm, s->rtsp_conn_id, data, len);
    if (rc != 0) {
        wc_log("ERROR: RTSP(:7000) TCP TX failed (len=%u enc=%d) -> marking stream for clean reset",
               (unsigned)len, s->ap.hap.ctrl_ch.active);
        s->rtsp_tx_desync = 1;
    }
    return rc;
}

static int live_ap_event_tx(void *ctx, const uint8_t *data, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    /* NEVER fall back :7001 event TX onto :7000 (would corrupt :7000 HAP ChaCha20-Poly1305 stream!) */
    if (s->event_conn_id < 0 || s->event_tx_desync) return -1;
    int rc = wc_ncm_tcp_send(&s->ncm, s->event_conn_id, data, len);
    if (rc != 0) {
        wc_log("ERROR: Event(:7001) TCP TX failed (len=%u enc=%d) -> marking stream for clean reset",
               (unsigned)len, s->ap.hap.event_ch.active);
        s->event_tx_desync = 1;
    }
    return rc;
}

static void close_dependent_streams_locked(live_sess_t *s)
{
    if (s->event_conn_id >= 0) {
        int ecid = s->event_conn_id;
        s->event_conn_id = -1;
        s->event_tx_desync = 0;
        wc_airplay_on_event_close(&s->ap);
        wc_ncm_tcp_close(&s->ncm, ecid);
    }
    if (s->video_conn_id >= 0) {
        int vcid = s->video_conn_id;
        s->video_conn_id = -1;
        wc_ncm_tcp_close(&s->ncm, vcid);
    }
}

static void check_hap_desync_locked(live_sess_t *s)
{
    if (s->rtsp_tx_desync) {
        int cid = s->rtsp_conn_id;
        int was_streaming = s->ap.streaming;
        s->rtsp_tx_desync = 0;
        s->rtsp_conn_id = -1;
        s->mic_want = 0;
        close_dependent_streams_locked(s);
        wc_airplay_on_rtsp_close(&s->ap);
        if (cid >= 0) wc_ncm_tcp_close(&s->ncm, cid);
        if (was_streaming) g_vid_close_pend = 1;
    }
    if (s->event_tx_desync) {
        int cid = s->event_conn_id;
        s->event_tx_desync = 0;
        s->event_conn_id = -1;
        wc_airplay_on_event_close(&s->ap);
        if (cid >= 0) wc_ncm_tcp_close(&s->ncm, cid);
    }
}

static void live_ncm_ctrl_srv_cb(void *ctx, uint16_t peer_ctrl_port)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (s->ctrl_conn_id >= 0 || peer_ctrl_port == 0) return;
    s->ctrl_peer_port = peer_ctrl_port;
    s->ctrl_conn_id = wc_ncm_tcp_connect(&s->ncm, peer_ctrl_port);
}

static void live_mic_ctl(void *ctx, int enable, int sample_rate)
{
    (void)sample_rate;
    live_sess_t *s = (live_sess_t *)ctx;
    s->mic_want = enable ? 1 : 0;
}

static void live_ncm_tcp_evt(void *ctx, int conn_id, uint16_t dport, int is_open)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (s->ctrl_conn_id == conn_id) {
        if (is_open) {
            char creq[192];
            snprintf(creq, sizeof creq, "GET /ctrl-int/1/connect?deviceid=%s&port=7000 HTTP/1.1\r\n"
                     "Host: carplay.local\r\nContent-Length: 0\r\n\r\n", s->ap.hap.acc_dev);
            wc_log("CarPlay ctrl outbound connected (port=%u) -> sending /ctrl-int/1/connect", dport);
            wc_ncm_tcp_send(&s->ncm, conn_id, (const uint8_t *)creq, strlen(creq));
        } else {
            s->ctrl_conn_id = -1;
        }
        return;
    }
    if (dport == 7000) {
        if (is_open) {
            if (s->rtsp_conn_id >= 0 && s->rtsp_conn_id != conn_id) {
                wc_ncm_tcp_close(&s->ncm, s->rtsp_conn_id);
            }
            close_dependent_streams_locked(s);
            s->rtsp_conn_id = conn_id;
            s->rtsp_ever_connected = 1;
            s->rtsp_tx_desync = 0;
            wc_airplay_on_rtsp_open(&s->ap);
        } else if (s->rtsp_conn_id == conn_id) {
            int was_streaming = s->ap.streaming;
            s->rtsp_conn_id = -1;
            s->rtsp_tx_desync = 0;
            s->mic_want = 0;
            close_dependent_streams_locked(s);
            wc_airplay_on_rtsp_close(&s->ap);
            if (was_streaming) {
                wc_log("AirPlay RTSP :7000 closed without TEARDOWN -> session ended");
                g_vid_close_pend = 1;
            }
        }
    } else if (dport == s->ap.event_port) {
        if (is_open) {
            if (s->event_conn_id >= 0 && s->event_conn_id != conn_id) {
                wc_ncm_tcp_close(&s->ncm, s->event_conn_id);
            }
            s->event_conn_id = conn_id;
            s->event_tx_desync = 0;
            wc_airplay_on_event_open(&s->ap);
            wc_log("AirPlay Event Channel (:7001) connected (cid=%d enc=%d)", conn_id, s->ap.hap.event_ch.active);
        } else if (s->event_conn_id == conn_id) {
            s->event_conn_id = -1;
            s->event_tx_desync = 0;
            wc_airplay_on_event_close(&s->ap);
        }
    } else if (dport == s->ap.video_port) {
        if (is_open) {
            if (s->video_conn_id >= 0 && s->video_conn_id != conn_id) {
                wc_ncm_tcp_close(&s->ncm, s->video_conn_id);
            }
            s->video_conn_id = conn_id;
        } else if (s->video_conn_id == conn_id) {
            s->video_conn_id = -1;
        }
        s->ap.vid_rx_buf.n = 0;
        pthread_mutex_lock(&g_vq_lock);
        g_wait_idr = 1;
        pthread_mutex_unlock(&g_vq_lock);
        g_need_kf = 1;
    }
}

static void live_ncm_tcp_rx(void *ctx, int conn_id, uint16_t dport, const uint8_t *data, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (s->ctrl_conn_id == conn_id) {
        wc_log("CarPlay ctrl response (%uB): %.*s", (unsigned)len, (int)(len < 80 ? len : 80), (const char *)data);
        return;
    }
    if (dport == 7000) {
        s->rtsp_conn_id = conn_id;
        if (wc_airplay_on_rtsp_data(&s->ap, data, len) < 0) {
            wc_log("ERROR: RTSP(:7000) RX decrypt/protocol failure (enc=%d) -> closing :7000 for clean reconnect",
                   s->ap.hap.ctrl_ch.active);
            s->rtsp_tx_desync = 1;
        }
    } else if (dport == s->ap.video_port) {
        s->video_conn_id = conn_id;
        if (wc_airplay_on_video_data(&s->ap, data, len) < 0) {
            wc_log("ERROR: Video(:%u) RX decrypt/framing failure -> resetting RTSP session", s->ap.video_port);
            s->rtsp_tx_desync = 1;
        }
    } else if (dport == s->ap.event_port) {
        s->event_conn_id = conn_id;
        if (wc_airplay_on_event_data(&s->ap, data, len) < 0) {
            wc_log("ERROR: Event(:7001) RX decrypt/protocol failure -> closing :7001");
            s->event_tx_desync = 1;
        }
    }
}

/* Wired Microphone Uplink Worker: spawns cp-mic.sh (16kHz S16_LE mono) ONLY while CarPlay requests mic! */
static void *mic_uplink_thread(void *arg)
{
    live_sess_t *s = (live_sess_t *)arg;
    unsigned backoff_ms = 500;
    while (g_running && !s->abort) {
        if (!s->mic_want || !mic_cmd || !mic_cmd[0]) {
            backoff_ms = 500;
            usleep(100000);
            continue;
        }
        int pfd[2];
        if (pipe(pfd) != 0) { usleep(250000); continue; }
        uint64_t t_spawn = wc_mono_ms();
        pid_t pid = fork();
        if (pid == 0) {
            setpgid(0, 0);
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            close(pfd[0]);
            dup2(pfd[1], 1);
            if (pfd[1] > 1) close(pfd[1]);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, 0); dup2(dn, 2); if (dn > 2) close(dn); }
            for (int fd = 3; fd < 64; fd++) close(fd);
            char *av[4] = { "/bin/sh", "-c", (char *)mic_cmd, NULL };
            execve("/bin/sh", av, environ);
            _exit(127);
        }
        close(pfd[1]);
        if (pid < 0) { close(pfd[0]); usleep(250000); continue; }

        int fl = fcntl(pfd[0], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
        wc_log("wired mic started (pid=%d cmd=%s)", (int)pid, mic_cmd);

        uint8_t buf[640]; /* 20ms @ 16kHz 16-bit mono = 320 samples = 640 bytes */
        size_t got = 0;
        uint32_t sent_frames = 0;
        while (g_running && !s->abort && s->mic_want) {
            struct pollfd pf = { pfd[0], POLLIN, 0 };
            int pr = poll(&pf, 1, 100);
            if (pr < 0) { if (errno == EINTR) continue; break; }
            if (pr == 0) continue;
            if (pf.revents & (POLLHUP | POLLERR)) break;
            ssize_t r = read(pfd[0], buf + got, sizeof(buf) - got);
            if (r <= 0) { if (r < 0 && (errno == EAGAIN || errno == EINTR)) continue; break; }
            got += (size_t)r;
            if (got == sizeof(buf)) {
                pthread_mutex_lock(&g_sess_lock);
                if (s->active && s->ap.mic_active) {
                    wc_airplay_send_mic_pcm(&s->ap, buf, got);
                    sent_frames++;
                }
                pthread_mutex_unlock(&g_sess_lock);
                got = 0;
            }
        }
        close(pfd[0]);
        reap_pgrp(pid);
        uint64_t dur = wc_mono_ms() - t_spawn;
        wc_log("wired mic stopped (pid=%d frames=%u dur=%llums)", (int)pid, sent_frames, (unsigned long long)dur);
        if (s->mic_want && g_running && !s->abort) {
            if (sent_frames > 0 || dur >= 2000) backoff_ms = 500;
            else if (backoff_ms < 3000) { backoff_ms *= 2; if (backoff_ms > 3000) backoff_ms = 3000; }
            for (unsigned w = 0; w < backoff_ms / 100 && g_running && !s->abort && s->mic_want; w++)
                usleep(100000);
        }
    }
    return NULL;
}

static int live_ap_udp_tx(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    return wc_ncm_udp_send_peer(&s->ncm, sport, dport, data, len);
}

static void live_ncm_udp_rx(void *ctx, uint16_t sport, uint16_t dport, const uint8_t *data, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (dport == s->ap.audio_port) {
        wc_airplay_on_audio_udp(&s->ap, sport, data, len);
    } else if (dport == s->ap.timing_port) {
        wc_airplay_on_timing_udp(&s->ap, sport, data, len);
    }
}

/* usbmux endpoint I/O callbacks for iap2_control_thread (distinct endpoints from NCM) */
static int live_mux_usb_wr(void *ctx, const uint8_t *buf, size_t len, unsigned tmo_ms)
{
    live_sess_t *s = (live_sess_t *)ctx;
    return usb_bulk_write_16k(s->h, s->cfg.mux_out, buf, len, tmo_ms);
}

static int live_mux_usb_rd(void *ctx, uint8_t *buf, size_t cap, unsigned tmo_ms)
{
    live_sess_t *s = (live_sess_t *)ctx;
    if (cap > MAX_USB_BULK) cap = MAX_USB_BULK;
    int xfer = 0;
    int rc = U.bulk_transfer(s->h, s->cfg.mux_in, buf, (int)cap, &xfer, tmo_ms);
    if (rc == 0) return xfer;
    if (rc == -7) return xfer;
    return -1;
}

static int live_iap2_tx(void *ctx, const uint8_t *pkt, size_t len)
{
    live_sess_t *s = (live_sess_t *)ctx;
    return wc_mux_stream_write(&s->mux, pkt, len);
}

/* Dedicated usbmux -> lockdownd(TLS) -> com.apple.carkit.service -> iAP2(MFi+Ident+HUD) thread with retry backoff */
static void *iap2_control_thread(void *arg)
{
    live_sess_t *s = (live_sess_t *)arg;
    int attempt = 0;
    int backoff_s = 3;
    int prestarted = 0;
    while (g_running && !s->abort) {
        attempt++;
        wc_mux_init(&s->mux, live_mux_usb_wr, live_mux_usb_rd, s, &s->abort);
        wc_iap2_init(&s->iap2, s->mfi, live_iap2_tx, s, live_hud_emit, NULL);
        wc_iap2_set_wired_endpoint(&s->iap2, s->ncm.local_ip6, 7000, (uint8_t)s->cfg.mux_if);
        /* acc_ltpk and local_mac are set before this thread starts and never change during a session */
        char link_id[18];
        const uint8_t *lm = s->ncm.local_mac;
        snprintf(link_id, sizeof link_id, "%02x:%02x:%02x:%02x:%02x:%02x", lm[0], lm[1], lm[2], lm[3], lm[4], lm[5]);
        wc_iap2_set_wired_identity(&s->iap2, link_id, s->ap.hap.acc_ltpk, s->ap.hap.srcvers);
        s->iap2.acc_gen = s->ap.hap.gen;

        int carkit_port = 0, carkit_ssl = 0;
        if (wc_lockdown_start_carkit(&s->mux, lockdown_dir, s->serial, &carkit_port, &carkit_ssl) != 0) {
            wc_log("iAP2 control attempt %d: lockdownd StartService(carkit) failed -> retrying in %ds", attempt, backoff_s);
            wc_mux_close(&s->mux);
            for (int w = 0; w < backoff_s * 10 && g_running && !s->abort; w++) usleep(100000);
            backoff_s = (backoff_s < 6) ? 6 : (backoff_s < 15) ? 15 : 30;
            continue;
        }
        if (wc_mux_tcp_connect(&s->mux, (uint16_t)carkit_port) != 0) {
            wc_log("iAP2 control attempt %d: connect carkit:%d failed -> retrying in %ds", attempt, carkit_port, backoff_s);
            wc_mux_close(&s->mux);
            for (int w = 0; w < backoff_s * 10 && g_running && !s->abort; w++) usleep(100000);
            backoff_s = (backoff_s < 6) ? 6 : (backoff_s < 15) ? 15 : 30;
            continue;
        }
        if (carkit_ssl && wc_mux_tls_upgrade(&s->mux, lockdown_dir) != 0) {
            wc_log("iAP2 control attempt %d: carkit TLS failed -> retrying in %ds", attempt, backoff_s);
            wc_mux_close(&s->mux);
            for (int w = 0; w < backoff_s * 10 && g_running && !s->abort; w++) usleep(100000);
            backoff_s = (backoff_s < 6) ? 6 : (backoff_s < 15) ? 15 : 30;
            continue;
        }
        wc_log("iAP2 control connected to com.apple.carkit.service:%d (ssl=%d); sending iAP2 Detect",
               carkit_port, carkit_ssl);
        static const uint8_t iap2_detect[6] = { 0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10 };
        uint8_t det_rx[64];
        if (wc_mux_stream_write(&s->mux, iap2_detect, sizeof iap2_detect) == 0) {
            int dr = wc_mux_stream_read(&s->mux, det_rx, sizeof det_rx, 2000);
            wc_log("iAP2 Detect reply: %d bytes (magic=%02x %02x)", dr, dr > 0 ? det_rx[0] : 0, dr > 1 ? det_rx[1] : 0);
        }
        wc_iap2_send_syn(&s->iap2);
        live_hud_emit(NULL, "status 0\n");      /* starts the helper: it keeps the stock navi route off the HUD */

        wc_buf_t rxbuf = { NULL, 0, 0 };
        uint8_t tmp[4096];
        uint64_t last_syn = wc_mono_ms();
        while (g_running && !s->abort) {
            int r = wc_mux_stream_read(&s->mux, tmp, sizeof tmp, 250);
            if (r < 0) { wc_log("iAP2 control stream closed (r=%d)", r); break; }
            if (r > 0) {
                if (wc_iap2_feed_stream(&s->iap2, &rxbuf, tmp, (size_t)r) != 0) {
                    wc_log("iAP2 control stream protocol/auth error -> reconnecting");
                    break;
                }
                if (s->iap2.link_up) backoff_s = 3;
                if (s->iap2.auth_ok && !prestarted) {
                    prestarted = 1;             /* once per connection */
                    vid_prestart();
                }
            } else if (!s->iap2.link_up && (wc_mono_ms() - last_syn >= 1500)) {
                wc_iap2_send_syn(&s->iap2);
                last_syn = wc_mono_ms();
            }
            (void)wc_iap2_rg_tick(&s->iap2, wc_mono_ms());
            /* Publish synchronized iAP2 start/ACK flags; 0x4301 is repeated at most once, and only after silence */
            int snap_rtsp = 0;
            uint32_t snap_ntb = 0;
            uint64_t link_open_ms = 0;
            pthread_mutex_lock(&g_sess_lock);
            s->cp_start_sent_flag = (s->iap2.cp_start_sent_ms != 0) ? 1 : 0;
            s->cp_start_acked_flag = s->iap2.cp_start_acked;
            s->cp_start_last_ms = s->iap2.cp_start_sent_ms;
            s->cp_start_repeated = s->iap2.cp_start_resent;
            link_open_ms = s->ncm.tx_open_ms;
            /* A SYN from before the link opened got no answer, so it does not count as an attempt */
            snap_rtsp = s->ncm.rtsp_hs_cnt > 0 || (link_open_ms != 0 && s->ncm.rtsp_syn_ms >= link_open_ms);
            snap_ntb = s->ncm.rx_ntb_cnt;
            pthread_mutex_unlock(&g_sess_lock);
            if (s->iap2.cp_start_avail &&
                wc_iap2_cp_resend_due(wc_mono_ms(), s->iap2.cp_start_sent_ms, link_open_ms,
                                      s->iap2.cp_start_resent, snap_rtsp)) {
                s->iap2.cp_start_resent = 1;
                wc_log("iAP2: no :7000 SYN (link opened %s 0x4301) -> repeating 0x4301 once",
                       link_open_ms > s->iap2.cp_start_sent_ms ? "after" : "before");
                (void)wc_iap2_send_cp_start(&s->iap2);
            }
            if (s->iap2.cp_start_avail && s->iap2.cp_start_sent_ms != 0 && !snap_rtsp && snap_ntb > 0) {
                uint64_t el = wc_mono_ms() - s->iap2.cp_start_sent_ms;
                if (!s->cp_no_syn_warned && el >= 15000ULL) {
                    s->cp_no_syn_warned = 1;
                    wc_log("WARN: AirPlay :7000 connection timeout (%llus after 0x4301, link_acked=%d)",
                           (unsigned long long)(el / 1000ULL), s->iap2.cp_start_acked);
                    wc_set_status("AIRPLAY_WAIT_TIMEOUT ack=%d", s->iap2.cp_start_acked);
                }
            }
        }
        live_hud_emit(NULL, "status 0\n");
        live_hud_emit(NULL, "reset\n");
        wc_buf_free(&rxbuf);
        wc_mux_close(&s->mux);
        if (g_running && !s->abort) {
            for (int w = 0; w < backoff_s * 10 && g_running && !s->abort; w++) usleep(100000);
            backoff_s = (backoff_s < 6) ? 6 : (backoff_s < 15) ? 15 : 30;
        }
    }
    return NULL;
}

static void *fifo_reader_thread(void *arg)
{
    (void)arg;
    if (!ctrl_fifo || !ctrl_fifo[0]) return NULL;
    int fd = -1;
    while (g_running && fd < 0) {
        fd = open(ctrl_fifo, O_RDWR | O_NONBLOCK);
        if (fd < 0) usleep(200000);
    }
    if (fd < 0) return NULL;
    char buf[512];
    size_t blen = 0;
    while (g_running) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        int pr = poll(&pfd, 1, 200);
        if (pr <= 0) continue;
        ssize_t r = read(fd, buf + blen, sizeof(buf) - 1 - blen);
        if (r <= 0) continue;
        blen += (size_t)r;
        buf[blen] = 0;
        char *nl;
        while ((nl = strchr(buf, '\n')) != NULL) {
            *nl = 0;
            int act = 0, cmd = 0, nv = 0;
            float xn = 0.0f, yn = 0.0f;
            if (sscanf(buf, "n %d", &nv) == 1) {
                g_night_mode = nv ? 1 : 0;
            }
            pthread_mutex_lock(&g_sess_lock);
            live_sess_t *s = g_sess;
            if (s && s->active) {
                if (sscanf(buf, "t %d %f %f", &act, &xn, &yn) == 3) {
                    wc_airplay_send_touch(&s->ap, act, xn, yn);
                } else if (sscanf(buf, "c %d", &cmd) == 1) {
                    if (cmd == 5) wc_airplay_send_siri(&s->ap);
                    else if (cmd == 99) {
                        s->pending_req_ui = 1;
                        if (s->ap.ctrl_recording && s->ap.event_open && wc_airplay_send_request_ui(&s->ap) == 0) {
                            s->pending_req_ui = 0;
                        }
                    } else wc_airplay_send_knob(&s->ap, cmd);
                } else if (sscanf(buf, "n %d", &nv) == 1) {
                    wc_airplay_send_night_mode(&s->ap, g_night_mode);
                }
                check_hap_desync_locked(s);
            }
            pthread_mutex_unlock(&g_sess_lock);
            size_t rem = blen - (size_t)((nl - buf) + 1);
            memmove(buf, nl + 1, rem);
            blen = rem;
            buf[blen] = 0;
        }
        if (blen >= sizeof(buf) - 2) blen = 0;
    }
    close(fd);
    return NULL;
}

typedef struct {
    uint32_t out_max;
    uint16_t out_div;
    uint16_t out_rem;
    uint16_t out_align;
} ncm_tx_params_t;

/* Returns 1=claimed, 0=failed, -2=external config theft detected (abort immediately!) */
static int ncm_claim_if_retry(libusb_device_handle *h, int ifn, int expected_cfg,
                              int *detached_ifs, int *n_detached, int max_det)
{
    if (ifn < 0) return 0;
    for (int tries = 0; tries < 5 && g_running; tries++) {
        if (U.kernel_driver_active(h, ifn) == 1) {
            int dr = U.detach_kernel_driver(h, ifn);
            wc_log("ncm detach kernel driver if=%d try=%d rc=%d", ifn, tries + 1, dr);
            if (dr == 0 && detached_ifs && n_detached && *n_detached < max_det) {
                detached_ifs[(*n_detached)++] = ifn;
            }
        }
        int cr = U.claim_interface(h, ifn);
        if (cr == 0) return 1;
        int cur_cfg = -1;
        if (expected_cfg > 0 && U.get_configuration(h, &cur_cfg) == 0 && cur_cfg > 0 && cur_cfg != expected_cfg) {
            wc_log("EXTERNAL CONFIG THEFT during claim_interface(if=%d rc=%d): cur_cfg=%d != want=%d -> aborting retries",
                   ifn, cr, cur_cfg, expected_cfg);
            return -2;
        }
        wc_log("ncm claim_interface(if=%d) try=%d rc=%d", ifn, tries + 1, cr);
        usleep(200000);
    }
    return 0;
}

static int ncm_bringup_pair(libusb_device_handle *h, int expected_cfg, const cp_ncm_pair_t *p,
                            ncm_tx_params_t *tp, int *detached_ifs, int *n_detached, int max_det,
                            int *out_claimed_ctrl, int *out_claimed_data, int *out_alt_ok, int *out_theft)
{
    tp->out_max = MAX_USB_BULK;
    tp->out_div = 4;
    tp->out_rem = 0;
    tp->out_align = 4;
    int params_ok = 0;
    if (out_theft) *out_theft = 0;
    int cr_c = ncm_claim_if_retry(h, p->ctrl_if, expected_cfg, detached_ifs, n_detached, max_det);
    if (cr_c == -2) { *out_claimed_ctrl = 0; *out_claimed_data = 0; *out_alt_ok = 0; if (out_theft) *out_theft = 1; return -2; }
    *out_claimed_ctrl = (cr_c == 1) ? 1 : 0;
    int cr_d = ncm_claim_if_retry(h, p->data_if, expected_cfg, detached_ifs, n_detached, max_det);
    if (cr_d == -2) { *out_claimed_data = 0; *out_alt_ok = 0; if (out_theft) *out_theft = 1; return -2; }
    *out_claimed_data = (cr_d == 1) ? 1 : 0;
    /* CDC-NCM 1.0: establish alt=0 on data interface BEFORE negotiating NTB parameters */
    if (*out_claimed_data) {
        int a0 = U.set_interface_alt_setting(h, p->data_if, 0);
        if (a0 != 0) wc_log("CDC-NCM if=%d pre-negotiate alt=0 rc=%d", p->data_if, a0);
    }
    if (*out_claimed_ctrl) {
        uint8_t ntb[28];
        memset(ntb, 0, sizeof ntb);
        int nr = U.control_transfer(h, 0xA1, 0x80, 0, (uint16_t)p->ctrl_if, ntb, 28, 1500);
        if (nr >= 28) {
            uint16_t fmts    = rd_le16(ntb + 2);
            uint32_t inMax   = rd_le32(ntb + 4);
            uint32_t outMax  = rd_le32(ntb + 16);
            uint16_t outDiv  = rd_le16(ntb + 20);
            uint16_t outRem  = rd_le16(ntb + 22);
            uint16_t outAln  = rd_le16(ntb + 24);
            uint16_t outDgr  = rd_le16(ntb + 26);
            if (outMax >= 2048 && outMax < tp->out_max) tp->out_max = outMax;
            if (outDiv >= 1 && outDiv <= 64) tp->out_div = outDiv;
            if (outRem < tp->out_div) tp->out_rem = outRem;
            if (outAln >= 4 && outAln <= 64) tp->out_align = outAln;
            wc_log("CDC-NCM if=%d GET_NTB_PARAMETERS OK: fmts=0x%04x inMax=%u outMax=%u(clamped=%u) div=%u rem=%u align=%u maxDgr=%u",
                   p->ctrl_if, fmts, inMax, outMax, tp->out_max, outDiv, outRem, outAln, outDgr);
            uint32_t req_in = (inMax >= 2048 && inMax < MAX_USB_BULK) ? inMax : MAX_USB_BULK;
            uint8_t sz4[4];
            wr_le32(sz4, req_in);
            int sr = U.control_transfer(h, 0x21, 0x86, 0, (uint16_t)p->ctrl_if, sz4, 4, 1000);
            wc_log("CDC-NCM if=%d SET_NTB_INPUT_SIZE(%u) rc=%d", p->ctrl_if, req_in, sr);
            int pf = U.control_transfer(h, 0x21, 0x43, 0x000F, (uint16_t)p->ctrl_if, NULL, 0, 1000);
            if (pf < 0) {
                usleep(100000);
                pf = U.control_transfer(h, 0x21, 0x43, 0x000F, (uint16_t)p->ctrl_if, NULL, 0, 1000);
            }
            wc_log("CDC-NCM if=%d SET_ETHERNET_PACKET_FILTER(0x0F) rc=%d int_ep=0x%02x", p->ctrl_if, pf, p->int_ep);
            if (sr == 4) params_ok = 1;
        } else {
            wc_log("CDC-NCM if=%d GET_NTB_PARAMETERS failed rc=%d", p->ctrl_if, nr);
        }
    }
    *out_alt_ok = 0;
    if (*out_claimed_data && params_ok) {
        for (int tries = 0; tries < 3 && !(*out_alt_ok) && g_running; tries++) {
            int ar = U.set_interface_alt_setting(h, p->data_if, p->data_alt);
            if (ar == 0) {
                *out_alt_ok = 1;
                wc_log("CDC-NCM data if=%d alt=%d rc=0", p->data_if, p->data_alt);
                break;
            }
            wc_log("CDC-NCM data if=%d alt=%d try=%d rc=%d", p->data_if, p->data_alt, tries + 1, ar);
            usleep(150000);
        }
    }
    return (*out_claimed_ctrl && *out_claimed_data && params_ok && *out_alt_ok) ? 0 : -1;
}

static void ncm_teardown_pair(libusb_device_handle *h, int expected_cfg, const cp_ncm_pair_t *p,
                              int *claimed_ctrl, int *claimed_data)
{
    /* Verify configuration was not stolen (e.g. reset to cfg=2) before touching interfaces;
     * prevents kernel usbfs 'did not claim interface N before use' warning! */
    int cur_c = -1;
    int cfg_ok = (h && U.get_configuration(h, &cur_c) == 0 && cur_c == expected_cfg);
    if (*claimed_data) {
        if (cfg_ok) {
            (void)U.set_interface_alt_setting(h, p->data_if, 0);
            U.release_interface(h, p->data_if);
        }
        *claimed_data = 0;
    }
    if (*claimed_ctrl) {
        if (cfg_ok) {
            U.release_interface(h, p->ctrl_if);
        }
        *claimed_ctrl = 0;
    }
}

static int run_usb_carplay_session(wc_mfi_t *mfi)
{
    struct libusb_device_descriptor dd;
    char serial[128] = "", mser[32] = "";
    libusb_device_handle *h = open_apple_usb(NULL, serial, sizeof serial, &dd);
    if (!h) {
        g_w4_stall_retries = 0;
        wc_set_status("IDLE waiting for direct iPhone (05ac:1290..12af)");
        return 0;
    }
    wc_mask_serial(serial, mser, sizeof mser);
    /* Lock Apple bus dir + device node + /proc/dh_usb_port_reset BEFORE wIndex=4! */
    apple_lock_now(0);
    int orig_cfg = -1;
    U.get_configuration(h, &orig_cfg);
    wc_log("direct iPhone opened: %04x:%04x serial=%s orig_cfg=%d", dd.idVendor, dd.idProduct, mser, orig_cfg);
    wc_set_status("FOUND iPhone %04x:%04x cfg=%d", dd.idVendor, dd.idProduct, orig_cfg);

    /* Re-probe onboard MFi chip on iPhone connect if startup probe hit transient EIO (AppMediaPlayer contention / sleep) */
    if (!wc_mfi_is_ready(mfi) && probe_i2c_opt) {
        for (int mp = 0; mp < 3 && !wc_mfi_is_ready(mfi) && g_running; mp++) {
            wc_log("MFi not ready on connect -> retrying I2C probe (%d/3)", mp + 1);
            wc_mfi_probe_i2c(mfi);
            if (!wc_mfi_is_ready(mfi)) usleep(500000);
        }
    }

    /* NEVER enter diag_probe or send wIndex=4 in live mode when MFi is not ready!
     * (Sending wIndex=4 without MFi shows an unanswerable "Allow CarPlay" prompt on iPhone!) */
    int diag_probe = (probe_once || auth_only_opt);
    if (!wc_mfi_is_ready(mfi) && !diag_probe) {
        wc_log("MFi I2C/SW not ready -> skipping wIndex=4 switch (will retry in 3s)");
        wc_set_status("RETRY_MFI iPhone=%04x:%04x", dd.idVendor, dd.idProduct);
        U.close(h);
        for (int w = 0; w < 30 && g_running; w++) usleep(100000);
        return 0;
    }

    uint8_t cur_mode[4];
    memset(cur_mode, 0, sizeof cur_mode);
    int rm = U.control_transfer(h, 0xC0, 0x45, 0, 0, cur_mode, 4, 1000);
    wc_log("apple mode query (0xC0/0x45) rc=%d bytes=%02x %02x %02x %02x", rm, cur_mode[0], cur_mode[1], cur_mode[2], cur_mode[3]);

    cp_usb_cfg_t cfg;
    int already_cp = (scan_apple_configs(U.get_device(h), &dd, orig_cfg, &cfg) == 0);
    int switched_w4 = 0;
    int detached_ifs[6] = { -1, -1, -1, -1, -1, -1 };
    int n_detached = 0;

    if (!already_cp) {
        uint8_t st = 0xff;
        wc_set_status("SWITCH_W4 sending 0xC0/0x52 wIndex=4");
        int rs = U.control_transfer(h, 0xC0, 0x52, 0x0000, 0x0004, &st, 1, 2000);
        wc_log("apple CarPlay mode switch (0xC0/0x52 wIndex=4) rc=%d status=0x%02x", rs, st);
        U.close(h);
        h = NULL;

        /* Explicit rejection (st != 0) OR USB STALL (rc == -9, iOS USB Restricted Mode when locked) */
        if (rs >= 1 && st != 0) {
            wc_log("CarPlay switch wIndex=4 explicitly rejected (st=0x%02x); stopping safely", st);
            restore_stock_udev_if_auth_only();
            wc_set_status("PROBE_DONE wIndex=4 rejected st=0x%02x", st);
            return 1;
        }
        if (rs == -9) {
            if (probe_once || ++g_w4_stall_retries > 12) {
                wc_log("iPhone USB STALL (rc=-9) on wIndex=4 persisted (%d attempts) -> stopping safely (replug after unlock)", g_w4_stall_retries);
                g_w4_stall_retries = 0;
                restore_stock_udev_if_auth_only();
                wc_set_status("UNLOCK_PHONE_TIMEOUT");
                return 1;
            }
            wc_log("iPhone returned USB STALL (rc=-9) on wIndex=4: iOS USB Restricted Mode -> unlock screen (retry %d/12 in 5s)", g_w4_stall_retries);
            wc_set_status("UNLOCK_PHONE");
            for (int w = 0; w < 50 && g_running; w++) usleep(100000);
            return 0; /* Auto-retry up to 12 times (~60s) once user unlocks iPhone! */
        }
        g_w4_stall_retries = 0;
        switched_w4 = 1;

        int opened_after_w4 = 0;
        int sysfs_seen = 0;
        /* Fast 80ms poll up to 30s elapsed so user has time to tap "Allow CarPlay" on iPhone,
         * refreshing libusb context every 2.0s whenever sysfs sees the phone but libusb does not! */
        uint64_t w4_t0 = wc_mono_ms();
        uint64_t last_diag_ms = 0;
        while (g_running) {
            uint64_t el = wc_mono_ms() - w4_t0;
            if (el >= 30000ULL) break;
            usleep(80000);
            /* Re-assert 0700 bus dir & 0600 new Apple node immediately on every re-enum tick! */
            apple_lock_now(0);
            el = wc_mono_ms() - w4_t0;
            int do_diag = (el >= 1000ULL && (last_diag_ms == 0 || (el - last_diag_ms >= 2000ULL)));
            if (do_diag) last_diag_ms = el;
            h = open_apple_usb_ex(serial, NULL, 0, &dd, do_diag);
            if (!h) {
                if (do_diag) {
                    char sinfo[256];
                    int sp = sysfs_apple_info(sinfo, sizeof sinfo);
                    if (sp) {
                        sysfs_seen = 1;
                        wc_log("post-w4 wait %llums: %s (libusb miss -> refreshing ctx)",
                               (unsigned long long)el, sinfo);
                        usb_reinit_ctx();
                        h = open_apple_usb_ex(serial, NULL, 0, &dd, 1);
                    } else {
                        wc_log("post-w4 wait %llums: iPhone not in sysfs", (unsigned long long)el);
                        if (el >= 10000ULL) break; /* Gone from sysfs >=10s -> stop waiting */
                    }
                }
                if (!h) continue;
            }
            opened_after_w4 = 1;
            int ac = -1;
            U.get_configuration(h, &ac);
            if (scan_apple_configs(U.get_device(h), &dd, ac, &cfg) == 0) {
                already_cp = 1;
                break;
            }
            U.close(h);
            h = NULL;
        }
        if (!already_cp) {
            char sinfo[256];
            int sp = sysfs_apple_info(sinfo, sizeof sinfo);
            wc_log("post-w4 result: opened=%d sysfs_seen=%d sysfs_now=%d (%s) running=%d",
                   opened_after_w4, sysfs_seen, sp, sp ? sinfo : "none", g_running);
        }
    }

    if (!h || !already_cp) {
        wc_log("CarPlay config bring-up failed after wIndex=4 (h=%p already_cp=%d running=%d)", (void *)h, already_cp, g_running);
        restore_stock_udev_if_auth_only();
        if (switched_w4 || h) handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
        if (h) U.close(h);
        wc_set_status("PROBE_DONE no CarPlay config matched");
        return 1;
    }

    g_w4_stall_retries = 0;
    /* Lock newly enumerated node and PROVE uid=500 AppMediaPlayer is blocked before set_configuration(5)! */
    apple_lock_now(1);
    if (switched_w4 && !g_lock_proven && !probe_once) {
        wc_log("WARN: uid=500 USB lock NOT proven -> holding 16s in cfg=2 fallback before set_configuration(%d)", cfg.cfg_val);
        for (int w = 0; w < 160 && g_running; w++) usleep(100000);
        apple_lock_now(1);
    }
    populate_ncm_pair_strings(h, &cfg);
    wc_log("MATCHED CarPlay config=%d (mux_if=%d in=0x%02x out=0x%02x; ncm_pair=%d/%d ctrl=%d data=%d alt=%d in=0x%02x out=0x%02x)",
           cfg.cfg_val, cfg.mux_if, cfg.mux_in, cfg.mux_out,
           cfg.active_ncm, cfg.num_ncm_pairs,
           cfg.ncm_ctrl_if, cfg.ncm_data_if, cfg.ncm_data_alt, cfg.ncm_in, cfg.ncm_out);

    /* Suppress kernel cdc_ncm autoload (mccicdcncm_net/usb0) STRICTLY across set_configuration -> interface claims! */
    usb_set_autoprobe(0);
    detach_active_config_drivers(h);
    int ver_cfg = -1;
    U.get_configuration(h, &ver_cfg);
    if (ver_cfg != cfg.cfg_val) {
        int sc = U.set_configuration(h, cfg.cfg_val);
        U.get_configuration(h, &ver_cfg);
        detach_active_config_drivers(h);
        wc_log("set_configuration(%d) rc=%d verified_cfg=%d", cfg.cfg_val, sc, ver_cfg);
    } else {
        wc_log("already in CarPlay configuration=%d (skipping redundant set_configuration)", ver_cfg);
    }

    if (ver_cfg != cfg.cfg_val) {
        usb_set_autoprobe(1);
        wc_set_status("SET_CFG_FAIL want=%d got=%d", cfg.cfg_val, ver_cfg);
        handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
        U.close(h);
        if (ver_cfg > 0 && g_running && ++g_cfg_theft_retries <= 3) {
            wc_log("set_configuration mismatch (want=%d got=%d) -> scheduling clean retry (%d/3)",
                   cfg.cfg_val, ver_cfg, g_cfg_theft_retries);
            for (int w = 0; w < 15 && g_running; w++) usleep(100000);
            return 0;
        }
        return 1;
    }

    int bringup_theft = 0;
    int mux_rc = ncm_claim_if_retry(h, cfg.mux_if, cfg.cfg_val, detached_ifs, &n_detached, 6);
    if (mux_rc == -2) bringup_theft = 1;
    int claimed_mux = (mux_rc == 1) ? 1 : 0;
    wc_log("usbmux if=%d claimed=%d (in=0x%02x out=0x%02x)", cfg.mux_if, claimed_mux, cfg.mux_in, cfg.mux_out);

    ncm_tx_params_t tp = { MAX_USB_BULK, 4, 0, 4 };
    int claimed_ctrl = 0, claimed_data = 0, alt_ok = 0;
    int claimed_alt_ctrl = 0, claimed_alt_data = 0;
    if (!bringup_theft) {
        int brc = ncm_bringup_pair(h, cfg.cfg_val, &cfg.ncm_pairs[cfg.active_ncm], &tp, detached_ifs, &n_detached, 6,
                                   &claimed_ctrl, &claimed_data, &alt_ok, &bringup_theft);
        if (brc != -2 && (!claimed_ctrl || !claimed_data || !alt_ok) && cfg.num_ncm_pairs > 1) {
            wc_log("NCM pair[%d] bring-up failed (ctrl=%d data=%d alt=%d) -> trying alternate pair[%d]",
                   cfg.active_ncm, claimed_ctrl, claimed_data, alt_ok, 1 - cfg.active_ncm);
            ncm_teardown_pair(h, cfg.cfg_val, &cfg.ncm_pairs[cfg.active_ncm], &claimed_ctrl, &claimed_data);
            cfg.active_ncm = 1 - cfg.active_ncm;
            sync_active_ncm_fields(&cfg);
            (void)ncm_bringup_pair(h, cfg.cfg_val, &cfg.ncm_pairs[cfg.active_ncm], &tp, detached_ifs, &n_detached, 6,
                                   &claimed_ctrl, &claimed_data, &alt_ok, &bringup_theft);
        }
        /* Reserve unused alternate NCM pair at alt=0 so kernel cdc_ncm never attaches usb0 to it! */
        if (!bringup_theft && claimed_ctrl && claimed_data && alt_ok && cfg.num_ncm_pairs > 1) {
            const cp_ncm_pair_t *altp = &cfg.ncm_pairs[1 - cfg.active_ncm];
            int ac = ncm_claim_if_retry(h, altp->ctrl_if, cfg.cfg_val, detached_ifs, &n_detached, 6);
            int ad = (ac == -2) ? -2 : ncm_claim_if_retry(h, altp->data_if, cfg.cfg_val, detached_ifs, &n_detached, 6);
            if (ac == -2 || ad == -2) {
                bringup_theft = 1;
            } else {
                if (ac == 1) claimed_alt_ctrl = 1;
                if (ad == 1) {
                    claimed_alt_data = 1;
                    int a0r = U.set_interface_alt_setting(h, altp->data_if, 0);
                    if (a0r != 0) {
                        int cur_c = -1;
                        if (U.get_configuration(h, &cur_c) == 0 && cur_c > 0 && cur_c != cfg.cfg_val)
                            bringup_theft = 1;
                        wc_log("WARN: alternate NCM data if=%d alt=0 rc=%d cur_cfg=%d", altp->data_if, a0r, cur_c);
                    }
                }
                wc_log("NCM reserved alternate pair[%d] (ctrl=%d:%d data=%d:%d alt=0) to block kernel cdc_ncm",
                       1 - cfg.active_ncm, altp->ctrl_if, claimed_alt_ctrl, altp->data_if, claimed_alt_data);
            }
        }
    }
    usb_set_autoprobe(1);
    uint32_t ntb_out_max = tp.out_max;

    int retry_without_replug = 0;
    if (probe_once || diag_probe || auth_only_opt) {
        /* Safe auth/protocol probe: run lockdownd + com.apple.carkit.service + iAP2 Auth & Ident (NO unencrypted AirPlay audio!), then hand back wIndex=0! */
        int lrc = -1, link_up = 0, auth_ok = 0, ident_ok = 0, ident_lvl = 0, stream_err = 0, post_done = 0;
        if (claimed_mux && cfg.mux_in && cfg.mux_out) {
            live_sess_t psess;
            memset(&psess, 0, sizeof psess);
            psess.h = h;
            psess.cfg = cfg;
            psess.mfi = mfi;
            snprintf(psess.serial, sizeof psess.serial, "%s", serial);
            wc_mux_init(&psess.mux, live_mux_usb_wr, live_mux_usb_rd, &psess, &psess.abort);
            wc_iap2_init(&psess.iap2, mfi, live_iap2_tx, &psess, live_hud_emit, NULL);
            int cport = 0, cssl = 0;
            lrc = wc_lockdown_start_carkit(&psess.mux, lockdown_dir, serial, &cport, &cssl);
            wc_log("auth-probe lockdownd StartService(carkit) rc=%d port=%d ssl=%d", lrc, cport, cssl);
            if (lrc == 0 && cport > 0 && wc_mux_tcp_connect(&psess.mux, (uint16_t)cport) == 0) {
                if (!cssl || wc_mux_tls_upgrade(&psess.mux, lockdown_dir) == 0) {
                    static const uint8_t iap2_detect[6] = { 0xFF, 0x55, 0x02, 0x00, 0xEE, 0x10 };
                    uint8_t tmp[4096];
                    if (wc_mux_stream_write(&psess.mux, iap2_detect, sizeof iap2_detect) == 0) {
                        int dr = wc_mux_stream_read(&psess.mux, tmp, sizeof tmp, 2000);
                        wc_log("auth-probe iAP2 Detect reply: %d bytes (%02x %02x)", dr, dr > 0 ? tmp[0] : 0, dr > 1 ? tmp[1] : 0);
                    }
                    wc_iap2_send_syn(&psess.iap2);
                    wc_buf_t rxbuf = { NULL, 0, 0 };
                    uint64_t t_start = wc_mono_ms();
                    uint64_t end_ms = t_start + 15000;
                    uint64_t post_ident_end = 0;
                    int syn_retried = 0;
                    while (g_running && wc_mono_ms() < end_ms) {
                        uint64_t now = wc_mono_ms();
                        if (!psess.iap2.link_up && !syn_retried && (now - t_start >= 3000)) {
                            wc_log("auth-probe retrying iAP2 SYN (no SYN+ACK after 3s)");
                            wc_iap2_send_syn(&psess.iap2);
                            syn_retried = 1;
                        }
                        int r = wc_mux_stream_read(&psess.mux, tmp, sizeof tmp, 250);
                        if (r < 0) { wc_log("auth-probe iAP2 stream closed (r=%d)", r); stream_err = 1; break; }
                        if (r > 0 && wc_iap2_feed_stream(&psess.iap2, &rxbuf, tmp, (size_t)r) != 0) {
                            wc_log("auth-probe iAP2 finished/stopped (auth_ok=%d ident_ok=%d)", psess.iap2.auth_ok, psess.iap2.ident_ok);
                            stream_err = 1;
                            break;
                        }
                        if (psess.iap2.auth_ok && psess.iap2.ident_ok) {
                            if (post_ident_end == 0) post_ident_end = wc_mono_ms() + 2000;
                            if (wc_mono_ms() >= post_ident_end) { post_done = 1; break; }
                        }
                    }
                    wc_buf_free(&rxbuf);
                    link_up = psess.iap2.link_up;
                    auth_ok = psess.iap2.auth_ok;
                    ident_ok = psess.iap2.ident_ok;
                    ident_lvl = psess.iap2.ident_level;
                    wc_log("auth-probe SUMMARY: link_up=%d auth_ok=%d ident_ok=%d level=%d post_done=%d stream_err=%d",
                           link_up, auth_ok, ident_ok, ident_lvl, post_done, stream_err);
                }
            }
            wc_mux_close(&psess.mux);
        }
        live_hud_emit(NULL, "reset\n");
        if (auth_ok && ident_ok && post_done && !stream_err) {
            wc_set_status("PROBE_OK cfg=%d ntb=%u mfi=%d level=%d", cfg.cfg_val, ntb_out_max, wc_mfi_is_ready(mfi), ident_lvl);
        } else {
            wc_set_status("PROBE_FAIL mux=%d lrc=%d link=%d auth=%d ident=%d post=%d err=%d mfi=%d",
                          claimed_mux, lrc, link_up, auth_ok, ident_ok, post_done, stream_err, wc_mfi_is_ready(mfi));
        }
    } else if (!bringup_theft && wc_mfi_is_ready(mfi) && claimed_ctrl && claimed_data && alt_ok) {
        /* Live Userspace CDC-NCM + IPv6 + mDNS + AirPlay + usbmux/iAP2 HUD Session */
        live_sess_t *sess = calloc(1, sizeof *sess);
        cp_profile_t cp_prof = { 0, 0 };
        if (sess) {
            sess->h = h;
            sess->cfg = cfg;
            snprintf(sess->serial, sizeof sess->serial, "%s", serial);
            sess->mfi = mfi;
            sess->rtsp_conn_id = -1;
            sess->event_conn_id = -1;
            sess->video_conn_id = -1;
            sess->ctrl_conn_id = -1;
            static const uint8_t hu_mac[6] = { 0x02, 0x44, 0x48, 0x20, 0x15, 0x01 };
            /* The iPhone names the host-side MAC of each NCM function. Use it on the link (and so in our
             * fe80:: address) and as the 0x4301 device identifier, or it cannot tell which link we mean. */
            const cp_ncm_pair_t *ap = &cfg.ncm_pairs[cfg.active_ncm];
            const uint8_t *link_mac = ap->has_host_mac ? ap->host_mac : hu_mac;
            wc_log("NCM host MAC %02x:%02x:%02x:%02x:%02x:%02x (%s)", link_mac[0], link_mac[1], link_mac[2],
                   link_mac[3], link_mac[4], link_mac[5], ap->has_host_mac ? "iMACAddress" : "WARN: built-in fallback");
            wc_ncm_init(&sess->ncm, link_mac, ntb_out_max,
                        live_ncm_usb_tx, sess, live_ncm_tcp_rx, sess, live_ncm_udp_rx, sess);
            wc_ncm_set_tx_params(&sess->ncm, tp.out_max, tp.out_div, tp.out_rem, tp.out_align);
            sess->ncm.tcp_evt = live_ncm_tcp_evt;
            sess->ncm.tcp_evt_ctx = sess;
            sess->ncm.ctrl_srv_cb = live_ncm_ctrl_srv_cb;
            sess->ncm.ctrl_srv_ctx = sess;
            wc_airplay_init(&sess->ap, disp_w, disp_h, disp_fps, disp_dpi, mfi,
                            live_ap_tx, sess, live_video_cb, NULL, live_audio_cb, &sess->ap);
            char link_id[18];
            snprintf(link_id, sizeof link_id, "%02x:%02x:%02x:%02x:%02x:%02x", link_mac[0], link_mac[1], link_mac[2],
                     link_mac[3], link_mac[4], link_mac[5]);
            cp_prof = cp_profile_of(cp_profile_load(), cp_try_get());
            wc_hap_set_profile(&sess->ap.hap, cp_prof.gen, cp_prof.v2, link_id);
            wc_log("CarPlay attempt %d/%d: identity #%u pi=..%s deviceID=%s srcvers=%s features=0x%llx",
                   cp_try_get() + 1, CP_TRY_MAX, cp_prof.gen, sess->ap.hap.acc_pi + 32, sess->ap.hap.acc_dev,
                   sess->ap.hap.srcvers, (unsigned long long)sess->ap.hap.features);
            if (wc_airplay_set_store_dir(&sess->ap, lockdown_dir) != 0) {
                wc_log("ERROR: HAP identity store bind failed (%s) -> aborting session to prevent key mismatch", lockdown_dir);
                wc_airplay_free(&sess->ap);
                free(sess);
                sess = NULL;
            }
        }
        if (sess) {
            wc_ncm_set_hap_identity(&sess->ncm, sess->ap.hap.acc_ltpk, sess->ap.hap.acc_pi);
            snprintf(sess->ncm.hap_dev, sizeof sess->ncm.hap_dev, "%s", sess->ap.hap.acc_dev);
            snprintf(sess->ncm.hap_srcvers, sizeof sess->ncm.hap_srcvers, "%s", sess->ap.hap.srcvers);
            sess->ncm.hap_features = sess->ap.hap.features;
            sess->ap.event_tx_fn = live_ap_event_tx;
            sess->ap.event_tx_ctx = sess;
            sess->ap.udp_tx_fn = live_ap_udp_tx;
            sess->ap.udp_tx_ctx = sess;
            sess->ap.mic_ctl_fn = live_mic_ctl;
            sess->ap.mic_ctl_ctx = sess;
            sess->ap.bt_audio_only = bt_audio_opt;
            sess->ap.night_mode = g_night_mode;
            sess->active = 1;
            sess->abort = 0;

            pthread_mutex_lock(&g_sess_lock);
            g_sess = sess;
            pthread_mutex_unlock(&g_sess_lock);

            pthread_t iap2_th, mic_th;
            int iap2_started = 0, mic_started = 0;
            if (claimed_mux && cfg.mux_in && cfg.mux_out) {
                if (pthread_create(&iap2_th, NULL, iap2_control_thread, sess) == 0)
                    iap2_started = 1;
            }
            if (mic_cmd && mic_cmd[0]) {
                if (pthread_create(&mic_th, NULL, mic_uplink_thread, sess) == 0)
                    mic_started = 1;
            }

            wc_log("NCM+iAP2 session started: CDC-NCM/IPv6 (int=0x%02x) + mDNS(:5353) + AirPlay/HAP(:7000/:7001) + iAP2(%d) + mic(%d) bt_audio=%d",
                   cfg.ncm_int_ep, iap2_started, mic_started, bt_audio_opt);
            wc_set_status("NCM_READY cfg=%d iap2=%d mic=%d", cfg.cfg_val, iap2_started, mic_started);

            uint64_t ncm_start_ms = wc_mono_ms();
            uint64_t last_mdns = 0;
            uint64_t link_up_t0 = 0;
            uint64_t ident_ok_ms = 0;
            int link_down_explicit = 0;
            int mdns_burst_idx = 0;
            static const uint16_t mdns_burst_offs[4] = { 0, 150, 400, 900 };
            uint64_t last_timing = ncm_start_ms;
            uint64_t last_int_poll = 0;
            uint64_t last_kf_ms = 0;
            uint64_t last_kf_try_ms = 0;
            uint64_t last_lock_ms = ncm_start_ms;
            uint64_t last_wait_diag_ms = ncm_start_ms;
            uint64_t first_rx_ms = 0;
            uint32_t tx_err_at_first_rx = 0;
            int warned_no_ntb = 0;
            int in_err_logs = 0;
            int mdns_fail_streak = 0;
            int cp_recorded = 0, cp_gave_up = 0, vid_seen = 0;
            uint64_t cp_closed_ms = 0, cp_opened_ms = 0;
            int cp_first_pair = 0;
            const char *exit_reason = "signal";
            uint8_t rxbuf[MAX_USB_BULK];
            size_t rx_used = 0;
            int rx_idle_slices = 0;
            uint8_t intbuf[64];
            int errs = 0;
            while (g_running && errs < 20) {
                int xfer = 0;
                int br = U.bulk_transfer(h, cfg.ncm_in, rxbuf + rx_used, (int)(sizeof(rxbuf) - rx_used), &xfer, 40);
                if (br == 0 || br == -7) {
                    if (xfer > 0) {
                        errs = 0;
                        rx_idle_slices = 0;
                        rx_used += (size_t)xfer;
                    } else if (rx_used > 0 && ++rx_idle_slices >= 5) {
                        /* Drop abandoned partial transfer after >200ms idle so next NTH16 aligns cleanly */
                        rx_used = 0;
                        rx_idle_slices = 0;
                    }
                    /* Consume complete NTB16 blocks (short-packet completion, validated wBlockLength, or 16KB full) */
                    while (rx_used > 0) {
                        size_t blk = 0;
                        if (rx_used >= 12 && rd_le32(rxbuf) == 0x484D434EU) {
                            uint16_t wbl = rd_le16(rxbuf + 8);
                            if (wbl >= 12 && wbl <= sizeof(rxbuf)) {
                                if (rx_used >= (size_t)wbl) blk = (size_t)wbl;
                                else if (br == 0) blk = rx_used; /* Short packet ended NTB early */
                            } else if (wbl == 0 && (br == 0 || rx_used == sizeof(rxbuf))) {
                                blk = rx_used;
                            } else if (wbl > sizeof(rxbuf) || (wbl > 0 && wbl < 12)) {
                                blk = rx_used; /* Let wc_ncm_on_ntb log & discard malformed header */
                            }
                        } else if (br == 0 || rx_used == sizeof(rxbuf)) {
                            blk = rx_used;
                        }
                        if (blk == 0) break; /* Partial multi-packet NTB on 40ms slice boundary -> read rest next! */
                        pthread_mutex_lock(&g_sess_lock);
                        wc_ncm_on_ntb(&sess->ncm, rxbuf, blk);
                        check_hap_desync_locked(sess);
                        pthread_mutex_unlock(&g_sess_lock);
                        if (blk >= rx_used) {
                            rx_used = 0;
                        } else {
                            memmove(rxbuf, rxbuf + blk, rx_used - blk);
                            rx_used -= blk;
                        }
                    }
                } else {
                    rx_used = 0;
                    rx_idle_slices = 0;
                    errs++;
                    int cur_cfg = -1;
                    U.get_configuration(h, &cur_cfg);
                    if (cur_cfg > 0 && cur_cfg != cfg.cfg_val) {
                        wc_log("EXTERNAL CONFIG THEFT DETECTED (br=%d errs=%d cur_cfg=%d != want=%d) -> aborting for clean re-init",
                               br, errs, cur_cfg, cfg.cfg_val);
                        exit_reason = "config_theft";
                        break;
                    }
                    if (++in_err_logs <= 5) {
                        wc_log("NCM bulk-IN error br=%d ep=0x%02x (pair=%d errs=%d cur_cfg=%d want_cfg=%d)",
                               br, cfg.ncm_in, cfg.active_ncm, errs, cur_cfg, cfg.cfg_val);
                    }
                    if (br == -4) {
                        wc_log("NCM device disconnected (br=-4) -> ending session");
                        exit_reason = "usb_disconnected";
                        break;
                    }
                    if (br == -9 && U.clear_halt) {
                        int chr = U.clear_halt(h, cfg.ncm_in);
                        wc_log("NCM clear_halt(0x%02x) rc=%d", cfg.ncm_in, chr);
                    }
                    usleep(50000);
                }
                uint64_t now = wc_mono_ms();
                /* Keep Apple USB node locked every 250ms for first 20s in case late udev change fires */
                if ((now - ncm_start_ms < 20000ULL) && (now - last_lock_ms >= 250ULL)) {
                    apple_lock_now(0);
                    last_lock_ms = now;
                }
                /* Drain CDC-NCM Interrupt EP only when Bulk-IN is idle OR every 250ms (zero stall during video!) */
                if (cfg.ncm_int_ep && ((br == -7 && xfer == 0) || (now - last_int_poll >= 250))) {
                    int ix = 0;
                    /* The iPhone may hold bulk-OUT closed until its link notifications are read, and it offers them only
                     * once per polling interval: wait longer until the link is up, then keep the 5ms poll for video */
                    unsigned int_tmo = (sess->ncm.rx_ntb_cnt == 0 && !sess->ncm_link_up) ? 150U : 5U;
                    int ir = U.interrupt_transfer(h, cfg.ncm_int_ep, intbuf, (int)sizeof intbuf, &ix, int_tmo);
                    last_int_poll = now;
                    if (ir == 0 && ix >= 8) {
                        uint16_t wval = rd_le16(intbuf + 2);
                        uint16_t widx = rd_le16(intbuf + 4);
                        uint16_t wlen = rd_le16(intbuf + 6);
                        wc_log("CDC-NCM INT notify (%dB): type=0x%02x notif=0x%02x wVal=%u wIdx=%u wLen=%u",
                               ix, intbuf[0], intbuf[1], wval, widx, wlen);
                        if (intbuf[0] == 0xA1 && intbuf[1] == 0x00 &&
                            (widx == (uint16_t)cfg.ncm_ctrl_if || widx == (uint16_t)cfg.ncm_data_if)) {
                            int was_up = sess->ncm_link_up;
                            sess->ncm_link_up = (wval == 1) ? 1 : 0;
                            if (wval == 1) {
                                link_down_explicit = 0;
                                if (!was_up) {
                                    link_up_t0 = now;
                                    mdns_burst_idx = 0;
                                    last_mdns = 0;
                                }
                            } else {
                                link_down_explicit = 1;
                                link_up_t0 = 0;
                                mdns_burst_idx = 0;
                            }
                        }
                    }
                }
                if (ident_ok_ms == 0 && sess->iap2.ident_ok) ident_ok_ms = now;
                if (link_up_t0 == 0 && !link_down_explicit &&
                    (sess->ncm_link_up || sess->ncm.rx_ntb_cnt > 0 ||
                     (ident_ok_ms != 0 && (now - ident_ok_ms >= 2000ULL)))) {
                    link_up_t0 = now;
                    mdns_burst_idx = 0;
                }
                /* Reclaim leaked outbound _carplay-ctrl._tcp SYN slot after 5s & drive TCP RTO retransmissions */
                pthread_mutex_lock(&g_sess_lock);
                wc_ncm_tcp_tick(&sess->ncm, now);
                if (sess->ctrl_conn_id >= 0 && sess->ctrl_conn_id < WC_NCM_MAX_TCP) {
                    wc_tcp_conn_t *cc = &sess->ncm.conns[sess->ctrl_conn_id];
                    if (!cc->established && cc->created_ms != 0 && (now - cc->created_ms >= 5000)) {
                        wc_log("CarPlay ctrl outbound SYN timed out (5s, cid=%d) -> closing slot", sess->ctrl_conn_id);
                        wc_ncm_tcp_close(&sess->ncm, sess->ctrl_conn_id);
                        sess->ctrl_conn_id = -1;
                    }
                }
                int streaming_now = sess->ap.streaming;
                if (sess->rtsp_conn_id >= 0 || sess->ncm.rtsp_hs_cnt == 0) cp_closed_ms = 0;
                else if (cp_closed_ms == 0) cp_closed_ms = now;
                int cp_due = !cp_gave_up &&
                    cp_next_try_due(now, sess->cp_start_last_ms, sess->cp_start_repeated, sess->ncm.tx_ok_cnt > 0,
                                    sess->ncm.rtsp_hs_cnt, cp_recorded || streaming_now, cp_closed_ms,
                                    sess->ap.hap.num_peers == 0);
                uint32_t cp_hs = sess->ncm.rtsp_hs_cnt;
                if (sess->ap.video_configured) vid_seen = 1;
                int cp_unpaired = (sess->ap.hap.num_peers == 0);
                if (cp_hs > 0 && cp_opened_ms == 0) cp_opened_ms = now;
                /* also when one more iPhone is being paired */
                int cp_pairing = cp_unpaired || sess->ap.hap.srp_state != 0;
                if (cp_pairing && cp_first_pair == 0) cp_first_pair = 1;
                else if (!cp_pairing && cp_first_pair == 1) {       /* paired just now: the time for the rest starts here */
                    cp_first_pair = 2;          /* once per connection */
                    if (cp_opened_ms) cp_opened_ms = now;
                }
                int cp_hung = !cp_gave_up && !cp_recorded && !streaming_now && cp_stalled(now, cp_opened_ms, cp_pairing, 0);
                pthread_mutex_unlock(&g_sess_lock);
                if (streaming_now && !cp_recorded) {
                    cp_recorded = 1;
                    cp_opened_ms = now;         /* it works: the time for the picture starts here */
                    wc_log("CarPlay attempt %d/%d WORKED (identity #%u srcvers=%s) -> used first from now on",
                           cp_try_get() + 1, CP_TRY_MAX, cp_prof.gen, sess->ap.hap.srcvers);
                    cp_profile_save(cp_prof);
                    cp_try_set(0);
                }
                if (vid_seen && split_retry) {
                    wc_log("nav split: this connection works without it");
                    if (split_retry == 2) split_off_note();
                    split_retry = 0;
                }
                int split_hung = bt_audio_opt == 2 && !vid_seen && cp_stalled(now, cp_opened_ms, cp_pairing, 1);
                if (split_hung || split_failed(cp_hs, vid_seen, now, cp_closed_ms, cp_unpaired)) {
                    wc_log("nav split: the iPhone %s -> connecting again without it",
                           split_hung ? "opened AirPlay but sent no picture" : "closed AirPlay before the picture");
                    bt_audio_opt = 1;
                    split_retry = 2;
                    exit_reason = "no_airplay";
                    break;
                }
                if (cp_due || cp_hung) {
                    int next = cp_try_get() + 1;
                    wc_log("CarPlay attempt %d/%d FAILED: %s", next, CP_TRY_MAX,
                           cp_hung && !cp_due ? "iPhone opened :7000 but never got to RECORD" :
                           cp_hs ? "iPhone closed :7000 before RECORD" : "iPhone never opened :7000");
                    if (next < CP_TRY_MAX) {
                        cp_try_set(next);
                        exit_reason = "no_airplay";
                        break;
                    }
                    cp_gave_up = 1;
                    cp_try_set(0);
                    wc_log("CarPlay: all %d attempts failed; staying connected until the next plug-in", CP_TRY_MAX);
                }
                if (first_rx_ms == 0 && sess->ncm.rx_ntb_cnt > 0) {
                    first_rx_ms = now;
                    tx_err_at_first_rx = sess->ncm.tx_err_cnt;
                }
                if (first_rx_ms != 0 && (now - first_rx_ms >= 2000ULL) &&
                    sess->ncm.tx_ok_cnt == 0 && (sess->ncm.tx_err_cnt - tx_err_at_first_rx) >= 10) {
                    wc_log("NCM OUT pipe stalled (rx_ntb=%u tx_ok=0 post_rx_tx_err=%u) -> resetting Apple USB for clean retry",
                           sess->ncm.rx_ntb_cnt, sess->ncm.tx_err_cnt - tx_err_at_first_rx);
                    exit_reason = "out_stalled";
                    break;
                }
                /* Release plughw:0,0 & MICOM 0x70 speaker mix after 2s audio silence so OEM Navi voice works! */
                if (bt_audio_opt == 2 && sess->ap.split_main_seen) {
                    /* Music or Siri moved to the cable: this connection plays them, the next one is all Bluetooth again */
                    bt_audio_opt = 1;
                    split_off_note();
                }
                int aud_idle = 0;
                pthread_mutex_lock(&g_aud.lock);
                if ((g_aud.fd >= 0 || g_mix_on) && g_aud_last_ms != 0 && (now - g_aud_last_ms >= 2000)) {
                    aud_idle = 1;
                }
                pthread_mutex_unlock(&g_aud.lock);
                if (aud_idle) {
                    pipe_close(&g_aud);
                    mix_set(0);
                } else if (g_mix_off_pending) {
                    mix_set(0);
                }
                if (g_vid_close_pend) {
                    g_vid_close_pend = 0;
                    vid_signal_session_close();
                }
                int wait_idr_now = 0;
                pthread_mutex_lock(&g_vq_lock);
                if (streaming_now && g_video_shown && !g_vid_hide_req && !g_vid_pipe_open && !g_vid_prewarm_req) {
                    /* Signal async vid_writer_thread to pre-warm decoder (NEVER fork in NCM RX loop!) */
                    g_vid_prewarm_req = 1;
                    pthread_cond_signal(&g_vq_cond);
                }
                wait_idr_now = (g_video_shown && g_wait_idr);
                pthread_mutex_unlock(&g_vq_lock);
                if ((g_need_kf && (now - last_kf_try_ms >= 300)) || (wait_idr_now && (now - last_kf_ms >= 1500))) {
                    last_kf_try_ms = now;
                    pthread_mutex_lock(&g_sess_lock);
                    if (sess->ap.video_configured && wc_airplay_send_force_keyframe(&sess->ap) == 0) {
                        g_need_kf = 0;
                        last_kf_ms = now;
                    }
                    check_hap_desync_locked(sess);
                    pthread_mutex_unlock(&g_sess_lock);
                }
                /* Deliver queued user activation requestUI (c 99) once RECORD + :7001 event channel are ready */
                if (sess->pending_req_ui) {
                    pthread_mutex_lock(&g_sess_lock);
                    if (sess->pending_req_ui && sess->ap.ctrl_recording && sess->ap.event_open) {
                        if (wc_airplay_send_request_ui(&sess->ap) == 0) {
                            sess->pending_req_ui = 0;
                        }
                        check_hap_desync_locked(sess);
                    }
                    pthread_mutex_unlock(&g_sess_lock);
                }
                /* Reset fault retry budget once a session proves >=30s of healthy bidirectional NCM traffic */
                if (g_cfg_theft_retries > 0 && first_rx_ms != 0 && sess->ncm.tx_ok_cnt > 0 &&
                    (now - first_rx_ms >= 30000ULL)) {
                    g_cfg_theft_retries = 0;
                }
                /* Per-10s complete NCM RX frame-accounting summary while waiting for RTSP :7000 */
                if (sess->rtsp_conn_id < 0 && (now - last_wait_diag_ms >= 10000ULL)) {
                    last_wait_diag_ms = now;
                    int cp_sent = 0, cp_ack = 0;
                    pthread_mutex_lock(&g_sess_lock);
                    cp_sent = sess->cp_start_sent_flag;
                    cp_ack  = sess->cp_start_acked_flag;
                    pthread_mutex_unlock(&g_sess_lock);
                    wc_log("NCM wait-RTSP %llus: ntb=%u eth=%u v4=%u arp=%u ns=%u icmp=%u mdns=%u udp=%u syn=%u tcp=%u oth=%u drp=%u tx_ok=%u tx_err=%u ident=%d cp_start=%d cp_ack=%d",
                           (unsigned long long)((now - ncm_start_ms) / 1000ULL),
                           sess->ncm.rx_ntb_cnt, sess->ncm.rx_eth_cnt,
                           sess->ncm.rx_ipv4_cnt, sess->ncm.rx_arp_cnt,
                           sess->ncm.rx_ns_cnt, sess->ncm.rx_icmp_other_cnt,
                           sess->ncm.rx_mdns_cnt, sess->ncm.rx_udp_other_cnt,
                           sess->ncm.rx_syn_cnt, sess->ncm.rx_tcp_non_syn_cnt,
                           sess->ncm.rx_other_cnt, sess->ncm.rx_drop_cnt,
                           sess->ncm.tx_ok_cnt, sess->ncm.tx_err_cnt,
                           sess->iap2.ident_ok, cp_sent, cp_ack);
                }
                /* Fast mDNS burst (+0/+150/+400/+900ms) once NCM link is ready; advance only on TX success! */
                if (link_up_t0 != 0 && !link_down_explicit && !sess->ap.streaming && sess->rtsp_conn_id < 0) {
                    int want_mdns = 0;
                    if (mdns_burst_idx < 4) {
                        uint64_t retry_gap = (mdns_fail_streak >= 3) ? 2000ULL : 200ULL;
                        if ((last_mdns == 0 && (now - link_up_t0 >= mdns_burst_offs[mdns_burst_idx])) ||
                            (last_mdns != 0 && mdns_fail_streak > 0 && (now - last_mdns >= retry_gap)) ||
                            (last_mdns != 0 && mdns_fail_streak == 0 && (now - link_up_t0 >= mdns_burst_offs[mdns_burst_idx]))) {
                            want_mdns = 1;
                        }
                    } else {
                        uint64_t mdns_gap = (mdns_fail_streak >= 3) ? 4000ULL : 2000ULL;
                        if (now - last_mdns >= mdns_gap) want_mdns = 1;
                    }
                    if (want_mdns) {
                        pthread_mutex_lock(&g_sess_lock);
                        int mr = wc_ncm_send_mdns_announce(&sess->ncm, 7000);
                        pthread_mutex_unlock(&g_sess_lock);
                        if (mr == 0) {
                            mdns_fail_streak = 0;
                            if (mdns_burst_idx < 4) mdns_burst_idx++;
                        } else {
                            mdns_fail_streak++;
                        }
                        last_mdns = now;
                    }
                }
                if (sess->ap.peer_timing_port != 0 && (now - last_timing >= 3000)) {
                    pthread_mutex_lock(&g_sess_lock);
                    wc_airplay_send_timing_req(&sess->ap);
                    pthread_mutex_unlock(&g_sess_lock);
                    last_timing = now;
                }
                if (!warned_no_ntb && sess->ncm.rx_ntb_cnt == 0 && (now - ncm_start_ms >= 10000)) {
                    warned_no_ntb = 1;
                    wc_log("WARN: 0 NTB16 after 10s on pair[%d] (ctrl=%d data=%d usb_rx=%u bad_rx=%u tx_ok=%u tx_err=%u ident=%d)",
                           cfg.active_ncm, cfg.ncm_ctrl_if, cfg.ncm_data_if,
                           sess->ncm.rx_usb_cnt, sess->ncm.rx_bad_cnt,
                           sess->ncm.tx_ok_cnt, sess->ncm.tx_err_cnt, sess->iap2.ident_ok);
                }
            }
            if (errs >= 20) exit_reason = "bulk_in_err_limit";
            wc_log("NCM loop exit (reason=%s errs=%d usb_rx=%u ntb_rx=%u bad_rx=%u eth_rx=%u tx_ok=%u tx_err=%u)",
                   exit_reason, errs, sess->ncm.rx_usb_cnt, sess->ncm.rx_ntb_cnt,
                   sess->ncm.rx_bad_cnt, sess->ncm.rx_eth_cnt, sess->ncm.tx_ok_cnt, sess->ncm.tx_err_cnt);
            int usb_lost = (strcmp(exit_reason, "config_theft") == 0 ||
                            strcmp(exit_reason, "usb_disconnected") == 0);
            if (bt_audio_opt == 2 && usb_lost && g_running && sess->ncm.rtsp_hs_cnt > 0 && !vid_seen) {
                /* The phone left, or the cable was pulled: not known which, so nothing is noted */
                wc_log("nav split: connection lost before the picture -> next one without it");
                bt_audio_opt = 1;
                split_retry = 1;
            }
            int want_retry = (usb_lost ||
                              strcmp(exit_reason, "bulk_in_err_limit") == 0 ||
                              strcmp(exit_reason, "out_stalled") == 0);
            if (strcmp(exit_reason, "no_airplay") == 0 && g_running) {
                wc_log("new CarPlay mode request with attempt %d/%d", cp_try_get() + 1, CP_TRY_MAX);
                retry_without_replug = 2;
            } else if (want_retry && g_running && ++g_cfg_theft_retries <= 3) {
                wc_log("scheduling automatic session retry (%d/3, reason=%s) with clean handback",
                       g_cfg_theft_retries, exit_reason);
                retry_without_replug = 2;
            } else if (sess->ncm.rx_ntb_cnt > 0 && sess->ncm.tx_ok_cnt > 0) {
                g_cfg_theft_retries = 0;
            }

            /* Graceful FIN close + brief RX drain on orderly exit so iOS CarKit/AirPlay tears down cleanly */
            int did_fin = 0;
            pthread_mutex_lock(&g_sess_lock);
            if (!usb_lost) {
                if (sess->video_conn_id >= 0) {
                    wc_ncm_tcp_fin(&sess->ncm, sess->video_conn_id);
                    sess->video_conn_id = -1;
                    did_fin = 1;
                }
                if (sess->event_conn_id >= 0) {
                    wc_airplay_on_event_close(&sess->ap);
                    wc_ncm_tcp_fin(&sess->ncm, sess->event_conn_id);
                    sess->event_conn_id = -1;
                    did_fin = 1;
                }
                if (sess->rtsp_conn_id >= 0) {
                    wc_airplay_on_rtsp_close(&sess->ap);
                    wc_ncm_tcp_fin(&sess->ncm, sess->rtsp_conn_id);
                    sess->rtsp_conn_id = -1;
                    did_fin = 1;
                }
            } else {
                sess->event_conn_id = -1;
                sess->video_conn_id = -1;
                sess->rtsp_conn_id = -1;
                wc_airplay_on_event_close(&sess->ap);
                wc_airplay_on_rtsp_close(&sess->ap);
            }
            pthread_mutex_unlock(&g_sess_lock);
            if (did_fin) {
                /* Drain peer FIN/ACKs briefly (<=200ms) so iPhone sees clean TCP close before USB handback */
                uint64_t fin_end = wc_mono_ms() + 200ULL;
                while (wc_mono_ms() < fin_end) {
                    int fx = 0;
                    int fr = U.bulk_transfer(h, cfg.ncm_in, rxbuf, (int)sizeof rxbuf, &fx, 40);
                    if (fr == 0 && fx > 0) {
                        pthread_mutex_lock(&g_sess_lock);
                        wc_ncm_on_ntb(&sess->ncm, rxbuf, (size_t)fx);
                        pthread_mutex_unlock(&g_sess_lock);
                    } else if (fr != -7) {
                        break;
                    }
                }
            }

            sess->abort = 1;
            sess->mic_want = 0;
            if (mic_started) pthread_join(mic_th, NULL);
            if (iap2_started) pthread_join(iap2_th, NULL);

            pthread_mutex_lock(&g_sess_lock);
            sess->active = 0;
            g_sess = NULL;
            pthread_mutex_unlock(&g_sess_lock);
            wc_airplay_free(&sess->ap);
            free(sess);
            vid_signal_session_close();
            pipe_close(&g_aud);
            mix_set(0);
            pipe_close(&g_mix);
            pipe_close(&g_hud);
            pthread_mutex_lock(&g_aud.lock);
            g_aud_last_ms = 0; g_aud_sr = 0; g_aud_ch = 0;
            pthread_mutex_unlock(&g_aud.lock);
            wc_log("session ended (vid_q_drops=%u)", g_vid_q_drops);
            g_vid_q_drops = 0;
            wc_hap_srp_prepare();       /* for the next connection */
        }
    } else {
        wc_log("CDC-NCM bring-up incomplete (ctrl=%d data=%d alt=%d theft=%d mfi=%d)",
               claimed_ctrl, claimed_data, alt_ok, bringup_theft, wc_mfi_is_ready(mfi));
        wc_set_status("NCM_INCOMPLETE cfg=%d theft=%d", cfg.cfg_val, bringup_theft);
        if (bringup_theft && g_running && ++g_cfg_theft_retries <= 3) {
            wc_log("bring-up hit external config theft -> scheduling clean handback retry (%d/3)", g_cfg_theft_retries);
            retry_without_replug = 2;
        }
    }

    if (claimed_mux) {
        int cur_c = -1;
        if (U.get_configuration(h, &cur_c) == 0 && cur_c == cfg.cfg_val) {
            U.release_interface(h, cfg.mux_if);
        }
        claimed_mux = 0;
    }
    ncm_teardown_pair(h, cfg.cfg_val, &cfg.ncm_pairs[cfg.active_ncm], &claimed_ctrl, &claimed_data);
    if (cfg.num_ncm_pairs > 1) {
        ncm_teardown_pair(h, cfg.cfg_val, &cfg.ncm_pairs[1 - cfg.active_ncm], &claimed_alt_ctrl, &claimed_alt_data);
    }
    if (retry_without_replug) {
        if (retry_without_replug == 2) {
            handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
        }
        U.close(h);
        for (int w = 0; w < 15 && g_running; w++) usleep(100000);
        return 0;
    }
    handback_apple_usb(h, serial, orig_cfg, detached_ifs, n_detached);
    U.close(h);
    apple_unlock_all();
    return 1;
}

/* ---------- CLI Offline Self-Tests ---------- */
static void stdout_emit(void *ctx, const char *line)
{
    (void)ctx;
    fputs(line, stdout);
    fflush(stdout);
}

static int run_full_stack_selftest(void)
{
    int rc;
    if ((rc = wc_mfi_selftest()) != 0) {
        fprintf(stderr, "FAIL wc_mfi_selftest rc=%d\n", rc); return 1;
    }
    fprintf(stderr, "PASS wc_mfi_selftest (RSA sign/verify + cert)\n");
    uint64_t t_hap0 = wc_mono_ms();
    if ((rc = wc_hap_selftest()) != 0) {
        fprintf(stderr, "FAIL wc_hap_selftest rc=%d\n", rc); return 6;
    }
    fprintf(stderr, "PASS wc_hap_selftest (RFC8032 Ed25519 + SRP-6a 3072/SHA512 + PairSetup/Verify + AEAD, %llums)\n",
            (unsigned long long)(wc_mono_ms() - t_hap0));
    if ((rc = wc_iap2_selftest_full_session()) != 0) {
        fprintf(stderr, "FAIL wc_iap2_selftest_full_session rc=%d\n", rc); return 2;
    }
    fprintf(stderr, "PASS wc_iap2_selftest_full_session (SYN -> MFi Auth -> Ident -> 0x5200)\n");
    if ((rc = wc_ncm_selftest()) != 0) {
        fprintf(stderr, "FAIL wc_ncm_selftest rc=%d\n", rc); return 3;
    }
    fprintf(stderr, "PASS wc_ncm_selftest (NTB16 <=16KB + IPv6 + mDNS+TXT + TCP handshake/data)\n");
    if ((rc = wc_airplay_selftest()) != 0) {
        fprintf(stderr, "FAIL wc_airplay_selftest rc=%d\n", rc); return 4;
    }
    fprintf(stderr, "PASS wc_airplay_selftest (ChaCha20-Poly1305 + RTSP + segmented AVCC->Annex-B + Touch/Knob/Siri)\n");
    if ((rc = wc_mux_selftest()) != 0) {
        fprintf(stderr, "FAIL wc_mux_selftest rc=%d\n", rc); return 5;
    }
    fprintf(stderr, "PASS wc_mux_selftest (usbmux v2 handshake + pseudo-TCP SYN/ACK + echo)\n");
    return wc_iap2_selftest_hud(stdout_emit, NULL);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--test-iap2-hud") == 0) {
            return wc_iap2_selftest_hud(stdout_emit, NULL);
        } else if (strcmp(argv[i], "--test-full-stack") == 0) {
            return run_full_stack_selftest();
        } else if (strcmp(argv[i], "--probe-once") == 0) {
            probe_once = 1;
        } else if (strcmp(argv[i], "--probe-i2c") == 0) {
            probe_i2c_opt = 1;
        } else if (strcmp(argv[i], "--probe-i2c-only") == 0) {
            probe_i2c_opt = 1;
            probe_i2c_only = 1;
        } else if (strcmp(argv[i], "--auth-only") == 0) {
            auth_only_opt = 1;
        } else if (strcmp(argv[i], "--bt-audio") == 0) {
            bt_audio_opt = 1;
        } else if (strcmp(argv[i], "--nav-split") == 0 && i + 1 < argc) {
            bt_audio_opt = 2;
            split_flag = argv[++i];
        } else if (strcmp(argv[i], "--no-prestart") == 0) {
            g_prestart_opt = 0;
        } else if (strcmp(argv[i], "--no-xwin") == 0) {
            no_xwin = 1;
            g_video_shown = 1;
        } else if (strcmp(argv[i], "-s") == 0 && i + 1 < argc) {
            status_path = argv[++i];
        } else if (strcmp(argv[i], "-m") == 0 && i + 1 < argc) {
            mfi_dir = argv[++i];
        } else if (strcmp(argv[i], "-l") == 0 && i + 1 < argc) {
            lockdown_dir = argv[++i];
        } else if (strcmp(argv[i], "-V") == 0 && i + 1 < argc) {
            video_cmd = argv[++i];
        } else if (strcmp(argv[i], "-A") == 0 && i + 1 < argc) {
            audio_cmd = argv[++i];
        } else if (strcmp(argv[i], "-X") == 0 && i + 1 < argc) {
            mix_cmd = argv[++i];
        } else if (strcmp(argv[i], "-M") == 0 && i + 1 < argc) {
            mic_cmd = argv[++i];
        } else if (strcmp(argv[i], "-H") == 0 && i + 1 < argc) {
            hud_cmd = argv[++i];
        } else if (strcmp(argv[i], "-P") == 0 && i + 1 < argc) {
            ctrl_fifo = argv[++i];
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            int d = atoi(argv[++i]);
            if (d >= 80 && d <= 320) disp_dpi = d;
        }
    }

    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);
    signal(SIGPIPE, SIG_IGN);

    wc_log("dhwc starting (R1.4.24 Native Wired CarPlay Engine, dpi=%d fps=%d probe_once=%d probe_i2c=%d auth_only=%d bt_audio=%d)",
           disp_dpi, disp_fps, probe_once, probe_i2c_opt, auth_only_opt, bt_audio_opt);
    if (!probe_once && !probe_i2c_only && !auth_only_opt) wc_hap_srp_prepare();
    probe_host_capabilities();

    wc_mfi_t mfi;
    wc_mfi_init(&mfi);
    if (probe_i2c_opt) {
        for (int mp = 0; mp < 3 && !wc_mfi_is_ready(&mfi) && g_running; mp++) {
            wc_mfi_probe_i2c(&mfi);
            if (!wc_mfi_is_ready(&mfi) && !probe_i2c_only) usleep(1000000);
        }
    } else {
        wc_log("MFi I2C probe skipped (set WC_PROBE_I2C=1 or --probe-i2c to enable)");
    }
    if (probe_i2c_only) {
        wc_mfi_free(&mfi);
        wc_log("dhwc --probe-i2c-only exited cleanly");
        return 0;
    }
    wc_mfi_probe_sw(&mfi, mfi_dir);

    if (usb_load() != 0) {
        wc_set_status("ERROR libusb-1.0 unavailable");
        wc_mfi_free(&mfi);
        return 1;
    }

    pthread_t fifo_th, xwin_th, vwr_th;
    int fifo_started = 0, xwin_started = 0, vwr_started = 0;
    if (video_cmd && !probe_once) {
        if (pthread_create(&vwr_th, NULL, vid_writer_thread, NULL) == 0) vwr_started = 1;
    }
    if (ctrl_fifo && ctrl_fifo[0] && !probe_once) {
        if (pthread_create(&fifo_th, NULL, fifo_reader_thread, NULL) == 0) fifo_started = 1;
    }
    if (video_cmd && !probe_once && !no_xwin) {
        if (pthread_create(&xwin_th, NULL, xwin_thread, NULL) == 0) xwin_started = 1;
    }

    /* First use in this car: the key pair takes up to half a minute. The iPhone just charges meanwhile. */
    if (!probe_once && !auth_only_opt && wc_lockdown_prepare(lockdown_dir) != 0 && g_running)
        wc_log("WARN: lockdownd identity not ready (%s), trying again with the iPhone", lockdown_dir);

    int did_run = 0;
    int absent_ticks = 0;
    while (g_running) {
        if (!did_run) {
            g_last_apple_devnum = sysfs_apple_devnum();
            did_run = run_usb_carplay_session(&mfi);
            if (did_run) g_last_apple_devnum = sysfs_apple_devnum();
            absent_ticks = 0;
            if (probe_once && did_run) break;
        } else {
            int cur_dn = sysfs_apple_devnum();
            if (cur_dn > 0 && g_last_apple_devnum > 0 && cur_dn != g_last_apple_devnum) {
                /* Fast USB re-enumeration / port reset changed devnum -> re-arm immediately! */
                wc_log("direct iPhone re-enumerated (devnum %d -> %d); re-arming immediately",
                       g_last_apple_devnum, cur_dn);
                g_last_apple_devnum = cur_dn;
                did_run = 0;
                absent_ticks = 0;
            } else if (!apple_usb_present()) {
                /* Require >= 5s continuous USB absence (10 x 500ms) before re-arming! */
                if (++absent_ticks >= 10) {
                    wc_log("direct iPhone unplugged (>=5s); resetting state for next connect");
                    cp_try_set(0);
                    did_run = 0;
                    absent_ticks = 0;
                    g_last_apple_devnum = -1;
                    wc_set_status("IDLE waiting for direct iPhone (05ac:1290..12af)");
                }
            } else {
                absent_ticks = 0;
            }
        }
        usleep(500000);
    }

    g_running = 0;
    vid_signal_hide(1);
    if (xwin_started) pthread_join(xwin_th, NULL);
    if (vwr_started) pthread_join(vwr_th, NULL);
    if (fifo_started) pthread_join(fifo_th, NULL);
    pipe_close(&g_vid);
    pipe_close(&g_aud);
    mix_set(0);
    pipe_close(&g_mix);
    pipe_close(&g_hud);
    usb_set_autoprobe(1);
    apple_unlock_all();
    wc_mfi_free(&mfi);
    wc_log("dhwc exited cleanly");
    return 0;
}
