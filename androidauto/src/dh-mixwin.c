/*
 * dh-mixwin.c - Hardened LD_PRELOAD X11/XCB window normalizer for GStreamer MixVideoSink
 * on 2014-2015 Genesis DH (Intel Atom E6xx / EMGD 1.18 / Xorg 1.9 dual-screen 1280x1440).
 *
 * Fixes applied from Codex (gpt-6-astra) + Claude (opus) dual inspection:
 *   - Linked with -Wl,--no-as-needed -ldl -lX11 -lxcb so RTLD_NEXT ALWAYS resolves Xlib/XCB
 *     even when stock gst-launch-0.10 loads libgstmixvideoplugin.so with G_MODULE_BIND_LOCAL.
 *   - AppCamera safety gate before XMapWindow/XMapRaised/xcb_map_window[_checked]: queries
 *     root children for a viewable AppCamera window and blocks mapping while camera is up.
 *   - Never promotes tiny (<320x240) helper windows to fullscreen gst-launch-0.10 on map.
 *   - Normalizes width-only or height-only partial configures on already-video windows.
 *   - Tracks (win, conn, is_video) with cleanup on XDestroyWindow/XCloseDisplay/xcb_disconnect
 *     plus round-robin eviction so tracking slots never leak or match reused XIDs across conns.
 *
 * Build (Wheezy i386):
 *   gcc -std=gnu99 -march=atom -mtune=atom -O2 -m32 -shared -fPIC -Wall -Wextra \
 *       -o libdh-mixwin.so dh-mixwin.c -Wl,--no-as-needed -ldl -lX11 -lxcb
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <xcb/xcb.h>

#define MAX_TRACKED 32

typedef struct {
    unsigned long win;
    void *conn;
    int is_video;
} tracked_t;

static tracked_t g_tracked[MAX_TRACKED];
static int g_next_evict = 0;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_logged = 0;
static __thread int g_in_hook = 0;

static int get_target_w(void)
{
    const char *e = getenv("DH_MIXWIN_W");
    if (e && *e) {
        int v = atoi(e);
        if (v >= 320 && v <= 1920) return v;
    }
    return 1280;
}

static int get_target_h(void)
{
    const char *e = getenv("DH_MIXWIN_H");
    if (e && *e) {
        int v = atoi(e);
        if (v >= 240 && v <= 1080) return v;
    }
    return 720;
}

static const char *get_win_name(void)
{
    const char *e = getenv("DH_MIXWIN_NAME");
    return (e && *e) ? e : "gst-launch-0.10";
}

static int is_video_size(unsigned int w, unsigned int h)
{
    return (w >= 320 && h >= 240);
}

static void track_win(void *conn, unsigned long w, int is_video)
{
    if (!w) return;
    pthread_mutex_lock(&g_lock);
    int free_i = -1;
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].win == w && g_tracked[i].conn == conn) {
            if (is_video) g_tracked[i].is_video = 1;
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if (free_i < 0 && g_tracked[i].win == 0) free_i = i;
    }
    int slot = (free_i >= 0) ? free_i : (g_next_evict++ % MAX_TRACKED);
    g_tracked[slot].win = w;
    g_tracked[slot].conn = conn;
    g_tracked[slot].is_video = is_video ? 1 : 0;
    pthread_mutex_unlock(&g_lock);
}

static void untrack_win(void *conn, unsigned long w)
{
    if (!w) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].win == w && (!conn || g_tracked[i].conn == conn)) {
            g_tracked[i].win = 0;
            g_tracked[i].conn = NULL;
            g_tracked[i].is_video = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void untrack_conn(void *conn)
{
    if (!conn) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].conn == conn) {
            g_tracked[i].win = 0;
            g_tracked[i].conn = NULL;
            g_tracked[i].is_video = 0;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* Returns 0 if untracked, 1 if tracked non-video root child, 2 if tracked video window */
static int tracked_state(void *conn, unsigned long w)
{
    if (!w) return 0;
    int st = 0;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].win == w && g_tracked[i].conn == conn) {
            st = g_tracked[i].is_video ? 2 : 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
    return st;
}

static void mark_video(void *conn, unsigned long w)
{
    if (!w) return;
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_TRACKED; i++) {
        if (g_tracked[i].win == w && g_tracked[i].conn == conn) {
            g_tracked[i].is_video = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_lock);
}

static void log_tagged_once(const char *api, unsigned long w,
                            int ox, int oy, unsigned int ow, unsigned int oh,
                            int tw, int th, const char *name)
{
    if (__sync_val_compare_and_swap(&g_logged, 0, 1) == 0) {
        fprintf(stderr, "[dh-mixwin] tagged %s win=0x%lx (%ux%u+%d+%d -> %dx%d+0+0 name='%s')\n",
                api, w, ow, oh, ox, oy, tw, th, name);
        fflush(stderr);
    }
}

/* ==================== AppCamera safety check ==================== */

/* Returns 1 if a viewable AppCamera top-level window is currently present on X display */
static int xlib_camera_is_up(Display *dpy)
{
    if (!dpy) return 0;
    static Status (*fn_qt)(Display *, Window, Window *, Window *, Window **, unsigned int *) = NULL;
    static Status (*fn_wa)(Display *, Window, XWindowAttributes *) = NULL;
    static Status (*fn_ch)(Display *, Window, XClassHint *) = NULL;
    static int (*fn_free)(void *) = NULL;
    static Window (*fn_drw)(Display *) = NULL;
    if (!fn_qt) fn_qt = (Status (*)(Display *, Window, Window *, Window *, Window **, unsigned int *))dlsym(RTLD_NEXT, "XQueryTree");
    if (!fn_wa) fn_wa = (Status (*)(Display *, Window, XWindowAttributes *))dlsym(RTLD_NEXT, "XGetWindowAttributes");
    if (!fn_ch) fn_ch = (Status (*)(Display *, Window, XClassHint *))dlsym(RTLD_NEXT, "XGetClassHint");
    if (!fn_free) fn_free = (int (*)(void *))dlsym(RTLD_NEXT, "XFree");
    if (!fn_drw) fn_drw = (Window (*)(Display *))dlsym(RTLD_NEXT, "XDefaultRootWindow");
    if (!fn_qt || !fn_wa || !fn_ch || !fn_free || !fn_drw) return 0;

    Window root = fn_drw(dpy);
    Window r_ret = 0, p_ret = 0;
    Window *kids = NULL;
    unsigned int nkids = 0;
    if (!fn_qt(dpy, root, &r_ret, &p_ret, &kids, &nkids) || !kids) return 0;

    int found = 0;
    for (unsigned int i = 0; i < nkids; i++) {
        XWindowAttributes a;
        if (!fn_wa(dpy, kids[i], &a) || a.map_state != IsViewable) continue;
        XClassHint ch = { NULL, NULL };
        if (fn_ch(dpy, kids[i], &ch)) {
            if ((ch.res_class && strcmp(ch.res_class, "AppCamera") == 0) ||
                (ch.res_name && strcmp(ch.res_name, "AppCamera") == 0)) {
                found = 1;
            }
            if (ch.res_name) fn_free(ch.res_name);
            if (ch.res_class) fn_free(ch.res_class);
            if (found) break;
        }
    }
    fn_free(kids);
    return found;
}

static int xcb_camera_is_up(xcb_connection_t *c)
{
    if (!c) return 0;
    static const xcb_setup_t *(*fn_setup)(xcb_connection_t *) = NULL;
    static xcb_screen_iterator_t (*fn_iter)(const xcb_setup_t *) = NULL;
    static xcb_query_tree_cookie_t (*fn_qt)(xcb_connection_t *, xcb_window_t) = NULL;
    static xcb_query_tree_reply_t *(*fn_qtr)(xcb_connection_t *, xcb_query_tree_cookie_t, xcb_generic_error_t **) = NULL;
    static xcb_window_t *(*fn_qtc)(const xcb_query_tree_reply_t *) = NULL;
    static int (*fn_qtl)(const xcb_query_tree_reply_t *) = NULL;
    static xcb_get_window_attributes_cookie_t (*fn_wa)(xcb_connection_t *, xcb_window_t) = NULL;
    static xcb_get_window_attributes_reply_t *(*fn_war)(xcb_connection_t *, xcb_get_window_attributes_cookie_t, xcb_generic_error_t **) = NULL;
    static xcb_get_property_cookie_t (*fn_gp)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_atom_t, xcb_atom_t, uint32_t, uint32_t) = NULL;
    static xcb_get_property_reply_t *(*fn_gpr)(xcb_connection_t *, xcb_get_property_cookie_t, xcb_generic_error_t **) = NULL;
    static void *(*fn_gpv)(const xcb_get_property_reply_t *) = NULL;
    static int (*fn_gpl)(const xcb_get_property_reply_t *) = NULL;

    if (!fn_setup) fn_setup = (const xcb_setup_t *(*)(xcb_connection_t *))dlsym(RTLD_NEXT, "xcb_get_setup");
    if (!fn_iter) fn_iter = (xcb_screen_iterator_t (*)(const xcb_setup_t *))dlsym(RTLD_NEXT, "xcb_setup_roots_iterator");
    if (!fn_qt) fn_qt = (xcb_query_tree_cookie_t (*)(xcb_connection_t *, xcb_window_t))dlsym(RTLD_NEXT, "xcb_query_tree");
    if (!fn_qtr) fn_qtr = (xcb_query_tree_reply_t *(*)(xcb_connection_t *, xcb_query_tree_cookie_t, xcb_generic_error_t **))dlsym(RTLD_NEXT, "xcb_query_tree_reply");
    if (!fn_qtc) fn_qtc = (xcb_window_t *(*)(const xcb_query_tree_reply_t *))dlsym(RTLD_NEXT, "xcb_query_tree_children");
    if (!fn_qtl) fn_qtl = (int (*)(const xcb_query_tree_reply_t *))dlsym(RTLD_NEXT, "xcb_query_tree_children_length");
    if (!fn_wa) fn_wa = (xcb_get_window_attributes_cookie_t (*)(xcb_connection_t *, xcb_window_t))dlsym(RTLD_NEXT, "xcb_get_window_attributes");
    if (!fn_war) fn_war = (xcb_get_window_attributes_reply_t *(*)(xcb_connection_t *, xcb_get_window_attributes_cookie_t, xcb_generic_error_t **))dlsym(RTLD_NEXT, "xcb_get_window_attributes_reply");
    if (!fn_gp) fn_gp = (xcb_get_property_cookie_t (*)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_atom_t, xcb_atom_t, uint32_t, uint32_t))dlsym(RTLD_NEXT, "xcb_get_property");
    if (!fn_gpr) fn_gpr = (xcb_get_property_reply_t *(*)(xcb_connection_t *, xcb_get_property_cookie_t, xcb_generic_error_t **))dlsym(RTLD_NEXT, "xcb_get_property_reply");
    if (!fn_gpv) fn_gpv = (void *(*)(const xcb_get_property_reply_t *))dlsym(RTLD_NEXT, "xcb_get_property_value");
    if (!fn_gpl) fn_gpl = (int (*)(const xcb_get_property_reply_t *))dlsym(RTLD_NEXT, "xcb_get_property_value_length");
    if (!fn_setup || !fn_iter || !fn_qt || !fn_qtr || !fn_qtc || !fn_qtl || !fn_wa || !fn_war || !fn_gp || !fn_gpr || !fn_gpv || !fn_gpl) return 0;

    const xcb_setup_t *s = fn_setup(c);
    if (!s) return 0;
    xcb_screen_iterator_t it = fn_iter(s);
    if (it.rem <= 0 || !it.data) return 0;
    xcb_query_tree_reply_t *qr = fn_qtr(c, fn_qt(c, it.data->root), NULL);
    if (!qr) return 0;

    int found = 0;
    int n = fn_qtl(qr);
    xcb_window_t *kids = fn_qtc(qr);
    for (int i = 0; i < n; i++) {
        xcb_get_window_attributes_reply_t *wa = fn_war(c, fn_wa(c, kids[i]), NULL);
        int viewable = (wa && wa->map_state == XCB_MAP_STATE_VIEWABLE);
        free(wa);
        if (!viewable) continue;
        xcb_get_property_reply_t *pr = fn_gpr(c, fn_gp(c, 0, kids[i], XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 0, 32), NULL);
        if (pr) {
            int plen = fn_gpl(pr);
            const char *pv = (const char *)fn_gpv(pr);
            if (pv && plen > 0) {
                /* WM_CLASS is "name\0class\0" */
                int pos = 0;
                while (pos < plen) {
                    int seg = 0;
                    while (pos + seg < plen && pv[pos + seg] != '\0') seg++;
                    if (seg == 9 && memcmp(pv + pos, "AppCamera", 9) == 0) {
                        found = 1;
                        break;
                    }
                    pos += seg + 1;
                }
            }
            free(pr);
            if (found) break;
        }
    }
    free(qr);
    return found;
}

/* ==================== Xlib helpers & hooks ==================== */

static int xlib_is_root(Display *dpy, Window parent)
{
    if (!dpy || !parent) return 0;
    static int (*fn_sc)(Display *) = NULL;
    static Window (*fn_rw)(Display *, int) = NULL;
    if (!fn_sc) fn_sc = (int (*)(Display *))dlsym(RTLD_NEXT, "XScreenCount");
    if (!fn_rw) fn_rw = (Window (*)(Display *, int))dlsym(RTLD_NEXT, "XRootWindow");
    if (fn_sc && fn_rw) {
        int n = fn_sc(dpy);
        if (n > 8) n = 8;
        for (int i = 0; i < n; i++) {
            if (fn_rw(dpy, i) == parent) return 1;
        }
        return 0;
    }
    static Window (*fn_drw)(Display *) = NULL;
    if (!fn_drw) fn_drw = (Window (*)(Display *))dlsym(RTLD_NEXT, "XDefaultRootWindow");
    return (fn_drw && fn_drw(dpy) == parent);
}

static void xlib_tag_window(Display *dpy, Window w, int tw, int th)
{
    static int (*fn_store)(Display *, Window, const char *) = NULL;
    static int (*fn_chg)(Display *, Window, Atom, Atom, int, int,
                         const unsigned char *, int) = NULL;
    if (!fn_store) fn_store = (int (*)(Display *, Window, const char *))dlsym(RTLD_NEXT, "XStoreName");
    if (!fn_chg) fn_chg = (int (*)(Display *, Window, Atom, Atom, int, int,
                                   const unsigned char *, int))dlsym(RTLD_NEXT, "XChangeProperty");

    const char *name = get_win_name();
    if (fn_store) {
        fn_store(dpy, w, name);
    }
    if (fn_chg) {
        char cls_buf[96];
        size_t nl = strlen(name);
        if (nl > 60) nl = 60;
        memcpy(cls_buf, name, nl);
        cls_buf[nl] = '\0';
        const char *res_cls = "DHMixVideo";
        size_t cl = strlen(res_cls);
        memcpy(cls_buf + nl + 1, res_cls, cl + 1);
        fn_chg(dpy, w, XA_WM_CLASS, XA_STRING, 8, PropModeReplace,
               (const unsigned char *)cls_buf, (int)(nl + 1 + cl + 1));

        /* WM_NORMAL_HINTS (18 32-bit fields; on Xlib format=32 uses unsigned long elements) */
        unsigned long hints[18];
        memset(hints, 0, sizeof(hints));
        hints[0] = (unsigned long)(USPosition | PPosition | USSize | PSize);
        hints[1] = 0;                 /* x */
        hints[2] = 0;                 /* y */
        hints[3] = (unsigned long)tw; /* width */
        hints[4] = (unsigned long)th; /* height */
        fn_chg(dpy, w, XA_WM_NORMAL_HINTS, XA_WM_SIZE_HINTS, 32, PropModeReplace,
               (const unsigned char *)hints, 18);
    }
}

Window XCreateSimpleWindow(Display *dpy, Window parent, int x, int y,
                           unsigned int width, unsigned int height,
                           unsigned int border_width, unsigned long border,
                           unsigned long background)
{
    static Window (*real_fn)(Display *, Window, int, int, unsigned int, unsigned int,
                             unsigned int, unsigned long, unsigned long) = NULL;
    if (!real_fn) {
        real_fn = (Window (*)(Display *, Window, int, int, unsigned int, unsigned int,
                              unsigned int, unsigned long, unsigned long))
                  dlsym(RTLD_NEXT, "XCreateSimpleWindow");
    }
    if (!real_fn) return 0;
    if (g_in_hook) {
        return real_fn(dpy, parent, x, y, width, height, border_width, border, background);
    }

    g_in_hook = 1;
    int ox = x, oy = y;
    unsigned int ow = width, oh = height;
    int tw = get_target_w(), th = get_target_h();
    int root_child = xlib_is_root(dpy, parent);
    int vid = root_child && is_video_size(width, height);
    if (vid) {
        x = 0; y = 0; width = (unsigned int)tw; height = (unsigned int)th; border_width = 0;
    }
    Window w = real_fn(dpy, parent, x, y, width, height, border_width, border, background);
    if (w && root_child) {
        track_win(dpy, (unsigned long)w, vid);
        if (vid) {
            xlib_tag_window(dpy, w, tw, th);
            log_tagged_once("XCreateSimpleWindow", (unsigned long)w, ox, oy, ow, oh, tw, th, get_win_name());
        }
    }
    g_in_hook = 0;
    return w;
}

Window XCreateWindow(Display *dpy, Window parent, int x, int y,
                     unsigned int width, unsigned int height,
                     unsigned int border_width, int depth,
                     unsigned int cls, Visual *visual,
                     unsigned long valuemask, XSetWindowAttributes *attributes)
{
    static Window (*real_fn)(Display *, Window, int, int, unsigned int, unsigned int,
                             unsigned int, int, unsigned int, Visual *,
                             unsigned long, XSetWindowAttributes *) = NULL;
    if (!real_fn) {
        real_fn = (Window (*)(Display *, Window, int, int, unsigned int, unsigned int,
                              unsigned int, int, unsigned int, Visual *,
                              unsigned long, XSetWindowAttributes *))
                  dlsym(RTLD_NEXT, "XCreateWindow");
    }
    if (!real_fn) return 0;
    if (g_in_hook) {
        return real_fn(dpy, parent, x, y, width, height, border_width, depth, cls, visual, valuemask, attributes);
    }

    g_in_hook = 1;
    int ox = x, oy = y;
    unsigned int ow = width, oh = height;
    int tw = get_target_w(), th = get_target_h();
    int root_child = xlib_is_root(dpy, parent) && (cls != InputOnly);
    int vid = root_child && is_video_size(width, height);
    if (vid) {
        x = 0; y = 0; width = (unsigned int)tw; height = (unsigned int)th; border_width = 0;
    }
    Window w = real_fn(dpy, parent, x, y, width, height, border_width, depth, cls, visual, valuemask, attributes);
    if (w && root_child) {
        track_win(dpy, (unsigned long)w, vid);
        if (vid) {
            xlib_tag_window(dpy, w, tw, th);
            log_tagged_once("XCreateWindow", (unsigned long)w, ox, oy, ow, oh, tw, th, get_win_name());
        }
    }
    g_in_hook = 0;
    return w;
}

int XMoveWindow(Display *dpy, Window w, int x, int y)
{
    static int (*real_fn)(Display *, Window, int, int) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *, Window, int, int))dlsym(RTLD_NEXT, "XMoveWindow");
    if (!real_fn) return 0;
    if (!g_in_hook && tracked_state(dpy, (unsigned long)w) == 2) {
        x = 0; y = 0;
    }
    return real_fn(dpy, w, x, y);
}

int XResizeWindow(Display *dpy, Window w, unsigned int width, unsigned int height)
{
    static int (*real_fn)(Display *, Window, unsigned int, unsigned int) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *, Window, unsigned int, unsigned int))dlsym(RTLD_NEXT, "XResizeWindow");
    if (!real_fn) return 0;
    int st = g_in_hook ? 0 : tracked_state(dpy, (unsigned long)w);
    if (st > 0 && (st == 2 || is_video_size(width, height))) {
        g_in_hook = 1;
        int tw = get_target_w(), th = get_target_h();
        mark_video(dpy, (unsigned long)w);
        xlib_tag_window(dpy, w, tw, th);
        int rc = real_fn(dpy, w, (unsigned int)tw, (unsigned int)th);
        log_tagged_once("XResizeWindow", (unsigned long)w, 0, 0, width, height, tw, th, get_win_name());
        g_in_hook = 0;
        return rc;
    }
    return real_fn(dpy, w, width, height);
}

int XMoveResizeWindow(Display *dpy, Window w, int x, int y, unsigned int width, unsigned int height)
{
    static int (*real_fn)(Display *, Window, int, int, unsigned int, unsigned int) = NULL;
    if (!real_fn) {
        real_fn = (int (*)(Display *, Window, int, int, unsigned int, unsigned int))
                  dlsym(RTLD_NEXT, "XMoveResizeWindow");
    }
    if (!real_fn) return 0;
    int st = g_in_hook ? 0 : tracked_state(dpy, (unsigned long)w);
    if (st > 0 && (st == 2 || is_video_size(width, height))) {
        g_in_hook = 1;
        int tw = get_target_w(), th = get_target_h();
        mark_video(dpy, (unsigned long)w);
        xlib_tag_window(dpy, w, tw, th);
        log_tagged_once("XMoveResizeWindow", (unsigned long)w, x, y, width, height, tw, th, get_win_name());
        int rc = real_fn(dpy, w, 0, 0, (unsigned int)tw, (unsigned int)th);
        g_in_hook = 0;
        return rc;
    }
    return real_fn(dpy, w, x, y, width, height);
}

int XConfigureWindow(Display *dpy, Window w, unsigned int value_mask, XWindowChanges *values)
{
    static int (*real_fn)(Display *, Window, unsigned int, XWindowChanges *) = NULL;
    if (!real_fn) {
        real_fn = (int (*)(Display *, Window, unsigned int, XWindowChanges *))
                  dlsym(RTLD_NEXT, "XConfigureWindow");
    }
    if (!real_fn) return 0;
    int st = (g_in_hook || !values) ? 0 : tracked_state(dpy, (unsigned long)w);
    if (st > 0) {
        int promote = ((value_mask & (CWWidth | CWHeight)) == (CWWidth | CWHeight) &&
                       values->width >= 320 && values->height >= 240);
        if (st == 2 || promote) {
            g_in_hook = 1;
            XWindowChanges c = *values;
            int tw = get_target_w(), th = get_target_h();
            if (value_mask & CWX) c.x = 0;
            if (value_mask & CWY) c.y = 0;
            if (value_mask & CWBorderWidth) c.border_width = 0;
            if (value_mask & CWWidth) c.width = tw;
            if (value_mask & CWHeight) c.height = th;
            mark_video(dpy, (unsigned long)w);
            xlib_tag_window(dpy, w, tw, th);
            log_tagged_once("XConfigureWindow", (unsigned long)w,
                            values->x, values->y,
                            (unsigned int)values->width, (unsigned int)values->height,
                            tw, th, get_win_name());
            int rc = real_fn(dpy, w, value_mask, &c);
            g_in_hook = 0;
            return rc;
        }
    }
    return real_fn(dpy, w, value_mask, values);
}

/* Returns 1 if safe to map, 0 if blocked by AppCamera */
static int xlib_prepare_map(Display *dpy, Window w)
{
    if (xlib_camera_is_up(dpy)) {
        fprintf(stderr, "[dh-mixwin] AppCamera viewable -> blocked map of win=0x%lx\n", (unsigned long)w);
        fflush(stderr);
        return 0;
    }
    static int (*fn_mr)(Display *, Window, int, int, unsigned int, unsigned int) = NULL;
    if (!fn_mr) {
        fn_mr = (int (*)(Display *, Window, int, int, unsigned int, unsigned int))
                dlsym(RTLD_NEXT, "XMoveResizeWindow");
    }
    int tw = get_target_w(), th = get_target_h();
    xlib_tag_window(dpy, w, tw, th);
    if (fn_mr) fn_mr(dpy, w, 0, 0, (unsigned int)tw, (unsigned int)th);
    log_tagged_once("XMapWindow", (unsigned long)w, 0, 0, (unsigned int)tw, (unsigned int)th, tw, th, get_win_name());
    return 1;
}

int XMapWindow(Display *dpy, Window w)
{
    static int (*real_fn)(Display *, Window) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *, Window))dlsym(RTLD_NEXT, "XMapWindow");
    if (!real_fn) return 0;
    /* Only normalize & gate confirmed video windows (state==2), never tiny 1x1 helper windows! */
    if (!g_in_hook && tracked_state(dpy, (unsigned long)w) == 2) {
        g_in_hook = 1;
        int ok = xlib_prepare_map(dpy, w);
        int rc = ok ? real_fn(dpy, w) : 0;
        g_in_hook = 0;
        return rc;
    }
    return real_fn(dpy, w);
}

int XMapRaised(Display *dpy, Window w)
{
    static int (*real_fn)(Display *, Window) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *, Window))dlsym(RTLD_NEXT, "XMapRaised");
    if (!real_fn) return 0;
    if (!g_in_hook && tracked_state(dpy, (unsigned long)w) == 2) {
        g_in_hook = 1;
        int ok = xlib_prepare_map(dpy, w);
        int rc = ok ? real_fn(dpy, w) : 0;
        g_in_hook = 0;
        return rc;
    }
    return real_fn(dpy, w);
}

int XDestroyWindow(Display *dpy, Window w)
{
    static int (*real_fn)(Display *, Window) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *, Window))dlsym(RTLD_NEXT, "XDestroyWindow");
    untrack_win(dpy, (unsigned long)w);
    return real_fn ? real_fn(dpy, w) : 0;
}

int XCloseDisplay(Display *dpy)
{
    static int (*real_fn)(Display *) = NULL;
    if (!real_fn) real_fn = (int (*)(Display *))dlsym(RTLD_NEXT, "XCloseDisplay");
    untrack_conn(dpy);
    return real_fn ? real_fn(dpy) : 0;
}

/* ==================== XCB helpers & hooks ==================== */

static int xcb_is_root(xcb_connection_t *c, xcb_window_t parent)
{
    if (!c || !parent) return 0;
    static const xcb_setup_t *(*fn_setup)(xcb_connection_t *) = NULL;
    static xcb_screen_iterator_t (*fn_iter)(const xcb_setup_t *) = NULL;
    static void (*fn_next)(xcb_screen_iterator_t *) = NULL;
    if (!fn_setup) fn_setup = (const xcb_setup_t *(*)(xcb_connection_t *))dlsym(RTLD_NEXT, "xcb_get_setup");
    if (!fn_iter) fn_iter = (xcb_screen_iterator_t (*)(const xcb_setup_t *))dlsym(RTLD_NEXT, "xcb_setup_roots_iterator");
    if (!fn_next) fn_next = (void (*)(xcb_screen_iterator_t *))dlsym(RTLD_NEXT, "xcb_screen_next");
    if (!fn_setup || !fn_iter || !fn_next) return 0;

    const xcb_setup_t *s = fn_setup(c);
    if (!s) return 0;
    xcb_screen_iterator_t it = fn_iter(s);
    int guard = 0;
    while (it.rem > 0 && guard++ < 8) {
        if (it.data && it.data->root == parent) return 1;
        fn_next(&it);
    }
    return 0;
}

static void xcb_tag_window(xcb_connection_t *c, xcb_window_t wid, int tw, int th)
{
    static xcb_void_cookie_t (*fn_chg)(xcb_connection_t *, uint8_t, xcb_window_t,
                                       xcb_atom_t, xcb_atom_t, uint8_t,
                                       uint32_t, const void *) = NULL;
    if (!fn_chg) {
        fn_chg = (xcb_void_cookie_t (*)(xcb_connection_t *, uint8_t, xcb_window_t,
                                        xcb_atom_t, xcb_atom_t, uint8_t,
                                        uint32_t, const void *))
                 dlsym(RTLD_NEXT, "xcb_change_property");
    }
    if (!fn_chg) return;

    const char *name = get_win_name();
    size_t nl = strlen(name);
    if (nl > 60) nl = 60;
    fn_chg(c, XCB_PROP_MODE_REPLACE, wid, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
           (uint32_t)nl, name);

    char cls_buf[96];
    memcpy(cls_buf, name, nl);
    cls_buf[nl] = '\0';
    const char *res_cls = "DHMixVideo";
    size_t cl = strlen(res_cls);
    memcpy(cls_buf + nl + 1, res_cls, cl + 1);
    fn_chg(c, XCB_PROP_MODE_REPLACE, wid, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
           (uint32_t)(nl + 1 + cl + 1), cls_buf);

    uint32_t hints[18];
    memset(hints, 0, sizeof(hints));
    hints[0] = (uint32_t)(USPosition | PPosition | USSize | PSize);
    hints[1] = 0;
    hints[2] = 0;
    hints[3] = (uint32_t)tw;
    hints[4] = (uint32_t)th;
    fn_chg(c, XCB_PROP_MODE_REPLACE, wid, XCB_ATOM_WM_NORMAL_HINTS, XCB_ATOM_WM_SIZE_HINTS, 32,
           18, hints);
}

static xcb_void_cookie_t xcb_create_common(const char *sym,
    xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent,
    int16_t x, int16_t y, uint16_t width, uint16_t height, uint16_t border_width,
    uint16_t _class, xcb_visualid_t visual, uint32_t value_mask, const uint32_t *value_list)
{
    xcb_void_cookie_t (*real_fn)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_window_t,
                                 int16_t, int16_t, uint16_t, uint16_t, uint16_t,
                                 uint16_t, xcb_visualid_t, uint32_t, const uint32_t *) =
        (xcb_void_cookie_t (*)(xcb_connection_t *, uint8_t, xcb_window_t, xcb_window_t,
                               int16_t, int16_t, uint16_t, uint16_t, uint16_t,
                               uint16_t, xcb_visualid_t, uint32_t, const uint32_t *))
        dlsym(RTLD_NEXT, sym);
    xcb_void_cookie_t zero = { 0 };
    if (!real_fn) return zero;
    if (g_in_hook) {
        return real_fn(c, depth, wid, parent, x, y, width, height, border_width, _class, visual, value_mask, value_list);
    }

    g_in_hook = 1;
    int ox = x, oy = y;
    unsigned int ow = width, oh = height;
    int tw = get_target_w(), th = get_target_h();
    int root_child = xcb_is_root(c, parent) && (_class != XCB_WINDOW_CLASS_INPUT_ONLY);
    int vid = root_child && is_video_size(width, height);
    if (vid) {
        x = 0; y = 0; width = (uint16_t)tw; height = (uint16_t)th; border_width = 0;
    }
    xcb_void_cookie_t ck = real_fn(c, depth, wid, parent, x, y, width, height, border_width, _class, visual, value_mask, value_list);
    if (root_child && wid) {
        track_win(c, (unsigned long)wid, vid);
        if (vid) {
            xcb_tag_window(c, wid, tw, th);
            log_tagged_once(sym, (unsigned long)wid, ox, oy, ow, oh, tw, th, get_win_name());
        }
    }
    g_in_hook = 0;
    return ck;
}

xcb_void_cookie_t xcb_create_window(
    xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent,
    int16_t x, int16_t y, uint16_t width, uint16_t height, uint16_t border_width,
    uint16_t _class, xcb_visualid_t visual, uint32_t value_mask, const uint32_t *value_list)
{
    return xcb_create_common("xcb_create_window", c, depth, wid, parent,
                             x, y, width, height, border_width, _class, visual, value_mask, value_list);
}

xcb_void_cookie_t xcb_create_window_checked(
    xcb_connection_t *c, uint8_t depth, xcb_window_t wid, xcb_window_t parent,
    int16_t x, int16_t y, uint16_t width, uint16_t height, uint16_t border_width,
    uint16_t _class, xcb_visualid_t visual, uint32_t value_mask, const uint32_t *value_list)
{
    return xcb_create_common("xcb_create_window_checked", c, depth, wid, parent,
                             x, y, width, height, border_width, _class, visual, value_mask, value_list);
}

static xcb_void_cookie_t xcb_configure_common(const char *sym,
    xcb_connection_t *c, xcb_window_t window, uint16_t value_mask, const uint32_t *value_list)
{
    xcb_void_cookie_t (*real_fn)(xcb_connection_t *, xcb_window_t, uint16_t, const uint32_t *) =
        (xcb_void_cookie_t (*)(xcb_connection_t *, xcb_window_t, uint16_t, const uint32_t *))
        dlsym(RTLD_NEXT, sym);
    xcb_void_cookie_t zero = { 0 };
    if (!real_fn) return zero;
    int st = (g_in_hook || !value_list) ? 0 : tracked_state(c, (unsigned long)window);
    if (st > 0) {
        uint32_t vals[8];
        int idx = 0;
        int tw = get_target_w(), th = get_target_h();
        uint32_t orig_w = 0, orig_h = 0;
        int orig_x = 0, orig_y = 0;
        int w_idx = -1, h_idx = -1;
        for (int b = 0; b < 7; b++) {
            uint16_t bit = (uint16_t)(1u << b);
            if (!(value_mask & bit)) continue;
            uint32_t v = value_list[idx];
            if (bit == XCB_CONFIG_WINDOW_X) { orig_x = (int)(int32_t)v; }
            else if (bit == XCB_CONFIG_WINDOW_Y) { orig_y = (int)(int32_t)v; }
            else if (bit == XCB_CONFIG_WINDOW_WIDTH) { orig_w = v; w_idx = idx; }
            else if (bit == XCB_CONFIG_WINDOW_HEIGHT) { orig_h = v; h_idx = idx; }
            vals[idx++] = v;
        }
        int promote = (w_idx >= 0 && h_idx >= 0 && is_video_size(orig_w, orig_h));
        if (st == 2 || promote) {
            g_in_hook = 1;
            int wi = 0;
            for (int b = 0; b < 7; b++) {
                uint16_t bit = (uint16_t)(1u << b);
                if (!(value_mask & bit)) continue;
                if (bit == XCB_CONFIG_WINDOW_X) vals[wi] = 0;
                else if (bit == XCB_CONFIG_WINDOW_Y) vals[wi] = 0;
                else if (bit == XCB_CONFIG_WINDOW_WIDTH) vals[wi] = (uint32_t)tw;
                else if (bit == XCB_CONFIG_WINDOW_HEIGHT) vals[wi] = (uint32_t)th;
                else if (bit == XCB_CONFIG_WINDOW_BORDER_WIDTH) vals[wi] = 0;
                wi++;
            }
            mark_video(c, (unsigned long)window);
            xcb_tag_window(c, window, tw, th);
            log_tagged_once(sym, (unsigned long)window, orig_x, orig_y, orig_w, orig_h, tw, th, get_win_name());
            xcb_void_cookie_t ck = real_fn(c, window, value_mask, vals);
            g_in_hook = 0;
            return ck;
        }
    }
    return real_fn(c, window, value_mask, value_list);
}

xcb_void_cookie_t xcb_configure_window(
    xcb_connection_t *c, xcb_window_t window, uint16_t value_mask, const uint32_t *value_list)
{
    return xcb_configure_common("xcb_configure_window", c, window, value_mask, value_list);
}

xcb_void_cookie_t xcb_configure_window_checked(
    xcb_connection_t *c, xcb_window_t window, uint16_t value_mask, const uint32_t *value_list)
{
    return xcb_configure_common("xcb_configure_window_checked", c, window, value_mask, value_list);
}

static xcb_void_cookie_t xcb_map_common(const char *sym, xcb_connection_t *c, xcb_window_t window)
{
    xcb_void_cookie_t (*real_fn)(xcb_connection_t *, xcb_window_t) =
        (xcb_void_cookie_t (*)(xcb_connection_t *, xcb_window_t))dlsym(RTLD_NEXT, sym);
    xcb_void_cookie_t zero = { 0 };
    if (!real_fn) return zero;
    if (!g_in_hook && tracked_state(c, (unsigned long)window) == 2) {
        g_in_hook = 1;
        if (xcb_camera_is_up(c)) {
            fprintf(stderr, "[dh-mixwin] AppCamera viewable -> blocked xcb map of win=0x%lx\n", (unsigned long)window);
            fflush(stderr);
            g_in_hook = 0;
            return zero;
        }
        int tw = get_target_w(), th = get_target_h();
        xcb_tag_window(c, window, tw, th);
        xcb_void_cookie_t (*fn_cfg)(xcb_connection_t *, xcb_window_t, uint16_t, const uint32_t *) =
            (xcb_void_cookie_t (*)(xcb_connection_t *, xcb_window_t, uint16_t, const uint32_t *))
            dlsym(RTLD_NEXT, "xcb_configure_window");
        if (fn_cfg) {
            uint32_t vals[4] = { 0, 0, (uint32_t)tw, (uint32_t)th };
            uint16_t mask = XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y |
                            XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT;
            fn_cfg(c, window, mask, vals);
        }
        log_tagged_once(sym, (unsigned long)window, 0, 0, (unsigned int)tw, (unsigned int)th, tw, th, get_win_name());
        xcb_void_cookie_t ck = real_fn(c, window);
        g_in_hook = 0;
        return ck;
    }
    return real_fn(c, window);
}

xcb_void_cookie_t xcb_map_window(xcb_connection_t *c, xcb_window_t window)
{
    return xcb_map_common("xcb_map_window", c, window);
}

xcb_void_cookie_t xcb_map_window_checked(xcb_connection_t *c, xcb_window_t window)
{
    return xcb_map_common("xcb_map_window_checked", c, window);
}

xcb_void_cookie_t xcb_destroy_window(xcb_connection_t *c, xcb_window_t window)
{
    xcb_void_cookie_t (*real_fn)(xcb_connection_t *, xcb_window_t) =
        (xcb_void_cookie_t (*)(xcb_connection_t *, xcb_window_t))dlsym(RTLD_NEXT, "xcb_destroy_window");
    xcb_void_cookie_t zero = { 0 };
    untrack_win(c, (unsigned long)window);
    return real_fn ? real_fn(c, window) : zero;
}

xcb_void_cookie_t xcb_destroy_window_checked(xcb_connection_t *c, xcb_window_t window)
{
    xcb_void_cookie_t (*real_fn)(xcb_connection_t *, xcb_window_t) =
        (xcb_void_cookie_t (*)(xcb_connection_t *, xcb_window_t))dlsym(RTLD_NEXT, "xcb_destroy_window_checked");
    xcb_void_cookie_t zero = { 0 };
    untrack_win(c, (unsigned long)window);
    return real_fn ? real_fn(c, window) : zero;
}

void xcb_disconnect(xcb_connection_t *c)
{
    void (*real_fn)(xcb_connection_t *) = (void (*)(xcb_connection_t *))dlsym(RTLD_NEXT, "xcb_disconnect");
    untrack_conn(c);
    if (real_fn) real_fn(c);
}
