/*
 * dh-h264dec - standalone native H.264 Annex-B -> XvShm decoder for 2015 Genesis DH (MeeGo i686).
 *
 * Designed, screened & approved jointly by Codex Astra 6.3 + Claude Opus 5.6:
 * - Static FFmpeg 4.4.x libavcodec + libavutil (H.264 only, Atom SSSE3 max, ZERO SSE4/AVX).
 * - dlopen libX11.so.6 / libXext.so.6 / libXv.so.1 (uses real Wheezy headers for exact i386 ABI).
 * - Zero-delay av_parser_parse2 framing (recognizes 6-byte AUD 00 00 00 01 09 F0).
 * - Portrait & landscape support up to 2880px/side, 4.2M pixels (AA 720p, Mirror portrait/landscape).
 * - Strict fail-closed Rearview Camera (AppCamera) preemption:
 *   * Tri-state check_camera() (ABSENT / PRESENT / UNKNOWN -> defer on PRESENT or UNKNOWN).
 *   * Xv port grab & SHM alloc deferred until first valid frame AND CAM_ABSENT.
 *   * Confirmed MapNotify/IsViewable mapping with pre-map AND post-map camera re-checks.
 *   * UnmapNotify releases Xv port & SHM immediately so EMGD overlay is 100% free for AppCamera.
 *   * Retained pending_frame retries mapping every 150ms even on static screens.
 * - SysV SHM zero-leak IPC_RMID before XShmAttach (with Xorg fallback), XShmCompletionEvent pacing
 *   with first-put XError verification & auto-adaptive XSync fallback, black aspect-border painter
 *   with colorkey-inside-video-rect safety.
 * - Strict one-in-flight Overlay2 rule: every put (Expose redraws included) goes through
 *   wait_overlay_idle(); X events only set flags and never put an image themselves.
 * - Adaptive presentation pacer: 24/20/15/12 FPS from decode-time EMA + overlay refusals (or fixed with
 *   -f N). A frame that arrives early skips both the 1.38MB SHM copy and XvShmPutImage; the newest one is
 *   kept and flushed as soon as it is due, so a static screen always settles on its final frame.
 *
 * Exit codes:
 *   0      normal EOF / SIGTERM / SIGINT / DestroyNotify
 *   20     X11 / XShm / Xv extension missing
 *   21     Xv port busy, no compatible YUV format (I420 / YV12 / NV12), or XvShmPutImage error
 *   22     decoder fatal error or startup silent black-screen watchdog after IDR
 *   23     XShm completion timeout (>=2s while mapped)
 *   24     SHM allocation / XShmAttach failure
 *   30     fatal X11 I/O error / disconnect (no Xlib cleanup)
 *   31     transient parser/stream stall (restart without blacklisting native decoder)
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
#include <poll.h>
#include <fcntl.h>
#include <dlfcn.h>
#include <limits.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/prctl.h>
#include <sys/time.h>

#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/Xatom.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xvlib.h>

#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/mem.h>

#define FOURCC_I420 0x30323449U
#define FOURCC_YV12 0x32315659U
#define FOURCC_NV12 0x3231564EU
#define IN_CHUNK_SZ 65536
#define MAX_AU_ACCUM (2 * 1024 * 1024)
#define MAX_DIM 2880
#define MAX_PIXELS 4200000LL

enum { CAM_UNKNOWN = -1, CAM_ABSENT = 0, CAM_PRESENT = 1 };

static volatile sig_atomic_t g_quit = 0;
static volatile int g_xerr = 0;

static void on_sig(int s) { (void)s; g_quit = 1; }

static uint64_t mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static uint64_t mono_us(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
        return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000L);
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000000ULL + (uint64_t)(tv.tv_usec / 1000);
}

static void lg(const char *fmt, ...)
{
    struct timeval tv;
    gettimeofday(&tv, NULL);
    fprintf(stderr, "[dh-h264dec %ld.%03ld] ", (long)(tv.tv_sec % 1000), (long)(tv.tv_usec / 1000));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

/* ---------- CRC32 (IEEE 802.3) for bit-exact benchmark verification ---------- */
static uint32_t crc_tab[256];
static int crc_init_done = 0;

static void crc32_init(void)
{
    if (crc_init_done) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1) ? (0xEDB88320U ^ (c >> 1)) : (c >> 1);
        crc_tab[i] = c;
    }
    crc_init_done = 1;
}

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len)
{
    uint32_t c = ~crc;
    for (size_t i = 0; i < len; i++)
        c = crc_tab[(c ^ buf[i]) & 0xFFU] ^ (c >> 8);
    return ~c;
}

/* ---------- Dynamically loaded X11 / Xext / Xv API ---------- */
static struct {
    void *libx11, *libxext, *libxv;
    Display *(*p_OpenDisplay)(const char *);
    int (*p_CloseDisplay)(Display *);
    int (*p_DefaultScreen)(Display *);
    Window (*p_DefaultRootWindow)(Display *);
    unsigned long (*p_BlackPixel)(Display *, int);
    int (*p_ConnectionNumber)(Display *);
    int (*XPending)(Display *);
    int (*XNextEvent)(Display *, XEvent *);
    int (*XSync)(Display *, Bool);
    int (*XFlush)(Display *);
    int (*XFree)(void *);
    XErrorHandler (*XSetErrorHandler)(XErrorHandler);
    XIOErrorHandler (*XSetIOErrorHandler)(XIOErrorHandler);
    Status (*XQueryTree)(Display *, Window, Window *, Window *, Window **, unsigned int *);
    Status (*XGetWindowAttributes)(Display *, Window, XWindowAttributes *);
    Status (*XGetClassHint)(Display *, Window, XClassHint *);
    Window (*XCreateSimpleWindow)(Display *, Window, int, int, unsigned int, unsigned int,
                                  unsigned int, unsigned long, unsigned long);
    int (*XDestroyWindow)(Display *, Window);
    int (*XSelectInput)(Display *, Window, long);
    int (*XStoreName)(Display *, Window, const char *);
    int (*XMapWindow)(Display *, Window);
    int (*XUnmapWindow)(Display *, Window);
    GC (*XCreateGC)(Display *, Drawable, unsigned long, XGCValues *);
    int (*XFreeGC)(Display *, GC);
    int (*XSetForeground)(Display *, GC, unsigned long);
    int (*XFillRectangle)(Display *, Drawable, GC, int, int, unsigned int, unsigned int);
    Atom (*XInternAtom)(Display *, const char *, Bool);

    Bool (*XShmQueryExtension)(Display *);
    int (*XShmGetEventBase)(Display *);
    Status (*XShmAttach)(Display *, XShmSegmentInfo *);
    Status (*XShmDetach)(Display *, XShmSegmentInfo *);

    int (*XvQueryExtension)(Display *, unsigned int *, unsigned int *, unsigned int *, unsigned int *, unsigned int *);
    int (*XvQueryAdaptors)(Display *, Window, unsigned int *, XvAdaptorInfo **);
    void (*XvFreeAdaptorInfo)(XvAdaptorInfo *);
    XvImageFormatValues *(*XvListImageFormats)(Display *, XvPortID, int *);
    XvAttribute *(*XvQueryPortAttributes)(Display *, XvPortID, int *);
    int (*XvSetPortAttribute)(Display *, XvPortID, Atom, int);
    int (*XvGetPortAttribute)(Display *, XvPortID, Atom, int *);
    int (*XvGrabPort)(Display *, XvPortID, Time);
    int (*XvUngrabPort)(Display *, XvPortID, Time);
    XvImage *(*XvShmCreateImage)(Display *, XvPortID, int, char *, int, int, XShmSegmentInfo *);
    int (*XvShmPutImage)(Display *, XvPortID, Drawable, GC, XvImage *,
                         int, int, unsigned int, unsigned int,
                         int, int, unsigned int, unsigned int, Bool);
    int (*XvStopVideo)(Display *, XvPortID, Drawable);
} X;

static int x_err_handler(Display *d, XErrorEvent *e)
{
    (void)d;
    if (e) g_xerr = e->error_code ? e->error_code : 1;
    else g_xerr = 1;
    return 0;
}

static int x_io_err_handler(Display *d)
{
    (void)d;
    _exit(30);
    return 0;
}

static int load_x_libs(void)
{
    X.libx11 = dlopen("libX11.so.6", RTLD_LAZY);
    if (!X.libx11) { lg("dlopen libX11.so.6 failed: %s", dlerror()); return -1; }
    X.libxext = dlopen("libXext.so.6", RTLD_LAZY);
    if (!X.libxext) { lg("dlopen libXext.so.6 failed: %s", dlerror()); return -1; }
    X.libxv = dlopen("libXv.so.1", RTLD_LAZY);
    if (!X.libxv) { lg("dlopen libXv.so.1 failed: %s", dlerror()); return -1; }

    #define XSYM(lib, field, sym) do { \
        X.field = dlsym(lib, sym); \
        if (!X.field) { lg("missing symbol %s", sym); return -1; } \
    } while (0)

    XSYM(X.libx11, p_OpenDisplay, "XOpenDisplay");
    XSYM(X.libx11, p_CloseDisplay, "XCloseDisplay");
    XSYM(X.libx11, p_DefaultScreen, "XDefaultScreen");
    XSYM(X.libx11, p_DefaultRootWindow, "XDefaultRootWindow");
    XSYM(X.libx11, p_BlackPixel, "XBlackPixel");
    XSYM(X.libx11, p_ConnectionNumber, "XConnectionNumber");
    XSYM(X.libx11, XPending, "XPending");
    XSYM(X.libx11, XNextEvent, "XNextEvent");
    XSYM(X.libx11, XSync, "XSync");
    XSYM(X.libx11, XFlush, "XFlush");
    XSYM(X.libx11, XFree, "XFree");
    XSYM(X.libx11, XSetErrorHandler, "XSetErrorHandler");
    XSYM(X.libx11, XSetIOErrorHandler, "XSetIOErrorHandler");
    XSYM(X.libx11, XQueryTree, "XQueryTree");
    XSYM(X.libx11, XGetWindowAttributes, "XGetWindowAttributes");
    XSYM(X.libx11, XGetClassHint, "XGetClassHint");
    XSYM(X.libx11, XCreateSimpleWindow, "XCreateSimpleWindow");
    XSYM(X.libx11, XDestroyWindow, "XDestroyWindow");
    XSYM(X.libx11, XSelectInput, "XSelectInput");
    XSYM(X.libx11, XStoreName, "XStoreName");
    XSYM(X.libx11, XMapWindow, "XMapWindow");
    XSYM(X.libx11, XUnmapWindow, "XUnmapWindow");
    XSYM(X.libx11, XCreateGC, "XCreateGC");
    XSYM(X.libx11, XFreeGC, "XFreeGC");
    XSYM(X.libx11, XSetForeground, "XSetForeground");
    XSYM(X.libx11, XFillRectangle, "XFillRectangle");
    XSYM(X.libx11, XInternAtom, "XInternAtom");

    XSYM(X.libxext, XShmQueryExtension, "XShmQueryExtension");
    XSYM(X.libxext, XShmGetEventBase, "XShmGetEventBase");
    XSYM(X.libxext, XShmAttach, "XShmAttach");
    XSYM(X.libxext, XShmDetach, "XShmDetach");

    XSYM(X.libxv, XvQueryExtension, "XvQueryExtension");
    XSYM(X.libxv, XvQueryAdaptors, "XvQueryAdaptors");
    XSYM(X.libxv, XvFreeAdaptorInfo, "XvFreeAdaptorInfo");
    XSYM(X.libxv, XvListImageFormats, "XvListImageFormats");
    XSYM(X.libxv, XvQueryPortAttributes, "XvQueryPortAttributes");
    XSYM(X.libxv, XvSetPortAttribute, "XvSetPortAttribute");
    XSYM(X.libxv, XvGetPortAttribute, "XvGetPortAttribute");
    XSYM(X.libxv, XvGrabPort, "XvGrabPort");
    XSYM(X.libxv, XvUngrabPort, "XvUngrabPort");
    XSYM(X.libxv, XvShmCreateImage, "XvShmCreateImage");
    XSYM(X.libxv, XvShmPutImage, "XvShmPutImage");
    XSYM(X.libxv, XvStopVideo, "XvStopVideo");
    #undef XSYM
    return 0;
}

typedef struct {
    XvPortID port;
    uint32_t fmt;
    char adapt_name[48];
    char fmts_desc[48];
} xv_cand_t;

typedef struct {
    XvImage *img;
    XShmSegmentInfo shminfo;
    int attached;
    int in_flight;
    uint64_t put_ms;
    int w, h;
} shm_buf_t;

#define NUM_SHM_BUFS 2

typedef struct {
    Display *dpy;
    int scr;
    Window root;
    Window win;
    GC gc;
    int shm_ev_base;
    xv_cand_t cands[32];
    int ncand;
    XvPortID pref_port;
    XvPortID port;
    XvPortID last_logged_port;
    char port_adapt_name[48];
    int port_grabbed;
    uint32_t fmt_id;
    int has_autopaint_ck;
    int saved_autopaint_ck;
    int autopaint_atom_ok;
    Atom autopaint_atom;
    int orig_autopaint_ck;
    int has_manual_ck;
    unsigned long ck_val;
    int win_w, win_h;
    int init_w, init_h;
    int keep_aspect;
    const char *win_name;
    int mapped;
    int src_w, src_h;
    shm_buf_t buf[NUM_SHM_BUFS];
    int last_presented;
    int next_buf;
    int consec_skips;
    int use_xsync_pacing;
    int saw_shm_completion;
    int need_put_verify;
    int bg_dirty;
    int expose_redraw;        /* Expose seen: main loop re-puts last_presented once the overlay is idle */
    uint64_t last_present_ms; /* when a NEW frame was last shown (pacer reference; redraws do not count) */
    int last_dx, last_dy;
    unsigned int last_dw, last_dh;
    int last_bg_w, last_bg_h;
    uint64_t last_cam_chk_ms;
    int logged_xv_ready;
    unsigned long disp_frames;
    unsigned long pres_skips;
} xv_ctx_t;

static const char *fmt_name(uint32_t id)
{
    if (id == FOURCC_I420) return "I420";
    if (id == FOURCC_YV12) return "YV12";
    if (id == FOURCC_NV12) return "NV12";
    return "UNK";
}

/* Fail-closed tri-state camera check: returns CAM_PRESENT, CAM_ABSENT, or CAM_UNKNOWN */
static int check_camera(Display *dpy, Window root)
{
    Window r, p, *kids = NULL;
    unsigned int nk = 0;
    g_xerr = 0;
    if (!X.XQueryTree(dpy, root, &r, &p, &kids, &nk) || g_xerr) {
        if (kids) X.XFree(kids);
        return CAM_UNKNOWN;
    }
    if (!kids) return (nk == 0) ? CAM_ABSENT : CAM_UNKNOWN;
    int found = CAM_ABSENT;
    for (unsigned int i = 0; i < nk; i++) {
        XWindowAttributes wa;
        g_xerr = 0;
        if (!X.XGetWindowAttributes(dpy, kids[i], &wa) || g_xerr) continue;
        if (wa.map_state != IsViewable) continue;
        XClassHint ch = { NULL, NULL };
        if (X.XGetClassHint(dpy, kids[i], &ch)) {
            if ((ch.res_class && strcmp(ch.res_class, "AppCamera") == 0) ||
                (ch.res_name && strcmp(ch.res_name, "AppCamera") == 0)) {
                found = CAM_PRESENT;
            }
            if (ch.res_name) X.XFree(ch.res_name);
            if (ch.res_class) X.XFree(ch.res_class);
            if (found == CAM_PRESENT) break;
        }
    }
    X.XFree(kids);
    return found;
}

static void xv_destroy_bufs(xv_ctx_t *xv)
{
    if (xv->dpy && xv->port_grabbed && xv->win) {
        X.XvStopVideo(xv->dpy, xv->port, xv->win);
        X.XSync(xv->dpy, False);
    }
    for (int i = 0; i < NUM_SHM_BUFS; i++) {
        shm_buf_t *b = &xv->buf[i];
        if (b->attached && xv->dpy) {
            X.XShmDetach(xv->dpy, &b->shminfo);
            X.XSync(xv->dpy, False);
            b->attached = 0;
        }
        if (b->shminfo.shmaddr && b->shminfo.shmaddr != (char *)-1) {
            shmdt(b->shminfo.shmaddr);
            b->shminfo.shmaddr = NULL;
        }
        if (b->img) {
            b->img->data = NULL;
            X.XFree(b->img);
            b->img = NULL;
        }
        b->shminfo.shmid = -1;
        b->in_flight = 0;
        b->w = b->h = 0;
    }
    xv->src_w = xv->src_h = 0;
    xv->last_presented = -1;
    xv->last_present_ms = 0;
    xv->expose_redraw = 0;
    xv->consec_skips = 0;
    xv->need_put_verify = 0;
}

static void xv_release_port_and_bufs(xv_ctx_t *xv)
{
    xv_destroy_bufs(xv);
    if (xv->dpy && xv->port_grabbed) {
        if (xv->saved_autopaint_ck && xv->autopaint_atom_ok) {
            g_xerr = 0;
            X.XvSetPortAttribute(xv->dpy, xv->port, xv->autopaint_atom, xv->orig_autopaint_ck);
            X.XSync(xv->dpy, False);
            xv->saved_autopaint_ck = 0;
        }
        X.XvUngrabPort(xv->dpy, xv->port, CurrentTime);
        X.XSync(xv->dpy, False);
        xv->port_grabbed = 0;
    }
}

static void xv_close(xv_ctx_t *xv)
{
    if (!xv->dpy) return;
    xv_release_port_and_bufs(xv);
    if (xv->gc) { X.XFreeGC(xv->dpy, xv->gc); xv->gc = NULL; }
    if (xv->win) {
        X.XUnmapWindow(xv->dpy, xv->win);
        X.XDestroyWindow(xv->dpy, xv->win);
        xv->win = 0;
    }
    X.XSync(xv->dpy, False);
    X.p_CloseDisplay(xv->dpy);
    xv->dpy = NULL;
}

static int validate_xv_plane_bounds(const XvImage *img, uint32_t fmt, int w, int h)
{
    if (!img || img->data_size <= 0 || w <= 0 || h <= 0) return -1;
    if (img->width != w || img->height != h) return -1;
    size_t ds = (size_t)img->data_size;
    int cw = (w + 1) / 2;
    int ch = (h + 1) / 2;
    if (fmt == FOURCC_I420 || fmt == FOURCC_YV12) {
        if (img->num_planes < 3) return -1;
        size_t req[3] = { (size_t)w, (size_t)cw, (size_t)cw };
        size_t rows[3] = { (size_t)h, (size_t)ch, (size_t)ch };
        for (int p = 0; p < 3; p++) {
            if (img->offsets[p] < 0 || img->pitches[p] <= 0 || (size_t)img->pitches[p] < req[p]) return -1;
            size_t off = (size_t)img->offsets[p];
            size_t pitch = (size_t)img->pitches[p];
            if (rows[p] > 0 && (rows[p] - 1) > (SIZE_MAX - req[p]) / pitch) return -1;
            size_t span = (rows[p] - 1) * pitch + req[p];
            if (off > ds || span > ds - off) return -1;
        }
        return 0;
    }
    if (fmt == FOURCC_NV12) {
        if (img->num_planes < 2) return -1;
        size_t req_y = (size_t)w;
        size_t req_uv = (size_t)cw * 2;
        if (img->offsets[0] < 0 || img->pitches[0] <= 0 || (size_t)img->pitches[0] < req_y) return -1;
        if (img->offsets[1] < 0 || img->pitches[1] <= 0 || (size_t)img->pitches[1] < req_uv) return -1;
        if ((size_t)(h - 1) > (SIZE_MAX - req_y) / (size_t)img->pitches[0]) return -1;
        size_t sy = (size_t)(h - 1) * (size_t)img->pitches[0] + req_y;
        if ((size_t)(ch - 1) > (SIZE_MAX - req_uv) / (size_t)img->pitches[1]) return -1;
        size_t suv = (size_t)(ch - 1) * (size_t)img->pitches[1] + req_uv;
        if ((size_t)img->offsets[0] > ds || sy > ds - (size_t)img->offsets[0]) return -1;
        if ((size_t)img->offsets[1] > ds || suv > ds - (size_t)img->offsets[1]) return -1;
        return 0;
    }
    return -1;
}

static int alloc_one_shm_buf(xv_ctx_t *xv, shm_buf_t *b, int w, int h, int rmid_before_attach)
{
    memset(&b->shminfo, 0, sizeof b->shminfo);
    b->shminfo.shmid = -1;
    b->img = X.XvShmCreateImage(xv->dpy, xv->port, (int)xv->fmt_id, NULL, w, h, &b->shminfo);
    if (!b->img || validate_xv_plane_bounds(b->img, xv->fmt_id, w, h) != 0) {
        lg("XvShmCreateImage(%dx%d %s) failed or invalid plane bounds", w, h, fmt_name(xv->fmt_id));
        if (b->img) { b->img->data = NULL; X.XFree(b->img); b->img = NULL; }
        return -1;
    }
    int shmid = shmget(IPC_PRIVATE, (size_t)b->img->data_size, IPC_CREAT | 0600);
    if (shmid < 0) {
        lg("shmget(%d) failed: %s", b->img->data_size, strerror(errno));
        b->img->data = NULL; X.XFree(b->img); b->img = NULL;
        return -1;
    }
    void *addr = shmat(shmid, NULL, 0);
    if (addr == (void *)-1) {
        lg("shmat failed: %s", strerror(errno));
        if (shmctl(shmid, IPC_RMID, NULL) != 0)
            lg("WARN: shmctl(IPC_RMID) failed after shmat err: %s", strerror(errno));
        b->img->data = NULL; X.XFree(b->img); b->img = NULL;
        return -1;
    }
    b->shminfo.shmid = shmid;
    b->shminfo.shmaddr = (char *)addr;
    b->shminfo.readOnly = False;
    b->img->data = (char *)addr;
    if (rmid_before_attach) {
        /* Mark removed before any blocking X call so SIGKILL/_exit(30) leaks zero SHM! */
        if (shmctl(shmid, IPC_RMID, NULL) != 0)
            lg("WARN: shmctl(IPC_RMID) failed: %s", strerror(errno));
    }
    g_xerr = 0;
    Status st = X.XShmAttach(xv->dpy, &b->shminfo);
    X.XSync(xv->dpy, False);
    if (!rmid_before_attach) {
        if (shmctl(shmid, IPC_RMID, NULL) != 0)
            lg("WARN: shmctl(IPC_RMID) failed after attach: %s", strerror(errno));
    }
    if (!st || g_xerr) {
        int err = g_xerr;
        shmdt(addr);
        b->shminfo.shmaddr = NULL;
        b->shminfo.shmid = -1;
        b->img->data = NULL; X.XFree(b->img); b->img = NULL;
        lg("XShmAttach failed (rmid_early=%d st=%d xerr=%d)", rmid_before_attach, (int)st, err);
        return -2;
    }
    b->attached = 1;
    b->in_flight = 0;
    b->w = w;
    b->h = h;
    return 0;
}

static int xv_alloc_bufs(xv_ctx_t *xv, int w, int h)
{
    xv_destroy_bufs(xv);
    for (int i = 0; i < NUM_SHM_BUFS; i++) {
        int rc = alloc_one_shm_buf(xv, &xv->buf[i], w, h, 1);
        if (rc == -2) {
            /* Legacy Xorg servers may reject shmat-attach on already-RMID segment: fallback once */
            rc = alloc_one_shm_buf(xv, &xv->buf[i], w, h, 0);
        }
        if (rc != 0) {
            xv_destroy_bufs(xv);
            return -1;
        }
    }
    xv->src_w = w;
    xv->src_h = h;
    xv->last_presented = -1;
    xv->next_buf = 0;
    xv->need_put_verify = 1;
    xv->bg_dirty = 1;
    return 0;
}

static void append_fourcc_desc(char *desc, size_t dsz, size_t *pos, uint32_t id)
{
    if (!desc || dsz == 0 || *pos + 6 >= dsz) return;
    if (*pos > 0) desc[(*pos)++] = ',';
    unsigned char c0 = (unsigned char)(id & 0xffU);
    unsigned char c1 = (unsigned char)((id >> 8) & 0xffU);
    unsigned char c2 = (unsigned char)((id >> 16) & 0xffU);
    unsigned char c3 = (unsigned char)((id >> 24) & 0xffU);
    if (c0 >= 0x20 && c0 <= 0x7e && c0 != ',' &&
        c1 >= 0x20 && c1 <= 0x7e && c1 != ',' &&
        c2 >= 0x20 && c2 <= 0x7e && c2 != ',' &&
        c3 >= 0x20 && c3 <= 0x7e && c3 != ',') {
        desc[(*pos)++] = (char)c0;
        desc[(*pos)++] = (char)c1;
        desc[(*pos)++] = (char)c2;
        desc[(*pos)++] = (char)c3;
        desc[*pos] = '\0';
    } else {
        int n = snprintf(desc + *pos, dsz - *pos, "0x%x", id);
        if (n > 0) *pos += (size_t)n < (dsz - *pos) ? (size_t)n : (dsz - *pos - 1);
    }
}

static int pick_port_format(Display *dpy, XvPortID port, uint32_t *out_fmt, char *desc, size_t dsz)
{
    if (desc && dsz > 0) desc[0] = '\0';
    int nfmt = 0;
    XvImageFormatValues *fmts = X.XvListImageFormats(dpy, port, &nfmt);
    if (!fmts || nfmt <= 0) return -1;
    size_t dpos = 0;
    for (int i = 0; i < nfmt; i++)
        append_fourcc_desc(desc, dsz, &dpos, (uint32_t)fmts[i].id);
    static const uint32_t pref[3] = { FOURCC_I420, FOURCC_YV12, FOURCC_NV12 };
    int best = -1;
    for (int pi = 0; pi < 3 && best < 0; pi++) {
        for (int i = 0; i < nfmt; i++) {
            if ((uint32_t)fmts[i].id == pref[pi]) {
                best = (int)pref[pi];
                break;
            }
        }
    }
    X.XFree(fmts);
    if (best < 0) return -1;
    *out_fmt = (uint32_t)best;
    return 0;
}

static void configure_colorkey(xv_ctx_t *xv)
{
    xv->has_autopaint_ck = 0;
    xv->saved_autopaint_ck = 0;
    xv->autopaint_atom_ok = 0;
    xv->has_manual_ck = 0;
    int nattr = 0;
    XvAttribute *attrs = X.XvQueryPortAttributes(xv->dpy, xv->port, &nattr);
    if (!attrs) return;
    for (int i = 0; i < nattr; i++) {
        if (attrs[i].name && strcmp(attrs[i].name, "XV_AUTOPAINT_COLORKEY") == 0 && (attrs[i].flags & XvSettable)) {
            Atom a = X.XInternAtom(xv->dpy, "XV_AUTOPAINT_COLORKEY", False);
            if (a != None) {
                xv->autopaint_atom = a;
                xv->autopaint_atom_ok = 1;
                if (attrs[i].flags & XvGettable) {
                    int ov = 0;
                    g_xerr = 0;
                    if (X.XvGetPortAttribute(xv->dpy, xv->port, a, &ov) == Success && !g_xerr) {
                        xv->orig_autopaint_ck = ov;
                        xv->saved_autopaint_ck = 1;
                    }
                }
                g_xerr = 0;
                int sret = X.XvSetPortAttribute(xv->dpy, xv->port, a, 1);
                X.XSync(xv->dpy, False);
                if (sret == Success && !g_xerr) {
                    int rv = 1;
                    if (attrs[i].flags & XvGettable) {
                        g_xerr = 0;
                        if (X.XvGetPortAttribute(xv->dpy, xv->port, a, &rv) == Success && !g_xerr) {
                            xv->has_autopaint_ck = (rv != 0);
                        } else {
                            xv->has_autopaint_ck = 1;
                        }
                    } else {
                        xv->has_autopaint_ck = 1;
                    }
                }
            }
        } else if (attrs[i].name && strcmp(attrs[i].name, "XV_COLORKEY") == 0 && (attrs[i].flags & XvGettable)) {
            Atom a = X.XInternAtom(xv->dpy, "XV_COLORKEY", False);
            int val = 0;
            if (a != None) {
                g_xerr = 0;
                if (X.XvGetPortAttribute(xv->dpy, xv->port, a, &val) == Success && !g_xerr) {
                    xv->has_manual_ck = 1;
                    xv->ck_val = (unsigned long)val;
                }
            }
        }
    }
    X.XFree(attrs);
}

/* Open X display and discover compatible Xv candidates WITHOUT grabbing any port yet! */
static int xv_open_display(xv_ctx_t *xv)
{
    if (load_x_libs() != 0) return 20;
    X.XSetErrorHandler(x_err_handler);
    X.XSetIOErrorHandler(x_io_err_handler);

    xv->dpy = X.p_OpenDisplay(NULL);
    if (!xv->dpy) { lg("XOpenDisplay failed"); return 20; }
    xv->scr = X.p_DefaultScreen(xv->dpy);
    xv->root = X.p_DefaultRootWindow(xv->dpy);
    if (!X.XShmQueryExtension(xv->dpy)) { lg("XShm extension unavailable"); xv_close(xv); return 20; }
    xv->shm_ev_base = X.XShmGetEventBase(xv->dpy);

    unsigned int ver = 0, rel = 0, req = 0, evb = 0, errb = 0;
    if (X.XvQueryExtension(xv->dpy, &ver, &rel, &req, &evb, &errb) != Success) {
        lg("Xv extension unavailable");
        xv_close(xv);
        return 20;
    }

    unsigned int nadapt = 0;
    XvAdaptorInfo *ai = NULL;
    if (X.XvQueryAdaptors(xv->dpy, xv->root, &nadapt, &ai) != Success || !ai || nadapt == 0) {
        lg("no Xv adaptors found");
        xv_close(xv);
        return 21;
    }

    xv->ncand = 0;
    for (unsigned int a = 0; a < nadapt; a++) {
        const char *aname = (ai[a].name && ai[a].name[0]) ? ai[a].name : "?";
        unsigned long p0 = (unsigned long)ai[a].base_id;
        unsigned long np = ai[a].num_ports;
        lg("Xv adaptor #%u: name='%s' type=0x%x ports=%lu..%lu(%lu)",
           a, aname, (unsigned int)(unsigned char)ai[a].type,
           p0, np > 0 ? (p0 + np - 1) : p0, np);
        if ((ai[a].type & (XvInputMask | XvImageMask)) != (XvInputMask | XvImageMask)) continue;
        for (unsigned long p = 0; p < np && xv->ncand < 32; p++) {
            XvPortID pid = (XvPortID)(p0 + p);
            uint32_t fid = 0;
            char fdesc[48];
            if (pick_port_format(xv->dpy, pid, &fid, fdesc, sizeof fdesc) == 0) {
                int idx = xv->ncand++;
                xv->cands[idx].port = pid;
                xv->cands[idx].fmt = fid;
                snprintf(xv->cands[idx].adapt_name, sizeof xv->cands[idx].adapt_name, "%s", aname);
                snprintf(xv->cands[idx].fmts_desc, sizeof xv->cands[idx].fmts_desc, "%s", fdesc);
                lg("Xv candidate #%d: port=%lu adaptor='%s' best_fmt=%s fmts=[%s]",
                   idx, (unsigned long)pid, xv->cands[idx].adapt_name,
                   fmt_name(fid), xv->cands[idx].fmts_desc);
            }
        }
    }
    X.XvFreeAdaptorInfo(ai);
    if (xv->ncand == 0) {
        lg("no Xv adaptor supports I420/YV12/NV12");
        xv_close(xv);
        return 21;
    }
    if (xv->pref_port > 0) {
        lg("X11/Xv ready: %d compatible port candidate(s), pref_port=%lu, grab deferred until frame+no-camera",
           xv->ncand, (unsigned long)xv->pref_port);
    } else {
        lg("X11/Xv ready: %d compatible port candidate(s), grab deferred until frame+no-camera", xv->ncand);
    }
    return 0;
}

static int xv_grab_port(xv_ctx_t *xv)
{
    if (xv->port_grabbed) return 0;
    int pref_idx = -1;
    if (xv->pref_port > 0) {
        for (int i = 0; i < xv->ncand; i++) {
            if (xv->cands[i].port == xv->pref_port) {
                pref_idx = i;
                break;
            }
        }
        if (pref_idx < 0) {
            lg("WARN: preferred Xv port=%lu not among compatible candidates; using auto-select",
               (unsigned long)xv->pref_port);
            xv->pref_port = 0;
        }
    }
    for (int attempt = 0; attempt < 10 && !g_quit; attempt++) {
        if (pref_idx >= 0) {
            g_xerr = 0;
            if (X.XvGrabPort(xv->dpy, xv->cands[pref_idx].port, CurrentTime) == Success && !g_xerr) {
                xv->port = xv->cands[pref_idx].port;
                xv->fmt_id = xv->cands[pref_idx].fmt;
                snprintf(xv->port_adapt_name, sizeof xv->port_adapt_name, "%s", xv->cands[pref_idx].adapt_name);
                xv->port_grabbed = 1;
                break;
            }
            /* Give preferred port 500ms exclusive retry before allowing safe fallback to another candidate */
            if (attempt < 5) {
                usleep(100000);
                continue;
            }
        }
        for (int i = 0; i < xv->ncand; i++) {
            if (i == pref_idx) continue;
            g_xerr = 0;
            if (X.XvGrabPort(xv->dpy, xv->cands[i].port, CurrentTime) == Success && !g_xerr) {
                xv->port = xv->cands[i].port;
                xv->fmt_id = xv->cands[i].fmt;
                snprintf(xv->port_adapt_name, sizeof xv->port_adapt_name, "%s", xv->cands[i].adapt_name);
                xv->port_grabbed = 1;
                if (pref_idx >= 0) {
                    lg("WARN: preferred Xv port=%lu busy -> fell back to port=%lu adaptor='%s'",
                       (unsigned long)xv->pref_port, (unsigned long)xv->port, xv->port_adapt_name);
                }
                break;
            }
        }
        if (xv->port_grabbed) break;
        usleep(100000);
    }
    if (!xv->port_grabbed) {
        lg("all compatible Xv ports busy after 1s retry");
        return -1;
    }
    configure_colorkey(xv);
    if (!xv->logged_xv_ready || xv->port != xv->last_logged_port) {
        xv->logged_xv_ready = 1;
        xv->last_logged_port = xv->port;
        lg("Xv grabbed: port=%lu adaptor='%s' fmt=%s autopaint_ck=%d manual_ck=%d(0x%lx)",
           (unsigned long)xv->port, xv->port_adapt_name, fmt_name(xv->fmt_id),
           xv->has_autopaint_ck, xv->has_manual_ck, xv->ck_val);
    }
    return 0;
}

static void drain_x_events(xv_ctx_t *xv);

static int xv_ensure_ready_and_mapped(xv_ctx_t *xv, int w, int h, uint64_t now_ms, int force_cam_chk)
{
    if (xv->win && xv->mapped && xv->port_grabbed && xv->src_w == w && xv->src_h == h && xv->buf[0].attached)
        return 0;

    if (!force_cam_chk && xv->last_cam_chk_ms > 0 && now_ms - xv->last_cam_chk_ms < 150)
        return 1; /* rate-limit deferred camera tree scans */
    xv->last_cam_chk_ms = now_ms;

    if (check_camera(xv->dpy, xv->root) != CAM_ABSENT) {
        if (xv->port_grabbed || xv->buf[0].attached) xv_release_port_and_bufs(xv);
        return 1; /* defer while AppCamera present or unknown */
    }

    if (!xv->port_grabbed) {
        if (xv_grab_port(xv) != 0) return -21;
    }
    if (xv->src_w != w || xv->src_h != h || !xv->buf[0].attached) {
        lg("video size %dx%d -> allocating XvShm buffers", w, h);
        if (xv_alloc_bufs(xv, w, h) != 0) return -24;
    }
    if (!xv->win) {
        unsigned long black = X.p_BlackPixel(xv->dpy, xv->scr);
        g_xerr = 0;
        Window nw = X.XCreateSimpleWindow(xv->dpy, xv->root, 0, 0,
                                          (unsigned int)xv->init_w, (unsigned int)xv->init_h,
                                          0, black, black);
        if (!nw || g_xerr) {
            lg("XCreateSimpleWindow failed (xerr=%d)", g_xerr);
            return -20;
        }
        xv->win = nw;
        xv->win_w = xv->init_w;
        xv->win_h = xv->init_h;
        xv->bg_dirty = 1;
        X.XSelectInput(xv->dpy, xv->win, ExposureMask | StructureNotifyMask);
        X.XStoreName(xv->dpy, xv->win, xv->win_name);
        g_xerr = 0;
        xv->gc = X.XCreateGC(xv->dpy, xv->win, 0, NULL);
        X.XSync(xv->dpy, False);
        if (!xv->gc || g_xerr) {
            lg("XCreateGC failed (xerr=%d)", g_xerr);
            if (xv->gc) { X.XFreeGC(xv->dpy, xv->gc); xv->gc = NULL; }
            X.XDestroyWindow(xv->dpy, xv->win); xv->win = 0;
            return -20;
        }
    }

    if (!xv->mapped) {
        /* Unthrottled fresh camera check immediately before mapping */
        if (check_camera(xv->dpy, xv->root) != CAM_ABSENT) {
            xv_release_port_and_bufs(xv);
            return 1;
        }
        g_xerr = 0;
        X.XMapWindow(xv->dpy, xv->win);
        X.XSync(xv->dpy, False);
        drain_x_events(xv);
        if (!xv->mapped) {
            XWindowAttributes wa;
            g_xerr = 0;
            if (X.XGetWindowAttributes(xv->dpy, xv->win, &wa) && !g_xerr && wa.map_state == IsViewable) {
                xv->mapped = 1;
                xv->win_w = wa.width > 0 ? wa.width : xv->win_w;
                xv->win_h = wa.height > 0 ? wa.height : xv->win_h;
                xv->bg_dirty = 1;
            }
        }
        /* Post-map camera re-check closes the map-gap race */
        if (check_camera(xv->dpy, xv->root) != CAM_ABSENT) {
            X.XUnmapWindow(xv->dpy, xv->win);
            xv->mapped = 0;
            xv_release_port_and_bufs(xv);
            X.XSync(xv->dpy, False);
            return 1;
        }
        if (xv->mapped) {
            lg("window mapped (%dx%d name='%s')", xv->win_w, xv->win_h, xv->win_name);
        } else {
            return 1; /* wait for MapNotify */
        }
    }
    return 0;
}

static void copy_frame_to_xv(const AVFrame *f, XvImage *img, uint32_t fmt)
{
    int w = f->width, h = f->height;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    uint8_t *dst0 = (uint8_t *)img->data + img->offsets[0];
    int dp0 = img->pitches[0];
    if (f->linesize[0] == dp0 && dp0 == w) {
        memcpy(dst0, f->data[0], (size_t)w * (size_t)h);
    } else {
        for (int y = 0; y < h; y++)
            memcpy(dst0 + (size_t)y * (size_t)dp0, f->data[0] + (ptrdiff_t)y * f->linesize[0], (size_t)w);
    }
    if (fmt == FOURCC_I420 || fmt == FOURCC_YV12) {
        int u_plane = (fmt == FOURCC_I420) ? 1 : 2;
        int v_plane = (fmt == FOURCC_I420) ? 2 : 1;
        uint8_t *du = (uint8_t *)img->data + img->offsets[u_plane];
        uint8_t *dv = (uint8_t *)img->data + img->offsets[v_plane];
        int dpu = img->pitches[u_plane];
        int dpv = img->pitches[v_plane];
        if (f->linesize[1] == dpu && dpu == cw) {
            memcpy(du, f->data[1], (size_t)cw * (size_t)ch);
        } else {
            for (int y = 0; y < ch; y++)
                memcpy(du + (size_t)y * (size_t)dpu, f->data[1] + (ptrdiff_t)y * f->linesize[1], (size_t)cw);
        }
        if (f->linesize[2] == dpv && dpv == cw) {
            memcpy(dv, f->data[2], (size_t)cw * (size_t)ch);
        } else {
            for (int y = 0; y < ch; y++)
                memcpy(dv + (size_t)y * (size_t)dpv, f->data[2] + (ptrdiff_t)y * f->linesize[2], (size_t)cw);
        }
    } else if (fmt == FOURCC_NV12) {
        uint8_t *duv = (uint8_t *)img->data + img->offsets[1];
        int dpuv = img->pitches[1];
        for (int y = 0; y < ch; y++) {
            const uint8_t *su = f->data[1] + (ptrdiff_t)y * f->linesize[1];
            const uint8_t *sv = f->data[2] + (ptrdiff_t)y * f->linesize[2];
            uint8_t *drow = duv + (size_t)y * (size_t)dpuv;
            for (int x = 0; x < cw; x++) {
                drow[x * 2] = su[x];
                drow[x * 2 + 1] = sv[x];
            }
        }
    }
}

static void calc_dst_rect(const xv_ctx_t *xv, int *dx, int *dy, unsigned int *dw, unsigned int *dh)
{
    int ww = xv->win_w > 0 ? xv->win_w : 1;
    int wh = xv->win_h > 0 ? xv->win_h : 1;
    if (!xv->keep_aspect || xv->src_w <= 0 || xv->src_h <= 0) {
        *dx = 0; *dy = 0; *dw = (unsigned int)ww; *dh = (unsigned int)wh;
        return;
    }
    long long lhs = (long long)xv->src_w * (long long)wh;
    long long rhs = (long long)xv->src_h * (long long)ww;
    if (lhs >= rhs) {
        int nh = (int)((long long)ww * xv->src_h / xv->src_w);
        if (nh < 1) nh = 1;
        *dx = 0; *dy = (wh - nh) / 2; *dw = (unsigned int)ww; *dh = (unsigned int)nh;
    } else {
        int nw = (int)((long long)wh * xv->src_w / xv->src_h);
        if (nw < 1) nw = 1;
        *dx = (ww - nw) / 2; *dy = 0; *dw = (unsigned int)nw; *dh = (unsigned int)wh;
    }
}

/* Paint pure-black aspect bars outside (dx,dy,dw,dh) and manual colorkey ONLY inside video rect */
static void paint_background(xv_ctx_t *xv, int dx, int dy, unsigned int dw, unsigned int dh, int force)
{
    if (!xv->win || !xv->gc) return;
    if (!force && !xv->bg_dirty &&
        dx == xv->last_dx && dy == xv->last_dy && dw == xv->last_dw && dh == xv->last_dh &&
        xv->win_w == xv->last_bg_w && xv->win_h == xv->last_bg_h) {
        return;
    }
    int ww = xv->win_w > 0 ? xv->win_w : 1;
    int wh = xv->win_h > 0 ? xv->win_h : 1;
    unsigned long black = X.p_BlackPixel(xv->dpy, xv->scr);
    X.XSetForeground(xv->dpy, xv->gc, black);
    if (dy > 0)
        X.XFillRectangle(xv->dpy, xv->win, xv->gc, 0, 0, (unsigned int)ww, (unsigned int)dy);
    int bot = dy + (int)dh;
    if (bot < wh)
        X.XFillRectangle(xv->dpy, xv->win, xv->gc, 0, bot, (unsigned int)ww, (unsigned int)(wh - bot));
    if (dx > 0)
        X.XFillRectangle(xv->dpy, xv->win, xv->gc, 0, dy, (unsigned int)dx, dh);
    int right = dx + (int)dw;
    if (right < ww)
        X.XFillRectangle(xv->dpy, xv->win, xv->gc, right, dy, (unsigned int)(ww - right), dh);

    if (!xv->has_autopaint_ck && xv->has_manual_ck) {
        X.XSetForeground(xv->dpy, xv->gc, xv->ck_val);
        X.XFillRectangle(xv->dpy, xv->win, xv->gc, dx, dy, dw, dh);
    }
    xv->last_dx = dx; xv->last_dy = dy;
    xv->last_dw = dw; xv->last_dh = dh;
    xv->last_bg_w = ww; xv->last_bg_h = wh;
    xv->bg_dirty = 0;
}

#define OVERLAY_WAIT_MS       12    /* steady state: never stall the decoder longer than this */
#define OVERLAY_PROBE_WAIT_MS 200   /* only until the first ShmCompletion proves this Xv driver sends them */

/* 1 while the X server still owns any SHM buffer (XSync pacing finishes each put synchronously) */
static int xv_any_in_flight(const xv_ctx_t *xv)
{
    for (int i = 0; i < NUM_SHM_BUFS; i++)
        if (xv->buf[i].in_flight) return 1;
    return 0;
}

/* EMGD 1.18 Overlay2 supports ONLY ONE in-flight XvShmPutImage at a time, so EVERY buffer counts here,
 * including the one about to be re-put for an Expose. Waits boundedly for the server to finish.
 * Returns 0 if idle, 1 if still busy or unmapped (caller skips without putting), -21 on fatal XError. */
static int wait_overlay_idle(xv_ctx_t *xv)
{
    drain_x_events(xv);
    if (!xv->mapped || !xv->port_grabbed) return 1;
    if (!xv_any_in_flight(xv)) return 0;

    int xfd = X.p_ConnectionNumber(xv->dpy);
    uint64_t limit_ms = mono_ms() +
        (uint64_t)(xv->saw_shm_completion ? OVERLAY_WAIT_MS : OVERLAY_PROBE_WAIT_MS);
    while (!g_quit) {
        uint64_t now = mono_ms();
        if (now >= limit_ms) break;
        struct pollfd pfd = { xfd, POLLIN, 0 };
        poll(&pfd, 1, (int)(limit_ms - now));
        drain_x_events(xv);
        if (!xv->mapped || !xv->port_grabbed) return 1;
        if (!xv_any_in_flight(xv)) return 0;
    }
    if (g_quit || xv->saw_shm_completion) return 1;

    /* First put was never acknowledged: a round trip decides between a slow server and a mute driver */
    g_xerr = 0;
    X.XSync(xv->dpy, False);
    if (g_xerr) {
        lg("ERROR: XSync probe failed (xerr=%d)", g_xerr);
        return -21;
    }
    drain_x_events(xv);
    if (!xv->mapped || !xv->port_grabbed) return 1;
    if (!xv->saw_shm_completion) {
        lg("Xv driver omits ShmCompletion -> switching to XSync pacing");
        xv->use_xsync_pacing = 1;
        for (int i = 0; i < NUM_SHM_BUFS; i++) xv->buf[i].in_flight = 0;
        return 0;
    }
    return xv_any_in_flight(xv);
}

/* Returns 1 if presented, 0 if skipped (unmapped or overlay busy), -21 on Xv/XError */
static int xv_put_buf(xv_ctx_t *xv, int idx)
{
    int irc = wait_overlay_idle(xv);
    if (irc < 0) return irc;
    if (irc > 0) return 0;
    /* Checked after the wait: it drains events, and an UnmapNotify there has freed the buffers */
    if (!xv->mapped || !xv->win || !xv->port_grabbed || idx < 0 || idx >= NUM_SHM_BUFS || !xv->buf[idx].attached)
        return 0;
    int dx = 0, dy = 0;
    unsigned int dw = 1, dh = 1;
    calc_dst_rect(xv, &dx, &dy, &dw, &dh);
    paint_background(xv, dx, dy, dw, dh, 0);
    xv->expose_redraw = 0; /* background + image are both refreshed by this put */

    int verify = xv->need_put_verify;
    if (verify) g_xerr = 0;

    int rc;
    if (xv->use_xsync_pacing) {
        rc = X.XvShmPutImage(xv->dpy, xv->port, xv->win, xv->gc, xv->buf[idx].img,
                             0, 0, (unsigned int)xv->src_w, (unsigned int)xv->src_h,
                             dx, dy, dw, dh, False);
        X.XSync(xv->dpy, False);
        if (rc != Success || (verify && g_xerr)) {
            lg("ERROR: XvShmPutImage failed (xsync rc=%d xerr=%d)", rc, g_xerr);
            return -21;
        }
        xv->need_put_verify = 0;
        xv->buf[idx].in_flight = 0;
        xv->last_presented = idx;
        return 1;
    }

    rc = X.XvShmPutImage(xv->dpy, xv->port, xv->win, xv->gc, xv->buf[idx].img,
                         0, 0, (unsigned int)xv->src_w, (unsigned int)xv->src_h,
                         dx, dy, dw, dh, True);
    if (verify) {
        X.XSync(xv->dpy, False);
        if (rc != Success || g_xerr) {
            lg("ERROR: XvShmPutImage verify failed (rc=%d xerr=%d)", rc, g_xerr);
            return -21;
        }
        xv->need_put_verify = 0;
    } else {
        if (rc != Success) {
            lg("ERROR: XvShmPutImage failed (rc=%d)", rc);
            return -21;
        }
        X.XFlush(xv->dpy);
    }
    xv->buf[idx].in_flight = 1;
    xv->buf[idx].put_ms = mono_ms();
    xv->last_presented = idx;
    return 1;
}

static void drain_x_events(xv_ctx_t *xv)
{
    if (!xv->dpy) return;
    while (X.XPending(xv->dpy) > 0) {
        XEvent ev;
        X.XNextEvent(xv->dpy, &ev);
        if (ev.type == xv->shm_ev_base + ShmCompletion) {
            const XShmCompletionEvent *se = (const XShmCompletionEvent *)&ev;
            for (int i = 0; i < NUM_SHM_BUFS; i++) {
                if (xv->buf[i].attached && xv->buf[i].in_flight &&
                    xv->buf[i].shminfo.shmseg == se->shmseg) {
                    xv->buf[i].in_flight = 0;
                    xv->saw_shm_completion = 1;
                }
            }
        } else if (xv->win && ev.type == UnmapNotify && ev.xunmap.window == xv->win) {
            /* Immediately release Xv overlay port & SHM buffers so AppCamera has zero contention */
            xv->mapped = 0;
            xv_release_port_and_bufs(xv);
            /* Someone else took the screen: hold the next map attempt for one 150ms period so a frame that
             * is still pending cannot pop the window back up before aahu's SIGTERM arrives */
            xv->last_cam_chk_ms = mono_ms();
        } else if (xv->win && ev.type == DestroyNotify && ev.xdestroywindow.window == xv->win) {
            xv->mapped = 0;
            xv->win = 0;
            xv_release_port_and_bufs(xv);
            g_quit = 1;
        } else if (xv->win && ev.type == MapNotify && ev.xmap.window == xv->win) {
            xv->mapped = 1;
            xv->bg_dirty = 1;
        } else if (xv->win && ev.type == ConfigureNotify && ev.xconfigure.window == xv->win) {
            int nw = ev.xconfigure.width > 0 ? ev.xconfigure.width : 1;
            int nh = ev.xconfigure.height > 0 ? ev.xconfigure.height : 1;
            if (nw != xv->win_w || nh != xv->win_h) {
                xv->win_w = nw;
                xv->win_h = nh;
                xv->bg_dirty = 1;
            }
        } else if (xv->win && ev.type == Expose && ev.xexpose.window == xv->win && ev.xexpose.count == 0) {
            /* Flag only: this runs inside wait_overlay_idle(), so a put from here would recurse and overlap.
             * The main loop redraws last_presented once nothing is in flight. */
            xv->bg_dirty = 1;
            xv->expose_redraw = 1;
        }
    }
}

static int check_shm_timeout(xv_ctx_t *xv)
{
    if (!xv->mapped || !xv->port_grabbed || xv->use_xsync_pacing || !xv->saw_shm_completion) return 0;
    uint64_t now = mono_ms();
    for (int i = 0; i < NUM_SHM_BUFS; i++) {
        if (xv->buf[i].in_flight && now - xv->buf[i].put_ms >= 2000) {
            /* Attempt one bounded XSync + drain recovery before declaring stall */
            g_xerr = 0;
            X.XSync(xv->dpy, False);
            drain_x_events(xv);
            if (!g_xerr && !xv->buf[i].in_flight) return 0;
            lg("ERROR: XShm completion timeout >=2s on buf[%d] (xerr=%d)", i, g_xerr);
            return -1;
        }
    }
    return 0;
}

/* Next writable SHM buffer, or -1 (unmapped, or still owned by the server). Never waits: the bounded wait
 * and the ShmCompletion/XSync decision both live in wait_overlay_idle(). */
static int acquire_free_buf(xv_ctx_t *xv)
{
    if (!xv->mapped || !xv->port_grabbed) return -1;
    for (int k = 0; k < NUM_SHM_BUFS; k++) {
        int idx = (xv->next_buf + k) % NUM_SHM_BUFS;
        if (xv->buf[idx].attached && !xv->buf[idx].in_flight) {
            xv->next_buf = (idx + 1) % NUM_SHM_BUFS;
            return idx;
        }
    }
    return -1;
}

/* Show one decoded frame. The overlay is checked BEFORE the 1.38MB copy, so a refused frame costs no copy.
 * Returns 1 if presented, 0 if busy or unmapped (caller keeps the frame pending), -21 on Xv/XError. */
static int present_frame(xv_ctx_t *xv, const AVFrame *f)
{
    int irc = wait_overlay_idle(xv);
    if (irc < 0) return irc;
    if (irc > 0) return 0;
    int idx = acquire_free_buf(xv);
    if (idx < 0) return 0;
    uint64_t t0 = mono_ms(); /* pace start-to-start, or copy + put time would stretch every interval */
    copy_frame_to_xv(f, xv->buf[idx].img, xv->fmt_id);
    int prc = xv_put_buf(xv, idx);
    if (prc > 0) xv->last_present_ms = t0;
    return prc;
}

/* ---------- Adaptive presentation pacer ----------
 * Every AU is still decoded (H.264 references need it); only the SHM copy + XvShmPutImage is paced.
 * One Atom core is shared by USB/TLS, decode, Xorg and the OEM shell, so when decoding slows down or the
 * overlay keeps refusing frames the display rate drops at once, then climbs one tier per 1.5s of calm. */
#define PACE_NORMAL       0     /* start tier (30 FPS): matches v7.5-beta smooth 25.9 disp_fps */
#define PACE_BUSY_HEAVY   6     /* sustained overlay refusals ... */
#define PACE_BUSY_WIN_MS  1000  /* ... within this window step down gently */
#define PACE_UP_STABLE_MS 1200

static const struct { int fps; int interval_ms; double max_dec_ms; } pace_tiers[] = {
    { 30, 33, 28.0 },           /* light/normal: never artificially throttle smooth 720p decode */
    { 24, 42, 46.0 },           /* moderate */
    { 20, 50, 1e9 }             /* heavy floor: never collapse to 12 FPS (4.8-9.7 disp_fps regression!) */
};
#define PACE_TIERS ((int)(sizeof pace_tiers / sizeof pace_tiers[0]))

typedef struct {
    int fixed_fps;                      /* -f N (5..30); 0 = adaptive */
    int tier;                           /* index into pace_tiers */
    double dec_ema_ms;
    uint64_t busy_ms[PACE_BUSY_HEAVY];  /* ring: when the overlay last refused a frame */
    int busy_pos;                       /* oldest ring entry */
    uint64_t calm_since_ms;             /* 0 = load does not justify a faster tier right now */
} pacer_t;

static int pacer_fps(const pacer_t *p)
{
    return p->fixed_fps > 0 ? p->fixed_fps : pace_tiers[p->tier].fps;
}

static void pacer_update(pacer_t *p, uint64_t now_ms)
{
    uint64_t oldest = p->busy_ms[p->busy_pos];
    uint64_t latest = p->busy_ms[(p->busy_pos + PACE_BUSY_HEAVY - 1) % PACE_BUSY_HEAVY];
    int want = 0;
    while (want < PACE_TIERS - 1 && p->dec_ema_ms > pace_tiers[want].max_dec_ms) want++;
    if (want < PACE_NORMAL && latest && now_ms - latest < PACE_UP_STABLE_MS) want = PACE_NORMAL;
    if (oldest && now_ms - oldest < PACE_BUSY_WIN_MS) want = PACE_TIERS - 1;

    if (want > p->tier) {               /* overload: step down immediately */
        p->tier = want;
        p->calm_since_ms = 0;
    } else if (want == p->tier) {
        p->calm_since_ms = 0;
    } else if (p->calm_since_ms == 0) {
        p->calm_since_ms = now_ms;
    } else if (now_ms - p->calm_since_ms >= PACE_UP_STABLE_MS) {
        p->tier--;
        p->calm_since_ms = now_ms;
    }
}

static void pacer_note_decode(pacer_t *p, double dec_ms, uint64_t now_ms)
{
    if (dec_ms > 100.0) dec_ms = 100.0; /* one preempted frame is not a trend */
    p->dec_ema_ms += (dec_ms - p->dec_ema_ms) / 16.0;
    pacer_update(p, now_ms);
}

static void pacer_note_busy(pacer_t *p, uint64_t now_ms)
{
    p->busy_ms[p->busy_pos] = now_ms;
    p->busy_pos = (p->busy_pos + 1) % PACE_BUSY_HEAVY;
    pacer_update(p, now_ms);
}

/* Earliest time the next new frame may be shown (0 = nothing on screen yet, show it now) */
static uint64_t present_due_ms(const xv_ctx_t *xv, const pacer_t *p)
{
    if (xv->last_presented < 0 || xv->last_present_ms == 0) return 0;
    int gap = p->fixed_fps > 0 ? (1000 + p->fixed_fps - 1) / p->fixed_fps : pace_tiers[p->tier].interval_ms;
    return xv->last_present_ms + (uint64_t)gap;
}

static int pkt_has_idr(const uint8_t *d, int n)
{
    int i = 0;
    while (i + 3 < n) {
        int sc = 0;
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) sc = 3;
            else if (i + 4 < n && d[i + 2] == 0 && d[i + 3] == 1) sc = 4;
        }
        if (sc) {
            if ((d[i + sc] & 0x1f) == 5) return 1;
            i += sc + 1;
        } else {
            i++;
        }
    }
    return 0;
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

static uint32_t hash_frame_yuv420(uint32_t crc, const AVFrame *f)
{
    int w = f->width, h = f->height;
    int cw = (w + 1) / 2, ch = (h + 1) / 2;
    for (int y = 0; y < h; y++)
        crc = crc32_update(crc, f->data[0] + (ptrdiff_t)y * f->linesize[0], (size_t)w);
    for (int y = 0; y < ch; y++)
        crc = crc32_update(crc, f->data[1] + (ptrdiff_t)y * f->linesize[1], (size_t)cw);
    for (int y = 0; y < ch; y++)
        crc = crc32_update(crc, f->data[2] + (ptrdiff_t)y * f->linesize[2], (size_t)cw);
    return crc;
}

/* Cheap stream facts for the stats line: is this access unit non-reference (only those get faster with -l nonref),
 * and how many slices has it (slice threads need >1)? The NAL walk stops at the first slice unless count_all. */
static void au_facts(const uint8_t *d, int n, int count_all, int *nonref, int *slices)
{
    *nonref = 0;
    *slices = 0;
    for (int i = 0; i + 3 < n; i++) {
        if (d[i + 2] > 1) { i += 2; continue; }
        if (d[i] != 0 || d[i + 1] != 0 || d[i + 2] != 1) continue;
        int nt = d[i + 3] & 0x1f;
        if (nt == 1 || nt == 5) {
            if (++*slices == 1) *nonref = ((d[i + 3] & 0x60) == 0);
            if (!count_all) return;
        }
        i += 3;
    }
}

int main(int argc, char **argv)
{
    int win_w = 1280, win_h = 720, keep_aspect = 0;
    int threads = 1, thread_type = FF_THREAD_SLICE;
    int loop_filter = AVDISCARD_DEFAULT;
    const char *win_name = "gst-launch-0.10";
    const char *bench_file = NULL;
    int bench_mode = 0;
    int fps_cap = 0;
    long pref_port = 0;
    const char *env_port = getenv("DH_XV_PORT");
    if (env_port && env_port[0]) {
        char *ep = NULL;
        long v = strtol(env_port, &ep, 10);
        if (ep != env_port && (*ep == '\0' || *ep == ' ') && v > 0 && v <= 65535)
            pref_port = v;
    }
    int o;

    while ((o = getopt(argc, argv, "w:h:kt:T:l:n:f:p:b:B")) != -1) {
        switch (o) {
        case 'w': win_w = atoi(optarg); break;
        case 'h': win_h = atoi(optarg); break;
        case 'k': keep_aspect = 1; break;
        case 't': threads = atoi(optarg); break;
        case 'T':
            if (strcmp(optarg, "frame") == 0) thread_type = FF_THREAD_FRAME;
            else thread_type = FF_THREAD_SLICE;
            break;
        case 'l':
            if (strcmp(optarg, "nonref") == 0) loop_filter = AVDISCARD_NONREF;
            else if (strcmp(optarg, "all") == 0) loop_filter = AVDISCARD_ALL;
            else loop_filter = AVDISCARD_DEFAULT;
            break;
        case 'n': win_name = optarg; break;
        case 'f': fps_cap = atoi(optarg); break;
        case 'p': {
            char *ep = NULL;
            long v = strtol(optarg, &ep, 10);
            pref_port = (ep != optarg && *ep == '\0' && v > 0 && v <= 65535) ? v : 0;
            break;
        }
        case 'b': bench_mode = 1; bench_file = optarg; break;
        case 'B': bench_mode = 1; bench_file = "-"; break;
        default:
            fprintf(stderr, "usage: dh-h264dec [-w W -h H] [-k] [-t N -T slice|frame] [-l default|nonref|all] [-n name]\n"
                            "                  [-f max_fps (0=adaptive, 5..30)] [-p xv_port (0=auto)] [-b file|-B]\n");
            return 2;
        }
    }
    if (fps_cap <= 0) fps_cap = 0;
    else if (fps_cap < 5) fps_cap = 5;
    else if (fps_cap > 30) fps_cap = 30;
    if (win_w < 160) win_w = 160;
    if (win_h < 120) win_h = 120;
    if (threads < 1) threads = 1;
    if (threads > 4) threads = 4;

    if (!bench_mode) {
        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0)
            lg("WARN: prctl(PR_SET_PDEATHSIG) failed: %s", strerror(errno));
        if (getppid() == 1) return 0;
    }
    signal(SIGPIPE, SIG_IGN);
    signal(SIGTERM, on_sig);
    signal(SIGINT, on_sig);

    int infd = STDIN_FILENO;
    if (bench_mode && bench_file && strcmp(bench_file, "-") != 0) {
        infd = open(bench_file, O_RDONLY);
        if (infd < 0) { lg("cannot open %s: %s", bench_file, strerror(errno)); return 2; }
    } else {
        int fl = fcntl(infd, F_GETFL, 0);
        if (fl >= 0) fcntl(infd, F_SETFL, fl | O_NONBLOCK);
    }

    xv_ctx_t xv;
    memset(&xv, 0, sizeof xv);
    xv.init_w = win_w;
    xv.init_h = win_h;
    xv.keep_aspect = keep_aspect;
    xv.win_name = win_name;
    xv.pref_port = (XvPortID)pref_port;
    xv.last_presented = -1;
    for (int i = 0; i < NUM_SHM_BUFS; i++) xv.buf[i].shminfo.shmid = -1;
    xv.bg_dirty = 1;

    if (!bench_mode) {
        int xrc = xv_open_display(&xv);
        if (xrc != 0) return xrc;
    } else {
        crc32_init();
    }

    /* Enforce Intel Atom E6xx (Bonnell) max ISA (CMOV + MMX..SSSE3) even if benchmarked on a newer CPU */
    av_log_set_level(AV_LOG_FATAL);
    {
        int cf = av_get_cpu_flags();
        av_force_cpu_flags(cf & (AV_CPU_FLAG_CMOV | AV_CPU_FLAG_MMX | AV_CPU_FLAG_MMXEXT |
                                 AV_CPU_FLAG_SSE | AV_CPU_FLAG_SSE2 | AV_CPU_FLAG_SSE3 |
                                 AV_CPU_FLAG_SSSE3 | AV_CPU_FLAG_ATOM));
        if (!bench_mode)
            lg("cpu flags clamped to 0x%x (Atom CMOV+SSSE3 max; raw=0x%x; bufs=%d)",
               av_get_cpu_flags(), cf, NUM_SHM_BUFS);
    }

    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    if (!codec) { lg("H.264 decoder missing in libavcodec"); xv_close(&xv); return 22; }
    AVCodecParserContext *parser = av_parser_init(AV_CODEC_ID_H264);
    if (!parser) { lg("H.264 parser init failed"); xv_close(&xv); return 22; }
    parser->flags &= ~PARSER_FLAG_COMPLETE_FRAMES;

    AVCodecContext *avctx = avcodec_alloc_context3(codec);
    if (!avctx) { lg("avcodec_alloc_context3 failed"); av_parser_close(parser); xv_close(&xv); return 22; }
    avctx->thread_count = threads;
    if (threads == 1) {
        avctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    } else {
        avctx->thread_type = thread_type;
        if (thread_type == FF_THREAD_FRAME) avctx->flags &= ~AV_CODEC_FLAG_LOW_DELAY;
        else avctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    }
    avctx->skip_loop_filter = loop_filter;
    avctx->max_pixels = MAX_PIXELS;
    if (avcodec_open2(avctx, codec, NULL) < 0) {
        lg("avcodec_open2 failed");
        avcodec_free_context(&avctx);
        av_parser_close(parser);
        xv_close(&xv);
        return 22;
    }
    pacer_t pacer;
    memset(&pacer, 0, sizeof pacer);
    pacer.fixed_fps = fps_cap;
    pacer.tier = PACE_NORMAL;
    pacer.dec_ema_ms = 20.0;
    if (!bench_mode)
        lg("decoder ready: threads=%d active_type=%d skip_lf=%d aspect=%d pacer=%s cap=%d",
           avctx->thread_count, avctx->active_thread_type, loop_filter, keep_aspect,
           fps_cap > 0 ? "fixed" : "adaptive", pacer_fps(&pacer));

    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();
    AVFrame *pending_frame = av_frame_alloc();
    uint8_t *inbuf = av_malloc(IN_CHUNK_SZ + AV_INPUT_BUFFER_PADDING_SIZE);
    if (!pkt || !frame || !pending_frame || !inbuf) {
        lg("OOM allocating decoder buffers");
        if (inbuf) av_free(inbuf);
        if (pending_frame) av_frame_free(&pending_frame);
        if (frame) av_frame_free(&frame);
        if (pkt) av_packet_free(&pkt);
        avcodec_free_context(&avctx);
        av_parser_close(parser);
        xv_close(&xv);
        return 22;
    }

    int cur_w = 0, cur_h = 0, has_pending_frame = 0;
    int eof = 0, flushed_parser = 0, flushed_dec = 0;
    int exit_code = 0;
    size_t in_pos = 0, in_len = 0;
    size_t au_accum = 0;
    int zero_prog_cnt = 0;
    int send_err_streak = 0;
    uint64_t first_au_ms = 0, first_idr_ms = 0, last_frame_ms = 0;
    int aus_total = 0, aus_since_idr = 0, aus_since_last_frame = 0;
    unsigned long total_frames = 0;
    unsigned long win_dec_frames = 0, win_disp_frames = 0, win_skips = 0, win_paced = 0;
    uint64_t win_t0_ms = mono_ms();
    uint64_t stats_interval_ms = 5000;
    uint64_t win_dec_us[512];
    int win_dec_n = 0;
    uint64_t bench_t0_us = mono_us();
    uint64_t bench_samples_cap = 16384;
    uint64_t *bench_us = bench_mode ? calloc(bench_samples_cap, sizeof(uint64_t)) : NULL;
    size_t bench_n = 0;
    uint32_t bench_crc = 0;
    unsigned long win_aus = 0, win_nonref = 0, slice_aus = 0, slice_sum = 0;

    while (!g_quit) {
        if (!bench_mode) {
            drain_x_events(&xv);
            if (g_quit) break;
            if (check_shm_timeout(&xv) != 0) { exit_code = 23; break; }
            /* Something is waiting to be drawn but the very first put was never acknowledged: settle
             * ShmCompletion vs XSync pacing now, or a static screen could wait forever */
            if ((has_pending_frame || xv.expose_redraw) && !xv.saw_shm_completion && xv_any_in_flight(&xv)) {
                int irc = wait_overlay_idle(&xv);
                if (irc < 0) { exit_code = -irc; break; }
            }
            /* Retry a deferred mapping, or show the paced/skipped frame once it is due and Overlay2 is idle */
            if (has_pending_frame) {
                uint64_t now = mono_ms();
                if (!xv.mapped || (now >= present_due_ms(&xv, &pacer) && !xv_any_in_flight(&xv))) {
                    int wrc = xv_ensure_ready_and_mapped(&xv, pending_frame->width, pending_frame->height, now, 0);
                    if (wrc < 0) { exit_code = -wrc; break; }
                    if (wrc == 0 && xv.mapped) {
                        int prc = present_frame(&xv, pending_frame);
                        if (prc < 0) { exit_code = -prc; break; }
                        if (prc > 0) {
                            xv.disp_frames++;
                            win_disp_frames++;
                            xv.consec_skips = 0;
                            av_frame_unref(pending_frame);
                            has_pending_frame = 0;
                        }
                    }
                }
            }
            /* Expose: redraw what is on screen (a new frame shown above has already cleared the flag) */
            if (xv.expose_redraw && xv.last_presented >= 0 && xv.mapped && xv.port_grabbed &&
                !xv_any_in_flight(&xv)) {
                int prc = xv_put_buf(&xv, xv.last_presented);
                if (prc < 0) { exit_code = -prc; break; }
            }
        }

        if (in_pos >= in_len && !eof) {
            struct pollfd pfds[2];
            int np = 0;
            int tmo = 50;
            pfds[np].fd = infd; pfds[np].events = POLLIN; pfds[np].revents = 0; np++;
            if (!bench_mode && xv.dpy) {
                pfds[np].fd = X.p_ConnectionNumber(xv.dpy);
                pfds[np].events = POLLIN;
                pfds[np].revents = 0;
                np++;
                if (has_pending_frame && xv.mapped) {
                    /* Wake up in time to flush the paced frame, also when no further video arrives */
                    uint64_t now = mono_ms(), due = present_due_ms(&xv, &pacer);
                    tmo = 15;
                    if (due > now && due - now < 15) tmo = (int)(due - now);
                }
                /* Events that a round trip already pulled into Xlib's queue do not wake poll() */
                if (X.XPending(xv.dpy) > 0) tmo = 0;
            }
            int pr = poll(pfds, np, tmo);
            if (pr < 0) {
                if (errno == EINTR) continue;
                exit_code = 0;
                break;
            }
            if (pr == 0) continue;
            if (!bench_mode && np > 1) {
                if (pfds[1].revents & (POLLHUP | POLLERR | POLLNVAL)) {
                    exit_code = 30;
                    break;
                }
                if (pfds[1].revents & POLLIN) drain_x_events(&xv);
                if (g_quit) break;
            }
            if (pfds[0].revents & POLLNVAL) { exit_code = 0; break; }
            if (!(pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            ssize_t r = read(infd, inbuf, IN_CHUNK_SZ);
            if (r < 0) {
                if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
                eof = 1;
            } else if (r == 0) {
                eof = 1;
            } else {
                in_pos = 0;
                in_len = (size_t)r;
                memset(inbuf + in_len, 0, AV_INPUT_BUFFER_PADDING_SIZE);
            }
        }

        uint8_t *parse_out = NULL;
        int parse_sz = 0;
        int consumed = 0;
        int send_eof_dec = 0;

        if (in_pos < in_len) {
            consumed = av_parser_parse2(parser, avctx, &parse_out, &parse_sz,
                                        inbuf + in_pos, (int)(in_len - in_pos),
                                        AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            if (consumed < 0) {
                lg("av_parser_parse2 error %d -> clean restart", consumed);
                exit_code = 31;
                break;
            }
            if (consumed == 0 && parse_sz == 0) {
                if (++zero_prog_cnt >= 16) {
                    lg("parser zero-progress stall -> clean restart");
                    exit_code = 31;
                    break;
                }
                continue;
            }
            zero_prog_cnt = 0;
            in_pos += (size_t)consumed;
            au_accum += (size_t)consumed;
            if ((au_accum > MAX_AU_ACCUM && parse_sz == 0) || parse_sz > MAX_AU_ACCUM) {
                lg("WARN: AU exceeded 2MB (accum=%zu sz=%d) -> clean restart", au_accum, parse_sz);
                exit_code = 31;
                break;
            }
        } else if (eof && !flushed_parser) {
            flushed_parser = 1;
            av_parser_parse2(parser, avctx, &parse_out, &parse_sz, NULL, 0,
                             AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
        } else if (eof && !flushed_dec) {
            flushed_dec = 1;
            send_eof_dec = 1;
        } else if (eof) {
            break;
        }

        if (parse_sz > 0) {
            uint64_t now_au = mono_ms();
            au_accum = 0;
            aus_total++;
            if (first_au_ms == 0) first_au_ms = now_au;
            if (total_frames == 0) {
                if (first_idr_ms == 0 && pkt_has_idr(parse_out, parse_sz)) {
                    first_idr_ms = now_au;
                }
                if (first_idr_ms > 0) {
                    aus_since_idr++;
                    if (aus_since_idr >= 30 && now_au - first_idr_ms >= 3000) {
                        lg("ERROR: silent black-screen watchdog triggered (%d AUs >=3s after IDR, 0 frames)",
                           aus_since_idr);
                        exit_code = 22;
                        break;
                    }
                } else if (aus_total >= 90 && now_au - first_au_ms >= 6000) {
                    lg("WARN: no-IDR startup watchdog triggered (%d AUs >=6s) -> clean restart", aus_total);
                    exit_code = 31;
                    break;
                }
            } else {
                aus_since_last_frame++;
                if (aus_since_last_frame >= 45 && last_frame_ms > 0 && now_au - last_frame_ms >= 4000) {
                    lg("WARN: mid-stream decode stall (%d AUs >=4s) -> clean restart", aus_since_last_frame);
                    exit_code = 31;
                    break;
                }
            }
            pkt->data = parse_out;
            pkt->size = parse_sz;
            if (!bench_mode) {
                int nonref = 0, slices = 0;
                int all = (slice_aus < 60);     /* full slice count on the first 60 pictures only */
                au_facts(parse_out, parse_sz, all, &nonref, &slices);
                if (slices > 0) {
                    win_aus++;
                    win_nonref += (unsigned long)nonref;
                    if (all) { slice_aus++; slice_sum += (unsigned long)slices; }
                }
            }
        } else if (!send_eof_dec) {
            continue;
        }

        uint64_t t_dec0 = mono_us();
        int sent = 0;
        while (!sent && !g_quit) {
            int sr = avcodec_send_packet(avctx, send_eof_dec ? NULL : pkt);
            if (sr == 0 || sr == AVERROR_EOF) {
                sent = 1;
            } else if (sr == AVERROR(EAGAIN)) {
                /* drain frames below */
            } else {
                send_err_streak++;
                if (send_err_streak == 8) {
                    lg("WARN: 8 consecutive send errors (last=%d) -> flushing decoder", sr);
                    avcodec_flush_buffers(avctx);
                } else if (send_err_streak >= 16) {
                    lg("ERROR: 16 consecutive send errors (last=%d) -> aborting", sr);
                    exit_code = 22;
                    break;
                }
                sent = 1;
            }

            for (;;) {
                int rr = avcodec_receive_frame(avctx, frame);
                if (rr == AVERROR(EAGAIN) || rr == AVERROR_EOF) break;
                if (rr < 0) continue;
                uint64_t t_dec_us = mono_us() - t_dec0;
                t_dec0 = mono_us();

                if (frame->format != AV_PIX_FMT_YUV420P && frame->format != AV_PIX_FMT_YUVJ420P) {
                    lg("unsupported pixel format %d", frame->format);
                    av_frame_unref(frame);
                    exit_code = 22;
                    break;
                }
                if (frame->width <= 0 || frame->height <= 0 ||
                    frame->width > MAX_DIM || frame->height > MAX_DIM ||
                    (int64_t)frame->width * (int64_t)frame->height > MAX_PIXELS) {
                    lg("unsupported frame size %dx%d", frame->width, frame->height);
                    av_frame_unref(frame);
                    exit_code = 22;
                    break;
                }

                send_err_streak = 0;
                total_frames++;
                win_dec_frames++;
                last_frame_ms = mono_ms();
                aus_since_last_frame = 0;
                if (win_dec_n < 512) win_dec_us[win_dec_n++] = t_dec_us;

                if (bench_mode) {
                    if (bench_us && bench_n < bench_samples_cap) bench_us[bench_n++] = t_dec_us;
                    bench_crc = hash_frame_yuv420(bench_crc, frame);
                    cur_w = frame->width; cur_h = frame->height;
                } else {
                    pacer_note_decode(&pacer, (double)t_dec_us / 1000.0, last_frame_ms);
                    int wrc = xv_ensure_ready_and_mapped(&xv, frame->width, frame->height, last_frame_ms, 0);
                    if (wrc < 0) {
                        av_frame_unref(frame);
                        exit_code = -wrc;
                        break;
                    }
                    cur_w = frame->width;
                    cur_h = frame->height;
                    int was_shown = 0;
                    if (wrc == 0 && xv.mapped) {
                        uint64_t due_ms = present_due_ms(&xv, &pacer);
                        uint64_t pace_tol = (pacer.fixed_fps == 0) ? 8ULL : 0ULL;
                        if (due_ms > 0 && last_frame_ms + pace_tol < due_ms) {
                            win_paced++; /* adaptive: skip only if >8ms early (avoids beat-frequency halving); fixed -f stays strict */
                        } else {
                            int prc = present_frame(&xv, frame);
                            if (prc < 0) {
                                av_frame_unref(frame);
                                exit_code = -prc;
                                break;
                            }
                            if (prc > 0) {
                                was_shown = 1;
                            } else if (xv.mapped) {
                                /* Overlay still busy after the bounded wait (check_shm_timeout() at the top
                                 * of the main loop handles a server that never finishes) */
                                xv.pres_skips++;
                                xv.consec_skips++;
                                win_skips++;
                                pacer_note_busy(&pacer, mono_ms());
                            }
                        }
                    }
                    if (was_shown) {
                        xv.disp_frames++;
                        win_disp_frames++;
                        xv.consec_skips = 0;
                        if (has_pending_frame) {
                            av_frame_unref(pending_frame);
                            has_pending_frame = 0;
                        }
                    } else {
                        /* Early, busy, or deferred (AppCamera / awaiting MapNotify): keep only the latest */
                        av_frame_unref(pending_frame);
                        av_frame_move_ref(pending_frame, frame);
                        has_pending_frame = 1;
                    }
                    t_dec0 = mono_us(); /* presentation time must not count as decode time */
                }
                av_frame_unref(frame);
            }
            if (exit_code != 0) break;
        }
        if (exit_code != 0) break;

        if (!bench_mode) {
            uint64_t now = mono_ms();
            if (now - win_t0_ms >= stats_interval_ms) {
                double dt = (double)(now - win_t0_ms);
                double avg_ms = 0, p95_ms = 0, max_ms = 0;
                if (win_dec_n > 0) {
                    qsort(win_dec_us, (size_t)win_dec_n, sizeof(uint64_t), cmp_u64);
                    uint64_t sum = 0;
                    for (int i = 0; i < win_dec_n; i++) sum += win_dec_us[i];
                    avg_ms = (double)sum / (double)win_dec_n / 1000.0;
                    int p95i = (int)((win_dec_n - 1) * 95 / 100);
                    p95_ms = (double)win_dec_us[p95i] / 1000.0;
                    max_ms = (double)win_dec_us[win_dec_n - 1] / 1000.0;
                }
                lg("stats: res=%dx%d fmt=%s thr=%d(type=%d b=%d) dec_fps=%.1f disp_fps=%.1f dec_ms=%.1f/%.1f/%.1f(avg/p95/max) skips=%lu paced=%lu cap=%d nonref=%lu/%lu slices=%.1f",
                   cur_w, cur_h, fmt_name(xv.fmt_id), avctx->thread_count, avctx->active_thread_type,
                   avctx->has_b_frames, (double)win_dec_frames * 1000.0 / dt,
                   (double)win_disp_frames * 1000.0 / dt, avg_ms, p95_ms, max_ms, win_skips, win_paced,
                   pacer_fps(&pacer), win_nonref, win_aus,
                   slice_aus ? (double)slice_sum / (double)slice_aus : 0.0);
                win_t0_ms = now;
                win_aus = win_nonref = 0;
                stats_interval_ms = 30000;
                win_dec_frames = win_disp_frames = win_skips = win_paced = 0;
                win_dec_n = 0;
            }
        }
    }

    if (bench_mode) {
        double elapsed_ms = (double)(mono_us() - bench_t0_us) / 1000.0;
        double avg_ms = 0, p95_ms = 0, max_ms = 0;
        if (bench_n > 0 && bench_us) {
            qsort(bench_us, bench_n, sizeof(uint64_t), cmp_u64);
            uint64_t sum = 0;
            for (size_t i = 0; i < bench_n; i++) sum += bench_us[i];
            avg_ms = (double)sum / (double)bench_n / 1000.0;
            p95_ms = (double)bench_us[(bench_n - 1) * 95 / 100] / 1000.0;
            max_ms = (double)bench_us[bench_n - 1] / 1000.0;
        }
        printf("BENCH res=%dx%d frames=%lu elapsed_ms=%.1f dec_fps=%.1f dec_ms=%.2f/%.2f/%.2f(avg/p95/max) thr=%d(type=%d b=%d) crc32=0x%08x\n",
               cur_w, cur_h, total_frames, elapsed_ms,
               elapsed_ms > 0 ? (double)total_frames * 1000.0 / elapsed_ms : 0.0,
               avg_ms, p95_ms, max_ms, avctx->thread_count, avctx->active_thread_type,
               avctx->has_b_frames, bench_crc);
        free(bench_us);
    }

    av_free(inbuf);
    av_frame_free(&pending_frame);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&avctx);
    av_parser_close(parser);
    if (exit_code != 30) xv_close(&xv);
    if (infd != STDIN_FILENO) close(infd);
    return exit_code;
}
